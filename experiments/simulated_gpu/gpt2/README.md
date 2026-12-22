# GPT-2 simulated GPU replay

The reference uses GPT-2 124M in FP32, batch 1, an 8-token WikiText-2 prompt and four generated tokens. Accesses to the remapped weights use HBF; activations and KV stay in the simulated GPU memory. The [archived report, input hashes and full configuration](https://github.com/geek-xiaoshuaiji/HBF-EventLab/tree/108d36bceb7187d071e0b428e2d2aaf157fde2bc/results/gpt2-unified-20261109) identify the original run. `reference/per-token.csv` contains its token timings. Model weights, the dataset and full instruction traces are external inputs.

### Inputs

A prepared replay consists of `kernelslist.g`, the trace files it names, `manifest.json` and `image-pages.txt`. To generate these, use `capture_gpt2.py --model MODEL --dataset PARQUET --output DIR` for the native reference; repeat with `--capture --output metadata` in a fresh capture directory under the NVBit tracer (`ACTIVE_FROM_START=0`, `TOOL_COMPRESS=1`). The reference uses the supplied `embedding_cuda.cu` compiled as a shared library and passed via `--embedding-lib` for both executions. Postprocess the captured kernel list using the pinned Accel-Sim NVBit trace postprocessor and place its grouped kernel list and traces in `CAPTURE/traces/`. Run `python3 prepare_replay.py --capture CAPTURE --output REPLAY` to remap weights and write the symbolic initialization image.

### Replay and compare

Build the [simulated GPU adapter](../../../integrations/simulated_gpu/README.md) and source the external simulator's Release environment in the replay shell. The launcher expects a fresh output directory. The launcher defaults to R2, 2048 MSHRs and the supplied GPU configuration (4096 sector slots in the bundled configuration). To reproduce the archived short run, pin its original profile as below.

```sh
exp="$PWD/experiments/simulated_gpu/gpt2"
bin="$SIM_ROOT/gpu-simulator/bin/release/accel-sim.out"
HBF_EVENTLAB_GPU_MSHRS=512 RUN_TIMEOUT=7200 bash "$exp/run_replay.sh" "$bin" "$exp/config/gpgpusim.config" \
  "$SHORT_REPLAY/kernelslist.g" "$REPLAY/image-pages.txt" "$OUT/short" "$exp/config/gpt2-eventlab-device.ini"
python3 "$exp/audit_trace.py" "$OUT/short/eventlab.csv"
```

For the published first-two-kernel smoke case, use those two entries from the prepared GPT-2 trace with their referenced files and the **full original image**. Verify two completed kernel UIDs, 768 admitted/completed/returned requests, zero failed/owned and a drained device. Compare cumulative GPU cycles at both boundaries against a run of the same short input on the archived executable. A backend-only test exercises the controller but cannot establish cycle equivalence for the GPU front end.

For the complete case, supply the full kernel list and a suitable timeout (the reference simulation took about 17 hours). The plain lifecycle CSV can be large. The collector accepts either `eventlab.csv` or `eventlab.csv.gz` in the run directory.

```sh
python3 "$exp/collect_metrics.py" --capture "$CAPTURE" --reference "$NATIVE" \
  --replay "$REPLAY" --run "$OUT/full" --output "$OUT/full/summary.json"
```

The reference completed 1,480 kernels in 305,960,191 GPU cycles. Compare per-token cycles and IDs with the archived CSV. The launcher records the input INI, GPU config, MSHR limit, bandwidth override and input hashes. The bridge writes the effective backend INI. The reference uses 512 in-flight 64-byte read keys and overrides GPU channel bandwidth to 188 GB/s to match the device INI.

### Read scheduling observations

Set `HBF_EVENTLAB_READ_OBSERVATIONS` to a fresh absolute output path when launching a short replay. Leave it unset for normal runs. Summarize a completed trace with:

```sh
python3 experiments/simulated_gpu/gpt2/analyze_reads.py "$HBF_EVENTLAB_READ_OBSERVATIONS"
```

Each whitespace-delimited row begins with its event type. The `mapping` rows associate GPU request IDs with backend Global IDs and aligned byte addresses. The merge flag identifies additional waiters on the same in-flight read. The `link` rows connect Global IDs to command attempts. Use `command` for handoff and its hint, `accepted` for formal acceptance, and `enter`, `release` and `service` for the window and cache/sense paths. Device timestamps are simulated picoseconds. A release row includes the reason, batch size and all attempt IDs.

Each `sense-selected` row closes the immediately preceding group of `sense-candidate` rows. Rows identify the attempt and physical channel, die, bank, block and page. A `prior-sense` row records one blocked check, so repeated checks can refer to the same request.

For sequential kernels, `sm` rows contain cumulative GPU cycle, resident kernel UID, SM ID, scoreboard-ready flag, issue flag, and GPU-wide outstanding HBF read count (admission through return). There is one sample per active SM issue cycle, aggregated over its schedulers. A ready instruction can still wait for an execution pipeline. Summing these samples yields **SM-cycles**. A zero-ready sample overlapping an outstanding read indicates correlation; attributing a stall to a particular warp requires consumer tracking. Detailed output grows with active SM-cycles and is intended for short captures.

Response arbitration records use simulated ps, channel and attempt ID. Each `response-read-candidate` identifies an eligible read in the actual link offer. At issue, the analyzer counts the eligible reads on that channel, including decisions won by a write when reads were eligible. The wait is measured from `egress-ready` (the response has acquired egress space) to `response-issue` (link transmission starts). The summary reports positive waits, mean, nearest-rank percentiles and maximum, both overall and by read service. Time spent waiting for an egress slot and the transfer itself are outside this interval.

For a short replay with Host scheduling diagnostics, also set `HBF_EVENTLAB_ORDER_OBSERVATIONS=1`. The CLI emits the same order records under `--trace`. On each successful read handoff, `host-read-option` identifies the transfer attempt, chosen unit, and each eligible read unit with its parent Global and channel-local byte address. A decision snapshot covers the read options offered on that pass. Join to `order-accepted` by transfer attempt to recover Device acceptance order. `order-page` gives the actual physical page at cache or sense service.

`order-wait-begin` records the blocked attempt and one earlier attempt found by the Device check, with both physical page identities. `order-wait-end` closes that subscription on notification or cancellation. Another subscription can begin at the same tick with a different predecessor. Sum durations per blocked attempt when measuring its waiting time. Adding across requests counts overlapping waits separately.

Run the six-read control with `python3 experiments/simulated_gpu/gpt2/host_order_control.py /path/to/hbf_eventlab_cli output-dir`. It uses identical arrivals across policies, validates the device acceptance order and Bank layout, and writes the paired waits and per-case statistics.

### Measuring request-network arbitration

After building the patched simulator and sourcing its release environment, run the two-kernel comparison on a fixed CPU:

```sh
taskset -c 4 python3 experiments/simulated_gpu/gpt2/benchmark_arbitration.py \
  "$SIM_BINARY" "$GPU_CONFIG" "$KERNEL_LIST" "$IMAGE_PAGES" "$DEVICE_INI" "$NEW_OUTPUT"
```

The harness checks the lifecycle trace, read observations, kernel cycles, final drain, and network statistics before timing. Supply `--reference-csv` for a byte comparison against an earlier run. Use `--audit-only` for just the three correctness runs. Each of the three modes then runs six times in balanced order with per-cycle diagnostics disabled. The wrapper and the kernel replay have separate wall timers. Kernel timing starts at the first simulator cycle and ends at the kernel statistics boundary.

`HBF_ICNT_REUSE=0` runs the original arbitration (default). Mode `2` reuses a zero-grant decision when requests are queued and the router inputs and outputs remain unchanged. Mode `1` also reuses empty-input decisions. Both apply to the request iSLIP router with verbose tracing disabled. Successful pushes and pops invalidate the decision. Each clock still advances arbitration phase and utilization counters.

For this single-GPU trace replay, `HBF_GPU_AUDIT=1` counts HBF-only waiting intervals between core edges. The conservative count (`quiet`) requires outstanding bridge work, blocked resident warps, drained execution and memory paths, and no observed issue, retirement, transfer or bridge handoff during the interval. `possible` includes intervals with outstanding HBF work and none of those observed transitions. The difference bounds the unresolved cycles. These counters observe execution and never advance time.

With `HBF_GPU_TIMING=1`, the `REPLAY_PROBE` row reports nanoseconds in the cycle loop (`ns0`), both ICNT routers (`ns1`), SM cluster computation and occupancy accounting (`ns2`), HBF partition polls (`ns3`), and the whole DRAM domain including HBF advancement and the polls (`ns4`). `ns5`, `ns6`, and `ns7` cover L2, memory-partition reply injection, and cluster-side ICNT ejection. Only `ns3` is nested within `ns4`.

### Profiling SMs waiting for memory

Build a dedicated simulator checkout with `HBF_BUILD_SM_WAIT=1` in the environment for the integration build script. Source its release environment, then run the paired study:

```sh
taskset -c 4 python3 experiments/simulated_gpu/gpt2/study_sm_wait.py \
  "$SIM_BINARY" "$GPU_CONFIG" "$KERNEL_LIST" "$IMAGE_PAGES" "$DEVICE_INI" "$NEW_OUTPUT"
```

The study verifies core-cycle records, bridge events, read observations, and instruction statistics; use `--audit-only` to run just this comparison. The profiler rotates the timed function across certified core intervals and measures its stopwatch overhead separately. Percentages use the SM cluster loop within those intervals as their denominator. Register-bank arbitration is inside operand collection, scoreboard checks and warp ordering are inside issue, and the load/store unit is inside execute. Six alternating pairs measure replay duration with these diagnostics off.

For individual runs, `HBF_SM_WAIT_REUSE=1` enables the experimental per-core path. It requires the LRR scheduler, idle execution resources, and register dependencies on all resident warps. Power simulation and detailed upstream debug tracing select the ordinary path. A core clocks its cache ports and arbitration phases on each waiting cycle and resumes the full pipeline before processing incoming feedback. `HBF_SM_WAIT_VERIFY=1` rechecks the certificate on each reused cycle. The default runtime setting leaves the full cycle loop active.

For asynchronous copies, build with `HBF_BUILD_DEPBAR_FAST=1` and run with
`HBF_BP_FAST=1 HBF_DEPBAR_FAST=1` to enable both SM paths. A core can reuse
an idle cycle while at least one warp waits at DEPBAR, every other resident
warp waits for a copy or at a CTA barrier, and its local pipelines, caches
and response queues have no work to advance. Incoming packets invalidate
this decision before the next core step. For validation, set
`HBF_DEPBAR_SHADOW=1` to execute the regular pipeline on each predicted
copy-wait cycle and check its progress and stall class. The `COPY_WAIT`
line reports predictions, skipped cycles, mixed-wait cycles, errors and wakes.
