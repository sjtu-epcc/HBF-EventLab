"""GPU_RA entry points for the pinned vLLM worker."""
import argparse
import os
from pathlib import Path
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[3]))
from src.adapters.vllm.common import CAP,PROMPT,ROOT,canonical,environment,expect,paired_witness,public_fields,read,sha,write
from src.adapters.vllm.bridge import Bridge,make_plan


def build_plan(args,case,env):
    audit=Path(args.audit or args.native_audit)
    ref=read(audit/"worker-0.json")
    witness=paired_witness(audit/"request-0")
    expect(ref["reference"]=="native-tiled" and witness["phases"][0]["inputs"]==PROMPT,"MISMATCHED_NATIVE_AUDIT")
    identity=ref["identity"]
    expect(identity["case"]==canonical(case) and identity["env"]==sha(os.environ["GPU_RA_VLLM_ENV"]),"PLAN_IDENTITY_MISMATCH")
    media={k:str(v) for k,v in read(ROOT/"configs/platform-v1/ptx.json").items()}
    seq=[x["inputs"] for x in witness["phases"]]
    plan=make_plan(Bridge(env),identity,ref["binding"],seq,media,True)
    plan.update(case=case,case_hash=canonical(case),audit_sha256=sha(audit/"worker-0.json"),
                native_reference=str(audit/"request-0"),required_consumers=["1/embedding","2/embedding"])
    if args.compute_table:
        profile=read(args.compute_table)
        Bridge(env).offline("check_profile",identity=identity,input=str(Path(args.compute_table).resolve()))
        expect(profile["identity"]==identity and [r["boundary"] for r in profile["rows"]]==plan["boundaries"],"PROFILE_IDENTITY_MISMATCH")
        plan.update(status="READY",profile_sha256=sha(args.compute_table),profile_file=str(Path(args.compute_table).resolve()))
    write(args.output/"plan.json",plan)
    return {"status":plan["status"],"tiles":sum(len(p["tiles"]) for p in plan["tile_plan"])}


def main():
    import json
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command",choices=("inventory","native-audit","plan","calibrate","run-plan"))
    parser.add_argument("--framework",choices=["vllm"],default="vllm")
    for option in ("case","plan","audit","native-audit","compute-table"):
        parser.add_argument("--"+option)
    parser.add_argument("--reference",choices=("stock","native-tiled"),default="stock")
    parser.add_argument("--mode",choices=("record",),default="record")
    parser.add_argument("--host-hold-ns",type=int,choices=(0,20000000),default=0)
    parser.add_argument("--output",required=True,type=Path)
    args=parser.parse_args()
    args.output=args.output.resolve()
    plan=read(args.plan) if args.plan else {}
    case=public_fields(read(args.case)) if args.case else plan["case"]
    expect(case["framework"]=="vllm" and case["capability"]==CAP,"FRAMEWORK_MISMATCH")
    args.output.mkdir(parents=True,exist_ok=False)
    env=environment()
    if args.command=="plan":
        result=build_plan(args,case,env)
    else:
        from src.adapters.vllm.engine import execute
        result=execute(args,case,plan,env)
    print(json.dumps(result))
    return 0


if __name__=="__main__":
    sys.exit(main())
