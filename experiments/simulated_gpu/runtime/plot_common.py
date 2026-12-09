"""Headless plotting and CSV input shared by the runtime experiments."""
import csv

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt


def read(path):
    with path.open() as file:
        return list(csv.DictReader(file))


def save(figure, prefix):
    for extension in ("pdf", "png"):
        figure.savefig(prefix.with_suffix("." + extension), dpi=180, bbox_inches="tight")
    plt.close(figure)
