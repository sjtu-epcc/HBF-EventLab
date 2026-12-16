"""Split the installed vLLM W2 call, keeping the router, W13, activation and native merge."""
import hashlib
import inspect
import types
from pathlib import Path

import numpy as np
import torch
from src.adapters.vllm.common import expect
from .range import STRIDE,complement,selected_expert,selected_math,merge_math


def clone(fn,**globals_):
    copied=types.FunctionType(fn.__code__,dict(fn.__globals__,**globals_),fn.__name__,fn.__defaults__,fn.__closure__)
    copied.__kwdefaults__=fn.__kwdefaults__
    return copied


class KernelReceipt:
    def __init__(self,kernel,directory):
        self.kernel=kernel;self.directory=directory;self.proof=None
    def __getitem__(self,grid):
        def call(*args,**kwargs):
            executable=self.kernel[grid](*args,**kwargs)
            asm=executable.asm
            self.directory.mkdir(parents=True,exist_ok=True)
            products={}
            for typ in ("ptx","cubin","ttir"):
                raw=asm[typ];raw=raw.encode() if isinstance(raw,str) else raw
                digest=hashlib.sha256(raw).hexdigest()
                path=self.directory/(digest+"."+typ)
                if not path.exists():path.write_bytes(raw)
                products[typ]=digest
            self.proof={"name":executable.name,"products":products,"cuda_function":str(executable.function),
                        "source":hashlib.sha256(self.kernel.src.encode()).hexdigest()}
            return executable
        return call


class Partition:
    def __init__(self,session,upstream):
        self.s=session;self.fm=upstream
        self.original=upstream.invoke_fused_moe_kernel
    def apply(self,ids,coeff,thunk,*args,**kwargs):
        self.ids=ids;self.coeff=coeff
        self.called=0;self.merged=0
        result=thunk(*args,**kwargs)
        expect(self.called==self.merged==1,"W2_OR_MERGE_DISPATCH_GAP")
        return result
    def invoke(self,*args,**kwargs):
        s=self.s; fm=self.fm
        shape=inspect.signature(self.original).bind(*args,**kwargs)
        shape.apply_defaults()
        a=shape.arguments;w=a["B"]
        if w.data_ptr()!=s.root_weight.data_ptr():return self.original(*args,**kwargs)
        expect(self.called==0 and a["top_k"]==1 and a["mul_routed_weight"] and not any(a[k] for k in
               ("use_fp8_w8a8","use_int8_w8a8","use_int8_w8a16","use_int4_w4a16","B_bias","B_scale","A_scale","B_zp","block_shape")),
               "UNSUPPORTED_NATIVE_MOE_CONFIGURATION")
        self.called+=1
        x=a["A"];out=a["C"];ids=self.ids;coeff=a["topk_weights"]
        expect(ids.shape==coeff.shape==(len(s.phase["inputs"]),8) and ids.dtype in (torch.int32,torch.int64)
               and coeff.dtype==torch.float32 and coeff.data_ptr()==self.coeff.data_ptr() and x.dtype==out.dtype==w.dtype==torch.float16,"MOE_TENSOR_CONTRACT")
        host_ids=ids.detach().cpu().numpy()
        if s.expert is None:s.resolve(selected_expert(host_ids))
        e=s.expert
        q=np.flatnonzero(host_ids.ravel()==e).tolist()
        s.phase["q"]=q
        self.q=q;self.x=x;self.out=out;self.route=coeff
        body=w[:,8:,:];head=w[:,:8,:];desc=a["expert_ids"];masked=torch.where(desc==e,-1,desc)
        padded=int(a["num_tokens_post_padded"].item());block=a["config"]["BLOCK_SIZE_M"];nb=(padded+block-1)//block
        desc_cpu=desc[:nb].cpu().numpy();masked_cpu=masked[:nb].cpu().numpy()
        sort_cpu=a["sorted_token_ids"][:padded].cpu().numpy()
        expect(padded%block==0 and len(desc_cpu)==nb and int(sort_cpu.min(initial=0))>=0,"INVALID_SORTED_ROUTE")
        valid=[]
        for ix,expert in enumerate(desc_cpu):
            for slot in sort_cpu[ix*block:(ix+1)*block]:
                if int(slot)<ids.numel():
                    expect(int(host_ids.flat[int(slot)])==int(expert),"SORTED_ROUTE_MISMATCH");valid.append(int(slot))
        expect(sorted(valid)==list(range(ids.numel())),"ROUTE_COVERAGE_GAP")
        complement(w,body,head,out,desc_cpu,masked_cpu,e)
        s.phase["dispatch"]={"q":q,"expert":e,"descriptor":desc_cpu.tolist(),"head_descriptor":masked_cpu.tolist(),
                         "sorted":sort_cpu.tolist(),"padded":padded,"block_m":block,"root":str(w.data_ptr()),
                         "body":str(body.data_ptr()),"head":str(head.data_ptr()),"weight_stride":list(w.stride()),
                         "body_shape":list(body.shape),"head_shape":list(head.shape),"cache_stride":list(out.stride()),
                         "actual_topk_ids_dtype":str(ids.dtype),"modules":{}}
        ids32=ids.to(dtype=torch.int32).contiguous()
        scratch=torch.empty((8,32),device=w.device,dtype=torch.float32)
        def invoke(label,b,c,d):
            tap=KernelReceipt(fm.fused_moe_kernel,s.reqdir/"triton")
            fn=clone(self.original,fused_moe_kernel=tap)
            fn(**dict(a,B=b,C=c,expert_ids=d))
            expect(tap.proof is not None,"NATIVE_KERNEL_UNATTESTED")
            s.phase["dispatch"]["modules"][label]=tap.proof
        if s.kind=="stock":
            invoke("stock",w,out,desc)
        else:
            invoke("body",body,out[:,:,8:],desc)
            invoke("head",head,out[:,:,:8],masked)
        s.end_window("prefix")
        if s.serial:
            pointer=lambda t:str(t.data_ptr())
            s.phase["projection"]=s.serial.call("project",storage=s.bound["storage"],generation=s.bound["generation"],
                     weight=s.bound["base"],activation=pointer(x),ids=pointer(ids32),route=pointer(coeff),scratch=pointer(scratch),
                     output=pointer(out),stream=str(torch.cuda.current_stream().cuda_stream),q=list(map(str,q)))
        selected=out.view(-1,2048)[q,:8].contiguous()
        captured=s.capture("selected",selected)
        s.capture("routes",ids);s.capture("coefficients",coeff);s.capture("selected_inputs",x[q].contiguous())
        s.phase["selected_math"]=selected_math(s.cpu_weight,x[q].detach().cpu().numpy(),
            coeff.flatten()[q].detach().cpu().numpy(),q,captured) if q and s.kind!="stock" else None
        self.cpu_cache=out.detach().cpu().contiguous().numpy().copy()
        if getattr(s,"fixture",False):s.capture("cache3",out);s.capture("cache2",x)
        torch.cuda.synchronize()
        s.start_window("merge")
    def moe_sum(self,cache,out):
        expect(self.called==1 and self.merged==0 and cache.data_ptr()==self.out.data_ptr(),"EARLY_MOE_SUM")
        self.merged+=1
        self.fm.ops.moe_sum(cache,out)
        self.s.end_window("merge")
        result=self.s.capture("moe_sum",out)
        self.s.phase["merge_math"]=merge_math(self.cpu_cache,result)
        self.s.start_window("suffix_model")


def install(worker):
    import importlib
    fm=importlib.import_module("vllm.model_executor.layers.fused_moe.fused_moe")
    upstream=fm.fused_experts_impl
    hook=Partition(worker,fm)
    class Ops:
        def __getattr__(self,name):return hook.moe_sum if name=="moe_sum" else getattr(fm.ops,name)
    body=clone(upstream,invoke_fused_moe_kernel=hook.invoke,ops=Ops())
    signature=inspect.signature(upstream)
    def routed(*args,**kwargs):
        a=signature.bind(*args,**kwargs);a.apply_defaults()
        x=a.arguments
        if worker.phase is None or x["w2"].data_ptr()!=worker.root_weight.data_ptr():return upstream(*args,**kwargs)
        expect(x["activation"]=="silu" and not x["apply_router_weight_on_input"] and x["expert_map"] is None,"NATIVE_DISPATCH_GAP")
        return hook.apply(x["topk_ids"],x["topk_weights"],body,*args,**kwargs)
    fm.fused_experts_impl=routed
    return {"layer":type(worker.layer).__qualname__,"quant_method":type(worker.layer.quant_method).__qualname__,
            "upstream_module":upstream.__module__,"function":upstream.__qualname__,
            "source":hashlib.sha256(inspect.getsource(upstream).encode()).hexdigest(),
            "kernel":hashlib.sha256(fm.fused_moe_kernel.src.encode()).hexdigest()}
