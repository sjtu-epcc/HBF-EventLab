"""Shared file identities and r1 inputs for the vLLM adapter."""
import hashlib
import json
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CAP = "vllm.embedding_f16_i64_serial_tile.v1"
REV = "fe8a4ea1ffedaf415f4da2f062534de366a451e6"
PROMPT = list(range(100,116))*2
WEIGHT = "model.embed_tokens.weight"
MODEL_SHA = "6e6001da2106d4757498752a021df6c2bdc332c650aae4bae6b0c004dcf14933"


def read(path):
    return json.loads(Path(path).read_bytes())


def write(path, value):
    path = Path(path)
    with path.open("x", encoding="utf-8") as target:
        json.dump(value,target,ensure_ascii=False,indent=2)
        target.write("\n")


def sha(path):
    with Path(path).open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()


def canonical(value):
    return hashlib.sha256(json.dumps(value,sort_keys=True,separators=(",",":"),ensure_ascii=False).encode()).hexdigest()


def public_fields(value):
    """The shared trace/plan identity encodes numbers as decimal strings."""
    if type(value) is int:
        return str(value)
    if isinstance(value,list):
        return [public_fields(item) for item in value]
    if isinstance(value,dict):
        return {k:public_fields(item) for k,item in value.items()}
    return value


def expect(condition, code):
    if not condition:
        raise ValueError(code)


def product(path):
    path=Path(path).absolute()
    return {"path":str(path),"sha256":sha(path),"bytes":str(path.stat().st_size)}


def environment():
    return read(os.environ["GPU_RA_VLLM_ENV"])


def paired_witness(path):
    result=read(Path(path)/"witness.json")
    for stage in result["phases"]:
        for name, item in stage["tensors"].items():
            f=Path(path)/item["file"]
            expect(sha(f)==item["sha256"] and f.stat().st_size==int(item["bytes"]),"WITNESS_ARTIFACT_MISMATCH_"+name)
    return result


def numerical_key(witness):
    return [{"tokens":x["inputs"],"sample":x["sample"],"tensors":{k:(v["sha256"],v["dtype"],v["shape"])
             for k,v in x["tensors"].items()}} for x in witness["phases"]]
