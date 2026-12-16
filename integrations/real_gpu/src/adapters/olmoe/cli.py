"""Public vLLM commands for the pinned OLMoE W2 subrange."""
import argparse
import json
import os
from pathlib import Path
import sys
import time

sys.path.insert(0,str(Path(__file__).resolve().parents[3]))
from src.adapters.vllm.bridge import Bridge
from src.adapters.vllm.common import PROMPT,canonical,expect,numerical_key,paired_witness,product,public_fields,read,sha,write
from src.adapters.vllm.engine import configure_worker
from src.adapters.olmoe.range import CAP,REV
from src.adapters.olmoe.session import module_ids,plan_for

def build_plan(a,case,env):
    audit=Path(a.audit or a.native_audit)
    worker=read(audit/"worker-0.json");w=paired_witness(audit/"request-0");bridge=Bridge(env)
    identity=worker["identity"]
    expect(worker["reference"]=="native-partitioned" and identity["case"]==canonical(case) and
           identity["env"]==sha(os.environ["GPU_RA_MOE_ENV"]) and int(case["selection"]["expert_id"])==int(worker["binding"]["range"]["expert"]),
           "NATIVE_AUDIT_IDENTITY_MISMATCH")
    expect(w["phases"][0]["inputs"]==PROMPT and w["phases"][1]["inputs"]==[w["phases"][0]["sample"]],"NATIVE_ROUTE_MISMATCH")
    plan=plan_for(bridge,identity,worker["binding"],w["phases"])
    plan.update(case=case,case_hash=canonical(case),native_reference=str((audit/"request-0").resolve()),
                audit_sha256=sha(audit/"worker-0.json"),native_modules=module_ids(w["phases"]))
    if a.compute_table:
        path=Path(a.compute_table).resolve()
        out=read(path)
        bridge.offline("check_profile",identity=identity,input=str(path))
        expect([r["boundary"] for r in out["rows"]]==plan["boundaries"],"PROFILE_BOUNDARY_MISMATCH")
        expect(a.exclusion_proof is not None,"NATIVE_EXCLUSION_PROOF_REQUIRED")
        proof=read(a.exclusion_proof)
        expect(proof["status"]=="passed" and len(proof["phases"])==len(w["phases"]),"NATIVE_EXCLUSION_PHASE_MISMATCH")
        source_hash=env["moe_hooks"]["model_executor/layers/fused_moe/fused_moe.py"]["sha256"]
        for phase,evidence in zip(w["phases"],proof["phases"]):
            expect((phase["epoch"],phase["dispatch"]["expert"],phase["q"])==(evidence["epoch"],evidence["expert"],evidence["q"]),
                   "NATIVE_EXCLUSION_ROUTE_MISMATCH")
            for name in ("body","head"):
                module=phase["dispatch"]["modules"][name]
                check=evidence["modules"][name]
                expect(check["ptx_sha256"]==module["products"]["ptx"] and check["cubin"]==module["products"]["cubin"] and
                       check["source_sha256"]==source_hash and check["loaded_function"]==module["cuda_function"] and
                       check["masked_expert_b_loads"]==0,"NATIVE_EXCLUSION_MODULE_MISMATCH")
        plan["exclusion_proof"]=product(Path(a.exclusion_proof).resolve())
        plan.update(status="READY",profile_file=str(path),profile_sha256=sha(path))
    write(a.output/"plan.json",plan)
    return {"status":plan["status"],"budget":plan["budget"]}

def run(a,case,plan,env):
    configure_worker()
    from vllm import LLM,SamplingParams
    expect(case["model"]["revision"]==env["model_revision"]==REV and list(map(int,case["request"]["prompt_token_ids"]))==PROMPT,
           "WORKLOAD_IDENTITY_MISMATCH")
    kind={"inventory":"inventory","native-audit":a.reference,"calibrate":"calibrate","run-plan":"ptx"}[a.command]
    if kind in ("calibrate","ptx"):
        expect(plan["case_hash"]==canonical(case) and plan["identity"]["env"]==sha(os.environ["GPU_RA_MOE_ENV"]),"PLAN_IDENTITY_MISMATCH")
    if kind=="ptx":
        path=Path(a.compute_table or plan["profile_file"]).resolve()
        expect(plan["status"]=="READY" and sha(path)==plan["profile_sha256"],"PROFILE_IDENTITY_MISMATCH")
        plan=dict(plan,profile_file=str(path))
    job={"kind":kind,"case":case,"plan":plan,"hold":a.host_hold_ns,"output":str(a.output)}
    write(a.output/"worker-job.json",job);os.environ["GPU_RA_MOE_JOB"]=str(a.output/"worker-job.json")
    start=time.monotonic_ns()
    llm=LLM(model=env["model_dir"],tokenizer=env["model_dir"],model_impl="vllm",dtype="float16",
        tensor_parallel_size=1,pipeline_parallel_size=1,enable_expert_parallel=False,enforce_eager=True,compilation_config={"level":0},
        enable_prefix_caching=False,enable_chunked_prefill=False,async_scheduling=False,max_num_seqs=1,max_num_batched_tokens=64,
        max_model_len=64,kv_cache_memory_bytes=536870912,kv_cache_dtype="auto",block_size=16,enable_lora=False,
        cpu_offload_gb=0,trust_remote_code=False,generation_config="vllm",seed=0,disable_log_stats=True,
        distributed_executor_backend="uni",worker_cls="src.adapters.olmoe.worker.Worker")
    init=time.monotonic_ns()-start
    expect((a.output/"worker-binding.json").is_file(),"WORKER_BINDING_MISSING")
    if kind=="inventory":return {"status":"passed","load_ns":str(init)}
    sampling=SamplingParams(temperature=0.0,max_tokens=2,min_tokens=2,ignore_eos=True,seed=0,detokenize=False)
    count=4 if kind=="calibrate" else 1
    times=[];keys=[];samples=[]
    for i in range(count):
        start=time.monotonic_ns()
        generated=llm.generate([{"prompt_token_ids":PROMPT}],sampling,use_tqdm=False)
        times.append(str(time.monotonic_ns()-start))
        w=paired_witness(a.output/f"request-{i}");worker=read(a.output/f"worker-{i}.json")
        tokens=[p["sample"] for p in w["phases"]]
        expect(generated[0].prompt_token_ids==PROMPT and list(generated[0].outputs[0].token_ids)==tokens and
               w["phases"][1]["inputs"]==tokens[:1],"SCHEDULER_OUTPUT_MISMATCH")
        key=numerical_key(w);keys.append(canonical(key))
        if plan:
            expect(worker["identity"]==plan["identity"] and module_ids(w["phases"])==plan["native_modules"] and
                   [list(map(str,p["q"])) for p in w["phases"]]==[p["q"] for p in plan["tile_plan"]],"MODULE_OR_ROUTE_IDENTITY_MISMATCH")
            expect(key==numerical_key(paired_witness(plan["native_reference"])),"MATCHED_NATIVE_WITNESS_MISMATCH")
        if kind=="calibrate":
            d=worker["device"];samples.append({"collector_enabled":d["collector_enabled"],"rows":d["rows"],"witness":keys[-1]})
    if kind=="calibrate":
        Bridge(env).offline("profile",identity=plan["identity"],output=str(a.output/"profile.json"),warmup=samples[0],samples=samples[1:])
    result={"status":"passed","reference":kind,"request_count":count,"load_ns":str(init),"request_wall_ns":times,"tokens":tokens,"witnesses":keys}
    write(a.output/"engine-result.json",result)
    return result

def main():
    p=argparse.ArgumentParser()
    p.add_argument("command",choices=("inventory","native-audit","plan","calibrate","run-plan"))
    p.add_argument("--framework",choices=["vllm"],default="vllm")
    for flag in ("case","plan","audit","native-audit","compute-table","exclusion-proof"):p.add_argument("--"+flag)
    p.add_argument("--reference",choices=("stock","native-partitioned"),default="stock")
    p.add_argument("--mode",choices=["record"],default="record");p.add_argument("--host-hold-ns",type=int,choices=(0,20000000),default=0)
    p.add_argument("--output",type=Path,required=True);a=p.parse_args();a.output=a.output.resolve()
    plan=read(a.plan) if a.plan else {}
    case=public_fields(read(a.case)) if a.case else plan["case"]
    expect(case["framework"]=="vllm" and case["capability"]==CAP,"FRAMEWORK_MISMATCH")
    env=read(os.environ["GPU_RA_MOE_ENV"]);a.output.mkdir(parents=True,exist_ok=False)
    print(json.dumps(build_plan(a,case,env) if a.command=="plan" else run(a,case,plan,env)))

if __name__=="__main__":main()
