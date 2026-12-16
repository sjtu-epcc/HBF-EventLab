"""Identify the installed Linux runtime for a fresh OLMoE endpoint."""
import importlib.metadata as metadata
import os
from pathlib import Path
import platform
import socket
import subprocess
import sys

from src.adapters.vllm.common import expect, product, read


def capture(case_file, packages_file, toolkit):
    case = read(case_file)
    spec = case["environment"]
    gpu = subprocess.check_output(
        ["nvidia-smi", "--query-gpu=name,uuid,compute_cap,driver_version", "--format=csv,noheader"],
        text=True,
    ).strip()
    expect(len(gpu.splitlines()) == 1, "EXPECTED_SINGLE_GPU")
    name, uuid, capability, driver = (s.strip() for s in gpu.split(","))
    expect((socket.gethostname(), platform.system(), platform.machine(), name, uuid, capability.replace(".", ""), driver)
           == (spec["endpoint"], spec["os"], "x86_64", spec["gpu"], spec["gpu_uuid"], spec["sm"], spec["driver_version"]),
           "ENDPOINT_IDENTITY_MISMATCH")
    expect(os.environ.get("NVIDIA_TF32_OVERRIDE") == spec["nvidia_tf32_override"] == "0", "ARITHMETIC_BASELINE_MISMATCH")
    installed = {p["name"]: metadata.version(p["name"]) for p in read(packages_file)}
    expect(all(installed[row["name"]] == row["version"] for row in read(packages_file)), "PACKAGE_LOCK_MISMATCH")
    for pkg in ("torch", "triton", "vllm"):
        expect(installed[pkg] == spec[pkg + "_version"], "FRAMEWORK_VERSION_MISMATCH")
    nvcc = toolkit / "bin/nvcc"
    nvcc_version = subprocess.check_output([nvcc, "--version"], text=True)
    expect("V" + spec["compiler_version"] in nvcc_version, "CUDA_COMPILER_MISMATCH")
    pkg = Path(metadata.distribution("vllm").locate_file("vllm"))
    three = {}
    for name in ("torch", "vllm", "transformers"):
        dist = metadata.distribution(name)
        records = [f for f in dist.files or [] if str(f).endswith(".dist-info/RECORD")]
        expect(len(records) == 1, "MISSING_INSTALLATION_RECORD")
        three[name] = {"version":dist.version, "record":product(dist.locate_file(records[0]))}
    import torch
    expect(torch.version.cuda == spec["torch_cuda"], "FRAMEWORK_CUDA_MISMATCH")
    hooks = ("v1/worker/gpu_worker.py", "v1/worker/gpu_model_runner.py", "v1/attention/backends/flash_attn.py",
             "v1/core/sched/output.py")
    return {
        "schema":"gpu_ra.vllm_environment.v1", "framework":"vllm", "endpoint":spec["endpoint"], "gpu":gpu,
        "python":product(sys.executable), "packages":installed, "distributions":three,
        "package_lock":product(packages_file), "case_source":product(case_file), "python_version":sys.version,
        "torch_cuda":torch.version.cuda, "kernel":platform.release(), "vllm_build":product(pkg / "_version.py"),
        "vllm_hooks":{name:product(pkg / name) for name in hooks},
        "torch_build":product(metadata.distribution("torch").locate_file("torch/version.py")),
        "nvcc":product(nvcc), "ptxas":product(toolkit / "bin/ptxas"), "nvcc_version":nvcc_version,
        "driver":product(Path("/usr/lib/x86_64-linux-gnu/libcuda.so.1").resolve(strict=True)),
        "cupti":product((toolkit / "lib64/libcupti.so").resolve(strict=True)),
        "toolkit_cudart":product((toolkit / "lib64/libcudart.so").resolve(strict=True)),
        "wheel_libraries":{str(path.relative_to(pkg.parent)):product(path) for path in
                           sorted(pkg.parent.glob("nvidia/cuda_runtime/lib/libcudart.so*")) if path.is_file()},
        "runtime":{"backend":"FLASH_ATTN", "kv_dtype":"float16", "model_impl":"vllm", "eager":True,
                   "tp":"1", "pp":"1", "tf32":"0", "prefix_caching":False, "async_scheduling":False,
                   "chunked_prefill":False, "max_num_seqs":"1", "speculative_decoding":False, "lora":False, "offload":False},
    }
