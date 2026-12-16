"""Call the narrow CUDA bridge in the actual worker thread."""
import ctypes as ct
import json
import os
from pathlib import Path

from .common import CAP, expect


class Args(ct.Structure):
    _fields_=[("version",ct.c_uint32),("size",ct.c_uint32),("json",ct.c_char_p)]


class Tensors(ct.Structure):
    _fields_=[("version",ct.c_uint32),("size",ct.c_uint32),("weight",ct.c_void_p),("ids",ct.c_void_p),
              ("output",ct.c_void_p),("stream",ct.c_void_p),("tokens",ct.c_uint64),("columns",ct.c_uint64),
              ("generation",ct.c_uint64),("storage",ct.c_char_p)]


class Bridge:
    def __init__(self, env):
        if os.name == "nt":
            self.dll_dirs=[os.add_dll_directory(str(Path(env[k]["path"]).parent)) for k in ("bridge","toolkit_cudart","cupti")]
        self.lib=ct.CDLL(env["bridge"]["path"])
        self.session=ct.c_void_p()
        output=ct.POINTER(ct.c_char_p)
        self.open_fn=self.function("open",[ct.POINTER(Args),ct.POINTER(ct.c_void_p),output])
        self.call_fn=self.function("call",[ct.c_void_p,ct.POINTER(Args),output])
        self.embed_fn=self.function("embedding",[ct.c_void_p,ct.POINTER(Tensors),output])
        self.close_fn=self.function("close",[ct.c_void_p,output])
        self.offline_fn=self.function("offline",[ct.POINTER(Args),output])

    def function(self, name, args):
        fn=getattr(self.lib,"gpu_ra_cuda_"+name+"_v1")
        fn.argtypes=args
        fn.restype=ct.c_int
        return fn

    @staticmethod
    def invoke(fn,*args):
        result=ct.c_char_p()
        code=fn(*args,ct.byref(result))
        returned=json.loads(result.value) if result.value else {"error":"empty bridge response"}
        if code:
            raise ValueError(returned.get("error",str(returned)))
        return returned

    @staticmethod
    def args(data):
        return Args(1,ct.sizeof(Args),json.dumps(data,separators=(",",":")).encode())

    def offline(self,op,**args):
        return self.invoke(self.offline_fn,ct.byref(self.args(dict(op=op,**args))))

    def open(self,config):
        self.module=self.invoke(self.open_fn,ct.byref(self.args(config)),ct.byref(self.session))
        return self.module

    def call(self,op,**args):
        return self.invoke(self.call_fn,self.session,ct.byref(self.args(dict(op=op,**args))))

    def embedding(self,weight,ids,out,stream,storage,generation):
        import torch
        expect(weight.dtype==out.dtype==torch.float16 and ids.dtype==torch.int64,"TENSOR_DTYPE_MISMATCH")
        expect(weight.is_cuda and weight.device==ids.device==out.device and
               weight.is_contiguous() and ids.is_contiguous() and out.is_contiguous(),"TENSOR_LAYOUT_MISMATCH")
        expect(weight.ndim==2 and ids.ndim==1 and out.shape==(len(ids),weight.shape[1]),"TENSOR_SHAPE_MISMATCH")
        tensors=Tensors(1,ct.sizeof(Tensors),weight.data_ptr(),ids.data_ptr(),out.data_ptr(),stream.cuda_stream,
                        len(ids),weight.shape[1],generation,storage.encode())
        return self.invoke(self.embed_fn,self.session,ct.byref(tensors))

    def close(self):
        if self.session.value:
            self.invoke(self.close_fn,self.session)
            self.session=ct.c_void_p()


def make_plan(bridge,identity,binding,phase_inputs,media,windows):
    phases=[]
    boundaries=[]
    for epoch,tokens in enumerate(phase_inputs,1):
        args={k:binding[k] for k in ("storage","columns","valid","generation")}
        tile_list=bridge.offline("tiles",epoch=str(epoch),tokens=list(map(str,tokens)),**args)
        phases.append({"epoch":str(epoch),"storage":binding["storage"],"tokens":list(map(str,tokens)),"tiles":tile_list})
        if windows: boundaries.append(f"{epoch}/prefix")
        boundaries.extend(t["id"] for t in tile_list)
        if windows: boundaries.extend(f"{epoch}/{w}" for w in ("model","sampling","tail"))
    return {"schema":"gpu_ra.vllm_target_plan.v1","framework":"vllm","status":"NEEDS_CALIBRATION","capability":CAP,
            **{k:binding[k] for k in ("storage","columns","valid","logical","generation")},
            "identity":identity,"media":media,"tile_plan":phases,"boundaries":boundaries}
