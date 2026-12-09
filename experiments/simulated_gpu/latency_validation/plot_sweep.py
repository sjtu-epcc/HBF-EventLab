#!/usr/bin/env python3
"""Plot the measured sweep and a representative four-warp issue timeline."""
import argparse
from collections import defaultdict
import csv
import json
from pathlib import Path
from statistics import median

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.patches import Patch

from analyze_sweep import open_run_file


def read_csv(path):
    with open_run_file(path) as source:
        return list(csv.DictReader(source))


def save(figure, prefix):
    for extension in ("png", "pdf"):
        figure.savefig(prefix.with_suffix("." + extension), dpi=180, bbox_inches="tight")


def plot_sweep(sweep, output, mhz):
    summary, loads = (read_csv(sweep / name) for name in ("summary.csv", "loads.csv"))
    serial = defaultdict(list)
    for row in loads:
        if row["group"] == "default" and row["mode"] == "serial":
            serial[int(row["added_ps"]) / 1e6].append(int(row["added_wait_cycles"]) / mhz)
    x = sorted(serial)
    y = [median(serial[delay]) for delay in x]
    figure, (left, right) = plt.subplots(1, 2, figsize=(10, 3.8), layout="constrained")
    left.plot(x, x, "--", color="0.5", label="One-to-one")
    device = [row for row in summary if row["group"] == "default" and row["mode"] == "serial"]
    left.plot(x, [int(row["added_device_response_ps"]) / 1e6 for row in device],
              "s", fillstyle="none", color="#b3541d", label="Device delivery")
    left.errorbar(x, y, yerr=[[value - min(serial[delay]) for value, delay in zip(y, x)],
                             [max(serial[delay]) - value for value, delay in zip(y, x)]],
                  fmt="o", capsize=4, color="#155a9c", label="Serial consumer wait")
    left.set(ylabel="Added wait per load (µs)", title="Latency propagation")
    curves = [("default", "serial", "Serial", "#155a9c"),
              ("no_compute", "parallel", "Parallel, zero compute", "#b3541d"),
              ("default", "parallel", "Parallel, with compute", "#177459")]
    for group, mode, label, color in curves:
        rows = [row for row in summary if row["group"] == group and row["mode"] == mode]
        right.plot([int(row["added_ps"]) / 1e6 for row in rows],
                   [int(row["added_kernel_cycles"]) / mhz for row in rows],
                   "o-", label=label, color=color)
    right.set(ylabel="Added kernel time (µs)", title="Kernel-level exposure")
    for axis in (left, right):
        axis.set_xlabel("Added HBF response latency (µs)")
        axis.grid(alpha=0.2)
        axis.legend(frameon=False)
    save(figure, output / "latency_sweep")
    plt.close(figure)


def plot_timeline(sweep, output, added_ps, mhz, returns_directory):
    loads = read_csv(sweep / "loads.csv")
    modes = ("serial", "parallel")
    figure, axes = plt.subplots(2, 1, figsize=(10, 4.5), layout="constrained")
    for mode, axis in zip(modes, axes):
        selected = [row for row in loads if row["mode"] == mode and row["group"] == "default"
                    and int(row["added_ps"]) == added_ps]
        start = int(selected[0]["issue_cycle"])

        def time(cycle):
            return (int(cycle) - start) / mhz

        primary = sweep / "default" / mode / str(added_ps)
        timeline = returns_directory / "default" / mode / str(added_ps)
        records = read_csv(primary / "warp.csv")
        returns = defaultdict(list)
        return_path = timeline / "gpu-returns.csv"
        if return_path.exists():
            if timeline != primary and records != read_csv(timeline / "warp.csv"):
                raise ValueError(f"Supplemental timeline changed GPU instruction timing: {timeline}")
            sectors = {row["id"]: row["address"] for row in read_csv(primary / "eventlab.csv")
                       if row["event"] == "RETURNED"}
            bridge = read_csv(return_path)
            if len(bridge) != len(sectors) or {row["id"]: row["address"] for row in bridge} != sectors:
                raise ValueError(f"Inconsistent GPU return sector records: {timeline}")
            for row in bridge:
                address = int(row["address"])
                returns[address // 4096].append(int(row["cycle"]))
            first_page = min(returns)
        for load in selected:
            issue, ready, consumer = (time(load[key]) for key in
                                      ("issue_cycle", "release_cycle", "consumer_cycle"))
            axis.broken_barh([(issue, ready - issue)], (-0.22, 0.44),
                             facecolor="#a8c8e7", alpha=0.6)
            axis.plot(ready, 0.09, "|", color="#124e87", markersize=8)
            axis.plot(consumer, -0.09, ".", color="#982e38", markersize=4)
            if returns:
                sector_returns = returns[first_page + int(load["page"])]
                last_return = max(sector_returns)
                if len(sector_returns) != 4 or not issue <= time(last_return) <= ready:
                    raise ValueError(f"Unexpected GPU return timing: {timeline}")
                axis.plot(time(last_return), 0.26, "v", color="#634785", markersize=4)
        for warp in (1, 2, 3):
            issue_times = [time(row["cycle"]) for row in records
                           if row["event"] == "issue" and int(row["warp"]) == warp]
            axis.eventplot(issue_times, lineoffsets=warp, linelengths=0.42,
                           colors="#177459", linewidths=0.25, rasterized=True)
        axis.set(yticks=range(4), ylabel="Warp", title=mode.capitalize(),
                 xlabel="Time since first target load issue (µs)")
        axis.grid(axis="x", alpha=0.2)
    legend = [Patch(color="#a8c8e7", label="Load outstanding"),
                           Line2D([], [], marker="|", color="#124e87", linestyle="",
                                  label="Scoreboard release"),
                           Line2D([], [], marker=".", color="#982e38", linestyle="",
                                  label="First consumer"),
                           Line2D([], [], color="#177459", label="Other warp issue")]
    if returns:
        legend.append(Line2D([], [], marker="v", color="#634785", linestyle="",
                             label="Last HBF sector return"))
    axes[0].legend(handles=legend, loc="upper center", bbox_to_anchor=(0.5, 1.42),
                   ncol=len(legend), frameon=False)
    save(figure, output / "warp_timeline")
    plt.close(figure)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sweep", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--timeline-added-ps", type=int, default=8000000)
    parser.add_argument("--timeline-returns", type=Path,
                        help="Optional supplemental replay directory with GPU return cycles")
    args = parser.parse_args()
    settings = json.loads((args.sweep / "settings.json").read_text())
    if args.timeline_added_ps not in settings["added_ps"]:
        parser.error("timeline delay must be a measured sweep point")
    args.output.mkdir(parents=True, exist_ok=True)
    plot_sweep(args.sweep, args.output, settings["core_clock_mhz"])
    plot_timeline(args.sweep, args.output, args.timeline_added_ps, settings["core_clock_mhz"],
                  args.timeline_returns or args.sweep)


if __name__ == "__main__":
    main()
