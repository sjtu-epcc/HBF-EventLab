"""Immutable per-attempt evidence, shared by all real GPU experiments."""

import hashlib
import json
import os
import platform
import subprocess as sp
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
GPU = ROOT / "integrations/real_gpu"
ENV = Path(os.environ.get("RUNROOT", Path.home() / "HBF-EventLab-real-gpu"))
MODEL = ENV / "Qwen3-0.6B-F16.gguf"
BASE = ROOT / "experiments/simulated_gpu/gpt2/config/gpt2-eventlab-device.ini"
SIM = ROOT / "integrations/simulated_gpu"
LIB = ENV / "gpu/libgpu-ra-source.so"
DEFAULT = ENV / "experiments"
SENSES = [5, 15, 30]
CTAS = [1, 4, 16, 32, 64]
MODES = ["native", "integration", "timing_only", "ram_store"]
LOOPS = [0, 2048, 8192, 16384, 65536]
DELAYS = [0, 2, 5, 10, 20]
if not __debug__:
    raise RuntimeError("Python assertions required")


def sha(p):
    with Path(p).open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def read(p):
    return json.loads(Path(p).read_bytes())


def save(p, value):
    with Path(p).open("x") as f:
        json.dump(value, f, indent=2, default=str)
        f.write("\n")


def output(*cmd):
    return sp.check_output(cmd, text=True, cwd=ROOT).strip()


def environment():
    files = read(ENV / "build-info/identity.json")
    files[str(MODEL)] = read(GPU / "configs/checkpoint.json")["gguf_sha256"]
    assert all(sha(p) == s for p, s in files.items())
    assert output("git", "branch", "--show-current") == "feat/real-gpu-integration"
    assert "not found" not in output("ldd", ENV / "gpu/gpu-ra-live-llama")
    return {
        "identity": files,
        "git": output("git", "rev-parse", "HEAD"),
        "seed": 0,
        "status": output("git", "status", "-sb"),
        "os": platform.platform(),
        "cpu": output("lscpu"),
        "gpu": output("nvidia-smi"),
        "python": sys.version,
        "cuda": output("nvcc", "--version"),
        "compiler": output("g++", "--version"),
        "packages": output(sys.executable, "-m", "pip", "freeze"),
        "base": sha(BASE),
    }


def idle():
    for _ in range(30):
        busy = output("nvidia-smi", "--query-compute-apps=pid", "--format=csv,noheader")
        util = int(
            output(
                "nvidia-smi",
                "--query-gpu=utilization.gpu",
                "--format=csv,noheader,nounits",
            )
        )
        if not busy and util < 50:
            return
        time.sleep(2)
    raise RuntimeError(f"GPU busy {busy=} {util=}")


def attempt(folder, command, sources, validate, gpu=True):
    hashes = {p.name: sha(p) for p in sources}
    done = folder / "done.json"
    if done.exists():
        item = read(done)
        assert item["sources"] == hashes, f"changed inputs {folder}, use fresh output"
        existing = folder / item["attempt"]
        assert read(existing / "status.json")["exit"] == 0
        validate(existing)
        return existing
    if gpu:
        idle()
    d = folder / f"try-{time.time_ns()}"
    d.mkdir(parents=True)
    args = list(map(str, command(d)))
    print(folder.name, d.name, flush=True)
    save(d / "command.json", {"argv": args, "sources": hashes, "start": time.time()})
    start = time.perf_counter_ns()
    with (d / "console.log").open("xb") as f:
        proc = sp.run(args, stdout=f, stderr=sp.STDOUT, cwd=d, check=False)
    save(
        d / "status.json",
        {"exit": proc.returncode, "process_ns": time.perf_counter_ns() - start},
    )
    if proc.returncode:
        raise RuntimeError(
            f"{d}: " + (d / "console.log").read_text(errors="replace")[-1000:]
        )
    validate(d)
    save(done, {"attempt": d.name, "sources": hashes})
    return d


def model_check(d):
    p = d / "live"
    assert read(p / "native/numerics.json") == read(p / "resident/numerics.json")
    stat = read(p / "results.json")["cases"][1]["statistics"]
    assert stat["replay_delta_ps"] == 0 and stat["read_ps"] > 0
    assert len(stat["phases"]) == 2
    for a in stat["phases"]:
        assert a["completed"] == a["issued"] == 98304 and not a["failed"]


def models(out, senses=SENSES, smoke=False):
    for r in range(1 if smoke else 6):
        for i in range(len(senses)):
            s = senses[(r + i) % len(senses)]
            attempt(
                out / f"model-{s}-{r}",
                lambda d, s=s: [
                    sys.executable,
                    "-B",
                    HERE / "model.py",
                    ENV,
                    MODEL,
                    d,
                    s * 10**6,
                ],
                [
                    HERE / "model.py",
                    BASE,
                    GPU / "examples/online-read/projection.ini",
                    GPU / "scripts/projection_run.py",
                    GPU / "scripts/online_config.py",
                ],
                model_check,
            )
