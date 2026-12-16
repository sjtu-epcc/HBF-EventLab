"""Live, per-object immutable GPU delivery for routed experts and token rows."""
import ctypes as C
from collections import Counter
from source_session import js_hash
import importlib
import inspect
import json
import os
from pathlib import Path

import torch
from vllm.v1.worker.gpu_worker import Worker as GPUWorker
from source_session import Session, put, sha


def raw(tensor):
    return tensor.detach().contiguous().view(torch.uint8).cpu().numpy().tobytes()


class Worker(GPUWorker):
    def load_model(self,*args,**kwargs):
        super().load_model(*args,**kwargs)
        self.job=json.loads(Path(os.environ["GPU_RA_SELECTED_JOB"]).read_text())
        self.root=Path(self.job["output"])
        model=self.model_runner.get_model()
        self.phase=None
        self.objects={}
        self.lib=C.CDLL(self.job["library"])
        self.lib.ra_live_open.argtypes=[C.c_char_p,C.c_size_t,C.c_char_p]
        self.lib.ra_live_open.restype=C.c_void_p
        self.lib.ra_live_read.argtypes=[C.c_void_p,C.c_void_p]
        self.lib.ra_live_read.restype=C.c_char_p
        self.lib.ra_live_close.argtypes=[C.c_void_p]
        self.lib.ra_live_close.restype=None
        if self.job["kind"]=="tiny":
            module=model.get_submodule("model.embed_tokens")
            weight=module.weight
            assert list(weight.shape)==[32000,2048]
            import copy
            method=copy.copy(module.quant_method)
            original=method.embedding
            def embedding(layer,ids):
                if self.phase is None:return original(layer,ids)
                routes=ids.detach().cpu().flatten().tolist()
                selected=[(f"embed-{x}",weight[x:x+1],routes.count(x),x*4096) for x in sorted(set(routes))
                          if self.spec["first"]<=x<self.spec["stop"]]
                return self.invoke(0,routes,selected,lambda:original(layer,ids))
            method.embedding=embedding
            module.quant_method=method
            binding={"rows":32000,"bytes":weight.numel()*2,"sha":sha(raw(weight))}
        else:
            fused=importlib.import_module("vllm.model_executor.layers.fused_moe.fused_moe")
            original=fused.fused_experts_impl
            signature=inspect.signature(original)
            layers={}
            for i in range(8):
                module=model.get_submodule(f"model.layers.{i}.mlp.experts")
                a,b=module.w2_weight,module.w13_weight
                assert list(a.shape)==[64,2048,1024] and list(b.shape)==[64,2048,2048]
                layers[a.data_ptr()]=(i,a,b)
            def routed(*args,**kwargs):
                if self.phase is None:return original(*args,**kwargs)
                bound=signature.bind(*args,**kwargs);bound.apply_defaults()
                pair=layers.get(bound.arguments["w2"].data_ptr())
                if not pair or pair[0]>=self.spec.get("layers",1):return original(*args,**kwargs)
                idx,a,b=pair
                if "w13" in self.spec["parts"] or "w1" in self.spec["parts"] or "w3" in self.spec["parts"]:
                    assert bound.arguments["w1"].data_ptr()==b.data_ptr()
                ids=bound.arguments["topk_ids"].detach().cpu()
                hits=Counter(ids.flatten().tolist())
                which=self.spec.get("experts") or sorted(hits,key=lambda x:(-hits[x],x))[:self.spec["select"]]
                selected=[]
                for e in which:
                    if not hits[e]:continue
                    for p in self.spec["parts"]:
                        view={"w2":a[e,:self.spec["rows"]],"w13":b[e],"w1":b[e,:1024],"w3":b[e,1024:]}[p]
                        selected.append((f"L{idx}-E{e}-{p}",view,hits[e],0))
                return self.invoke(idx,ids.tolist(),selected,lambda:original(*args,**kwargs))
            fused.fused_experts_impl=routed
            binding={"w2":list(a.shape),"w13":list(b.shape),"baseline":sha(raw(layers[next(iter(layers))][1][30,:8]))}
        binding["class"]=type(model).__module__
        put(self.root/"binding.json",binding)

    def invoke(self,layer,routes,selected,consumer):
        call={"layer":layer,"routes":routes,"parts":[]}
        self.phase["calls"].append(call)
        torch.cuda.synchronize()
        for key,view,hits,base in selected:
            assert view.is_cuda and view.is_contiguous() and view.dtype==torch.float16
            gen=(view.data_ptr(),view.untyped_storage()._cdata)
            fresh=key not in self.objects
            if fresh:
                image=raw(view)
                ctx=None
                if self.mode in ("timing_only","ram_store","ssd_store"):
                    cfg=dict(self.info["cfg"])
                    if cfg.get("data_mode")!=self.mode:
                        raise ValueError("job and source modes differ")
                    if self.mode=="timing_only":
                        if "store_path" in cfg:
                            raise ValueError("resident read cannot request a store")
                    else:
                        cfg["store_path"]=str(self.dest/key)
                    cfg["workload"]=dict(cfg["workload"],bytes=len(image),object=key,global_base=base)
                    ctx=self.lib.ra_live_open(image,len(image),json.dumps(cfg).encode())
                    if not ctx:raise RuntimeError(self.lib.ra_live_read(None,None))
                self.objects[key]=(gen,view.clone(),image,ctx)
            previous,ready,image,ctx=self.objects[key]
            assert gen==previous and raw(view)==image
            part=dict(key=key,base=base,hits=hits,sha=sha(image),size=len(image),fresh=fresh)
            if self.mode!="native":
                if self.mode!="timing_only":view.zero_()
                if self.mode=="ready":view.copy_(ready)
                elif ctx:
                    torch.cuda.synchronize()
                    r=json.loads(self.lib.ra_live_read(ctx,view.data_ptr()))
                    if "error" in r:raise RuntimeError(r["error"])
                    resident=self.mode=="timing_only"
                    if (r["bytes"]!=len(image) or r["failed"] or r["resident"]!=resident or
                        r["data_mode"]!=self.mode or r["h2d"]!=(0 if resident else len(image)) or
                        bool(r["data"]["external_read_bytes"])==resident):
                        raise RuntimeError("incorrect online delivery")
                    assert not any(r["data"][k] for k in ("host_failures","outstanding_tickets","outstanding_attempts"))
                    part["source"]=r
                else:
                    assert self.mode=="poison"
                    if self.job["kind"]=="tiny":view.fill_(0.25)
                    else:view.copy_(-ready)
                if self.mode!="poison":assert raw(view)==image
            call["parts"].append(part)
        result=consumer()
        call["consumer"]=sha(raw(result))
        if self.mode=="poison":
            for key,view,*_ in selected:view.copy_(self.objects[key][1])
            torch.cuda.synchronize()
        return result

    def execute_model(self,scheduler_output):
        if not scheduler_output.total_num_scheduled_tokens:return super().execute_model(scheduler_output)
        if scheduler_output.scheduled_new_reqs:
            self.info=json.loads((self.root/"trial.json").read_text())
            self.spec=self.info["spec"]
            self.mode=self.info["mode"]
            if self.mode not in ("native","ready","poison","timing_only","ram_store","ssd_store"):
                raise ValueError("unsupported online mode")
            if self.objects and self.mode!=self.bound_mode:
                raise ValueError("mode changed during an active session")
            self.bound_mode=self.mode
            self.dest=self.root/self.spec["name"]/self.mode
            self.epoch=self.valid_positions=0
            self.request_id=scheduler_output.scheduled_new_reqs[0].req_id
            assert not self.objects or self.info.get("resume")
        self.epoch+=1
        self.valid_positions+=scheduler_output.num_scheduled_tokens[self.request_id]
        self.phase={"epoch":self.epoch,"calls":[],"positions":self.valid_positions}
        result=super().execute_model(scheduler_output)
        logits=self.model_runner.execute_model_state.logits
        if logits.shape[0]!=1 or not torch.isfinite(logits).all():raise RuntimeError("invalid full logits")
        (self.dest/f"logits-{self.epoch}.bin").write_bytes(raw(logits))
        self.phase["logits_shape"]=list(logits.shape)
        # Canonicalize only the live logical positions of the request.
        blocks=self.model_runner.requests[self.request_id].block_ids[0]
        bs=self.vllm_config.cache_config.block_size
        kv=[]
        for layer in self.model_runner.get_model().model.layers:
            entry=layer.self_attn.attn.kv_cache
            cache=entry if isinstance(entry,torch.Tensor) else entry[0]
            if cache.ndim!=5 or cache.shape[0]!=2:raise RuntimeError("unsupported KV layout")
            n=self.valid_positions
            order=torch.tensor(blocks[:(n+bs-1)//bs],device=cache.device,dtype=torch.long)
            kv.append(cache.index_select(1,order).flatten(1,2)[:,:n])
        state=raw(torch.stack(kv))
        self.phase["kv"]=sha(state)
        if self.spec["tokens"]<=8 or self.epoch==self.spec["tokens"]:
            (self.dest/f"kv-{self.epoch}.bin").write_bytes(state)
        put(self.dest/f"phase-{self.epoch}.json",self.phase);self.phase=None
        if self.epoch==self.spec["tokens"] and not self.info.get("keep"):
            for _,_,_,ctx in self.objects.values():
                if ctx:self.lib.ra_live_close(ctx)
            self.objects.clear()
        return result
