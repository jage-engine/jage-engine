#!/bin/sh
# Prints the path of the pinned Chrome for Testing, the browser of tools/ci/web_run.mjs (manual 01, "Web"): the headless shell on Linux x86-64,
# the full browser on macOS arm64, where the headless shell runs no page on Metal (159.0.8154.112 on a Mac mini, 2026-12-19: no console line
# in 240 s, the full browser ran rhi.reference_webgpu in 3 s). The archive is downloaded once into the tool directory and checked against its
# pinned SHA-256 (computed on the host; none is published). JAGE_CHROME_ARCHIVE names a local copy instead of the download; its hash is checked the same way.
set -eu
VERSION=159.0.8154.112  # Stable of Chrome for Testing's last-known-good-versions-with-downloads.json, read 2026-12-18
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) PLATFORM=linux64; NAME=chrome-headless-shell; SHA=698e182d4e1144476a76e1453057a7cd8b4a5532270ff8813942df620b02a802; BIN=chrome-headless-shell ;;
    Darwin-arm64) PLATFORM=mac-arm64; NAME=chrome; SHA=5e17989f49537c43cc79c976d395f59fdae24d3e5c819922fd7ead662d9ad743; BIN="Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing" ;;
    *) echo "chrome_for_testing.sh: no pinned Chrome for Testing for $(uname -s) $(uname -m); the browser runs are on Linux x86-64 and macOS arm64" >&2; exit 1 ;;
esac
# macOS before 14 has no sha256sum
sha256_check() { if command -v sha256sum >/dev/null 2>&1; then sha256sum -c - >&2; else shasum -a 256 -c - >&2; fi; }
ROOT="${JAGE_CI_TOOLS:-${RUNNER_TOOL_CACHE:-$HOME/.cache}/jage-tools}"
DIR="$ROOT/$NAME-$VERSION"
if [ ! -d "$DIR" ]; then
    mkdir -p "$ROOT"
    TMP=$(mktemp -d "$ROOT/.chrome.XXXXXX")
    trap 'rm -rf "$TMP"' EXIT
    ARCHIVE="${JAGE_CHROME_ARCHIVE:-$TMP/$NAME.zip}"
    if [ -z "${JAGE_CHROME_ARCHIVE:-}" ]; then
        curl -fsSL --retry 3 -o "$ARCHIVE" "https://storage.googleapis.com/chrome-for-testing-public/$VERSION/$PLATFORM/$NAME-$PLATFORM.zip"
    fi
    echo "$SHA  $ARCHIVE" | sha256_check
    mkdir "$TMP/tree"
    unzip -q "$ARCHIVE" -d "$TMP/tree"
    mv "$TMP/tree/$NAME-$PLATFORM" "$DIR"
fi
FOUND=$("$DIR/$BIN" --version 2>/dev/null | tr -d '\r' || true)
case "$FOUND" in
    *" $VERSION"*) ;;
    *) echo "chrome_for_testing.sh: $DIR/$BIN reports '$FOUND', the pin is $VERSION (missing system libraries: the Linux shell needs libnss3, libgbm1 and libasound2)" >&2; exit 1 ;;
esac
echo "$DIR/$BIN"
