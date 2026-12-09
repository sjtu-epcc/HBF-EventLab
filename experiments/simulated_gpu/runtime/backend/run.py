"""Experiment 4A: standalone EventLab throughput and memory."""
import argparse
import json
from pathlib import Path

from ..common import benchmark_environment, record_metadata, summary, timed, write_csv


def run_backend(args, out, env):
    rows = []
    for passes in (1, 4, 16, 64):
        for repetition in range(1, args.repeats + 1):
            print("backend", passes, repetition, flush=True)
            run = out / "backend" / str(passes) / str(repetition)
            timing, log = timed(run, [str(args.backend), "1024", str(passes)], env, args.cpu)
            result = json.loads(log)
            count = result["read_globals"]
            if (not result["success"] or count != 1024 * passes
                    or result["globals"] != 1024 + count or result["programs"] != 1024):
                raise ValueError(f"Unexpected backend workload totals: {run}")
            seconds = result["read_wall_ns"] / 1e9
            rows.append(dict(read_requests=count, repetition=repetition, passes=passes,
                             read_s=seconds, req_per_s=count / seconds, **timing,
                             events=result["events"], responses=result["responses"]))
    write_csv(out / "backend.csv", rows)
    write_csv(out / "backend_summary.csv", list(summary(
        rows, ("read_requests",), ("req_per_s", "read_s", "wall_s", "peak_rss_kib"))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    args.output.mkdir(parents=True)
    record_metadata(args.output, args, [args.backend, Path(__file__)], repeats=args.repeats)
    run_backend(args, args.output, benchmark_environment())


if __name__ == "__main__":
    main()
