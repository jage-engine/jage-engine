#!/usr/bin/env bash
# Installs the wheel into a fresh venv and runs the Python suite against it.
set -euo pipefail
PY=${1:?usage: test_wheel.sh <python> <dist dir> [--no-torch]}
DIST=${2:?usage: test_wheel.sh <python> <dist dir> [--no-torch]}
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
VENV=$(mktemp -d)/venv
trap 'rm -rf "$(dirname "$VENV")"' EXIT
"$PY" -X utf8 -m venv "$VENV"
if [ -x "$VENV/bin/python" ]; then VPY="$VENV/bin/python"; else VPY="$VENV/Scripts/python.exe"; fi
"$VPY" -X utf8 -m pip install -q "$DIST"/jage-*.whl numpy mypy
if [ "${3:-}" != "--no-torch" ]; then
    "$VPY" -X utf8 -m pip install -q torch --index-url https://download.pytorch.org/whl/cpu
    export JAGE_REQUIRE_TORCH=1
fi
# the installed package, not a source tree: the suite runs from a directory without jage in it
cd "$(dirname "$VENV")"
export JAGE_BUILD_TYPE=Release
"$VPY" -X utf8 -I -c "import jage, sys; print('jage', jage.version(), jage.profile(), 'from', jage.__file__); sys.exit(0 if 'site-packages' in jage.__file__ else 1)"
"$VPY" -X utf8 "$ROOT/engine/python/tests/run.py" unit
"$VPY" -X utf8 -m mypy --strict --no-incremental --python-version 3.12 --config-file "$ROOT/engine/python/tests/mypy.ini" "$ROOT/engine/python/tests"
