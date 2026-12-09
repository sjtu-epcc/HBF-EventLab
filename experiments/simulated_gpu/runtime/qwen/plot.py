#!/usr/bin/env python3
"""Compare Qwen replay costs across CTA counts and simulator builds."""
import argparse
import json
from pathlib import Path
import re

from ..plot_common import plt, read, save
from ..common import write_csv


def load(directories):
    cases = {}
    fingerprints = set()
    binaries = set()
    for directory in directories:
        metadata = json.loads((directory / "metadata.json").read_text())
        hashes = {Path(name).name: value for name, value in metadata["sha256"].items()}
        fingerprints.add((metadata["qwen_source_trace_sha256"], hashes["gpu.config"],
                          hashes["backend.ini"], metadata["cpu"]))
        binaries.add(hashes["accel-sim.out"])
        for row in read(directory / "closed_loop_summary.csv"):
            workload = row["workload"]
            prefix = re.fullmatch(r"qwen_(\d+)_cta", workload)
            ctas = (64 if workload == "qwen_full" else 1 if workload == "qwen_cta" else
                    int(prefix[1]) if prefix else None)
            if ctas is None:
                continue
            key = (ctas, row["mode"])
            if key in cases:
                raise ValueError(f"Duplicate Qwen measurement: {key}")
            cases[key] = row
    if len(fingerprints) != 1 or len(binaries) != 1:
        raise ValueError("Each version must have one binary and common trace, config and affinity")
    return cases, fingerprints.pop(), binaries.pop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, nargs="+", required=True)
    parser.add_argument("--candidate", type=Path, nargs="+")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    old, old_inputs, old_binary = load(args.baseline)
    if args.candidate:
        new, new_inputs, new_binary = load(args.candidate)
        if old_inputs != new_inputs or old_binary == new_binary:
            parser.error("Use matching inputs and affinity and two distinct binaries")
        if old.keys() != new.keys():
            parser.error("Baseline and candidate must contain the same completed CTA/memory-mode pairs")
    else:
        new = None
    ctas = sorted({count for count, _ in old})
    if not ctas or set(old) != {(count, mode) for count in ctas for mode in ("native", "hbf")}:
        parser.error("Each CTA count must contain both memory modes")

    measures = ("simulated_cycles", "wall_s", "cycles_per_s", "peak_rss_kib")
    args.output.mkdir(parents=True, exist_ok=True)
    prefix = "qwen_cta_version_comparison" if new else "qwen_cta_scaling"
    if new is None:
        write_csv(args.output / (prefix + ".csv"), [
            {"ctas": count, **row} for (count, _), row in sorted(old.items())])
    else:
        rows = []
        for (count, mode), before in sorted(old.items()):
            after = new[count, mode]
            if float(before["simulated_cycles_min"]) != float(before["simulated_cycles_max"]) or (
                    float(after["simulated_cycles_min"]) != float(after["simulated_cycles_max"])):
                raise ValueError(f"Nondeterministic cycle count: {count} CTA, {mode}")
            row = {"ctas": count, "mode": mode, "baseline_samples": before["samples"],
                   "candidate_samples": after["samples"]}
            for measure in measures:
                row["baseline_" + measure] = float(before[measure + "_median"])
                row["candidate_" + measure] = float(after[measure + "_median"])
            row["same_simulated_cycles"] = row["baseline_simulated_cycles"] == row["candidate_simulated_cycles"]
            row["wall_speedup"] = row["baseline_wall_s"] / row["candidate_wall_s"]
            rows.append(row)

        write_csv(args.output / (prefix + ".csv"), rows)
    figure, axes = plt.subplots(1, 2, figsize=(9, 3.6), layout="constrained")
    for axis, metric, label in zip(axes, ("wall_s", "cycles_per_s"),
                                  ("Process wall time (s)", "Simulated cycles/s")):
        versions = (("Baseline", old, "#155a9c"), ("Candidate", new, "#b3541d")) if new else (
            ("", old, "#155a9c"),)
        for version, cases, color in versions:
            for mode, linestyle in (("hbf", "-"), ("native", "--")):
                points = [cases[count, mode] for count in ctas]
                center = [float(row[metric + "_median"]) for row in points]
                lower = [value - float(row[metric + "_min"]) for row, value in zip(points, center)]
                upper = [float(row[metric + "_max"]) - value for row, value in zip(points, center)]
                axis.errorbar(ctas, center, yerr=[lower, upper], marker="o", linestyle=linestyle,
                              color=color if version or mode == "hbf" else "#b3541d", capsize=3,
                              label=f"{version} / {mode.upper()}" if version else mode.upper())
        axis.set(xscale="log", yscale="log", xlabel="Qwen CTA count", ylabel=label)
        axis.set_xticks(ctas, [str(count) for count in ctas])
        axis.grid(alpha=0.2)
    axes[0].legend(frameon=False)
    save(figure, args.output / prefix)


if __name__ == "__main__":
    main()
