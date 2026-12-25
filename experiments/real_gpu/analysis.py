"""Recompute from raw records. Never derive measurements from a fitted curve."""

import csv
import functools
import statistics as stats
from collections import defaultdict
from itertools import pairwise

import numpy as np

from lab import (
    BASE,
    CTAS,
    DELAYS,
    GPU,
    HERE,
    LOOPS,
    MODES,
    SENSES,
    model_check,
    output,
    read,
    sha,
)
from micro import gates, probe_check


def locate(out, key):
    p = out / key
    info = read(p / "done.json")
    d = p / info["attempt"]
    assert read(d / "status.json")["exit"] == 0
    command = read(d / "command.json")
    assert command["sources"] == info["sources"]
    files = [
        out / "bin/probe",
        BASE,
        HERE / "measure.py",
        HERE / "model.py",
        GPU / "examples/online-read/projection.ini",
        GPU / "scripts/projection_run.py",
        GPU / "scripts/online_config.py",
    ]
    inputs = {p.name: p for p in files}
    for source, digest in info["sources"].items():
        assert sha(inputs[source]) == digest, (key, source)
    assert command["start"] > 0
    return d


def table(file, rows):
    with file.open("x") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)


def aggregate(rows, keys):
    groups = defaultdict(list)
    for row in rows:
        groups[tuple(row[k] for k in keys)].append(row)
    summary = []
    for index, group in groups.items():
        assert sorted(r["rep"] for r in group) == [1, 2, 3, 4, 5]
        base = dict(zip(keys, index, strict=True))
        for key in group[0]:
            if key in keys or key == "rep":
                continue
            values = [r[key] for r in group]
            if values[0] is None:
                assert all(v is None for v in values)
                quant = [None] * 5
            else:
                quant = np.percentile(values, [0, 25, 50, 75, 100]).tolist()
            for suffix, v in zip(
                ["_min", "_q1", "", "_q3", "_max"], quant, strict=True
            ):
                base[key + suffix] = v
            base[key + "_iqr"] = quant[3] - quant[1] if quant[1] is not None else None
        summary.append(base)
    return summary


@functools.lru_cache(None)
def service(out, sense):
    return int(output(out / "bin/service", str(sense * 1000000), "64"))


def issue(cost, start, count, width=2, limit=128, period=1000, parent=1, span=32):
    """All addresses unique. FIFO sectors, fixed service implies ordered returns.
    Parent k+span waits for k, exactly as in concurrent/live.cpp. Times in ps.
    """
    done = []
    for i in range(count):
        ready = start + 1 if parent > 1 else start
        if i // parent >= span:
            ready = done[(i // parent - span + 1) * parent - 1] + 1
        if i >= limit:
            ready = max(ready, done[i - limit])
        tick = (ready + period - 1) // period * period
        if i >= width:
            tick = max(tick, done[i - width] - cost + period)
        done.append(tick + cost)
    return done[-1]


def compare(h, t):
    return {
        "hbf_ps": h,
        "token_ps": t,
        "difference_ps": h - t,
        "relative_pct": (h - t) * 100 / t,
    }


def model_rows(out, senses=SENSES, partial=False):
    rows = []
    digests = set()
    for s in senses:
        for r in range(6):
            key = f"model-{s}-{r}"
            if partial and not (out / key / "done.json").exists():
                continue
            d = locate(out, key)
            model_check(d)
            p = d / "live"
            j = read(p / "results.json")["cases"][1]["statistics"]
            cfg = j["controller"]
            assert [
                cfg[k]
                for k in [
                    "gpu_issue_width",
                    "gpu_max_outstanding",
                    "gpu_cycle_ps",
                    "gpu_request_bytes",
                ]
            ] == [2, 128, 1000, 64]
            assert cfg["gpu_mshrs"] >= 128
            assert (
                f"sense_ps = {s * 10**6}\n"
                in (p / "resident/effective.ini").read_text()
            )
            m = read(p / "native/model.json")
            assert len(m["clocks_ns"]) == 2 and all(
                a <= b <= c and a < c for a, b, c in m["clocks_ns"]
            )
            assert read(p / "identity.json")["image"] == sha(p / "gate.fp16")
            assert len(read(p / "native/numerics.json")["files"]) == 6
            digests.add(sha(p / "native/numerics.json"))
            assert len(m["input_ids"]) == 44 and len(m["tokens"]) == 2
            for role in ["native", "resident"]:
                for name, signature in read(p / role / "numerics.json")[
                    "files"
                ].items():
                    assert sha(p / role / name) == signature
            for phase, a in enumerate(j["phases"]):
                assert a["requested_read_bytes"] == 6291456 and a["phase"] == phase
                assert a["parent_reads"] == 6144 and a["mshr_hits"] == 0
                assert a["elapsed_ps"] > 0 and a["senses"] + a["cache_hits"] == 98304
                obs = p / "resident/observed" / str(phase)
                for name in ["parents", "sectors", "sources", "device"]:
                    f = name + ".u64"
                    assert sha(obs / f) == sha(p / "resident/replay" / str(phase) / f)
                parents = np.fromfile(obs / "parents.u64", "<u8").reshape(-1, 10)
                assert len(parents) == 6144 and np.all(
                    parents[:, 2] == np.arange(6144) * 1024
                )
                assert np.all(parents[:32, 6] == a["origin_ps"] + 1)
                assert np.all(parents[32:, 6] == parents[:-32, 7] + 1)
                assert int(max(parents[:, 7])) - a["origin_ps"] == a["elapsed_ps"]
                start, _, end = m["clocks_ns"][phase]
                native = (end - start) * 1000
                h = a["elapsed_ps"]
                t = (
                    issue(service(out, s), a["origin_ps"], 98304, parent=16)
                    - a["origin_ps"]
                )
                if r:
                    rows.append(
                        dict(
                            sense_us=s,
                            phase=["TTFT", "TPOT"][phase],
                            rep=r,
                            native_ps=native,
                            hbf_read_ps=h,
                            token_read_ps=t,
                            senses=a["senses"],
                            hits=a["cache_hits"],
                            hbf_GBps=6291456000 / h,
                            token_GBps=6291456000 / t,
                            **compare(native + h, native + t),
                        )
                    )
    assert len(digests) == 1
    return rows


def sample(out, name):
    d = locate(out, name)
    probe_check(d)
    x = read(d / "input.json")
    argv = read(d / "command.json")["argv"]
    expected = [
        x["mode"],
        x["blocks"],
        x["size"],
        x["loops"],
        int(x["serial"]),
        x["cost"],
        x["window"],
        x["stride"],
        x["spread"],
    ]
    assert argv[-9:] == list(map(str, expected))
    if (d / "stats.json").exists():
        st = read(d / "stats.json")
        assert st["data_mode"] == x["mode"] and st["gpu_request_bytes"] == 64
        assert st["gpu_issue_width"] == 2 and st["gpu_cycle_ps"] == 1000
        assert st["gpu_max_outstanding"] == 128
        assert all(
            st["data"][k] == 0
            for k in ["outstanding_attempts", "outstanding_tickets", "host_failures"]
        )
    return d, read(d / "probe.json"), read(d / "input.json")


def latency(out):
    rows = []
    for n in LOOPS:
        costs = []
        for r in range(6):
            d, _, _ = sample(out, f"cal-{n}-{r}")
            g = gates(d)[0]
            if r:
                costs.append(g["computed_gpu_ns"] - g["start_gpu_ns"])
        c = stats.median(costs) * 1000 if n else 0
        for r in range(6):
            paired = {}
            for serial in (0, 1):
                for delta in DELAYS:
                    d, q, x = sample(out, f"e1-{n}-{delta}-{serial}-{r}")
                    assert (x["cost"], x["delay"], x["serial"], x["loops"]) == (
                        c,
                        delta,
                        serial,
                        n,
                    )
                    assert (
                        x["mode"] == "ram_store"
                        and x["blocks"] == 1
                        and x["size"] == 64
                    )
                    st = read(d / "stats.json")
                    assert (
                        st["senses"] == 1
                        and f"sense_ps = {(15 + delta) * 10**6}\n"
                        in st["effective_ini"]
                    )
                    h = q["complete"] - q["origin"]
                    total = q["end"] - q["origin"]
                    ts = issue(service(out, 15 + delta), q["origin"], 1) - q["origin"]
                    ideal = c + h if serial else max(c, h)
                    if not delta:
                        base = total
                        first = h
                    exposed = total - base
                    assert total == ideal and (not delta or h > first)
                    if not serial:
                        paired[delta] = h
                    else:
                        assert h == paired[delta]
                    if r:
                        rows.append(
                            dict(
                                loops=n,
                                path="serial" if serial else "parallel",
                                extra_us=delta,
                                rep=r,
                                compute_ps=c,
                                read_ps=h,
                                frontier_error_ps=total - ideal,
                                exposed_ps=exposed,
                                transfer_error_pct=100 * (exposed / delta / 1e6 - 1)
                                if delta and serial
                                else None,
                                hidden_pct=100 * (1 - exposed / delta / 1e6)
                                if delta
                                else None,
                                **compare(total, c + ts if serial else max(c, ts)),
                            )
                        )
    parallel = [a for a in rows if a["extra_us"] and a["path"] == "parallel"]
    assert any(0 < a["exposed_ps"] < a["extra_us"] * 1e6 for a in parallel)
    assert any(
        a["compute_ps"] >= a["read_ps"] and a["exposed_ps"] == 0 for a in parallel
    )
    assert all(
        a["exposed_ps"] > 0 for a in rows if a["path"] == "serial" and a["extra_us"]
    )
    for extra in DELAYS:
        series = [a for a in parallel if a["extra_us"] == extra and a["rep"] == 1]
        series.sort(key=lambda a: a["compute_ps"])
        assert all(a["exposed_ps"] >= b["exposed_ps"] for a, b in pairwise(series))
    return rows


def overhead_rows(out):
    rows = []
    for n in CTAS:
        for r in range(6):
            for m in MODES:
                d, q, x = sample(out, f"e2-{n}-{m}-{r}")
                assert x["blocks"] == n and x["mode"] == m and x["size"] == 524288
                v = read(d / "resources.json")
                core = q["core_ns"]
                results = [g["result"] for g in gates(d)]
                if m == "native":
                    ref = results
                    native = core
                assert ref == results
                if m == "timing_only":
                    target = q["complete"] - q["origin"]
                if m == "ram_store":
                    assert target == q["complete"] - q["origin"]
                samples = np.loadtxt(d / "nvml.csv", delimiter=",", ndmin=2)
                assert (
                    v["vram_bytes"] == max(samples[:, 1])
                    and len(samples) == v["samples"]
                )
                count = q["bytes"] // 64 if q["parents"] else 0
                if r:
                    rows.append(
                        {
                            "ctas": n,
                            "mode": m,
                            "rep": r,
                            "core_ms": core / 1e6,
                            "target_ps": q["complete"] - q["origin"] if count else None,
                            "h2d_bytes": q["bytes"] if m == "ram_store" else 0,
                            "process_ms": v["process_ns"] / 1e6,
                            "rss_MiB": v["rss_kib"] / 1024,
                            "vram_MiB": v["vram_bytes"] / 2**20,
                            "slowdown": core / native,
                            "sectors": count,
                            "parents": q["parents"],
                            "bytes": q["bytes"],
                            "requests_s": count * 1e9 / core if count else None,
                        }
                    )
    return rows


def patterns(out):
    rows = []
    for group in ["b", "c"]:
        for k in [1, 2, 4, 8, 16] if group == "b" else [1, 2, 4, 8]:
            for r in range(6):
                d, q, x = sample(out, f"{group}-{k}-{r}")
                st = read(d / "stats.json")
                n = 16 if group == "b" else 8
                width = k if group == "b" else n
                assert st["senses"] == n and x["window"] == width and x["blocks"] == n
                assert x["stride"] == (4096 if group == "b" else 65536)
                assert x["spread"] == (16 if group == "b" else k)
                slots = [tuple(a[6][:3]) for a in st["selections"] if a[5] == "nand"]
                expected = [
                    (i, 0, 0) if group == "b" else (0, 0, i % k) for i in range(n)
                ]
                assert sorted(slots) == sorted(expected), (slots, expected)
                tick = q["origin"]
                for _ in range(n // width):
                    tick = issue(service(out, 15), tick, width)
                h = q["complete"] - q["origin"]
                t = tick - q["origin"]
                if r:
                    rows.append(
                        dict(
                            group=group,
                            setting=k,
                            rep=r,
                            banks=len(set(slots)),
                            outstanding=st["max_outstanding"],
                            hbf_GBps=n * 64000 / h,
                            token_GBps=n * 64000 / t,
                            **compare(h, t),
                        )
                    )
    return rows
