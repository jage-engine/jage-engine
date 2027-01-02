#!/usr/bin/env bash
# A phone's player on a machine of GitHub's, Android on Ubuntu 24.04 and iOS on a Mac with Xcode (manual 01, "How a release is made" and "Each pull request"):
# phones.sh release <preset> <version>: as release_archive.py hands it to the engines. phones.sh compile <preset>: that it builds, warnings as errors
set -euo pipefail
preset=${2:?android-arm64, android-arm32 or ios-arm64}

if [[ $(uname -s) == Linux ]]; then
    admin=()
    if (( EUID != 0 )); then admin=(sudo); fi
    # a machine of GitHub promises 14 GB: the image's own SDKs, which nothing here uses, make room
    if [[ ${RUNNER_ENVIRONMENT:-} == github-hosted ]]; then
        "${admin[@]}" rm -rf /usr/local/lib/android /usr/share/dotnet /opt/ghc /usr/local/.ghcup
    fi
    # the programs the build runs itself are compiled for this machine, the player by the pinned NDK
    tools/ci/steam-runtime/tries.sh "${admin[@]}" apt-get update -qq
    tools/ci/steam-runtime/tries.sh "${admin[@]}" apt-get install -y -qq ninja-build clang lld
    PATH="$(tools/ci/cmake.sh):$PATH"
    ANDROID_NDK_ROOT=$(tools/ci/android_ndk.sh)
    export PATH ANDROID_NDK_ROOT
else
    xcodebuild -version
fi
df -h .

case "$1" in
    release) python3 tools/ci/release_archive.py player out "$preset" "${3:?the version}" ;;
    compile)
        # no debug information: it takes half the disk and finds nothing
        cmake --preset "$preset" -DJAGE_COMPILER_CACHE=off -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O2 -DNDEBUG" -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O2 -DNDEBUG"
        cmake --build --preset "$preset" --target jage_player_runtime ;;
    *) echo "usage: phones.sh release <preset> <version> | compile <preset>" >&2; exit 2 ;;
esac
df -h .
