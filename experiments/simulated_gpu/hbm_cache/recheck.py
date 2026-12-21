"""Revalidate a completed replay whose stdout counters were split by stderr.

Use only for the specific parsing failure after monitor() observed a zero exit.
Never edit raw logs or the failed aggregate report.
"""
import json
import re
from pathlib import Path
import sys

from audit import metrics
from quick import HERE, check, sha
from workload import DATA, verify


def recheck(report, attempt):
    failed=json.loads(report.read_text())
    key=attempt.parents[1].name
    check(failed["errors"].get(key)=="KeyError('replies')","not a replay with a missing replies field")
    check(not (attempt/"verified.json").exists(),"attempt already verified")
    record=json.loads((attempt/"command.json").read_text())
    cmd=record["command"]
    src=Path(cmd[4]).parent
    target=attempt/"run"
    check(Path(cmd[-1]).resolve()==target.resolve(),"wrong output directory")
    check(re.search(r"^HBM_CACHE [^\n]*EVENTLAB_HISTORY_RETIRED requests=\d+ cumulative_completed=\d+\n[^\n]*replies=",
                    (target/"run.log").read_text(),re.M),
          "unexpected diagnostic, inspect the log")
    choice=json.loads((src.parent/"selection.json").read_text())
    check(key==f"{choice['id']}-full-cache" and src.name=="full","expected a full cache launch")
    expected=record["hashes"]
    listing=src/"kernelslist.g"
    files=[listing,src/listing.read_text().strip(),src/"image-pages.txt",DATA/"common.config",
           DATA/"backend.ini",HERE/"replay.sh",HERE/"capacity.py",HERE/"workload.py",
           Path(cmd[2])/"gpu-simulator/bin/release/accel-sim.out",Path(cmd[7])]
    check(expected=={**{p.name:sha(p) for p in files},"ordinary":None},"inputs changed")
    check(sha(target/"cache.ini")==expected["qwen.ini"],"cache setting mismatch")
    stats=verify(target,"cache",choice["ctas"],1)
    reference=failed["runs"][key.replace("cache","bypass")]["metrics"]
    check(stats["instructions"]==reference["instructions"] and
          stats["EVENTLAB_GPU"][0]["returned"]==reference["EVENTLAB_GPU"][0]["returned"],"baseline mismatch")
    outputs={p:sha(target/p) for p in ("run.log","eventlab.csv","backend.ini.effective.ini","cache.csv","capacity.json")}
    # The driver did not serialize wall duration after its parsing exception.
    # Preserve the measured lower bound instead of fabricating an exact time.
    seconds=json.loads((attempt/"monitor.jsonl").read_text().splitlines()[-1])["elapsed_s"]
    result=dict(name=key,hashes=expected,wall_seconds=None,wall_lower_bound_s=seconds,metrics=stats,
                path=str(target.resolve()),outputs=outputs,rechecked_from=str(report.resolve()))
    print(metrics(result,choice["weight_bytes"]),flush=True)
    with (attempt/"verified.json").open("x") as f:
        json.dump(result,f,indent=2)


if __name__=="__main__":
    recheck(*map(Path,sys.argv[1:]))
