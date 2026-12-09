#!/usr/bin/env python3
"""Reproduce historical combined runtime plots."""
import argparse
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3]))

from matplotlib.ticker import FuncFormatter

from experiments.simulated_gpu.runtime.backend.plot import backend
from experiments.simulated_gpu.runtime.plot_common import plt, read, save


def closed_loop(rows, output, workloads, labels, *, logarithmic=False):
    measurements = {(row["workload"], row["mode"]): row for row in rows}
    figure, axes = plt.subplots(1, 2, figsize=(8.5, 3.4), layout="constrained")
    for axis, (field, label) in zip(axes, (
            ("cycles_per_s", "Simulated cycles/s"), ("wall_s", "Process wall time (s)"))):
        values = [float(measurements[workload, mode][field + "_min"])
                  for workload in workloads for mode in ("native", "hbf")]
        bottom = 10 ** (math.ceil(math.log10(min(values))) - 1) if logarithmic else 0
        for mode, name, offset, color in (
                ("native", "Native HBM", -0.18, "#7899b5"),
                ("hbf", "EventLab HBF", 0.18, "#b3541d")):
            samples = [measurements[workload, mode] for workload in workloads]
            centers = [float(row[field + "_median"]) for row in samples]
            lower = [value - float(row[field + "_min"]) for row, value in zip(samples, centers)]
            upper = [float(row[field + "_max"]) - value for row, value in zip(samples, centers)]
            axis.bar([index + offset for index in range(len(labels))],
                     [value - bottom for value in centers], bottom=bottom,
                     yerr=[lower, upper], width=0.32, capsize=4, color=color, label=name)
        if logarithmic:
            axis.set_yscale("log")
            label += " (log scale)"
        axis.set(ylabel=label, xlim=(-0.5, len(labels) - 0.5), ylim=(bottom, None))
        axis.yaxis.set_major_formatter(FuncFormatter(lambda tick, _: f"{tick:,.0f}"))
        axis.set_xticks(range(len(labels)), labels)
        axis.grid(axis="y", alpha=0.2)
    axes[0].legend(loc="lower center", bbox_to_anchor=(0.5, 1), ncol=2, frameon=False)
    save(figure, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path)
    parser.add_argument("figures", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--backend-only", action="store_true", help="Plot standalone backend results")
    mode.add_argument("--full-qwen-results", type=Path,
                        help="Directory containing the completed full 64-CTA replay summary")
    args = parser.parse_args()
    full_rows = None
    if args.full_qwen_results:
        summary = args.full_qwen_results / "closed_loop_summary.csv"
        if not summary.is_file():
            parser.error(f"Full Qwen replay summary is not available: {summary}")
        full_rows = read(summary)
        if (len(full_rows) != 2
                or {(row["workload"], row["mode"]) for row in full_rows}
                != {("qwen_full", "native"), ("qwen_full", "hbf")}):
            parser.error("Full Qwen summary must contain both completed 64-CTA modes")
    args.figures.mkdir(parents=True, exist_ok=True)
    backend(args.results, args.figures)
    if args.backend_only:
        return
    rows = read(args.results / "closed_loop_summary.csv")
    workloads = ("parallel", "serial", "qwen_cta")
    labels = ("Parallel", "Serial", "Qwen\n1 CTA")
    if full_rows is not None:
        rows.extend(full_rows)
        workloads += ("qwen_full",)
        labels += ("Qwen\n64 CTAs",)
    closed_loop(rows, args.figures / "closed_loop_runtime", workloads, labels,
                logarithmic=full_rows is not None)


if __name__ == "__main__":
    main()
