#!/bin/sh
# Reproduces slangc_output.txt: every entry of prototype.slang through Slang's uniformity validation.
# usage: run.sh <path to slangc of the pinned release, build/_deps/slang-2026.19/bin/slangc>
cd "$(dirname "$0")" || exit 1
for e in fsA fsB fsC fsD fsE fsF; do
  echo "== $e"
  "$1" prototype.slang -target metal -entry "$e" -stage fragment -validate-uniformity -o /dev/null 2>&1
  echo "exit $?"
done
