#!/usr/bin/env bash
# Fetch pristine sources separately for the EventLab build.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
source "$here/../third_party/accel_sim.env"
sim=$(realpath -m "${1:?usage: prepare.sh NEW_ACCEL_SIM_CHECKOUT}")
if [[ -e "$sim" || -L "$sim" ]]; then
    echo "Choose a new directory for Accel-Sim: $sim" >&2
    exit 1
fi
git clone --no-checkout "$ACCEL_SIM_URL" "$sim"
git -C "$sim" checkout --detach "$ACCEL_SIM_REV"
gpu="$sim/gpu-simulator/gpgpu-sim"
git clone --no-checkout "$GPGPU_SIM_URL" "$gpu"
git -C "$gpu" checkout --detach "$GPGPU_SIM_REV"
