#!/bin/sh
# Prints the Android SDK folder of the APK test android.apk on the Linux runners (manual 28, "Android"): the build-tools and the platform
# pinned in engine/build/include/jage/build/android.hpp, downloaded once into the runner's tool directory, each archive checked against
# its pinned SHA-256 and unpacked with tools/ci/unpack_zip.py; every call checks the trees again (link count, the version in
# source.properties, the tools android.apk runs). JAGE_ANDROID_SDK_ARCHIVES names a folder with local copies of the archives instead of
# the download; their hashes are checked the same way. Using the packages accepts the Android Software Development Kit License Agreement.
set -eu
BUILD_TOOLS=36.0.0  # android::kBuildTools of engine/build/include/jage/build/android.hpp, pinned equal by tools.ci_coverage
PLATFORM=android-36  # android::kPlatform, pinned equal by tools.ci_coverage
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) TOOLS_ZIP=build-tools_r36_linux.zip; TOOLS_SHA=5d9ac77fb6ff43d9da518a337b4fcf8f9097113df531d99ccefe80ef7ce8250b ;;
    *) echo "android_sdk.sh: no pinned build-tools archive for $(uname -s) $(uname -m); install build-tools $BUILD_TOOLS with the SDK manager" >&2; exit 1 ;;
esac
PLATFORM_ZIP=platform-36_r02.zip; PLATFORM_SHA=37607369a28c5b640b3a7998868d45898ebcb777565a0e85f9acf36f29631d2e
LINKS=0  # symbolic links in either archive
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="${JAGE_CI_TOOLS:-${RUNNER_TOOL_CACHE:-$HOME/.cache}/jage-tools}"
SDK="$ROOT/android-sdk"
# <archive> <SHA-256> <folder below the SDK>: each archive holds one folder (android-16, android-36), kept under the SDK's own name
fetch() {
    [ -d "$SDK/$3" ] && return 0
    mkdir -p "$SDK/$(dirname "$3")"
    TMP=$(mktemp -d "$ROOT/.android-sdk.XXXXXX")
    trap 'rm -rf "$TMP"' EXIT
    ZIP="$TMP/$1"
    if [ -n "${JAGE_ANDROID_SDK_ARCHIVES:-}" ]; then
        ZIP="$JAGE_ANDROID_SDK_ARCHIVES/$1"
    else
        curl -fsSL --retry 3 -o "$ZIP" "https://dl.google.com/android/repository/$1"
    fi
    echo "$2  $ZIP" | sha256sum -c - >&2
    python3 -X utf8 -I "$HERE/unpack_zip.py" "$ZIP" "$TMP/tree" --links "$LINKS" >&2
    TOP=$(ls "$TMP/tree")
    [ "$(echo "$TOP" | wc -l)" -eq 1 ] || { echo "android_sdk.sh: $1 holds more than one folder" >&2; exit 1; }
    mv "$TMP/tree/$TOP" "$SDK/$3"
    rm -rf "$TMP"
}
fetch "$TOOLS_ZIP" "$TOOLS_SHA" "build-tools/$BUILD_TOOLS"
fetch "$PLATFORM_ZIP" "$PLATFORM_SHA" "platforms/$PLATFORM"
for TREE in "build-tools/$BUILD_TOOLS" "platforms/$PLATFORM"; do
    python3 -X utf8 -I "$HERE/unpack_zip.py" --check "$SDK/$TREE" --links "$LINKS" >&2
done
REVISION=$(sed -n 's/^Pkg\.Revision *= *//p' "$SDK/build-tools/$BUILD_TOOLS/source.properties")
[ "$REVISION" = "$BUILD_TOOLS" ] || { echo "android_sdk.sh: $SDK/build-tools/$BUILD_TOOLS is build-tools '$REVISION', the pin is $BUILD_TOOLS" >&2; exit 1; }
for f in "build-tools/$BUILD_TOOLS/aapt2" "build-tools/$BUILD_TOOLS/zipalign" "build-tools/$BUILD_TOOLS/lib/d8.jar" "build-tools/$BUILD_TOOLS/lib/apksigner.jar" "platforms/$PLATFORM/android.jar"; do
    [ -f "$SDK/$f" ] || { echo "android_sdk.sh: $SDK has no $f" >&2; exit 1; }
done
[ -x "$SDK/build-tools/$BUILD_TOOLS/aapt2" ] && [ -x "$SDK/build-tools/$BUILD_TOOLS/zipalign" ] || { echo "android_sdk.sh: aapt2 or zipalign of $SDK is not executable" >&2; exit 1; }
echo "$SDK"
