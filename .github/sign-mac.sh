#!/usr/bin/env bash
# The unsigned Mac archive of a release run gets its signature and Apple's ticket (workflows/release.yml, job sign; manual 01, "How a release is made").
# sign-mac.sh <version> <folder> reads the archive and its checksum in <folder> and puts the signed one with its checksum into <folder>/signed.
set +x
set -euo pipefail

VERSION=${1:-} FOLDER=${2:-}
TEAM=${APPLE_TEAM:-}
MICROSOFT=UBF8T346G9

say() { printf '%s\n' "$*"; }
die() { printf 'sign-mac: %s\n' "$*" >&2; exit 1; }
[[ $VERSION =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "the version is <major>.<minor>.<patch>, not '$VERSION'"
[ -d "$FOLDER" ] || die "name the folder of the archive"
FOLDER=$(cd "$FOLDER" && pwd)
UNSIGNED=JAGE-$VERSION-macos-unsigned.zip
SIGNED=JAGE-$VERSION-macos.zip
SECRETS=(MACOS_CERTIFICATE_P12 MACOS_CERTIFICATE_PASSWORD AC_API_KEY_P8 AC_API_KEY_ID AC_API_ISSUER_ID)
HERE=$(cd "$(dirname "$0")/.." && pwd)

WORK=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/sign-mac.XXXXXX")
KEYCHAIN=
leave() { [ -z "$KEYCHAIN" ] || security delete-keychain "$KEYCHAIN" > /dev/null 2>&1 || true; rm -rf "$WORK"; }
trap leave EXIT
trap 'exit 1' HUP INT TERM

intact() { (cd "$FOLDER" && shasum -a 256 --check --status "$UNSIGNED.sha256") || die "$UNSIGNED is not the file its checksum was taken from"; }
# $1 goes out with its checksum, as every archive of the run does
out() { mv "$1" "$FOLDER/signed/"; (cd "$FOLDER/signed" && shasum -a 256 "${1##*/}" | tee "${1##*/}.sha256"); }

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
    [[ $commit =~ ^[0-9a-f]{12} ]] && [[ $(git -C "$HERE" rev-parse HEAD) == "$commit"* ]] && [ "$(plutil -extract version raw "$about")" = "$VERSION" ] ||
        die "the engine in the archive is not version $VERSION of the commit this run builds"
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
    [[ $TEAM =~ ^[A-Z0-9]{10}$ ]] || die "the variable APPLE_TEAM is not the ten characters of the signing team"
    for name in "${SECRETS[@]}"; do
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
    unset "${SECRETS[@]}"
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
    intact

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
    out "$WORK/$SIGNED"
}

# a repository without a signing team, such as a fork: its release holds the archive as the build made it
leave_unsigned() {
    local name
    for name in "${SECRETS[@]}"; do [ -z "${!name:-}" ] || die "there is a secret $name, and no variable APPLE_TEAM says whose signature it is for"; done
    intact
    cp "$FOLDER/$UNSIGNED" "$WORK/$UNSIGNED"
    say "::warning::This repository has no variable APPLE_TEAM, so the Mac archive stays unsigned: $UNSIGNED"
    out "$WORK/$UNSIGNED"
}

[ -f "$FOLDER/$UNSIGNED" ] || die "$FOLDER holds no $UNSIGNED"
mkdir "$FOLDER/signed"
if [ -n "$TEAM" ]; then sign; else leave_unsigned; fi
