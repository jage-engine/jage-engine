#!/usr/bin/env bash
# Usage: tools/ci/catalyst_runtime.sh <host build folder>: builds the Mac Catalyst runtime and test game module, then copies the runtime
# into the host tree's player/runtimes (manual 01, "iOS"); a failure writes failed=catalyst-runtime to the step output.
set -euo pipefail
HOST=${1:?usage: catalyst_runtime.sh <host build folder>}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
fail() {
    echo "catalyst_runtime.sh: $1" >&2
    if [ -n "${GITHUB_OUTPUT:-}" ]; then echo "failed=catalyst-runtime" >> "$GITHUB_OUTPUT"; fi
    exit 1
}
cd "$ROOT"
cmake --preset ios-catalyst-arm64 || fail "the preset ios-catalyst-arm64 did not configure"
cmake --build --preset ios-catalyst-arm64 --target jage_player_runtime jage_testgame || fail "the Catalyst runtime or its test game module did not build"
RUNTIME="$ROOT/build/ios-catalyst-arm64/player/runtime"
[ -f "$RUNTIME/runtime.json" ] || fail "$RUNTIME holds no runtime.json"
cmake -B "$HOST" "-DJAGE_PLAYER_RUNTIMES=$RUNTIME" || fail "the host tree $HOST did not take JAGE_PLAYER_RUNTIMES"
cmake --build "$HOST" --target jage_player_runtimes || fail "the host tree $HOST did not copy the Catalyst runtime"
