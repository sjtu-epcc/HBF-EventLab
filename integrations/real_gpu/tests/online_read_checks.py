"""Exercise example commands, invalid configurations and the public live C API."""
import argparse
import ctypes as C
import json
from pathlib import Path
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[1]
sys.path[:0]=[str(ROOT/"src/runtime"),str(ROOT/"scripts")]
from online_guard import gpu_free
from source_session import resolved_config
from online_read import read_jobs

p=argparse.ArgumentParser()
p.add_argument("--build",type=Path,required=True)
p.add_argument("--out",type=Path,required=True)
a=p.parse_args()
if not __debug__:
    p.error("assertions must be enabled")
out=a.out.resolve()
a.build=a.build.resolve()
out.mkdir()
lib=a.build/"libgpu-ra-source.so"
results={}
def call(*args):
    return subprocess.check_output([sys.executable,"-B",*args],text=True,cwd=ROOT)
def check(name,ok):
    if not ok:
        raise RuntimeError(name)
    results[name]=True
    print("passed",name,flush=True)
def reject(name,fn):
    try:
        fn()
    except ValueError as e:
        results[name]=str(e)
        print("rejected",name,str(e),flush=True)
    else:
        raise RuntimeError("unexpected acceptance "+name)
def load(f):
    return json.loads(f.read_bytes())

gpu_free(out)
for name in ("resident","delivery","interleave"):
    plan=json.loads(call("scripts/online_read.py","plan","--jobs","examples/online-read/"+name+".json",
                         "--library",lib))
    check("plan-"+name,len(plan["jobs"])=={"resident":1,"delivery":3,"interleave":2}[name])
    if name=="interleave":
        check("override",[j["interleave_bytes"] for j in plan["jobs"]]==[4096,131072])

reference=None
for label in ("timing-only","ram_store","ssd_store"):
    d=out/label
    data=json.loads(call("examples/model-selected/run.py","--data-mode",label,"--library",lib,"--out",d))
    call("src/runtime/source_replay.py","verify","--record",d/"record.json","--library",lib,
         "--image",d/"image.bin","--out",out/("verify-"+label))
    counts=load(d/"stats.json")["data"]
    resident=label=="timing-only"
    check("example-"+label,data["parent_reads"]==5 and data["target_elapsed_ps"]>0 and
          data["data_mode"]==label.replace("-","_") and
          (counts["external_read_bytes"]==0)==resident and (counts["preload_store_bytes"]==0)==resident)
    sequence=load(d/"record.json")["logical"]
    if reference is None:
        reference=sequence
    check("replay-"+label,reference==sequence)

cfg=load(out/"timing-only/session.json")
reject("mutable-resident",lambda:resolved_config(lib,dict(cfg,workload=dict(cfg["workload"],semantics="versioned_region_v1"))))
reject("bad-mode",lambda:resolved_config(lib,dict(cfg,data_mode="timng_only")))
reject("without-observer",lambda:resolved_config(lib,dict(cfg,data_mode="ram_store",observe_sources=False)))
reject("limit-conflict",lambda:resolved_config(lib,dict(cfg,issue_limit=cfg["gpu_max_outstanding"]+1)))
job=load(ROOT/"examples/online-read/resident.json")["jobs"][0]
for key, value in {
    "job-mode":{"jobs":[dict(job,mode="native")]},
    "job-name":{"jobs":[job,job]},
    "unknown":{"jobs":[dict(job,scheduler="random")]},
    "duplicate-control":{"jobs":[dict(job,overrides={"gpu_max_outstanding":10})],"controller":{"gpu_max_outstanding":20}},
    "bad-stripe":{"jobs":[dict(job,overrides={"address.interleave_bytes":123})]},
    "boolean-limit":{"jobs":[dict(job,overrides={"gpu_mshrs":True})]},
    "unknown-profile":{"jobs":[dict(job,**{"from":"missing"})]},
}.items():
    f=out/(key+".json")
    f.write_text(json.dumps(value))
    reject(key,lambda:read_jobs(f))

# The normal ABI has to consume the registered allocation, even without llama.cpp.
image=(out/"timing-only/image.bin").read_bytes()
n=len(image)
h=C.CDLL(str(a.build/"libgpu-ra-concurrent.so"))
P=C.c_void_p
def signature(lib, name, argtypes, restype):
    fn=getattr(lib,name)
    fn.argtypes=argtypes
    fn.restype=restype
    return fn
opening=signature(h,"ra_live_open",[C.c_char_p,C.c_size_t,C.c_char_p],P)
reading=signature(h,"ra_live_read",[P,P],C.c_char_p)
closing=signature(h,"ra_live_close",[P],None)
def bind(c):
    return opening(image,n,json.dumps(c).encode())
for name,invalid in {
    "mixed-store":dict(cfg,store_path=str(out/"unexpected")),
    "wrong-object-size":dict(cfg,workload=dict(cfg["workload"],bytes=n-1)),
    "wrong-semantics":dict(cfg,workload=dict(cfg["workload"],semantics="versioned_region_v1")),
    "missing-name":dict(cfg,workload=dict(cfg["workload"],object=""))
}.items():
    ctx=bind(invalid)
    if ctx:
        closing(ctx)
        raise RuntimeError("unexpected live binding")
    results[name]=reading(None,None).decode()
    print("rejected",name,results[name],flush=True)

gpu_free(out)
cuda=C.CDLL("libcudart.so")
malloc=signature(cuda,"cudaMalloc",[C.POINTER(P),C.c_size_t],C.c_int)
copy=signature(cuda,"cudaMemcpy",[P,P,C.c_size_t,C.c_int],C.c_int)
free=signature(cuda,"cudaFree",[P],C.c_int)
first=P()
second=P()
def upload(dest,data):
    assert copy(dest,C.c_char_p(data),n,1)==0
def consume(ctx,dest):
    return json.loads(reading(ctx,dest))
def open_checked():
    ctx=bind(cfg)
    if not ctx:
        raise RuntimeError(reading(None,None).decode())
    return ctx
assert malloc(C.byref(first),n)==0 and malloc(C.byref(second),n)==0
try:
    upload(first,image)
    upload(second,image)
    ctx=open_checked()
    try:
        s=consume(ctx,first)
        check("resident-live",s.get("resident") and s["h2d"]==s["data"]["external_read_bytes"]==0 and
              s["count"]==n//1024 and s["issued"]>0 and s["failed"]==0 and s["time_ps"]>0)
        check("changed-binding","resident allocation changed" in consume(ctx,second).get("error",""))
        check("failed-session","failed previously" in consume(ctx,first).get("error",""))
    finally:
        closing(ctx)
    upload(first,bytes(n))
    ctx=open_checked()
    try:
        check("wrong-image","GPU output differs" in consume(ctx,first).get("error",""))
        data=C.create_string_buffer(n)
        assert copy(data,first,n,2)==0
        check("no-fallback",data.raw==bytes(n))
    finally:
        closing(ctx)
finally:
    free(second)
    free(first)
gpu_free(out,own=True)
(out/"checks.json").write_text(json.dumps(results,indent=2)+"\n")
print("Checks completed",len(results))
