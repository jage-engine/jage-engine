#!/bin/sh
# Prints the JDK folder (JAVA_HOME) of the APK test android.apk on the Linux runners (manual 28, "Android"): the Eclipse Temurin build
# android::kJdk of engine/build/include/jage/build/android.hpp names, downloaded once into the runner's tool directory, its archive checked
# against the pinned size and SHA-256 (the linux-x64 row of engine/build/src/modules/android_tool_pins.inc) and unpacked with tar; every call
# checks the release file's version keys and starts java and javac again. JAGE_ANDROID_JDK_ARCHIVES names a folder with a local copy of the
# archive instead of the download; its size and hash are checked the same way. The JDK is GPLv2 with the Classpath Exception.
set -eu
JDK=25.0.5.1+2  # android::kJdk, pinned equal by tools.ci_coverage
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) JDK_TAR=OpenJDK25U-jdk_x64_linux_hotspot_25.0.5.1_2.tar.gz; JDK_SIZE=141362230; JDK_SHA=760f91b22c3efc9bd1b64ff950598231be82928cc807e30691a0e7a2995a62c0 ;;
    *) echo "android_jdk.sh: no pinned JDK archive for $(uname -s) $(uname -m); set JAVA_HOME to a JDK 17 or newer" >&2; exit 1 ;;
esac
URL="https://github.com/adoptium/temurin25-binaries/releases/download/jdk-25.0.5.1%2B2/$JDK_TAR"
ROOT="${JAGE_CI_TOOLS:-${RUNNER_TOOL_CACHE:-$HOME/.cache}/jage-tools}"
DIR="$ROOT/jdk/temurin-$JDK"
if [ ! -d "$DIR" ]; then
    mkdir -p "$ROOT/jdk"
    TMP=$(mktemp -d "$ROOT/.jdk.XXXXXX")
    trap 'rm -rf "$TMP"' EXIT
    TAR="$TMP/$JDK_TAR"
    if [ -n "${JAGE_ANDROID_JDK_ARCHIVES:-}" ]; then
        TAR="$JAGE_ANDROID_JDK_ARCHIVES/$JDK_TAR"
    else
        curl -fsSL --retry 3 -o "$TAR" "$URL"
    fi
    SIZE=$(wc -c < "$TAR" | tr -d ' ')
    [ "$SIZE" = "$JDK_SIZE" ] || { echo "android_jdk.sh: $TAR has $SIZE bytes, the pin is $JDK_SIZE" >&2; exit 1; }
    echo "$JDK_SHA  $TAR" | sha256sum -c - >&2
    mkdir "$TMP/tree"
    tar -xzf "$TAR" -C "$TMP/tree" --no-same-owner
    TOP=$(ls "$TMP/tree")
    [ "$(echo "$TOP" | wc -l)" -eq 1 ] || { echo "android_jdk.sh: $JDK_TAR holds more than one folder" >&2; exit 1; }
    mv "$TMP/tree/$TOP" "$DIR"
    rm -rf "$TMP"
fi
JAVA_VERSION=$(sed -n 's/^JAVA_VERSION="\(.*\)"$/\1/p' "$DIR/release")
SEMANTIC_VERSION=$(sed -n 's/^SEMANTIC_VERSION="\(.*\)"$/\1/p' "$DIR/release")
[ "$JAVA_VERSION" = "${JDK%%+*}" ] && [ "$SEMANTIC_VERSION" = "$JDK" ] || { echo "android_jdk.sh: $DIR/release says JAVA_VERSION '$JAVA_VERSION' and SEMANTIC_VERSION '$SEMANTIC_VERSION', the pin is $JDK" >&2; exit 1; }
for TOOL in java javac; do
    "$DIR/bin/$TOOL" -version >/dev/null 2>&1 || { echo "android_jdk.sh: $DIR/bin/$TOOL does not start" >&2; exit 1; }
done
[ -x "$DIR/bin/keytool" ] || { echo "android_jdk.sh: $DIR has no keytool" >&2; exit 1; }
echo "$DIR"
