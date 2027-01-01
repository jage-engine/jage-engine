#!/usr/bin/env bash
# Run from the checkout on Ubuntu 24.04 with Git, Python 3 and CA certificates.
set -euo pipefail

start=$(df -Pk . | awk 'NR == 2 {print $4}')
SECONDS=0
report() {
    local free
    free=$(df -Pk . | awk 'NR == 2 {print $4}')
    printf 'linux %s elapsed_s=%d used_kib=%d free_kib=%d\n' "$1" "$SECONDS" "$((start-free))" "$free"
}
trap 'report end' EXIT
report start

case "$1" in
    checks)
        python3 tools/gates/asset_licences.py
        python3 tools/gates/style_lint.py
        python3 tools/gates/manual_coverage.py
        python3 tools/gates/console_terms.py
        python3 tools/gates/precision_policy.py
        exit 0 ;;
    build) filter=(-E "${2:?pattern of the tests left out}") ;;
    drawing) filter=(-R "^(${2:?test groups})\.") ;;
    *) exit 2 ;;
esac

admin=()
if (( EUID != 0 )); then admin=(sudo); fi
# a machine of GitHub promises 14 GB: the image's own SDKs, which nothing here uses, make room for the build
if [[ ${RUNNER_ENVIRONMENT:-} == github-hosted ]]; then
    "${admin[@]}" rm -rf /usr/local/lib/android /usr/share/dotnet /opt/ghc /usr/local/.ghcup
    report room
fi
"${admin[@]}" apt-get update -qq
"${admin[@]}" apt-get install -y -qq clang lld ninja-build ccache python3-dev python3-venv python3-numpy python3-mypy \
    glslang-tools libegl1 libgles2 libegl-mesa0 libgl1-mesa-dri libvulkan1 mesa-vulkan-drivers vulkan-validationlayers \
    xclip x11-xserver-utils
"${admin[@]}" apt-get clean
bin=$(tools/ci/cmake.sh)
export PATH="$bin:$PATH"
export CCACHE_DIR="$PWD/.ccache" CCACHE_MAXSIZE=3G
report tools
# line tables name every place of a stack and leave the build a fraction of its size
flags="-O2 -DNDEBUG -gline-tables-only"
cmake --preset linux-clang -DCMAKE_C_FLAGS_RELWITHDEBINFO="$flags" -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="$flags"
report configure
cmake --build --preset linux-clang
report build
# the tests write up to 2 GB at once: the linked objects make room, all but those platform.cpu_floor_plain reads
find build/linux-clang -path "*/CMakeFiles/*.o" ! -path "*/jage_cpu_floor_*" -delete
report "before the tests"
df -h . "${TMPDIR:-/tmp}"
ctest --preset linux-clang --no-tests=error "${filter[@]}"
report "after the tests"
if [[ $1 == build ]]; then
    python3 tools/gates/fp_policy.py build/linux-clang
    python3 tools/gates/docs_current.py build/linux-clang/cli/jage
fi
