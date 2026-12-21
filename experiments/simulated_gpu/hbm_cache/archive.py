"""Import complete, authenticated local replay inputs/results without resubmission."""
from pathlib import Path
import json
import os
from quick import HERE, check, sha
from workload import DATA, EXPECTED, MODES, STAGES, verify, atomic


def import_runs(build, inputs, archive, dest):
    """Reparse originals. No resume of unverified or partially written attempts."""
    check(not os.getenv("ORDINARY_BYTES") and not os.getenv("ALLOCATION_LOG"),
          "explicit demand overrides require separate runs")
    for k,v in os.environ.items():
        if k.startswith(("HBF_SM_", "HBF_BP_", "HBF_ICNT_", "HBF_DEPBAR_")):
            check(v=="0","profile options differ from the reference run")
    records={}
    known={Path(name).name:digest for digest,name in
           (r.split(maxsplit=1) for r in (archive/"runtime.sha256").read_text().splitlines())}
    sim=build/"sim/gpu-simulator"
    libs=list(sim.glob("gpgpu-sim/lib/*/*/release/libcudart.so"))
    check(len(libs)==1 and sha(libs[0])==known["libcudart.so"] and
          sha(sim/"bin/release/accel-sim.out")==known["accel-sim.out"],"simulator identity mismatch")
    for number in EXPECTED.values():
        root=inputs/str(number)
        choice=json.loads((root/"selection.json").read_text())
        for stage in STAGES:
            count=int(stage) if stage!="full" else choice["ctas"]
            for mode in MODES:
                key=f"{number}-{stage}-{mode}"
                repeated=number==7979 and stage=="full" and mode!="native"
                src=root/("repeat" if repeated else stage)
                listing=src/"kernelslist.g"
                trace=src/listing.read_text().splitlines()[0]
                check(sha(trace)==choice[stage],"wrong CTA selection")
                check(listing.read_text().splitlines()==[trace.name]*(1+int(repeated)),"launch list")
                files=[listing,trace,src/"image-pages.txt",DATA/"common.config",DATA/"backend.ini",
                       HERE/"replay.sh",HERE/"capacity.py",HERE/"workload.py",sim/"bin/release/accel-sim.out"]
                if mode=="cache":
                    files.append(HERE/"config/qwen.ini")
                expected={p.name:sha(p) for p in files}
                expected["ordinary"]=None
                options=list((archive/key).glob("*/*/verified.json"))
                matches=[p for p in options if json.loads(p.read_text())["hashes"]==expected]
                check(len(matches)==1,f"need exactly one matching verified result for {key}")
                file=matches[0]
                r=json.loads(file.read_text())
                target=file.parent/"run"
                check(r["name"]==key and Path(r["path"]).resolve()==target.resolve(),"wrong replay identity")
                required={"run.log"}
                if mode!="native":
                    required.update(["eventlab.csv","backend.ini.effective.ini"])
                if mode=="cache":
                    required.update(["cache.csv","capacity.json"])
                    check(sha(target/"cache.ini")==expected["qwen.ini"],"wrong cache configuration")
                check(set(r["outputs"])==required,"missing outputs")
                check(verify(target,mode,count,1+int(repeated))==r["metrics"],"summary changed")
                records[key]=r
    atomic(dest,dict(status="PASS",runs=records,through="full",errors={},source=str(archive)))
