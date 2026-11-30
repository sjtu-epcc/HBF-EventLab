"""Gantt figures for all fourteen recorded read-scheduling/window diagnostics."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import platform
import sys

ROOT = Path(__file__).resolve().parents[2]
if __package__ in (None, ""):
    sys.path.insert(0, str(ROOT))

from experiments.common.config import load_run_configuration
from experiments.common.io import csv_rows, digest, write_json
from experiments.common.provenance import script_hashes
from experiments.read_scheduling.analyze import analyze
from experiments.read_scheduling.run import verify_comparisons
from experiments.read_scheduling.workload import START, POLICIES, cases, records

COLORS = {
    "ingress": "#dbe1e7", "window": "#b9a2d2", "wait": "#667889",
    "sense": "#2679b2", "program": "#cf761f", "erase": "#8c939a",
    "collecting": "#f5dfc5", "cache": "#26805e", "event": "#273b4b",
}


def load_run(root: Path):
    """Validate hashes and reanalyze raw JSON without rewriting experiment CSVs."""
    manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    if manifest.get("experiment") != "read-scheduling-minimal-v1" or not manifest.get("complete"):
        raise ValueError("requires a complete read-scheduling-minimal-v1 experiment")
    plan = cases()
    if manifest["cases"] != plan:
        raise ValueError("recorded cases differ from this version of the diagnostic")
    rows = json.loads((root / "summary.json").read_text(encoding="utf-8"))
    if len(rows) != len(plan) or {r["name"] for r in rows} != {c["name"] for c in plan}:
        raise ValueError("expected exactly fourteen unique cases")
    verify_comparisons(rows, root)
    summary = {r["name"]: r for r in rows}
    loaded, inputs = {}, {"manifest.json", "summary.json"}
    for case in plan:
        name, row = case["name"], summary[case["name"]]
        directory = root / name
        record = json.loads((directory / "result.json").read_text(encoding="utf-8"))
        if record["result"] != row or row["exit_code"] != 0:
            raise ValueError(f"invalid recorded result: {name}")
        inputs.add(f"{name}/result.json")
        for file in ("statistics.json", "input.ini", "effective.ini"):
            if digest(directory / file) != record["sha256"][file]:
                raise ValueError(f"changed recorded input: {name}/{file}")
            inputs.add(f"{name}/{file}")
        trace = f"workloads/{case['shape']}.txt"
        if digest(root / trace) != row["trace_sha256"]:
            raise ValueError(f"changed workload: {trace}")
        inputs.add(trace)
        cfg = load_run_configuration(directory)
        if (cfg.channels, cfg.integer("device.geometry.dies_per_channel"), cfg.integer("device.geometry.banks_per_die"),
            cfg.text("host.read_hint_mode")) != (1, 1, 1, case["hints"]):
            raise ValueError("timeline requires the recorded one-channel/Bank hint configuration")
        data = json.loads((directory / "statistics.json").read_text(encoding="utf-8"))
        if data["time_unit"] != "tick":
            raise ValueError("expected simulator Tick timestamps (1 ps)")
        measured = analyze(data, case, config=cfg)
        if any(row.get(key) != value for key, value in measured.items()):
            raise ValueError(f"summary differs from raw observations: {name}")
        attempts = {a["id"]: a for a in data["attempts"]}
        work = {w["id"]: w for w in data["logical_work"]}
        source = {r["id"]: r for r in records(case["shape"], cfg.pages_per_block)}
        reads = []
        for path in data["read_paths"]:
            attempt = attempts[path["attempt"]]
            item = work[attempt["work_ids"][0]]
            original = source[item["global_id"]]
            reads.append(dict(**path, global_id=item["global_id"], released=original["at"],
                              handoff=attempt["handoff"], accepted=attempt["accepted"],
                              delivered=attempt["delivered"], logical_finished=item["finished"]))
        reads.sort(key=lambda r: r["global_id"])
        for index, read in enumerate(reads, 1):
            read["label"] = f"R{index}"
        bank = [b for b in data["bank_operations"] if b["issued_at"] >= START]
        writes = [d for d in data["dlu_contexts"] if d["opened_at"] >= START]
        if bool(writes) != (case["shape"] in ("competition", "nonpreemptive")) or len(writes) > 1:
            raise ValueError(f"unexpected measured write contexts: {name}")
        write = None
        if writes:
            d = writes[0]
            members = [w for w in work.values() if w["local_byte"]//4096 == d["local_dlu"]]
            write = dict(**d, logical_finished=max(w["finished"] for w in members))
        loaded[name] = dict(case=case, summary=row, cfg=cfg, reads=reads, bank=bank, write=write,
                            releases=data["read_window_releases"])
    return manifest, loaded, inputs


def observations(loaded):
    """Build plot intervals and point events from recorded milestones, in raw ps."""
    intervals, events = [], []
    for name, item in loaded.items():
        bank = {b["ticket"]: b for b in item["bank"]}
        def interval(lane, phase, start, end):
            if not (type(start) is int and type(end) is int and START <= start <= end):
                raise ValueError(f"invalid measured interval: {name}/{lane}/{phase}")
            intervals.append(dict(case=name, lane=lane, phase=phase, start_ps=start, end_ps=end, duration_ps=end-start))
        def event(lane, kind, at, detail=""):
            events.append(dict(case=name, lane=lane, event=kind, at_ps=at, detail=detail))
        for read in item["reads"]:
            label = read["label"]
            interval(label, "ingress", read["released"], read["accepted"])
            event(label, "host_release", read["released"])
            event(label, "handoff", read["handoff"])
            event(label, "accepted", read["accepted"])
            if read["window_entered_at"] is not None:
                interval(label, "window", read["window_entered_at"], read["window_left_at"])
                event(label, "window_entered", read["window_entered_at"])
                event(label, "window_release" if read["release_reason"] is not None else "window_removed",
                      read["window_left_at"], read["release_reason"] or "cache removal; no release")
                wait_start = read["window_left_at"]
            else:
                wait_start = read["accepted"]
            interval(label, "service_wait", wait_start, read["service_at"])
            if read["service"] == "sense":
                op = bank[read["bank_ticket"]]
                interval(label, "sense", op["issued_at"], op["completed_at"])
                tail_start = op["completed_at"]
            else:
                event(label, "cache_pin", read["service_at"])
                tail_start = read["service_at"]
            # Cache service_at is a pin/start event, so this tail can include Cache access.
            interval(label, "completion_tail", tail_start, read["delivered"])
            event(label, "response_delivered", read["delivered"])
        if item["write"]:
            write = item["write"]
            for phase, start, end in (("collecting", "opened_at", "ready_at"),
                                      ("write_wait", "ready_at", "program_started_at"),
                                      ("program", "program_started_at", "retired_at"),
                                      ("completion_tail", "retired_at", "logical_finished")):
                interval("W DLU", phase, write[start], write[end])
            event("W DLU", "write_ready", write["ready_at"])
            event("W DLU", "write_completed", write["logical_finished"])
        for op in item["bank"]:
            interval("Bank 0", op["kind"], op["issued_at"], op["completed_at"])
    return intervals, events


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="directory produced by read_scheduling/run.py")
    parser.add_argument("--output", type=Path, help="default: RUN/plots_timeslices")
    parser.add_argument("--formats", nargs="+", choices=("pdf", "svg", "png"), default=["pdf", "svg", "png"])
    args = parser.parse_args()
    root = args.run.resolve()
    manifest, loaded, inputs = load_run(root)
    intervals, events = observations(loaded)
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
        "font.family": "DejaVu Sans", "font.size": 10, "axes.titlesize": 10,
        "axes.labelsize": 10, "xtick.labelsize": 9, "ytick.labelsize": 9,
        "axes.spines.top": False, "axes.spines.right": False,
        "pdf.fonttype": 42, "ps.fonttype": 42, "svg.fonttype": "none", "savefig.facecolor": "white",
    })
    legend = [
        Patch(facecolor=COLORS["window"], label="Read window"),
        Patch(facecolor="white", edgecolor=COLORS["wait"], hatch="////", label="Waiting for service"),
        Patch(facecolor=COLORS["sense"], label="Sense"),
        Patch(facecolor=COLORS["collecting"], edgecolor=COLORS["program"], label="Write collecting"),
        Patch(facecolor=COLORS["program"], label="Program"),
        Patch(facecolor=COLORS["erase"], hatch="xx", label="Erase"),
        Line2D([0], [0], color=COLORS["event"], marker="^", linestyle="none", ms=5, label="Window release"),
        Line2D([0], [0], color="#8f2e68", marker="x", linestyle="none", ms=6, label="Removed, no release"),
        Line2D([0], [0], color=COLORS["cache"], marker="D", linestyle="none", ms=4, label="Cache pin / start"),
        Line2D([0], [0], color=COLORS["event"], marker="o", linestyle="none", ms=4, label="Response / completion"),
    ]
    files, coverage = [], {}
    def save(fig, name, names):
        coverage[name] = list(dict.fromkeys(names))
        for extension in args.formats:
            path = output / f"{name}.{extension}"
            fig.savefig(path, dpi=300, bbox_inches="tight", pad_inches=.12)
            files.append(path)
        plt.close(fig)

    def panel(ax, name, unit, xlim, title):
        item = loaded[name]
        scale = 1e6 if unit == "µs" else 1000
        time = lambda t: (t-START)/scale
        labels = (["W DLU"] if item["write"] else []) + [r["label"] for r in item["reads"]] + ["Bank 0"]
        ys = {label: index for index, label in enumerate(labels)}
        for row in (r for r in intervals if r["case"] == name):
            y, phase = ys[row["lane"]], row["phase"]
            start, end = time(row["start_ps"]), time(row["end_ps"])
            if phase == "completion_tail":
                ax.plot([start, end], [y, y], color=COLORS["event"], lw=1, ls=":", zorder=3)
                continue
            waiting = phase in ("service_wait", "write_wait")
            edge = COLORS["program"] if phase in ("collecting", "write_wait") else COLORS["wait"]
            face = "white" if waiting else COLORS[phase]
            hatch = "////" if waiting else "xx" if phase == "erase" else None
            if end > start:
                ax.barh(y, end-start, left=start, height=.42, color=face, edgecolor=edge, linewidth=.55, hatch=hatch, zorder=3)
            if row["lane"] == "Bank 0":
                # Suppress labels when only a tiny clipped edge of an operation is visible.
                left, right = max(start, xlim[0]), min(end, xlim[1])
                if right-left > (xlim[1]-xlim[0])*.035:
                    text = {"erase": "E", "program": "P", "sense": "S"}[phase]
                    ax.text((left+right)/2, y, text, ha="center", va="center", color="white", fontsize=8, zorder=4,
                            bbox=dict(facecolor=COLORS["erase"], edgecolor="none", pad=.5) if phase == "erase" else None)
        for event in (e for e in events if e["case"] == name):
            y, t, kind = ys[event["lane"]], time(event["at_ps"]), event["event"]
            if kind == "host_release":
                ax.plot(t, y, "o", color="#637484", markerfacecolor="white", ms=3.5, zorder=5)
            elif kind == "window_release":
                ax.plot(t, y-.25, "^", color=COLORS["event"], ms=5, zorder=6)
            elif kind == "window_removed":
                ax.plot(t, y-.25, "x", color="#8f2e68", ms=6, mew=1.2, zorder=7)
            elif kind == "cache_pin":
                ax.plot(t, y+.12, "D", color=COLORS["cache"], ms=4.5, zorder=7)
            elif kind in ("response_delivered", "write_completed"):
                ax.plot(t, y, "o", color=COLORS["event"], ms=3.5, zorder=6)
        ax.set_yticks(list(ys.values()), labels)
        ax.set_ylim(len(labels)-.35, -.65)
        ax.set_xlim(*xlim)
        ax.set_title(title, loc="left", fontsize=10, pad=12, linespacing=1.5)
        ax.set_xlabel(f"Time after measurement start ({unit})", fontsize=9)
        ax.tick_params(axis="y", length=0)
        ax.set_axisbelow(True)
        ax.grid(axis="x", color="#e1e6eb", lw=.6)
        for y in ys.values():
            ax.axhline(y, color="#edf0f3", lw=.6, zorder=0)
        ax.xaxis.set_major_locator(MaxNLocator(nbins=7))

    def canvas(nrows, title, subtitle, row_height=2.35):
        height = 2.55 + nrows*row_height + max(0, nrows-1)*.55
        fig, axes = plt.subplots(nrows, 2, figsize=(14, height), squeeze=False)
        fig.subplots_adjust(left=.065, right=.985, top=1-2.0/height, bottom=1.1/height, hspace=.72, wspace=.20)
        fig.suptitle(title, fontsize=15, weight="bold", y=1-.12/height)
        fig.text(.5, 1-.51/height, subtitle, ha="center", va="top", fontsize=9.5)
        fig.legend(handles=legend, loc="upper center", bbox_to_anchor=(.5, 1-.78/height), frameon=False,
                   ncol=5, fontsize=8.5, columnspacing=1.4)
        fig.text(.065, .37/height, "Time origin: 10 µs, after initialization through normal writes. Same Bank; idle time is not compressed. E/P/S = erase/program/sense.", fontsize=8.5)
        fig.text(.065, .16/height, "Hollow circles: Host release. Gray: release-to-acceptance. Dotted tails: remaining service/response time. Functional model; uncalibrated.", fontsize=8.3)
        return fig, axes

    names = [f"competition-w{wait}-{policy}" for wait in (0, 50_000, 1_000_000) for policy in POLICIES]
    upper = max(loaded[n]["summary"]["measurement_finished_ps"]-START for n in names)/1e6
    fig, axes = canvas(3, "Read scheduling × read-window delay", "Host FCFS · NAND FCFS vs. read-priority · 1 channel / 1 Bank · Same input and resource budgets")
    for ax, name in zip(axes.flat, names):
        item = loaded[name]
        c, r = item["case"], item["summary"]
        title = f"{'FCFS' if c['policy']=='fcfs' else 'Read-priority'} · window {c['wait']/1000:g} ns\n"
        title += f"Read latency {r['read_max_end_to_end_ps']/1e6:.6f} µs; W program ends at +{(r['program_finished_ps']-START)/1e6:.6f} µs"
        panel(ax, name, "µs", (-.025, upper*1.035), title)
    save(fig, "scheduling-timeslices", names)

    names = [f"nonpreemptive-{policy}" for policy in POLICIES]
    upper = max(loaded[n]["summary"]["measurement_finished_ps"]-START for n in names)/1e6
    fig, axes = canvas(1, "Read-priority does not preempt an active program", "Read released at +1.2 µs · Window wait = 0 · Both policies observe the same active Bank operation")
    for ax, name in zip(axes.flat, names):
        row = loaded[name]["summary"]
        title = f"{'FCFS' if row['policy']=='fcfs' else 'Read-priority'}\nRead end-to-end latency: {row['read_max_end_to_end_ps']/1e6:.6f} µs"
        panel(ax, name, "µs", (-.025, upper*1.035), title)
    save(fig, "nonpreemptive-timeslices", names)

    names = ["timer", "threshold", "tail", "single"]
    descriptions = {"timer": "Timer · 4 reads · threshold disabled", "threshold": "Quantity trigger · 4 reads · threshold 4",
                    "tail": "Tail of 3 reads · threshold 4", "single": "Final singleton · threshold 4"}
    upper = max(loaded[n]["summary"]["measurement_finished_ps"]-START for n in names)/1000
    fig, axes = canvas(2, "Read-window release: timer and quantity trigger", "Window = 200 ns · Cold reads to different initialized pages · Tail cases have no later input", row_height=2.7)
    for ax, name in zip(axes.flat, names):
        batch = loaded[name]["releases"][0]
        title = descriptions[name] + f"\n{batch['reason']} release at +{(batch['at']-START)/1000:.3f} ns ({len(batch['members'])} members)"
        panel(ax, name, "ns", (-8, upper*1.045), title)
    save(fig, "window-trigger-timeslices", names)

    names = ["single", "batch"]
    upper = max(loaded[n]["summary"]["measurement_finished_ps"]-START for n in names)/1000
    fig, axes = canvas(1, "An explicit Batch hint releases the read immediately", "Identical one-read trace · Window = 200 ns · Threshold = 4 · Only the Host read hint changes")
    for ax, name in zip(axes.flat, names):
        batch = loaded[name]["releases"][0]
        title = f"{'Regular hint' if name=='single' else 'Explicit tail-Batch hint'}\n{batch['reason']} release at +{(batch['at']-START)/1000:.3f} ns"
        panel(ax, name, "ns", (-5, upper*1.045), title)
    save(fig, "batch-hint-timeslices", names)

    name = "cache-removal"
    item = loaded[name]
    upper = (item["summary"]["measurement_finished_ps"]-START)/1000
    sense_end = (item["bank"][0]["completed_at"]-START)/1000
    fig, axes = canvas(1, "Cache availability removes a read without releasing its window", "Three fragments from the same page · Window = 200 ns · Threshold = 2 · One sense and two Cache services", row_height=2.7)
    fig.subplots_adjust(bottom=1.3/fig.get_figheight())
    panel(axes[0, 0], name, "ns", (-3, upper*1.06), "Full measured timeline\nR1/R2 released by threshold; R3 later leaves on a Cache hit")
    panel(axes[0, 1], name, "ns", (sense_end-2, upper+1), "Zoom near sense completion\nR3 removal (×) is distinct from a window release (▲)")
    fig.text(.065, .57/fig.get_figheight(), "Cache diamonds mark pin/start events, not completed reads or Bank occupancy. R3 has no release_reason in the recorded statistics.", fontsize=8.5)
    save(fig, "cache-removal-timeslices", [name])

    for filename, rows in (("timeslice-intervals.csv", intervals), ("timeslice-events.csv", events)):
        path = output / filename
        csv_rows(path, rows)
        files.append(path)
    read_values = [dict(case=name, **r) for name, item in loaded.items() for r in item["reads"]]
    path = output / "read-milestones.csv"
    csv_rows(path, read_values)
    files.append(path)
    if set(loaded) != {name for group in coverage.values() for name in group}:
        raise ValueError("some experiment cases are missing from the figures")
    write_json(output / "timeslices-provenance.json", {
        "created_utc": datetime.now(timezone.utc).isoformat(), "run": str(root),
        "command": [sys.executable, *sys.argv], "cwd": str(Path.cwd()),
        "python": sys.version, "platform": platform.platform(), "matplotlib": matplotlib.__version__, "numpy": np.__version__,
        "input_sha256": {p: digest(root / p) for p in sorted(inputs)},
        "script_sha256": script_hashes(Path(__file__).resolve().parent),
        "output_sha256": {p.name: digest(p) for p in files}, "figure_cases": coverage,
        "raw_analysis_revalidated": True, "complete": manifest["complete"], "origin_ps": START,
        "units": {"csv": "absolute ps", "scheduling": "us after origin", "window_and_cache": "ns after origin"},
        "semantics": {"window": "entered to left; left can be release OR removal",
                      "service_wait": "left (or accepted if no window) to service_at",
                      "sense_and_bank": "recorded issued_at to completed_at",
                      "cache": "service_at is a pin/start point; no cache-duration or Bank interval inferred",
                      "completion_tail": "sense completion or cache pin/start to response delivery",
                      "zero_wait": "recorded point event; no artificial positive-duration bar"},
    })
    print(output)


if __name__ == "__main__":
    main()
