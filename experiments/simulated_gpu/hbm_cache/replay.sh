#!/usr/bin/env bash
# SIM_ROOT contains gpu-simulator/. The input directory is never used as cwd.
set -eo pipefail
if [[ $# != 7 ]]; then
    echo "usage: replay.sh SIM_ROOT GPU_CONFIG KERNEL_LIST BACKEND_INI PAGE_LIST native|bypass|CACHE_INI NEW_OUTPUT_DIR" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
sim=$(realpath -e "$1")/gpu-simulator
gpu=$(realpath -e "$2")
traces=$(realpath -e "$3")
backend=$(realpath -e "$4")
image=$(realpath -e "$5")
mode=$6
out=$(realpath -m "$7")
export CUDA_INSTALL_PATH=${CUDA_INSTALL_PATH:-/usr/local/cuda}
export PATH="$CUDA_INSTALL_PATH/bin:$PATH"
mkdir "$out"
source "$sim/setup_environment.sh" release >"$out/environment.log"
set -u
for key in ${!HBF_EVENTLAB_@} ${!HBF_HBM_@}; do unset "$key"; done
unset HBF_BACKEND HBF_DIAG_OUTPUT
if [[ $mode == native ]]; then
    args=(-gpgpu_hbf_enabled 0)
else
    cp "$backend" "$out/backend.ini"
    if ! grep -q '^\[execution.nand_scheduler\]' "$backend"; then
        printf '\n[execution.nand_scheduler]\nsense_order=accepted\n' >>"$out/backend.ini"
    fi
    export HBF_BACKEND=eventlab HBF_EVENTLAB_DEVICE_CONFIG="$out/backend.ini"
    export HBF_EVENTLAB_IMAGE_PAGE_FILE="$image" HBF_EVENTLAB_PRELOAD_IMAGE=1 HBF_EVENTLAB_SEED_IMAGE=0
    export HBF_EVENTLAB_GPU_MSHRS=512 HBF_EVENTLAB_TRACE="$out/eventlab.csv"
    if [[ $mode != bypass ]]; then
        cp "$mode" "$out/cache.ini"
        export HBF_HBM_CACHE_CONFIG="$out/cache.ini" HBF_HBM_CACHE_TRACE="$out/cache.csv"
        options=()
        if [[ -n ${ORDINARY_BYTES:-} ]]; then options+=(--declared "$ORDINARY_BYTES"); fi
        if [[ -n ${ALLOCATION_LOG:-} ]]; then options+=(--allocations "$ALLOCATION_LOG"); fi
        required=$(python3 "$here/capacity.py" "$gpu" "$traces" "$out/cache.ini" "$out/capacity.json" "${options[@]}")
        export HBF_HBM_ORDINARY_BYTES="$required"
    fi
    args=(-gpgpu_hbf_channel_bw_gbps 188 -gpgpu_hbf_trace_file "$out/hbf.csv"
          -gpgpu_deadlock_detect "${DEADLOCK_DETECT:-1}")
fi
cd "$out"
exec "$sim/bin/release/accel-sim.out" -config "$gpu" -trace "$traces" "${args[@]}" >run.log 2>&1
