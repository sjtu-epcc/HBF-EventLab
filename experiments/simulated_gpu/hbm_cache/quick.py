"""Controller tests and deterministic joint replay gates."""
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SHORT = ROOT / "shared-replay-20261126/short"


def check(value, message):
    if not value:
        raise ValueError(message)


def sha(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def strip_history(log):
    # A single stderr retirement message can interrupt buffered stdout,
    # including inside a numeric field. Remove only that complete diagnostic.
    return re.sub(r"EVENTLAB_HISTORY_RETIRED requests=\d+ cumulative_completed=\d+\n", "", log)


def counters(log, key):
    log = strip_history(log)
    return [dict((k, int(v)) for k, v in re.findall(r"(\w+)=(\d+)", row))
            for row in re.findall("^" + key + " (.+)$", log, re.M)]


def cycles(log, key):
    log = strip_history(log)
    return [int(x) for x in re.findall("^" + key + r" = (\d+)$", log, re.M)]


def lifecycle(path, count):
    """Check every demand's identity, fields, timing and exactly-once return."""
    issued, progress, latency = {}, {}, {}
    with path.open() as f:
        for r in csv.DictReader(f):
            uid, at = int(r["id"]), int(r["tick_ps"])
            state = progress.get(uid, 0)
            check(state < 3 and r["event"] == ("INGRESS", "COMPLETED", "RETURNED")[state],
                  f"bad lifecycle for {uid}")
            fields = tuple(r[k] for k in ("source", "address", "bytes", "write"))
            if state == 0:
                issued[uid] = (at, fields)
            else:
                start, original = issued[uid]
                check(fields == original and at >= start, f"bad response for {uid}")
                if state == 1:
                    latency[uid] = at - start
                else:
                    check(at >= start + latency[uid], f"early return for {uid}")
            progress[uid] = state + 1
    check(len(issued) == count and all(n == 3 for n in progress.values()), "missing returns")
    return [latency[k] for k in issued]


def verify(path, repeat, enabled):
    log = (path / "run.log").read_text()
    times = cycles(log, "gpu_sim_cycle")
    check(len(times) == 2 and all(times), "missing cycles")
    check(cycles(log, "gpu_sim_insn") == ([454677]*2 if repeat else [464, 454677]), "instructions")
    check(cycles(log, "gpu_tot_issued_cta") == ([24, 48] if repeat else [1, 25]), "CTA")
    counts = [768, 1536] if repeat else [0, 768]
    gpu = counters(log, "EVENTLAB_GPU")
    device = counters(log, "EVENTLAB_DEVICE")
    check(len(gpu) == len(device) == 2, "missing statistics")
    for g, d, n in zip(gpu, device, counts):
        check(g["admitted"] == g["completed"] == g["returned"] == n, "request count")
        check(g["owned"] == g["failed"] == 0 and d["drained"] == 1, "incomplete run")
    latency = lifecycle(path/"eventlab.csv", counts[-1])
    cache = counters(log, "HBM_CACHE")
    check(len(cache) == (2 if enabled else 0), "cache mode")
    for s, n in zip(cache, counts):
        check(s["accesses"] == s["replies"] == n, "cache accounting")
        check(s["hits"] + s["merged"] + s["misses"] == n, "classifications")
        check(s["misses"] == s["fills"] and s["drained"] == 1, "undrained fills")
        check(s["hbm_pending"] == s["hbf_pending"] == 0, "pending transactions")
        total = sum(s[k+"_bytes"] for k in ("tag_read", "tag_write", "hit", "fill", "reread"))
        check(s["hbm_completed"] * 32 == total, "physical HBM sectors")
    return dict(cycles=times, mean_ready_ps=[statistics.mean(latency[i:i+768])
                for i in range(0, len(latency), 768)], cache=cache, device=device)


def run(build, out, summary):
    sim = build/"sim"
    binary = sim/"gpu-simulator/bin/release/accel-sim.out"
    test = Path(os.environ.get("HBM_TEST_BUILD",build/"eventlab")).resolve()/"integrations/simulated_gpu/gpu_hbm_cache_tests"
    check(test.is_file() and binary.is_file(), "missing isolated build")
    inputs = [*sorted((SHORT/"trace-two").iterdir()), SHORT/"image-pages.txt",
              SHORT/"original.config", SHORT/"backend.ini", SHORT/"reference-eventlab.csv",
              HERE/"config/default.ini", HERE/"replay.sh", Path(__file__), test, binary]
    summary["sha256"] = {str(p): sha(p) for p in inputs}
    summary["revision"] = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    subprocess.run([test], check=True, timeout=30, cwd=out)
    repeat = out/"repeat"
    repeat.mkdir()
    source = SHORT/"trace-two/kernelslist.g"
    kernel = source.read_text().splitlines()[1]
    shutil.copyfile(source.parent/kernel, repeat/kernel)
    (repeat/"kernelslist.g").write_text((kernel+"\n")*2)
    default = (HERE/"config/default.ini").read_text()
    modes = {
        "bypass": None,
        "zero": default.replace("hbm_cache_ratio=0.25", "hbm_cache_ratio=0"),
        "forward": default,
        "tag_reread": default.replace("tag=sram", "tag=hbm").replace("miss=forward", "miss=reread"),
        "repeat_control": None,
        "repeat_hot": default,
        "repeat_clear": default.replace("clear_each_kernel=0", "clear_each_kernel=1"),
    }
    for name, config in modes.items():
        mode = "bypass"
        if config:
            mode = out/(name+".ini")
            mode.write_text(config)
        repeated = name.startswith("repeat")
        traces = repeat/"kernelslist.g" if repeated else source
        path = out/name
        print("quick", name, flush=True)
        start = time.monotonic()
        subprocess.run(["bash", HERE/"replay.sh", sim, SHORT/"original.config", traces,
                        SHORT/"backend.ini", SHORT/"image-pages.txt", mode, path],
                       check=True, timeout=int(os.environ.get("QUICK_TIMEOUT", "120")))
        record = verify(path, repeated, config is not None and name != "zero")
        summary[name] = record
        record["wall_seconds"] = time.monotonic()-start
        if name in ("bypass", "zero"):
            check(record["cycles"] == [5264,27883], "cycle regression")
            check(sha(path/"eventlab.csv") == sha(SHORT/"reference-eventlab.csv"), "event regression")
        elif name == "forward":
            s = record["cache"][-1]
            check((s["misses"],s["merged"],s["fills"]) == (13,755,13), "cold working set")
            check(s["fill_bytes"] == s["hbf_bytes"] == 13*4096, "fill size")
        elif name == "tag_reread":
            s = record["cache"][-1]
            check(s["tag_read_bytes"] == 768*128 and s["tag_write_bytes"] == 13*32, "tag bytes")
            check(s["reread_bytes"] == 768*32, "reread bytes")
        elif name == "repeat_hot":
            a,b = record["cache"]
            check(b["hits"]-a["hits"] == 768 and b["hbf_bytes"] == a["hbf_bytes"], "hot hits")
        elif name == "repeat_clear":
            a,b = record["cache"]
            check(b["clears"] == 2 and b["misses"]-a["misses"] == 13, "cold reset")


if __name__ == "__main__":
    import sys
    build, out = map(lambda p: Path(p).resolve(), sys.argv[1:])
    out.mkdir(parents=True, exist_ok=False)
    summary = {"status": "FAIL"}
    try:
        run(build, out, summary)
        summary["status"] = "PASS"
    except Exception as e:
        summary["error"] = str(e)
        raise
    finally:
        (out/"quick.json").write_text(json.dumps(summary, indent=2)+"\n")
        print(summary["status"], out/"quick.json")
