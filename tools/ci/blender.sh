#!/bin/sh
# Prints the directory holding the `blender` executable of a pinned Blender 4.5 LTS on the Linux and macOS runners,
# downloaded once into the runner's tool directory and checked against the pinned SHA-256 (manual 10, "Blender bridge test").
set -eu
VERSION=4.5.15
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) NAME="blender-$VERSION-linux-x64.tar.xz"; SHA=0d2b8bb2efe97e6c8eb57de6b7322f8800e1984e3125b60decca5f6771e4773e ;;
    Darwin-arm64) NAME="blender-$VERSION-macos-arm64.dmg"; SHA=bfbc0bda099d1ab7aef0992a584f872f58bed9bb491210ad45f9ca071aa2e688 ;;
    Darwin-x86_64) NAME="blender-$VERSION-macos-x64.dmg"; SHA=3801a97619292a012ede0e855ee705ae872a680474845297b777254f7f21ed78 ;;
    *) echo "blender.sh: no pinned Blender build for $(uname -s) $(uname -m)" >&2; exit 1 ;;
esac
ROOT="${JAGE_CI_TOOLS:-${RUNNER_TOOL_CACHE:-$HOME/.cache}/jage-tools}"
DIR="$ROOT/blender-$VERSION"
if [ "$(uname -s)" = Darwin ]; then BIN="$DIR/Blender.app/Contents/MacOS"; else BIN="$DIR"; fi
if [ ! -x "$BIN/blender" ] && [ ! -x "$BIN/Blender" ]; then
    TMP=$(mktemp -d)
    trap 'rm -rf "$TMP"' EXIT
    curl -fsSL --retry 3 -o "$TMP/$NAME" "https://download.blender.org/release/Blender4.5/$NAME"
    if command -v sha256sum >/dev/null; then echo "$SHA  $TMP/$NAME" | sha256sum -c - >&2; else echo "$SHA  $TMP/$NAME" | shasum -a 256 -c - >&2; fi
    rm -rf "$DIR"
    mkdir -p "$DIR"
    if [ "$(uname -s)" = Darwin ]; then
        MOUNT="$TMP/mount"
        mkdir -p "$MOUNT"
        hdiutil attach -nobrowse -readonly -mountpoint "$MOUNT" "$TMP/$NAME" >/dev/null
        cp -R "$MOUNT/Blender.app" "$DIR/"
        hdiutil detach "$MOUNT" >/dev/null
    else
        tar -xJf "$TMP/$NAME" -C "$DIR" --strip-components 1
    fi
fi
# macOS names the executable Blender; the test and CMake look for `blender`
if [ ! -e "$BIN/blender" ] && [ -x "$BIN/Blender" ]; then ln -s Blender "$BIN/blender"; fi
echo "$BIN"
