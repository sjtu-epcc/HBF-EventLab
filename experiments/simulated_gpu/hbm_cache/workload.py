"""Staged joint Qwen replays. Reuse only verified matching bundles."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import time
import uuid

from prepare_qwen import EXPECTED, PACKAGE, prepare
from quick import HERE, check, counters, cycles, sha

DATA = PACKAGE/"qwen"
CACHE = HERE/"config/qwen.ini"
STAGES = ("1","4","full")
MODES = ("native","bypass","cache")


def atomic(path, value):
    temp=path.with_suffix(".tmp")
    temp.write_text(json.dumps(value,indent=2)+"\n")
    temp.replace(path)


def monitor(cmd, target, timeout):
    start = time.monotonic()
    io_paths = [target/f for f in ("eventlab.csv","run.log","cache.csv","hbf.csv")]
    last_io, last_time = 0,start
    with (target.parent/"driver.log").open("x") as log, (target.parent/"monitor.jsonl").open("x") as history:
        process = subprocess.Popen(cmd,stdout=log,stderr=subprocess.STDOUT,start_new_session=True,
                                   env=dict(os.environ,DEADLOCK_DETECT="0"))
        try:
            while True:
                try:
                    code = process.wait(timeout=15)
                    check(code==0, f"exit {code}, inspect {target}")
                    return time.monotonic()-start
                except subprocess.TimeoutExpired:
                    pass
                now=time.monotonic()
                output=sum(p.stat().st_size for p in io_paths if p.is_file())
                if output!=last_io:
                    last_time,last_io=now,output
                record=dict(pid=process.pid,elapsed_s=int(now-start),output_bytes=output,
                            since_output_s=int(now-last_time))
                try:
                    stats=Path(f"/proc/{process.pid}/stat").read_text().split()
                    record.update(cpu_ticks=int(stats[13])+int(stats[14]),resident_pages=int(stats[23]))
                except OSError:
                    pass
                history.write(json.dumps(record)+"\n")
                history.flush()
                if now-start>timeout or now-last_time>int(os.getenv("QWEN_STALL_SECONDS","3600")):
                    raise TimeoutError(f"wall or output inactivity limit, inspect {target}")
        finally:
            if process.poll() is None:
                os.killpg(process.pid,signal.SIGTERM)
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid,signal.SIGKILL)
                    process.wait()


def verify(target, mode, count, launches):
    log=(target/"run.log").read_text()
    stats={key:cycles(log,field) for key,field in
           (("cycles","gpu_sim_cycle"),("instructions","gpu_sim_insn"),("ctas","gpu_tot_issued_cta"),
            ("dram_reads","total dram reads"),("dram_writes","total dram writes"))}
    check(all(len(v)==launches for v in stats.values()),"incomplete statistics")
    check(stats["ctas"]==[count*(i+1) for i in range(launches)],"CTA mismatch")
    check(min(stats["instructions"])>0 and len(set(stats["instructions"]))==1,"instructions")
    check("exit detected" in log and min(stats["cycles"])>0,"incomplete simulation")
    if mode=="native":
        check("EVENTLAB_GPU " not in log,"native routing")
        return stats
    for key in ("EVENTLAB_GPU","EVENTLAB_DEVICE","EVENTLAB_PAGE","HBM_CACHE","HBM_KERNEL"):
        stats[key]=counters(log,key)
    for i in range(launches):
        g=stats["EVENTLAB_GPU"][i]
        check(g["admitted"]==g["completed"]==g["returned"]>0 and g["owned"]==g["failed"]==0,
              "incomplete GPU requests")
        check(stats["EVENTLAB_DEVICE"][i]["drained"]==1,"undrained device")
        if mode=="cache":
            s=stats["HBM_CACHE"][i]
            check(s["accesses"]==g["returned"]==s["replies"]==s["hits"]+s["misses"]+s["merged"],
                  "inconsistent cache accounting")
            check(s["misses"]==s["fills"] and s["drained"]==1 and
                  s["hbm_pending"]==s["hbf_pending"]==0,"incomplete fills")
            check(s["hbm_completed"]*32==sum(s[k+"_bytes"] for k in
                  ("hit","reread","fill","tag_read","tag_write")), "physical cache traffic")
            if i:
                cold=stats["HBM_CACHE"][0]
                check(s["hits"]-cold["hits"]==cold["accesses"] and s["hbf_bytes"]==cold["hbf_bytes"],
                      "repeat working set did not hit")
    return stats


def replay(build, inputs, out, number, stage, mode):
    root=inputs/str(number)
    choice=json.loads((root/"selection.json").read_text())
    repeated=number==7979 and stage=="full" and mode!="native"
    sample=root/("repeat" if repeated else stage)
    listing=sample/"kernelslist.g"
    trace=sample/listing.read_text().splitlines()[0]
    check(sha(trace)==choice[stage],"source changed")
    check(listing.read_text().splitlines()==[trace.name]*(2 if repeated else 1),"launch order")
    count=choice["ctas"] if stage=="full" else int(stage)
    key=f"{number}-{stage}-{mode}"
    sim=build/"sim"
    files=[listing,trace,sample/"image-pages.txt",DATA/"common.config",DATA/"backend.ini",
           HERE/"replay.sh",HERE/"capacity.py",Path(__file__),sim/"gpu-simulator/bin/release/accel-sim.out"]
    if mode=="cache":
        files.append(CACHE)
    hashes={p.name:sha(p) for p in files}
    hashes["ordinary"]=os.environ.get("ORDINARY_BYTES")
    if os.getenv("ALLOCATION_LOG"):
        hashes["allocation"]=sha(Path(os.environ["ALLOCATION_LOG"]))
    fingerprint=hashlib.sha256(json.dumps(hashes,sort_keys=True).encode()).hexdigest()
    base=out/key/fingerprint
    base.mkdir(parents=True,exist_ok=True)
    for done in sorted(base.glob("*/verified.json")):
        saved=json.loads(done.read_text())
        if saved["hashes"]==hashes and all((done.parent/"run"/f).is_file() and
                sha(done.parent/"run"/f)==h for f,h in saved["outputs"].items()):
            print("reuse",key,flush=True)
            return saved
    attempt=base/uuid.uuid4().hex[:10]
    attempt.mkdir()
    target=attempt/"run"
    cmd=["bash",HERE/"replay.sh",sim,DATA/"common.config",listing,DATA/"backend.ini",
         sample/"image-pages.txt",CACHE if mode=="cache" else mode,target]
    print("start",key,attempt,flush=True)
    atomic(attempt/"command.json",dict(command=list(map(str,cmd)),hashes=hashes))
    elapsed=monitor(cmd,target,int(os.getenv("QWEN_TIMEOUT","172800")))
    stats=verify(target,mode,count,2 if repeated else 1)
    outputs=["run.log"]
    if mode!="native":
        outputs+=["eventlab.csv","backend.ini.effective.ini"]
    if mode=="cache":
        outputs+=["cache.csv","capacity.json"]
    result=dict(name=key,hashes=hashes,wall_seconds=elapsed,metrics=stats,path=str(target),
                outputs={file:sha(target/file) for file in outputs})
    atomic(attempt/"verified.json",result)
    print("verified",key,round(elapsed,1),stats["cycles"],flush=True)
    return result


def run(build,inputs,out,through):
    if not inputs.exists():
        prepare(inputs)
    check((inputs/"selection.json").is_file(),"incomplete Qwen preparation")
    out.mkdir(parents=True,exist_ok=True)
    results={"status":"INCOMPLETE","through":through,"runs":{},"errors":{},
             "revision":subprocess.check_output(["git","rev-parse","HEAD"],cwd=HERE,text=True).strip()}
    report=out/("workload-"+uuid.uuid4().hex[:8]+".json")
    print("report",report,flush=True)
    for stage in STAGES:
        with ThreadPoolExecutor(max_workers=int(os.getenv("WORKLOAD_WORKERS","8"))) as pool:
            futures={pool.submit(replay,build,inputs,out,n,stage,m):f"{n}-{stage}-{m}"
                     for m in ("cache","bypass","native") for n in EXPECTED.values()}
            for future in as_completed(futures):
                name=futures[future]
                try:
                    results["runs"][name]=future.result()
                except Exception as error:
                    results["errors"][name]=repr(error)
                    print("FAIL",name,error,flush=True)
                atomic(report,results)
        if results["errors"]:
            results["status"]="FAIL"
            atomic(report,results)
            raise ValueError(results["errors"])
        for number in EXPECTED.values():
            records=[results["runs"][f"{number}-{stage}-{m}"]["metrics"] for m in MODES]
            check(len({r["instructions"][0] for r in records})==1,"instruction mismatch")
            check(records[1]["EVENTLAB_GPU"][0]["returned"]==records[2]["EVENTLAB_GPU"][0]["returned"],
                  "HBF demand count mismatch")
        print("stage verified",stage,flush=True)
        if stage==through:
            break
    results["status"]="PASS" if through=="full" else "PARTIAL"
    atomic(report,results)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("build",type=Path)
    parser.add_argument("out",type=Path)
    parser.add_argument("--inputs",type=Path)
    parser.add_argument("--through",choices=STAGES,default="full")
    args=parser.parse_args()
    run(args.build.resolve(),(args.inputs or args.out/"inputs").resolve(),args.out.resolve(),args.through)
