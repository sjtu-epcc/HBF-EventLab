"""Validated inputs and vector export shared by this experiment's paper figures."""
from __future__ import annotations

from collections import Counter, defaultdict
from datetime import datetime, timezone
import json
from pathlib import Path
import platform
import sys

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from experiments.common.config import load_run_configuration, OUTPUT_PATHS
from experiments.common.io import digest, write_json
from experiments.interleave_arrival.plan import cases, case_name, validate_plan

COLORS = ("#bdd7e7", "#6baed6", "#3182bd", "#08519c")


def load_run(root: Path):
    """Check recorded inputs/configuration and recompute time/outcomes from raw work."""
    manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    if manifest.get("experiment") != "interleave-arrival-v1":
        raise ValueError("expected an interleave-arrival-v1 run")
    plan = validate_plan(manifest["plan"])
    rows = json.loads((root / "summary.json").read_text(encoding="utf-8"))
    expected = {case_name(c): c for c in cases(plan)}
    inputs = {"manifest.json", "summary.json"}
    seen, configs = set(), {}
    fixed = None
    for row in rows:
        name = row["case"]
        if name not in expected or name in seen:
            raise ValueError(f"unknown or duplicate case: {name}")
        seen.add(name)
        if any(row[k] != v for k, v in expected[name].items()):
            raise ValueError(f"summary differs from plan: {name}")
        path = root / "cases" / name
        record = json.loads((path / "result.json").read_text(encoding="utf-8"))
        inputs.add(f"cases/{name}/result.json")
        if record["result"] != row:
            raise ValueError(f"summary differs from per-case result: {name}")
        if row["analysis_status"] != "ok":
            continue
        for file, key in (("statistics.json", "statistics_sha256"),
                          ("effective.ini", "effective_sha256"), ("input.ini", "input_sha256")):
            if digest(path / file) != record[key]:
                raise ValueError(f"changed recorded input: {name}/{file}")
            inputs.add(f"cases/{name}/{file}")
        trace = f'n{row["size_bytes"]}-d{row["delta_ps"]}.txt'
        if digest(root / "workloads" / trace) != record["trace_sha256"] or record["trace_sha256"] != manifest["workload_sha256"][trace]:
            raise ValueError(f"changed shared workload: {trace}")
        inputs.add(f"workloads/{trace}")
        cfg = load_run_configuration(path)
        if (cfg.channels, cfg.integer("address.interleave_bytes"), cfg.integer("device.selected.assembly_timeout_ps")) != (
                plan["channels"], row["interleave_bytes"], plan["assembly_timeout_ps"]):
            raise ValueError(f"configuration differs from plan: {name}")
        invariant = {k: v for k, v in cfg.values.items() if k not in OUTPUT_PATHS | {"address.interleave_bytes"}}
        if fixed is not None and invariant != fixed:
            raise ValueError("comparison requires identical settings except interleave")
        fixed, configs[name] = invariant, cfg
        data = json.loads((path / "statistics.json").read_text(encoding="utf-8"))
        work = data["logical_work"]
        if len(work) != row["size_bytes"] // 64 or data["time_unit"] != "tick":
            raise ValueError(f"invalid work count or time unit: {name}")
        groups = defaultdict(list)
        for item in work:
            groups[item["channel"], item["local_byte"] // 4096].append(item)
        outcomes = Counter()
        for items in groups.values():
            if len(items) != 64 or any(w["result"] not in ("success", "failed", "pending") for w in items):
                raise ValueError(f"invalid local DLU: {name}")
            outcomes["unfinished" if any(w["result"] == "pending" for w in items)
                     else "successful" if all(w["result"] == "success" for w in items) else "failed"] += 1
        for key in ("successful", "failed", "unfinished"):
            if outcomes[key] != row[key + "_dlus"]:
                raise ValueError(f"raw/summary outcome mismatch: {name}")
        terminal = None if outcomes["unfinished"] else max(w["finished"] for w in work)
        if (len(groups), terminal, data["at"], data["stop_reason"]) != (
                row["planned_dlus"], row["logical_completion_ps"], row["simulation_end_ps"], row["stop_reason"]):
            raise ValueError(f"raw/summary completion mismatch: {name}")
    if manifest["scan_complete"] and seen != set(expected):
        raise ValueError("complete manifest has missing cases")
    if not configs:
        raise ValueError("no validated case available")
    return manifest, rows, configs, inputs


def status(row: dict | None) -> str:
    if row is None or row["analysis_status"] != "ok":
        return "missing_or_error"
    if row["stop_reason"] != "Completed" or row["unfinished_dlus"]:
        return "unfinished"
    return "success" if row["successful_dlus"] == row["planned_dlus"] else "failed"


def setup_style():
    import matplotlib
    matplotlib.use("Agg")
    matplotlib.rcParams.update({
        "font.family": "DejaVu Sans", "font.size": 10, "axes.titlesize": 11,
        "axes.labelsize": 10, "xtick.labelsize": 9, "ytick.labelsize": 9,
        "pdf.fonttype": 42, "ps.fonttype": 42, "svg.fonttype": "none",
        "axes.spines.top": False, "axes.spines.right": False,
        "savefig.facecolor": "white",
    })


def save_figure(fig, output: Path, name: str, formats: list[str]) -> list[Path]:
    paths = []
    for extension in formats:
        path = output / f"{name}.{extension}"
        fig.savefig(path, dpi=300, bbox_inches="tight", pad_inches=.12)
        paths.append(path)
    return paths


def provenance(root: Path, output: Path, name: str, inputs: set[str], files: list[Path], details: dict):
    import matplotlib
    import numpy
    here = Path(__file__).resolve().parent
    write_json(output / f"{name}-provenance.json", {
        "created_utc": datetime.now(timezone.utc).isoformat(), "run": str(root),
        "command": [sys.executable, *sys.argv], "cwd": str(Path.cwd()),
        "python": sys.version, "platform": platform.platform(),
        "matplotlib": matplotlib.__version__, "numpy": numpy.__version__,
        "input_sha256": {p: digest(root / p) for p in sorted(inputs)},
        "plot_script_sha256": {p.name: digest(p) for p in sorted(here.glob("plot*.py"))},
        "output_sha256": {p.name: digest(p) for p in files}, **details,
    })
