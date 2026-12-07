"""Plot experiment 4A standalone throughput and peak RSS."""
import argparse
from pathlib import Path

from ..plot_common import plt, read, save


def backend(data, output):
    rows = read(data / "backend_summary.csv")
    requests = [int(row["read_requests"]) for row in rows]
    figure, axes = plt.subplots(1, 2, figsize=(8.5, 3.4), layout="constrained")
    for axis, (field, label, scale) in zip(axes, (
            ("req_per_s", "4 KiB read requests/s", 1),
            ("peak_rss_kib", "Process peak RSS (MiB)", 1024))):
        center = [float(row[field + "_median"]) / scale for row in rows]
        lower = [value - float(row[field + "_min"]) / scale for row, value in zip(rows, center)]
        upper = [float(row[field + "_max"]) / scale - value for row, value in zip(rows, center)]
        axis.bar(range(len(requests)), center, yerr=[lower, upper], width=0.58,
                 capsize=4, color="#155a9c")
        axis.set(xlabel="4 KiB read requests per run", ylabel=label, ylim=(0, None))
        axis.set_xticks(range(len(requests)), [f"{count:,}" for count in requests])
        axis.grid(alpha=0.2)
    save(figure, output / "eventlab_backend_scaling")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path)
    parser.add_argument("figures", type=Path)
    args = parser.parse_args()
    args.figures.mkdir(parents=True, exist_ok=True)
    backend(args.results, args.figures)


if __name__ == "__main__":
    main()
