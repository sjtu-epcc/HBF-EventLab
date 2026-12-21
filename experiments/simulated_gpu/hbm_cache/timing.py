"""Joint Accel-Sim/EventLab probes with fixed replay inputs per comparison."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import csv
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import time

from micro import derive
from quick import HERE, SHORT, check, counters, cycles, lifecycle, sha

# Except for the intentionally small capacity sweep, reserve 16 MiB.
# This is an addressable partition of the timing model, not a product SKU.
BASE = dict(total_bytes=64<<20, line=128, ways=16, mapping="xor")
SERIAL = ("serial","no_compute","bank",False)
PARALLEL = ("parallel","no_compute","spread",False)


def cases():
    yield "control", SERIAL, None
    yield "reuse", SERIAL, {}
    yield "repeat_reuse", SERIAL, {}
    for group in ["no_compute","default"]:
        for mode in ["parallel","serial"]:
            workload = mode,group,"spread",False
            for key, cfg in [("control",None),("cache",{})]:
                yield f"{mode}_{group}_{key}", workload, cfg
    for pct in [0,1,5,10,25,50,75,100]:
        yield f"ratio_{pct}", SERIAL, dict(total_bytes=32768,ways=2,mapping="modulo",
                                           hbm_cache_ratio=f"{pct/100:.2f}")
    for n in [128,256,512,1024,4096,16384,65536]:
        yield f"line_{n}", SERIAL, dict(line=n)
    conflict = ("serial","no_compute","conflict",False)
    for n in [1,2,4,8,16]:
        yield f"ways_{n}", conflict, dict(mapping="modulo",ways=n)
    for name in ["lru","fifo","random"]:
        yield "policy_"+name, conflict, dict(mapping="modulo",ways=8,replacement=name)
    for name in ["forward","reread"]:
        for tag in ["sram","hbm"]:
            yield f"{name}_{tag}", SERIAL, dict(miss=name,tag=tag)
    for param, choices in dict(mshrs=[1,2,8],concurrent_fills=[1,2,4],
                               bytes_per_cycle=[32,128,1024],fill_queue=[1,4],
                               request_queue=[1,16],tags_per_cycle=[1,8],tag_cycles=[1,32]).items():
        for n in choices:
            cfg = dict(line=4096,concurrent_fills=1, **{param:n}) if param=="fill_queue" else {param:n,"line":4096}
            yield f"{param}_{n}", PARALLEL, cfg
    for tag in ["sram","hbm"]:
        for mixed in [False,True]:
            yield f"contend_{tag}_{int(mixed)}", (*SERIAL[:3],mixed), dict(line=16384,tag=tag)


def ini(overrides):
    cfg = dict(row.split("=",1) for row in (HERE/"config/default.ini").read_text().splitlines()
               if row and not row.startswith("#"))
    cfg.update(BASE)
    cfg.update(overrides)
    return "".join(f"{k}={v}\n" for k,v in cfg.items())


def analyze(path, enabled):
    log = (path/"run.log").read_text()
    durations = cycles(log,"gpu_sim_cycle")
    check(len(durations)==2 and cycles(log,"gpu_tot_issued_cta")==[1,2], "incomplete CTA")
    inst = cycles(log,"gpu_sim_insn")
    check(len(inst)==2 and inst[0]==inst[1]>0,"instruction counts")
    lat = lifecycle(path/"eventlab.csv",128)
    gpu, page, device, cache = (counters(log,key) for key in
                              ("EVENTLAB_GPU","EVENTLAB_PAGE","EVENTLAB_DEVICE","HBM_CACHE"))
    check(len(gpu)==len(page)==len(device)==2 and len(cache)==2*enabled,"missing counters")
    reads, writes = [cycles(log,"total dram "+op) for op in ("reads","writes")]
    check(len(reads)==len(writes)==2,"missing DRAM counters")
    rows = []
    for i in range(2):
        n = 64*(i+1)
        g = gpu[i]
        check(g["admitted"]==g["completed"]==g["returned"]==n and g["owned"]==g["failed"]==0,
              "incomplete requests")
        check(device[i]["drained"]==1, "not drained")
        values = sorted(lat[i*64:n])
        def diff(seq, key):
            return seq[i][key]-(seq[i-1][key] if i else 0)
        row = dict(phase="warm" if i else "cold", cycles=durations[i], instructions=inst[i],
                   reads=reads[i]-(reads[0] if i else 0), writes=writes[i]-(writes[0] if i else 0),
                   latency_ps=statistics.mean(values),sense=diff(device,"senses"),
                   backend_bytes=64*diff(page,"reads"), demand_bytes=2048,
                   hits=0,hit_rate=0)
        for p in [50,95,99]:
            row[f"p{p}_ps"]=values[math.ceil(64*p/100)-1]
        if enabled:
            s=cache[i]
            check(s["drained"]==1 and not s["hbm_pending"] and not s["hbf_pending"],"unfinished traffic")
            check(s["accesses"]==s["replies"]==n and s["misses"]==s["fills"],"bad fill count")
            check(s["hits"]+s["misses"]+s["merged"]==n,"unclassified accesses")
            for k in s:
                if not k.startswith(("max_","last_")) and k not in {"drained","ordinary_pages"}:
                    row[k]=diff(cache,k)
            row["hit_rate"]=row["hits"]/64
            check(row["reads"]*32==sum(row[k] for k in
                    ("hit_bytes","tag_read_bytes","reread_bytes","ordinary_reads")), "DRAM read mismatch")
            check(row["writes"]*32==sum(row[k] for k in
                    ("fill_bytes","tag_write_bytes","ordinary_writes")), "DRAM write mismatch")
        row["amplification"]=row["backend_bytes"]/row["demand_bytes"]
        rows.append(row)
    return rows


def gates(r):
    control, hot = r["control"][1], r["reuse"][1]
    check(hot["hits"]==64 and hot["backend_bytes"]==0 and control["sense"]==16,"reuse coverage")
    check(hot["cycles"]<control["cycles"] and hot["latency_ps"]<control["latency_ps"],"reuse benefit")
    check(r["reuse"]==r["repeat_reuse"],"determinism")
    for name,rows in r.items():
        if name.startswith(("ratio_","line_","ways_","policy_","forward_","reread_")):
            check(rows[1]["instructions"]==control["instructions"],"inconsistent inputs")
    for n in [128,256,512,1024,4096,16384,65536]:
        first,last=r[f"line_{n}"]
        check(first["backend_bytes"]==first["fill_bytes"]==16*n and last["hits"]==64,
              f"granularity {n}")
    check(r["ratio_0"]==r["control"] and r["ratio_100"][1]["hits"]==64, "ratio endpoints")
    check(r["ways_1"][1]["hits"]==0 and r["ways_16"][1]["hits"]==64,"conflicts")
    check(r["reread_sram"][0]["reread_bytes"]==2048 and not r["forward_sram"][0]["reread_bytes"],
          "miss path")
    check(r["forward_hbm"][1]["tag_read_bytes"]>0 and r["forward_hbm"][1]["cycles"]>
          r["forward_sram"][1]["cycles"],"tag path")
    check(r["mshrs_1"][0]["mshr_stalls"]>0, "MSHR saturation")
    check(r["tag_cycles_32"][1]["latency_ps"]>r["tag_cycles_1"][1]["latency_ps"], "tag latency")
    check(r["fill_queue_1"][0]["fill_stalls"]>r["fill_queue_4"][0]["fill_stalls"],"fill queue limit")
    check(r["mshrs_1"][0]["cycles"]>r["mshrs_8"][0]["cycles"],"MSHR effect")
    check(r["concurrent_fills_1"][0]["cycles"]>r["concurrent_fills_4"][0]["cycles"],"fill concurrency")
    check(r["bytes_per_cycle_32"][0]["bandwidth_stalls"]>r["bytes_per_cycle_1024"][0]["bandwidth_stalls"],
          "controller saturation")
    check(r["request_queue_1"][0]["cycles"]>r["request_queue_16"][0]["cycles"],"request queue")
    check(r["parallel_no_compute_cache"][0]["cycles"]<r["serial_no_compute_cache"][0]["cycles"],
          "independent memory issue")
    check(r["parallel_default_cache"][0]["cycles"]<r["serial_default_cache"][0]["cycles"],
          "parallel compute overlap")
    for tag in ("sram","hbm"):
        alone, mixed = r[f"contend_{tag}_0"][0], r[f"contend_{tag}_1"][0]
        check(mixed["ordinary_reads"]==2048 and not alone["ordinary_reads"],"ordinary traffic")
        check(mixed["fill_bytes"]==alone["fill_bytes"]==16*16384,"fill contention")
    for group in ["no_compute","default"]:
        for mode in ["serial","parallel"]:
            key=f"{mode}_{group}"
            check(r[key+"_control"][0]["instructions"]==r[key+"_cache"][0]["instructions"],"trace mismatch")


def run(build,out,summary):
    binary = build/"sim/gpu-simulator/bin/release/accel-sim.out"
    inputs = [binary, SHORT/"original.config",SHORT/"backend.ini",HERE/"replay.sh",
              HERE/"capacity.py",HERE/"micro.py",HERE/"quick.py",HERE/"config/default.ini",Path(__file__)]
    summary["sha256"] = {str(p):sha(p) for p in inputs}
    summary["revision"] = subprocess.check_output(["git","rev-parse","HEAD"],cwd=HERE,text=True).strip()
    sources={}
    for _, key, _ in cases():
        if key not in sources:
            src = out/"inputs"/"-".join(map(str,key))
            derive(src,*key[:3],mixed=key[3])
            sources[key]=src
    def execute(name,key,cfg):
        src = sources[key]
        path = out/name
        mode = "bypass"
        if cfg is not None:
            mode=out/(name+".ini")
            mode.write_text(ini(cfg))
        start = time.monotonic()
        subprocess.run(["bash",HERE/"replay.sh",build/"sim",SHORT/"original.config",src/"kernelslist.g",
            SHORT/"backend.ini",src/"image-pages.txt",mode,path],check=True,
            timeout=int(os.environ.get("TIMING_TIMEOUT","180")),env=dict(os.environ,DEADLOCK_DETECT="0"))
        records=analyze(path,cfg is not None and cfg.get("hbm_cache_ratio")!="0.00")
        return records,time.monotonic()-start
    results=summary["cases"]={}
    errors=summary["failures"]={}
    wall=summary["wall_seconds"]={}
    with ThreadPoolExecutor(max_workers=int(os.environ.get("TIMING_WORKERS","6"))) as pool:
        futures={pool.submit(execute,*job):job[0] for job in cases()}
        for future in as_completed(futures):
            name=futures[future]
            try:
                results[name],wall[name]=future.result()
                print("verified",name,flush=True)
            except Exception as e:
                errors[name]=str(e)
                print("FAIL",name,e,flush=True)
            (out/"progress.json").write_text(json.dumps(summary,indent=2)+"\n")
    check(not errors, f"failed probes {list(errors)}")
    with (out/"timing.csv").open("w") as f:
        fields=sorted(set().union(*(row for rows in results.values() for row in rows)))
        writer=csv.DictWriter(f,fieldnames=["case"]+fields)
        writer.writeheader()
        for name in sorted(results):
            for row in results[name]:
                writer.writerow(dict(case=name,**row))
    gates(results)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("build",type=Path)
    parser.add_argument("out",type=Path)
    args=parser.parse_args()
    out=args.out.resolve()
    out.mkdir(parents=True)
    summary={"status":"FAIL"}
    try:
        run(args.build.resolve(),out,summary)
        summary["status"]="PASS"
    except Exception as e:
        summary["error"]=str(e)
        raise
    finally:
        (out/"timing.json").write_text(json.dumps(summary,indent=2)+"\n")
        print(summary["status"],out/"timing.json")
