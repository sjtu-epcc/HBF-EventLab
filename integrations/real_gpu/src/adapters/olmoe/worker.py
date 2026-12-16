"""OLMoE integration at the V1 scheduler, native W2 dispatch and sampler."""
import hashlib
import os
from pathlib import Path
import time

import torch
from vllm.v1.worker.gpu_worker import Worker as GPUWorker
from src.adapters.vllm.bridge import Bridge
from src.adapters.vllm.common import PROMPT,canonical,expect,read,sha,write
from .partition import install
from .range import CAP,ROOT_KEY,SHAPE,STRIDE,bind,load_selected_source
from .session import Windows,module_ids,protect

class Worker(Windows,GPUWorker):
    def load_model(self,*args,**kwargs):
        super().load_model(*args,**kwargs)
        self.job=read(os.environ["GPU_RA_MOE_JOB"]);self.env=read(os.environ["GPU_RA_MOE_ENV"])
        self.root=Path(self.job["output"]);self.kind=self.job["kind"]
        self.bridge=Bridge(self.env);self.model=self.model_runner.get_model()
        expect(type(self.model).__module__=="vllm.model_executor.models.olmoe","MODEL_IMPLEMENTATION_MISMATCH")
        self.layer=self.model.model.layers[0].mlp.experts;self.root_weight=self.layer.w2_weight
        self.root_id=canonical({"parameter":ROOT_KEY,"checkpoint":self.env["checkpoint_identity"],"shape":list(map(str,SHAPE)),"dtype":"float16"})
        expect(tuple(self.root_weight.shape)==SHAPE and tuple(self.root_weight.stride())==STRIDE,"ROOT_LAYOUT_MISMATCH")
        inventory={k:{"shape":list(v.shape),"stride":list(v.stride()),"dtype":str(v.dtype),"storage":str(v.untyped_storage().data_ptr()),
                     "ptr":str(v.data_ptr()),"offset":v.storage_offset(),"size":v.untyped_storage().nbytes()}
                   for k,v in self.model.named_parameters(remove_duplicate=False)}
        aliases=[k for k,v in inventory.items() if v["storage"]==inventory[ROOT_KEY]["storage"]]
        expect(aliases==[ROOT_KEY],"UNCLASSIFIED_ROOT_ALIAS")
        write(self.root/"inventory.json",{"parameters":inventory,"aliases":aliases,"root":ROOT_KEY,"id":self.root_id})
        self.bound=None;self.serial=None;self.phase=None;self.permit=False;self.request_counter=0;self.epoch=0;self.expert=None
        self.case=self.job["case"]
        if self.case["selection"]["expert_id"] is not None:self.resolve(int(self.case["selection"]["expert_id"]))
        self.hooks=install(self)
        self.layer.register_forward_pre_hook(self._enter_layer)
        self.layer.register_forward_hook(self._leave_layer)
        orig=self.model_runner._sample
        def sample(*args,**kwargs):
            result=orig(*args,**kwargs)
            if self.phase is not None:self.end_window("sampling");self.start_window("tail")
            return result
        self.model_runner._sample=sample
        config=self.vllm_config;attn=self.model.model.layers[0].self_attn.attn
        self.backend=type(attn.impl).__module__+"."+type(attn.impl).__name__
        expect("flash_attn" in self.backend and config.parallel_config.tensor_parallel_size==config.parallel_config.pipeline_parallel_size==1 and
            not config.parallel_config.enable_expert_parallel and config.model_config.enforce_eager and config.model_config.model_impl=="vllm" and
            config.model_config.dtype==torch.float16 and config.scheduler_config.max_num_seqs==1 and config.model_config.max_model_len==64 and
            config.scheduler_config.max_num_batched_tokens==64 and not config.scheduler_config.async_scheduling and
            not config.scheduler_config.enable_chunked_prefill and not config.cache_config.enable_prefix_caching and
            config.cache_config.kv_cache_memory_bytes==536870912 and config.speculative_config is None and config.lora_config is None and
            os.environ.get("NVIDIA_TF32_OVERRIDE")=="0","WORKER_CONFIGURATION_MISMATCH")
        write(self.root/"worker-binding.json",{"worker":type(self).__module__+"."+type(self).__name__,"role":self.hooks,
            "model":type(self.model).__qualname__,"runner":type(self.model_runner).__qualname__,"pid":str(os.getpid()),
            "attention":self.backend,"gpu":torch.cuda.get_device_name(),"kv_budget":536870912,"runtime":self.env["runtime"]})

    def _enter_layer(self,*args):self.permit=True
    def _leave_layer(self,*args):self.permit=False

    def resolve(self,e):
        self.expert=e;self.cpu_weight,digest,key=load_selected_source(self.env["model_dir"],e)
        gpu=self.root_weight[e,:8,:].detach().cpu().contiguous().numpy().tobytes()
        expect(hashlib.sha256(gpu).hexdigest()==digest,"CHECKPOINT_LIVE_CONTENT_MISMATCH")
        self.bound=bind(self.root_weight,e,digest,self.root_id)
        (self.root/"selected-weight.f16").write_bytes(gpu)
        write(self.root/"subrange.json",{"binding":self.bound,"checkpoint_key":key,"checkpoint":self.env["checkpoint_identity"]})
        if self.kind=="stock":
            from copy import deepcopy
            case=deepcopy(self.case);case["selection"]["expert_id"]=str(e);case["status"]="EXPERT_RESOLVED"
            case["backend_profile"].update(sha256=self.env["backend"]["sha256"],eventlab_subtree=self.env["prior_backend"]["subtree"])
            for key in ("torch","triton"):case["environment"][key+"_version"]=self.env["packages"][key]
            case["environment"]["driver_version"]=self.env["gpu"].rsplit(",",1)[-1].strip()
            write(self.root/"resolved-case.json",case)

    def begin_request(self):
        self.reqdir=self.root/("request-"+str(self.request_counter));self.reqdir.mkdir();self.phases=[];self.plan=self.job["plan"]
        self.serial=None
        if self.kind!="stock":
            expect(self.bound is not None,"UNRESOLVED_EXPERT")
            mode="ptx" if self.kind=="ptx" else "calibrate" if self.kind=="calibrate" and self.request_counter>0 else "native"
            self.serial=self.bridge
            self.serial.open({"mode":mode,"pair":self.env["pair"],"cupti":self.env["cupti"],"keep_activities":self.kind=="calibrate" and self.request_counter==1,
                "hold_ns":str(self.job["hold"]),"run_id":self.root.parent.name,"trace":str(self.reqdir/"trace"),"evidence":str(self.reqdir),
                "plan":self.plan,"profile":self.plan.get("profile_file","")})
            self.serial.call("bind",**self.bound)
        torch.cuda.reset_peak_memory_stats()

    def identity(self):
        return {"framework":"vllm","capability":CAP,"case":canonical(self.case),"env":sha(os.environ["GPU_RA_MOE_ENV"]),
            "adapter":{p.name:sha(p) for p in sorted(Path(__file__).parent.glob("*.py"))},"range":self.bound["range"],
            "pair":self.env["pair_manifest"]["sha256"],"hooks":canonical(self.hooks),"attention":self.backend,
            "checkpoint":self.env["checkpoint_identity"],"timing":"prefix,tiles,merge,suffix_model,sampling,tail","input":list(map(str,PROMPT)),
            "native_modules":module_ids(self.phases),
            "routes":[{"q":list(map(str,p["q"])),"ids":p["tensors"]["routes"]["sha256"],"weights":p["tensors"]["coefficients"]["sha256"],
                       "tokens":list(map(str,p["inputs"]))} for p in self.phases]}

    def execute_model(self,scheduler_output):
        if not scheduler_output.total_num_scheduled_tokens:return super().execute_model(scheduler_output)
        stamp=time.monotonic_ns()
        new=scheduler_output.scheduled_new_reqs
        if new:
            expect(len(new)==1 and self.epoch==0,"UNEXPECTED_REQUEST")
            self.begin_request();req=new[0];tokens=list(req.prompt_token_ids);self.request_id=req.req_id;self.epoch=1
            expect(tokens==PROMPT and req.num_computed_tokens==0,"PREFILL_SCHEDULE_MISMATCH")
        else:
            cached=scheduler_output.scheduled_cached_reqs
            expect(self.epoch==1 and list(cached.req_ids)==[self.request_id] and cached.num_computed_tokens[0]==32,"DECODE_SCHEDULE_MISMATCH")
            self.epoch=2;tokens=[self.phases[0]["sample"]]
        expect(scheduler_output.num_scheduled_tokens=={self.request_id:len(tokens)},"SCHEDULE_MISMATCH")
        self.phase={"epoch":str(self.epoch),"inputs":tokens,"request_id":self.request_id,"tensors":{}}
        self.phase_start=stamp
        if self.serial:self.serial.call("begin",epoch=str(self.epoch),tokens=list(map(str,tokens)))
        self.start_window("prefix")
        with protect(self):result=super().execute_model(scheduler_output)
        self.end_window("suffix_model")
        state=self.model_runner.execute_model_state
        expect(state is not None and list(state.logits.shape)==[1,50304] and "merge_math" in self.phase,"MODEL_PATH_INCOMPLETE")
        self.capture("logits",state.logits)
        return result

    def canonical_kv(self):
        blocks=self.model_runner.requests[self.request_id].block_ids[0];count=32 if self.epoch==1 else 33
        layers=[];bs=self.vllm_config.cache_config.block_size
        for layer in self.model.model.layers:
            arr=layer.self_attn.attn.kv_cache
            cache=arr if isinstance(arr,torch.Tensor) else arr[0]
            expect(cache.ndim==5 and cache.shape[0]==2 and list(cache.shape[2:])==[bs,16,128] and cache.dtype==torch.float16,"ATTENTION_KV_LAYOUT_GAP")
            layers.append(torch.stack([cache[:,blocks[i//bs],i%bs] for i in range(count)],dim=1))
        expect(len(layers)==16,"KV_LAYER_COVERAGE_GAP")
        self.phase["kv_layout"]="layer,K/V,logical_position,head,dimension";self.phase["kv_blocks"]=list(map(str,blocks))
        self.capture("kv",torch.stack(layers))

    def sample_tokens(self,grammar_output):
        if self.phase is None:return super().sample_tokens(grammar_output)
        self.start_window("sampling")
        with protect(self):result=super().sample_tokens(grammar_output)
        self.end_window("tail")
        if self.serial:self.serial.call("end")
        expect(result.req_ids==[self.request_id] and len(result.sampled_token_ids[0])==1,"SAMPLING_MISMATCH")
        self.phase["sample"]=int(result.sampled_token_ids[0][0]);self.canonical_kv()
        self.phase["wall_ns"]=str(time.monotonic_ns()-self.phase_start);self.phases.append(self.phase);self.phase=None
        if self.epoch==2:
            write(self.reqdir/"witness.json",{"phases":self.phases})
            device={}
            if self.serial:
                try:device=self.serial.call("finish")
                finally:self.serial.close()
            write(self.root/f"worker-{self.request_counter}.json",{"identity":self.identity(),"binding":self.bound,"reference":self.kind,
                "device":device,"peak_allocated":torch.cuda.max_memory_allocated(),"peak_reserved":torch.cuda.max_memory_reserved()})
            self.request_counter+=1;self.epoch=0
        return result
