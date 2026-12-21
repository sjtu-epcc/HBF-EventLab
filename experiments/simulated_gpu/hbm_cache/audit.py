"""Stream the original bridge events, checking identities before aggregating."""
from collections import Counter
import csv
import json
import math
import re
from pathlib import Path
from quick import check, sha

BASE=274877906944
CORE_GHZ=1.410
DRAM_GHZ=1.512


def latencies(hist):
    count=sum(hist.values())
    if not count:
        return {}
    result={"mean_ps":sum(k*v for k,v in hist.items())/count}
    seen=0
    for value, n in sorted(hist.items()):
        seen+=n
        for pct in (50,95,99):
            if seen>=math.ceil(count*pct/100):
                result.setdefault(f"p{pct}_ps",value)
    return result


def events(path, counts, cached, weight_bytes):
    """Read each demand once in admission order. Fill requests use distinct IDs."""
    pending={}
    last_id=0
    hist=[Counter() for _ in counts]
    response=[Counter() for _ in counts]
    classified=[[Counter(),Counter()] for _ in counts]
    sectors=[bytearray(weight_bytes//32) for _ in counts]
    n=phase=0
    cache=(path/"cache.csv").open() if cached else None
    try:
        tags=csv.reader(cache) if cached else None
        if cached:
            check(next(tags)==["id","address","bytes","hit","arrival_ps","ready_ps"],"latency schema")
        with (path/"eventlab.csv").open() as file:
            rows=csv.reader(file)
            check(next(rows)==["event","id","source","tick_ps","address","bytes","write"],"event schema")
            for event,uid,source,at,address,width,write in rows:
                at=int(at)
                if event=="INGRESS":
                    check(int(uid)>last_id and n<counts[-1],"duplicate or extra admission")
                    if n==counts[phase]:
                        check(not pending,"cross-kernel leakage")
                        phase+=1
                    last_id=int(uid)
                    off=int(address)-BASE
                    check(0<=off<weight_bytes and off%32==0 and width=="32" and write=="0",
                          "expected read-only weight sector")
                    sectors[phase][off//32]=1
                    n+=1
                    pending[uid]=(source,address,at,None)
                else:
                    src,addr,start,ready=pending[uid]
                    check(src==source and addr==address and width=="32" and write=="0","changed request")
                    if event=="COMPLETED":
                        check(ready is None and at>=start,"bad completion")
                        hist[phase][at-start]+=1
                        pending[uid]=(src,addr,start,at)
                        if cached:
                            cid,logical,size,hit,arrival,finish=next(tags)
                            check(cid==uid and int(logical)+BASE==int(addr) and width==size and
                                  hit in ("0","1") and int(arrival)==start and int(finish)==at,"cache event mismatch")
                            classified[phase][int(hit)][at-start]+=1
                    else:
                        check(event=="RETURNED" and ready is not None and at>=ready,"bad return")
                        response[phase][at-start]+=1
                        del pending[uid]
        check(n==counts[-1] and not pending,"missing returns")
        if cached:
            check(next(tags,None) is None,"extra cache replies")
    finally:
        if cache:
            cache.close()
    return [dict(latencies(h),unique_sectors=sum(sectors[i]),returned_mean_ps=latencies(response[i])["mean_ps"],
                 hit_mean_ps=latencies(classified[i][1]).get("mean_ps"),
                 nonhit_mean_ps=latencies(classified[i][0]).get("mean_ps"),
                 hit_events=sum(classified[i][1].values())) for i,h in enumerate(hist)]


def metrics(run,weight_bytes):
    name=run["name"]
    kid,stage,mode=name.split("-")
    path=Path(run["path"])
    for f,h in run["outputs"].items():
        check(sha(path/f)==h, f"changed result {path/f}")
    s=run["metrics"]
    cache=mode=="cache"
    if mode!="native":
        lat=events(path,[g["returned"] for g in s["EVENTLAB_GPU"]],cache,weight_bytes)
    rows=[]
    for i,cycles in enumerate(s["cycles"]):
        def delta(key,field=None):
            a=s[key]
            def value(j):
                return a[j][field] if field else a[j]
            return value(i)-(value(i-1) if i else 0)
        ns=cycles/CORE_GHZ
        dram_r,dram_w=delta("dram_reads")*32,delta("dram_writes")*32
        row=dict(kernel=kid,stage=stage,mode=mode,launch=i+1,cycles=cycles,
                 gpu_us=ns/1000,instructions=s["instructions"][i],cta=delta("ctas"),
                 hbm_read_bytes=dram_r,hbm_write_bytes=dram_w,
                 hbm_util=(dram_r+dram_w)/(40*16*2*DRAM_GHZ*ns),
                 run_wall_s=run["wall_seconds"],run_wall_lower_bound_s=run.get("wall_lower_bound_s"),
                 simulator_wall_s=int(re.findall(r"gpgpu_simulation_time = .*?\((\d+) sec\)",
                                                (path/"run.log").read_text())[-1]))
        if mode!="native":
            row.update(lat[i])
            demand=delta("EVENTLAB_GPU","returned")*32
            backend=delta("EVENTLAB_PAGE","reads")*64
            row.update(demand_bytes=demand,media_bytes=backend,amplification=backend/demand,
                       hbf_util=backend/(16*188*ns),senses=delta("EVENTLAB_DEVICE","senses"))
        if cache:
            s0=s["HBM_CACHE"][i]
            for k in ("accesses","hits","misses","merged","fills","evictions","hit_bytes",
                      "tag_lookups","tag_read_bytes","tag_write_bytes","fill_bytes","reread_bytes",
                      "ordinary_reads","ordinary_writes","mshr_stalls","fill_stalls","way_stalls",
                      "port_stalls","bandwidth_stalls","hbf_bytes","ticks","mshr_sum","fill_queue_sum"):
                row[k]=delta("HBM_CACHE",k)
            check(row["hits"]==row["hit_events"],"hit trace mismatch")
            check(dram_r==sum(row[k] for k in ("hit_bytes","tag_read_bytes","reread_bytes","ordinary_reads")),
                  "read accounting")
            check(dram_w==sum(row[k] for k in ("fill_bytes","tag_write_bytes","ordinary_writes")),
                  "write accounting")
            # set_kernel_done records the zero-based core cycle before the tick increment.
            execution=s["HBM_KERNEL"][i]["execution_cycles"]+1
            check(execution<=cycles,"kernel timestamp")
            row.update(hit_rate=row["hits"]/row["accesses"],avg_mshr=row["mshr_sum"]/row["ticks"],
                       avg_fill_queue=row["fill_queue_sum"]/row["ticks"],execution_cycles=execution,
                       drain_tail_cycles=cycles-execution,drain_tick=s0["ticks"],
                       last_fill_tick=s0["last_fill"] if row["fills"] else None,
                       last_reply_tick=s0["last_reply"])
        rows.append(row)
    return rows


def audit(report, inputs, output):
    data=json.loads(report.read_text())
    check(data["status"] in ("PARTIAL","PASS") and not data["errors"],"unverified workload")
    weights={str(r["id"]):r["weight_bytes"] for r in json.loads((inputs/"selection.json").read_text())}
    results=[]
    for name,r in sorted(data["runs"].items()):
        print("audit",name,flush=True)
        results.extend(metrics(r,weights[name.split("-")[0]]))
    mapping={(r["kernel"],r["stage"],r["launch"],r["mode"]):r for r in results}
    for row in results:
        k,stage,i=row["kernel"],row["stage"],row["launch"]
        native=mapping[k,stage,1,"native"]
        base=mapping[k,stage,i,"bypass"]
        check(row["instructions"]==native["instructions"] and row["cta"]==native["cta"],"work mismatch")
        if row["mode"]=="cache":
            check(base["unique_sectors"]==row["unique_sectors"],"sector count mismatch")
            row["speedup"]=base["cycles"]/row["cycles"]
            row["relative_to_native"]=row["cycles"]/native["cycles"]
    output.mkdir(parents=True)
    with (output/"workload.csv").open("w") as f:
        writer=csv.DictWriter(f,fieldnames=sorted(set().union(*(r.keys() for r in results))))
        writer.writeheader()
        writer.writerows(results)
    (output/"audit.json").write_text(json.dumps(dict(status=data["status"],rows=results),indent=2)+"\n")


if __name__=="__main__":
    import sys
    audit(*map(Path,sys.argv[1:]))
