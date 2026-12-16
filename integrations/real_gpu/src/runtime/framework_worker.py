"""In-process vLLM worker hooks for a configured embedding or routed W2 row range."""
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
        selection=self.job["selection"]
        self.kind=selection["kind"]
        self.module=model.get_submodule(selection["module"])
        root=getattr(self.module,selection["parameter"])
        self.first=int(selection["first_row"]);self.count=int(selection["rows"])
        if self.kind=="routed_w2":
            self.expert=int(selection["expert"])
            if root.ndim!=3 or not 0<=self.expert<root.shape[0]:raise ValueError("invalid routed expert binding")
            weight=root[self.expert]
        elif self.kind=="embedding":
            if root.ndim!=2:raise ValueError("invalid embedding binding")
            weight=root
        else:raise ValueError("unsupported semantic consumer")
        if not (weight.is_cuda and weight.dtype==torch.float16 and 0<=self.first<self.first+self.count<=weight.shape[0]):
            raise ValueError("invalid CUDA row range")
        self.view=weight.narrow(0,self.first,self.count)
        if not self.view.is_contiguous():raise ValueError("noncontiguous selected weight")
        self.image=raw(self.view)
        (self.root/"live-selected.fp16").write_bytes(self.image)
        if self.job.get("image_sha256") and sha(self.image)!=self.job["image_sha256"]:
            raise ValueError("checkpoint and live allocation disagree")
        self.generation=(self.view.data_ptr(),self.view.untyped_storage()._cdata)
        self.transfer=torch.cuda.Stream(device=self.view.device)
        self.phase=None;self.session=None;self.mode=None;self.epoch=0
        if self.kind=="embedding":
            original=self.module.quant_method.embedding
            def embedding(layer,ids):
                if self.phase is None:return original(layer,ids)
                actual=ids.detach().cpu().tolist()
                hit=sum(self.first<=int(x)<self.first+self.count for x in actual)
                return self.selected_call(hit,lambda:original(layer,ids),actual)
            # Each selected module owns its override; other embeddings keep their original method.
            import copy
            method=copy.copy(self.module.quant_method);method.embedding=embedding;self.module.quant_method=method
        else:
            fused=importlib.import_module("vllm.model_executor.layers.fused_moe.fused_moe")
            original=fused.fused_experts_impl
            signature=inspect.signature(original)
            def routed(*args,**kwargs):
                if self.phase is None:return original(*args,**kwargs)
                bound=signature.bind(*args,**kwargs);bound.apply_defaults()
                if bound.arguments["w2"].data_ptr()!=root.data_ptr():return original(*args,**kwargs)
                ids=bound.arguments["topk_ids"].detach().cpu()
                hits=int((ids==self.expert).sum().item())
                return self.selected_call(hits,lambda:original(*args,**kwargs),ids.tolist())
            fused.fused_experts_impl=routed
        put(self.root/"binding.json",{"selection":selection,"shape":list(root.shape),"strides":list(root.stride()),
            "selected_bytes":len(self.image),"sha256":sha(self.image),"device":str(self.view.device),"dtype":str(root.dtype),
            "actual_framework":type(model).__module__,"model_config":str(type(model).__name__)})

    def selected_call(self,hits,consumer,actual_ids):
        if self.generation!=(self.view.data_ptr(),self.view.untyped_storage()._cdata):
            raise RuntimeError("selected allocation generation changed")
        self.phase["routes" if self.kind=="routed_w2" else "ids"]=actual_ids
        self.phase["hits"]+=hits
        if not hits:return consumer()
        # Only the selected range is changed. Wait before modifying memory visible on another stream.
        torch.cuda.synchronize()
        if self.mode!="native":
            if self.mode=="partial":
                if self.kind=="embedding":self.view[:self.count//2].fill_(-0.25)
                else:self.view[:self.count//2].neg_()
            elif self.mode=="flip":
                if self.kind=="embedding":self.view.fill_(0.25)
                else:self.view.neg_()
            elif self.mode=="poison":
                self.view.fill_(0.25)
            elif self.job.get("warp_engine"):
                # Opt-in: the online gate writes the live W2 view only after
                # the existing router reported a hit. No second CPU restore.
                reads=self.session.deliver(self.view.data_ptr())
                if raw(self.view)!=self.image:
                    raise RuntimeError("concurrent handoff changed the selected image")
                self.delivered_h2d_bytes+=sum(row["h2d_bytes"] for row in reads)
                self.phase["reads"].extend(reads)
            else:
                ticket=self.session.submit(0,len(self.image));assert ticket
                at,ok,data=self.session.resolve(ticket,len(self.image))
                if not ok or len(data)!=len(self.image):raise RuntimeError("incomplete Host or source selection")
                if self.cycle==2 and getattr(self,"v2",False):
                    if raw(self.view)!=self.image:raise RuntimeError("V1 was not resident")
                    self.phase["stale_v1"]=True
                else:self.view.fill_(0.25)
                self.transfer.wait_stream(torch.cuda.current_stream())
                source=torch.frombuffer(bytearray(data),dtype=torch.float16).reshape(self.view.shape).pin_memory()
                event=torch.cuda.Event()
                with torch.cuda.stream(self.transfer):
                    self.view.copy_(source,non_blocking=True);event.record()
                event.synchronize()
                self.delivered_h2d_bytes+=len(data)
                self.phase["reads"].append({"ticket":ticket,"target_data_ready_ps":at,"h2d_bytes":len(data),
                    "copy_complete":event.query()})
        result=consumer()
        self.phase["selected_output_sha256"]=sha(raw(result))
        if self.mode in ("flip","partial","poison") or self.cycle:
            torch.cuda.synchronize()
            self.view.copy_(torch.frombuffer(bytearray(self.image),dtype=torch.float16).reshape(self.view.shape))
        return result

    def execute_model(self,scheduler_output):
        if not scheduler_output.total_num_scheduled_tokens:return super().execute_model(scheduler_output)
        if scheduler_output.scheduled_new_reqs:
            info=json.loads((self.root/"trial.json").read_text())
            self.mode=info["mode"];self.dest=self.root/self.mode;self.epoch=0
            self.delivered_h2d_bytes=0
            self.request_id=scheduler_output.scheduled_new_reqs[0].req_id
            self.valid_positions=0
            self.cycle=info.get("cycle",0)
            self.keep_session=info.get("keep_session",False)
            resume=info.get("resume_session",False)
            if (resume or self.keep_session) and (info.get("contract")!="versioned_region_v2" or self.cycle not in range(1,5)):
                raise RuntimeError("unexpected persistent consumer contract")
            if bool(self.session)!=bool(resume):raise RuntimeError("unexpected live session")
            if self.mode in ("ram_store","ssd_store") or self.cycle:
                cfg=info["config"]
                cfg["workload"]["bytes"]=len(self.image)
                put(self.dest/"session.json",cfg)
                self.v2=info.get("contract")=="versioned_region_v2"
                if self.v2:
                    from versioned_region import VersionedRegion
                    if resume:
                        if cfg!=self.live_config:raise RuntimeError("live binding changed")
                        current,_=self.session.state()
                        if self.cycle not in (current,current+1):raise RuntimeError("version skipped or rewound")
                    else:
                        self.live_config=cfg
                        self.session=VersionedRegion(self.job["library"],cfg,self.image)
                        current=1
                    half=(self.count//2)*(len(self.image)//self.count)
                    if current<2<=self.cycle:
                        replacement=bytearray(self.image)
                        if self.kind=="embedding":replacement=bytearray(b"\x00\x34"*(len(self.image)//2))
                        else:replacement[1::2]=bytes(x^128 for x in replacement[1::2])
                        self.session.replace(bytes(replacement))
                    if current<3<=self.cycle:
                        if self.kind=="embedding":
                            self.session.replace(b"\x00\xb4"*(half//2)+self.image[half:])
                        else:self.session.replace(self.image[half:],half)
                    if current<4 and self.cycle==4:self.session.replace(self.image)
                elif self.job.get("warp_engine"):
                    from concurrent_read import WarpSession
                    if self.kind!="routed_w2" or self.cycle or self.view.numel()!=8192:
                        raise ValueError("expected immutable 16 KiB W2 selection")
                    self.session=WarpSession(self.job["library"],cfg,self.image)
                else:self.session=Session(self.job["library"],self.dest/"session.json",self.image)
                if self.cycle and not self.v2:
                    replacement=bytearray(self.image)
                    if self.kind=="embedding":
                        replacement=bytearray(b"\x00\x34"*(len(self.image)//2))  # FP16 +0.25
                    else:
                        replacement[1::2]=bytes(x^128 for x in replacement[1::2])
                    self.session.replace(bytes(replacement))
                    if self.cycle==3:self.session.replace(self.image)
        self.epoch+=1
        self.valid_positions+=scheduler_output.num_scheduled_tokens[self.request_id]
        self.phase={"epoch":self.epoch,"hits":0,"reads":[]}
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
            kv.append(torch.stack([cache[:,blocks[i//bs],i%bs] for i in range(self.valid_positions)],dim=1))
        (self.dest/f"kv-{self.epoch}.bin").write_bytes(raw(torch.stack(kv)))
        put(self.dest/f"phase-{self.epoch}.json",self.phase);self.phase=None
        if self.epoch==self.job["tokens"] and self.session:
            stats=self.session.stats()
            stats["media_statistics"]["delivered_h2d_bytes"]=self.delivered_h2d_bytes
            put(self.dest/"source.json",stats)
            if not self.keep_session:
                self.session.__exit__(None,None,None);self.session=None
        return result
