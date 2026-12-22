"""Compute GPU-facing rates from the Accel-Sim bridge lifecycle CSV."""
import argparse
import csv
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--begin-ps", type=int, required=True)
    parser.add_argument("--end-ps", type=int, required=True)
    parser.add_argument("--useful-bytes", type=int, help="application bytes for exactly this interval")
    args = parser.parse_args()
    duration = args.end_ps - args.begin_ps
    if duration <= 0 or args.begin_ps < 0 or (args.useful_bytes or 0) < 0:
        parser.error("invalid measurement interval or byte count")
    counts = {"gpu_read": 0, "gpu_write": 0}
    with args.trace.open(newline="", encoding="utf-8-sig") as src:
        rows = csv.DictReader(src)
        if not {"event", "tick_ps", "bytes", "write"}.issubset(rows.fieldnames or ()):
            parser.error("expected bridge lifecycle CSV")
        for row in rows:
            if row["event"] != "RETURNED" or not args.begin_ps < int(row["tick_ps"]) <= args.end_ps:
                continue
            if row["write"] not in ("0", "1") or int(row["bytes"]) <= 0:
                parser.error(f"invalid transfer on line {rows.line_num}")
            counts["gpu_write" if row["write"] == "1" else "gpu_read"] += int(row["bytes"])
    if args.useful_bytes is not None:
        counts["application"] = args.useful_bytes
    print(json.dumps(dict(begin_ps=args.begin_ps, end_ps=args.end_ps, duration_ps=duration,
                          bytes=counts, GBps={k: v * 1000 / duration for k, v in counts.items()})))


if __name__ == "__main__":
    main()
