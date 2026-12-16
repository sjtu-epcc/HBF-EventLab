"""Resolve and freeze the endpoint's install and launcher before GPU computation."""
import argparse
import importlib.metadata as md
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[3]))
from src.adapters.vllm.common import CAP,MODEL_SHA,REV,ROOT,canonical,expect,product,read,write


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ("output","pair","bin","model","cupti","toolkit","old-registry"):
        parser.add_argument("--"+name,required=True,type=Path)
    parser.add_argument("--vllm-wheel",type=Path)
    args=parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=False)
    pair=read(args.pair)
    model_files={p.name:product(p) for p in sorted(args.model.iterdir()) if p.is_file()}
    expect(model_files["model.safetensors"]["sha256"]==MODEL_SHA and REV in args.model.name,"MODEL_REVISION_MISMATCH")
    cfg=read(args.model/"config.json")
    expect(cfg["hidden_size"]==2048 and cfg["vocab_size"]==32000 and not cfg["tie_word_embeddings"],"MODEL_LAYOUT_MISMATCH")
    package_dir=Path(md.distribution("vllm").locate_file("vllm"))
    hooks={name:product(package_dir/name) for name in (
        "v1/worker/gpu_worker.py","v1/worker/gpu_model_runner.py","v1/worker/gpu_input_batch.py",
        "model_executor/layers/vocab_parallel_embedding.py","model_executor/models/llama.py",
        "v1/attention/backends/flash_attn.py","v1/core/sched/output.py")}
    packages={d.metadata["Name"]:d.version for d in md.distributions() if d.metadata["Name"]}
    distributions={}
    for name in ("vllm","torch","transformers"):
        d=md.distribution(name)
        records=[p for p in d.files or [] if str(p).endswith(".dist-info/RECORD")]
        expect(len(records)==1,"MISSING_INSTALLATION_RECORD")
        distributions[name]={"version":d.version,"record":product(d.locate_file(records[0]))}
    windows = os.name == "nt"
    if windows:
        expect(args.vllm_wheel is not None and pair.get("architecture")=="sm_120a","ENDPOINT_MISMATCH")
        bridge,activity,host="gpu_ra_cuda_bridge.dll","gpu-ra-activity.dll","gpu-ra-host-cli.exe"
        runtime=args.toolkit/"bin/x64/cudart64_13.dll"
        driver=Path(os.environ["SystemRoot"])/"System32/nvcuda.dll"
    else:
        bridge,activity,host="libgpu_ra_cuda_bridge.so","libgpu-ra-activity.so","gpu-ra-host-cli"
        runtime=args.toolkit/"lib64/libcudart.so"
        driver=Path("/usr/lib/x86_64-linux-gnu/libcuda.so.1")
    ext=".exe" if windows else ""
    lock={"schema":"gpu_ra.vllm_environment.v1","framework":"vllm","python":product(sys.executable),
          "packages":packages,"distributions":distributions,"vllm_hooks":hooks,"model_dir":str(args.model),
          "model_revision":REV,"model_files":model_files,"checkpoint_identity":canonical({k:v["sha256"] for k,v in model_files.items()}),
          "pair":pair,"pair_manifest":product(args.pair),"bridge":product(args.bin/bridge),
          "activity":product(args.bin/activity),"host_cli":product(args.bin/host),
          "cupti":product(args.cupti.resolve()),"nvcc":product(args.toolkit/"bin"/("nvcc"+ext)),"ptxas":product(args.toolkit/"bin"/("ptxas"+ext)),
          "toolkit_cudart":product(runtime.resolve()),"driver":product(driver.resolve()),
          "gpu":subprocess.check_output(["nvidia-smi","--query-gpu=name,uuid,compute_cap,driver_version","--format=csv,noheader"],text=True).strip(),
          "runtime":{"backend":"FLASH_ATTN","kv_dtype":"float16","model_impl":"vllm","eager":True,"tp":"1","pp":"1",
          "tf32":"0","prefix_caching":False,"async_scheduling":False,"chunked_prefill":False,"max_num_seqs":"1",
          "speculative_decoding":False,"lora":False,"offload":False}}
    if windows:
        expect("12.0" in lock["gpu"] and "RTX 5070" in lock["gpu"],"ENDPOINT_MISMATCH")
        lock["endpoint"]="windows-sm120a"
        lock["vllm_wheel"]=product(args.vllm_wheel)
        expect(lock["vllm_wheel"]["sha256"]=="091c42af6f8126db4b243c382e1c92449fe70cadaabc54ab9cde3ff4fa7ee616"
               and distributions["vllm"]["version"]=="0.21.0+cu132","WINDOWS_VLLM_BUILD_MISMATCH")
        lock["native_extensions"]={name:product(package_dir/name) for name in ("_C.pyd","vllm_flash_attn/_vllm_fa2_C.pyd")}
        for name,rel in (("xgrammar","xgrammar/xgrammar_bindings.dll"),("apache-tvm-ffi","tvm_ffi/lib/tvm_ffi.dll")):
            dist=md.distribution(name)
            lock["native_extensions"][rel]=product(dist.locate_file(rel))
        expect(md.version("xgrammar")=="0.2.0" and md.version("apache-tvm-ffi")=="0.1.9","WINDOWS_DEPENDENCY_MISMATCH")
        lock["runtime"].update(flash_attn_version=2, cublas_workspace=":4096:8", runner="GPUModelRunner",
                               worker_rendezvous="127.0.0.1",gpu_memory_utilization=0.75,kv_cache_bytes=64*1024*1024)
    else:
        expect("8.9" in lock["gpu"] and "RTX 6000 Ada" in lock["gpu"],"ENDPOINT_MISMATCH")
    lock["torch_build"]=product(Path(md.distribution("torch").locate_file("torch/version.py")))
    lock["wheel_libraries"]={str(p.relative_to(package_dir.parent)):product(p) for p in
        sorted(package_dir.parent.glob("torch/lib/cudart64*.dll" if windows else "nvidia/cuda_runtime/lib/libcudart.so*")) if p.is_file()}
    lock["vllm_build"]=product(package_dir/"_version.py") if (package_dir/"_version.py").is_file() else distributions["vllm"]["record"]
    write(args.output/"environment-lock.json",lock)
    registry=read(args.old_registry)
    cli=product(Path(__file__).with_name("cli.py"))
    files=[lock["python"],cli,lock["bridge"],lock["activity"],lock["pair_manifest"]]
    files.extend(product(p) for p in sorted(Path(__file__).parent.glob("*.py")) if p.name!="cli.py")
    files.extend(v["module"] for v in pair["modules"].values())
    registry["adapters"]["vllm"]={"framework":"vllm","launcher":{"executable":sys.executable,"argv_prefix":["-B",cli["path"]]},
        "commands":["inventory","native-audit","plan","calibrate","run-plan"],"capabilities":{"framework":"vllm","capability":CAP},"products":files}
    registry["adapters"]["host"]={"binary":lock["host_cli"]["path"],"products":[lock["host_cli"]],"capabilities":{"replay":"platform_target_events_v2"}}
    write(args.output/"adapters.local.json",registry)
    print(json.dumps({"environment":str(args.output/"environment-lock.json"),"gpu":lock["gpu"],"vllm":packages.get("vllm"),"torch":packages.get("torch")}))


if __name__=="__main__":
    main()
