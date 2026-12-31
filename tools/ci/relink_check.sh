#!/usr/bin/env bash
# Relinks one executable of a built tree N times from the same objects and fails when two links differ (manual 01, "Relink check on the Mac").
# Each round moves the binary into the output folder, so ninja runs the link edge alone, and checks that ninja ran exactly one edge, a link.
# Usage: tools/ci/relink_check.sh <build directory> [target, default tests/testgame/jage_testgame_player] [rounds, default 20] [output folder]
# Exit 0 when every link gave the bytes of the first, 1 with the differing hashes otherwise, 2 on a usage or build error.
set -uo pipefail
BUILD=${1:?usage: relink_check.sh <build directory> [target] [rounds] [output folder]}
TARGET=${2:-tests/testgame/jage_testgame_player}
ROUNDS=${3:-20}
OUT=${4:-$BUILD/relink-check}
NINJA=${NINJA:-ninja}
case $OUT in /*) ;; *) OUT=$PWD/$OUT ;; esac
cd "$BUILD" || exit 2
if ! "$NINJA" "$TARGET" > /dev/null; then echo "relink_check: ninja $TARGET failed" >&2; exit 2; fi
if [ ! -f "$TARGET" ]; then echo "relink_check: $TARGET is no file of $BUILD" >&2; exit 2; fi
if [ -e "$OUT" ]; then echo "relink_check: the output folder $OUT exists; give a new one" >&2; exit 2; fi
mkdir -p "$OUT" || exit 2
first=""
differ=0
start=$(date +%s)
# the build's own link is kept as link-0; link-N is the binary of round N, the one hashes.txt names
mv "$TARGET" "$OUT/link-0" || exit 2
for round in $(seq 1 "$ROUNDS"); do
    log=$("$NINJA" "$TARGET" 2>&1) || { echo "$log" >&2; echo "relink_check: round $round: ninja $TARGET failed" >&2; exit 2; }
    # CMake's check of globbed source folders (CONFIGURE_DEPENDS) is an edge of every ninja run and builds nothing
    edges=$(printf '%s\n' "$log" | grep -E '^\[[0-9]+/[0-9]+\] ' | grep -cv '^\[[0-9]*/[0-9]*\] Re-checking globbed directories')
    if [ "$edges" != 1 ] || ! printf '%s\n' "$log" | grep -qE '^\[[0-9]+/[0-9]+\] Linking [A-Z]+ executable '"$TARGET"'$'; then
        printf '%s\n' "$log" >&2
        echo "relink_check: round $round ran $edges edges, not the one link of $TARGET: an object was built again" >&2
        exit 2
    fi
    hash=$(shasum -a 256 "$TARGET" | cut -d' ' -f1)
    echo "$hash  link-$round" >> "$OUT/hashes.txt"
    if [ -z "$first" ]; then first=$hash; elif [ "$hash" != "$first" ]; then differ=$((differ + 1)); fi
    # the last link stays in the build tree; a copy of it completes the folder
    if [ "$round" -lt "$ROUNDS" ]; then mv "$TARGET" "$OUT/link-$round" || exit 2; else cp "$TARGET" "$OUT/link-$round" || exit 2; fi
done
seconds=$(( $(date +%s) - start ))
kinds=$(cut -d' ' -f1 "$OUT/hashes.txt" | sort | uniq -c | sort -rn)
if [ "$differ" -ne 0 ]; then
    echo "relink_check: $TARGET linked to $(printf '%s\n' "$kinds" | wc -l | tr -d ' ') different binaries in $ROUNDS links from the same objects ($seconds s); the binaries are in $OUT:" >&2
    printf '%s\n' "$kinds" >&2
    exit 1
fi
echo "relink_check: $TARGET linked to the same bytes $ROUNDS times ($first, $seconds s, $((seconds / ROUNDS)) s a link)"
