"""Pinned, single-request CUDA Linear adapter for the catalog F1 experiment."""
import argparse
import contextlib
import ctypes as C
import hashlib
import json
import os
import subprocess
import sys
import threading
import time
from pathlib import Path
import torch
import torch.nn.functional as F
from torch.utils._python_dispatch import TorchDispatchMode
from export_weight import sha, save
from host import Binding, Collector, Session, U, current_context, digest, payload


def contents(tensor):
    cpu=tensor.detach().contiguous().cpu()
    return C.string_at(cpu.data_ptr(),cpu.numel()*cpu.element_size())


class GuardError(RuntimeError):
    def __init__(self,code,storage,consumer):
        self.evidence={'error_code':code,'error_category':'UNSUPPORTED_SCOPE_OR_CLOCK','exit_code':'3','storage':storage,'consumer':consumer}
        super().__init__(code)


class WeightGuard(TorchDispatchMode):
    views={'aten.t.default','aten.transpose.int','aten.alias.default'}
    readers={'aten.mm.default','aten.mv.default'}
    def __init__(self,w,storage):
        super().__init__();self.base=w.untyped_storage().data_ptr();self.extent=w.untyped_storage().nbytes();self.storage=storage
        self.epoch=0;self.occurrence='';self.kind='';self.ticket=None;self.owner=threading.get_ident()
        self.metadata=[];self.reads=[];self.blocked=0;self.forwarded=0
    def matches(self,t):
        return isinstance(t,torch.Tensor) and t.is_cuda and t.device.index==0 and t.untyped_storage().data_ptr()==self.base and t.untyped_storage().nbytes()==self.extent
    @contextlib.contextmanager
    def authorized(self,kind,ticket):
        if self.ticket or kind!=self.kind or not ticket:raise RuntimeError('Invalid ticket scope')
        self.ticket=(kind,ticket,self.epoch,self.occurrence,1,self.owner)
        try: yield
        finally:self.ticket=None
    def __torch_dispatch__(self,func,types,args=(),kwargs=None):
        kwargs=kwargs or {};op=str(func)
        if not any(self.matches(t) for t in (*args,*kwargs.values())):return func(*args,**kwargs)
        if op in self.views:
            result=func(*args,**kwargs)
            if not self.matches(result):raise GuardError('UNKNOWN_ALIAS_OVERLAP',self.storage,op)
            self.metadata.append(op);return result
        if op not in self.readers:raise GuardError('UNKNOWN_SELECTED_DISPATCH',self.storage,op)
        good=self.ticket and self.ticket==(self.kind,self.ticket[1],self.epoch,self.occurrence,1,threading.get_ident())
        if not good:
            self.blocked+=1;raise GuardError('MISSING_REGION_TICKET',self.storage,self.occurrence+'/'+op)
        self.reads.append(op);self.forwarded+=1;return func(*args,**kwargs)


def check(ok,message):
    if not ok:raise RuntimeError(message)


class Linear:
    def __init__(self,args):
        self.a=args;self.out=args.output;self.out.mkdir()
        self.meta=json.loads((args.weight/'metadata.json').read_text())
        check(sha(args.weight/'weight.f16')==self.meta['sha256'] and sha(args.weight/'source-inventory.json')==self.meta['inventory_sha256'],'F1 artifact identity')
        check(torch.__version__=='2.9.1+cu130' and torch.version.cuda=='13.0' and sys.version_info[:2]==(3,12),'Pinned Torch runtime unavailable')
        check(os.environ.get('CUDA_VISIBLE_DEVICES')=='0' and os.environ.get('NVIDIA_TF32_OVERRIDE')=='0','Wrong GPU or TF32 policy')
        torch.set_grad_enabled(False);torch.cuda.set_device(0);torch.backends.cuda.matmul.allow_tf32=False
        check(not torch.is_autocast_enabled() and torch.cuda.device_count()==1,'Expected single-GPU eager mode')
        buf=bytearray((args.weight/'weight.f16').read_bytes());shape=tuple(map(int,self.meta['torch_weight_shape']))
        self.w=torch.frombuffer(buf,dtype=torch.float16).reshape(shape).to('cuda:0')
        cpu=torch.tensor([((i%17)-8)/8 for i in range(args.batch*shape[1])],dtype=torch.float16).reshape(args.batch,shape[1])
        self.input_hash=hashlib.sha256(contents(cpu)).hexdigest();self.x=cpu.to('cuda:0');torch.cuda.synchronize()
        self.context=current_context();self.epochs=2 if args.batch==1 else 1
        self.guard=WeightGuard(self.w,self.meta['selected']['storage_id'])
        self.host=args.build/'host/bin/libgpu-ra-host.so';self.activity=args.build/'host/bin/libgpu-ra-activity.so'
        self.cli=args.build/'host/bin/gpu-ra-host-cli';self.cupti=args.cupti.resolve(strict=True);self.cupti_sha=sha(self.cupti)
        self.env=json.loads(args.environment.read_text())
        check(self.env['torch']==torch.__version__ and self.env['cuda']==torch.version.cuda,'Torch wheel identity')
        loaded={}
        for line in Path('/proc/self/maps').read_text().splitlines():
            fields=line.split(maxsplit=5)
            if len(fields)!=6 or not fields[-1].startswith('/'):continue
            path=Path(fields[-1]).resolve()
            if path.name.startswith(('libcudart.so','libtorch_cuda.so','libcublas.so','libcublasLt.so')) and str(path) not in loaded:
                loaded[str(path)]=sha(path)
        check(sum(Path(k).name.startswith('libcudart.so') for k in loaded)==1,'Unexpected number of loaded CUDA runtime libraries')
        check(not torch.compiler.is_compiling() and not torch.cuda.is_current_stream_capturing(),'Unexpected compiled or captured graph')
        self.ident={'torch':str(torch.__version__),'torch_cuda':torch.version.cuda,'python':sys.version,'wheel_manifest_sha256':sha(args.environment),
            'device':str(torch.cuda.get_device_name(0)),'uuid':str(torch.cuda.get_device_properties(0).uuid),
            'driver':subprocess.check_output(['nvidia-smi','--query-gpu=driver_version','--format=csv,noheader'],text=True).strip(),
            'logical_inventory_hash':self.meta['logical_inventory_hash'],'storage_id':self.guard.storage,'weight_sha256':self.meta['sha256'],
            'shape':[str(i) for i in self.w.shape],'strides':[str(i) for i in self.w.stride()],'batch':str(args.batch),'input_sha256':self.input_hash,
            'dtype':'f16','tf32':'0','autocast':False,'bias':False,'execution_profile':'torch_eager_linear_f16_v1','collector_sha256':sha(self.activity),
            'cupti_path':str(self.cupti),'cupti_sha256':self.cupti_sha,'cupti_api':'130202','adapter_sha256':sha(Path(__file__)),
            'segmentation':'gap_linear_tail_v1','epochs':str(self.epochs),'loaded_libraries':loaded,'host_library_sha256':sha(self.host)}
        self.reference=None;self.activeref=None

    def collect(self):
        return Collector(self.activity,self.cupti,self.cupti_sha,130202,self.context)

    def sample(self,tag,index,collector=None,session=None,table=None):
        td=self.out/tag;td.mkdir();rows=[];witness=[];observations=[];paths=[];phase_walls=[]
        kind='controlled' if session else 'native_reference'
        for e in range(1,self.epochs+1):
            g=self.guard;g.epoch=e;g.occurrence=f'{e}/linear';g.kind=kind
            g.reads.clear();g.metadata.clear()
            if session:session.call('begin_epoch',*payload({'epoch':str(e)}))
            start=time.perf_counter_ns()
            for segment in ('gap','linear','tail'):
                boundary=f'{e}/{segment}'
                if segment=='linear':
                    ticket=U(1)
                    if session:
                        ticket=U();session.call('before_consumer',*payload({'epoch':str(e),'path':'torch.nn.functional.linear',
                          'occurrence':g.occurrence,'storage_ids':[g.storage],'readiness_kind':'REGION_READY'}),C.byref(ticket))
                torch.cuda.synchronize()
                if collector:collector.begin(boundary)
                if segment=='linear':
                    with g.authorized(kind,ticket.value),g:
                        y=F.linear(self.x,self.w,None)
                torch.cuda.synchronize()
                win=collector.end(boundary) if collector else None
                path='linear/'+','.join(g.reads) if segment=='linear' else segment
                if segment=='linear':check(len(g.reads)==1 and g.ticket is None,'ATen forwards or ticket cleanup')
                n=win.kernels+win.copies+win.sets if win else 0
                if collector:
                    check(not (win.dropped or win.invalid or win.foreign) and ((n>0)==(segment=='linear')),'Missing or leaked GPU activity')
                    paths.append(win.path.decode())
                    observations.append({'boundary':boundary,'kernels':str(win.kernels),'memcpy':str(win.copies),'memset':str(win.sets),'path_sha256':win.path.decode()})
                rows.append({'boundary':boundary,'path':path,'records':str(n),'duration_ps':str(win.duration if win else 0)})
                if win:rows[-1]['gpu_path_sha256']=win.path.decode()
                if session:
                    f=table[len(rows)-1]
                    check(f['boundary']==boundary and f['path']==path and f['activity_present']==bool(n) and f['gpu_path_sha256']==win.path.decode(),'Frozen boundary differs')
                    session.call('consume_compute',*payload({'boundary':boundary,'path':path,'activity_present':bool(n)}))
                    if segment=='linear':session.call('after_consumer',ticket,*payload({'epoch':str(e),'synchronized':True}))
            phase_walls.append(str(time.perf_counter_ns()-start))
            if session:session.call('end_epoch',e)
            raw=contents(y);(td/f'output-{e}.f16').write_bytes(raw);witness.append(hashlib.sha256(raw).hexdigest())
        if self.reference is None:self.reference=witness
        check(self.reference==witness and g.ticket is None,'Native/controlled numerical witness differs')
        if collector:
            if self.activeref is None:self.activeref=paths
            check(paths==self.activeref,'Native GPU dispatch path changed')
        sample={'collector_enabled':collector is not None,'index':str(index),'rows':rows,'witness':witness,'gpu_activity':observations}
        save(td/'sample.json',sample)
        return sample,phase_walls

    def execute(self):
        if self.a.guard:return self.negatives()
        warm,_=self.sample('native-warmup',0)
        self.sample('native-repeat',0)
        coll=self.collect()
        try:samples=[self.sample('native-'+str(i),i,coll)[0] for i in range(3)]
        finally:coll.close()
        capture={'identity':self.ident,'warmup':warm,'samples':samples}
        capture_file=self.out/'native-capture.json';profile_file=self.out/'compute-profile.json';save(capture_file,capture)
        subprocess.run([self.cli,'freeze-profile',capture_file,profile_file],check=True,stdout=subprocess.PIPE)
        profile=json.loads(profile_file.read_text());check(profile['identity_sha256']==digest(self.ident),'Invalid frozen profile')
        storage=self.meta['selected'];plan={'schema':'gpu_ra.host_plan.v1','clock':'serialized_target_v1','epochs':str(self.epochs),
            'selected':[{'storage_id':storage['storage_id'],'logical':storage['logical_base'],'generation':'1','valid_bytes':storage['valid_bytes']}],
            'rows':profile['rows'],'allowed_paths':{'torch.nn.functional.linear':[storage['storage_id']]},
            'profile_sha256':sha(profile_file),'profile_file':str(profile_file.resolve()),'compute_identity':self.ident,'rows_sha256':profile['rows_sha256'],
            'logical_inventory_hash':self.meta['logical_inventory_hash'],'native_witness':self.reference}
        plan['plan_sha256']=digest(plan);save(self.out/'plan.json',plan);variants={}
        for leg in (['base','held','held-record'] if self.epochs==2 else ['base']):
            cfg={'schema':'gpu_ra.session_config.v1','abi_version':'1','clock':'serialized_target_v1','access_semantics':'region_ready_per_epoch_v1',
                 'media_config':str(self.a.config.resolve(strict=True)),'hold_ns':str(0 if leg=='base' else 20000000),'run_id':os.getenv('GPU_RA_RUN_ID','torch')}
            if leg.endswith('record'):cfg['trace_dir']=str(self.out/'trace')
            s=Session(self.host);s.open(cfg);collector=self.collect()
            try:
                s.call('load_plan',*payload(plan));sid=storage['storage_id'].encode()
                check(self.w.is_contiguous() and self.w.device.index==0 and self.w.untyped_storage().nbytes()==int(storage['valid_bytes']),'Selected CUDA storage binding')
                b=Binding(1,C.sizeof(Binding),1,1,sid,len(sid),0,self.context,self.w.untyped_storage().data_ptr(),int(storage['valid_bytes']),1,0)
                s.call('bind_storage',C.byref(b));origin=U();s.call('initialize',C.byref(origin))
                obj,walls=self.sample(leg,0,collector,s,profile['rows']);s.call('finish');result=s.snapshot()
                check(int(result['parent_reads_completed'])==self.epochs and int(result['elapsed_ps'])==int(result['compute_ps'])+int(result['exposed_media_wait_ps']),'Target clock mismatch')
                if leg!='base':
                    check(result['hashes']==variants['base']['hashes'] and len(result['holds'])==self.epochs and all(int(h['observed_ns'])>=20000000 for h in result['holds']),'Delayed release changed target or lacked wall evidence')
                result['model_phase_wall_ns']=walls;result['witness']=obj['witness'];variants[leg]=result
            finally:
                collector.close();s.close()
        if self.epochs==2:
            rep=json.loads(subprocess.check_output([self.cli,'replay','--trace',self.out/'trace']))
            check(rep['replay_complete'] and rep['hashes']==variants['held-record']['hashes'],'Held trace replay mismatch')
            variants['replay']=rep
        return {'status':'passed','identity':self.ident,'table_sha256':sha(profile_file),'variants':variants,'reference':self.reference}

    def negatives(self):
        g=self.guard;cases={};g.kind='controlled';g.epoch=1
        for variant in ('direct_linear_without_ticket','alias_view_without_ticket'):
            g.occurrence=variant;start=g.forwarded
            try:
                with g:
                    if variant=='direct_linear_without_ticket':F.linear(self.x,self.w,None)
                    else:
                        alias=torch.ops.aten.alias.default(self.w)
                        check(g.matches(alias),'Alias lost selected storage')
                        F.linear(self.x,alias,None)
            except GuardError as exc:
                check(exc.evidence['error_code']=='MISSING_REGION_TICKET' and g.forwarded==start and g.ticket is None,'Unauthorized dispatch forwarded')
                cases[variant]={**exc.evidence,'unauthorized_read_native_forwards':'0','alias_resolves_to_selected_storage':variant.startswith('alias'),'metadata':list(g.metadata)}
            else:raise RuntimeError('Missing ticket was accepted')
        return {'status':'passed','negatives':cases,'weight_sha256':self.meta['sha256']}


if __name__=='__main__':
    p=argparse.ArgumentParser()
    for opt in ('weight','config','build','cupti','environment','output'):p.add_argument('--'+opt,required=True,type=Path)
    p.add_argument('--batch',choices=[1,8],type=int,required=True);p.add_argument('--guard',action='store_true')
    args=p.parse_args();result=Linear(args).execute();save(args.output/'result.json',result);print(json.dumps(result))
