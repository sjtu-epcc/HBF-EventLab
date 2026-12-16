"""Freeze local binaries, the installed vLLM dependency and the verified model shards."""
import argparse
import json
import os
import socket
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[3]))
from src.adapters.vllm.common import ROOT,canonical,expect,product,read,write
from src.adapters.olmoe.range import CAP,REV

def main(a):
    dest=a.output;dest.mkdir(parents=True,exist_ok=False)
    if a.case:
        from src.adapters.olmoe.endpoint import capture
        old=capture(a.case,a.packages_lock,a.toolkit)
        reg={"schema":1,"runtime_path":[str(a.bin)],"adapters":{}}
        expected_host=read(a.case)["environment"]["endpoint"]
    else:
        old=read(a.previous/"environment-lock.json");reg=read(a.previous/"adapters.local.json")
        expected_host="biglittle2"
    model=read(a.model.with_suffix(".sources.json"))
    expect(model["revision"]==REV and model["index_tensor_bytes"]==13838323712,"MODEL_SOURCE_MISMATCH")
    files={n:product(a.model/n) for n in model["files"]}
    expect(all(f["sha256"]==model["files"][n]["sha256"] for n,f in files.items()),"CHECKPOINT_SHA_MISMATCH")
    pkg=Path(old["vllm_build"]["path"]).parent
    hooks={n:product(pkg/n) for n in ("model_executor/models/olmoe.py","model_executor/layers/fused_moe/fused_moe.py",
        "model_executor/layers/fused_moe/unquantized_fused_moe_method.py","model_executor/layers/fused_moe/layer.py",
        "v1/worker/gpu_model_runner.py","v1/worker/gpu_worker.py")}
    pair=read(a.pair)
    env=dict(old,model_dir=str(a.model),model_revision=REV,model_files=files,checkpoint_identity=canonical({k:v["sha256"] for k,v in files.items()}),
             pair=pair,pair_manifest=product(a.pair),bridge=product(a.bin/"libgpu_ra_cuda_bridge.so"),activity=product(a.bin/"libgpu-ra-activity.so"),
             host_cli=product(a.bin/"gpu-ra-host-cli"),moe_hooks=hooks,backend=product(ROOT/"configs/platform-v1/ptx.json"))
    basetrace=read(a.prior_trace/"header.json")
    if a.case:
        expect(product(a.prior_trace/"header.json")["sha256"]==read(a.case)["backend_profile"]["source_header_sha256"],
               "BACKEND_SOURCE_IDENTITY_MISMATCH")
    options=read(ROOT/"configs/platform-v1/ptx.json")
    expect(int(basetrace["media"]["pages_per_block"])==int(options["pages_per_block"]) and
           int(basetrace["media"]["blocks_per_bank"])==int(options["blocks_per_bank"]) and
           int(basetrace["media"]["max_events"])==int(options["max_events_per_batch"]),"BACKEND_CONFIGURATION_MISMATCH")
    env["runtime"]=dict(old["runtime"],max_model_len=64,max_num_batched_tokens=64,kv_cache_bytes=536870912,ep=False,compile_level=0)
    env["prior_backend"]={"trace_header":product(a.prior_trace/"header.json"),"media":basetrace["media"],"subtree":basetrace["eventlab_subtree"]}
    write(dest/"environment-lock.json",env);write(dest/"model-identity.json",model)
    entry=Path(__file__).with_name("cli.py")
    reg["adapters"]["vllm-moe"]={"framework":"vllm","launcher":{"executable":sys.executable,"argv_prefix":["-B",str(entry)]},
        "commands":["inventory","native-audit","plan","calibrate","run-plan"],"capabilities":{"framework":"vllm","capability":CAP},
        "products":[product(sys.executable),env["bridge"],env["activity"],env["pair_manifest"],*(m["module"] for m in pair["modules"].values()),
                    *(product(p) for p in sorted(entry.parent.glob("*.py")))]}
    reg["adapters"]["host"]={"binary":env["host_cli"]["path"],"products":[env["host_cli"]],"capabilities":{"replay":"platform_target_events_v2"}}
    write(dest/"adapters.local.json",reg)
    definition=read(ROOT/"experiments/platform-moe-001/experiment.json")
    base=definition["base_commit"]
    subprocess.run(["git","-C",ROOT,"merge-base","--is-ancestor","248476e",base],check=True)
    actual_gpu=subprocess.check_output(["nvidia-smi","--query-gpu=name,uuid,compute_cap,driver_version","--format=csv,noheader"],text=True).strip()
    expect(actual_gpu==old["gpu"] and socket.gethostname().split(".")[0]==expected_host and old["packages"]["vllm"]=="0.11.2","ENDPOINT_IDENTITY_MISMATCH")
    cli=subprocess.run(["pwsh","-NoProfile","-File",str(ROOT/"scripts/gpu-ra.ps1"),"capabilities"],capture_output=True,text=True,check=True,
                       env=dict(os.environ,GPU_RA_ADAPTERS=str(dest/"adapters.local.json")))
    caps=json.loads(cli.stdout)
    expect(any(x.get("capability")==CAP for x in caps["adapters"] if isinstance(x,dict)) and caps["default_method"]=="ptx","CAPABILITY_REGISTRATION_MISMATCH")
    write(dest/"capabilities.json",caps)
    write(dest/"environment.json",{"endpoint":socket.gethostname(),"gpu":actual_gpu,"versions":{k:old["packages"][k] for k in ("torch","triton","vllm")},
            "profile":env["runtime"],"media":env["prior_backend"],"source_files":hooks,"lock":product(dest/"environment-lock.json")})
    reviewed=subprocess.check_output(["git","-C",ROOT,"rev-parse","248476e"],text=True).strip()
    write(dest/"baseline-manifest.json",{"reviewed":reviewed,"base":base,"definition":definition,"model":model["revision"],
            "candidate":subprocess.check_output(["git","-C",ROOT,"rev-parse","HEAD"],text=True).strip(),"retained_prior_receipt":product(a.prior_trace/"header.json")})
    print(json.dumps({"status":"prepared","model":REV,"pair":env["pair_manifest"]["sha256"]}))

if __name__=="__main__":
    p=argparse.ArgumentParser()
    for k in ("model","pair","bin","prior-trace","output"):p.add_argument("--"+k,type=Path,required=True)
    source=p.add_mutually_exclusive_group(required=True)
    source.add_argument("--previous",type=Path)
    source.add_argument("--case",type=Path)
    p.add_argument("--packages-lock",type=Path)
    p.add_argument("--toolkit",type=Path,default=Path("/usr/local/cuda-13.2"))
    a=p.parse_args()
    if a.case and not a.packages_lock:p.error("--case requires --packages-lock")
    main(a)
