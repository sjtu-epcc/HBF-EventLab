"""Inspect the loaded worker parameter allocations, including exact selected aliases."""
import hashlib
from collections import defaultdict

import torch
from safetensors import safe_open

from .common import WEIGHT,expect


def raw_bytes(t):
    return t.detach().cpu().contiguous().view(torch.uint8).numpy().tobytes()


def collect(model,env,bridge):
    pairs=list(model.named_parameters(remove_duplicate=False))
    selected=dict(pairs)[WEIGHT]
    s=selected.untyped_storage()
    key=(s.data_ptr(),s.nbytes())
    expect(selected.device==torch.device("cuda:0") and selected.dtype==torch.float16 and selected.is_contiguous() and
           list(selected.shape)==[32000,2048] and list(selected.stride())==[2048,1] and selected.storage_offset()==0 and
           key[1]==131072000,"SELECTED_LAYOUT_MISMATCH")
    head=model.lm_head.weight.untyped_storage()
    expect(head.data_ptr()+head.nbytes()<=key[0] or key[0]+key[1]<=head.data_ptr(),"LM_HEAD_OVERLAP")
    groups=defaultdict(list)
    for name,tensor in pairs+list(model.named_buffers(remove_duplicate=False)):
        if not tensor.is_cuda or not tensor.numel():continue
        alloc=tensor.untyped_storage()
        if name not in dict(pairs) and (alloc.data_ptr(),alloc.nbytes())!=key:continue
        groups[(alloc.data_ptr(),alloc.nbytes())].append((name,tensor))
    with safe_open(env["model_files"]["model.safetensors"]["path"],framework="pt",device="cpu") as handle:
        original=handle.get_tensor(WEIGHT)
    expect(original.dtype==torch.bfloat16,"CHECKPOINT_DTYPE_MISMATCH")
    oracle=original.to(torch.float16).contiguous()
    runtime_hash=hashlib.sha256(raw_bytes(selected)).hexdigest()
    expect(hashlib.sha256(raw_bytes(oracle)).hexdigest()==runtime_hash,"LOADED_WEIGHT_BYTES_MISMATCH")
    records=[]
    for (base,valid),aliases in groups.items():
        root=WEIGHT if (base,valid)==key else min(n for n,_ in aliases)
        origin={"layout":"loaded_allocation_metadata_v1","logical_key":root,
                "valid_bytes":str(valid),"checkpoint_identity":env["checkpoint_identity"]}
        if root==WEIGHT:
            origin.update(layout="loaded_weight_bytes_v1",tensor_key=WEIGHT,checkpoint_dtype="bfloat16",
                          runtime_dtype="float16",runtime_content_sha256=runtime_hash,
                          transform_id="vllm.load_weights.bf16_to_f16/"+env["vllm_hooks"]["model_executor/models/llama.py"]["sha256"],
                          shape=["32000","2048"],strides_bytes=["4096","2"])
        for name,t in aliases:
            z=t.element_size()
            extent=z+sum((n-1)*stride*z for n,stride in zip(t.shape,t.stride()))
            records.append({"name":name,"root_key":root,"base":str(base),"valid":str(valid),"origin":origin,
                            "generation":"1","dtype":{torch.float16:"f16",torch.float32:"f32"}.get(t.dtype,str(t.dtype)),
                            "offset":str(t.storage_offset()*z),"extent":str(extent),"shape":list(map(str,t.shape)),
                            "strides":[str(i*z) for i in t.stride()],"contiguous":t.is_contiguous()})
    inventory=bridge.offline("inventory",model=env["checkpoint_identity"],views=records,selected=WEIGHT)
    root,=[r for r in inventory["logical"]["storages"] if r["canonical_key"]==WEIGHT]
    binding={"storage":root["storage_id"],"base":str(selected.data_ptr()),"generation":"1","valid":root["valid_bytes"],
             "logical":root["logical_base"],"columns":"2048"}
    return inventory,binding,oracle
