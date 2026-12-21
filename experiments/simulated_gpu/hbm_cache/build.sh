#!/usr/bin/env bash
# Copy the bootstrapped source including its nested git metadata. Never patch
# the user's checkout or reuse a build directory supplied by another run.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
source_tree=$(realpath -e "${SIM_SOURCE:-$root/.local-hbf-sim}")
out=$(realpath -m "${1:?supply a new isolated build directory}")
[[ $out != "$source_tree"/* && $out != "$source_tree" ]] || exit 2
# A previous baseline run may have unpacked standalone Ubuntu build tools.
# Only use them as a fallback when the system toolchain is incomplete.
tools=${HBM_BUILD_TOOLS:-"$root/build-hbm-cache-base/tools"}
if [[ -x "$tools/usr/bin/bison" && -d "$tools/usr/share/bison" ]] &&
   ! (command -v bison && command -v flex && command -v makedepend) >/dev/null; then
    echo "Using local build tools from $tools"
    export PATH="$tools/usr/bin:$PATH" BISON_PKGDATADIR="$tools/usr/share/bison"
fi
for program in cmake make bison flex makedepend git tar g++; do
    command -v "$program" >/dev/null || { echo "missing $program" >&2; exit 2; }
done
[[ -d $source_tree/.git && -d $source_tree/gpu-simulator/gpgpu-sim/.git ]] ||
    { echo 'Expected bootstrapped checkout with standalone git directories' >&2; exit 2; }
mkdir "$out"
mkdir "$out/sim"
tar -C "$source_tree" --exclude=compile_commands.json --exclude=gpu-simulator/build --exclude=gpu-simulator/bin \
    --exclude=gpu-simulator/gpgpu-sim/build --exclude=gpu-simulator/gpgpu-sim/lib \
    -cf - . | tar -xf - -C "$out/sim"
python3 - "$out/sim" <<'PY'
import pathlib, sys
tree = pathlib.Path(sys.argv[1])
for link in tree.rglob("*"):
    if link.is_symlink() and tree not in link.resolve().parents:
        raise SystemExit(f"source symlink escapes isolated tree: {link}")
PY
export JOBS=${JOBS:-8}
git -C "$root" rev-parse HEAD >"$out/revision"
bash "$root/integrations/simulated_gpu/accel_sim/build.sh" "$out/sim" "$out/eventlab" >"$out/build.log" 2>&1
cmake --build "$out/eventlab" --target gpu_hbm_cache_tests --parallel "$JOBS" >>"$out/build.log" 2>&1
