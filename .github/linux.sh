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
    build) ;;
    test | gates)
        PATH="$(<build/cmake-bin):$PATH"
        export PATH ;;
    *) exit 2 ;;
esac

if [[ $1 == gates ]]; then
    python3 tools/gates/fp_policy.py build/linux-clang
    python3 tools/gates/docs_current.py build/linux-clang/cli/jage
    exit 0
fi
if [[ $1 == test ]]; then
    filter=("${2:?-R or -E}" "${3:?a pattern of test names}")
    # the tests write up to 2 GB each: the linked objects make room, all but those platform.cpu_floor_plain reads
    find build/linux-clang -path "*/CMakeFiles/*.o" ! -path "*/jage_cpu_floor_*" -delete
    df -h . "${TMPDIR:-/tmp}"
    ctest --preset linux-clang --no-tests=error -j "${TEST_JOBS:-$(nproc)}" --output-junit "$PWD/build/tests.xml" "${filter[@]}"
    exit 0
fi

admin=()
if (( EUID != 0 )); then admin=(sudo); fi
# a machine of GitHub promises 14 GB: the image's own SDKs, which nothing here uses, make room for the build.
# They are moved away at once and deleted beside the build, which takes two minutes
if [[ ${RUNNER_ENVIRONMENT:-} == github-hosted ]]; then
    "${admin[@]}" mkdir -p /usr/local/not-used
    for sdk in /usr/local/lib/android /usr/share/dotnet /opt/ghc /usr/local/.ghcup; do
        if [[ -e $sdk ]]; then "${admin[@]}" mv "$sdk" /usr/local/not-used/; fi
    done
    "${admin[@]}" rm -rf /usr/local/not-used > /dev/null 2>&1 &
fi
"${admin[@]}" apt-get update -qq
"${admin[@]}" apt-get install -y -qq clang lld ninja-build ccache python3-dev python3-venv python3-numpy python3-mypy \
    glslang-tools libegl1 libgles2 libegl-mesa0 libgl1-mesa-dri libvulkan1 mesa-vulkan-drivers vulkan-validationlayers \
    xclip x11-xserver-utils
"${admin[@]}" apt-get clean
bin=$(tools/ci/cmake.sh)
export PATH="$bin:$PATH"
mkdir -p build
echo "$bin" > build/cmake-bin
export CCACHE_DIR="$PWD/.ccache" CCACHE_MAXSIZE=3G
ccache --zero-stats
report tools
# line tables name every place of a stack and leave the build a fraction of its size
flags="-O2 -DNDEBUG -gline-tables-only"
cmake --preset linux-clang -DCMAKE_C_FLAGS_RELWITHDEBINFO="$flags" -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="$flags"
report configure
cmake --build --preset linux-clang
ccache --show-stats
# what this build did not ask for goes, so the kept objects stay those of one build
ccache --evict-older-than "${SECONDS}s"
report build
