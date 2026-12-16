"""Launch the real offline V1 engine for the registered two-step request."""
import json
import os
from pathlib import Path
import time

from .bridge import Bridge
from .common import CAP,PROMPT,ROOT,canonical,expect,numerical_key,paired_witness,read,sha,write


def configure_worker():
    os.environ.update(NVIDIA_TF32_OVERRIDE="0",VLLM_USE_V1="1",VLLM_ENABLE_V1_MULTIPROCESSING="0",
                      VLLM_ATTENTION_BACKEND="FLASH_ATTN",VLLM_NO_USAGE_STATS="1",VLLM_DO_NOT_TRACK="1",
                      HF_HUB_OFFLINE="1",TRANSFORMERS_OFFLINE="1",TOKENIZERS_PARALLELISM="false",
                      PYTHONDONTWRITEBYTECODE="1",PYTHONNOUSERSITE="1")
    os.environ["PYTHONPATH"]=os.pathsep.join(filter(None,[str(ROOT),os.environ.get("PYTHONPATH","")]))
    if os.name=="nt":
        os.environ.update(CUBLAS_WORKSPACE_CONFIG=":4096:8", VLLM_USE_V2_MODEL_RUNNER="0", VLLM_HOST_IP="127.0.0.1",
                          VLLM_USE_FLASHINFER_SAMPLER="0", USE_LIBUV="0")


def execute(args,case,plan,env):
    configure_worker()
    from vllm import LLM,SamplingParams
    params=case["parameters"]
    expect(list(map(int,params["prompt_token_ids"]))==PROMPT and params["revision"]==env["model_revision"] and
           params["attention_backend"]=="FLASH_ATTN" and params["vllm_version"]==env["packages"]["vllm"],"CONFIGURATION_MISMATCH")
    kind={"inventory":"inventory","native-audit":args.reference,"calibrate":"calibrate","run-plan":"ptx"}[args.command]
    if kind in ("ptx","calibrate"):
        expect(plan.get("framework")=="vllm" and plan["case_hash"]==canonical(case) and plan["identity"]["env"]==sha(os.environ["GPU_RA_VLLM_ENV"]),
               "PLAN_IDENTITY_MISMATCH")
    if kind=="ptx":
        profile=args.compute_table or plan["profile_file"]
        expect(plan["status"]=="READY" and sha(profile)==plan["profile_sha256"],"PROFILE_IDENTITY_MISMATCH")
        plan=dict(plan,profile_file=str(Path(profile).resolve()))
    job={"kind":kind,"case_hash":canonical(case),"output":str(args.output),"plan":plan,"hold":args.host_hold_ns,
         "id":args.output.parent.name+"-"+args.output.name}
    write(args.output/"worker-job.json",job)
    os.environ["GPU_RA_VLLM_JOB"]=str(args.output/"worker-job.json")
    start=time.monotonic()
    attention_opts={"attention_config":{"backend":"FLASH_ATTN","flash_attn_version":2},
                    "gpu_memory_utilization":0.75} if os.name=="nt" else {}
    llm=LLM(model=env["model_dir"],tokenizer=env["model_dir"],model_impl="vllm",dtype="float16",**attention_opts,
            tensor_parallel_size=1,pipeline_parallel_size=1,enforce_eager=True,enable_prefix_caching=False,
            enable_chunked_prefill=False,async_scheduling=False,max_num_seqs=1,max_num_batched_tokens=64,max_model_len=64,
            kv_cache_memory_bytes=64*1024*1024,kv_cache_dtype="auto",block_size=16,enable_lora=False,
            cpu_offload_gb=0,trust_remote_code=False,generation_config="vllm",seed=0,disable_log_stats=True,
            distributed_executor_backend="uni",worker_cls="src.adapters.vllm.worker.Worker")
    initialized=time.monotonic()-start
    expect((args.output/"worker-binding.json").is_file(),"WORKER_BINDING_MISSING")
    if kind=="inventory":return {"status":"passed","load_s":initialized,"inventory":str(args.output/"inventory.json")}
    sampling=SamplingParams(temperature=0.0,max_tokens=2,min_tokens=2,ignore_eos=True,detokenize=False)
    request_count=4 if kind=="calibrate" else 1
    elapsed=[];witnesses=[];workers=[]
    for i in range(request_count):
        begin=time.monotonic()
        generated=llm.generate([{"prompt_token_ids":PROMPT}],sampling,use_tqdm=False)
        elapsed.append(time.monotonic()-begin)
        witness=paired_witness(args.output/f"request-{i}")
        worker=read(args.output/f"worker-{i}.json")
        expect(generated[0].prompt_token_ids==PROMPT and list(generated[0].outputs[0].token_ids)==[p["sample"] for p in witness["phases"]] and
               witness["phases"][1]["inputs"]==[witness["phases"][0]["sample"]],"SCHEDULER_OUTPUT_MISMATCH")
        if plan:expect(worker["identity"]==plan["identity"],"WORKER_PROFILE_IDENTITY_MISMATCH")
        witnesses.append(witness);workers.append(worker)
    if kind=="calibrate":
        native=numerical_key(paired_witness(plan["native_reference"]))
        samples=[]
        for w,a in zip(witnesses,workers):
            key=numerical_key(w)
            expect(key==native,"NATIVE_BASELINE_UNSTABLE")
            samples.append({"collector_enabled":a["device"]["collector_enabled"],"rows":a["device"]["rows"],"witness":canonical(key)})
        Bridge(env).offline("profile",identity=plan["identity"],output=str(args.output/"profile.json"),warmup=samples[0],samples=samples[1:])
    elif kind=="ptx":
        expect(numerical_key(witnesses[0])==numerical_key(paired_witness(plan["native_reference"])),"CONTROLLED_NUMERIC_MISMATCH")
    result={"status":"passed","reference":kind,"request_count":request_count,"load_s":initialized,"request_wall_s":elapsed,
            "sampling":{"temperature":0,"max_tokens":2,"min_tokens":2,"ignore_eos":True},
            "tokens":[p["sample"] for p in witnesses[-1]["phases"]]}
    write(args.output/"engine-result.json",result)
    return result
