#!/bin/bash
# Installs the JAGE Engine (jage) this project's project.json names from a feed service on a Linux or macOS machine without jage, and the export
# packages of the platforms given as arguments (android-arm64-v8a, ...), and prints the installed jage's path. A commit as the first argument
# installs that engine instead. For a team with a JAGE feed of its own, whose games keep a copy as tools/ci/feed-engine-install.sh. Environment: JAGE_FEED_URL,
# JAGE_FEED_TOKEN, and together JAGE_FEED_CERT (PEM of the service's certificate) and JAGE_FEED_PIN (its SHA-256): the server must present that
# certificate's key. Needs bash, curl and python3. Exit 2 usage, 3 settings, 1 refused.
set -euo pipefail
umask 077

fail() { echo "feed-engine-install: $2" >&2; exit "$1"; }

engine=
if [[ ${1:-} =~ ^[0-9a-f]{7,40}(-m[0-9a-f]{12})?$ ]]; then engine=$1; shift; fi
for platform in "$@"; do
    [[ $platform =~ ^[a-z0-9]+(-[a-z0-9_]+)*$ ]] || fail 2 "an export platform is a feed's platform name (android, android-arm64-v8a), not '$platform'"
done
url=${JAGE_FEED_URL:-}
token=${JAGE_FEED_TOKEN:-}
cert=${JAGE_FEED_CERT:-}
pin=${JAGE_FEED_PIN:-}
unset JAGE_FEED_TOKEN
[ -n "$url" ] && [ -n "$token" ] || fail 3 "JAGE_FEED_URL and JAGE_FEED_TOKEN are not both set (the variable and the secret of the feed service)"
[[ $token =~ ^[0-9a-f]{64}$ ]] || fail 3 "JAGE_FEED_TOKEN is no feed token (64 lower-case hex digits)"
if { [ -n "$cert" ] && [ -z "$pin" ]; } || { [ -z "$cert" ] && [ -n "$pin" ]; }; then fail 3 "JAGE_FEED_CERT and JAGE_FEED_PIN go together: the certificate and its SHA-256"; fi
url=${url%/}
# https to any host, plain http only to a literal loopback address, as jage itself (no user part, no space, no control byte)
loopback='(127\.(25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])\.(25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])\.(25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])|\[::1\])'
host='[][A-Za-z0-9.:-]+'
path='(/[A-Za-z0-9._~/-]*)?'
if [[ $url =~ ^https://${host}${path}$ ]]; then proto='=https'
elif [[ $url =~ ^http://${loopback}(:[0-9]{1,5})?${path}$ ]]; then proto='=http'
else fail 3 "JAGE_FEED_URL is https://<host>[:<port>][/<path>], or http:// to 127.0.0.1 or [::1] only (the token would cross a network in the clear)"
fi
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) system=linux-x86_64 ;;
    Linux-aarch64 | Linux-arm64) system=linux-arm64 ;;
    Darwin-arm64) system=macos-arm64 ;;
    Darwin-x86_64) system=macos-x86_64 ;;
    *) fail 1 "no JAGE Engine is built for $(uname -s) $(uname -m)" ;;
esac
command -v curl >/dev/null || fail 3 "curl is not installed"
command -v python3 >/dev/null || fail 3 "python3 is not installed"
# the engine of project.json (manual chapter 28): its commit, or the released version where it names no commit
if [ -z "$engine" ]; then
    engine=$(python3 -X utf8 -I - "$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/project.json" <<'PY'
import json, re, sys
usage = "; name a commit as the first argument, or write the project's engine with jage project update"
try:
    engine = json.load(open(sys.argv[1], encoding="utf-8-sig")).get("engine")
except (OSError, ValueError, AttributeError) as e:
    sys.exit("%s does not read as a project: %s%s" % (sys.argv[1], e, usage))
if engine is None:
    sys.exit("%s names no engine%s" % (sys.argv[1], usage))
commit, version = (engine.get("commit"), engine.get("version")) if isinstance(engine, dict) else (None, None)
if isinstance(commit, str) and re.fullmatch(r"[0-9a-f]{7,40}(-m[0-9a-f]{12})?", commit):
    print(commit)
elif commit is None and isinstance(version, str) and re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(\+[0-9A-Za-z.-]+)?", version):
    print("version:" + version)
else:
    sys.exit("%s: engine names neither a commit of 7 to 40 lower-case hex digits nor a released version alone%s" % (sys.argv[1], usage))
PY
) || fail 2 "no engine to install (the line above)"
fi

# the temporary folder goes on every exit; a signal stops the running child at once instead of waiting for it
child=
d=$(mktemp -d "${TMPDIR:-/tmp}/jage-feed.XXXXXXXX")
cleanup() { if [ -n "$child" ]; then kill "$child" 2>/dev/null || true; fi; rm -rf "$d"; }
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
run() { "$@" & child=$!; local rc=0; wait "$child" || rc=$?; child=; return "$rc"; }

# the token only in this 0700 folder, read by curl from the file: never an argument, never in a log, removed after the last download
printf 'Authorization: Bearer %s\n' "$token" > "$d/auth"
token=
# -q first: no .curlrc; no proxy, so the token goes to the feed's host only
# curl 8.14.1 (macOS 27.3) ends with 0 after a failed transfer with --retry: a download counts when its file is there
get=(curl -q --noproxy '*' --fail --silent --show-error --proto "$proto" --max-redirs 0 --connect-timeout 10 --retry 3 -H "@$d/auth")
if [ -n "$cert" ]; then
    printf '%s\n' "$cert" > "$d/feed.pem"
    pinned=$(python3 -X utf8 -I - "$d/feed.pem" "$pin" <<'PY'
import base64, hashlib, re, sys
pem = open(sys.argv[1], encoding="ascii", errors="replace").read()
blocks = re.findall(r"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----", pem, re.S)
if len(blocks) != 1 or pem.count("-----BEGIN") != 1:
    sys.exit("JAGE_FEED_CERT holds %d certificates, not one" % len(blocks))
der = base64.b64decode("".join(blocks[0].split()))
if hashlib.sha256(der).hexdigest() != sys.argv[2].lower():
    sys.exit("JAGE_FEED_CERT is not the certificate JAGE_FEED_PIN names")

def tlv(b, at):
    """tag, start of the value, end of the element"""
    n = b[at + 1]
    if n < 0x80:
        return b[at], at + 2, at + 2 + n
    k = n & 0x7F
    size = int.from_bytes(b[at + 2:at + 2 + k], "big")
    return b[at], at + 2 + k, at + 2 + k + size

try:
    _, cert_body, _ = tlv(der, 0)
    _, at, tbs_end = tlv(der, cert_body)
    fields = []
    while at < tbs_end and len(fields) < 7:
        tag, _, end = tlv(der, at)
        fields.append((tag, at, end))
        at = end
    # version, serial, signature, issuer, validity, subject, subjectPublicKeyInfo; a v1 certificate has no version
    tag, start, end = fields[6 if fields and fields[0][0] == 0xA0 else 5]
    if tag != 0x30:
        raise ValueError
except (IndexError, ValueError):
    sys.exit("JAGE_FEED_CERT is no certificate this script can read")
print("sha256//" + base64.b64encode(hashlib.sha256(der[start:end]).digest()).decode())
PY
) || fail 3 "the certificate settings are refused (the line above)"
    # the server must present this certificate's key; on Linux the system's folder of authorities is replaced by an empty one
    get+=(--cacert "$d/feed.pem" --pinnedpubkey "$pinned")
    if [ "${system%%-*}" = linux ]; then mkdir "$d/capath"; get+=(--capath "$d/capath"); fi
fi

run "${get[@]}" --max-time 120 --max-filesize 67108864 -o "$d/view.json" "$url/v1/index" && [ -s "$d/view.json" ] || fail 1 "the feed service $url did not answer the index (curl's line above)"
pick=$(python3 -X utf8 -I - "$d/view.json" "$system" "$engine" "$@" <<'PY'
import json, re, sys
view_file, system, pin, platforms = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
try:
    view = json.load(open(view_file, encoding="utf-8"))
    rows = [(f["class"], p) for f in view["feeds"] for p in json.loads(f["index"])["packages"]]
except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
    sys.exit("the feed service answered no index view: %s" % e)
COMMIT, PLATFORM = r"[0-9a-f]{7,40}(-m[0-9a-f]{12})?", r"[a-z0-9]+(-[a-z0-9_]+)*"

def line(kind, cls, p, name):
    """every field the shell reads, checked: a value with a blank or a line break would add a field or a line"""
    if cls not in ("public", "licensed") or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._+-]*\.[a-z]{4}export", str(p.get("file"))) \
            or not re.fullmatch(r"[0-9a-f]{64}", str(p.get("sha256"))) or type(p.get("size")) is not int or p["size"] <= 0 \
            or not re.fullmatch(COMMIT if kind == "engine" else PLATFORM, str(name)):
        sys.exit("the feed's entry %r is malformed" % (p.get("file"),))
    return " ".join((kind, cls, p["file"], p["sha256"], str(p["size"]), name))

def semver(v):
    m = re.fullmatch(r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-([0-9A-Za-z.-]+))?(?:\+[0-9A-Za-z.-]+)?", str(v))
    if not m:
        return None
    pre = [(0, int(x), "") if x.isdigit() else (1, 0, x) for x in m.group(4).split(".")] if m.group(4) else None
    # SemVer precedence: a version without a pre-release ranks above every pre-release of it
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)), (1, []) if pre is None else (0, pre))

wanted = semver(pin[8:]) if pin.startswith("version:") else None
what = "version " + pin[8:] if wanted else "commit " + pin

# a commit names an entry when one is a prefix of the other: the index names 12 digits, a pin may name 40
# an engine with modules is <commit>-m<12 digits> under the system <system>-modules, and only a pin with the same modules names it
def names(commit):
    (c, _, m), (want, _, modules) = commit.partition("-m"), pin.partition("-m")
    return m == modules and (c.startswith(want) or want.startswith(c))

engines = [(c, p) for c, p in rows if isinstance(p, dict) and p.get("kind") == "engine" and isinstance(p.get("commit"), str)
           and p["commit"] and p.get("platform") == system + ("-modules" if "-m" in p["commit"] else "")]
hits = [(c, p) for c, p in engines if (semver(p.get("engine")) == wanted if wanted else names(p["commit"]))]
for _, p in hits:
    if not re.fullmatch(COMMIT, p["commit"]):
        sys.exit("the feed's entry %r is malformed" % (p.get("file"),))
commits = sorted({p["commit"] for _, p in hits})
with_modules = sorted({p["commit"] for _, p in engines if p["commit"].startswith(pin)} - set(commits))
if not commits:
    sys.exit("no %s engine of %s in the feed (a feed keeps the newest engines and those it is told to keep)%s"
             % (system, what, "; with engine modules it has %s, which its whole name installs" % with_modules[0] if with_modules else ""))
# a shortened commit an engine with modules begins with as well
if not wanted and len(commits) == 1 and len(pin) < len(commits[0]):
    commits += with_modules
if len(commits) > 1:
    sys.exit("the %s names %d engines of the feed: %s; %s" % (what, len(commits), " and ".join(commits[:2]), "name one by its commit" if wanted else "give more digits"))
cls, engine = max(hits, key=lambda h: h[1].get("sequence", 0) if type(h[1].get("sequence")) is int else 0)
print(line("engine", cls, engine, engine["commit"]))
version = semver(engine.get("engine"))
# as jage export install: a package bound to the engine's commit first, else one whose range holds its version; licensed before public
for name in platforms:
    fits = []
    for c, p in rows:
        if not isinstance(p, dict) or p.get("kind") != "export" or p.get("platform") != name or c not in ("public", "licensed"):
            continue
        r = p.get("compatible")
        if r is None:
            ok = p.get("commit") == engine["commit"]
        else:
            lo = semver(r.get("from")) if isinstance(r, dict) else None
            hi = semver(r.get("below")) if isinstance(r, dict) else None
            ok = bool(version and lo and hi and lo <= version < hi) and str(p.get("commit")).partition("-m")[2] == engine["commit"].partition("-m")[2]
        if ok:
            fits.append((r is None, c == "licensed", p.get("sequence", 0) if type(p.get("sequence")) is int else 0, c, p))
    if not fits:
        sys.exit("no %s export package for the engine %s (%r) in the feed of this account" % (name, engine["commit"], engine.get("engine")))
    *_, c, p = max(fits, key=lambda f: f[:3])
    print(line("export", c, p, name))
PY
) || fail 1 "nothing installed"

# one archive of the index into $d, its size and SHA-256 as the index names them; a transfer slower than 1 KiB/s for a minute ends
fetch() {
    run "${get[@]}" --max-filesize "$4" --max-time 1500 --speed-limit 1024 --speed-time 60 -o "$d/$2" "$url/v1/packages/$1/$2" && [ -s "$d/$2" ] \
        || fail 1 "the feed service $url did not send $2 (curl's line above)"
    python3 -X utf8 -I - "$d/$2" "$3" "$4" <<'PY' || fail 1 "nothing installed"
import hashlib, os, sys
archive, sha, size = sys.argv[1], sys.argv[2], int(sys.argv[3])
h = hashlib.sha256()
with open(archive, "rb") as f:
    for block in iter(lambda: f.read(1 << 20), b""):
        h.update(block)
if os.path.getsize(archive) != size or h.hexdigest() != sha:
    sys.exit("%s is not the archive the feed's index names (size or SHA-256 differ)" % os.path.basename(archive))
PY
}

exports=()
while read -r kind class file sha size name; do
    if [ "$kind" = engine ]; then found=$name; engine_file=$file; fetch "$class" "$file" "$sha" "$size"
    else exports+=("$file"); fetch "$class" "$file" "$sha" "$size"
    fi
done <<< "$pick"
rm -f "$d/auth"
# the engine's programs only, every path checked to stay below boot/, at most 4 GiB of them
python3 -X utf8 -I - "$d/$engine_file" "$d/boot" <<'PY' || fail 1 "nothing installed"
import os, stat, sys, zipfile
archive, boot = sys.argv[1], os.path.realpath(sys.argv[2])
with zipfile.ZipFile(archive) as z:
    programs = [i for i in z.infolist() if i.filename.startswith("engine/bin/") and not i.filename.endswith("/")]
    if sum(i.file_size for i in programs) > 4 << 30:
        sys.exit("the archive's engine/bin/ holds more than 4 GiB")
    for i in programs:
        name = i.filename
        parts = name.split("/")
        mode = i.external_attr >> 16
        if "\\" in name or any(p in ("", ".", "..") for p in parts) or stat.S_ISLNK(mode):
            sys.exit("the archive holds the entry %r, which is no plain file below engine/bin/" % name)
        target = os.path.realpath(os.path.join(boot, *parts))
        if not target.startswith(boot + os.sep):
            sys.exit("the archive's entry %r leaves the folder it is unpacked into" % name)
        os.makedirs(os.path.dirname(target), exist_ok=True)
        with z.open(i) as src, open(target, "xb") as dst:
            for block in iter(lambda: src.read(1 << 20), b""):
                dst.write(block)
        os.chmod(target, 0o755 if mode & 0o111 else 0o644)
PY
[ -x "$d/boot/engine/bin/jage" ] || fail 1 "the archive of $found holds no engine/bin/jage"
# the archive's own jage checks the package against its signed manifest with the keys it was built with and installs it as the current engine;
# what vouches for that jage itself is the index's SHA-256 over the pinned channel
run "$d/boot/engine/bin/jage" engine install --from "$d/$engine_file" --use --json > "$d/installed.json" \
    || { cat "$d/installed.json" >&2; fail 1 "jage engine install refused the archive of $found"; }
jage=$(python3 -X utf8 -I -c 'import json, os, sys; print(os.path.join(json.load(open(sys.argv[1]))["path"], "jage"))' "$d/installed.json")
# the installed engine verifies each export package's signature and its binding to the engine, and installs it
for file in ${exports[@]+"${exports[@]}"}; do
    run "$jage" export install --from "$d/$file" --json > "$d/export.json" || { cat "$d/export.json" >&2; fail 1 "jage export install refused $file"; }
done
echo "$jage"
