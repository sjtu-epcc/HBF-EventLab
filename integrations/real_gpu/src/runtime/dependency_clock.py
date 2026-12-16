"""Opt-in timing contract for the single-CTA immutable-image reader."""
from hashlib import sha256
import json

# Stable on-disk identifier for existing recordings.
FIXED_DEPENDENCY_CLOCK="gpu_ra_immutable_t3_v1"
NAME=FIXED_DEPENDENCY_CLOCK
CONSUMER_PROGRESS_POLICY="T3"
COST_SHA="46c208f5987f9a54b0647e6cb69a42b25bf36f10dede8307853609640fff103c"
CALIBRATION="119075f7ef2544b1c579c4df7b95d03c9ced2797c6cf9838fb8b479a68441da1"

def frozen_clock(path,stage):
    raw=path.read_bytes()
    if sha256(raw).hexdigest()!=COST_SHA:
        raise ValueError("unregistered timing profile")
    cost=json.loads(raw)
    if stage not in (0,7,8) or cost["source"]!=CALIBRATION or cost["read_only_ps"]!=1:
        raise ValueError("unsupported consumer or calibration")
    steps={0:[],7:cost["m7_ps"],8:cost["m8_by_value_ps"]}[stage]
    return dict(clock_profile=NAME,cost_sha256=COST_SHA,flow="online",level=2,parents=4,skew=False,
                policy=CONSUMER_PROGRESS_POLICY,work=stage,window_ps=0,compute_ps=steps,hold="",record_selections=True,
                gpu_request_bytes=64,gpu_issue_width=4,gpu_max_outstanding=32)
