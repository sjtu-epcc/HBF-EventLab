"""Physical/semantic binding for OLMoE W2 and independent CPU projection oracles."""
import hashlib
from pathlib import Path
import numpy as np
from src.adapters.vllm.common import canonical, expect, read
CAP="vllm.olmoe_w2_f16_rowblock_serial.v1"
ROOT_KEY="model.layers.0.mlp.experts.w2_weight"
REV="6d84c48581ece794365f2b8e9cfb043c68ade9c5"
SHAPE=(64,2048,1024)
STRIDE=(2097152,1024,1)
def selected_expert(ids):
    counts=np.bincount(np.asarray(ids).reshape(-1),minlength=64)
    return min((int(n),i) for i,n in enumerate(counts) if n)[1]

def bind(weight,expert,content,root_id):
    expect(tuple(weight.shape)==SHAPE and tuple(weight.stride())==STRIDE and str(weight.dtype)=="torch.float16"
           and weight.storage_offset()==0 and weight.untyped_storage().nbytes()==268435456 and weight.is_cuda,"UNSUPPORTED_W2_LAYOUT")
    off=expert*4194304
    sub=weight[expert,:8,:]
    expect(0<=expert<64 and sub.data_ptr()==weight.data_ptr()+off and sub.is_contiguous(),"SUBRANGE_IDENTITY_MISMATCH")
    spec={"schema":"storage_subrange_v1","root_key":ROOT_KEY,"root_storage_id":root_id,"root_valid_bytes":"268435456","root_logical_base":"0",
          "root_byte_offset":str(off),"expert":str(expert),"range_bytes":"16384","generation":"1","content_sha256":content}
    return {"range":spec,"storage":canonical(spec),"columns":"1024","valid":"16384","logical":str(off),"generation":"1",
            "root_base":str(weight.data_ptr()),"base":str(sub.data_ptr())}

def valid_scope_view(t,binding,intersect):
    start=int(binding["base"]);stop=start+16384
    if t.untyped_storage().data_ptr()!=int(binding["root_base"]):return False
    if t.is_contiguous():
        inside=t.data_ptr()<stop and start<t.data_ptr()+t.numel()*t.element_size()
        return inside==intersect
    return False

def complement(root,body,head,cache,ids,masked,e):
    expect(tuple(root.shape)==SHAPE and tuple(root.stride())==STRIDE and not root.storage_offset(),"ROOT_LAYOUT_MISMATCH")
    expect(tuple(body.shape)==(64,2040,1024) and body.data_ptr()==root.data_ptr()+16384 and tuple(body.stride())==STRIDE,"BODY_RANGE_OVERLAP")
    expect(tuple(head.shape)==(64,8,1024) and head.data_ptr()==root.data_ptr() and tuple(head.stride())==STRIDE,"HEAD_RANGE_MISMATCH")
    expect(tuple(cache.shape)[1:]==(8,2048) and tuple(cache.stride())==(16384,2048,1),"OUTPUT_STRIDE_MISMATCH")
    expect(np.array_equal(masked,np.where(ids==e,-1,ids)) and not np.any(masked==e),"NATIVE_HEAD_INCLUDES_SELECTED")

def check_fp64(observed,reference,abs_sum,n,ref_terms=1025):
    obs=np.asarray(observed,dtype=np.float64)
    expect(obs.shape==reference.shape and np.isfinite(obs).all() and np.isfinite(reference).all(),"NONFINITE_OR_SHAPE_MISMATCH")
    def gamma(k,eps):return k*eps/(1-k*eps)
    err=(gamma(n,2**-24)+gamma(ref_terms,2**-53))*abs_sum
    magnitude=np.abs(reference)+err
    expect(np.all(magnitude<=65504),"FP16_FINITE_INTERVAL_EXCEEDED")
    spacing=np.maximum(2.**-24,np.exp2(np.floor(np.log2(np.maximum(magnitude,2.**-24)))-10))
    delta=np.abs(obs-reference);b=err+spacing
    expect(np.all(delta<=b),"FP64_PROJECTION_BOUND_EXCEEDED")
    return {"elements":int(obs.size),"max_error":float(delta.max(initial=0)),"max_error_over_bound":float((delta/b).max(initial=0))}

def selected_math(weight,activ,route,q,out):
    ww=np.asarray(weight,dtype=np.float64);xx=np.asarray(activ,dtype=np.float64);cc=np.asarray(route,dtype=np.float64)
    work=xx[:,None,:]*ww[None,:,:]
    ref=work.sum(-1)*cc[:,None];s=np.abs(work).sum(-1)*np.abs(cc[:,None])
    return check_fp64(out,ref,s,40)

def merge_math(cache,out):
    v=cache.astype(np.float64)
    return check_fp64(out,v.sum(1),np.abs(v).sum(1),8,9)

def load_selected_source(model_dir,expert):
    from safetensors import safe_open
    import torch
    key=f"model.layers.0.mlp.experts.{expert}.down_proj.weight"
    index=read(Path(model_dir)/"model.safetensors.index.json")
    with safe_open(str(Path(model_dir)/index["weight_map"][key]),framework="pt",device="cpu") as f:
        subset=f.get_slice(key)[:8,:].to(torch.float16).contiguous().numpy()
    return subset,hashlib.sha256(subset.tobytes()).hexdigest(),key
