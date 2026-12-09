#!/usr/bin/env python3
"""Compare two Release builds on deterministic, native read workloads."""

import argparse
import json
import re
import statistics
import subprocess
import time
from pathlib import Path


def run(command, timeout):
    start = time.perf_counter_ns()
    result = subprocess.run([str(arg) for arg in command], capture_output=True,
                            text=True, check=True, timeout=timeout)
    return result.stdout, time.perf_counter_ns() - start


def paired(commands, trials, timeout):
    times = {name: [] for name in commands}
    for trial in range(trials):
        order = tuple(commands)
        for name in order if trial % 2 == 0 else reversed(order):
            _, elapsed = run(commands[name], timeout)
            times[name].append(elapsed)
    return {
        name: {"wall_ns_samples": samples, "wall_ns_median": statistics.median(samples)}
        for name, samples in times.items()
    }


def completion_fields(stdout):
    lines = stdout.splitlines()
    stop = next(line for line in lines if line.startswith("STOP "))
    device = next(line for line in lines if line.startswith("DEVICE "))
    host = next(line for line in lines if line.startswith("HOST "))
    if "Completed workload=Success" not in stop or "host_drained=1 device_drained=1" not in device:
        raise ValueError(stop)
    return re.sub(r"\bevents=\d+\b", "events=<count>", stop), host, device


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True, help="upstream Release build directory")
    parser.add_argument("--candidate", type=Path, required=True, help="optimized Release build directory")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--trials", type=int, default=5)
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()
    if args.trials < 1:
        parser.error("--trials must be positive")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    variants = {"baseline": args.baseline.resolve(), "default": args.candidate.resolve()}
    summary = {}

    # The existing incremental benchmark uses a real completion callback after
    # each read and a finite Host resident budget.
    online = {name: (build / "hbf_eventlab_read_wakeup_bench", 4, 4, 2)
              for name, build in variants.items()}
    states = {}
    for name, cmd in online.items():
        stdout, _ = run([*cmd, "-", out / f"incremental-{name}.jsonl"], args.timeout)
        states[name] = json.loads(stdout)
    relevant = ("success", "final_tick", "responses", "programs", "senses", "cache_hits")
    if any(states["baseline"][key] != states["default"][key] for key in relevant):
        raise ValueError(f"incremental outcomes differ: {states}")
    if (out / "incremental-baseline.jsonl").read_bytes() != (out / "incremental-default.jsonl").read_bytes():
        raise ValueError("incremental observable events differ")
    summary["incremental_feedback"] = {"measurements": paired(online, args.trials, args.timeout),
                                      "validation": states}

    trace = out / "overlap.txt"
    with trace.open("w") as stream:
        stream.write("HBF_EVENTLAB_WORKLOAD 1\nWRITE 1 0 262144 content=1\n")
        for i in range(4):
            stream.write(f"READ {i + 2} {i * 65536} 65536 after=1 expect=1\n")
    for order in ("accepted", "ready_round"):
        settings = [trace, "--channels", 16, "--speed-grade", 2, "--interleave", 64, "--burst",
                    "--set", "device.geometry.blocks_per_bank=64",
                    "--set", "device.geometry.banks_per_die=2",
                    "--set", "device.geometry.dies_per_channel=2",
                    "--set", f"execution.nand_scheduler.sense_order={order}"]
        commands = {name: [build / "hbf_eventlab_cli", *settings] for name, build in variants.items()}
        commands["batched"] = [*commands["default"], "--set", "execution.ucie_scheduler.batch_responses=true"]
        console = {}
        paths = {}
        for name, cmd in commands.items():
            paths[name] = out / f"{order}-{name}.jsonl"
            console[name], _ = run([*cmd, "--stats-events", paths[name]], args.timeout)
            (out / f"{order}-{name}.log").write_text(console[name])
        if len({completion_fields(x) for x in console.values()}) != 1:
            raise ValueError(f"{order}: final completion differs")
        if len({path.read_bytes() for path in paths.values()}) != 1:
            raise ValueError(f"{order}: observable events differ")
        summary[order] = {"measurements": paired(commands, args.trials, args.timeout),
                          "validation": "identical statistics event streams and final simulated time",
                          "executed_events": {name: int(re.search(r"^STOP .*?\bevents=(\d+)", text, re.M).group(1))
                                              for name, text in console.items()}}

    (out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
