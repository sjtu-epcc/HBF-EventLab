"""Vector architecture, address mapping and recorded assembly timeline figure."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from experiments.common.io import csv_rows
from experiments.interleave_arrival.plot_common import load_run, provenance, save_figure, setup_style
from experiments.interleave_arrival.workload import footprint, release_span


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="directory produced by run.py")
    parser.add_argument("--output", type=Path, help="default: RUN/plots_completion")
    parser.add_argument("--size-bytes", type=int, default=16384, help="recorded example input (default: 16384)")
    parser.add_argument("--delta-ps", type=int, default=50000, help="recorded example interval (default: 50000)")
    parser.add_argument("--formats", nargs="+", choices=("pdf", "svg", "png"), default=["pdf", "svg", "png"])
    args = parser.parse_args()
    root = args.run.resolve()
    manifest, rows, configs, inputs = load_run(root)
    plan = manifest["plan"]
    interleaves = sorted(plan["interleave_bytes"])
    if plan["channels"] != 4 or len(interleaves) < 2:
        parser.error("this architecture layout requires four channels and at least two interleaves")
    selected = []
    for interleave in (interleaves[0], interleaves[-1]):
        matches = [r for r in rows if (r["size_bytes"], r["delta_ps"], r["interleave_bytes"]) ==
                   (args.size_bytes, args.delta_ps, interleave) and r["analysis_status"] == "ok"]
        if len(matches) != 1:
            parser.error(f"missing analyzed example: {args.size_bytes} B, {interleave} B interleave, {args.delta_ps} ps")
        row = matches[0]
        data = json.loads((root / "cases" / row["case"] / "statistics.json").read_text(encoding="utf-8"))
        selected.append((row, data))
    output = (args.output or root / "plots_completion").resolve()
    output.mkdir(parents=True, exist_ok=True)
    setup_style()
    import matplotlib.pyplot as plt
    from matplotlib.lines import Line2D
    from matplotlib.patches import FancyBboxPatch, FancyArrowPatch, Patch, Rectangle

    channel_colors = ("#2274a5", "#e6a23c", "#45966a", "#9d75b0")
    fig = plt.figure(figsize=(14, 13))
    grid = fig.add_gridspec(3, 1, height_ratios=(3.1, 2.1, 3), left=.065, right=.97,
                          top=.89, bottom=.13, hspace=.47)
    fig.suptitle("Why interleaving and fragment spacing change completion time", fontsize=16, weight="bold", y=.982)
    cfg = next(iter(configs.values()))
    fig.text(.5, .955, f"4 channels · 1 Bank/channel · MOCS {cfg.selected_mocs}/channel · Pending {cfg.pending_limit}/channel"
             f" · Assembly timeout {plan['assembly_timeout_ps']/1e6:g} µs", ha="center", fontsize=10)

    ax = fig.add_subplot(grid[0])
    ax.set(xlim=(0, 1), ylim=(-.10, 1))
    ax.axis("off")
    ax.set_title("(a) Implemented write path and completion dependencies", loc="left", fontweight="bold", pad=14)

    def box(x, y, w, h, label, face="#eef4f8", edge="#6b8295", fontsize=8.5):
        ax.add_patch(FancyBboxPatch((x, y), w, h, boxstyle="round,pad=0.006,rounding_size=0.012",
                                  facecolor=face, edgecolor=edge, linewidth=.85))
        ax.text(x+w/2, y+h/2, label, ha="center", va="center", fontsize=fontsize, linespacing=1.5)

    def arrow(start, end, dashed=False, color="#4b6274"):
        ax.add_patch(FancyArrowPatch(start, end, arrowstyle="-|>", mutation_scale=9, linewidth=.9,
                                    linestyle="--" if dashed else "-", color=color))

    box(.005, .31, .155, .41, "Global input\n64 B per record\naddrᵢ = 64i; tᵢ = iΔ\nHost release", fontsize=9)
    box(.205, .31, .155, .41, "Address interleaver\nstripe = ⌊addr / I⌋\nchannel = stripe mod 4\nLocal DLU = 4 KiB", fontsize=8.6)
    arrow((.166, .515), (.199, .515))
    ax.plot([.366, .389], [.515, .515], color="#4b6274", lw=.9)
    ax.plot([.389, .389], [.20, .86], color="#4b6274", lw=.9)
    for ch in range(4):
        y = .78 - ch*.22
        ax.add_patch(FancyBboxPatch((.41, y-.015), .585, .18, boxstyle="round,pad=0.008,rounding_size=0.01",
                                  facecolor="#f8fafb", edgecolor="#dce3e8", linewidth=.7))
        ax.text(.428, y+.135, f"CH{ch}", ha="center", va="center", color=channel_colors[ch], weight="bold", fontsize=8)
        box(.458, y+.015, .075, .12, "Host FCFS\nUCIe / RX", fontsize=7.5)
        box(.564, y+.015, .142, .12, "DLU assembly\n64 fragments → Ready", fontsize=8)
        box(.755, y+.015, .137, .12, "Erase / program\n1 Bank (FCFS)", fontsize=8)
        box(.928, y+.015, .055, .12, "TX\nreply", fontsize=8)
        arrow((.389, y+.075), (.451, y+.075))
        arrow((.539, y+.075), (.557, y+.075))
        arrow((.712, y+.075), (.748, y+.075))
        arrow((.898, y+.075), (.921, y+.075))
    ax.text(.72, .985, "Program requires: DLU Ready + erase complete + legal page order", ha="center", fontsize=8.5)
    ax.text(.72, .02, "Erase may overlap collection; different Banks may operate in parallel.", ha="center", fontsize=8.5)
    # The timeout branch is a response path, not a direct device-to-source control wire.
    ax.plot([.635, .635, .083], [.135, -.035, -.035], color="#a33e31", lw=.9, linestyle="--")
    arrow((.083, -.035), (.083, .302), dashed=True, color="#a33e31")
    ax.text(.40, -.085, "Collecting timeout → failure reply → Host cancels remaining block-version work (no retry)",
            fontsize=8.5, ha="center", color="#8b3027")
    ax.text(.995, -.085, "Completion is recorded at Host.", fontsize=8.5, ha="right")

    ax = fig.add_subplot(grid[1])
    ax.set_title("(b) Same first 256 fragments: interleave size changes each local DLU's input span", loc="left", fontweight="bold", pad=28)
    for index, interleave in enumerate(interleaves):
        # This is the planned address mapping, including records later cancelled.
        mapped = footprint(16384, args.delta_ps, 4, interleave)
        for i, item in enumerate(mapped):
            ax.add_patch(Rectangle((i-.5, index-.29), 1, .58, facecolor=channel_colors[item["channel"]], edgecolor="none"))
        span = release_span(4, interleave, args.delta_ps)
        coefficient = 256 - 3*(interleave//64) - 1
        ax.text(266, index, f"{coefficient}Δ = {span/1e6:g} µs", va="center", fontsize=9)
    ax.set(xlim=(-.5, 350), ylim=(len(interleaves)-.45, -.65))
    ax.set_yticks(range(len(interleaves)), [f"I = {i} B" for i in interleaves])
    ax.set_xticks([0, 63, 127, 191, 255])
    ax.set_xlabel("Global fragment index i  (each colored cell = one 64 B fragment)", fontsize=9)
    ax.tick_params(axis="y", length=0)
    ax.spines[["left", "right", "top"]].set_visible(False)
    ax.spines["bottom"].set_bounds(0, 255)
    ax.text(266, -.52, "Local-DLU release span", fontsize=8.5, fontweight="bold")
    ax.legend(handles=[Patch(facecolor=c, label=f"CH{i}") for i, c in enumerate(channel_colors)],
              loc="lower left", bbox_to_anchor=(0, 1.01), frameon=False, ncol=4, fontsize=8, borderaxespad=0)
    ax.text(1, 1.045, f"Example Δ = {args.delta_ps/1000:g} ns", transform=ax.transAxes, ha="right", fontsize=9)

    ax = fig.add_subplot(grid[2])
    ax.set_title(f"(c) Recorded first-DLU assembly in each channel: {args.size_bytes//1024} KiB, Δ = {args.delta_ps/1000:g} ns",
                 loc="left", fontweight="bold", pad=13)
    evidence, tick_labels, ticks = [], [], []
    latest = 0
    for group, (row, data) in enumerate(selected):
        interleave = row["interleave_bytes"]
        mapped = footprint(args.size_bytes, args.delta_ps, 4, interleave)
        for ch in range(4):
            y = group*5 + ch
            contexts = [c for c in data["dlu_contexts"] if c["channel"] == ch and c["local_dlu"] == 0]
            if len(contexts) != 1:
                raise ValueError(f"example must have exactly one first-DLU context per channel: {row['case']}, CH{ch}")
            context = contexts[0]
            releases = [m["scheduled_release"] for m in mapped if m["channel"] == ch and m["local_dlu"] == 0]
            lo, hi = min(releases)/1e6, max(releases)/1e6
            opened = context["opened_at"]/1e6
            ready = context["ready_at"]
            end_ps = ready if ready is not None else context["retired_at"]
            if end_ps is None:
                raise ValueError("example assembly interval is still open")
            end = end_ps/1e6
            timed_out = context["termination"] == "assembly_timeout"
            color = "#a33e31" if timed_out else "#328164" if ready is not None else "#bc8a34"
            ax.plot([lo, hi], [y-.13]*2, lw=3, color="#a4adb5", solid_capstyle="butt")
            ax.plot([opened, end], [y+.13]*2, lw=4, color=color, solid_capstyle="butt")
            ax.plot(end, y+.13, marker="x" if timed_out else "o", color=color, ms=4)
            ax.text(max(hi, end)+.15, y, f"{'timeout' if timed_out else 'Ready' if ready is not None else 'retired'} {end:.3f}",
                    va="center", fontsize=8, color=color)
            latest = max(latest, hi, end)
            ticks.append(y)
            tick_labels.append(f"{interleave} B · CH{ch}")
            evidence.append(dict(case=row["case"], interleave_bytes=interleave, delta_ps=args.delta_ps,
                                 channel=ch, local_dlu=0, planned_first_release_ps=min(releases),
                                 planned_last_release_ps=max(releases), opened_at_ps=context["opened_at"],
                                 deadline_ps=context["deadline"], ready_at_ps=ready,
                                 retired_at_ps=context["retired_at"], termination=context["termination"],
                                 received_fragments=context["received_fragments"],
                                 workload_successful_dlus=row["successful_dlus"], workload_planned_dlus=row["planned_dlus"]))
        ax.text(.995, .99-group*.54, f"I = {interleave} B: {row['successful_dlus']}/{row['planned_dlus']} DLUs successful",
                transform=ax.transAxes, va="top", ha="right", fontsize=9, weight="bold",
                bbox=dict(facecolor="white", edgecolor="none", alpha=.9, pad=2))
    ax.set(xlim=(0, latest*1.24+1), ylim=(8.75, -.7), xlabel="Time from first scheduled release (µs)")
    ax.set_yticks(ticks, tick_labels, fontsize=8)
    ax.axhline(4, color="#d9e0e6", lw=.8)
    ax.set_axisbelow(True)
    ax.grid(axis="x", color="#e0e5e9", lw=.6)
    ax.legend(handles=[Line2D([0], [0], color=c, lw=4, label=l) for c, l in (
        ("#a4adb5", "Planned first-to-last release"), ("#a33e31", "Opened → timeout"), ("#328164", "Opened → Ready"))],
        loc="upper center", bbox_to_anchor=(.5, -.20), frameon=False, ncol=3, fontsize=8)
    fig.text(.065, .018,
             "Release span = [64C − (C−1)(I/64) − 1]Δ for this aligned input; actual timeout is measured from context opening.\n"
             "Coarser interleaving shortens each DLU's release span but shifts channel start times and Bank overlap. Functional model; uncalibrated.",
             fontsize=9, linespacing=1.5)
    files = save_figure(fig, output, "interleave-arrival-mechanism", args.formats)
    plt.close(fig)
    table = output / "mechanism-evidence.csv"
    csv_rows(table, evidence)
    files.append(table)
    provenance(root, output, "mechanism", inputs, files, {
        "example_cases": [r["case"] for r, _ in selected],
        "mapping_is_planned": True, "timeline_is_observed": True,
        "source_paths": ["src/policies/round_robin_interleaver.cpp", "src/runtime/write_assembly.cpp",
                         "src/runtime/write_path.cpp", "src/runtime/device_driver.cpp"],
    })
    print(output / "interleave-arrival-mechanism.pdf")


if __name__ == "__main__":
    main()
