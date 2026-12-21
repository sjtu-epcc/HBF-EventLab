"""Stage orchestration, isolated result storage and replay provenance."""
import argparse
from datetime import datetime, timezone
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import uuid

from archive import import_runs
from audit import audit
from charts import micro_charts, workload_charts, pdf_backend
from micro import CAPTURES
from quick import HERE, ROOT, SHORT, check, sha
from workload import atomic, run as workload


def read(path):
    return json.loads(path.read_text())


def fingerprint(value):
    return hashlib.sha256(json.dumps(value,sort_keys=True).encode()).hexdigest()


def runtime(build):
    sim=build/"sim/gpu-simulator"
    libraries=list(sim.glob("gpgpu-sim/lib/*/*/release/libcudart.so"))
    check(len(libraries)==1,"expected exactly one release simulator library")
    files=[sim/"bin/release/accel-sim.out",libraries[0],sim/"setup_environment.sh",
           Path(os.environ.get("HBM_TEST_BUILD",build/"eventlab")).resolve()/"integrations/simulated_gpu/gpu_hbm_cache_tests"]
    return {os.path.relpath(p,build):sha(p) for p in files}


def signatures(stage, versions):
    files=[HERE/f for f in ("quick.py","capacity.py","replay.sh","config/default.ini")]
    if stage=="workload":
        files.extend(HERE/f for f in ("workload.py","prepare_qwen.py","audit.py","archive.py","config/qwen.ini","../gpt2/prepare_replay.py"))
        files.extend((SHORT.parent/"capture").glob("four-*"))
        files.extend((SHORT.parent/"qwen/mapped").iterdir())
        files.extend(SHORT.parent/"qwen"/f for f in ("common.config","backend.ini"))
    else:
        files.extend(p for p in SHORT.rglob("*") if p.is_file())
    if stage=="timing":
        files.extend(HERE/f for f in ("timing.py","micro.py","../latency_validation/prepare_replay.py"))
        for group in ("default","no_compute"):
            files.extend((CAPTURES/group).glob("*/replay/*"))
    if stage=="quick":
        files.append(HERE/"test_capacity.py")
    flags={key:value for key,value in os.environ.items()
           if key.startswith(("HBF_SM_","HBF_BP_","HBF_ICNT_","HBF_DEPBAR_")) or key=="ORDINARY_BYTES"}
    if os.getenv("ALLOCATION_LOG"):
        flags["allocation_sha256"]=sha(Path(os.environ["ALLOCATION_LOG"]))
    return dict(runtime=versions,flags=flags,inputs={str(p.relative_to(ROOT)):sha(p) for p in files})


def verified(directory, signature):
    receipt=directory/"verified.json"
    if not receipt.exists():
        return False
    try:
        state=read(receipt)
        if state["status"]!="PASS" or state["signature"]!=signature or not state["outputs"]:
            return False
        return all((directory/file).is_file() and sha(directory/file)==digest
                   for file,digest in state["outputs"].items())
    except (OSError,KeyError,ValueError):
        return False


def stage_run(stage,build,output,versions):
    sig=signatures(stage,versions)
    base=output/stage/fingerprint(sig)
    base.mkdir(parents=True,exist_ok=True)
    for directory in sorted(base.glob("attempt-*")):
        if verified(directory,sig):
            print("verified reuse",directory,flush=True)
            return directory
    dest=base/("attempt-"+uuid.uuid4().hex)
    print("running",dest,flush=True)
    if stage=="workload":
        inputs=base/"inputs"
        if inputs.exists() and not (inputs/"selection.json").exists():
            inputs=base/("inputs-"+uuid.uuid4().hex)
        # The replay runner checks individual input hashes and completed outputs.
        jobs=base/"jobs"
        if os.getenv("HBM_WORKLOAD_ARCHIVE"):
            archive=Path(os.environ["HBM_WORKLOAD_ARCHIVE"]).resolve()
            inputs=Path(os.environ["HBM_QWEN_INPUTS"]).resolve()
            report=base/("import-"+uuid.uuid4().hex+".json")
            import_runs(build,inputs,archive,report)
        else:
            previous=set(jobs.glob("workload-*.json"))
            workload(build,inputs,jobs,"full")
            reports=set(jobs.glob("workload-*.json"))-previous
            check(len(reports)==1,"expected one workload report")
            report=reports.pop()
        audit(report,inputs,dest)
        result=read(dest/"audit.json")
        check(result["status"]=="PASS" and len(result["rows"])==38,"incomplete Qwen audit")
        atomic(dest/"workload.json",read(report))
        workload_charts(dest/"figures",result)
    else:
        if stage=="quick":
            subprocess.run([sys.executable,HERE/"test_capacity.py"],check=True)
        subprocess.run([sys.executable,HERE/(stage+".py"),build,dest],check=True)
        result=read(dest/(stage+".json"))
        check(result["status"]=="PASS",f"incomplete {stage} results")
        if stage=="timing":
            micro_charts(dest/"figures",result)
    check(sig==signatures(stage,runtime(build)), "runtime or replay inputs changed during run")
    outputs={str(p.relative_to(dest)):sha(p) for p in dest.rglob("*") if p.is_file()}
    if stage=="workload":
        for record in read(dest/"workload.json")["runs"].values():
            for key,digest in record["outputs"].items():
                outputs[os.path.relpath(Path(record["path"])/key,dest)]=digest
    atomic(dest/"verified.json",dict(status="PASS",signature=sig,outputs=outputs))
    return dest


def validate(stage,build,output):
    versions=runtime(build)
    stages={"quick":["quick"],"timing":["timing"],"workload":["quick","workload"],
            "all":["quick","timing","workload"]}[stage]
    job=output/("validation-"+uuid.uuid4().hex)
    job.mkdir()
    status={"status":"INCOMPLETE","requested":stage,"stages":{},"build":str(build),
            "utc":datetime.now(timezone.utc).isoformat(),"platform":platform.platform(),
            "revision":subprocess.check_output(["git","rev-parse","HEAD"],cwd=ROOT,text=True).strip(),
            "runtime":versions}
    print("validation record",job,flush=True)
    atomic(job/"status.json",status)
    try:
        if stage != "quick":
            pdf_backend()  # Check PDF support before starting long simulations.
        for key in stages:
            status["stages"][key]=str(stage_run(key,build,output,versions))
            atomic(job/"status.json",status)
        if stage=="all":
            from report import generate
            generate(job,**{k:Path(p) for k,p in status["stages"].items()})
        elif stage in ("timing", "workload"):
            # Reused stages may predate PDF support. Leave verified outputs intact.
            saved = Path(status["stages"][stage])
            if not list((saved/"figures").glob("*.pdf")):
                if stage == "timing":
                    micro_charts(job/"figures", read(saved/"timing.json"))
                else:
                    workload_charts(job/"figures", read(saved/"audit.json"))
        status["status"]="PASS"
    except BaseException as exc:
        status.update(status="FAIL",error=repr(exc))
        raise
    finally:
        atomic(job/"status.json",status)
        print(status["status"],job/"status.json",flush=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("stage",choices=["quick","timing","workload","all"])
    parser.add_argument("build",type=Path)
    parser.add_argument("output",type=Path)
    args=parser.parse_args()
    with (args.output/".validation.lock").open("a") as lock:
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        validate(args.stage,args.build.resolve(),args.output.resolve())
