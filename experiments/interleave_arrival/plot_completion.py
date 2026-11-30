"""Grouped completion-time bars for interleave x Host fragment-release interval."""
from __future__ import annotations

import argparse
from pathlib import Path
import sys

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from experiments.common.io import csv_rows
from experiments.interleave_arrival.plan import cases, case_name
from experiments.interleave_arrival.plot_common import (
    COLORS, load_run, provenance, save_figure, setup_style, status,
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="directory produced by run.py")
    parser.add_argument("--output", type=Path, help="default: RUN/plots_completion")
    parser.add_argument("--formats", nargs="+", choices=("pdf", "svg", "png"), default=["pdf", "svg", "png"])
    args = parser.parse_args()
    root = args.run.resolve()
    manifest, rows, configs, inputs = load_run(root)
    plan = manifest["plan"]
    output = (args.output or root / "plots_completion").resolve()
    output.mkdir(parents=True, exist_ok=True)
    setup_style()
    import matplotlib.pyplot as plt
    from matplotlib.patches import Patch
    import numpy as np

    by_name = {r["case"]: r for r in rows}
    values = []
    for case in cases(plan):
        row = by_name.get(case_name(case))
        outcome = status(row)
        values.append(dict(case=case_name(case), **case, status=outcome,
                           completion_us=row["logical_completion_ps"] / 1e6 if outcome == "success" else None,
                           terminal_us=row["logical_completion_ps"] / 1e6 if outcome in ("success", "failed") else None,
                           successful_dlus=row.get("successful_dlus") if row else None,
                           planned_dlus=case["size_bytes"] // 4096))
    table = output / "completion-values.csv"
    csv_rows(table, values)
    files = [table]
    sizes, intervals, interleaves = plan["sizes_bytes"], sorted(plan["delta_ps"]), sorted(plan["interleave_bytes"])
    colors = [COLORS[round(i * (len(COLORS)-1) / max(1, len(interleaves)-1))] for i in range(len(interleaves))]
    # All gaps have equal display width: the x axis represents sampled categories.
    x, width = np.arange(len(intervals)), .82 / len(interleaves)
    lookup = {(v["size_bytes"], v["interleave_bytes"], v["delta_ps"]): v for v in values}
    cfg = next(iter(configs.values()))
    for terminal in (False, True):
        key = "terminal_us" if terminal else "completion_us"
        title = "Logical terminal time (success or failure)" if terminal else "Time to complete all original writes successfully"
        height = 3.0 * len(sizes) + 2.1
        fig, axes = plt.subplots(len(sizes), 1, figsize=(12, height), squeeze=False, sharex=True)
        # Reserve physical space for the header/footer even for a one-panel smoke plan.
        fig.subplots_adjust(left=.085, right=.985, bottom=1.0/height, top=1-1.5/height, hspace=.35)
        for ax, size in zip(axes[:, 0], sizes):
            ymax = max((v[key] for v in values if v["size_bytes"] == size and v[key] is not None), default=1)
            for j, (interleave, color) in enumerate(zip(interleaves, colors)):
                for ix, delta in enumerate(intervals):
                    value = lookup[size, interleave, delta]
                    pos = x[ix] + (j - (len(interleaves)-1)/2) * width
                    if value[key] is not None:
                        ax.bar(pos, value[key], width=width*.92, color=color, edgecolor="#24445c", linewidth=.45,
                               hatch="////" if value["status"] == "failed" else None, zorder=3)
                        if value["status"] == "failed":
                            ax.annotate("F", (pos, value[key]), xytext=(0, 3), textcoords="offset points",
                                        ha="center", fontsize=7, color="#8b281b")
                    else:
                        marker = {"failed": "F", "unfinished": "C", "missing_or_error": "N/A"}[value["status"]]
                        ax.text(pos, ymax*.012, marker, ha="center", va="bottom", fontsize=7,
                                color="#8b281b" if marker == "F" else "#555555", zorder=4)
            ax.set_title(f"{size // 1024} KiB input  |  {size // 4096} original DLUs", loc="left", pad=8)
            ax.set_ylabel("Terminal time (µs)" if terminal else "Completion time (µs)")
            ax.set_ylim(0, ymax*1.16)
            ax.set_xlim(-.6, len(intervals)-.4)
            ax.set_axisbelow(True)
            ax.grid(axis="y", color="#d9e0e6", linewidth=.65)
            ax.set_xticks(x, [f"{delta / 1000:g}" for delta in intervals])
            ax.tick_params(axis="x", labelbottom=True)
        axes[-1, 0].set_xlabel("Host 64 B fragment release interval Δ (ns; sampled categories)")
        fig.suptitle(title, y=1-.12/height, fontsize=15, weight="bold")
        fig.text(.5, 1-.53/height, f"{cfg.channels} channels · FCFS · MOCS {cfg.selected_mocs}/channel · Pending {cfg.pending_limit}/channel"
                 f" · Assembly timeout {plan['assembly_timeout_ps']/1e6:g} µs", ha="center", va="top", fontsize=10)
        handles = [Patch(facecolor=c, edgecolor="#24445c", linewidth=.5, label=f"{i} B") for i, c in zip(interleaves, colors)]
        if terminal:
            handles.append(Patch(facecolor="white", edgecolor="#24445c", hatch="////", label="F: failed workload"))
        fig.legend(handles=handles, title="Interleave granularity", ncol=len(handles), loc="upper center",
                   bbox_to_anchor=(.5, 1-.74/height), frameon=False, fontsize=9, title_fontsize=9)
        note = ("F / hatched bars: all work terminated, with failures or cancellations; these bars do not measure successful completion."
                if terminal else "F: workload failed; successful completion is undefined (no bar). C: unfinished. N/A: missing or harness error.")
        fig.text(.085, .27/height, note, fontsize=9)
        fig.text(.085, .07/height, "Time origin: first scheduled release (t = 0). Functional timing model; uncalibrated.", fontsize=8, color="#555555")
        files.extend(save_figure(fig, output, "terminal-time-comparison" if terminal else "completion-time-comparison", args.formats))
        plt.close(fig)
    provenance(root, output, "completion", inputs, files, {
        "metric": "max logical_work.finished, from t=0; completion shown only if every original fragment succeeded",
        "terminal_metric": "max logical_work.finished for drained workloads, including failures and cancellations",
        "status_counts": {s: sum(v["status"] == s for v in values) for s in sorted({v["status"] for v in values})},
        "scan_complete": manifest["scan_complete"],
    })
    print(output)


if __name__ == "__main__":
    main()
