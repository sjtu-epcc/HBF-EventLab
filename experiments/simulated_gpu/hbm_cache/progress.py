"""Read-only Qwen progress and rough ETA. No samples count as verification."""
import argparse
import json
from pathlib import Path
import time

from prepare_qwen import EXPECTED


def sample(file):
    """Bound the scan to the bytes present on opening, even for a growing trace."""
    if not file.exists():
        return 0
    with file.open("rb") as f:
        left=file.stat().st_size
        count=0
        while left:
            data=f.read(min(1<<20,left))
            if not data:
                break
            left-=len(data)
            count+=data.count(b"RETURNED,")
        return count


def inspect(inputs, root):
    print("Kernel  CTA   Mode    State                 Returned   Elapsed (h)  ETA (h)")
    for kernel in sorted(EXPECTED.values()):
        info=json.loads((inputs/str(kernel)/"selection.json").read_text())
        for mode in ("native","bypass","cache"):
            key=f"{kernel}-full-{mode}"
            attempts=list((root/key).glob("*/*/command.json"))
            if not attempts:
                continue
            attempt=max(attempts,key=lambda p:p.stat().st_mtime_ns).parent
            done=attempt/"verified.json"
            monitor=attempt/"monitor.jsonl"
            if done.exists():
                result=json.loads(done.read_text())
                n=result["metrics"].get("EVENTLAB_GPU",[{}])[-1].get("returned",0)
                elapsed=result["wall_seconds"] or result["wall_lower_bound_s"]
                state="rechecked" if "rechecked_from" in result else "verified"
                estimate="-"
            else:
                items=monitor.read_text().splitlines() if monitor.exists() else []
                if items and not items[-1].endswith("}"):
                    items.pop()
                elapsed=json.loads(items[-1])["elapsed_s"] if items else 0
                state="recent sample" if items and time.time()-monitor.stat().st_mtime<60 else "check process"
                n=sample(attempt/"run/eventlab.csv")
                total=info["weight_bytes"]//32*(2 if kernel==7979 else 1)
                estimate=f"{elapsed/3600*(total/n-1):.2f}" if 0<n<total else "-"
            print(f"{kernel:>6} {info['ctas']:>4}   {mode:<7} {state:<17} {n:>10,} {elapsed/3600:>13.2f} {estimate:>8}")
    print("ETA assumes one read per weight sector per launch and constant throughput. "
          "A recent sample is not proof of liveness or completion.")


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("inputs",type=Path)
    parser.add_argument("jobs",type=Path)
    opt=parser.parse_args()
    inspect(opt.inputs,opt.jobs)
