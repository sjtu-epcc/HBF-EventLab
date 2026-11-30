"""Plot recorded capacity ratios as 3-D bars, with white=0 and one dark hue=1.

One two-panel figure is written per input-order/Pending/program-time slice.
Simulation and analysis are separate: this script never runs the simulator.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import math
import os
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
if __package__ in (None, ""):
    sys.path.insert(0, str(ROOT))

from experiments.common.config import load_run_configuration
from experiments.common.io import digest, write_json
from experiments.capacity.plan import cases, validate_plan

METRICS = (
    ("dlu_success_ratio", "Original-DLU success", "successful_dlus", "planned_dlus"),
    ("timeout_context_ratio", "Assembly-context timeout", "timeout_contexts", "opened_contexts"),
)
FACTORS = ("order", "open_dlus", "mocs_selected", "pending_limit", "program_ps")
ORDER_LABELS = {"dlu_major": "DLU-major", "fragment_round_robin": "Fragment round-robin"}


def read_inputs(root: Path):
    """Check configuration and ratio semantics without rewriting run artifacts."""
    import json

    inputs = {}

    def read(path):
        inputs[path.relative_to(root).as_posix()] = digest(path)
        return json.loads(path.read_text(encoding="utf-8"))

    manifest = read(root / "manifest.json")
    plan = validate_plan(manifest["plan"])
    rows = read(root / "summary.json")
    expected = {tuple(c[k] for k in FACTORS) for c in cases(plan)}
    seen = set()
    for row in rows:
        key = tuple(row[k] for k in FACTORS)
        if key not in expected or key in seen:
            raise ValueError(f"Unexpected or duplicate case: {row['case']}")
        seen.add(key)
        directory = root / "cases" / row["case"]
        if read(directory / "result.json")["result"] != row:
            raise ValueError(f"Summary/result mismatch: {row['case']}")
        if row["analysis_status"] == "harness_error":
            continue
        if row["analysis_status"] != "ok":
            raise ValueError(f"Unknown analysis status: {row['case']}")
        cfg = load_run_configuration(directory)
        for name in ("input.ini", "effective.ini"):
            path = directory / name
            inputs[path.relative_to(root).as_posix()] = digest(path)
        for field, config_key in (
            ("open_dlus", "host.max_open_dlus_per_channel"),
            ("mocs_selected", "device.selected.mocs_selected"),
            ("pending_limit", "device.capabilities.max_pending_write_dlus"),
            ("program_ps", "execution.media_timing.program_ps"),
        ):
            if row[field] != cfg.integer(config_key):
                raise ValueError(f"Summary/configuration mismatch: {row['case']}/{field}")
        if row["stop_reason"] not in ("Completed", "Stalled", "LimitReached"):
            raise ValueError(f"Unknown simulator stop reason: {row['case']}")
        for metric, _, numerator, denominator in METRICS:
            value = row[metric]
            expected_ratio = row[numerator] / row[denominator] if row[denominator] else None
            if value is None and expected_ratio is None:
                continue
            if (value is None or expected_ratio is None or not math.isfinite(value)
                    or not 0 <= value <= 1 or not math.isclose(value, expected_ratio, abs_tol=1e-12)):
                raise ValueError(f"Invalid ratio: {row['case']}/{metric}")
    if manifest.get("scan_complete") and (seen != expected or any(r["analysis_status"] != "ok" for r in rows)):
        raise ValueError("scan_complete disagrees with recorded observations")
    return plan, rows, inputs


def grid(rows, xs, ys, metric):
    """Keep unavailable observations distinct from measured zero-height bars."""
    lookup = {(r["open_dlus"], r["mocs_selected"]): r for r in rows}
    result = []
    for yi, y in enumerate(ys):
        for xi, x in enumerate(xs):
            row = lookup.get((x, y))
            if row is None or row["analysis_status"] != "ok":
                value, status = None, "N/A"
            elif row["stop_reason"] != "Completed":
                value, status = None, "C"
            elif row.get(metric) is None:
                value, status = None, "—"
            else:
                value, status = row[metric], "observed"
            result.append((xi, yi, value, status))
    return result


def draw_panel(ax, cells, xs, ys, cmap, title, elev, azim, annotate):
    import numpy as np
    from mpl_toolkits.mplot3d.art3d import Poly3DCollection

    width, depth = .64, .62
    valid = [(x, y, value) for x, y, value, _ in cells if value is not None and value > 0]
    if valid:
        x, y, value = np.array(valid).T
        # Lighting would change the specified value-to-color mapping on each face.
        ax.bar3d(x-width/2, y-depth/2, np.zeros_like(value), width, depth, value,
                 color=cmap(value), shade=False, edgecolor="#516071", linewidth=.35,
                 zsort="average")
    for x, y, value, status in cells:
        if value == 0 or value is None:
            vertices = [(x-width/2, y-depth/2, 0), (x+width/2, y-depth/2, 0),
                        (x+width/2, y+depth/2, 0), (x-width/2, y+depth/2, 0)]
            face = "white" if value == 0 else "#dedede"
            ax.add_collection3d(Poly3DCollection([vertices], facecolors=face,
                                                edgecolors="#68737d", linewidths=.65,
                                                hatch=None if value == 0 else "///"))
        if value is None:
            ax.text(x, y, .035, status, ha="center", va="bottom", fontsize=6.5, color="#444444",
                    zorder=1000, bbox={"facecolor": "white", "edgecolor": "none", "pad": .4})
        elif annotate:
            ax.text(x, y, value+.025, f"{value:.2f}", ha="center", va="bottom", fontsize=6.5, zorder=1000)
    ax.set_proj_type("ortho")
    ax.view_init(elev=elev, azim=azim)
    ax.set_box_aspect((1.9, 1, 1.15))
    ax.set_xlim(-.6, len(xs)-.4)
    ax.set_ylim(-.6, len(ys)-.4)
    ax.set_zlim(0, 1.08)
    ax.set_xticks(range(len(xs)), [str(v) for v in xs])
    ax.set_yticks(range(len(ys)), [str(v) for v in ys])
    ax.set_zticks([0, .25, .5, .75, 1], ["0.0", "0.25", "0.5", "0.75", "1.0"])
    ax.set_xlabel("Host open-DLU cap", labelpad=9)
    ax.set_ylabel("Selected MOCS", labelpad=9)
    ax.set_zlabel("Fraction", labelpad=6)
    ax.set_title(title, fontsize=10, pad=12)
    ax.tick_params(labelsize=8, pad=1)
    for axis in (ax.xaxis, ax.yaxis, ax.zaxis):
        axis.pane.set_facecolor((1, 1, 1, 1))
        axis.pane.set_edgecolor("#dddddd")
    ax.grid(True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="capacity run containing manifest.json and summary.json")
    parser.add_argument("--output", type=Path, help="default: <run>/plots_3d")
    parser.add_argument("--order", nargs="+", choices=tuple(ORDER_LABELS), help="plot selected input orders")
    parser.add_argument("--pending", nargs="+", type=int, help="plot selected Pending limits")
    parser.add_argument("--program-ps", nargs="+", type=int, help="plot selected program durations in ps")
    parser.add_argument("--color", default="#084594", help="dark endpoint at 1.0 (default: #084594); 0.0 is white")
    parser.add_argument("--formats", nargs="+", choices=("pdf", "png", "svg"), default=["pdf", "png", "svg"])
    parser.add_argument("--dpi", type=int, default=300)
    parser.add_argument("--elev", type=float, default=25, help="camera elevation in degrees")
    parser.add_argument("--azim", type=float, default=-55, help="camera azimuth in degrees")
    parser.add_argument("--annotate", action="store_true", help="label observed bars with their ratios")
    args = parser.parse_args(argv)
    if args.dpi <= 0 or not all(math.isfinite(v) for v in (args.elev, args.azim)):
        parser.error("dpi must be positive and view angles must be finite")
    os.environ.setdefault("MPLCONFIGDIR", str(Path(tempfile.gettempdir()) / "hbf-capacity-mpl"))
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.colors import LinearSegmentedColormap, Normalize, to_rgb
    from matplotlib.cm import ScalarMappable
    import numpy as np

    try:
        dark = to_rgb(args.color)
        plan, rows, inputs = read_inputs(args.run.resolve())
        orders = args.order or plan["orders"]
        pendings = args.pending or plan["pending_limits"]
        programs = args.program_ps or plan["program_ps"]
        for selected, available, name in ((orders, plan["orders"], "order"),
                                          (pendings, plan["pending_limits"], "Pending limit"),
                                          (programs, plan["program_ps"], "program duration")):
            if any(v not in available for v in selected) or len(set(selected)) != len(selected):
                raise ValueError(f"Unknown or duplicated {name} selection")
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error(str(error))
    root = args.run.resolve()
    output = args.output.resolve() if args.output else root / "plots_3d"
    output.mkdir(parents=True, exist_ok=True)
    cmap = LinearSegmentedColormap.from_list("white_to_single_hue", ["#ffffff", dark], N=256)
    plt.rcParams.update({"font.family": "DejaVu Serif", "font.size": 9,
                         "pdf.fonttype": 42, "ps.fonttype": 42, "svg.fonttype": "none"})
    figures = []
    xs, ys = sorted(plan["open_dlus"]), sorted(plan["mocs_selected"])
    for order in orders:
        for pending in pendings:
            for program in programs:
                subset = [r for r in rows if (r["order"], r["pending_limit"], r["program_ps"]) ==
                          (order, pending, program)]
                fig = plt.figure(figsize=(12.8, 5.7), facecolor="white")
                axes = [fig.add_subplot(1, 2, i+1, projection="3d") for i in range(2)]
                statuses = set()
                for i, (metric, label, numerator, denominator) in enumerate(METRICS):
                    cells = grid(subset, xs, ys, metric)
                    statuses.update(status for _, _, _, status in cells if status != "observed")
                    draw_panel(axes[i], cells, xs, ys, cmap, f"({chr(97+i)}) {label}",
                               args.elev, args.azim, args.annotate)
                fig.suptitle(f"{ORDER_LABELS[order]}   |   Pending = {pending}   |   Program = {program/1e6:g} μs",
                             fontsize=12, y=.96)
                fig.subplots_adjust(left=.015, right=.89, bottom=.12, top=.87, wspace=.05)
                colorbar = fig.colorbar(ScalarMappable(norm=Normalize(0, 1), cmap=cmap),
                                       cax=fig.add_axes((.93, .27, .013, .46)))
                colorbar.set_label("Fraction", labelpad=8)
                colorbar.set_ticks([0, .25, .5, .75, 1], labels=["0.0", "0.25", "0.5", "0.75", "1.0"])
                footnote = "Success = successful original DLUs / planned DLUs; timeout = timed-out contexts / opened contexts."
                legend = ["White base = measured 0.0; horizontal positions are categorical."]
                for code, meaning in (("N/A", "missing or harness error"), ("C", "unfinished simulation"),
                                      ("—", "undefined ratio")):
                    if code in statuses:
                        legend.append(f"{code}: {meaning}.")
                fig.text(.48, .055, footnote, ha="center", fontsize=8)
                fig.text(.48, .025, " ".join(legend), ha="center", fontsize=7.5, color="#444444")
                stem = f"{order}-p{pending}-t{program}-3d"
                outputs = []
                for extension in dict.fromkeys(args.formats):
                    path = output / f"{stem}.{extension}"
                    fig.savefig(path, dpi=args.dpi, bbox_inches="tight", facecolor="white")
                    outputs.append({"file": path.name, "sha256": digest(path)})
                plt.close(fig)
                figures.append({"order": order, "pending_limit": pending, "program_ps": program,
                                "cases": [r["case"] for r in subset], "outputs": outputs})
                print(stem, flush=True)
    write_json(output / "plot-provenance.json", {
        "created_utc": datetime.now(timezone.utc).isoformat(), "run": str(root),
        "command": [sys.executable, *sys.argv], "cwd": str(Path.cwd()),
        "script_sha256": digest(Path(__file__)), "input_sha256": inputs,
        "software": {"python": sys.version, "matplotlib": matplotlib.__version__, "numpy": np.__version__},
        "color_scale": {"zero": "#ffffff", "one": args.color, "range": [0, 1], "shade": False},
        "view": {"elev": args.elev, "azim": args.azim, "projection": "orthographic"},
        "metrics": {m: f"{n}/{d}" for m, _, n, d in METRICS},
        "missing_data": "N/A=missing/harness error; C=unfinished; dash=undefined; never plotted as measured zero",
        "figures": figures,
    })
    print(f"Wrote {len(figures)} figures to {output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
