#!/bin/sh
# Prints the folder of the pinned Emscripten SDK for the preset web-wasm on Linux x86-64 and macOS arm64 (manual 01, "Web"): the release's
# wasm-binaries archive (Clang, wasm-ld, Binaryen, Emscripten with its system libraries) and Node, each downloaded once into
# the tool directory and checked against its pinned SHA-256. Every call checks the tree again (Emscripten's revision file and
# Node's version) and writes install/emscripten/.emscripten with the folder's current path, so a tree mounted elsewhere works.
# JAGE_EMSCRIPTEN_ARCHIVE and JAGE_NODE_ARCHIVE name local copies instead of the downloads; their hashes are checked the same way.
set -eu
VERSION=7.0.5  # JAGE_EMSCRIPTEN_VERSION of cmake/JageWebToolchain.cmake, pinned equal by tools.ci_coverage
RELEASE=0c579737e35d4ae5609d3984dbda51ac113f7dff  # the release's build of emscripten-releases, emsdk's emscripten-releases-tags.json
REVISION=8a4769663e53a3b44b1da03809cb079b45e032a4  # emscripten-revision.txt of that build
NODE=26.15.1
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) PLATFORM=linux; FILE=wasm-binaries.tar.xz; SHA=7f9040402eddaa48a673ba1d4268a83b3271222fe6534d7d579f8607e715ebd0; NODE_NAME="node-v$NODE-linux-x64"; NODE_SHA=382e7f8a496c242fcfa2063d23d7904cb5b0629a6cb059e26548f047511e41ae ;;
    Darwin-arm64) PLATFORM=mac; FILE=wasm-binaries-arm64.tar.xz; SHA=a62346f3b926c82133d6ffea9c82b79532e6ba26de3c3a99bc61dbeb74e3dbbc; NODE_NAME="node-v$NODE-darwin-arm64"; NODE_SHA=6c0bb15defe2f5ce840456c1fbb47a9e53a5783ae6a6da0014b73bb81f0d2d20 ;;
    *) echo "emscripten_sdk.sh: no pinned Emscripten archive for $(uname -s) $(uname -m); web-wasm builds on Linux x86-64 and macOS arm64" >&2; exit 1 ;;
esac
# macOS before 14 has no sha256sum
sha256_check() { if command -v sha256sum >/dev/null 2>&1; then sha256sum -c - >&2; else shasum -a 256 -c - >&2; fi; }
ROOT="${JAGE_CI_TOOLS:-${RUNNER_TOOL_CACHE:-$HOME/.cache}/jage-tools}"
DIR="$ROOT/emscripten-$VERSION"
if [ ! -d "$DIR" ]; then
    mkdir -p "$ROOT"
    TMP=$(mktemp -d "$ROOT/.emscripten.XXXXXX")
    trap 'rm -rf "$TMP"' EXIT
    ARCHIVE="${JAGE_EMSCRIPTEN_ARCHIVE:-$TMP/$FILE}"
    if [ -z "${JAGE_EMSCRIPTEN_ARCHIVE:-}" ]; then
        curl -fsSL --retry 3 -o "$ARCHIVE" "https://storage.googleapis.com/webassembly/emscripten-releases-builds/$PLATFORM/$RELEASE/$FILE"
    fi
    echo "$SHA  $ARCHIVE" | sha256_check
    NODE_ARCHIVE="${JAGE_NODE_ARCHIVE:-$TMP/$NODE_NAME.tar.xz}"
    if [ -z "${JAGE_NODE_ARCHIVE:-}" ]; then
        curl -fsSL --retry 3 -o "$NODE_ARCHIVE" "https://nodejs.org/dist/v$NODE/$NODE_NAME.tar.xz"
    fi
    echo "$NODE_SHA  $NODE_ARCHIVE" | sha256_check
    mkdir "$TMP/tree"
    tar -xJf "$ARCHIVE" -C "$TMP/tree"
    tar -xJf "$NODE_ARCHIVE" -C "$TMP/tree"
    mv "$TMP/tree/$NODE_NAME" "$TMP/tree/node"
    mv "$TMP/tree" "$DIR"
fi
FOUND=$(tr -d '"\r\n ' < "$DIR/install/emscripten/emscripten-revision.txt")
if [ "$FOUND" != "$REVISION" ]; then
    echo "emscripten_sdk.sh: $DIR is Emscripten revision '$FOUND', the pin is $VERSION ($REVISION)" >&2
    exit 1
fi
NODE_FOUND=$("$DIR/node/bin/node" --version)
if [ "$NODE_FOUND" != "v$NODE" ]; then
    echo "emscripten_sdk.sh: $DIR holds Node '$NODE_FOUND', the pin is v$NODE" >&2
    exit 1
fi
CONFIG="$DIR/install/emscripten/.emscripten"
printf "LLVM_ROOT = '%s'\nBINARYEN_ROOT = '%s'\nNODE_JS = '%s'\nCACHE = '%s'\n" "$DIR/install/bin" "$DIR/install" "$DIR/node/bin/node" "$DIR/install/emscripten/cache" > "$CONFIG.tmp"
mv "$CONFIG.tmp" "$CONFIG"
echo "$DIR"
