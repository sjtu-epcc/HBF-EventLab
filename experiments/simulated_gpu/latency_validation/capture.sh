#!/usr/bin/env bash
# Produce two SM80 instruction traces and HBF-mapped replay inputs on a GPU host.
set -euo pipefail
usage() {
  cat <<'HELP'
Usage: bash capture.sh ACCEL_SIM_CHECKOUT NEW_OUTPUT_DIR [--steps N] [--compute-iters N]

Requires Linux, an NVIDIA GPU, CUDA Toolkit (nvcc + cuobjdump), Python 3.9+,
xz, and the built NVBit tracer/postprocessor in the pinned Accel-Sim checkout.
Defaults: 16 read steps and 8192 compute iterations; one CTA of 128 threads.
CUDA_VISIBLE_DEVICES selects the GPU (default: 0).
CAPTURE_TIMEOUT_SECONDS sets each process timeout (default: 600).
The output directory must not exist. No downloads or simulator replay occur.
HELP
}
fail() { echo "ERROR: $*" >&2; exit 1; }
if [[ ${1:-} == --help || ${1:-} == -h ]]; then usage; exit 0; fi
if (( $# < 2 )); then usage >&2; exit 2; fi
sim_arg=$1
output_arg=$2
shift 2
steps=16
compute_iters=8192
while (( $# )); do
  (( $# >= 2 )) || fail "Missing value for $1"
  case "$1" in
    --steps) steps=$2 ;;
    --compute-iters) compute_iters=$2 ;;
    *) fail "Unknown option: $1" ;;
  esac
  shift 2
done
[[ $steps =~ ^[0-9]{1,4}$ ]] || fail 'steps must be a decimal integer'
[[ $compute_iters =~ ^[0-9]{1,7}$ ]] || fail 'compute-iters must be a decimal integer'
steps=$((10#$steps))
compute_iters=$((10#$compute_iters))
(( steps >= 4 && steps <= 4096 && steps % 4 == 0 )) || fail 'steps must be a multiple of 4 in [4, 4096]'
(( compute_iters <= 1048576 )) || fail 'compute-iters must be in [0, 1048576]'
capture_timeout=${CAPTURE_TIMEOUT_SECONDS:-600}
[[ $capture_timeout =~ ^[1-9][0-9]{0,5}$ ]] || fail 'CAPTURE_TIMEOUT_SECONDS must be a positive integer'
for tool in nvcc cuobjdump python3 xz timeout git realpath sha256sum; do
  command -v "$tool" >/dev/null || fail "Missing $tool; see README.md prerequisites"
done
python3 -c 'import sys; assert sys.version_info >= (3, 9), "Python 3.9+ required"'
here=$(cd "$(dirname "$0")" && pwd)
sim=$(realpath "$sim_arg")
out=$(realpath -m "$output_arg")
# The pinned tracer/postprocessor builds unquoted shell commands internally.
[[ $out =~ ^/[a-zA-Z0-9_./-]+$ && $sim =~ ^/[a-zA-Z0-9_./-]+$ ]] || fail 'Use paths containing only letters, digits, /, ., _, and - for the checkout and output'
[[ ! -e $out && ! -L $out ]] || fail "Output already exists: $out"
expected_revision=3016c658f810bdae9a14bf4534ee99e9945eedae
revision=$(git -C "$sim" rev-parse HEAD)
[[ $revision == "$expected_revision" ]] || fail "Expected Accel-Sim revision $expected_revision, found $revision"
tracer="$sim/util/tracer_nvbit/tracer_tool/tracer_tool.so"
postprocessor="$sim/util/tracer_nvbit/tracer_tool/traces-processing/post-traces-processing"
[[ -f $tracer ]] || fail "Build the NVBit tracer first: missing $tracer"
[[ -x $postprocessor ]] || fail "Build the trace postprocessor first: missing $postprocessor"
[[ -z ${LD_PRELOAD:-} ]] || fail 'Start from a shell without LD_PRELOAD; this script sets the tracer for capture only'

mkdir -p "$(dirname "$out")"
mkdir "$out"
trap 'rc=$?; if (( rc != 0 )); then printf "FAILED (exit %s). Partial files retained in %s; inspect *.log before retrying with a new directory.\n" "$rc" "$out" >&2; fi' EXIT
mkdir "$out/source"
cp "$here/latency_bench.cu" "$here/capture.sh" "$here/prepare_replay.py" "$here/README.md" "$out/source/"
export CUDA_VISIBLE_DEVICES="${CUDA_VISIBLE_DEVICES:-0}"
nvcc --version > "$out/nvcc-version.txt"
if command -v nvidia-smi >/dev/null; then nvidia-smi > "$out/nvidia-smi.txt"; fi
git -C "$sim" status --short > "$out/accel-sim-status.txt"
printf '%s\n' "$revision" > "$out/accel-sim-revision.txt"
sha256sum "$tracer" "$postprocessor" > "$out/tool-sha256.txt"
printf 'CUDA_VISIBLE_DEVICES=%s\nsteps=%s\ncompute_iterations=%s\nprocess_timeout_seconds=%s\n' \
  "$CUDA_VISIBLE_DEVICES" "$steps" "$compute_iters" "$capture_timeout" > "$out/settings.txt"

compile=(nvcc -std=c++17 -O3 -lineinfo -gencode arch=compute_80,code=sm_80 -Xptxas=-v
  "$out/source/latency_bench.cu" -o "$out/latency_bench")
printf '%q ' "${compile[@]}" > "$out/compile-command.txt"
printf '\n' >> "$out/compile-command.txt"
echo '[1/4] Building one SM80 binary for both cases'
timeout "$capture_timeout" "${compile[@]}" > "$out/build.log" 2>&1
cuobjdump --dump-sass "$out/latency_bench" > "$out/latency_bench.sass"
cuobjdump --dump-resource-usage "$out/latency_bench" > "$out/resource-usage.txt"

for mode in serial parallel; do
  case_dir="$out/$mode"
  mkdir "$case_dir"
  echo "[2/4] Checking $mode results without instrumentation"
  timeout "$capture_timeout" "$out/latency_bench" --mode "$mode" --steps "$steps" \
    --compute-iters "$compute_iters" --metadata "$case_dir/native.json" > "$case_dir/native.log" 2>&1
  echo "[3/4] Capturing $mode instructions (GPU required)"
  (
    cd "$case_dir"
    # Prevent inherited tracer knobs from silently truncating/changing the trace.
    unset TRACES_FOLDER DYNAMIC_KERNEL_RANGE
    export ACTIVE_FROM_START=0 TOOL_COMPRESS=1 TRACE_FILE_COMPRESS=1
    export TRACE_LINEINFO=0 TOOL_TRACE_CORE=0 USER_DEFINED_FOLDERS=0
    export INSTR_BEGIN=0 INSTR_END=4294967295 EXCLUDE_PRED_OFF=1
    export ENABLE_SPINLOCK_FAST_FORWARD=0 TERMINATE_UPON_LIMIT=0 TOOL_VERBOSE=0
    timeout "$capture_timeout" env LD_PRELOAD="$tracer" "$out/latency_bench" \
      --mode "$mode" --steps "$steps" --compute-iters "$compute_iters" \
      --metadata "$case_dir/capture.json" --capture > capture.log 2>&1
    # A pinned tracer may use a context suffix for the raw list. Demand one list.
    shopt -s nullglob
    lists=(traces/kernelslist*)
    (( ${#lists[@]} == 1 )) || fail "Expected exactly one raw kernelslist in $case_dir/traces"
    timeout "$capture_timeout" "$postprocessor" "$case_dir/${lists[0]}" > postprocess.log 2>&1
  )
  echo "[4/4] Auditing $mode trace and preparing HBF addresses (CPU only)"
  python3 "$out/source/prepare_replay.py" --capture "$case_dir" --output "$case_dir/replay" > "$case_dir/prepare.log" 2>&1
done
python3 - "$out" <<'PY'
import hashlib
import json
import pathlib
import sys
root = pathlib.Path(sys.argv[1])
serial = json.loads((root / 'serial/capture.json').read_text())
parallel = json.loads((root / 'parallel/capture.json').read_text())
for key in ('steps', 'compute_iterations', 'blocks', 'threads', 'binary_version', 'results', 'gpu_name', 'physical_compute_capability', 'driver_version', 'runtime_version'):
    if serial[key] != parallel[key]:
        raise SystemExit(f'Paired captures disagree on {key}')
with (root / 'SHA256SUMS').open('w') as out:
    for path in sorted(root.rglob('*')):
        if not path.is_file() or path.name == 'SHA256SUMS':
            continue
        digest = hashlib.sha256()
        with path.open('rb') as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b''):
                digest.update(chunk)
        out.write(f'{digest.hexdigest()}  {path.relative_to(root)}\n')
PY
echo "Capture and trace audits passed: $out"
echo 'Copy this whole directory back. Replay entry points:'
printf '  %s/%s/replay/kernelslist.g\n' "$out" serial "$out" parallel
echo 'These are replay inputs, not latency measurements. GPU simulation/consumer timing validation is still required.'
