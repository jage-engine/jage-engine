#!/bin/sh
# The compiler cache of the macOS jobs (manual 01 "Compiler cache"): a pinned ccache release
# installed once into the runner's tool directory (JAGE_CI_TOOLS) and checked against the pinned SHA-256, and a cache directory
# with a size bound in the same directory. Nothing is written anywhere else.
#   tools/ci/ccache.sh            prints the directory that holds `ccache` (like tools/ci/blender.sh)
#   tools/ci/ccache.sh --github   appends that directory to $GITHUB_PATH and CCACHE_DIR, CCACHE_MAXSIZE and JAGE_CCACHE_COMPILERCHECK=version
#                                 to $GITHUB_ENV and zeroes the statistics, so the next steps of the job find the tool and
#                                 cmake/JageCompilerCache.cmake puts it in front of the compiler; it also sets JAGE_DEPS_DIR to the
#                                 dependency folder in that directory, where every pinned dependency is fetched once per version
#                                 (cmake/JageOptions.cmake takes it as the default, manual 01 "Dependency downloads")
# The CMake side is not set here: JAGE_COMPILER_CACHE=auto finds ccache on the PATH and sets the launcher with CCACHE_BASEDIR, CCACHE_NOHASHDIR
# and CCACHE_COMPILERCHECK=content, which keep the keys free of the checkout's absolute path and the objects as the uncached build's (double_build.sh).
# The presets and the dev Macs are unchanged: a Mac that does not run this script compiles with whatever ccache its own PATH has.
# JAGE_CI_TOOLS is the tool root and has no default: the job or the runner sets it; JAGE_CCACHE_MAXSIZE the bound of the cache (default 40G).
set -eu
VERSION=4.14.2
# the universal binary of the official release (x86_64 and arm64, only system libraries); the archive is signed with minisign
# (public key RWQX7yXbBedVfI4PNx6FLdFXu9GHUFsr28s4BVGxm4BeybtnX3P06saF, ccache.dev/download.html), the pin is the hash of the verified file
NAME="ccache-$VERSION-darwin.tar.gz"
SHA=cf240009630b605b775c7c5c7b7105a3b196c79f31af322c1557969aa28003fc
if [ "$(uname -s)" != Darwin ]; then echo "ccache.sh: the pinned build is the macOS one; the Linux and Windows jobs use their own tools" >&2; exit 1; fi
ROOT="${JAGE_CI_TOOLS:?ccache.sh needs JAGE_CI_TOOLS, the folder of the runner for its tools, caches and dependencies}"
# a volume that is not mounted must not turn into a folder on the internal disk
case "$ROOT" in
    /Volumes/*) VOLUME=${ROOT#/Volumes/}; VOLUME="/Volumes/${VOLUME%%/*}"
        if ! mount | grep -qF " on $VOLUME ("; then echo "ccache.sh: $VOLUME is not mounted" >&2; exit 1; fi ;;
esac
DIR="$ROOT/ccache/$VERSION"
CACHE="$ROOT/ccache/cache"
DEPS="$ROOT/deps"
MAXSIZE="${JAGE_CCACHE_MAXSIZE:-40G}"
if [ ! -x "$DIR/ccache" ]; then
    # the scratch directory is below the root too: nothing lands elsewhere, and the move below is a rename
    mkdir -p "$ROOT/ccache"
    TMP=$(mktemp -d "$ROOT/ccache/tmp.XXXXXX")
    trap 'rm -rf "$TMP"' EXIT
    curl -fsSL --retry 3 -o "$TMP/$NAME" "https://github.com/ccache/ccache/releases/download/v$VERSION/$NAME"
    echo "$SHA  $TMP/$NAME" | shasum -a 256 -c - >&2
    mkdir -p "$TMP/x"
    tar -xzf "$TMP/$NAME" -C "$TMP/x" --strip-components 1
    # the rename is atomic: a job that is cancelled during the unpack leaves no half-installed tool for the next one
    rm -rf "$DIR"
    mv "$TMP/x" "$DIR"
fi
mkdir -p "$CACHE" "$DEPS"
if [ "${1:-}" = --github ]; then
    : "${GITHUB_PATH:?--github needs GITHUB_PATH}" "${GITHUB_ENV:?--github needs GITHUB_ENV}"
    echo "$DIR" >> "$GITHUB_PATH"
    # the compiler is Apple's xcrun shim, whose bytes do not change with Xcode: the cache identifies it by the version CMake detects (cmake/JageCompilerCache.cmake)
    { echo "CCACHE_DIR=$CACHE"; echo "CCACHE_MAXSIZE=$MAXSIZE"; echo "JAGE_CCACHE_COMPILERCHECK=version"; echo "JAGE_DEPS_DIR=$DEPS"; } >> "$GITHUB_ENV"
    CCACHE_DIR="$CACHE" "$DIR/ccache" --zero-stats > /dev/null
    echo "ccache $("$DIR/ccache" --version | head -1 | sed 's/ccache version //'), cache $CACHE, at most $MAXSIZE; dependencies $DEPS ($(du -sh "$DEPS" | cut -f1))" >&2
else
    echo "$DIR"
fi
