"""Plot all recorded capacity configurations in one English outcome table.

All labels use the same font size and regular weight. Merged table headers,
the color legend and marker definitions are the only explanatory text.
Reads existing observations; does not run simulations or change raw results.
"""
from __future__ import annotations

import argparse
from collections import Counter
from datetime import datetime, timezone
import itertools
import os
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
if __package__ in (None, ""):
    sys.path.insert(0, str(ROOT))

from experiments.capacity.plot_3d import FACTORS, read_inputs
from experiments.common.io import digest, write_json

FONT_FAMILY = "DejaVu Sans"
FONT_SIZE = 7.0
FONT_WEIGHT = "normal"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="recorded capacity experiment directory")
    parser.add_argument("--output", type=Path, help="default: <run>/plots_coverage_preview")
    parser.add_argument("--formats", nargs="+", choices=("png", "pdf", "svg"),
                        default=["png", "pdf", "svg"])
    parser.add_argument("--dpi", type=int, default=300)
    args = parser.parse_args(argv)
    if args.dpi <= 0:
        parser.error("dpi must be positive")
    run = args.run.resolve()
    plan, rows, inputs = read_inputs(run)
    output = (args.output or run / "plots_coverage_preview").resolve()
    output.mkdir(parents=True, exist_ok=True)

    os.environ.setdefault("MPLCONFIGDIR", str(Path(tempfile.gettempdir()) / "hbf-capacity-mpl"))
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib import font_manager
    from matplotlib.colors import LinearSegmentedColormap, Normalize
    from matplotlib.cm import ScalarMappable
    from matplotlib.patches import Rectangle

    font_path = font_manager.findfont(FONT_FAMILY, fallback_to_default=False)
    plt.rcParams.update({
        "font.family": FONT_FAMILY,
        "font.size": FONT_SIZE,
        "font.weight": FONT_WEIGHT,
        "axes.labelsize": FONT_SIZE,
        "axes.labelweight": FONT_WEIGHT,
        "xtick.labelsize": FONT_SIZE,
        "ytick.labelsize": FONT_SIZE,
        "pdf.fonttype": 42,
        "ps.fonttype": 42,
        "svg.fonttype": "none",
        "svg.hashsalt": "hbf-capacity-coverage-table-v2",
        "axes.unicode_minus": False,
        "hatch.linewidth": 0.3,
    })
    ink, grid, boundary = "#263747", "#8B9CAB", "#42566B"
    dark = "#084594"
    cmap = LinearSegmentedColormap.from_list("capacity_success", ["#FFFFFF", dark], N=256)
    orders = plan["orders"]
    pending = sorted(plan["pending_limits"])
    programs = sorted(plan["program_ps"])
    opens = sorted(plan["open_dlus"])
    credits = sorted(plan["mocs_selected"])
    order_labels = {"dlu_major": "DLU-major", "fragment_round_robin": "Fragment\nround-robin"}
    lookup = {tuple(r[k] for k in FACTORS): r for r in rows}
    row_keys = list(itertools.product(orders, pending, programs))
    col_keys = list(itertools.product(credits, opens))
    row_positions = {key: i for i, key in enumerate(row_keys)}
    col_positions = {(h, c): i for i, (c, h) in enumerate(col_keys)}

    # Point coordinates keep all labels at 7 pt at the final paper width.
    figure_width = 7.18 * 72
    margin = 7.2
    table_width = figure_width - 2 * margin
    order_width, pending_width, program_width = 53.0, 36.0, 44.0
    pending_x = order_width
    program_x = pending_x + pending_width
    data_x = program_x + program_width
    cell_width = (table_width - data_x) / len(col_keys)
    cell_height = 10.8
    header_row_height = 14.0
    header_height = 3 * header_row_height
    table_height = header_height + len(row_keys) * cell_height
    expected = len(row_keys) * len(col_keys)
    extra_legend_rows = int(any(r["analysis_status"] == "ok" and
                                r.get("stop_reason") != "Completed" for r in rows))
    extra_legend_rows += int(any(r["analysis_status"] == "ok" and
                                    r.get("stop_reason") == "Completed" and
                                    r.get("dlu_success_ratio") is None for r in rows))
    legend_height = 54.8 + 12 * extra_legend_rows
    figure_height = margin + table_height + legend_height
    fig = plt.figure(figsize=(figure_width / 72, figure_height / 72), facecolor="white")
    ax = fig.add_axes((margin / figure_width, legend_height / figure_height,
                       table_width / figure_width, table_height / figure_height))
    ax.set_xlim(0, table_width)
    ax.set_ylim(table_height, 0)
    ax.set_axis_off()
    text_bounds = []

    def fill(x, y, width, height, color, hatch=None):
        ax.add_patch(Rectangle((x, y), width, height, facecolor=color,
                               edgecolor="#A3AEB9" if hatch else "none",
                               linewidth=0, hatch=hatch, zorder=1))

    def cell_text(x, y, width, height, text, color=ink):
        artist = ax.text(x + width / 2, y + height / 2, text,
                         ha="center", va="center", color=color,
                         fontsize=FONT_SIZE, fontweight=FONT_WEIGHT,
                         linespacing=1.25, zorder=4)
        text_bounds.append(((x, y, x + width, y + height), artist))

    def line(x1, y1, x2, y2, *, major=False, outer=False):
        ax.plot([x1, x2], [y1, y2], color=boundary if major or outer else grid,
                linewidth=1.0 if outer else 0.75 if major else 0.35,
                solid_capstyle="butt", clip_on=False, zorder=3)

    fill(0, 0, table_width, header_height, "#EDF2F6")
    for x, width, text in ((0, order_width, "Input\norder"),
                           (pending_x, pending_width, "Pending\nDLU cap"),
                           (program_x, program_width, "Program\ntime (μs)")):
        cell_text(x, 0, width, header_height, text)

    for ci, c in enumerate(credits):
        x = data_x + ci * len(opens) * cell_width
        width = len(opens) * cell_width
        cell_text(x, 0, width, header_row_height, f"MOCS = {c}")
        cell_text(x, header_row_height, width, header_row_height, "Host open-DLU cap")
        for hi, h in enumerate(opens):
            cell_text(x + hi * cell_width, 2 * header_row_height,
                      cell_width, header_row_height, str(h))

    for oi, order in enumerate(orders):
        first = oi * len(pending) * len(programs)
        y = header_height + first * cell_height
        height = len(pending) * len(programs) * cell_height
        fill(0, y, order_width, height, "#F5F7F9")
        cell_text(0, y, order_width, height, order_labels.get(order, order))
        for pi, p in enumerate(pending):
            py = y + pi * len(programs) * cell_height
            cell_text(pending_x, py, pending_width, len(programs) * cell_height, str(p))
            for ti, t in enumerate(programs):
                cell_text(program_x, py + ti * cell_height, program_width, cell_height,
                          f"{t / 1e6:g}")

    cells, categories = [], Counter()
    for order, p, t, h, c in itertools.product(orders, pending, programs, opens, credits):
        row = lookup.get((order, h, c, p, t))
        col_index, row_index = col_positions[(h, c)], row_positions[(order, p, t)]
        x, y = data_x + col_index * cell_width, header_height + row_index * cell_height
        value, marker, category = None, "", "unavailable"
        if row is None or row["analysis_status"] != "ok":
            color, marker, hatch = "#DCE1E7", "N/A", "////"
        elif row["stop_reason"] != "Completed":
            color, marker, hatch, category = "#EDF0F4", "C", None, "unfinished"
        elif row.get("dlu_success_ratio") is None:
            color, marker, hatch, category = "#EDF0F4", "—", None, "undefined"
        else:
            value = row["dlu_success_ratio"]
            marker = (("T" if row["timeout_contexts"] > 0 else "") +
                      ("P" if row["pending_limit_responses"] > 0 else ""))
            color, hatch, category = cmap(value), None, "observed"
        fill(x, y, cell_width, cell_height, color, hatch)
        if marker:
            cell_text(x, y, cell_width, cell_height, marker,
                      color="white" if value is not None and value >= 0.58 else ink)
        categories[category] += 1
        cells.append({"case": row["case"] if row else None, "order": order,
                      "open_dlus": h, "mocs_selected": c, "pending_limit": p,
                      "program_ps": t, "value": value, "marker": marker,
                      "status": category, "column_index": col_index, "row_index": row_index})

    # Draw each grid edge once, stopping lines at merged row/column cells.
    for x in (0, table_width):
        line(x, 0, x, table_height, outer=True)
    for x in (pending_x, program_x, data_x):
        line(x, 0, x, table_height, major=True)
    for ci in range(1, len(col_keys)):
        major = ci % len(opens) == 0
        line(data_x + ci * cell_width, 0 if major else 2 * header_row_height,
             data_x + ci * cell_width, table_height, major=major)
    for y in (0, table_height):
        line(0, y, table_width, y, outer=True)
    for y in (header_row_height, 2 * header_row_height):
        line(data_x, y, table_width, y)
    line(0, header_height, table_width, header_height, major=True)
    for ri in range(1, len(row_keys)):
        is_order_boundary = ri % (len(pending) * len(programs)) == 0
        is_pending_boundary = ri % len(programs) == 0
        start = 0 if is_order_boundary else pending_x if is_pending_boundary else program_x
        y = header_height + ri * cell_height
        line(start, y, table_width, y, major=is_pending_boundary, outer=is_order_boundary)

    def legend_text(x_pt, y_pt, text):
        fig.text(x_pt / figure_width, y_pt / figure_height, text, color=ink,
                 fontsize=FONT_SIZE, fontweight=FONT_WEIGHT, ha="left", va="center")

    legend_text(14, legend_height - 14, "Original-DLU success fraction")
    cax = fig.add_axes((14 / figure_width, (legend_height - 29) / figure_height,
                       166 / figure_width, 7 / figure_height))
    bar = fig.colorbar(ScalarMappable(norm=Normalize(0, 1), cmap=cmap), cax=cax,
                       orientation="horizontal")
    bar.set_ticks([0, 0.25, 0.5, 0.75, 1], labels=["0.0", "0.25", "0.5", "0.75", "1.0"])
    bar.ax.tick_params(labelsize=FONT_SIZE, length=2, width=0.5, pad=2, colors=ink)
    bar.outline.set_linewidth(0.5)
    bar.outline.set_edgecolor(boundary)
    legend_text(202, legend_height - 14, "T: assembly timeout")
    legend_text(343, legend_height - 14, "P: Pending-limit rejection")
    legend_text(202, legend_height - 28, "TP: both event types")
    legend_text(343, legend_height - 28, "N/A: no valid observation")
    if categories["unfinished"]:
        legend_text(202, legend_height - 40, "C: unfinished simulation")
    if categories["undefined"]:
        legend_text(202, legend_height - 40 - 12 * bool(categories["unfinished"]),
                    "—: undefined fraction")

    assert len(cells) == expected
    assert len({tuple(c[k] for k in FACTORS) for c in cells}) == expected
    fig.canvas.draw()
    renderer = fig.canvas.get_renderer()
    for bounds, artist in text_bounds:
        (x0, y1), (x1, y0) = ax.transData.transform([(bounds[0], bounds[1]),
                                                    (bounds[2], bounds[3])])
        bb = artist.get_window_extent(renderer)
        if not (x0 - 0.5 <= bb.x0 and bb.x1 <= x1 + 0.5 and
                y0 - 0.5 <= bb.y0 and bb.y1 <= y1 + 0.5):
            raise ValueError(f"Label does not fit its table cell: {artist.get_text()!r}")

    stem = "capacity-configuration-outcomes-preview"
    artifacts = []
    for extension in dict.fromkeys(args.formats):
        path = output / f"{stem}.{extension}"
        metadata = {"Title": "HBF capacity configuration coverage and recorded outcomes"}
        if extension == "pdf":
            metadata.update({"CreationDate": None, "ModDate": None})
        elif extension == "svg":
            metadata["Date"] = None
        fig.savefig(path, dpi=args.dpi, facecolor="white", metadata=metadata)
        artifacts.append({"file": path.name, "sha256": digest(path)})
        print(path)
    plt.close(fig)
    write_json(output / "cell-records.json", cells)
    inputs["summary.csv"] = digest(run / "summary.csv")
    write_json(output / "plot-provenance.json", {
        "created_utc": datetime.now(timezone.utc).isoformat(),
        "command": [sys.executable, *sys.argv], "cwd": str(Path.cwd()),
        "run": str(run), "purpose": "English table; complete configuration coverage",
        "script_sha256": digest(Path(__file__)),
        "input_reader_sha256": digest(ROOT / "experiments/capacity/plot_3d.py"),
        "input_sha256": inputs,
        "typography": {"family": FONT_FAMILY, "size_pt": FONT_SIZE,
                       "weight": FONT_WEIGHT, "font_file": font_path},
        "layout": {"language": "English", "grid": "merged headers and complete table borders",
                   "figure_size_inches": [figure_width / 72, figure_height / 72]},
        "software": {"python": sys.version, "matplotlib": matplotlib.__version__},
        "planned_cells": expected, "attempted_configurations": len(rows),
        "cell_status_counts": dict(categories),
        "valid_observations": sum(r["analysis_status"] == "ok" for r in rows),
        "all_dlus_successful": sum(r["analysis_status"] == "ok" and
                                   r.get("stop_reason") == "Completed" and
                                   r.get("successful_dlus") == r.get("planned_dlus") for r in rows),
        "logical_failure_and_drained": sum(r["analysis_status"] == "ok" and
                                           r.get("stop_reason") == "Completed" and
                                           r.get("failed_dlus", 0) > 0 for r in rows),
        "metric": "successful original DLUs / planned original DLUs",
        "markers": {"T": "timeout_contexts > 0", "P": "pending_limit_responses > 0",
                    "N/A": "missing observation or harness error", "C": "unfinished simulation",
                    "—": "undefined success fraction"},
        "color_scale": {"zero": "#FFFFFF", "one": dark, "range": [0, 1]},
        "cells_sha256": digest(output / "cell-records.json"), "outputs": artifacts,
    })
    print(f"Validated {expected} cells: {dict(categories)}")


if __name__ == "__main__":
    main()
