"""Dependency-driven single-CTA reader. The image is the selected tensor slice."""
import ctypes as C
import hashlib
import json
from math import prod
from pathlib import Path

# Stable on-disk identifier for existing recordings.
WINDOW_DEPENDENCY_CLOCK="gpu_ra_immutable_t3_v2"
PROFILE=WINDOW_DEPENDENCY_CLOCK
LINEAR,LEGACY,STRIDE,RANDOM,HOT,SHARED,CHAIN=range(7)

class LayoutReader:
    def __init__(self,lib):
        self.lib=C.CDLL(str(Path(lib).resolve()))
        self.read=self.lib.ra_layout_read
        self.read.argtypes=(C.c_char_p,C.c_size_t,C.c_char_p)
        self.read.restype=C.c_char_p
    def run(self,image,cfg):
        s=cfg["selection"]
        item={"uint8":1,"float16":2,"bfloat16":2,"float32":4}.get(s["dtype"])
        if (not item or not s["shape"] or any(type(n)!=int or n<=0 for n in s["shape"])
            or item*prod(s["shape"])!=s["tensor_bytes"] or s["offset"]%item or s["length"]%item):
            raise ValueError("tensor description")
        if (s["offset"]<0 or s["length"]!=len(image) or s["offset"]+s["length"]>s["tensor_bytes"]
            or s["sha256"]!=hashlib.sha256(image).hexdigest()):
            raise ValueError("selection identity")
        raw=self.read(image,len(image),json.dumps(cfg).encode())
        result=json.loads(raw)
        if "error" in result:raise ValueError(result["error"])
        return raw,result
