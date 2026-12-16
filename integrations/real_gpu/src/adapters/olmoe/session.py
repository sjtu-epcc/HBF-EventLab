"""Runtime scope, numerical witnesses and the public tile/window plan."""
import hashlib
from pathlib import Path

from src.adapters.vllm.common import ROOT,expect,read
from .range import CAP

class Windows:
    def start_window(self,name):
        if self.serial:self.serial.call("window_begin",boundary=f"{self.epoch}/{name}")

    def end_window(self,name):
        import torch
        torch.cuda.synchronize()
        if self.serial:self.serial.call("window_end",boundary=f"{self.epoch}/{name}")

    def capture(self,name,tensor):
        data=tensor.detach().cpu().contiguous().numpy().copy()
        raw=data.tobytes();filename=f"epoch-{self.epoch}-{name}.bin"
        with (self.reqdir/filename).open("xb") as f:f.write(raw)
        self.phase["tensors"][name]={"file":filename,"bytes":str(len(raw)),"sha256":hashlib.sha256(raw).hexdigest(),
            "dtype":str(tensor.dtype),"shape":list(map(str,tensor.shape))}
        return data

def plan_for(bridge,identity,binding,stages):
    boundaries=[];phases=[]
    for i,stage in enumerate(stages,1):
        epoch=str(i);q=list(map(str,stage["q"]));tokens=list(map(str,stage["inputs"]))
        scope={k:binding[k] for k in ("range","storage","logical","valid")}
        tiles=bridge.offline("olmoe_tiles",**scope,epoch=epoch,q=q)
        phases.append({"epoch":epoch,"storage":binding["storage"],"tokens":tokens,"q":q,"tiles":tiles})
        boundaries.append(epoch+"/prefix")
        boundaries.extend(t["id"] for t in tiles)
        boundaries.extend(epoch+"/"+n for n in ("merge","suffix_model","sampling","tail"))
    n=sum(len(p["tiles"]) for p in phases);active=sum(bool(p["q"]) for p in phases);r=4*active;k=5*len(phases)
    # Header/footer and begin/end events are per record and per epoch respectively.
    events=6*n+4*r+2*active+k+2*len(phases)+2
    return {"schema":"gpu_ra.vllm_target_plan.v1","framework":"vllm","status":"NEEDS_CALIBRATION","capability":CAP,
        **{k:binding[k] for k in ("range","storage","valid","columns","logical","generation")},
        "identity":identity,"media":{k:str(v) for k,v in read(ROOT/"configs/platform-v1/ptx.json").items()},
        "tile_plan":phases,"boundaries":boundaries,"budget":{"tiles":str(n),"loads":str(32*n),"cold":str(r),
        "active_epochs":str(active),"reuse":str(n-r),"windows":str(k),"events":str(events)}}

def module_ids(phases):
    return [{k:{"name":v["name"],"source":v["source"],"products":v["products"]}
            for k,v in p["dispatch"]["modules"].items()} for p in phases]

def protect(worker):
    import torch
    from torch.utils._pytree import tree_leaves
    from torch.utils._python_dispatch import TorchDispatchMode
    views={"aten::alias","aten::detach","aten::view","aten::as_strided","aten::select","aten::slice",
           "aten::t","aten::transpose","aten::permute","aten::squeeze","aten::unsqueeze"}
    class RangeGuard(TorchDispatchMode):
        def __torch_dispatch__(self,func,types,args=(),kwargs=None):
            kwargs=kwargs or {}
            bound=worker.bound
            if not bound:return func(*args,**kwargs)
            root=int(bound["root_base"]);lo=int(bound["base"]);hi=lo+int(bound["valid"])
            touched=[t for t in tree_leaves((args,kwargs)) if isinstance(t,torch.Tensor) and t.is_cuda and
                     t.untyped_storage().data_ptr()==root and t.numel()]
            op=func._schema.name
            if touched and op in views:
                result=func(*args,**kwargs)
                expect(all(t.untyped_storage().data_ptr()==root for t in tree_leaves(result) if isinstance(t,torch.Tensor)),
                       "UNREGISTERED_DERIVED_STORAGE")
                return result
            for t in touched:
                end=t.data_ptr()+(1+sum((d-1)*s for d,s in zip(t.shape,t.stride())))*t.element_size()
                if t.data_ptr()>=hi or end<=lo:continue
                registered=(getattr(worker,"permit",False) and op in ("vllm::inplace_fused_experts","vllm::outplace_fused_experts")
                            and t is worker.root_weight)
                expect(registered,"MISSING_CONSUMER_TICKET")
            return func(*args,**kwargs)
    return RangeGuard()
