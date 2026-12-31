#!/bin/sh
# Prints the directory holding `cmake` and `ctest` of CMake 4 on the Linux runners (manual 01, "Engine reference"): the wheel
# Kitware publishes on PyPI, its version and hash as in steam-runtime/cmake.txt, in a virtual environment of its own to this call; only the wheel's
# native binaries are on the printed path, so the job's python3 stays the system one. Needs python3-venv.
# The environment is not shared: the jobs of one runner mount the same tool cache, and a shared environment made two jobs that started
# together rebuild each other's (run 12809: ensurepip failed in two of six jobs).
set -eu
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
DIR=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/jage-cmake4.XXXXXX")
# the environment serves the job after this call: it goes only when the call fails
trap '[ $? -eq 0 ] || rm -rf "$DIR"' EXIT
python3 -X utf8 -m venv "$DIR/venv" >&2
"$DIR/venv/bin/python" -X utf8 -m pip install --quiet --disable-pip-version-check --only-binary :all: --require-hashes -r "$HERE/steam-runtime/cmake.txt" >&2
BIN=$("$DIR/venv/bin/python" -X utf8 -c 'import cmake; print(cmake.CMAKE_BIN_DIR)')
case "$("$BIN/cmake" --version | head -1)" in
    "cmake version 4."*) ;;
    *) echo "cmake.sh: $BIN/cmake is not CMake 4: $("$BIN/cmake" --version | head -1)" >&2; exit 1 ;;
esac
echo "$BIN"
