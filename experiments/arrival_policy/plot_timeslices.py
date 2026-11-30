"""Paper Gantt charts from recorded Host handoffs, DLU states and Bank lifetimes."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import platform
import shutil
import sys
import tempfile

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from experiments.arrival_policy.analyze import analyze
from experiments.arrival_policy.run import verify_comparisons
from experiments.arrival_policy.workload import POLICIES, SHAPES, records
from experiments.common.config import load_run_configuration
from experiments.common.io import csv_rows, digest, read_csv, write_json
from experiments.common.provenance import script_hashes

COLORS = {"A": "#2166ac", "B": "#c56a17"}
LIGHT = {"A": "#d7e6f2", "B": "#f5e2cd"}
POLICY_NAMES = {"fcfs": "FCFS", "fill_open": "Fill-open"}


def load_run(root: Path):
    """Reanalyze hashed raw observations in scratch space; do not edit run CSVs."""
    manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    if manifest.get("experiment") != "arrival-policy-minimal-v1" or not manifest.get("complete"):
        raise ValueError("requires a complete arrival-policy-minimal-v1 experiment")
    rows = json.loads((root / "summary.json").read_text(encoding="utf-8"))
    expected = {(shape, policy) for shape in SHAPES for policy in POLICIES}
    if len(rows) != len(expected) or {(r["shape"], r["policy"]) for r in rows} != expected:
        raise ValueError("expected exactly two shapes x two policies")
    verify_comparisons(rows, root)
    cases, inputs = {}, {"manifest.json", "summary.json"}
    for row in rows:
        shape, policy = row["shape"], row["policy"]
        directory = root / shape / policy
        record = json.loads((directory / "result.json").read_text(encoding="utf-8"))
        if row != record["result"]:
            raise ValueError(f"summary differs from recorded result: {shape}/{policy}")
        inputs.add(f"{shape}/{policy}/result.json")
        for name in ("statistics.json", "input.ini", "effective.ini"):
            if digest(directory / name) != record["sha256"][name]:
                raise ValueError(f"changed recorded input: {shape}/{policy}/{name}")
            inputs.add(f"{shape}/{policy}/{name}")
        trace = f"workloads/{shape}.txt"
        if digest(root / trace) != row["trace_sha256"]:
            raise ValueError(f"changed workload: {trace}")
        inputs.add(trace)
        cfg = load_run_configuration(directory)
        if (cfg.channels, cfg.integer("device.geometry.dies_per_channel"),
            cfg.integer("device.geometry.banks_per_die"), cfg.text("host.send_policy")) != (1, 1, 1, policy):
            raise ValueError("timeline requires the recorded one-channel/Bank policy example")
        data = json.loads((directory / "statistics.json").read_text(encoding="utf-8"))
        with tempfile.TemporaryDirectory(prefix="hbf-policy-plot-") as scratch:
            temporary = Path(scratch)
            for name in ("input.ini", "effective.ini"):
                shutil.copy2(directory / name, temporary / name)
            measured = analyze(data, shape, temporary)
            if any(row.get(key) != value for key, value in measured.items()):
                raise ValueError(f"summary differs from raw observations: {shape}/{policy}")
            def numeric_csv(name):
                return [{k: v if k == "page" else int(v) for k, v in r.items()}
                        for r in read_csv(temporary / name)]
            cases[shape, policy] = dict(summary=row, cfg=cfg, handoffs=numeric_csv("handoffs.csv"),
                                        pages=numeric_csv("pages.csv"), bank=data["bank_operations"])
    return manifest, cases, inputs


def observed_intervals(cases):
    """Intervals retain ps precision, including genuine zero-duration waits."""
    intervals, events = [], []
    for (shape, policy), case in cases.items():
        for page in case["pages"]:
            for phase, start, end in (
                ("collecting", "opened", "ready"),
                ("ready_wait", "ready", "program_started"),
                ("program", "program_started", "programmed"),
                ("host_completion_tail", "programmed", "logical_finished"),
            ):
                intervals.append(dict(shape=shape, policy=policy, lane="DLU", page=page["page"],
                                      phase=phase, start_ps=page[start], end_ps=page[end],
                                      duration_ps=page[end]-page[start]))
        for op in case["bank"]:
            intervals.append(dict(shape=shape, policy=policy, lane="Bank 0", page="A" if op["block"] == 0 else "B",
                                  phase=op["kind"], start_ps=op["issued_at"], end_ps=op["completed_at"],
                                  duration_ps=op["completed_at"]-op["issued_at"]))
        events.extend(dict(shape=shape, policy=policy, **event) for event in case["handoffs"])
    return intervals, events


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="directory produced by arrival_policy/run.py")
    parser.add_argument("--output", type=Path, help="default: RUN/plots_timeslices")
    parser.add_argument("--formats", nargs="+", choices=("pdf", "svg", "png"), default=["pdf", "svg", "png"])
    args = parser.parse_args()
    root = args.run.resolve()
    manifest, cases, inputs = load_run(root)
    intervals, events = observed_intervals(cases)
    output = (args.output or root / "plots_timeslices").resolve()
    output.mkdir(parents=True, exist_ok=True)

    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.lines import Line2D
    from matplotlib.patches import Patch
    from matplotlib.ticker import MaxNLocator
    import numpy as np

    matplotlib.rcParams.update({
        "font.family": "DejaVu Sans", "font.size": 10, "axes.titlesize": 11,
        "axes.labelsize": 10, "xtick.labelsize": 9, "ytick.labelsize": 9,
        "axes.spines.top": False, "axes.spines.right": False,
        "pdf.fonttype": 42, "ps.fonttype": 42, "svg.fonttype": "none", "savefig.facecolor": "white",
    })
    files = []
    def save(fig, name):
        for extension in args.formats:
            path = output / f"{name}.{extension}"
            fig.savefig(path, dpi=300, bbox_inches="tight", pad_inches=.12)
            files.append(path)
        plt.close(fig)

    legend = [Patch(facecolor=COLORS[p], label=f"Page {p}") for p in ("A", "B")] + [
        Patch(facecolor="#e3e7eb", edgecolor="#64717d", label="Collecting"),
        Patch(facecolor="white", edgecolor="#64717d", hatch="////", label="Ready, waiting"),
        Patch(facecolor="#64717d", label="Program"),
        Patch(facecolor="#e3e7eb", edgecolor="#64717d", hatch="xx", label="Bank erase"),
        Line2D([0], [0], color="#36434f", marker="|", linestyle="none", markersize=9, label="Host handoff"),
        Line2D([0], [0], color="#36434f", marker="D", linestyle="none", markersize=4, label="DLU Ready"),
        Line2D([0], [0], color="#36434f", marker="o", linestyle="none", markersize=4, label="Host completion"),
    ]
    for shape in SHAPES:
        height = 8.8
        fig, axes = plt.subplots(2, 1, figsize=(12.8, height), sharex=True)
        fig.subplots_adjust(left=.105, right=.98, top=1-2.25/height, bottom=1.0/height, hspace=.48)
        stop = max(cases[shape, p]["summary"]["logical_completion_ps"] for p in POLICIES)/1e6
        release_times = sorted({r["at"]/1e6 for r in records(shape)})
        for ax, policy in zip(axes, POLICIES):
            case, rows = cases[shape, policy], [r for r in intervals if (r["shape"], r["policy"]) == (shape, policy)]
            summary = case["summary"]
            # Each tick is a recorded instantaneous handoff, never a fabricated send slot.
            for index, page in enumerate(("A", "B")):
                times = [r["handoff"]/1e6 for r in case["handoffs"] if r["page"] == page]
                ax.vlines(times, index-.22, index+.22, color=COLORS[page], lw=.75, zorder=4)
            for row in rows:
                y = (2 if row["page"] == "A" else 3) if row["lane"] == "DLU" else 4
                phase, page = row["phase"], row["page"]
                start, duration = row["start_ps"]/1e6, row["duration_ps"]/1e6
                if phase == "host_completion_tail":
                    ax.plot([start, start+duration], [y, y], color=COLORS[page], lw=1.3, linestyle=":", zorder=4)
                    continue
                face = COLORS[page] if phase == "program" else "white" if phase == "ready_wait" else LIGHT[page]
                hatch = "////" if phase == "ready_wait" else "xx" if phase == "erase" else None
                if duration:
                    ax.barh(y, duration, left=start, height=.48, color=face, edgecolor=COLORS[page],
                            hatch=hatch, linewidth=.7, zorder=3)
                if row["lane"] == "Bank 0":
                    ax.text(start+duration/2, y, f"{'E' if phase == 'erase' else 'P'}({page})", ha="center", va="center",
                            fontsize=8, color="white" if phase == "program" else COLORS[page], zorder=5,
                            bbox=dict(facecolor=LIGHT[page], edgecolor="none", pad=.8) if phase == "erase" else None)
            for page in case["pages"]:
                y = 2 if page["page"] == "A" else 3
                ax.plot(page["ready"]/1e6, y, "D", color="#263746", ms=4, zorder=6)
                ax.plot(page["logical_finished"]/1e6, y, "o", color="#263746", ms=4, zorder=6)
            completion = summary["logical_completion_ps"]/1e6
            ax.axvline(completion, color="#425466", lw=.9, ls="--", zorder=2)
            ax.text(completion, -.55, f"All done: {completion:.6f} µs", ha="right", va="bottom", fontsize=9)
            if shape == "batched":
                for at in release_times:
                    ax.axvline(at, color="#aeb8c2", lw=.8, ls=":", zorder=1)
            order = summary["handoff_order"].replace(" ", " → ")
            ax.set_title(f"{POLICY_NAMES[policy]}   |   handoff order: {order}\n"
                         f"A Ready: {summary['A_ready_ps']/1e6:.6f} µs; A program ends: {summary['A_programmed_ps']/1e6:.6f} µs",
                         loc="left", fontsize=10.5, pad=19)
            ax.set_yticks(range(5), ["Host A", "Host B", "DLU A", "DLU B", "Bank 0"])
            ax.set_ylim(4.65, -.85)
            ax.set_xlim(-stop*.02, stop*1.035)
            ax.set_axisbelow(True)
            ax.grid(axis="x", color="#e4e9ed", lw=.6)
            ax.tick_params(axis="y", length=0)
            ax.tick_params(axis="x", labelbottom=True)
            for y in range(5):
                ax.axhline(y, color="#eef1f4", lw=.6, zorder=0)
            ax.xaxis.set_major_locator(MaxNLocator(nbins=10))
        axes[-1].set_xlabel("Time from first Host release (µs)")
        fig.suptitle(f"Host send-policy timeline: {'batched arrivals' if shape == 'batched' else 'sparse arrivals (no-choice control)'}",
                     y=1-.12/height, fontsize=15, weight="bold")
        cfg = cases[shape, "fcfs"]["cfg"]
        fig.text(.5, 1-.53/height, f"Identical input per policy pair · 1 channel / 1 Bank · 2 × 4 KiB pages in independent blocks"
                 f" · MOCS {cfg.selected_mocs} · Pending {cfg.pending_limit}", ha="center", va="top", fontsize=9.5)
        fig.legend(handles=legend, loc="upper center", bbox_to_anchor=(.5, 1-.78/height), ncol=5,
                   frameon=False, fontsize=8.5, columnspacing=1.5)
        source_note = ("Release batches: A[0:32) at 0 µs; B[0:32) then A[32:64) at 2 µs; B[32:64) at 4 µs."
                       if shape == "batched" else "Input order: A[0:32), B[0:32), A[32:64), B[32:64); one 64 B fragment released every 100 ns.")
        fig.text(.105, .40/height, source_note, fontsize=8.7)
        fig.text(.105, .19/height, "Host rows show handoff events; bars show observed state/Bank lifetimes. Dotted DLU tails end at Host completion.", fontsize=8.5)
        fig.text(.105, -.01/height, "E = erase; P = program. Idle gaps retain their true duration. Functional timing model; uncalibrated.", fontsize=8.5, color="#555555")
        save(fig, f"{shape}-timeslices")

    # Expose the actual 64 handoffs around the competing batch at nanosecond scale.
    source = records("batched")
    competing_times = sorted({r["at"] for r in source if {s["page"] for s in source if s["at"] == r["at"]} == {"A", "B"}})
    if len(competing_times) != 1:
        raise ValueError("expected one competing release batch")
    origin = competing_times[0]
    zoom = {p: [r for r in cases["batched", p]["handoffs"] if r["released"] == origin] for p in POLICIES}
    end = max([r["handoff"] for batch in zoom.values() for r in batch]
              + [cases["batched", p]["summary"]["A_ready_ps"] for p in POLICIES])
    fig, axes = plt.subplots(2, 1, figsize=(12.8, 4.8), sharex=True)
    fig.subplots_adjust(left=.105, right=.98, top=.71, bottom=.23, hspace=.78)
    for ax, policy in zip(axes, POLICIES):
        for page in ("A", "B"):
            times = [(r["handoff"]-origin)/1000 for r in zoom[policy] if r["page"] == page]
            ax.vlines(times, -.15, .15, color=COLORS[page], lw=1.4)
            ax.text((min(times)+max(times))/2, .24, f"{page}: {len(times)} handoffs", ha="center", va="bottom", color=COLORS[page], fontsize=10)
        ready = (cases["batched", policy]["summary"]["A_ready_ps"]-origin)/1000
        ax.plot(ready, -.25, "D", color="#263746", ms=5)
        ax.annotate(f"A Ready: +{ready:.3f} ns", (ready, -.25), xytext=(-5, -8), textcoords="offset points",
                    ha="right", va="top", fontsize=8.5)
        ax.set_yticks([0], [POLICY_NAMES[policy]])
        ax.set_ylim(-.8, .7)
        ax.set_xlim(-2, (end-origin)/1000+5)
        ax.spines[["left", "top", "right"]].set_visible(False)
        ax.tick_params(axis="y", length=0)
        ax.grid(axis="x", color="#e4e9ed", lw=.6)
    axes[-1].set_xlabel(f"Time after the {origin/1e6:g} µs release batch (ns)")
    fig.suptitle("Competing batch: actual Host handoff order", fontsize=15, weight="bold", y=.97)
    fig.text(.5, .87, "A is already half assembled; B's first half and A's remaining half become available together.", ha="center", fontsize=10)
    fig.legend(handles=[Line2D([0], [0], color=COLORS[p], marker="|", markersize=10, linestyle="none", label=f"Page {p}") for p in ("A", "B")],
               loc="upper center", bbox_to_anchor=(.5, .83), ncol=2, frameon=False, fontsize=9)
    fig.text(.105, .065, "Each tick is one original 64 B handoff. Tick width is graphical; no transmission duration is inferred.", fontsize=9)
    fig.text(.105, .025, "FCFS follows the B-first input order; fill-open prioritizes A's remaining fragments. Times come from recorded events.", fontsize=9)
    save(fig, "batched-send-zoom")

    for name, rows in (("timeslice-intervals.csv", intervals), ("handoff-events.csv", events)):
        path = output / name
        csv_rows(path, rows)
        files.append(path)
    write_json(output / "timeslices-provenance.json", {
        "created_utc": datetime.now(timezone.utc).isoformat(), "run": str(root),
        "command": [sys.executable, *sys.argv], "cwd": str(Path.cwd()),
        "python": sys.version, "platform": platform.platform(),
        "matplotlib": matplotlib.__version__, "numpy": np.__version__,
        "input_sha256": {p: digest(root / p) for p in sorted(inputs)},
        "script_sha256": script_hashes(Path(__file__).resolve().parent),
        "output_sha256": {p.name: digest(p) for p in files},
        "raw_analysis_revalidated": True, "complete": manifest["complete"],
        "time_units": {"raw_and_csv": "ps", "overview": "us", "send_zoom": "ns relative to competing release"},
        "semantics": {"handoffs": "instantaneous observed events, not link-occupancy intervals",
                      "collecting": "opened to ready", "ready_wait": "ready to program_started",
                      "program": "program_started to programmed", "host_completion_tail": "programmed to logical_finished",
                      "bank": "issued_at to completed_at", "idle": "gaps are not compressed"},
    })
    print(output)


if __name__ == "__main__":
    main()
