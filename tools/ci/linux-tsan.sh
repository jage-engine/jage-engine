#!/usr/bin/env bash
# The linux-tsan job in a sibling container with the seccomp profile off (manual 01, "Test presets"). Usage: tools/ci/linux-tsan.sh [ctest arguments]
# tools/ci/linux-tsan.sh --self-test runs the sibling machinery with stand-in workloads and no build.
set -euo pipefail
JOB=$(hostname)
LABEL="jage-tsan=${GITHUB_REPOSITORY:-jage}"
NAME="jage-tsan-$JOB"
# the tests' scratch in memory, as in the linux jobs of full-test.yml (manual 01, "Temp folders")
SCRATCH=/scratch:rw,exec,nosuid,size=12g
# siblings of cancelled jobs: their job container is gone or they outlived the 170 minute bound
now=$(date +%s)
for id in $(docker ps -q --filter "label=$LABEL"); do
    owner=$(docker inspect -f '{{index .Config.Labels "jage-tsan.job"}}' "$id" 2>/dev/null) || continue
    created=$(date -d "$(docker inspect -f '{{.Created}}' "$id")" +%s 2>/dev/null) || continue
    if ! docker inspect "$owner" >/dev/null 2>&1 || [ $((now - created)) -gt 10200 ]; then docker rm -f "$id" >/dev/null 2>&1 || true; fi
done
# a --rm container that stopped can still be in removal, which keeps its name taken: wait until no container of the name exists
absent() {
    for _ in $(seq 60); do
        [ -z "$(docker ps -aq --filter "name=^$NAME\$")" ] && return 0
        sleep 1
    done
    echo "linux-tsan: the container $NAME still exists after 60 seconds" >&2
    return 1
}
cleanup() { docker rm -f "$NAME" >/dev/null 2>&1 || true; absent || true; }
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
# The sibling joins the job container's PID namespace, so it sees this script by its pid and the kernel ends it with the container.
# The watchdog covers a script that dies while its container stays (the runner's post steps run in it); it reads /proc and writes nothing,
# so a loaded host cannot make a live job look dead (a heartbeat file that was not rewritten for 30 seconds ended a running job).
WATCHDOG='watchdog() { while sleep 5; do kill -0 "$JOB_PID" 2>/dev/null || { echo "linux-tsan: the job process is gone" >&2; kill -TERM $$; }; done; }; watchdog &'
# sibling <pid of the job process> <time limit> <script> [arguments]
sibling() {
    local pid=$1 limit=$2 script=$3
    shift 3
    docker run --rm --name "$NAME" --label "$LABEL" --label "jage-tsan.job=$JOB" --pid "container:$JOB" -e "JOB_PID=$pid" \
        -e JAGE_COMPILER_CACHE_REMOTE -e CCACHE_REMOTE_ONLY -e RUNNER_TEMP --security-opt seccomp=unconfined --tmpfs "$SCRATCH" --volumes-from "$JOB" -w "$PWD" ubuntu:24.04 timeout "$limit" bash -euc "$WATCHDOG
$script" bash "$@"
}

if [ "${1:-}" = "--self-test" ]; then
    # a live job that writes nothing for 40 seconds keeps its sibling (the heartbeat of the last design ended it after 30)
    out=$(sibling $$ 120 'sleep 40; echo alive' 2>&1) || true
    [[ $out == *alive* ]] || { echo "self-test: the sibling of a live job ended early: $out" >&2; exit 1; }
    # a job process that is gone while its container stays ends the sibling long before its own 600 second limit, with its workload; a loaded host takes a minute to remove it
    sleep 900 &
    victim=$!
    sibling "$victim" 600 'sleep 900' &
    sib=$!
    until [ -n "$(docker ps -q --filter "name=^$NAME\$")" ]; do sleep 1; done
    kill "$victim"
    for _ in $(seq 180); do
        if [ -z "$(docker ps -q --filter "name=^$NAME\$")" ]; then
            wait "$sib" || true
            absent || exit 1
            echo "self-test: ok"
            exit 0
        fi
        sleep 1
    done
    echo "self-test: the sibling of a dead job process is still running after 180 seconds" >&2
    exit 1
fi

absent
sibling $$ 170m '
    # the container is thrown away, so dpkg waits for no disk
    echo force-unsafe-io > /etc/dpkg/dpkg.cfg.d/unsafe-io
    apt-get update -qq
    DEBIAN_FRONTEND=noninteractive apt-get install -y -qq ca-certificates curl git clang lld ninja-build ccache python3 python3-dev python3-venv python3-numpy python3-mypy
    export PATH="$(tools/ci/cmake.sh):$PATH"
    cmake --version | head -1
    cmake --preset linux-tsan
    cmake --build --preset linux-tsan -j 10
    ccache --show-stats | head -12
    TEST_TMP=$(JAGE_TEST_TEMP_ROOT=/scratch python3 -X utf8 -I tools/ci/lane_temp.py --tag tsan) || exit 1
    mkdir -p /scratch/home
    ctest_rc=0
    env -u JAGE_USER_CACHE_DIR -u JAGE_USER_DATA_DIR HOME=/scratch/home TMPDIR="$TEST_TMP" TEMP="$TEST_TMP" TMP="$TEST_TMP" tools/ci/scratch_peak.sh /scratch ctest --preset linux-tsan -j 4 "$@" || ctest_rc=$?
    # the OpenGL ES device under the thread sanitizer: Mesa only now, so the run above is unchanged; of renderer.floor the cases that make GL devices (manual 08, "OpenGL ES device")
    DEBIAN_FRONTEND=noninteractive apt-get install -y -qq libegl1 libgles2 libegl-mesa0 libgl1-mesa-dri libvulkan1 mesa-vulkan-drivers vulkan-validationlayers
    env -u JAGE_USER_CACHE_DIR -u JAGE_USER_DATA_DIR HOME=/scratch/home TMPDIR="$TEST_TMP" TEMP="$TEST_TMP" TMP="$TEST_TMP" JAGE_REQUIRE_GLES=1 tools/ci/scratch_peak.sh /scratch ctest --preset linux-tsan -j 2 -R "^(rhi\.gles|renderer\.floor_gl)$" || ctest_rc=$?
    leak_rc=0
    python3 -X utf8 -I tools/ci/check_test_temp.py --check-dir "$TEST_TMP" || leak_rc=$?
    rm -rf "$TEST_TMP"
    [ "$ctest_rc" -eq 0 ] || exit "$ctest_rc"
    exit "$leak_rc"
' "$@"
