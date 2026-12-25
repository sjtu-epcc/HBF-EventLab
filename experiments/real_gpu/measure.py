"""One child, one RSS high water mark. NVML sampling stays outside the child."""
import csv
import resource
import subprocess
import sys
import time

import pynvml as nv
from lab import save

nv.nvmlInit()
assert nv.nvmlDeviceGetCount() == 1
device = nv.nvmlDeviceGetHandleByIndex(0)
samples = []
start = time.perf_counter_ns()
child = subprocess.Popen(sys.argv[1:])
while child.poll() is None:
    for proc in nv.nvmlDeviceGetComputeRunningProcesses(device):
        if proc.pid == child.pid and proc.usedGpuMemory:
            samples.append((time.perf_counter_ns()-start,proc.usedGpuMemory))
    time.sleep(.002)
elapsed = time.perf_counter_ns()-start
if child.returncode:
    sys.exit(child.returncode)
with open('nvml.csv','x') as f:
    csv.writer(f).writerows(samples)
assert samples, 'no process GPU sample'
save('resources.json',dict(process_ns=elapsed,
     rss_kib=resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss,
     vram_bytes=max(b for _,b in samples), samples=len(samples)))
