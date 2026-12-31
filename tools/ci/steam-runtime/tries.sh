#!/usr/bin/env bash
# Runs a command that downloads something, up to three times, with a pause after a failure (JAGE_TRIES_PAUSE seconds, 30). Usage: tries.sh <command> [arguments]
set -uo pipefail
for try in 1 2 3; do
    "$@" && exit 0
    code=$?
    echo "tries: try $try of 3 ended with exit $code: ${*:0:3}" >&2
    [ "$try" = 3 ] || sleep "${JAGE_TRIES_PAUSE:-30}"
done
exit "$code"
