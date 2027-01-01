#!/usr/bin/env bash
# Run from the checkout on Ubuntu 24.04 with Git, Python 3 and CA certificates:
# linux.sh checks | build | test <options of ctest> | gl <pattern of test names> | gates | double | fuzz. PRESET names the preset, else linux-clang
set -euo pipefail

start=$(df -Pk . | awk 'NR == 2 {print $4}')
preset=${PRESET:-linux-clang}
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
    build | double) ;;
    test | gl | gates | fuzz)
        PATH="$(<build/cmake-bin):$PATH"
        export PATH ;;
    *) exit 2 ;;
esac

admin=()
if (( EUID != 0 )); then admin=(sudo); fi
# Mesa draws in software
mesa=(libegl1 libgles2 libegl-mesa0 libgl1-mesa-dri libvulkan1 mesa-vulkan-drivers vulkan-validationlayers)

if [[ $1 == gates ]]; then
    python3 tools/gates/fp_policy.py "build/$preset"
    python3 tools/gates/docs_current.py "build/$preset/cli/jage"
    exit 0
fi
if [[ $1 == fuzz ]]; then
    # what made a harness fail stays out of the public log: --only <harness> on a machine of one's own looks for it again and shows it
    rc=0
    python3 tools/fuzz/nightly.py run --build "build/$preset" --corpus build/fuzz-corpus --out build/fuzz-out --jobs 4 --budget-minutes 120 \
        > build/fuzz.log 2>&1 || rc=$?
    JOB_NAME=fuzz python3 .github/failed_tests.py build
    exit "$rc"
fi
if [[ $1 == gl ]]; then
    "${admin[@]}" apt-get install -y -qq "${mesa[@]}"
    rc=0
    JAGE_REQUIRE_GLES=1 ctest --preset "$preset" --no-tests=error -j 2 --output-junit "$PWD/build/tests.xml" -R "${2:?a pattern of test names}" || rc=$?
    if (( rc != 0 )); then JOB_NAME="$preset, OpenGL ES" python3 .github/failed_tests.py build; fi
    exit "$rc"
fi
if [[ $1 == test ]]; then
    # the tests write up to 2 GB each: the linked objects make room, all but those platform.cpu_floor_plain reads
    find "build/$preset" -path "*/CMakeFiles/*.o" ! -path "*/jage_cpu_floor_*" -delete
    df -h . "${TMPDIR:-/tmp}"
    ctest --preset "$preset" --no-tests=error -j "${TEST_JOBS:-$(nproc)}" --output-junit "$PWD/build/tests.xml" "${@:2}"
    exit 0
fi

# a sanitizer maps its shadow where more random address bits than these may put a library; a container may not set them
if [[ $preset == *san || $preset == *fuzz ]]; then "${admin[@]}" sysctl -q vm.mmap_rnd_bits=28 || true; fi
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
packages=(clang lld ninja-build ccache python3-dev python3-venv python3-numpy python3-mypy glslang-tools xclip x11-xserver-utils)
# the other presets run without a graphics device, all but the tests of `gl`
case "$preset" in
    linux-clang) packages+=("${mesa[@]}") ;;
    *san | *fuzz) packages+=(libclang-rt-dev llvm) ;;
esac
"${admin[@]}" apt-get install -y -qq "${packages[@]}"
"${admin[@]}" apt-get clean
bin=$(tools/ci/cmake.sh)
export PATH="$bin:$PATH"
mkdir -p build
echo "$bin" > build/cmake-bin
export CCACHE_DIR="$PWD/.ccache" CCACHE_MAXSIZE=3G
ccache --zero-stats
report tools
# line tables name every place of a stack and leave the build a fraction of its size
release="-O2 -DNDEBUG -gline-tables-only" debug="-g -gline-tables-only"
options=(-DCMAKE_C_FLAGS_RELWITHDEBINFO="$release" -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="$release"
    -DCMAKE_C_FLAGS_DEBUG="$debug" -DCMAKE_CXX_FLAGS_DEBUG="$debug")
if [[ $1 == double ]]; then
    tools/gates/double_build.sh "$preset" "${options[@]}"
    exit 0
fi
cmake --preset "$preset" "${options[@]}"
report configure
cmake --build --preset "$preset"
ccache --show-stats
# what this build did not ask for goes, so the kept objects stay those of one build
ccache --evict-older-than "${SECONDS}s"
report build
