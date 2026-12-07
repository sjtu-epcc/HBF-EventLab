"""Profile SM work in certified HBF waits and compare both execution paths."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
from statistics import median
from time import perf_counter


BUCKETS = ("cluster", "writeback", "execute", "operands", "issue", "decode_fetch",
           "occupancy", "scoreboard", "register_bank_arbiter", "ldst", "warp_order")


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def profile_rows(log):
    return [tuple(map(int, row)) for row in re.findall(
        r"SM_DETAIL bucket=(\d+) cycles=(\d+) calls=(\d+) part_ns=(\d+) cluster_ns=(\d+)", log)]


def breakdown(rows, blank):
    # Compare each bucket to the matched timer-only measurement. Bucket zero
    # measures the cluster loop with no nested stopwatch. Preserve kernel boundaries.
    out = []
    if len(rows) != len(blank) or len(rows) % len(BUCKETS):
        raise ValueError("incomplete profile")
    for start in range(0, len(rows), len(BUCKETS)):
        whole = rows[start]
        if not whole[1]:
            out.append(None)
            continue
        ns_per_cycle = whole[4] / whole[1]
        counts = {}
        for i, name in enumerate(BUCKETS[1:], start=1):
            b, n, calls, elapsed, _ = rows[start + i]
            ctrl = blank[start + i]
            if b != i or ctrl[:3] != (b, n, calls) or not n:
                raise ValueError("profile/control cohorts differ")
            counts[name] = 100 * (elapsed - ctrl[3]) / n / ns_per_cycle
        out.append(dict(quiet_cycles=sum(r[1] for r in rows[start:start+len(BUCKETS)]),
                        cluster_ns_per_quiet_cycle=ns_per_cycle, percent=counts))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "gpu_config", "kernelslist", "image_pages", "backend_ini", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--audit-only", action="store_true")
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    runner = Path(__file__).with_name("run_replay.sh")
    inputs = [p.resolve() for p in (args.binary, args.gpu_config, args.kernelslist, args.image_pages)]
    baseline = None
    checks = {}
    results = {}

    def run(name, fast, profile=None, audit=False):
        nonlocal baseline
        dest = root / name
        env = os.environ.copy()
        for k in ("HBF_SM_DETAIL", "HBF_SM_STATE_LOG", "HBF_EVENTLAB_READ_OBSERVATIONS",
                  "HBF_EVENTLAB_ORDER_OBSERVATIONS", "HBF_DIAG_OUTPUT"):
            env.pop(k, None)
        env.update(HBF_GPU_BENCH="1", HBF_GPU_TIMING="0", HBF_ICNT_REUSE="0",
                   HBF_GPU_AUDIT=str(int(audit or profile is not None)),
                   HBF_SM_WAIT_REUSE=str(int(fast)), HBF_SM_WAIT_VERIFY=str(int(audit)))
        if audit:
            env.update(HBF_SM_STATE_LOG=str(dest / "cores.txt"), HBF_EVENTLAB_ORDER_OBSERVATIONS="1",
                       HBF_EVENTLAB_READ_OBSERVATIONS=str(dest / "reads.txt"))
        if profile is not None:
            env["HBF_SM_DETAIL"] = profile
        t = perf_counter()
        subprocess.run(["bash", runner, *inputs, dest, args.backend_ini.resolve()], env=env, check=True)
        wall = perf_counter() - t
        log = (dest / "run.log").read_text()
        cycles = re.findall(r"^gpu_sim_cycle = (\d+)", log, re.M)
        wall_ns = list(map(int, re.findall(r"KERNEL_WALL_NS (\d+)", log)))
        if len(wall_ns) != len(cycles) or not cycles or log.count("drained=1") != len(cycles):
            raise ValueError(f"{name}: incomplete run")
        fingerprint = cycles, digest(dest / "eventlab.csv")
        if baseline is None:
            baseline = fingerprint
        if fingerprint != baseline:
            raise ValueError(f"{name}: cycles or bridge events differ")
        if audit:
            for f in ("cores.txt", "reads.txt", "gpgpu_inst_stats.txt"):
                value = digest(dest / f)
                if checks.setdefault(f, value) != value:
                    raise ValueError(f"{name}: {f} differs")
        results[name] = dict(cycles=cycles, kernel_ns=wall_ns, wrapper_s=wall,
                             skipped=re.findall(r"SM_WAIT skipped=(\d+)", log))
        if fast and len(results[name]["skipped"]) != len(cycles):
            raise ValueError(f"{name}: missing SM prototype counters")
        return profile_rows(log)

    for fast in (False, True):
        run(f"audit-{int(fast)}", fast, audit=True)
    report = dict(events_sha256=baseline[1], audit_sha256=checks, runs=results)
    if not args.audit_only:
        blank = run("blank", False, profile="blank")
        report["profiles"] = [breakdown(run(f"profile-{n}", False, profile="stages"), blank)
                              for n in range(3)]
        for n in range(6):
            for fast in ((False, True) if n % 2 == 0 else (True, False)):
                run(f"pair-{n}-{int(fast)}", fast)
        report["median_replay_s"] = {m: median(sum(results[f"pair-{i}-{m}"]["kernel_ns"])/1e9
                                               for i in range(6)) for m in (0, 1)}
    (root / "summary.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()

