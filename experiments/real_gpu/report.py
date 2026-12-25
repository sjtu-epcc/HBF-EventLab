"""Acceptance and English paper figures generated from raw evidence."""

import subprocess as sp
import time
import zipfile

from analysis import (
    aggregate,
    latency,
    locate,
    model_rows,
    overhead_rows,
    patterns,
    service,
    table,
)
from lab import BASE, HERE, LIB, SIM, output, read, save, sha

TASKS = [
    ("ENV-01 ENV-02", "environment.json", "GPU and build identities"),
    (
        "E1-01 E1-02 E1-03 E1-04 E1-05 E3-02",
        "latency.csv",
        "Gate, dependencies, target frontier and overlap",
    ),
    (
        "E2-01 E2-02 E2-03 E2-04 E2-05 E2-06",
        "overhead.csv",
        "Matched CTA workload, process memory and scaling",
    ),
    ("E3-01", "bin/manifest.json", "Original TokenSim tests and sector adapter"),
    ("E3-03 E3-04", "patterns.csv", "Concurrency and observed physical slots"),
    (
        "E1-06 E3-05 E3-06 E3-07",
        "model.csv",
        "Full numerical comparison, replay and phase deltas",
    ),
    (
        "REP-01 REP-02 REP-03 REP-04 REP-05 REP-06",
        "manifest.json",
        "Coverage, commands, plots, documentation and boundaries",
    ),
]


def figures(data, dest):
    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    plt.rcParams.update(
        {
            "font.size": 9,
            "axes.spines.top": False,
            "axes.spines.right": False,
            "pdf.fonttype": 42,
            "axes.prop_cycle": plt.cycler(
                color=["#19649c", "#c75228", "#00876c", "#7546a4", "#947300"]
            ),
        }
    )

    def panel(ax, rows, x, y, label, factor=1, log=False):
        rows = sorted(rows, key=lambda a: a[x])
        ticks = [a[x] for a in rows]
        med = [a[y] * factor for a in rows]
        low = [(a[y] - a[y + "_q1"]) * factor for a in rows]
        high = [(a[y + "_q3"] - a[y]) * factor for a in rows]
        i = len(ax.containers)
        ax.errorbar(
            range(len(ticks)) if x == "loops" else ticks,
            med,
            yerr=[low, high],
            marker=["o", "s", "^", "D", "v", "x"][i],
            linestyle=["-", "--", "-.", ":", "--", ":"][i],
            ms=max(3, 7 - i),
            capsize=2,
            label=label,
            linewidth=1.5,
            markerfacecolor="none" if i % 2 else "auto",
        )
        if log:
            ax.set_yscale("log")
        if x == "loops":
            ax.set_xticks(range(len(ticks)), labels=ticks)
        else:
            ax.set_xticks(ticks)
        if x == "ctas":
            ax.set_xscale("log", base=2)
            ax.set_xticks(ticks, labels=ticks)
            ax.minorticks_off()
        ax.grid(axis="y", alpha=0.2)

    def finish(fig, name):
        for ax in fig.axes:
            ax.legend(frameon=True, framealpha=0.92, edgecolor="none", fontsize=8)
        fig.tight_layout()
        for ext in ("pdf", "png"):
            fig.savefig(dest / f"{name}.{ext}", dpi=320, bbox_inches="tight")
        plt.close(fig)

    lat = data["latency"]
    fig, axes = plt.subplots(1, 2, figsize=(9, 3.45))
    for n in [0, 2048, 8192, 16384, 65536]:
        rows = [a for a in lat if a["path"] == "parallel" and a["loops"] == n]
        label = f"Compute {rows[0]['compute_ps'] / 1e6:.1f} µs"
        panel(axes[0], rows, "extra_us", "exposed_ps", label, 1e-6)
        panel(
            axes[1], [a for a in rows if a["extra_us"]], "extra_us", "hidden_pct", label
        )
    panel(
        axes[0],
        [a for a in lat if a["loops"] == 0 and a["path"] == "serial"],
        "extra_us",
        "exposed_ps",
        "Serial",
        1e-6,
    )
    for ax, title in zip(
        axes, ["Exposed delay (µs)", "Hidden fraction (%)"], strict=True
    ):
        ax.set(xlabel="Additional sense time (µs)", ylabel=title)
    finish(fig, "latency")
    for field, label, log in [
        ("core_ms", "Core time (ms)", True),
        ("process_ms", "Process time (ms)", True),
        ("slowdown", "Core slowdown (×)", True),
        ("rss_MiB", "Peak RSS (MiB)", False),
        ("vram_MiB", "Sampled peak VRAM (MiB)", False),
        ("requests_s", "HBF sectors / s", False),
    ]:
        fig, ax = plt.subplots(figsize=(4.9, 3.4))
        for mode in ["native", "integration", "timing_only", "ram_store"]:
            rows = [a for a in data["overhead"] if a["mode"] == mode]
            if rows[0][field] is not None:
                panel(ax, rows, "ctas", field, mode.replace("_", " "), log=log)
        ax.set(xlabel="CTA count", ylabel=label)
        finish(fig, field)
    for tag, title, x, rows in [
        (
            "overlap",
            "Independent iterations",
            "loops",
            [a for a in lat if a["path"] == "parallel" and a["extra_us"] == 0],
        ),
        (
            "window",
            "Concurrent requests",
            "setting",
            [a for a in data["patterns"] if a["group"] == "b"],
        ),
        (
            "banks",
            "Active banks (one channel)",
            "setting",
            [a for a in data["patterns"] if a["group"] == "c"],
        ),
    ]:
        fig, ax = plt.subplots(figsize=(5.4, 3.5))
        for key, label in [("hbf_ps", "EventLab"), ("token_ps", "TokenSim")]:
            panel(ax, rows, x, key, label, 1e-6)
        ax.set(xlabel=title, ylabel="Target time (µs)")
        if tag in ("overlap", "window"):
            ax.set_title("Matched scheduling · curves overlap", fontsize=10)
        finish(fig, tag)
    fig, axes = plt.subplots(2, 2, figsize=(8.6, 5.9))
    for i, phase in enumerate(["TTFT", "TPOT"]):
        rows = [a for a in data["model"] if a["phase"] == phase]
        for key, label in [
            ("hbf_ps", "EventLab"),
            ("token_ps", "TokenSim"),
            ("native_ps", "Native reference"),
        ]:
            panel(axes[0, i], rows, "sense_us", key, label, 1e-9)
        axes[0, i].set(ylabel=f"Estimated {phase} (ms)")
        panel(axes[1, i], rows, "sense_us", "relative_pct", "EventLab vs TokenSim")
        axes[1, i].set_ylim(
            min(-1, 1.15 * min(a["relative_pct"] for a in rows)),
            max(1, 1.15 * max(a["relative_pct"] for a in rows)),
        )
        axes[1, i].set(xlabel="Sense time (µs)", ylabel="Relative difference (%)")
    finish(fig, "model")
    fig, axes = plt.subplots(1, 2, figsize=(8, 3.3))
    for phase, label in [("TTFT", "Prefill"), ("TPOT", "Decode")]:
        rows = [a for a in data["model"] if a["phase"] == phase]
        panel(axes[0], rows, "sense_us", "hbf_read_ps", label, 1e-9, True)
        panel(axes[1], rows, "sense_us", "hbf_GBps", label, log=True)
    axes[0].set(xlabel="Sense time (µs)", ylabel="Selected weight read (ms)")
    axes[1].set(xlabel="Sense time (µs)", ylabel="Effective bandwidth (GB/s)")
    finish(fig, "projection")


def run(out, verify):
    dest = out / (("verify-" if verify else "plot-") + str(time.time_ns()))
    dest.mkdir()
    print(dest, flush=True)
    checks = [
        {"id": k, "status": "NOT RUN", "test": label, "evidence": e}
        for keys, e, label in TASKS
        for k in keys.split()
    ]
    active = 0

    def mark(prefix):
        for x in checks:
            if x["id"] in prefix.split():
                x["status"] = "PASS"

    try:
        env = read(out / "environment.json")
        assert (
            env["gpu"]
            and env["cuda"]
            and env["git"] == output("git", "rev-parse", "HEAD")
        )
        assert env["base"] == sha(BASE) and all(
            sha(p) == v for p, v in env["identity"].items()
        )
        mark(TASKS[0][0])
        active = 3
        b = out / "bin"
        info = read(b / "manifest.json")
        for k, v in info["outputs"].items():
            assert sha(b / k) == v
        for p in [
            HERE / "probe.cu",
            HERE / "service.cpp",
            SIM / "tests/tokensim_latency.cpp",
            SIM / "include/hbf_eventlab/gpu/tokensim_latency.hpp",
            LIB,
        ]:
            assert sha(p) == info["inputs"][p.name]
        sp.run([b / "baseline"], check=True)
        assert output(b / "service", "12000000", "32") == "12000292"
        assert service(out, 15) == 15000583
        mark(TASKS[3][0])
        active = 1
        sass = output("cuobjdump", "--dump-sass", b / "probe")
        (dest / "probe.sass").write_text(sass)
        gated = sass.split("Function : _Z7consumeILb1")[-1]
        assert "IMAD " in gated and gated.index("STG.E.STRONG.SYS") < gated.index(
            "LDG.E.STRONG.SYS"
        ) < gated.index("LDG.E.STRONG.GPU")
        data = {}
        for name, fn, keys, index in [
            ("latency", latency, ["path", "loops", "extra_us"], 1),
            ("overhead", overhead_rows, ["ctas", "mode"], 2),
            ("patterns", patterns, ["group", "setting"], 4),
            ("model", model_rows, ["phase", "sense_us"], 5),
        ]:
            active = index
            rows = fn(out)
            table(dest / (name + ".csv"), rows)
            data[name] = aggregate(rows, keys)
            table(dest / (name + "_summary.csv"), data[name])
            mark(TASKS[index][0])
        active = 6
        # Store the exact sector service outputs separately from the adapter.
        table(
            dest / "service.csv",
            [
                {"sense_us": n, "bytes": 64, "service_ps": service(out, n)}
                for n in sorted(
                    {5, 15, 30} | {15 + a["extra_us"] for a in data["latency"]}
                )
            ],
        )
        figures(data, dest)
        assert len(list(dest.glob("*.pdf"))) == len(list(dest.glob("*.png"))) == 12
        for pdf in dest.glob("*.pdf"):
            assert pdf.read_bytes().startswith(b"%PDF-")
            assert pdf.with_suffix(".png").read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
        assert len((dest / "service.csv").read_text().splitlines()) == 8
        if verify:
            for name in [
                "README.md",
                "ACCEPTANCE.md",
                "docs/experiment_design.md",
                "docs/results.md",
                "docs/methodology.md",
                "docs/limitations.md",
            ]:
                assert (HERE / name).stat().st_size > 150, name
            assert not output(
                "git",
                "diff",
                "HEAD",
                "--name-only",
                "--",
                "src",
                "include",
                "integrations",
                "experiments/simulated_gpu",
            )
            assert (
                output("git", "branch", "--show-current") == "feat/real-gpu-integration"
            )
            # The original runner is outside the tree. Seal its inputs too.
            manifest = {
                name: sha(out / name)
                for name in ("environment.json", "bin/manifest.json")
            }
            assert not (out / "smoke.json").exists()
            assert len({x["id"] for x in checks}) == 27
            for done in out.glob("*/done.json"):
                d = locate(out, done.parent.name)
                for p in [done, *d.rglob("*")]:
                    if p.is_file():
                        manifest[str(p.relative_to(out))] = sha(p)
            # 30 calibration, 300 latency, 120 overhead, 54 B/C, 18 model.
            assert len(list(out.glob("*/done.json"))) == 522
            assert len(list(out.glob("*/try-*/status.json"))) >= 522
            if (out / "sealed.json").exists():
                assert read(out / "sealed.json") == manifest
            else:
                save(out / "sealed.json", manifest)
            save(
                dest / "manifest.json",
                {
                    "files": manifest,
                    "scripts": {
                        str(p.relative_to(HERE)): sha(p)
                        for p in HERE.rglob("*")
                        if p.is_file() and "__pycache__" not in str(p)
                    },
                },
            )
            mark(TASKS[6][0])
            assert all(x["status"] == "PASS" for x in checks)
    except Exception as e:
        for x in checks:
            if x["id"] in TASKS[active][0].split() and x["status"] == "NOT RUN":
                x["status"] = "FAIL"
        save(dest / "failure.json", {"error": repr(e), "group": TASKS[active][0]})
        raise
    finally:
        if verify:
            save(dest / "verification.json", checks)
            table(dest / "verification.csv", checks)
    if verify:
        # Small shareable copy. Full events and model inputs stay in the run.
        with zipfile.ZipFile(
            dest / "paper.zip", "x", compression=zipfile.ZIP_DEFLATED
        ) as archive:
            for p in sorted(dest.iterdir()):
                if (
                    p.suffix in {".png", ".csv", ".pdf"}
                    or p.name == "verification.json"
                ):
                    archive.write(p, "report/" + p.name)
            for p in [*HERE.glob("*.md"), *HERE.glob("docs/*.md")]:
                archive.write(p, str(p.relative_to(HERE)))
        with zipfile.ZipFile(dest / "paper.zip") as archive:
            assert archive.testzip() is None
