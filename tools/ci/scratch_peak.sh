#!/usr/bin/env bash
# Runs a command while it reads the used size of a mount every 2 seconds, then prints "scratch peak: <n> MiB of <mount>"
# and exits with the command's status (manual 01, "Temp folders"). Usage: tools/ci/scratch_peak.sh <mount> <command> [arguments]
set -uo pipefail
MOUNT=${1:?usage: scratch_peak.sh <mount> <command> [arguments]}
shift
[ "$#" -gt 0 ] || { echo "usage: scratch_peak.sh <mount> <command> [arguments]" >&2; exit 2; }
peak=0
# df reads the mount's counters and writes nothing
sample() { local u; u=$(df -k --output=used "$MOUNT" 2>/dev/null | tail -n 1 | tr -d ' '); if [[ $u =~ ^[0-9]+$ ]] && [ "$u" -gt "$peak" ]; then peak=$u; fi; }
"$@" &
command_pid=$!
while kill -0 "$command_pid" 2>/dev/null; do
    sample
    sleep 2
done
rc=0
wait "$command_pid" || rc=$?
sample
echo "scratch peak: $((peak / 1024)) MiB of $MOUNT"
exit "$rc"
