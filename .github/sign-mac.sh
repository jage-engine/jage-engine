#!/usr/bin/env bash
# The Mac archive in the draft of a release gets SilentFuture's signature and Apple's ticket (workflows/sign-mac.yml; manual 01, "How a release is made").
# sign-mac.sh load|sign|put <tag> <folder>. Only sign sees a secret, and it starts nothing of the engine.
set +x
set -euo pipefail

STEP=${1:-} TAG=${2:-} FOLDER=${3:-}
TEAM=N557ZQA77N
MICROSOFT=UBF8T346G9

say() { printf '%s\n' "$*"; }
die() { printf 'sign-mac: %s\n' "$*" >&2; exit 1; }
[[ $TAG =~ ^v([0-9]+\.[0-9]+\.[0-9]+)$ ]] || die "the tag is v<major>.<minor>.<patch>, not '$TAG'"
VERSION=${BASH_REMATCH[1]}
[ -n "$FOLDER" ] || die "name a folder"
mkdir -p "$FOLDER"
FOLDER=$(cd "$FOLDER" && pwd)
UNSIGNED=JAGE-$VERSION-macos-unsigned.zip
SIGNED=JAGE-$VERSION-macos.zip
HERE=$(cd "$(dirname "$0")/.." && pwd)

WORK=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/sign-mac.XXXXXX")
KEYCHAIN=
leave() { [ -z "$KEYCHAIN" ] || security delete-keychain "$KEYCHAIN" > /dev/null 2>&1 || true; rm -rf "$WORK"; }
trap leave EXIT
trap 'exit 1' HUP INT TERM

sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
sum_of() { awk -v name="$2" 'NF == 2 && $2 == name { rows++; sum = $1 } END { if (rows == 1) print sum }' "$1"; }
is_draft() { [ "$(gh release view "$TAG" --repo "$GITHUB_REPOSITORY" --json isDraft --jq .isDraft)" = true ] || die "the release $TAG is public already: its files stay as they are"; }

# the unsigned archive out of the draft, and GitHub's statement that the release run of this tag made it
load() {
    local commit
    is_draft
    gh release download "$TAG" --repo "$GITHUB_REPOSITORY" --dir "$FOLDER" --clobber --pattern "$UNSIGNED" --pattern SHA256SUMS --pattern attestation.json ||
        die "the draft $TAG does not hold $UNSIGNED, SHA256SUMS and attestation.json. An archive that is signed already is not signed again"
    [ "$(sha256 "$FOLDER/$UNSIGNED")" = "$(sum_of "$FOLDER/SHA256SUMS" "$UNSIGNED")" ] || die "$UNSIGNED is not the file SHA256SUMS names"
    commit=$(gh api "repos/$GITHUB_REPOSITORY/commits/$TAG" --jq .sha)
    gh attestation verify "$FOLDER/$UNSIGNED" --repo "$GITHUB_REPOSITORY" --bundle "$FOLDER/attestation.json" --deny-self-hosted-runners \
        --signer-workflow "$GITHUB_REPOSITORY/.github/workflows/release.yml" --source-digest "$commit" --source-ref "refs/tags/$TAG"
    printf '%s\n' "$commit" > "$FOLDER/commit"
    say "$UNSIGNED is the file the release run of $TAG made from $commit"
}

developer_id() { printf 'anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.6] exists and certificate leaf[field.1.2.840.113635.100.6.1.13] exists and certificate leaf[subject.OU] = "%s"' "$1"; }
signed_by() { codesign --verify --strict -R="$(developer_id "$1")" "$2" 2> /dev/null; }
hardened() { codesign --display --verbose=2 "$1" 2>&1 | grep 'flags=.*runtime' > /dev/null; }
said() { grep -i -m1 error "$WORK/said" || tail -1 "$WORK/said"; }

# every program and library below $1, found by its first bytes
programs() { find "$1" -type f -print0 | perl -0ne 'chomp; open(F, "<", $_) or die; binmode F; read F, $b, 8; print "$_\n" if $b =~ /^\xcf\xfa\xed\xfe|^\xca\xfe\xba\xbe\0\0\0[\0-\x13]/'; }

# the programs inside the NuGet packages of the engine, as lines of package, name in it and file, taken out below $1
packed_programs() {
    local package names name
    find "$APP" -name '*.nupkg' -type f | sort | while IFS= read -r package; do
        names=$(python3 -X utf8 -I "$HERE/tools/ci/nupkg_programs.py" take "$package" "$1/${package##*/}") || exit 1
        while IFS= read -r name; do [ -z "$name" ] || printf '%s\t%s\t%s\n' "$package" "$name" "$1/${package##*/}/$name"; done <<< "$names"
    done
}

right_engine() {
    local about=$APP/Contents/Resources/engine/share/jage/engine.json commit
    commit=$(plutil -extract commit raw "$about")
    [[ $commit =~ ^[0-9a-f]{12} ]] && [[ $(cat "$FOLDER/commit") == "$commit"* ]] && [ "$(plutil -extract version raw "$about")" = "$VERSION" ] ||
        die "the engine in the archive is not version $VERSION of the commit the tag names"
}

signatures_hold() {
    local file package name
    codesign --verify --deep --strict -R="$(developer_id $TEAM)" "$APP" 2> "$WORK/said" || die "the app's signature: $(said)"
    while IFS= read -r file; do
        signed_by $TEAM "$file" || signed_by $MICROSOFT "$file" || die "${file#"$APP/"} carries neither our signature nor Microsoft's"
    done < <(programs "$APP")
    rm -rf "$WORK/look"
    packed_programs "$WORK/look" > "$WORK/packed" || die "the NuGet packages of the engine cannot be read"
    while IFS=$'\t' read -r package name file; do
        { signed_by $TEAM "$file" || signed_by $MICROSOFT "$file"; } && hardened "$file" || die "$name in ${package##*/} has no signature Apple accepts"
    done < "$WORK/packed"
}

# The certificate goes into a keychain of this run alone, and the values leave the environment before any other program starts.
take_secrets() {
    local password name
    for name in MACOS_CERTIFICATE_P12 MACOS_CERTIFICATE_PASSWORD AC_API_KEY_P8 AC_API_KEY_ID AC_API_ISSUER_ID; do
        [ -n "${!name:-}" ] || die "the environment release-signing has no secret $name"
    done
    (umask 077; printf '%s' "$MACOS_CERTIFICATE_P12" | base64 --decode > "$WORK/certificate.p12"; printf '%s' "$AC_API_KEY_P8" | base64 --decode > "$WORK/notary.p8")
    LOGIN=(--key "$WORK/notary.p8" --key-id "$AC_API_KEY_ID" --issuer "$AC_API_ISSUER_ID")
    password=$(openssl rand -hex 24)
    KEYCHAIN=$WORK/signing.keychain-db
    security create-keychain -p "$password" "$KEYCHAIN"
    security set-keychain-settings -lut 21600 "$KEYCHAIN"
    security unlock-keychain -p "$password" "$KEYCHAIN"
    security import "$WORK/certificate.p12" -P "$MACOS_CERTIFICATE_PASSWORD" -T /usr/bin/codesign -f pkcs12 -k "$KEYCHAIN" > /dev/null 2> "$WORK/said" || die "the certificate was not taken: $(said)"
    rm -f "$WORK/certificate.p12"
    security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$password" "$KEYCHAIN" > /dev/null
    security list-keychains -d user -s "$KEYCHAIN" login.keychain-db
    unset MACOS_CERTIFICATE_P12 MACOS_CERTIFICATE_PASSWORD AC_API_KEY_P8 AC_API_KEY_ID AC_API_ISSUER_ID
    IDENTITY=$(security find-identity -v -p codesigning "$KEYCHAIN" | grep "\"Developer ID Application: .*($TEAM)\"" | awk '{ print $2 }' | sort -u || true)
    [ "$(printf '%s' "$IDENTITY" | grep -c .)" -eq 1 ] || die "the keychain holds not exactly one valid Developer ID Application certificate of team $TEAM"
    xcrun notarytool history "${LOGIN[@]}" --output-format json > /dev/null 2> "$WORK/said" || die "Apple does not take the login: $(said)"
}

entitlements() {
    local key
    ALLOW=(--entitlements "$WORK/entitlements.plist")
    plutil -create xml1 "$WORK/entitlements.plist"
    for key in "$@"; do plutil -insert "${key//./\\.}" -bool true "$WORK/entitlements.plist"; done
}

sign() {
    local engine bundle main file name package microsoft=0 ours=() id status
    # what the hardened runtime has to allow: .NET compiles while it runs, its libraries are Microsoft's, and macOS asks the app for the microphone
    local jit=com.apple.security.cs.allow-jit libraries=com.apple.security.cs.disable-library-validation microphone=com.apple.security.device.audio-input
    take_secrets

    say "Unpacking $UNSIGNED"
    ditto -x -k "$FOLDER/$UNSIGNED" "$WORK/app"
    APP=$WORK/app/JAGE.app
    engine=$APP/Contents/Resources/engine
    [ "$(ls -A "$WORK/app")" = JAGE.app ] && [ -f "$APP/Contents/Info.plist" ] && [ -f "$engine/bin/jage" ] && [ -f "${engine%/*}/engine-parts.json" ] || die "$UNSIGNED does not hold a whole JAGE.app"
    [ ! -e "$engine/jage-export.json" ] || die "the engine still holds jage-export.json, whose hashes are wrong after the signing"
    right_engine
    bundle=$(plutil -extract CFBundleIdentifier raw "$APP/Contents/Info.plist")
    main=$APP/Contents/MacOS/$(plutil -extract CFBundleExecutable raw "$APP/Contents/Info.plist")
    programs "$APP" > "$WORK/programs"
    grep -qxF "$main" "$WORK/programs" || die "the start program ${main##*/} is no Mach-O program"
    xattr -cr "$APP"

    while IFS= read -r file; do
        [ "$file" != "$main" ] || continue
        if signed_by $MICROSOFT "$file"; then microsoft=$((microsoft + 1)); continue; fi
        case $file in */dotnet/*) die "${file#"$APP/"} is a file of .NET without Microsoft's signature" ;; esac
        name=${file##*/}
        case $name in jage) entitlements $jit $libraries $microphone ;; jage-player) entitlements $jit $libraries ;; *) ALLOW=() ;; esac
        # an ad hoc signature first: the one call below takes identifier and entitlements from it
        codesign --force --sign - --identifier "$bundle.${name%.dylib}" ${ALLOW[@]+"${ALLOW[@]}"} "$file" 2> /dev/null || die "${file#"$APP/"} takes no signature"
        ours+=("$file")
    done < "$WORK/programs"

    # Apple opens NuGet packages too and wants the hardened runtime of every program there, which Microsoft's ilc lacks
    packed_programs "$WORK/packages" > "$WORK/packed" || die "the NuGet packages of the engine cannot be read"
    : > "$WORK/put"
    while IFS=$'\t' read -r package name file; do
        ! hardened "$file" || continue
        signed_by $MICROSOFT "$file" || die "$name in ${package##*/} is a program without Microsoft's signature"
        entitlements $libraries
        codesign --force --sign - --identifier "$bundle.${name##*/}" "${ALLOW[@]}" "$file" 2> /dev/null || die "$name in ${package##*/} takes no signature"
        ours+=("$file")
        printf '%s\t%s\n' "$package" "$name" >> "$WORK/put"
    done < "$WORK/packed"

    say "Signing ${#ours[@]} programs and libraries, $(grep -c . "$WORK/put" || true) of them in NuGet packages ($microsoft of Microsoft's stay as they are), then the app"
    [ "${#ours[@]}" -eq 0 ] || codesign --force --options runtime --timestamp --preserve-metadata=identifier,entitlements --keychain "$KEYCHAIN" --sign "$IDENTITY" "${ours[@]}" 2> "$WORK/said" || die "codesign: $(said)"
    while IFS=$'\t' read -r package name; do
        python3 -X utf8 -I "$HERE/tools/ci/nupkg_programs.py" put "$package" "$WORK/packages/${package##*/}" "$name" || die "$name was not put back into ${package##*/}"
    done < "$WORK/put"
    if [ "${main##*/}" = jage ]; then entitlements $jit $libraries $microphone; else entitlements $microphone; fi
    codesign --force --options runtime --timestamp "${ALLOW[@]}" --keychain "$KEYCHAIN" --sign "$IDENTITY" "$APP" 2> "$WORK/said" || die "codesign: $(said)"
    signatures_hold

    say "Sending it to Apple"
    ditto -c -k --norsrc --noextattr --keepParent "$APP" "$WORK/sent.zip"
    xcrun notarytool submit "$WORK/sent.zip" "${LOGIN[@]}" --output-format json > "$WORK/id" 2> "$WORK/said" || die "notarytool: $(said)"
    id=$(plutil -extract id raw "$WORK/id")
    say "Waiting for Apple, submission $id"
    xcrun notarytool wait "$id" "${LOGIN[@]}" --timeout 90m --output-format json > /dev/null 2>&1 || true
    status=$(xcrun notarytool info "$id" "${LOGIN[@]}" --output-format json 2> "$WORK/said" | plutil -extract status raw - 2> /dev/null || true)
    if [ "$status" != Accepted ]; then
        xcrun notarytool log "$id" "${LOGIN[@]}" "$WORK/answer.json" > /dev/null 2>&1 && grep -E '"(path|message)"' "$WORK/answer.json" >&2 || true
        die "Apple did not accept it: ${status:-no answer yet}"
    fi
    rm -f "$WORK/notary.p8"
    xcrun stapler staple -q "$APP" || die "the ticket was not stapled"

    say "Looking at the archive as a downloaded file"
    ditto -c -k --norsrc --noextattr --keepParent "$APP" "$WORK/$SIGNED"
    ditto -x -k "$WORK/$SIGNED" "$WORK/check"
    APP=$WORK/check/JAGE.app
    right_engine
    signatures_hold
    xcrun stapler validate -q "$APP" || die "no ticket is stapled to the app"
    codesign --verify --strict --check-notarization -R='notarized' "$APP" 2> "$WORK/said" || die "macOS sees no notarisation: $(said)"
    if spctl --status 2>&1 | grep -q enabled; then
        xattr -wr com.apple.quarantine "0081;$(printf %x "$(date +%s)");Safari;$(uuidgen)" "$APP"
        spctl --assess --type execute --verbose "$APP" 2> "$WORK/said" && grep -q 'source=Notarized Developer ID' "$WORK/said" || die "Gatekeeper refuses it: $(said)"
    else
        say "Gatekeeper is off on this machine, so it was not asked"
    fi
    mkdir -p "$FOLDER/signed"
    mv "$WORK/$SIGNED" "$FOLDER/signed/$SIGNED"
    say "$(sha256 "$FOLDER/signed/$SIGNED")  $SIGNED"
}

# The signed archive and the renewed list go in before the unsigned one goes out, so a run that breaks off can be done again.
put() {
    local file=$FOLDER/signed/$SIGNED old new
    [ -f "$file" ] || die "no $SIGNED"
    is_draft
    gh release download "$TAG" --repo "$GITHUB_REPOSITORY" --dir "$WORK" --pattern SHA256SUMS
    old=$(sum_of "$WORK/SHA256SUMS" "$UNSIGNED") new=$(sha256 "$file")
    [ -n "$old" ] && [ "$old" = "$(sum_of "$FOLDER/SHA256SUMS" "$UNSIGNED")" ] || die "the draft holds another Mac archive than the one that was signed"
    mkdir "$WORK/renewed"
    awk -v old="$UNSIGNED" -v row="$new  $SIGNED" '$2 == old { print row; next } { print }' "$WORK/SHA256SUMS" > "$WORK/renewed/SHA256SUMS"
    gh release upload "$TAG" "$file" --repo "$GITHUB_REPOSITORY" --clobber
    gh release upload "$TAG" "$WORK/renewed/SHA256SUMS" --repo "$GITHUB_REPOSITORY" --clobber
    gh release delete-asset "$TAG" "$UNSIGNED" --repo "$GITHUB_REPOSITORY" --yes
    cat "$WORK/renewed/SHA256SUMS"
}

case $STEP in load|sign|put) "$STEP" ;; *) die "the step is load, sign or put, not '$STEP'" ;; esac
