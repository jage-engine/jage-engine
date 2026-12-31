#!/bin/sh
# Prints the bundletool jar (JAGE_BUNDLETOOL) of the bundle test android.aab on the Linux runners (manual 28, "Android store bundle"): the release
# android::kBundletool of engine/build/include/jage/build/android.hpp names, downloaded once into the runner's tool directory and checked against the
# pinned size and SHA-256 (the bundletool row of engine/build/src/modules/android_tool_pins.inc); every call hashes the cached jar again and starts it.
# JAGE_ANDROID_BUNDLETOOL_ARCHIVES names a folder with a local copy of the jar instead of the download. bundletool is Apache-2.0.
# The night's android job does not call it: its first download (32 MB) into the runner cache waits for the owner's download window.
set -eu
BUNDLETOOL=1.18.3  # android::kBundletool, pinned equal by tools.ci_coverage
JAR=bundletool-all-1.18.3.jar; JAR_SIZE=32520401; JAR_SHA=a099cfa1543f55593bc2ed16a70a7c67fe54b1747bb7301f37fdfd6d91028e29
URL="https://github.com/google/bundletool/releases/download/$BUNDLETOOL/$JAR"
ROOT="${JAGE_CI_TOOLS:-${RUNNER_TOOL_CACHE:-$HOME/.cache}/jage-tools}"
DIR="$ROOT/bundletool/$BUNDLETOOL"
if [ ! -f "$DIR/$JAR" ]; then
    mkdir -p "$ROOT/bundletool"
    TMP=$(mktemp -d "$ROOT/.bundletool.XXXXXX")
    trap 'rm -rf "$TMP"' EXIT
    if [ -n "${JAGE_ANDROID_BUNDLETOOL_ARCHIVES:-}" ]; then
        cp "$JAGE_ANDROID_BUNDLETOOL_ARCHIVES/$JAR" "$TMP/$JAR"
    else
        curl -fsSL --retry 3 -o "$TMP/$JAR" "$URL"
    fi
    SIZE=$(wc -c < "$TMP/$JAR" | tr -d ' ')
    [ "$SIZE" = "$JAR_SIZE" ] || { echo "android_bundletool.sh: $JAR has $SIZE bytes, the pin is $JAR_SIZE" >&2; exit 1; }
    echo "$JAR_SHA  $TMP/$JAR" | sha256sum -c - >&2
    mkdir -p "$DIR"
    mv "$TMP/$JAR" "$DIR/$JAR"
    rm -rf "$TMP"
fi
echo "$JAR_SHA  $DIR/$JAR" | sha256sum -c - >/dev/null 2>&1 || { echo "android_bundletool.sh: the cached $DIR/$JAR is not the pinned jar: remove $DIR" >&2; exit 1; }
"${JAVA_HOME:+$JAVA_HOME/bin/}java" -jar "$DIR/$JAR" version >/dev/null 2>&1 || { echo "android_bundletool.sh: $DIR/$JAR does not start under java" >&2; exit 1; }
echo "$DIR/$JAR"
