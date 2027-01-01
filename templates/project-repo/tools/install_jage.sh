#!/bin/bash
# Installs the released JAGE that project.json names on a Linux machine and prints the folder of its programs; with --version it prints version=<version> alone.
# The release's archive stays in ~/.cache/jage-release. Needs bash, curl, tar with xz, and sha256sum.
set -euo pipefail

releases=https://github.com/jage-engine/jage-engine/releases/download
fail() { echo "install_jage: $*" >&2; exit 1; }
way="open the project in a released JAGE, or run jage project update there, and commit project.json"

game=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
[ -f "$game/project.json" ] || fail "$game holds no project.json: this script belongs into the folder tools of a game's project"
[[ $(< "$game/project.json") =~ \"engine\"[[:space:]]*:[[:space:]]*\{([^}]*)\} ]] || fail "project.json names no engine: $way"
[[ ${BASH_REMATCH[1]} =~ \"version\"[[:space:]]*:[[:space:]]*\"([^\"]*)\" ]] || fail "the engine in project.json has no version: $way"
version=${BASH_REMATCH[1]}
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || fail "project.json names JAGE $version, which is no release: $way"
if [ "${1:-}" = --version ]; then echo "version=$version"; exit 0; fi
[ "$(uname -sm)" = "Linux x86_64" ] || fail "this script installs JAGE for Linux on x86_64, and this machine is $(uname -sm)"

archive=JAGE-$version-linux.tar.xz
keep=$HOME/.cache/jage-release
mkdir -p "$keep"
cd "$keep"
trap 'rm -f "$keep/$archive.part" "$keep/SHA256SUMS"' EXIT

# a file of the release under the name $2
fetch() {
    local code
    code=$(curl -sSL --retry 3 --proto '=https' -o "$2" -w '%{http_code}' "$releases/v$version/$1") || fail "$1 of JAGE $version did not arrive (curl's line above): run it again"
    [ "$code" != 404 ] || fail "github.com/jage-engine/jage-engine has no release $version: $way"
    [ "$code" = 200 ] || fail "github.com answered $code for $1 of JAGE $version: run it again"
}
fetch SHA256SUMS SHA256SUMS
sum=$(sed -n "s/^\([0-9a-f]\{64\}\)  $archive\$/\1/p" SHA256SUMS)
[ -n "$sum" ] || fail "the release $version has no $archive"
released() { [ -f "$1" ] && echo "$sum  $1" | sha256sum --check --status; }
if ! released "$archive"; then
    fetch "$archive" "$archive.part"
    released "$archive.part" || fail "the $archive that arrived is not the released one, its SHA-256 is another: nothing was unpacked"
    mv "$archive.part" "$archive"
fi

to=$(mktemp -d "${RUNNER_TEMP:-/tmp}/jage-$version-XXXXXX")
tar -xJf "$archive" -C "$to" --no-same-owner JAGE/engine
bin=$to/JAGE/engine/bin
# an engine somebody built has the version of a release and a commit of its own
[[ $("$bin/jage" project status --project "$game" --json) == *'"allowed": true'* ]] || fail "project.json names another build of JAGE $version than the released one: $way"
echo "$bin"
