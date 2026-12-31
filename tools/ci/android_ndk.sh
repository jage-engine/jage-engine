#!/bin/sh
# Prints the directory of the pinned Android NDK for the preset android-arm64 on the Linux runners (manual 01, "Android"): downloaded once
# into the runner's tool directory, checked against the pinned SHA-256 and unpacked with its symbolic links by tools/ci/unpack_zip.py;
# every call checks the tree again (link count, no dangling link, the version in source.properties). JAGE_ANDROID_NDK_ARCHIVE names a
# local copy of the archive instead of the download; its hash is checked the same way.
set -eu
VERSION=30.0.16248370  # JAGE_ANDROID_NDK_VERSION of cmake/JageAndroidToolchain.cmake, pinned equal by tools.ci_coverage
RELEASE=r30
LINKS=39  # symbolic links in the archive, three of them relative with `..` inside the NDK
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) NAME="android-ndk-$RELEASE-linux.zip"; SHA=753611f410d002cfcd3f3dc2ef49aad532089d3180b436c060a90bf0fcb64df2 ;;
    *) echo "android_ndk.sh: no pinned NDK archive for $(uname -s) $(uname -m); install NDK $VERSION with the SDK manager" >&2; exit 1 ;;
esac
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="${JAGE_CI_TOOLS:-${RUNNER_TOOL_CACHE:-$HOME/.cache}/jage-tools}"
DIR="$ROOT/android-ndk-$RELEASE"
if [ ! -d "$DIR" ]; then
    mkdir -p "$ROOT"
    TMP=$(mktemp -d "$ROOT/.android-ndk.XXXXXX")
    trap 'rm -rf "$TMP"' EXIT
    ZIP="${JAGE_ANDROID_NDK_ARCHIVE:-$TMP/$NAME}"
    if [ -z "${JAGE_ANDROID_NDK_ARCHIVE:-}" ]; then
        curl -fsSL --retry 3 -o "$ZIP" "https://dl.google.com/android/repository/$NAME"
    fi
    echo "$SHA  $ZIP" | sha256sum -c - >&2
    python3 -X utf8 -I "$HERE/unpack_zip.py" "$ZIP" "$TMP/tree" --links "$LINKS" >&2
    mv "$TMP/tree/android-ndk-$RELEASE" "$DIR"
fi
python3 -X utf8 -I "$HERE/unpack_zip.py" --check "$DIR" --links "$LINKS" >&2
REVISION=$(sed -n 's/^Pkg\.BaseRevision *= *//p' "$DIR/source.properties")
if [ "$REVISION" != "$VERSION" ]; then
    echo "android_ndk.sh: $DIR is NDK '$REVISION', the pin is $VERSION" >&2
    exit 1
fi
echo "$DIR"
