#!/usr/bin/env bash
# Runs a command in the toolchain image of the shipped Linux engine (Dockerfile beside this file; manual 28, "Linux clients"), in the same folder
# under the same path: a CI job's container shares its volumes, on a Linux machine the folder is mounted. The image is pinned by its id and
# never pulled or built here: a daemon without it fails at once (manual 01, "Steam Runtime images"). JAGE_STEAM_RUNTIME_IMAGE names another one, built from
# the Dockerfile. What the command writes belongs to the caller.
# Usage: tools/ci/steam-runtime/run.sh <command> [arguments]
set -euo pipefail
IMAGE=${JAGE_STEAM_RUNTIME_IMAGE:-sha256:45a62b485a4acab31c4a7d3e45e42a92c1ebf6877826486af1d9a8bd9dbb716e}
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "steam-runtime: the image $IMAGE is not loaded into this docker daemon; nothing is downloaded: load it as manual 01, \"Steam Runtime images\", says" >&2
    exit 1
fi
if [ -f /.dockerenv ]; then FOLDERS=(--volumes-from "$(hostname)"); else FOLDERS=(--volume "$PWD:$PWD"); fi
CALLER=()
if [ "$(id -u)" != 0 ]; then CALLER=(--user "$(id -u):$(id -g)" --env HOME=/tmp --env JAGE_USER_CACHE_DIR= --env JAGE_USER_DATA_DIR=); fi
DEPS=()
if [ -n "${JAGE_DEPS_DIR:-}" ]; then
    DEPS=(--env "JAGE_DEPS_DIR=$JAGE_DEPS_DIR")
    [ -f /.dockerenv ] || FOLDERS+=(--volume "$JAGE_DEPS_DIR:$JAGE_DEPS_DIR")
fi
exec docker run --rm --init --pull never "${FOLDERS[@]}" ${CALLER[@]+"${CALLER[@]}"} ${DEPS[@]+"${DEPS[@]}"} --workdir "$PWD" "$IMAGE" "$@"
