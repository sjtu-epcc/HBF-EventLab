"""Build the normal CMake targets and record the inputs and products of one independent build."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser()
for name in ("build", "out", "vendor", "llama-libdir"):
    parser.add_argument("--"+name, required=True, type=Path)
parser.add_argument("--architecture", default="89")
parser.add_argument("--parallel", default=8, type=int)
a = parser.parse_args()
root = Path(__file__).resolve().parents[1]
out, build, vendor, lib = [p.resolve() for p in (a.out, a.build, a.vendor, a.llama_libdir)]
if build.is_relative_to(root) or out.is_relative_to(root):
    parser.error("place build and evidence outside the source tree")
sources = [vendor/"nlohmann/json.hpp", *(lib/name for name in ("libllama.so","libggml.so","libggml-base.so"))]
def fingerprint(paths):
    result = {}
    for name in paths:
        with name.open("rb") as file:
            result[str(name)] = hashlib.file_digest(file, "sha256").hexdigest()
    return result

out.mkdir(parents=True)
identity = fingerprint(sources)
build.mkdir(parents=True)
subprocess.run(["cmake", "-S", root/"src/runtime", "-B", build,
                "-DLLAMA_VENDOR="+str(vendor), "-DGPU_RA_LLAMA_LIBDIR="+str(lib),
                "-DGPU_RA_CONCURRENT_READS=ON", "-DCMAKE_CUDA_ARCHITECTURES="+a.architecture,
                "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=OFF"], check=True)
subprocess.run(["cmake", "--build", build, "--parallel", str(a.parallel), "--target",
                "gpu-ra-live-llama", "gpu-ra-target-replay"], check=True)
if identity != fingerprint(sources):
    raise RuntimeError("dependencies changed during build")
products = ("libgpu-ra-source.so", "libgpu-ra-concurrent.so", "gpu-ra-live-llama", "cpu18")
identity.update(fingerprint([build/name for name in products]))
(out/"identity.json").write_text(json.dumps(identity, indent=2)+"\n")
print("Build complete", out/"identity.json")
