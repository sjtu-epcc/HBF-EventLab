"""Compare request-router reuse modes on the short replay. Source the simulator environment first."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import time


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "gpu_config", "kernelslist", "image_pages", "backend_ini", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--reference-csv", type=Path, help="optional previously validated lifecycle log")
    parser.add_argument("--audit-only", action="store_true", help="check the three modes without benchmarking")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    runner = Path(__file__).with_name("run_replay.sh")
    inputs = [p.resolve() for p in (args.binary, args.gpu_config, args.kernelslist, args.image_pages)]
    results = []
    ref_events = digest(args.reference_csv) if args.reference_csv else None
    ref_detail = None
    ref_cycles = None
    ref_stats = None

    def run(kind, mode, name):
        nonlocal ref_events, ref_detail, ref_cycles, ref_stats
        run_dir = output / name
        env = dict(os.environ, HBF_GPU_BENCH="1", HBF_GPU_TIMING=str(int(kind == "profile")),
                   HBF_GPU_AUDIT=str(int(kind == "audit")), HBF_ICNT_REUSE=str(mode))
        for key in ("HBF_EVENTLAB_READ_OBSERVATIONS", "HBF_EVENTLAB_ORDER_OBSERVATIONS", "HBF_DIAG_OUTPUT"):
            env.pop(key, None)
        if kind == "audit":
            env.update(HBF_EVENTLAB_READ_OBSERVATIONS=str(run_dir / "reads.txt"),
                       HBF_EVENTLAB_ORDER_OBSERVATIONS="1")
        before = time.perf_counter()
        subprocess.run(["bash", runner, *inputs, run_dir, args.backend_ini.resolve()], env=env, check=True)
        wall = time.perf_counter() - before
        log = (run_dir / "run.log").read_text()
        events = digest(run_dir / "eventlab.csv")
        cycles = re.findall(r"^gpu_sim_cycle = (\d+)", log, re.M)
        kernel_ns = [int(n) for n in re.findall(r"KERNEL_WALL_NS (\d+)", log)]
        if not cycles or len(kernel_ns) != len(cycles) or log.count("drained=1") != len(cycles):
            raise ValueError(f"{name}: missing kernel timing or drain")
        stats = re.findall(r"(?:Req|Reply)_(?:Network|Bank)_[A-Za-z_]+\s*=\s*[\d.]+", log)
        if not stats:
            raise ValueError(f"{name}: missing ICNT statistics")
        if ref_cycles is None:
            ref_cycles, ref_stats = cycles, stats
        if ref_events is None:
            ref_events = events
        if events != ref_events or cycles != ref_cycles or stats != ref_stats:
            raise ValueError(f"{name}: lifecycle, cycles or network statistics diverged")
        detail = None
        if kind == "audit":
            detail = digest(run_dir / "reads.txt")
            if ref_detail is None:
                ref_detail = detail
            if detail != ref_detail:
                raise ValueError(f"{name}: detailed read observations diverged")
        results.append(dict(run=name, mode=mode, process_and_wrapper_s=wall, kernel_ns=kernel_ns,
                            cycles=cycles, event_sha256=events, observation_sha256=detail,
                            probes=re.findall(r"REPLAY_PROBE [^\n]+", log)))
        (output / "results.json").write_text(json.dumps(results, indent=2) + "\n")
        print(f"{name}  kernel wall {sum(kernel_ns)/1e9:.4f} s", flush=True)

    for mode in range(3):
        run("audit", mode, f"audit-{mode}")
    if args.audit_only:
        return
    for i in range(3):
        run("profile", 0, f"profile-{i}")
    for order in ("012", "210", "120", "021", "201", "102"):
        for mode in order:
            run("bench", int(mode), f"bench-{order}-{mode}")


if __name__ == "__main__":
    main()

