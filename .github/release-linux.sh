#!/usr/bin/env bash
# The Linux job of release.yml on Ubuntu 24.04 with Docker: `tools` before the build of the archive.
set -euo pipefail
image=${JAGE_STEAM_RUNTIME_IMAGE:?the name of the toolchain image}
runtime=tools/ci/steam-runtime
base=$(sed -n 's/^FROM //p' "$runtime/Dockerfile")
admin=()
if (( EUID != 0 )); then admin=(sudo); fi
free_gb() { df -Pk . | awk 'NR == 2 {print int($4 * 1024 / 1e9)}'; }

case "${1:-}" in
    tools)
        df -h .
        # a machine of GitHub promises 14 GB: the image's own SDKs, which nothing here uses, make room for the build
        if [[ ${RUNNER_ENVIRONMENT:-} == github-hosted ]]; then
            "${admin[@]}" rm -rf /usr/local/lib/android /usr/share/dotnet /opt/ghc /usr/local/.ghcup
        fi
        # Clang links a game's code, Mesa's software driver draws it
        "$runtime/tries.sh" "${admin[@]}" apt-get update -qq
        "$runtime/tries.sh" "${admin[@]}" apt-get install -y -qq clang lld libvulkan1 mesa-vulkan-drivers
        # the shipped engine is compiled in Valve's Steam Runtime with the versions toolchain.sh pins; a download that does not give them ends the job here
        if ! docker image inspect "$image" >/dev/null 2>&1; then
            # the image takes 6.2 GB and the build beside it 5.4 GB
            free=$(free_gb)
            if (( free < 13 )); then
                echo "release: $free GB are free, and the Linux archive needs 13 GB for its toolchain image and its build: make room and start it again" >&2
                exit 1
            fi
            "$runtime/tries.sh" docker pull --quiet "$base"
            docker build --tag "$image" "$runtime"
        fi
        df -h . ;;
    *) echo "usage: release-linux.sh tools" >&2; exit 2 ;;
esac
