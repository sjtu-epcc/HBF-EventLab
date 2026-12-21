#!/usr/bin/env bash
# Build inside a dedicated HBF-Sim checkout prepared with upstream make bootstrap.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
sim=$(realpath "${1:?usage: build.sh HBF_SIM_CHECKOUT BUILD_DIR}")
build=$(realpath -m "${2:?provide an EventLab build directory}")
gpu="$sim/gpu-simulator/gpgpu-sim"
[[ $(git -C "$sim" rev-parse HEAD) == 3415a3171d9312fac6a835bc1aa188f7aab685c0 ]] || { echo 'Unexpected HBF-Sim revision' >&2; exit 1; }
[[ $(git -C "$gpu" rev-parse HEAD) == 6c3cf4ff32110908386d605a7034fc67666a92de ]] || { echo 'Run upstream make bootstrap at the pinned revision first' >&2; exit 1; }
router_patch="$here/icnt_reuse.patch"
sm_patch="$here/sm_wait_reuse.patch"
bp_patch="$here/backpressure_sm.patch"
copy_patch="$here/depbar_sm.patch"
build_bp=${HBF_BUILD_BP_FAST:-0}
if [[ ${HBF_BUILD_DEPBAR_FAST:-0} == 1 ]]; then build_bp=1; fi
# Later experiment patches extend earlier hunks. An installed outer layer
# therefore also certifies that its prerequisites have already been applied.
if ! git -C "$gpu" apply --reverse --check "$copy_patch" 2>/dev/null &&
   ! git -C "$gpu" apply --reverse --check "$bp_patch" 2>/dev/null; then
    if ! git -C "$gpu" apply --reverse --check "$sm_patch" 2>/dev/null; then
        if ! git -C "$gpu" apply --reverse --check "$here/hbm_cache.patch" 2>/dev/null &&
           ! git -C "$gpu" apply --reverse --check "$router_patch" 2>/dev/null; then
            for patch in "$here/eventlab_backend.patch" "$here/read_observation.patch"; do
                if ! git -C "$gpu" apply --reverse --check "$patch" 2>/dev/null; then
                    git -C "$gpu" apply "$patch"
                fi
            done
            git -C "$gpu" apply "$router_patch"
        fi
        if [[ ${HBF_BUILD_SM_WAIT:-0} == 1 || $build_bp == 1 ]]; then
            git -C "$gpu" apply "$sm_patch"
        fi
    fi
    if [[ $build_bp == 1 ]]; then
        git -C "$gpu" apply "$bp_patch"
    fi
fi
if [[ ${HBF_BUILD_DEPBAR_FAST:-0} == 1 ]] &&
   ! git -C "$gpu" apply --reverse --check "$copy_patch" 2>/dev/null; then
    git -C "$gpu" apply "$copy_patch"
fi
for patch in "$here/warp_observation.patch" "$here/cuda13_compat.patch" "$here/arbiter_fastpath.patch" "$here/hbm_cache.patch" "$here/hbm_drain.patch"; do
    if ! git -C "$gpu" apply --reverse --check "$patch" 2>/dev/null; then
        git -C "$gpu" apply --check "$patch"
        git -C "$gpu" apply "$patch"
    fi
done
cmake -S "$repo" -B "$build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_SHARED_LIBS=OFF -DHBF_EVENTLAB_SIMULATED_GPU=ON
cmake --build "$build" --target hbf_eventlab_simulated_gpu --parallel "${JOBS:-2}"
install -m 644 "$here"/hbf_eventlab_bridge.{cc,h} "$gpu/src/gpgpu-sim/"
export HBF_EVENTLAB_ROOT="$repo"
export HBF_EVENTLAB_LIBRARY="$build/integrations/simulated_gpu/libhbf_eventlab_simulated_gpu.a $build/libhbf_eventlab.a"
export CUDA_INSTALL_PATH="${CUDA_INSTALL_PATH:-/usr/local/cuda}"
export PATH="$CUDA_INSTALL_PATH/bin:$PATH"
set +u
source "$sim/gpu-simulator/setup_environment.sh" release
set -eu
make -C "$sim/gpu-simulator" -j"${JOBS:-2}"
