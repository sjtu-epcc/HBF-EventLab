"""vLLM append, spill and restore the live first-layer TinyLlama KV before each decode."""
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
        self.session=None
        weight=self.model_runner.get_model().get_submodule("model.embed_tokens").weight
        checks={}
        for name,ids in (("original",range(100,108)),("current",self.job["prompt"])):
            x=weight[torch.tensor(list(ids),device=weight.device)]
            assert x.dtype==torch.float16 and torch.isfinite(x).all()
            checks[name]=x.count_nonzero(dim=1).tolist()
        put(self.root/"input-rows.json",checks)
        assert not any(checks["original"]) and all(checks["current"])
    def cache(self,layer):
        item=layer.self_attn.attn.kv_cache
        c=item if isinstance(item,torch.Tensor) else item[0]
        assert c.ndim==5 and c.shape[0]==2 and c.is_cuda and c.dtype==torch.float16
        return c
    def execute_model(self,scheduler_output):
        from versioned_region import VersionedRegion
        if not scheduler_output.total_num_scheduled_tokens:return super().execute_model(scheduler_output)
        if scheduler_output.scheduled_new_reqs:
            assert not self.session
            self.info=json.loads((self.root/"trial.json").read_text())
            self.mode=self.info["mode"];self.dest=self.root/self.mode
            self.request_id=scheduler_output.scheduled_new_reqs[0].req_id
            self.epoch=self.valid=0
            self.ready=None
            self.image=b""
        layers=self.model_runner.get_model().model.layers
        memory=self.cache(layers[0])
        generation=(memory.data_ptr(),memory.untyped_storage()._cdata)
        bs=self.vllm_config.cache_config.block_size
        self.epoch+=1
        phase={"epoch":self.epoch,"read":0}
        if self.valid:
            assert self.generation==generation
            positions=torch.arange(self.valid,device=memory.device)
            blocks=torch.tensor(self.blocks,device=memory.device)[positions//bs]
            offset=positions%bs
            live=memory[:,blocks,offset].transpose(0,1)
            if self.mode!="native":
                assert not live.count_nonzero().item()
                if self.mode=="ready":
                    memory[:,blocks,offset]=self.ready.transpose(0,1)
                if self.session:
                    ticket=self.session.submit(0,len(self.image),expected=self.epoch)
                    at,ok,data=self.session.resolve(ticket,len(self.image))
                    assert ok and data==self.image
                    source=torch.frombuffer(bytearray(data),dtype=memory.dtype).reshape(live.shape).to(memory.device)
                    memory[:,blocks,offset]=source.transpose(0,1)
                    phase.update(read=len(data),ready_ps=at)
            if self.mode!="poison":assert raw(memory[:,blocks,offset].transpose(0,1))==self.image
            torch.cuda.synchronize()
        result=super().execute_model(scheduler_output)
        logits=self.model_runner.execute_model_state.logits
        assert logits.shape[0]==1 and torch.isfinite(logits).all()
        (self.dest/f"logits-{self.epoch}.bin").write_bytes(raw(logits))
        self.generation=generation
        self.blocks=list(self.model_runner.requests[self.request_id].block_ids[0])
        self.valid+=scheduler_output.num_scheduled_tokens[self.request_id]
        kv=[]
        positions=torch.arange(self.valid,device=memory.device)
        blocks=torch.tensor(self.blocks,device=memory.device)[positions//bs]
        offset=positions%bs
        for layer in layers:kv.append(self.cache(layer)[:,blocks,offset])
        state=raw(torch.stack(kv))
        phase.update(kv=sha(state),valid=self.valid)
        if self.epoch in (1,self.job["tokens"]):(self.dest/f"kv-{self.epoch}.bin").write_bytes(state)
        current=kv[0].transpose(0,1).contiguous()
        if self.epoch==1:
            assert torch.isfinite(current).all()
            phase["prefill_nonzero"]=current.flatten(2).count_nonzero(dim=2).tolist()
            assert all(min(row)>0 for row in phase["prefill_nonzero"])
        image=raw(current)
        if self.mode!="poison":assert image.startswith(self.image)
        if self.mode=="ready":self.ready=current.clone()
        if self.mode.endswith("_store"):
            if not self.session:
                capacity=(len(image)//self.valid)*(self.valid+self.job["tokens"]-1)
                cfg=self.info["cfg"];cfg["workload"]["bytes"]=capacity
                self.session=VersionedRegion(self.job["library"],cfg,bytes(capacity))
            delta=image[len(self.image):]
            self.session.replace(delta,len(self.image))
            version,now=self.session.state()
            assert version==self.epoch+1
            phase.update(write=len(delta),write_ps=now,version=version)
        self.image=image
        if self.mode!="native":
            memory[:,blocks,offset]=0
            torch.cuda.synchronize()
        if self.epoch==self.job["tokens"] and self.session:
            ticket=self.session.submit(0,len(image))
            at,ok,data=self.session.resolve(ticket,len(image))
            assert ok and data==image
            phase["final_read"]=len(data)
            stats=self.session.stats()
            assert stats["version"]==self.epoch+1 and not stats["pending_parents"] and not stats["failed"]
            put(self.dest/"stats.json",stats)
            self.session.__exit__(None,None,None);self.session=None
        put(self.dest/f"phase-{self.epoch}.json",phase)
        return result
