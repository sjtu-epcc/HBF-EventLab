#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
stage=${1:-quick}
case "$stage" in
    quick|timing|workload|all) ;;
    *) echo "Unsupported validation stage: $stage" >&2; exit 2 ;;
esac
if [[ -n ${HBM_BUILD:-} ]]; then
    build=$(realpath -e "$HBM_BUILD")
else
    parent=$(mktemp -d "$root/build-hbm-cache-XXXXXXXX")
    build=$parent/joint
    echo "Building in $build"
    bash "$here/build.sh" "$build"
fi
out=${HBM_RESULTS:-$(mktemp -d "$root/build-hbm-results-XXXXXXXX")}
mkdir -p "$out"
exec python3 "$here/validate.py" "$stage" "$build" "$out"
