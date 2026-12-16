"""One independent native reference and an exact replay for each media job.

The scientific checks follow the immutable 6 MiB projection protocol. The GPU
process exits before replay. Never run with Python assertions disabled.
"""
import hashlib, json, os, subprocess as sp, sys, time
from pathlib import Path
import numpy as np
import gguf
from online_config import ROOT, checkcfg, prepare
from online_guard import gpu_free
from online_retention import finalize

sys.path.insert(0,str(ROOT/"reproduction"))
from online_statistics import collect_online, phase_csv


def run(options):
    if not __debug__:
        raise RuntimeError("required assertions disabled")
    stage = "long"
    out, binaries = options.out.resolve(), options.build.resolve()
    if out.is_relative_to(ROOT):
        raise ValueError("use a new external output directory")
    model, prompt = options.model.resolve(), options.prompt.resolve()
    config, build = options.config, options.identity
    read=lambda path:json.loads(path.read_bytes())
    sha=lambda buf:hashlib.sha256(buf).hexdigest()
    def identity(path):
        with path.open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()
    def save(path,o):path.write_text(json.dumps(o,ensure_ascii=False,indent=2)+'\n')
    def check(ok,reason):
        if not ok:raise ValueError(reason)
    exe=binaries/'gpu-ra-live-llama';cpu=binaries/'cpu18'
    os.environ.update(GGML_CUDA_DISABLE_FUSION='1',GGML_CUDA_DISABLE_GRAPHS='1',NVIDIA_TF32_OVERRIDE='0',
                      CUBLAS_WORKSPACE_CONFIG=':4096:8',OMP_NUM_THREADS='1')
    ident=read(build)
    for file in (exe,cpu,binaries/'libgpu-ra-source.so',binaries/'libgpu-ra-concurrent.so'):
        check(str(file.resolve()) in ident,'missing runtime identity '+file.name)
    for file,digest in ident.items():check(identity(Path(file))==digest,file)
    cfg,request,profiles,sessions,plan=prepare(options.jobs,config,binaries/'libgpu-ra-source.so',out)
    assert identity(model)==cfg['model_sha256'] and identity(prompt)==cfg['primary_prompt_sha256']
    out.mkdir()
    save(out/'plan.json',plan)
    gpu_free(out)
    tensor=next(t for t in gguf.GGUFReader(str(model)).tensors if t.name==cfg['tensor'])
    size=int(tensor.n_bytes)
    assert size==cfg['bytes'] and tensor.tensor_type==gguf.GGMLQuantizationType.F16
    image=out/'gate.fp16'
    with model.open('rb') as f:
        f.seek(int(tensor.data_offset));image.write_bytes(f.read(size))
    assert image.stat().st_size==size
    text=prompt.read_bytes().decode()
    nt=44
    outid=dict(gguf=cfg['model_sha256'],tensor=cfg['tensor'],offset=int(tensor.data_offset),shape=list(map(int,tensor.shape)),
               image=identity(image),input=sha(text.encode()),tokens=nt,code=identity(Path(__file__)),
               cpu=identity(cpu),binary=identity(exe),libs=ident,stage=stage)
    save(out/'identity.json',outid)
    (out/'gpu.txt').write_bytes(sp.check_output(['nvidia-smi']))
    print('input',stage,nt,outid['image'],flush=True)

    def live(name,mode,route,capture):
        d=out/name;d.mkdir()
        c=dict(sessions[route[0]],data_mode=mode)
        if mode=='native':
            c.pop('store_path',None)
        if capture:
            (d/'observed').mkdir();c['event_directory']=str(d/'observed')
        part=dict(name=cfg['tensor'],offset=0,path=str(image),size=size,cfg=c)
        job=dict(out=str(d),condition=mode,parts=[part],prompt=text,tokens=2)
        save(d/'jobs.json',[job]);save(d/'session.json',c)
        gpu_free(out)
        with (d/'console.log').open('wb') as log:
            rp=sp.run([exe,model,d/'jobs.json'],stdout=log,stderr=log,timeout=360)
        print(name,'exit',rp.returncode,flush=True)
        gpu_free(out)
        check(rp.returncode==0,(d/'console.log').read_text(errors='replace')[-640:])
        j=read(d/'model.json')
        assert all(row['cleared']==(mode not in ('native','timing_only')) for row in j['model_reads'])
        assert len(j['input_ids'])==nt and j['kv_positions']==[[0,nt-1],[0,nt]] and j['consumer_calls']==2 and len(j['model_reads'])==2
        assert all(x['name']==cfg['tensor'] and x['bytes']==size for x in j['model_reads'])
        for i in (0,1):
            nums=np.fromfile(d/f'logits-{i}.f32',dtype='<f4')
            assert nums.size==j['vocab_size'] and np.isfinite(nums).all() and nums.argmax()==j['tokens'][i]
        files={f.name:identity(f) for glob in ('logits-*.f32','kv-*.bin','consumer-*.bin') for f in d.glob(glob)}
        assert len(files)==6
        summary=dict(files=files,tokens=j['tokens'],ids=j['input_ids'],positions=j['kv_positions'])
        save(d/'numerics.json',summary)
        return summary
    def array(d,f,width):return np.fromfile(d/(f+'.u64'),dtype='<u8').reshape((-1,width))
    def fields_equal(left,right):
        for key in ('parents','sectors','sources','device'):
            check(left[key].shape==right[key].shape,key+' shape')
            if not np.array_equal(left[key],right[key]):
                pos=tuple(np.argwhere(left[key]!=right[key])[0])
                raise ValueError((key,pos,int(left[key][pos]),int(right[key][pos])))
    def change_checks(actual,expected,imagehash):
        failures=[]
        for field,row,col in [('parents',0,7),('parents',32,9),('sources',0,11),('sectors',0,3),
                              ('image',0,0),('parents',-1,0),('parents',32,0)]:
            tmp=actual.copy();source=imagehash
            if field=='image':source='0'*64
            elif row==-1:tmp[field]=actual[field][:-1]
            else:
                tmp[field]=actual[field].copy()
                if (row,col)==(32,0):tmp[field][[0,32]]=tmp[field][[32,0]]
                elif col==9:tmp[field][row,col]=0
                else:tmp[field][row,col]+=np.uint64(1)
            try:
                check(source==imagehash,'image binding mismatch')
                fields_equal(tmp,expected)
            except ValueError as exc:failures.append(str(exc))
            else:raise AssertionError('accepted mutation')
        return failures
    def readbacks(d):
        return [q['source'] for q in read(d/'model.json')['model_reads']]
    def comparable(j):
        fields=['peak','blocked','count','bytes','begin_ps','end_ps','completed_ps','time_ps','parent_signature','per_channel_reads',
                'issued','completed','failed','senses','mshr_hits','cache_hits','max_mshrs','max_outstanding','per_channel_mocs_peak',
                'media_read_bytes','pending_parents','pending_dlus','header','gpu_remap','gpu_issue_width','gpu_max_outstanding','gpu_mshrs']
        return {k:j[k] for k in fields}
    def audit(name,route,mutate):
        d=out/name
        assert identity(image)==outid['image']
        (d/'replay').mkdir()
        before=time.monotonic_ns()
        info=json.loads(sp.check_output([cpu,d/'session.json',image,d/'replay']))
        replay_ns=time.monotonic_ns()-before
        assert len(info)==2
        save(d/'cpu.json',info)
        rows=[];tests=[];record=[];prior=np.zeros(16,dtype=np.int64);ext=0;prev=None
        _,stripe,mapping=route
        addr=np.arange(98304,dtype=np.uint64)*64
        bit={'identity':None,'c10':22,'c11':23,'c12':24,'c10_b11':22,'channel_xor22':None}[mapping]
        def remap(a):return a if bit is None else (a^(((a>>bit)&1)<<12))
        linear=remap(addr)
        if mapping=='c10_b11':linear^=((addr>>23)&1)<<22
        ch=linear//stripe%16
        flip=((addr>>22)&1) if mapping=='channel_xor22' else 0
        ch=ch^flip
        local=linear//(16*stripe)*stripe+linear%stripe
        # Each 1 KiB parent gets a fresh 4 KiB working page. Count changes of
        # (channel, local page) within that parent, including sub-page stripes.
        pages=((local//4096)*16+ch).reshape(-1,16)
        extent_bytes=4096*(len(pages)+int(np.count_nonzero(pages[:,1:]!=pages[:,:-1])))
        bwd=(local//stripe*16+(ch^flip))*stripe+local%stripe
        if mapping=='c10_b11':bwd^=((bwd>>23)&1)<<22
        assert np.array_equal(addr,remap(bwd))
        for i,j in enumerate(readbacks(d)):
            def grab(root):return {key:array(d/root/str(i),key,n) for key,n in [('parents',10),('sectors',10),('sources',20),('device',7)]}
            a=grab('observed');b=grab('replay');fields_equal(a,b)
            if mutate and i==0:tests=change_checks(a,b,outid['image'])
            data=j['data'];cur=np.asarray(j['per_channel_reads'])
            counts=(cur-prior).tolist();prior=cur
            assert counts==np.bincount(ch.astype('i'),minlength=16).tolist()
            settings=read(d/'session.json')
            checkcfg(settings,j)
            profile=profiles[name]
            assert j['total_banks']==64*profile['device.geometry.banks_per_die']
            assert j['pages_per_bank']==profile['execution.bank_cache.pages_per_bank']
            if i==0:
                (d/'effective.ini').write_text(j['header'],encoding='utf-8')
            assert j['total_cache_bytes']==j['total_banks']*j['pages_per_bank']*4096
            assert j['resident']==(settings['data_mode']=='timing_only')
            assert j['count']==6144 and j['bytes']==j['delivered']==size and not j['blocked'] and j['peak']==32
            assert j['issued']==j['completed']==98304*(i+1) and j['failed']==j['pending_parents']==j['pending_dlus']==0
            if j['resident']:assert data['external_read_bytes']==data['preload_store_bytes']==j['h2d']==0
            else:assert data['external_read_bytes']-ext==extent_bytes and data['preload_store_bytes']==size and j['h2d']==size
            assert data['host_failures']==data['outstanding_tickets']==data['outstanding_attempts']==0
            assert info[i]==dict(start=j['begin_ps'],last=j['completed_ps'],end=j['end_ps'],counts=cur.tolist())
            assert j['completed_ps']<=j['end_ps'] and j['end_ps']-j['begin_ps']==j['time_ps']
            if prev:assert prev['end_ps']==j['begin_ps']
            prev=j
            p=a['parents'];s=a['sectors'];v=a['device'];q=a['sources']
            assert len(p)==6144 and len(s)==len(q)==98304 and len(v)>0
            pos=np.arange(6144,dtype=np.uint64)
            assert np.all(p[:,0]==pos) and np.all(p[:,1]==pos%8) and np.all(p[:,2]==pos*1024) and np.all(p[:,3]==1024)
            assert np.all(p[:,5]==p[:,6]) and np.all(p[:32,5]==j['begin_ps']+1) and np.all(p[32:,5]==p[:-32,7]+1)
            assert np.all(p[:32,9]==0) and np.all(p[32:,9]==pos[:-32]+1) and np.all(np.sort(p[:,8])==pos+1)
            assert p[:,7].max()==j['completed_ps'] and np.all(p[:,7]>=p[:,6])
            l=s[np.argsort(s[:,3])]
            assert np.all(l[:,3]==addr) and np.all(l[:,4]==64) and np.all(l[:,5]==0) and np.all(l[:,0]==p[addr//1024,4])
            assert np.all(l[:,8]==ch) and np.all(l[:,9]==local) and np.all(l[:,7]>=l[:,6])
            assert np.all(l[:,7].reshape(-1,16).max(axis=1)==p[:,7])
            accepted=v[v[:,0]==1]
            assert np.bincount(accepted[:,2].astype('i'),minlength=16).tolist()==counts and np.sum(v[:,0]==3)==98304
            assert int(accepted[:,4].max())<=profile['device.selected.mocs_selected']
            vis=array(d/'observed'/str(i),'publication',10)
            assert len(vis)==6144 and np.all(vis[:,0]==pos) and np.all(vis[:,1:5]<=vis[:,2:6]) and np.all(vis[:,6:9]<=vis[:,7:10])
            assert np.all(vis[:-32,9]<=vis[32:,6])
            dig={f:sha(t.tobytes()) for f,t in a.items()}
            record.append(dict(target=comparable(j),events=dig))
            rows.append(dict(session=name,route=route[0],nt=nt,mode=data['data_mode'],phase=i,
                            first_ps=j['begin_ps'],last_ps=j['completed_ps'],drain_ps=j['end_ps'],
                            read_ps=j['completed_ps']-j['begin_ps'],tail_ps=j['end_ps']-j['completed_ps'],
                            parents=len(p),sectors=len(s),delivery_B=j["h2d"],max_mshrs=j["max_mshrs"],max_out=j["max_outstanding"],stalls=j["issue_stalls"],senses=j["senses"],external_B=data['external_read_bytes']-ext,
                            channels=counts,mocs_peak=int(accepted[:,4].max()),nand=int(np.sum(q[:,5]==1)),
                            cache=int(np.sum(q[:,5]==2)),events=dig,publication_sha256=sha(vis.tobytes()),
                            observer_ns=j['host_elapsed_ns'],used_device_B=j['used_device_snapshot_B']))
            ext=data['external_read_bytes']
        save(d/'record.json',dict(contract=cfg['record'],identities=outid,session=read(d/'session.json'),replay_ns=replay_ns,roots=32,step=32,
                 comparator_only=record,publication='host_ns and GPU ticks are separate',corruptions=tests))
        print(name,'exact',[r['read_ps'] for r in rows],flush=True)
        return rows,tests,record
    def route(k):return [k,profiles[k]["address.interleave_bytes"],profiles[k]["gpu_remap"]]
    def one(name,k,m,ref,capture):
        z=live(name,m,route(k),capture)
        if ref is not None:assert z==ref,name
        d=out/name;j=read(d/'model.json')
        times=j['clocks_ns'];assert len(times)==2 and all(a<=b<=c for a,b,c in times)
        q=dict(name=name,mode=m,route=k,nt=nt,wall_ns=sum(c-a for a,b,c in times),sync_ns=sum(c-b for a,b,c in times),load_ns=j['load_ns'],init_ns=j['init_ns'])
        if m!='native':
            target=readbacks(d)
            for i,r in enumerate(target):
                checkcfg(read(d/'session.json'),r)
                assert r['count']==6144 and r['completed']==r['issued']==98304*(i+1)
                assert r['failed']==r['blocked']==r['pending_parents']==r['pending_dlus']==0
                assert r['data']['outstanding_attempts']==r['data']['outstanding_tickets']==r['data']['host_failures']==0
                assert r['h2d']==(0 if m=='timing_only' else size)
                # Exact external transfer is checked from mapped fragments in audit() and the store ledger.
                assert r['data']['preload_store_bytes']==(0 if m=='timing_only' else size)
            q.update(host_ns=sum(r['host_elapsed_ns'] for r in target),target_ps=sum(r['time_ps'] for r in target),external=target[-1]['data']['external_read_bytes'],h2d=sum(r['h2d'] for r in target),signature=[r['parent_signature'] for r in target])
            if capture:
                details,_,stamp=audit(name,route(k),True)
                q.update(phases=details,stamp=stamp)
        save(d/'checked.json',q)
        return z,q

    jobs=request["jobs"]
    reference,native=one("native",jobs[0]["name"],"native",None,False)
    rows=[native]
    for job in jobs:
        _,row=one(job["name"],job["name"],job["mode"],reference,True)
        rows.append(row)
    gpu_free(out)
    assert identity(image)==outid["image"] and identity(model)==outid["gguf"]
    save(out/"summary.json",dict(task="delivery",identities=outid,reference=reference,
         requested=request,rows=rows))
    results=collect_online(out)
    save(out/"results.json",results)
    (out/"phases.csv").write_bytes(phase_csv(results).encode())
    receipt=finalize(out,request,results)
    print(json.dumps(receipt),flush=True)
    for row in rows:
        result={"name":row["name"],"mode":row["mode"],"wall_ns":row["wall_ns"]}
        if "phases" in row:
            result.update(read_ps=sum(p["read_ps"] for p in row["phases"]),
                          external_B=row["external"],h2d_B=row["h2d"])
        print(json.dumps(result))
