"""The isolated static origin of a web export. Also used by the browser test."""
import contextlib
import http.client
import os
from pathlib import Path
import queue
import re
import subprocess
import sys
import threading

sys.path.insert(0, str(Path(__file__).parent))
from test_temp import temp_dir  # noqa: E402


@contextlib.contextmanager
def serve(jage, folder):
    process = subprocess.Popen([jage, "web", "serve", folder, "--port", "0"], stdout=subprocess.PIPE, text=True)
    try:
        lines = queue.Queue()
        threading.Thread(target=lambda: lines.put(process.stdout.readline()), daemon=True).start()
        line = lines.get(timeout=30)
        match = re.fullmatch(r"http://127\.0\.0\.1:(\d+)/", line.strip())
        if not match:
            raise RuntimeError(f"jage web serve did not report a loopback URL: {line!r}")
        yield int(match[1])
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        process.stdout.close()


def check(port, path, status, content=None, mime=None, method="GET", host=None):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        connection.request(method, path, headers={"Host": host} if host else {})
        response = connection.getresponse()
        data = response.read()
        if response.status != status:
            raise RuntimeError(f"{method} {path}: expected {status}, got {response.status}")
        for key, value in (("Cross-Origin-Opener-Policy", "same-origin"), ("Cross-Origin-Embedder-Policy", "require-corp")):
            if response.getheader(key) != value:
                raise RuntimeError(f"{path}: missing {key} {value}")
        if mime and response.getheader("Content-Type").split(";")[0] != mime:
            raise RuntimeError(f"{path}: wrong MIME type")
        if content is not None and (data != (b"" if method == "HEAD" else content) or int(response.getheader("Content-Length")) != len(content)):
            raise RuntimeError(f"{path}: wrong bytes or length")
        return data
    finally:
        connection.close()


def run(jage, work):
    root = Path(work) / "game"
    root.mkdir()
    (Path(work) / "private.txt").write_bytes(b"private")
    files = {"index.html": "text/html", "embed.mjs": "text/javascript", "jage-player.js": "text/javascript",
             "jage-player.wasm": "application/wasm", "manifest.json": "application/json", "packs/a b.jagepack": "application/octet-stream"}
    for path in files:
        (root / path).parent.mkdir(exist_ok=True)
        (root / path).write_bytes(path.encode())
    if os.name != "nt":
        (root / "link").symlink_to(work)
    with serve(jage, root) as port:
        check(port, "/", 200, b"index.html", "text/html")
        for path, mime in files.items():
            check(port, "/" + path.replace(" ", "%20") + "?v=1", 200, path.encode(), mime)
        check(port, "/jage-player.wasm", 200, b"jage-player.wasm", "application/wasm", "HEAD")
        for path in ("/missing", "/link/private.txt", "/../private.txt", "/%2e%2e/private.txt", "/..%5cprivate.txt",
                     "/packs/../../private.txt", "//private.txt", "/index.html%00.txt", "/%zz", "/packs/"):
            check(port, path, 404)
        check(port, "/", 405, method="POST")
        check(port, "/", 403, host="untrusted.example")
    for args in (["--port", "65536"], ["--port", "-1"], ["--port", "80x"], ["--bind", "0.0.0.0"]):
        if subprocess.run([jage, "web", "serve", root, *args], timeout=10).returncode != 2:
            raise RuntimeError(f"accepted invalid arguments: {args}")
    if subprocess.run([jage, "web", "serve", work], timeout=10).returncode != 1:
        raise RuntimeError("served a folder without an index")


if __name__ == "__main__":
    with temp_dir("web-serve") as scratch:
        run(sys.argv[1], scratch)
