#!/usr/bin/env bash
# Patch gate (manual 28): two clean copies of the test game in two folders build to a zero chunk delta and
# leave equal manifests, the patch from the previous main build's chunk index stays within the budgets (a miss fails and names
# the shifting files), and this build's index is left in <index dir> for the next run.
set -euo pipefail
preset="${1:?usage: patch_gate.sh <configure-preset> <platform> <index dir>}"
platform="${2:?usage: patch_gate.sh <configure-preset> <platform> <index dir>}"
index_dir="${3:?usage: patch_gate.sh <configure-preset> <platform> <index dir>}"
root="$(cd "$(dirname "$0")/../.." && pwd)"
bin="$root/build/$preset"
jage="${JAGE_PATCH_GATE_BIN:-$bin/cli/jage}"
work="${JAGE_PATCH_GATE_WORK:-$root/build/patch-gate}"
rm -rf "$work"
mkdir -p "$work" "$index_dir"
cmake "-DSRC=$root/tests/testgame/project" "-DDST=$work/a/project" -P "$root/cmake/sync_project.cmake"
cmake "-DSRC=$root/tests/testgame/project" "-DDST=$work/elsewhere/b/project" -P "$root/cmake/sync_project.cmake"
undrawn=()
if [ "$platform" = linux ]; then
    # the gate compares content: a client built without its shaders plays no census on the software device (manual 28, "Linux clients")
    cp -al "$bin/player/runtime" "$work/runtime"
    rm "$work/runtime/runtime.json"
    sed 's/"graphics": "vulkan"/"graphics": "none"/' "$bin/player/runtime/runtime.json" > "$work/runtime/runtime.json"
    undrawn=(--runtime "$work/runtime")
fi
"$jage" build "$work/a/project" --platform "$platform" --out "$work/build1" --assembly "$bin/csharp/bin/TestGame.dll" ${undrawn[@]+"${undrawn[@]}"}
"$jage" build "$work/elsewhere/b/project" --platform "$platform" --out "$work/build2" --assembly "$bin/csharp/bin/TestGame.dll" ${undrawn[@]+"${undrawn[@]}"}
"$jage" patch estimate --base "$work/build1" --new "$work/build2" --expect-zero
cmp "$work/a/project/assets.manifest.json" "$work/elsewhere/b/project/assets.manifest.json"
base="$index_dir/$platform.chunks.json"
status=0
if [ -f "$base" ]; then
    if ! "$jage" patch estimate --base "$base" --new "$work/build1"; then
        status=1
    fi
else
    echo "patch gate: no chunk index of an earlier main build at $base; this run records the first"
fi
"$jage" patch index "$work/build1" --out "$base"
if [ -n "${GITHUB_OUTPUT:-}" ]; then
    echo "index_written=true" >> "$GITHUB_OUTPUT"
fi
exit "$status"
