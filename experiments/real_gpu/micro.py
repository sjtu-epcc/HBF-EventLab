"""Build, calibrate and collect CUDA probes. Configurations are cold sessions."""

import csv
import statistics
import subprocess as sp
import sys

from lab import (
    BASE,
    CTAS,
    DELAYS,
    GPU,
    HERE,
    LIB,
    LOOPS,
    MODES,
    ROOT,
    SIM,
    attempt,
    output,
    read,
    save,
    sha,
)


def build(out):
    sources = [
        HERE / "probe.cu",
        HERE / "service.cpp",
        SIM / "tests/tokensim_latency.cpp",
        SIM / "include/hbf_eventlab/gpu/tokensim_latency.hpp",
        LIB,
    ]
    hashes = {p.name: sha(p) for p in sources}
    b = out / "bin"
    if (b / "manifest.json").exists():
        info = read(b / "manifest.json")
        assert info["inputs"] == hashes and all(
            sha(b / k) == v for k, v in info["outputs"].items()
        )
        return
    b.mkdir(exist_ok=True)
    commands = [
        [
            "nvcc",
            "-O3",
            "-std=c++17",
            "-arch=sm_89",
            "-lineinfo",
            "-I" + str(GPU / "src/runtime"),
            sources[0],
            "-L" + str(LIB.parent),
            "-lgpu-ra-source",
            "-Xlinker=-rpath," + str(LIB.parent),
            "-o",
            b / "probe",
        ]
    ]
    for source, name in zip(sources[1:3], ["service", "baseline"], strict=True):
        commands.append(
            [
                "g++",
                "-O3",
                "-std=c++17",
                "-I" + str(ROOT / "include"),
                "-I" + str(SIM / "include"),
                source,
                "-o",
                b / name,
            ]
        )
    for cmd in commands:
        sp.run(cmd, check=True)
    sp.run([b / "baseline"], check=True)
    assert output(b / "service", "12000000", "32") == "12000292"
    save(
        b / "manifest.json",
        {
            "commands": commands,
            "inputs": hashes,
            "outputs": {k: sha(b / k) for k in ["probe", "baseline", "service"]},
        },
    )


def gates(d):
    with (d / "gate.csv").open() as f:
        return [{k: int(v) for k, v in row.items()} for row in csv.DictReader(f)]


def probe_check(d):
    cfg = read(d / "input.json")
    result = read(d / "probe.json")
    rows = gates(d)
    mode = cfg["mode"]
    assert len(rows) == cfg["blocks"] and result["core_ns"] > 0
    assert result["bytes"] == cfg["size"] * len(rows)
    for b, row in enumerate(rows):
        assert row["cta"] == b and row["result"] == row["expected"]
        assert (
            row["start_gpu_ns"]
            <= row["computed_gpu_ns"]
            <= row["acquire_gpu_ns"]
            <= row["consume_gpu_ns"]
        )
        if mode != "native":
            assert (
                row["seen"] == b + 1
                and 0 < row["post_host_ns"] <= row["release_host_ns"]
            )
    if mode in ("timing_only", "ram_store", "ssd_store"):
        st = read(d / "stats.json")
        assert (
            st["failed"]
            == st["pending_parents"]
            == st["pending_dlus"]
            == st["admission_refusals"]
            == 0
        )
        assert st["issued"] == st["completed"] == result["bytes"] // 64
        assert st["requested_read_bytes"] == result["bytes"]
        assert result["origin"] < result["complete"] <= result["end"]
        assert result["parents"] == len(rows) * max(1, cfg["size"] // 4096)
        assert st["data"]["external_read_bytes"] == (
            0 if mode == "timing_only" else len(rows) * max(4096, cfg["size"])
        )
    else:
        assert result["parents"] == 0 and not (d / "stats.json").exists()
    if cfg["size"] > 64:
        m = read(d / "resources.json")
        assert m["process_ns"] >= result["core_ns"] and min(m.values()) > 0


def probe(
    out,
    name,
    mode,
    blocks=1,
    size=64,
    loops=0,
    serial=False,
    cost=0,
    delay=0,
    window=1,
    stride=None,
    spread=None,
):
    stride = stride or size
    spread = spread or blocks
    binary = out / "bin/probe"

    def command(d):
        save(
            d / "input.json",
            {
                "mode": mode,
                "blocks": blocks,
                "size": size,
                "loops": loops,
                "serial": serial,
                "cost": cost,
                "delay": delay,
                "window": window,
                "stride": stride,
                "spread": spread,
            },
        )
        if mode not in ("native", "integration"):
            s = read(GPU / "examples/model-selected/session.json")
            n = (spread - 1) * stride + (blocks // spread - 1) * 4194304 + size
            s["workload"]["bytes"] = (n + 4095) // 4096 * 4096
            del s["eventlab_ini"]
            s.update(
                data_mode=mode,
                ticket_limit=32,
                fragment_limit=2048,
                record_selections=size == 64,
                eventlab_ini_text=BASE.read_text().replace(
                    "sense_ps=15000000", f"sense_ps={15000000 + delay * 1000000}"
                ),
            )
            save(d / "session.json", s)
        prefix = [sys.executable, "-B", HERE / "measure.py"] if size > 64 else []
        return prefix + [
            binary,
            mode,
            blocks,
            size,
            loops,
            int(serial),
            cost,
            window,
            stride,
            spread,
        ]

    return attempt(
        out / name, command, [binary, BASE, HERE / "measure.py"], probe_check
    )


def calibrate(out, loops):
    durations = []
    for r in range(6):
        d = probe(out, f"cal-{loops}-{r}", "native", loops=loops)
        event = gates(d)[0]
        if r:
            durations.append(event["computed_gpu_ns"] - event["start_gpu_ns"])
    return statistics.median(durations) * 1000 if loops else 0


def correctness(out, smoke=False):
    costs = {n: calibrate(out, n) for n in ([0, 65536] if smoke else LOOPS)}
    for r in range(1 if smoke else 6):
        for n, c in costs.items():
            for delay in [0, 20] if smoke else DELAYS:
                for serial in (False, True):
                    probe(
                        out,
                        f"e1-{n}-{delay}-{int(serial)}-{r}",
                        "ram_store",
                        loops=n,
                        serial=serial,
                        cost=c,
                        delay=delay,
                    )


def overhead(out, ctas=CTAS, smoke=False):
    for r in range(1 if smoke else 6):
        for n in ctas:
            for i in range(len(MODES)):
                m = MODES[(i + r) % len(MODES)]
                probe(out, f"e2-{n}-{m}-{r}", m, blocks=n, size=524288)


def comparison(out, smoke=False):
    for r in range(1 if smoke else 6):
        for k in [1, 16] if smoke else [1, 2, 4, 8, 16]:
            probe(out, f"b-{k}-{r}", "timing_only", blocks=16, window=k, stride=4096)
        for k in [1, 8] if smoke else [1, 2, 4, 8]:
            probe(
                out,
                f"c-{k}-{r}",
                "timing_only",
                blocks=8,
                window=8,
                stride=65536,
                spread=k,
            )
