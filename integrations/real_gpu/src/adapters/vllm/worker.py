"""vLLM 0.11.2 V1 worker integration for the declared single-request profile."""
import copy
import hashlib
import inspect
import os
from pathlib import Path
import time
import types

import torch
from torch.utils._pytree import tree_leaves
from torch.utils._python_dispatch import TorchDispatchMode
from vllm.v1.worker.gpu_worker import Worker as GPUWorker

from .bridge import Bridge
from .common import CAP,PROMPT,WEIGHT,canonical,environment,expect,read,sha,write
from .inventory import collect,raw_bytes


class WeightGuard(TorchDispatchMode):
    def __init__(self,worker):
        super().__init__()
        self.w=worker
    def __torch_dispatch__(self,func,types,args=(),kwargs=None):
        kwargs=kwargs or {}
        selected=self.w.selected
        root=selected.untyped_storage().data_ptr()
        touched=[t for t in tree_leaves((args,kwargs)) if isinstance(t,torch.Tensor) and t.is_cuda
                 and t.untyped_storage().data_ptr()==root]
        if touched:
            op=func._schema.name
            views={"aten::alias","aten::detach","aten::view","aten::as_strided","aten::select","aten::slice",
                   "aten::t","aten::transpose","aten::permute","aten::squeeze","aten::unsqueeze"}
            if op in views:
                result=func(*args,**kwargs)
                expect(all(t.untyped_storage().data_ptr()==root for t in tree_leaves(result) if isinstance(t,torch.Tensor)),
                       "UNREGISTERED_DERIVED_STORAGE")
                return result
            self.w.accesses.append({"operator":str(func),"epoch":str(self.w.epoch),"consumer":self.w.permit})
            if self.w.job["kind"]!="stock" or not self.w.permit:
                if self.w.job["kind"]!="stock":raise ValueError("MISSING_CONSUMER_TICKET")
        return func(*args,**kwargs)


def symbol(fn):
    fn=inspect.unwrap(fn)
    return {"module":fn.__module__,"symbol":fn.__qualname__,"source_sha256":hashlib.sha256(inspect.getsource(fn).encode()).hexdigest()}


class Worker(GPUWorker):
    def load_model(self, *args, **kwargs):
        start=time.monotonic()
        super().load_model(*args, **kwargs)
        self.job=read(os.environ["GPU_RA_VLLM_JOB"])
        self.env=environment()
        self.root=Path(self.job["output"])
        self.bridge=Bridge(self.env)
        self.model=self.model_runner.get_model()
        expect(self.model.__class__.__module__=="vllm.model_executor.models.llama","MODEL_IMPLEMENTATION_MISMATCH")
        self.layer=self.model.model.embed_tokens
        self.selected=self.layer.weight
        self.inventory,self.bound,self.oracle=collect(self.model,self.env,self.bridge)
        self.weight_version=self.selected._version if not self.selected.is_inference() else None
        self.allocation=self.selected.untyped_storage()._cdata
        self.request_counter=0
        self.epoch=0
        self.serial=None
        self.permit=False
        self.phase=None
        self.upstream=None
        self.root.mkdir(parents=True,exist_ok=True)
        write(self.root/"inventory.json",self.inventory)
        method=copy.copy(self.layer.quant_method)
        orig=method.embedding
        self.original_embedding=orig
        def embedding(proxy,layer,ids):
            if self.phase is None:return orig(layer,ids)
            return self.observe_embedding(layer,ids)
        method.embedding=types.MethodType(embedding,method)
        self.layer.quant_method=method
        self.layer.register_forward_pre_hook(self.input_hook)
        original_sample=self.model_runner._sample
        def sample(*args,**kwargs):
            result=original_sample(*args,**kwargs)
            if self.phase is not None:
                self.end_window("sampling")
                self.start_window("tail")
            return result
        self.model_runner._sample=sample
        config=self.vllm_config
        attn=self.model.model.layers[0].self_attn.attn
        self.backend=attn.impl.__class__.__module__+"."+attn.impl.__class__.__name__
        expect("flash_attn" in self.backend and config.parallel_config.tensor_parallel_size==config.parallel_config.pipeline_parallel_size==1 and
               config.model_config.enforce_eager and config.model_config.model_impl=="vllm" and config.model_config.dtype==torch.float16
               and config.scheduler_config.max_num_seqs==1 and not config.scheduler_config.async_scheduling and
               not config.scheduler_config.enable_chunked_prefill and not config.cache_config.enable_prefix_caching and
               config.speculative_config is None and config.lora_config is None and os.environ.get("NVIDIA_TF32_OVERRIDE")=="0",
               "WORKER_CONFIGURATION_MISMATCH")
        self.hooks={"load_model":symbol(GPUWorker.load_model),"execute_model":symbol(GPUWorker.execute_model),
                    "sample_tokens":symbol(GPUWorker.sample_tokens),"runner_forward":symbol(self.model_runner._model_forward),
                    "model_forward":symbol(self.model.forward),"embedding":symbol(orig),"logits":symbol(self.model.compute_logits),
                    "sampling":symbol(original_sample)}
        if os.name=="nt":
            import psutil
            prefixes=("nvcuda","cudart64","torch_cuda","_vllm_fa2","cupti64","gpu_ra_cuda_bridge","gpu-ra-activity")
            libraries=sorted({m.path for m in psutil.Process().memory_maps() if Path(m.path).name.lower().startswith(prefixes)})
            expect(any("cudart64" in Path(p).name.lower() for p in libraries),"CUDA_RUNTIME_NOT_OBSERVED")
            expect(config.attention_config.flash_attn_version==2 and os.environ.get("CUBLAS_WORKSPACE_CONFIG")==":4096:8","WORKER_CONFIGURATION_MISMATCH")
        else:
            maps=Path("/proc/self/maps").read_text().splitlines()
            libraries=sorted({line.split()[-1] for line in maps if any(k in line for k in ("libcuda.so","libcudart.so","libtorch_cuda","flash_attn","libcupti.so"))
                              and "/" in line and line.split()[-1].startswith("/")})
        write(self.root/"worker-binding.json",{"worker":self.__class__.__module__+"."+self.__class__.__name__,
              "runner":type(self.model_runner).__qualname__,"model":type(self.model).__qualname__,"pid":str(os.getpid()),
              "backend":self.backend,"hooks":self.hooks,"loaded_libraries":{p:sha(p) for p in libraries if Path(p).is_file()},
              "cuda_runtime":torch.version.cuda,"torch":torch.__version__,"tf32_override":os.environ["NVIDIA_TF32_OVERRIDE"],
              "generation":self.bound["generation"],"binding":self.bound,"load_and_inventory_s":time.monotonic()-start})

    def input_hook(self,module,args):
        if self.phase is not None:
            ids=args[0]
            self.upstream={"dtype":str(ids.dtype),"ptr":str(ids.data_ptr())}

    def begin_request(self):
        self.reqdir=self.root/("request-"+str(self.request_counter))
        self.reqdir.mkdir()
        self.phases=[]
        self.accesses=[]
        self.serial=None
        self.plan=self.job.get("plan",{})
        self.diagnostic_s=0.0
        self.initialize_s=0.0
        if self.job["kind"]!="stock":
            calibrate=self.job["kind"]=="calibrate"
            mode="ptx" if self.job["kind"]=="ptx" else "calibrate" if calibrate and self.request_counter>0 else "native"
            settings={"mode":mode,"pair":self.env["pair"],"cupti":self.env["cupti"],
                "keep_activities":calibrate and self.request_counter==1,"hold_ns":str(self.job.get("hold",0)),
                "run_id":self.job["id"],"trace":str(self.reqdir/"trace"),"evidence":str(self.reqdir),
                "plan":self.plan,"profile":self.plan.get("profile_file","")}
            self.serial=self.bridge
            started=time.monotonic()
            self.serial.open(settings)
            self.serial.call("bind",**self.bound)
            self.initialize_s=time.monotonic()-started
        self.identity={"framework":"vllm","capability":CAP,"case":self.job["case_hash"],"env":sha(os.environ["GPU_RA_VLLM_ENV"]),
              "adapter_sources":{p.name:sha(p) for p in sorted(Path(__file__).parent.glob("*.py"))},
              "inventory":self.inventory["logical_inventory_hash"],"storage":self.bound["storage"],
              "module_pair":self.env["pair_manifest"]["sha256"],"attention":self.backend,
              "partition":"prefix_folded_to_tile_entry_v1","hooks":canonical(self.hooks),"input_tokens":list(map(str,PROMPT))}
        if self.plan:expect(self.plan["identity"]==self.identity,"WORKER_PROFILE_IDENTITY_MISMATCH")
        self.negative=[]

    def start_window(self,name):
        if self.serial:self.serial.call("window_begin",boundary=f"{self.epoch}/{name}")

    def end_window(self,name):
        torch.cuda.synchronize()
        if self.serial:self.serial.call("window_end",boundary=f"{self.epoch}/{name}")

    def store_tensor(self,name,tensor):
        raw=raw_bytes(tensor)
        namefile=f"epoch-{self.epoch}-{name}.bin"
        (self.reqdir/namefile).write_bytes(raw)
        self.phase["tensors"][name]={"file":namefile,"bytes":str(len(raw)),"sha256":hashlib.sha256(raw).hexdigest(),
            "dtype":str(tensor.dtype),"shape":[str(n) for n in tensor.shape]}
        return raw

    def observe_embedding(self,layer,ids):
        expect(layer is self.layer and layer.weight is self.selected and self.allocation==layer.weight.untyped_storage()._cdata and
               str(layer.weight.data_ptr())==self.bound["base"],"STORAGE_BINDING_MISMATCH")
        expect(self.weight_version is None or self.weight_version==self.selected._version,"STALE_GENERATION")
        expect(self.upstream is not None and ids.dtype==torch.int64 and ids.is_contiguous(),"INDEX_CONVERSION_MISMATCH")
        output=torch.empty((len(ids),2048),device=ids.device,dtype=torch.float16) if self.serial else None
        self.end_window("prefix")
        diagnostic_start=time.monotonic()
        actual=ids.detach().cpu().tolist()
        expect(actual==self.phase["inputs"],"SCHEDULED_GPU_IDS_MISMATCH")
        self.phase["arguments"]={"upstream":self.upstream,"i64_ptr":str(ids.data_ptr()),"dtype":str(ids.dtype),
                                 "stream":str(torch.cuda.current_stream().cuda_stream),"source":self.bound["base"]}
        self.diagnostic_s+=time.monotonic()-diagnostic_start
        self.permit=True
        try:
            if self.serial:
                self.phase["consumer"]=self.serial.embedding(layer.weight,ids,output,torch.cuda.current_stream(),
                                                             self.bound["storage"],int(self.bound["generation"]))
            else:
                with torch.profiler.profile(activities=[torch.profiler.ProfilerActivity.CPU,torch.profiler.ProfilerActivity.CUDA]) as profiler:
                    output=self.original_embedding(layer,ids)
                    torch.cuda.synchronize()
                self.phase["stock_gpu_kernels"]=[e.name for e in profiler.events() if str(e.device_type).endswith("CUDA")]
                expect(self.phase["stock_gpu_kernels"],"NATIVE_CONSUMER_KERNEL_UNOBSERVED")
        finally:self.permit=False
        diagnostic_start=time.monotonic()
        expect(self.store_tensor("embedding",output)==raw_bytes(self.oracle[actual]),"EMBEDDING_ORACLE_MISMATCH")
        self.diagnostic_s+=time.monotonic()-diagnostic_start
        self.start_window("model")
        return output

    def audit_negatives(self):
        if self.epoch!=1 or self.job["kind"]!="ptx" or self.job.get("hold"):return
        with WeightGuard(self):
            for label,t in (("direct",self.selected),("view",self.selected.view_as(self.selected))):
                try:torch.nn.functional.embedding(torch.tensor([0],device=t.device),t)
                except ValueError as e:
                    expect(str(e)=="MISSING_CONSUMER_TICKET","WRONG_REFUSAL")
                    self.negative.append({"case":label,"error":str(e),"forwarded":False})
                else:raise ValueError("UNGUARDED_SELECTED_READ")
            # A small, genuine unselected GPU read must still dispatch.
            test=self.model.lm_head.weight[0,:16].clone()
            expect(test.numel()==16,"UNSELECTED_CONTROL_REJECTED")
            self.negative.append({"case":"unselected_lm_head","forwarded":True,"elements":str(test.numel())})
        self.accesses=[]
        torch.cuda.synchronize()

    def execute_model(self,scheduler_output):
        if not scheduler_output.total_num_scheduled_tokens:return super().execute_model(scheduler_output)
        new=scheduler_output.scheduled_new_reqs
        if new:
            expect(len(new)==1 and self.epoch==0,"UNEXPECTED_REQUEST")
            self.begin_request()
            req=new[0];tokens=list(req.prompt_token_ids);computed=req.num_computed_tokens;self.request_id=req.req_id;self.epoch=1
            expect(tokens==PROMPT and computed==0,"PREFILL_SCHEDULE_MISMATCH")
        else:
            cached=scheduler_output.scheduled_cached_reqs
            expect(self.epoch==1 and list(cached.req_ids)==[self.request_id],"DECODE_SCHEDULE_MISMATCH")
            self.epoch=2;computed=cached.num_computed_tokens[0];tokens=[self.phases[0]["sample"]]
            expect(computed==len(PROMPT),"DECODE_POSITION_MISMATCH")
        expect(scheduler_output.num_scheduled_tokens=={self.request_id:len(tokens)},"SCHEDULE_MISMATCH")
        self.phase={"epoch":str(self.epoch),"inputs":tokens,"computed_before":str(computed),"request_id":self.request_id,"tensors":{}}
        self.upstream=None
        self.audit_negatives()
        if self.serial:self.serial.call("begin",epoch=str(self.epoch),tokens=list(map(str,tokens)))
        self.start_window("prefix")
        with WeightGuard(self):result=super().execute_model(scheduler_output)
        self.end_window("model")
        state=self.model_runner.execute_model_state
        expect(state is not None and list(state.logits.shape)==[1,32000],"FULL_VOCAB_LOGITS_MISSING")
        diagnostic_start=time.monotonic()
        self.store_tensor("logits",state.logits)
        self.diagnostic_s+=time.monotonic()-diagnostic_start
        return result

    def canonical_kv(self):
        r=self.model_runner
        blocks=r.requests[self.request_id].block_ids[0]
        count=32 if self.epoch==1 else 33
        layers=[];bs=self.vllm_config.cache_config.block_size
        for layer in self.model.model.layers:
            storage=layer.self_attn.attn.kv_cache
            cache=storage if isinstance(storage,torch.Tensor) else storage[0]
            expect(cache.ndim==5 and cache.shape[0]==2 and list(cache.shape[2:])==[bs,4,64] and
                   cache.dtype==torch.float16,"ATTENTION_KV_LAYOUT_GAP")
            pieces=[cache[:,blocks[i//bs],i%bs] for i in range(count)]
            layers.append(torch.stack(pieces,dim=1))
        expect(len(layers)==22,"KV_LAYER_COVERAGE_GAP")
        self.phase["kv_layout"]="layer,K/V,logical_position,head,dimension"
        self.phase["kv_blocks"]=list(map(str,blocks))
        self.store_tensor("kv",torch.stack(layers))

    def sample_tokens(self,grammar_output):
        if self.phase is None:return super().sample_tokens(grammar_output)
        self.start_window("sampling")
        with WeightGuard(self):result=super().sample_tokens(grammar_output)
        self.end_window("tail")
        if self.serial:self.serial.call("end")
        expect(result.req_ids==[self.request_id] and len(result.sampled_token_ids[0])==1,"SAMPLING_MISMATCH")
        self.phase["sample"]=int(result.sampled_token_ids[0][0])
        diagnostic_start=time.monotonic()
        self.canonical_kv()
        self.diagnostic_s+=time.monotonic()-diagnostic_start
        self.phases.append(self.phase);self.phase=None
        if self.epoch==2:
            witness={"phases":self.phases}
            write(self.reqdir/"witness.json",witness)
            device={}
            if self.serial:
                try:device=self.serial.call("finish")
                finally:self.serial.close()
            write(self.root/f"worker-{self.request_counter}.json",{"identity":self.identity,"binding":{k:v for k,v in self.bound.items() if k!="base"},
                  "reference":self.job["kind"],"dispatch":self.accesses,"negative":self.negative,"device":device,
                  "initialization_wall_s":self.initialize_s,"diagnostic_wall_s":self.diagnostic_s})
            self.request_counter+=1;self.epoch=0
        return result
