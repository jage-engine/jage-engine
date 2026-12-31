#!/usr/bin/env python3
r"""Every registered `jage` command answers `--help` and `-h` with its usage and exit code 0 and does not do its work (manual 02, `jage/core/command.hpp`).

`jage help` lists every command of the registry (the rows of docs/api/cli.md), each on a line of its own.
For each command that `jage help` lists, in an empty folder of its own:
  - `jage <command> --help`, `jage <command> -h` and `jage <command> no-such-argument --help` exit 0, print `usage: jage <command> <usage>` (the
    usage column of docs/api/cli.md, which `jage docs` writes), a blank line and the summary, and leave the folder empty;
  - one `jage mcp` process in an empty folder: the tool `cli.<command>` is listed, and called with the arguments "--help", "-h" and "no-such-argument
    --help" it answers without an error, carries the usage in its result, writes nothing to the protocol stream besides the answer and leaves the
    folder empty.
Every process runs in batch mode (JAGE_BATCH=1: no window and no dialog opens, even when a command does its work instead of printing its usage) and with HOME, USERPROFILE, XDG_CACHE_HOME, XDG_CONFIG_HOME, XDG_DATA_HOME, XDG_STATE_HOME, JAGE_USER_CACHE_DIR, JAGE_USER_DATA_DIR, TMPDIR, TMP, TEMP, APPDATA and LOCALAPPDATA
set to folders of its own, and those folders stay empty too: the user data and cache folders of `platform::user_data_directory` and the temp folder
follow the environment on every platform (JAGE_USER_DATA_DIR first, on Windows APPDATA and LOCALAPPDATA when absolute).
The registry (`core::run_command`, engine/core/src/command.cpp) is the one place that decides; the CLI, the MCP server and the Python module call it.
Usage: check_cli_help.py <jage executable>. Exit 1 and one line per finding otherwise."""
import atexit
import contextlib
import json
import os
import queue
import re
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

jage = os.path.abspath(sys.argv[1])
TIMEOUT = int(os.environ.get("JAGE_CLI_HELP_TIMEOUT", "120"))  # a command that does not treat --help as a request for usage may wait for input or serve for ever
findings = []
# on every exit: the MCP server stopped and waited for, then the scratch folder removed
scope = contextlib.ExitStack()
atexit.register(scope.close)
base = str(scope.enter_context(temp_dir("cli-help")))
BATCH = dict(os.environ, JAGE_BATCH="1")  # platform::batch_mode(): no window, no fatal message box, whichever command a regression lets run


def fresh(name):
    path = os.path.join(base, name)
    os.makedirs(path)
    return path


HOME_FOLDERS = ("home", "data", "cache", "config", "state", "tmp", "appdata", "localappdata")


def environment(name):
    """(environment, folders): the process's home, data, cache, config, state and temp folders, empty and inside the scratch folder"""
    folders = {f: fresh(name + "-" + f) for f in HOME_FOLDERS}
    env = dict(BATCH)
    env.update(HOME=folders["home"], USERPROFILE=folders["home"], XDG_DATA_HOME=folders["data"], XDG_CACHE_HOME=folders["cache"], XDG_CONFIG_HOME=folders["config"],
               XDG_STATE_HOME=folders["state"], JAGE_USER_CACHE_DIR=folders["cache"], JAGE_USER_DATA_DIR=folders["data"], TMPDIR=folders["tmp"], TMP=folders["tmp"], TEMP=folders["tmp"], APPDATA=folders["appdata"], LOCALAPPDATA=folders["localappdata"])
    return env, list(folders.values())


def left_behind(*folders):
    found = []
    for folder in folders:
        for dirpath, dirs, files in os.walk(folder):
            found += [os.path.relpath(os.path.join(dirpath, d), os.path.dirname(folder)) + "/" for d in dirs]
            found += [os.path.relpath(os.path.join(dirpath, f), os.path.dirname(folder)) for f in files]
    return sorted(found)


def run(args, cwd, env=None):
    """(exit code or None after the timeout, stdout, stderr, seconds)"""
    started = time.monotonic()
    try:
        p = subprocess.run([jage] + args, cwd=cwd, env=env or BATCH, stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace", timeout=TIMEOUT)
        return p.returncode, p.stdout, p.stderr, time.monotonic() - started
    except subprocess.TimeoutExpired:
        return None, "", "", time.monotonic() - started


code, out, _, _ = run(["help"], base)
names = [m.group(1) for m in (re.match(r"^  (\S+)\s+", line) for line in out.splitlines()) if m]
if code != 0 or len(names) < 10:
    print("jage help listed %d commands (exit %s)" % (len(names), code))
    sys.exit(1)

# the usage and summary of each command as the generated reference has them
docs = fresh("docs")
code, _, err, _ = run(["docs", "--out", docs], docs)
reference = {}
try:
    with open(os.path.join(docs, "cli.md"), encoding="utf-8") as f:
        for line in f:
            # a cell writes | as \| (markdown_table_cell) and an empty usage as none
            m = re.match(r"^\| `([^`]+)` \| [^|]* \| (.*) \| (?:`(.*)`|none) \|$", line.rstrip("\n"))
            if m:
                reference[m.group(1)] = (m.group(2).replace("\\|", "|"), (m.group(3) or "").replace("\\|", "|"))
except OSError:
    findings.append("jage docs --out wrote no cli.md (exit %s) %s" % (code, err.strip()))
for name in names:
    if name not in reference:
        findings.append("%s: no row in the generated cli.md" % name)
unlisted = sorted(set(reference) - set(names))
if len(names) < len(reference):
    findings.append("jage help lists %d commands, the registry %d; not listed as a line of their own: %s" % (len(names), len(reference), ", ".join(unlisted[:6])))

for name in names:
    if name not in reference:
        continue
    summary, usage = reference[name]
    first = "usage: jage " + name + (" " + usage if usage else "")
    for label, args in (("--help", ["--help"]), ("-h", ["-h"]), ("an argument before --help", ["no-such-argument", "--help"])):
        tag = "%s-%s" % (name, label.replace(" ", "-").replace("-", "_"))
        cwd = fresh(tag)
        env, folders = environment(tag)
        code, out, err, seconds = run([name] + args, cwd, env)
        lines = out.splitlines()
        if code is None:
            findings.append("%s %s: still running after %d s (the command did its work)" % (name, " ".join(args), TIMEOUT))
        elif code != 0:
            findings.append("%s %s: exit %d, expected 0" % (name, " ".join(args), code))
        elif lines[:1] != [first] or lines[1:2] != [""] or lines[2:3] != [summary]:
            findings.append("%s %s: stdout is not the usage line, a blank line and the summary: %r (exit 0 after %.2f s, stderr %r)" % (name, " ".join(args), out[:200], seconds, err[:200]))
        extra = left_behind(cwd, *folders)
        if extra:
            findings.append("%s %s: wrote %s" % (name, " ".join(args), ", ".join(extra[:6])))

# the MCP twin: the same registry entry answers, and the tool cannot be made to do the work with --help
cwd = fresh("mcp")
mcp_env, mcp_folders = environment("mcp")
server = subprocess.Popen([jage, "mcp"], cwd=cwd, env=mcp_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, errors="replace")
scope.callback(server.wait)
scope.callback(server.kill)
lines = queue.Queue()
threading.Thread(target=lambda: [lines.put(line) for line in server.stdout] or lines.put(None), daemon=True).start()
serial = [0]


def call(method, params):
    serial[0] += 1
    request = {"jsonrpc": "2.0", "id": serial[0], "method": method, "params": params}
    try:
        server.stdin.write(json.dumps(request) + "\n")
        server.stdin.flush()
    except OSError:
        return None, ["the MCP server is gone"]
    stray = []
    while True:
        try:
            line = lines.get(timeout=TIMEOUT)
        except queue.Empty:
            return None, stray
        if line is None:
            return None, stray
        try:
            message = json.loads(line)
        except ValueError:
            stray.append(line.strip()[:120])
            continue
        if message.get("id") == serial[0]:
            return message, stray
        stray.append(line.strip()[:120])


def ask(name, usage):
    """the three forms of a request for usage against the tool cli.<name>; False when the server gave no answer (the command did its work)"""
    first = "usage: jage " + name + (" " + usage if usage else "")
    for given in ("--help", "-h", "no-such-argument --help"):
        answer, stray = call("tools/call", {"name": "cli." + name, "arguments": {"args": given}})
        if answer is None:
            findings.append("%s: MCP tool cli.%s with %s gave no answer (the command did its work)" % (name, name, given))
            return False
        result = answer.get("result", {})
        text = "".join(c.get("text", "") for c in result.get("content", []))
        try:
            text = json.loads(text)["help"]  # its text as a reader gets it: a quote in a usage stands escaped in the answer
        except (ValueError, KeyError, TypeError):
            pass
        if result.get("isError") is not False or first not in text:
            findings.append("%s: MCP tool cli.%s with %s answered %r, expected no error and the line %r" % (name, name, given, text[:160], first))
        if stray:
            findings.append("%s: MCP tool cli.%s with %s wrote %r to the protocol stream" % (name, name, given, stray[0]))
    return True


answer, _ = call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "cli-help", "version": "1"}})
listed, _ = call("tools/list", {})
tools = {t["name"] for t in (listed or {}).get("result", {}).get("tools", [])}
if answer is None or listed is None:
    findings.append("jage mcp did not answer initialize and tools/list")
else:
    for name in names:
        if "cli." + name not in tools:
            findings.append("%s: no MCP tool cli.%s" % (name, name))
            continue
        if name not in reference:
            continue
        if not ask(name, reference[name][1]):
            break
extra = left_behind(cwd, *mcp_folders)
if extra:
    findings.append("the MCP server's folders hold %s after the help calls" % ", ".join(extra[:6]))
scope.close()

for finding in findings:
    print(finding)
if findings:
    sys.exit(1)
print("%d commands answered --help and -h with their usage, in the CLI and as MCP tools" % len(names))
