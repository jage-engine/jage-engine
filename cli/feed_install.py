"""cli.feed_engine_install: the game templates' tools/ci/feed-engine-install.sh against a local jage feed-server (manual 28, "Feeds a user reads").
Usage: feed_install.py <jage> <jage-launcher> <templates folder> <stand-in engine>.

Two engine packages of commits that share seven digits in a folder feed, served over plain http on loopback to an account with a throwaway token,
and over TLS through a relay with the throwaway certificates of cli/feed_install_tls (feed.pem the feed's, other.pem another server's, issued.pem
one the feed's key signed): the install of an 8-digit and of a 40-digit pin with the installed jage answering, an export package beside the
engine by its range and not the one bound to another engine, a platform without a package for the engine, a changed export package refused by
the installed jage, the ambiguous prefix, an unknown commit, a wrong and a missing token, a network address over http, a certificate its pin
does not name, a pin without its certificate, two certificates, the pinned server over TLS, another server's certificate, one the feed's
certificate issued and another server the system's authorities trust (a CApath of curl's default, as /etc/ssl/certs), the same servers with
the engine's own client (on Linux also an authority of the system, a system without authorities and one without OpenSSL 3), a proxy in the
environment and in .curlrc that sees nothing, an entry whose commit adds a line, an archive changed in the feed, an entry that leaves engine/bin/
and a link entry, SIGTERM during a download; the token in no argument of curl and in no environment of a child, no output and no audit line, its
file gone before the archive's jage runs; no temporary folder left; every template carries the same script."""
import base64
import hashlib
import json
import os
import pathlib
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import threading
import time
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

jage = os.path.abspath(sys.argv[1])
launcher = os.path.abspath(sys.argv[2])
templates = pathlib.Path(sys.argv[3])
standin = os.path.abspath(sys.argv[4])
script = templates / "game" / "tools" / "ci" / "feed-engine-install.sh"
tls = pathlib.Path(__file__).resolve().parent / "feed_install_tls"
findings = []
FIRST, SECOND = "a1b2c3d4e5f6", "a1b2c3d9ff00"
# an engine with engine modules, as core::engine_key names it
MODULES = "c3d4e5f6a7b8-m0123456789ab"
SECOND_MODULES = SECOND + "-m0123456789ab"


def check(ok, what):
    if not ok:
        findings.append(what)
    return ok


def jage_run(env, *args):
    r = subprocess.run([jage, *args], env=env, capture_output=True, text=True, timeout=300)
    check(r.returncode == 0, f"jage {' '.join(args)}: exit {r.returncode}\n{r.stdout}{r.stderr}")
    return r


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def make_engine(folder, commit, version, system, record):
    """What cmake --install writes, in small: bin/jage hands every call to the jage under test (and records a token file beside the script's
    unpacked copy, <temp>/boot/engine/bin/jage) as the compiled stand-in engine with its bin/standin-forward.cfg, the launcher, the identity."""
    (folder / "bin").mkdir(parents=True)
    (folder / "share/jage").mkdir(parents=True)
    program = folder / "bin/jage"
    shutil.copyfile(standin, program)
    program.chmod(0o755)
    (folder / "bin/standin-forward.cfg").write_text(f"program={jage}\nrecord={record}\n")
    shutil.copyfile(launcher, folder / "bin/jage-launcher")
    (folder / "bin/jage-launcher").chmod(0o755)
    (folder / "share/jage/engine.json").write_text(json.dumps({"format": "jage-engine", "version": version, "commit": commit, "platform": system.split("-")[0],
                                                               "system": system, "profile": "editor",
                                                               "modules": [{"name": "sea", "version": "1.0.0", "commit": "a" * 12}] if "-m" in commit else []}) + "\n")


def add_entry(feed, archive, commit, system, version):
    """An entry the service serves without a signature check: the script reads the index as the service sends it."""
    index = json.loads((feed / "index.json").read_text())
    data = archive.read_bytes()
    index["packages"].append({"file": archive.name, "kind": "engine", "platform": system, "class": "public", "engine": version, "commit": commit,
                              "sequence": 90 + len(index["packages"]), "size": len(data), "sha256": hashlib.sha256(data).hexdigest()})
    (feed / "index.json").write_text(json.dumps(index))


class Relay:
    """TLS on loopback with one certificate, every connection relayed to the plain feed service"""

    def __init__(self, name, upstream):
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(str(tls / f"{name}.pem"), str(tls / f"{name}.key"))
        self.upstream = upstream
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        try:
            s = self.ctx.wrap_socket(c, server_side=True)
        except (ssl.SSLError, OSError):
            c.close()
            return
        u = socket.create_connection(("127.0.0.1", self.upstream))

        def pump(a, b):
            try:
                while True:
                    data = a.recv(65536)
                    if not data:
                        break
                    b.sendall(data)
            except OSError:
                pass
            for x in (a, b):
                try:
                    x.close()
                except OSError:
                    pass
        threading.Thread(target=pump, args=(u, s), daemon=True).start()
        pump(s, u)

    def close(self):
        self.sock.close()


class Listener:
    """a port that counts its connections and either closes them (a proxy that must see nothing) or holds them (a server that never answers)"""

    def __init__(self, hold):
        self.hold, self.count, self.held = hold, 0, []
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            self.count += 1
            if self.hold:
                self.held.append(c)
            else:
                c.close()

    def close(self):
        for c in self.held:
            c.close()
        self.sock.close()


def pem_der(pem):
    return base64.b64decode("".join(pem.split("-----BEGIN CERTIFICATE-----")[1].split("-----END CERTIFICATE-----")[0].split()))


def main():
    if os.name == "nt":
        print("cli.feed_engine_install: the script installs on Linux and macOS; skipped on Windows")
        return 0
    if not check(shutil.which("curl") is not None, "curl is not on PATH"):
        return report()
    for t in sorted(p for p in templates.iterdir() if (p / "template.json").exists()):
        copy = t / "tools" / "ci" / "feed-engine-install.sh"
        check(copy.exists() and copy.read_bytes() == script.read_bytes(), f"{copy} is not the game template's script")
        flow = t / ".forgejo" / "workflows" / "jage.yml"
        check(flow.exists() and flow.read_bytes() == (templates / "game" / ".forgejo" / "workflows" / "jage.yml").read_bytes(), f"{flow} is not the game template's workflow")
    flow = (templates / "game" / ".forgejo" / "workflows" / "jage.yml").read_text()
    check("bash tools/ci/feed-engine-install.sh)" in flow and "${{ secrets.JAGE_FEED_TOKEN }}" in flow and "JAGE_ENGINE_COMMIT" not in flow,
          "the template's workflow does not install the engine of project.json with the script and the organisation secret")
    # the machine contract, not the version text a person reads
    engine = json.loads(subprocess.run([jage, "contract", "--json"], capture_output=True, text=True, timeout=60).stdout)["engine"]
    version, system = engine["version"], engine["system"]

    with temp_dir("feed-install") as tmp:
        env = {k: v for k, v in os.environ.items() if not k.startswith(("JAGE_FEED_", "JAGE_EXPORT_")) and k.lower() not in ("http_proxy", "https_proxy", "all_proxy", "no_proxy")}
        env["JAGE_EXPORT_HOME"] = str(tmp / "pack-home")
        feed, state = tmp / "feed", tmp / "state"
        record = tmp / "curl.calls"
        for commit in (FIRST, SECOND, MODULES, SECOND_MODULES):
            make_engine(tmp / commit, commit, version, system, record)
            jage_run(env, "engine", "pack", "--root", str(tmp / commit), "--feed", str(feed))
        # export packages: android-arm64-v8a by a range holding this version and bound to the other engine, linux by a range that holds no version here
        for tag, platform, abi, commit, compatible in (("ranged", "android", "arm64-v8a", FIRST, f"{version}..9.0.0"), ("bound", "android", "arm64-v8a", SECOND, None),
                                                       ("future", "linux", "", FIRST, "9.0.0..10.0.0")):
            runtime = tmp / f"runtime-{tag}"
            runtime.mkdir()
            rt = {"platform": platform, "commit": commit, "graphics": "none"}
            if abi:
                rt["abi"] = abi
            (runtime / "runtime.json").write_text(json.dumps(rt) + "\n")
            (runtime / "marker.txt").write_text(f"{tag}\n")
            jage_run(env, "export", "pack", "--runtime", str(runtime), "--feed", str(feed), *(["--compatible", compatible] if compatible else []))
        jage_run(env, "feed-server", "account", "add", "game-ci", "--state", str(state), "--by", "test")
        jage_run(env, "feed-server", "account", "grant", "game-ci", "public", "--state", str(state), "--by", "test")
        jage_run(env, "feed-server", "account", "token", "game-ci", "--state", str(state), "--by", "test", "--out", str(tmp / "token"))
        token = (tmp / "token").read_text().strip()
        if not check(len(token) == 64, "the account's token is no 64 hex digits"):
            return report()

        # curl's arguments and whether its environment holds the token, recorded by a shim before the real curl
        shims = tmp / "shims"
        shims.mkdir()
        # FEED_TEST_SYSTEM_CAPATH stands for the system's folder of authorities: curl's default CApath, which an explicit --capath replaces
        real_curl = shutil.which("curl")
        (shims / "curl").write_text(f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{record}"\nenv | grep -q "^JAGE_FEED_TOKEN=" && echo TOKEN-IN-ENV >> "{record}"\n'
                                    f'if [ -n "${{FEED_TEST_SYSTEM_CAPATH:-}}" ]; then first=$1; shift; exec "{real_curl}" "$first" --capath "$FEED_TEST_SYSTEM_CAPATH" "$@"; fi\n'
                                    f'exec "{real_curl}" "$@"\n')
        (shims / "curl").chmod(0o755)
        scratch = tmp / "scratch"
        scratch.mkdir()

        def serve(folder):
            port = free_port()
            return port, subprocess.Popen([jage, "feed-server", "serve", "--state", str(state), "--feed", f"public={folder}", "--port", str(port)], env=env,
                                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

        def answers(port):
            end = time.time() + 30
            while time.time() < end:
                try:
                    socket.create_connection(("127.0.0.1", port), 1).close()
                    return
                except OSError:
                    time.sleep(0.1)

        port, server = serve(feed)
        try:
            answers(port)
            url = f"http://127.0.0.1:{port}"
            # every case carries the certificate settings, as the workflow does from the organisation's variables
            cert = (tls / "feed.pem").read_text()
            cert_pin = hashlib.sha256(pem_der(cert)).hexdigest()

            def install(pin, home, code, *, feed_token=token, feed_url=url, extra=None, script=script):
                e = dict(env, PATH=f"{shims}:{env.get('PATH', '/usr/bin:/bin')}", TMPDIR=str(scratch), JAGE_EXPORT_HOME=str(tmp / home),
                         JAGE_FEED_URL=feed_url, JAGE_FEED_CERT=cert, JAGE_FEED_PIN=cert_pin)
                e.update(extra or {})
                e = {k: v for k, v in e.items() if v is not None}
                if feed_token:
                    e["JAGE_FEED_TOKEN"] = feed_token
                try:
                    r = subprocess.run(["bash", str(script), *pin], env=e, capture_output=True, text=True, timeout=180)
                except subprocess.TimeoutExpired as t:
                    r = subprocess.CompletedProcess(t.cmd, -1, str(t.stdout or ""), "timed out after 180 s")
                check(r.returncode == code, f"feed-engine-install.sh {' '.join(pin)}: exit {r.returncode}, expected {code}\n{r.stdout}{r.stderr}")
                check(token not in r.stdout + r.stderr, f"feed-engine-install.sh {' '.join(pin)} printed the token")
                check(not list(scratch.iterdir()), f"feed-engine-install.sh {' '.join(pin)} left {[p.name for p in scratch.iterdir()]} in TMPDIR")
                return r

            # an 8-digit pin: the installed engine's launcher path, and the jage behind it answers
            r = install([FIRST[:8]], "home-a", 0)
            path = r.stdout.strip()
            check(path == str(tmp / "home-a" / "current" / "bin" / "jage"), f"the script printed {path!r}, not the current engine's jage")
            if os.path.exists(path):
                v = subprocess.run([path, "version"], env=env, capture_output=True, text=True, timeout=60)
                check(v.returncode == 0 and v.stdout.startswith("JAGE Engine "), f"the installed jage did not answer: {v.stdout}{v.stderr}")
            check((tmp / "home-a" / FIRST / "engine" / "share/jage/engine.json").exists(), "the engine of the 8-digit pin is not installed")
            # an engine with modules by its whole name; the commit alone names the one without them, which this feed does not have
            install([MODULES], "home-m", 0)
            check((tmp / "home-m" / MODULES / "engine").exists(), "the pin of an engine with modules did not install it")
            r = install([MODULES.partition("-m")[0]], "home-c", 1)
            check(f"no {system} engine of commit" in r.stderr and MODULES in r.stderr, f"a pin without the modules: {r.stderr}")
            r = install([SECOND[:8]], "home-c", 1)
            check("names 2 engines" in r.stderr and f"{SECOND} and {SECOND_MODULES}" in r.stderr, f"a shortened commit of an engine and the one with modules: {r.stderr}")
            # the commit of an engine beside the newer one with modules takes the engine without them
            install([SECOND], "home-s", 0)
            check((tmp / "home-s" / SECOND / "engine").exists() and not (tmp / "home-s" / SECOND_MODULES).exists(), "the commit did not install the engine without modules")
            r = install([MODULES, "android-arm64-v8a"], "home-c", 1)
            check("no android-arm64-v8a export package for the engine" in r.stderr, f"a range of engines without modules: {r.stderr}")
            # without a commit the script of a project installs the engine its project.json names, by commit or by a released version alone
            game = tmp / "game"
            (game / "tools" / "ci").mkdir(parents=True)
            own = game / "tools" / "ci" / "feed-engine-install.sh"
            shutil.copyfile(script, own)

            def pinned(engine, home, code, *platforms):
                (game / "project.json").write_text(json.dumps({"version": 1, "name": "Game", **({"engine": engine} if engine else {})}))
                return install(platforms, home, code, script=own)

            pinned({"version": version, "commit": FIRST, "revision": 7}, "home-j", 0, "android-arm64-v8a")
            check((tmp / "home-j" / FIRST / "engine").exists() and any((tmp / "home-j").glob("*/android-arm64-v8a/runtime/marker.txt")), "the commit of project.json did not install its engine and the export package")
            kept = (feed / "index.json").read_text()
            released = json.loads(kept)
            next(e for e in released["packages"] if e["kind"] == "engine" and e["commit"] == SECOND)["engine"] = "7.1.0"
            (feed / "index.json").write_text(json.dumps(released))
            pinned({"version": "7.1.0"}, "home-k", 0)
            check((tmp / "home-k" / SECOND / "engine").exists(), "the released version of project.json did not install its engine")
            (feed / "index.json").write_text(kept)
            r = pinned({"version": "7.2.0"}, "home-c", 1)
            check(f"no {system} engine of version 7.2.0" in r.stderr, f"a version no feed holds: {r.stderr}")
            check("jage project update" in pinned(None, "home-c", 2).stderr, "a project without an engine is not told how it gets one")
            pinned({"version": "0.1.0-dev"}, "home-c", 2)
            # a 40-digit pin names the 12 digits of the index
            install([FIRST + "0123456789abcdef0123456789ab"], "home-b", 0)
            check((tmp / "home-b" / FIRST / "engine").exists(), "the 40-digit pin did not install its engine")
            # the engine and an export package: the one whose range holds the engine's version, not the one bound to another engine
            install([FIRST[:8], "android-arm64-v8a"], "home-x", 0)
            markers = [m.read_text() for m in (tmp / "home-x").glob("*/android-arm64-v8a/runtime/marker.txt")]
            check(markers == ["ranged\n"], f"the installed android-arm64-v8a runtime is {markers}, not the ranged package")
            r = install([FIRST[:8], "linux"], "home-c", 1)
            check("no linux export package for the engine " + FIRST in r.stderr, f"a platform the feed holds no package of for this engine: {r.stderr}")
            install([FIRST[:8], "Android"], "home-c", 2)
            # refusals
            r = install([FIRST[:7]], "home-c", 1)
            check("names 2 engines" in r.stderr and FIRST in r.stderr and SECOND in r.stderr, f"an ambiguous prefix: {r.stderr}")
            r = install(["deadbee"], "home-c", 1)
            check(f"no {system} engine of commit deadbee" in r.stderr, f"an unknown commit: {r.stderr}")
            r = install([FIRST], "home-c", 1, feed_token="0" * 64)
            check("did not answer the index" in r.stderr, f"a wrong token: {r.stderr}")
            r = install([FIRST], "home-c", 3, feed_token="")
            check("JAGE_FEED_TOKEN" in r.stderr, f"no token: {r.stderr}")
            r = install([FIRST], "home-c", 3, feed_url=f"http://10.0.0.1:{port}")
            check("http:// to 127.0.0.1 or [::1] only" in r.stderr, f"http to a network address: {r.stderr}")
            install(["A1B2C3D"], "home-c", 2)
            install([], "home-c", 2)
            # the certificate settings are checked before any request
            r = install([FIRST], "home-c", 3, extra={"JAGE_FEED_PIN": "0" * 64})
            check("is not the certificate JAGE_FEED_PIN names" in r.stderr, f"a pin of another certificate: {r.stderr}")
            r = install([FIRST], "home-c", 3, extra={"JAGE_FEED_CERT": None})
            check("go together" in r.stderr, f"a pin without its certificate: {r.stderr}")
            r = install([FIRST], "home-c", 3, extra={"JAGE_FEED_CERT": cert + (tls / "other.pem").read_text()})
            check("holds 2 certificates" in r.stderr, f"two certificates: {r.stderr}")
            # TLS: the pinned server installs; another server's certificate, one the feed's certificate issued and another server the system trusts do not
            relays = {name: Relay(name, port) for name in ("feed", "other", "issued")}
            try:
                install([FIRST[:8]], "home-t", 0, feed_url=f"https://127.0.0.1:{relays['feed'].port}")
                check((tmp / "home-t" / FIRST / "engine").exists(), "the install over TLS from the pinned server installed no engine")
                system_ca = tmp / "system-ca"
                system_ca.mkdir()
                shutil.copyfile(tls / "other.pem", system_ca / (tls / "other.hash").read_text().strip())
                for name, extra in (("other", None), ("issued", None), ("other", {"FEED_TEST_SYSTEM_CAPATH": str(system_ca)})):
                    r = install([FIRST[:8]], "home-u", 1, feed_url=f"https://127.0.0.1:{relays[name].port}", extra=extra)
                    check("did not answer the index" in r.stderr, f"the server with {name}.pem{' trusted by the system' if extra else ''}: {r.stderr}")
                check(not (tmp / "home-u").exists() or not any((tmp / "home-u").glob("*/engine")), "a server that is not the pinned one installed an engine")
                # the engine's own client over TLS: an engine and an export package from the pinned server, nothing from another one or without the pin
                def direct(home, name, pin, code, *args, extra=None):
                    e = dict(env, JAGE_EXPORT_HOME=str(tmp / home), **(extra or {}))
                    words = [*args, "--from", f"https://127.0.0.1:{relays[name].port}", "--token-file", str(tmp / "token"), *(["--pin", pin] if pin else [])]
                    r = subprocess.run([jage, *words], env=e, capture_output=True, text=True, timeout=180)
                    check(r.returncode == code, f"jage {' '.join(words)}: exit {r.returncode}, expected {code}\n{r.stdout}{r.stderr}")
                    check(token not in r.stdout + r.stderr, f"jage {' '.join(words)} printed the token")
                    return r.stdout + r.stderr

                by_commit = ("engine", "install", "--commit", FIRST)
                direct("home-n", "feed", cert_pin, 0, *by_commit)
                check((tmp / "home-n" / FIRST / "engine").exists(), "jage installed no engine over TLS from the pinned server")
                direct("home-n", "feed", cert_pin, 0, "export", "install", "android-arm64-v8a")
                check([m.read_text() for m in (tmp / "home-n").glob("*/android-arm64-v8a/runtime/marker.txt")] == ["ranged\n"], "jage installed no export package over TLS from the pinned server")
                refused = "answers with a certificate that does not verify"
                for name, pin in (("other", cert_pin), ("issued", cert_pin), ("feed", None)):
                    said = direct("home-v", name, pin, 1, *by_commit)
                    check(refused in said, f"jage and the server with {name}.pem{'' if pin else ' without a pin'}: {said}")
                if sys.platform.startswith("linux"):
                    # an authority the system trusts, as an administrator adds one
                    trust = {"SSL_CERT_FILE": str(tls / "feed.pem"), "SSL_CERT_DIR": str(tmp / "no-authorities")}
                    direct("home-w", "feed", None, 0, *by_commit, extra=trust)
                    check((tmp / "home-w" / FIRST / "engine").exists(), "jage installed no engine over TLS from a server whose authority the system trusts")
                    said = direct("home-v", "other", None, 1, *by_commit, extra=trust)
                    check(refused in said, f"jage and a server of another authority: {said}")
                    # a system without authorities, and one without the library, name the package that is missing
                    said = direct("home-v", "feed", None, 1, *by_commit, extra={"SSL_CERT_FILE": str(tmp / "none.pem"), "SSL_CERT_DIR": str(tmp / "no-authorities")})
                    check(refused in said and "install the package ca-certificates" in said, f"jage on a system without authorities: {said}")
                    broken = tmp / "no-openssl"
                    broken.mkdir()
                    (broken / "libssl.so.3").write_text("no library\n")
                    said = direct("home-v", "feed", cert_pin, 1, *by_commit, extra={"LD_LIBRARY_PATH": str(broken)})
                    check("has no OpenSSL 3" in said and "install the package libssl3 (Debian, Ubuntu)" in said, f"jage on a system without OpenSSL 3: {said}")
                check(not (tmp / "home-v").exists() or not any((tmp / "home-v").glob("*/engine")), "a refused server installed an engine")
            finally:
                for relay in relays.values():
                    relay.close()
            # a proxy in the environment and in .curlrc sees no request
            proxy = Listener(hold=False)
            curl_home = tmp / "curl-home"
            curl_home.mkdir()
            (curl_home / ".curlrc").write_text(f"proxy = http://127.0.0.1:{proxy.port}\n")
            via = f"http://127.0.0.1:{proxy.port}"
            install([FIRST[:8]], "home-p", 0, extra={"http_proxy": via, "HTTP_PROXY": via, "https_proxy": via, "ALL_PROXY": via, "CURL_HOME": str(curl_home)})
            proxy.close()
            check(proxy.count == 0, f"the proxy got {proxy.count} connections")
            # an entry whose commit carries a line break and a download line of its own
            first_archive = feed / f"engine-{system}-{version}+{FIRST}.jageexport"
            injected = feed / f"engine-{system}-{version}+0123456789ab.jageexport"
            shutil.copyfile(first_archive, injected)
            add_entry(feed, injected, "0123456789ab\nexport public ../../escape.bin " + "0" * 64 + " 5 x", system, version)
            before = record.read_text()
            r = install(["0123456"], "home-c", 1)
            check("is malformed" in r.stderr and "escape.bin" not in record.read_text()[len(before):], f"a commit with a line of its own: {r.stderr}")
            check(not (tmp / "escape.bin").exists(), "the injected line wrote outside the temporary folder")
            # an archive whose bytes changed after the index named it (same size)
            second = feed / f"engine-{system}-{version}+{SECOND}.jageexport"
            data = bytearray(second.read_bytes())
            data[len(data) // 2] ^= 0xFF
            second.write_bytes(bytes(data))
            r = install([SECOND], "home-c", 1)
            check("size or SHA-256 differ" in r.stderr, f"a changed archive: {r.stderr}")
            # an export package whose file differs from its signed manifest, its index entry naming the changed bytes: the installed jage refuses it
            ranged = next(feed.glob(f"android-arm64-v8a-*+{FIRST}.jageexport"))
            with zipfile.ZipFile(ranged) as z:
                entries = [(i, z.read(i.filename)) for i in z.infolist()]
            with zipfile.ZipFile(ranged, "w") as z:
                for i, data in entries:
                    z.writestr(i, b"changed\n" if i.filename.endswith("marker.txt") else data)
            index = json.loads((feed / "index.json").read_text())
            for e in index["packages"]:
                if e["file"] == ranged.name:
                    e["size"], e["sha256"] = ranged.stat().st_size, hashlib.sha256(ranged.read_bytes()).hexdigest()
            (feed / "index.json").write_text(json.dumps(index))
            r = install([FIRST[:8], "android-arm64-v8a"], "home-y", 1)
            check(f"jage export install refused {ranged.name}" in r.stderr, f"an export package that does not match its manifest: {r.stderr}")
            check(not list((tmp / "home-y").glob("*/android-arm64-v8a/runtime")), "a refused export package was installed")
            # entries that leave engine/bin/: a path with .. and a link
            outside = tmp / "outside"
            for commit, name, link in (("0badc0de0bad", "engine/bin/../../../outside/x", False), ("0badc0de0bae", "engine/bin/jage", True)):
                archive = feed / f"engine-{system}-{version}+{commit}.jageexport"
                with zipfile.ZipFile(archive, "w") as z:
                    info = zipfile.ZipInfo(name)
                    info.external_attr = ((0o120777 if link else 0o100755) << 16)
                    z.writestr(info, "../../../outside/x" if link else "#!/bin/sh\n")
                add_entry(feed, archive, commit, system, version)
                r = install([commit], "home-c", 1)
                check("no plain file below engine/bin/" in r.stderr, f"the entry {name}: {r.stderr}")
            check(not outside.exists(), "an entry was written outside the folder it is unpacked into")
            check(not (tmp / "home-c").exists() or not any((tmp / "home-c").glob("*/engine")), "a refused install installed an engine")
            # SIGTERM while curl waits for a server that never answers: the script ends at once and leaves no folder
            silent = Listener(hold=True)
            before = record.read_text()
            e = dict(env, PATH=f"{shims}:{env.get('PATH', '/usr/bin:/bin')}", TMPDIR=str(scratch), JAGE_FEED_URL=f"http://127.0.0.1:{silent.port}",
                     JAGE_FEED_TOKEN=token, JAGE_FEED_CERT=cert, JAGE_FEED_PIN=cert_pin, JAGE_EXPORT_HOME=str(tmp / "home-s"))
            # no pipes: a curl the script leaves behind would hold them open
            p = subprocess.Popen(["bash", str(script), FIRST], env=e, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            end = time.time() + 30
            while time.time() < end and silent.count == 0:
                time.sleep(0.05)
            p.send_signal(signal.SIGTERM)
            started = time.time()
            try:
                p.wait(timeout=10)
                check(time.time() - started < 5 and p.returncode != 0, f"SIGTERM: the script ended after {time.time() - started:.1f} s with {p.returncode}")
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
                check(False, "SIGTERM: the script waited for curl and did not end within 10 s")
            silent.close()
            time.sleep(0.5)
            check(silent.count == 1 and "/v1/index" in record.read_text()[len(before):], "SIGTERM: the script was not in its index request")
            check(not list(scratch.iterdir()), f"SIGTERM left {[x.name for x in scratch.iterdir()]} in TMPDIR")
        finally:
            for s in (server,):
                s.terminate()
                try:
                    s.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    s.kill()
                    s.wait()

        calls = record.read_text() if record.exists() else ""
        check(calls.count("/v1/index") >= 3 and "/v1/packages/public/" in calls, f"curl was not called as expected:\n{calls}")
        check(token not in calls and "TOKEN-IN-ENV" not in calls, "the token reached curl's arguments or environment")
        check("AUTH-PRESENT" not in calls, "the token's file was still there when the archive's jage ran")
        audit = (state / "audit.jsonl").read_text()
        check('"index"' in audit and '"fetch"' in audit and "bad-token" in audit, "the audit lacks the index read, the fetch or the refused token")
        check(token not in audit and hashlib.sha256(token.encode()).hexdigest() not in audit, "the audit holds the token or its hash")
    return report()


def report():
    for f in findings:
        print(f"FAIL {f}")
    print(f"cli.feed_engine_install: {len(findings)} findings")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
