"""The unchanged SM89 compute-process gate from platform-da-source-001/gpu_region.py."""
import subprocess
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "src/runtime"))
from source_session import put


def gpu_free(path, own=False):
    import os
    def query(query):
        return subprocess.check_output(["nvidia-smi",query,"--format=csv,noheader,nounits"],text=True).strip()
    pids=[int(i) for i in query("--query-compute-apps=pid").splitlines() if i]
    util=int(query("--query-gpu=utilization.gpu"))
    foreign=set(pids)-({os.getpid()} if own else set())
    if foreign or (not pids and util>=50):
        put(path/"resource-deferred.json",{"compute_pids":pids,"gpu_util_percent":util})
        raise SystemExit(75)
