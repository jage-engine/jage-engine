#!/usr/bin/env bash
# Determinism gate: the same commit built twice yields byte-identical binaries, the second time without a compiler cache hit.
set -euo pipefail
preset="${1:?usage: double_build.sh <configure-preset> [options of cmake]}"
root="$(cd "$(dirname "$0")/../.." && pwd)"
for n in 1 2; do
    rm -rf "$root/build/$preset"
    cmake --preset "$preset" "${@:2}" >/dev/null
    # the first build takes what the compiler cache holds (the shared one included), the second compiles every object afresh
    if [ "$n" = 2 ]; then CCACHE_RECACHE=1 cmake --build --preset "$preset" >/dev/null; else cmake --build --preset "$preset" >/dev/null; fi
    (cd "$root/build/$preset" && find . -type f \( -name 'jage' -o -name 'jage.exe' -o -name '*.a' -o -name '*.lib' -o -name '_jage.*.so' \
        -o -name '_jage.*.pyd' -o -name 'jage_generated*.[ch]pp' -o -name '*.pyi' \
        -o -name '*.g.cs' -o -name 'Jage.Runtime.dll' -o -name 'Jage.Testing.dll' -o -name 'RunnerFixture.dll' -o -name 'TestGame.dll' -o -name 'jage_testgame_player*' \) -print0 \
        | sort -z | xargs -0 shasum -a 256) > "$root/build/double-build-$n.sha256"
done
if diff -u "$root/build/double-build-1.sha256" "$root/build/double-build-2.sha256"; then
    echo "double build: identical"
else
    echo "double build: artefacts differ between two builds of the same commit"; exit 1
fi
