#!/usr/bin/env python3
"""The nightly fuzz run (manual 01, "Fuzz tests"): every libFuzzer harness of a linux-fuzz build for a bounded time.

  nightly.py run --build build/linux-fuzz --corpus build/fuzz-corpus --out build/fuzz-out [--seconds 120] [--jobs 8]
                 [--budget-minutes 30] [--only a,b] [--root .]
  nightly.py --self-test

Each harness fuzzes its own corpus folder <corpus>/<harness> (kept between nights by the workflow's cache) together with its seeds: the
fixture files listed in <build>/fuzz/seeds/<harness>.txt (relative to --root) and the ones `jage_fuzz_replay --write-seeds` builds, with the
input length <build>/fuzz/max_len/<harness>.txt names. A run that finds a crash, a timeout (an input slower than 10 s), an allocation over the
memory limit, a leak or a violated invariant (JAGE_FUZZ_REQUIRE) minimises the input, reproduces it for the report and fails; so does a run that
mutated nothing (`starved`: its seeds and corpus took the whole time, so it proved nothing). --seconds is a harness's whole time: a load pass
executes the seeds and then the corpus, smallest first, for a quarter of it, and when that runs out keeps the inputs that fit, the slowest removed
first, so loading never takes the run's time; the run gets the rest. The corpus is merged down to the inputs that add coverage afterwards. --jobs harnesses run side by side; the run refuses a
configuration whose rounds of --seconds exceed --budget-minutes
(a night with findings adds the minimiser, reproduction and merge bounds below per finding, and stays inside the job's timeout). Results: <out>/summary.json and <out>/summary.md, the
minimised inputs and their reports in <out>/crashes/<harness>/, the logs in <out>/logs/. Exit 1 when a harness found something or could
not run, 2 on a bad configuration."""
import argparse
import concurrent.futures
import glob
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import time
import pathlib
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
from test_temp import temp_dir  # noqa: E402

FAILURE_KINDS = ("crash", "timeout", "oom", "leak")
# A run executes more inputs than it loaded, else it only read its corpus.
MIN_MUTATIONS = 1
LIBFUZZER_FLAGS = ["-timeout=10", "-rss_limit_mb=2560", "-print_final_stats=1", "-use_value_profile=1"]
# Wall-clock bounds in seconds. libFuzzer's -max_total_time is checked between runs only, and every run of a timeout artifact takes the full
# timeout, so a minimiser or a reproduction is killed by these instead (the artifact is then reported as found, unminimised).
MINIMISE_SECONDS = 90
REPRODUCE_SECONDS = 60
MERGE_SECONDS = 120
# A harness keeps at most this many corpus bytes, the smallest inputs first: libFuzzer reads the whole corpus before it mutates anything, and a font
# corpus of mutated 300 KB fonts took the 120 seconds of a night to read (283 inputs, none mutated), besides filling the cache entry.
CORPUS_CAP_BYTES = 2 << 20
# The load pass's share of --seconds; the corpus keeps what loads in it, so loading leaves the run most of its time to mutate.
LOAD_SHARE = 0.25
LOAD_BATCH = 512
LOAD_GRACE_SECONDS = 15  # libFuzzer's -timeout=10 ends a hang inside it


def parse_log(text):
    """execs, execs per second, coverage edges and features of a libFuzzer log (its final stats and the last status line)"""
    stats = {"execs": 0, "exec_per_sec": 0, "cov": 0, "ft": 0, "peak_rss_mb": 0, "inited": -1}
    inited = re.search(r"^#(\d+)\s+INITED\b", text, re.M)
    if inited:
        stats["inited"] = int(inited.group(1))
    for key, name in (("execs", "number_of_executed_units"), ("exec_per_sec", "average_exec_per_sec"), ("peak_rss_mb", "peak_rss_mb")):
        m = re.search(r"^stat::%s:\s+(\d+)" % name, text, re.M)
        if m:
            stats[key] = int(m.group(1))
    status = re.findall(r"^#\d+\s+\w+\s+cov: (\d+) ft: (\d+)", text, re.M)
    if status:
        stats["cov"], stats["ft"] = int(status[-1][0]), int(status[-1][1])
    return stats


def starved(stats):
    """True when a run executed no input beyond the ones it loaded: it never reached INITED, or stopped right after (the corpus and seeds took the time)"""
    return stats["inited"] < 0 or stats["execs"] - stats["inited"] < MIN_MUTATIONS


def failure_kind(text):
    """what a sanitizer or libFuzzer report describes: crash, timeout, oom or leak"""
    if re.search(r"ERROR: libFuzzer: timeout", text):
        return "timeout"
    if re.search(r"ERROR: libFuzzer: out-of-memory|ERROR: libFuzzer: malloc limit|allocation-size-too-big|requested allocation size .* exceeds", text):
        return "oom"
    if re.search(r"ERROR: LeakSanitizer", text):
        return "leak"
    return "crash"


def strip_arguments(function):
    """a frame's function without its argument list (the last balanced parentheses) and a trailing const"""
    function = function.removesuffix(" const")
    depth = 0
    for i in range(len(function) - 1, -1, -1):
        if function[i] == ")":
            depth += 1
        elif function[i] == "(":
            depth -= 1
            if depth == 0:
                return function[:i]
    return function


def signature(text):
    """(the report's one-line summary, the first frame of JAGE code): the bug's name in its ticket title"""
    summary = ""
    for pattern in (r"^SUMMARY: (.*)$", r"^==\d+== ?ERROR: (.*)$", r"^ERROR: libFuzzer: (.*)$", r"(runtime error: .*)$"):
        m = re.search(pattern, text, re.M)
        if m:
            summary = m.group(1).strip()
            break
    invariant = re.search(r"invariant violated: (.*?) \[(\S+?):(\d+)\]", text)
    if invariant:
        return "invariant violated: " + invariant.group(1), re.sub(r"^.*?(tools/fuzz/)", r"\1", invariant.group(2)) + ":" + invariant.group(3)
    frame = ""
    for m in re.finditer(r"^\s*#\d+ 0x[0-9a-f]+ in (.+?) (\S+:\d+(?::\d+)?)?$", text, re.M):
        function, where = m.group(1), m.group(2) or ""
        if "jage::" in function and "jage::fuzz" not in function and "LLVMFuzzer" not in function:
            frame = strip_arguments(function) + (" " + re.sub(r"^.*?(engine/)", r"\1", where) if where else "")
            break
    return summary, frame


def budget_ok(harnesses, seconds, jobs, budget_minutes):
    return math.ceil(harnesses / max(jobs, 1)) * seconds <= budget_minutes * 60


def run_harness(name, args):
    build, out = args.build, args.out
    binary = os.path.join(build, "tools", "fuzz", "jage_fuzz_" + name)
    result = {"harness": name, "result": "ok", "seconds": args.seconds}
    if not os.access(binary, os.X_OK):
        result.update(result="error", note="no executable " + binary)
        return result
    corpus = os.path.join(args.corpus, name)
    seeds = os.path.join(out, "seeds", name)
    artifacts = os.path.join(out, "artifacts", name) + os.sep
    for d in (corpus, seeds, artifacts, os.path.join(out, "logs")):
        os.makedirs(d, exist_ok=True)
    listing = os.path.join(build, "fuzz", "seeds", name + ".txt")
    fixtures = [line.strip() for line in open(listing, encoding="utf-8")] if os.path.exists(listing) else []
    for rel in [f for f in fixtures if f]:
        src = os.path.join(args.root, rel)
        if os.path.isfile(src):
            shutil.copyfile(src, os.path.join(seeds, hashlib.sha1(rel.encode()).hexdigest()[:12] + "-" + os.path.basename(rel)))
    replay = os.path.join(build, "tools", "fuzz", "jage_fuzz_replay")
    refused = seed_failure([replay, "--write-seeds", name, seeds])
    result["seeds"] = len(os.listdir(seeds))
    if refused is not None:
        result.update(result="error", note="no generated seeds: " + refused)
        return result
    log_path = os.path.join(out, "logs", name + ".log")
    limit = os.path.join(build, "fuzz", "max_len", name + ".txt")
    max_len = int(open(limit).read().strip()) if os.path.exists(limit) else 0
    seed_files = sorted(os.path.join(seeds, n) for n in os.listdir(seeds))
    length = ["-max_len=%d" % max_len] if max_len else []
    load = bound_corpus([binary, "-artifact_prefix=" + artifacts] + LIBFUZZER_FLAGS[:2] + length, corpus, args.seconds * LOAD_SHARE,
                        os.path.join(out, "logs", name + ".load.log"), seed_files)
    result.update(load_seconds=round(load["seconds"], 1), corpus_removed=load["removed"])
    if load["cut"]:
        result["load_cut"] = load["cut"]
    run_seconds = max(1, args.seconds - math.ceil(load["seconds"]))
    command = [binary, "-max_total_time=%d" % run_seconds, "-artifact_prefix=" + artifacts] + LIBFUZZER_FLAGS + length + [corpus, seeds]
    with open(log_path, "w") as log:
        try:
            proc = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=False, timeout=run_seconds + 120)
        except subprocess.TimeoutExpired:
            result.update(result="error", note="libFuzzer ran %d s past its %d s" % (120, run_seconds))
            return result
    text = open(log_path, encoding="utf-8", errors="replace").read()
    result.update(parse_log(text))
    result["corpus_files"] = len(os.listdir(corpus))
    result["max_len"] = max_len
    found = sorted(f for f in os.listdir(artifacts) if f.split("-")[0] in FAILURE_KINDS)
    if proc.returncode != 0 or found:
        result["result"] = failure_kind(text) if found else "error"
        result["note"] = "libFuzzer exit %d" % proc.returncode
        if found:
            result["crash"] = minimise(name, binary, os.path.join(artifacts, found[0]), out, text)
            result["result"] = result["crash"]["kind"]
    elif starved(result):
        result.update(result="starved", note="no input was mutated: %d executed, %d loaded (seeds and corpus took the %d s)" % (result["execs"], max(result["inited"], 0), run_seconds))
    if load["cut"] and not result.get("note"):
        result["note"] = "load pass stopped in %s, kept for the run" % os.path.basename(load["cut"])
    merge(binary, corpus)
    cap_corpus(corpus)
    result["corpus_files"] = len(os.listdir(corpus))
    return result


def seed_failure(command):
    """None when the seed writer succeeded, else its last stderr line: a generator that builds nothing fails the harness's night"""
    proc = subprocess.run(command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=False)
    if proc.returncode == 0:
        return None
    lines = proc.stderr.decode(errors="replace").strip().splitlines()
    return lines[-1] if lines else "exit %d" % proc.returncode


def run_bounded(command, seconds, **kwargs):
    """subprocess.run that gives up after `seconds` and kills the child: (the completed process or None when the time ran out)"""
    try:
        return subprocess.run(command, check=False, timeout=seconds, **kwargs)
    except subprocess.TimeoutExpired:
        return None


def run_harness_safely(name, args):
    """run_harness, with whatever it raises (a full disk, a vanished file) as that harness's own error: the others still run and report"""
    try:
        return run_harness(name, args)
    except Exception as e:  # noqa: BLE001 - the report must name the harness, not end the whole run
        return {"harness": name, "result": "error", "seconds": args.seconds, "note": "%s: %s" % (type(e).__name__, e)}
    finally:
        # a process that ended on a finding leaves its scratch folder in memory-backed /dev/shm
        for left in glob.glob("/dev/shm/jage-fuzz-" + glob.escape(name) + "-[0-9]*"):
            shutil.rmtree(left, ignore_errors=True)


def minimise(name, binary, artifact, out, run_text):
    crashes = os.path.join(out, "crashes", name)
    os.makedirs(crashes, exist_ok=True)
    kind = os.path.basename(artifact).split("-")[0]
    digest = hashlib.sha1(open(artifact, "rb").read()).hexdigest()[:12]
    minimised = os.path.join(crashes, "%s-%s.min" % (kind, digest))
    with temp_dir("nightly") as scratch:
        run_bounded([binary, "-minimize_crash=1", "-max_total_time=60", "-exact_artifact_path=" + minimised, "-artifact_prefix=" + str(scratch) + os.sep]
                    + LIBFUZZER_FLAGS[:2] + [artifact], MINIMISE_SECONDS, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if not os.path.isfile(minimised) or os.path.getsize(minimised) == 0:
        shutil.copyfile(artifact, minimised)
    shutil.copyfile(artifact, os.path.join(crashes, os.path.basename(artifact)))
    repro = run_bounded([binary] + LIBFUZZER_FLAGS[:2] + [minimised], REPRODUCE_SECONDS, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    report = repro.stdout.decode(errors="replace") if repro is not None else ""
    if not report or (failure_kind(report) == "crash" and "ERROR" not in report and "runtime error" not in report):
        report = run_text  # the minimised input no longer fails (or its run did not end): report the run's own finding
        minimised = os.path.join(crashes, os.path.basename(artifact))
    report_path = minimised + ".txt"
    with open(report_path, "w", encoding="utf-8") as f:
        f.write(report)
    summary, frame = signature(report)
    return {"kind": failure_kind(report) if kind == "crash" else kind, "input": minimised, "size": os.path.getsize(minimised),
            "report": report_path, "summary": summary, "frame": frame}


def merge(binary, corpus):
    merged = corpus.rstrip(os.sep) + ".merged"
    shutil.rmtree(merged, ignore_errors=True)
    os.makedirs(merged)
    try:
        proc = subprocess.run([binary, "-merge=1"] + LIBFUZZER_FLAGS[:2] + [merged, corpus], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False, timeout=MERGE_SECONDS)
    except subprocess.TimeoutExpired:
        shutil.rmtree(merged, ignore_errors=True)
        return
    if proc.returncode == 0 and os.listdir(merged):
        shutil.rmtree(corpus)
        os.rename(merged, corpus)
    else:
        shutil.rmtree(merged, ignore_errors=True)


def bound_corpus(command, corpus, seconds, log_path, before=(), grace=LOAD_GRACE_SECONDS):
    """run `command` (a libFuzzer executable, which prints `Running: <file>` and `Executed <file> in <n> ms`) over the inputs `before`, then
    over the corpus smallest first, in batches, for `seconds`. A pass that ends on its own (all ran, or one failed, which the run then reports)
    removes nothing. When the time runs out, the input in flight gets `grace` more seconds to finish or fail (a hang is libFuzzer's timeout), and
    is kept if it does neither; of the rest the corpus keeps the cheapest that fit `seconds` after the seeds, an input not reached costing the
    mean of the slower half of those that ran, and loses the others, the slowest first."""
    files = sorted((os.path.getsize(p), p) for p in (os.path.join(corpus, n) for n in os.listdir(corpus)) if os.path.isfile(p))
    inputs = list(before) + [p for _, p in files]
    start = time.monotonic()
    ran_out, cut = False, None
    with open(log_path, "w") as log:
        for i in range(0, len(inputs), LOAD_BATCH):
            left = seconds - (time.monotonic() - start)
            if left <= 0:
                ran_out = True
                break
            proc = subprocess.Popen(command + inputs[i:i + LOAD_BATCH], stdout=log, stderr=subprocess.STDOUT)
            try:
                if proc.wait(timeout=left) != 0:
                    break
                continue
            except subprocess.TimeoutExpired:
                pass
            ran_out, cut = True, in_flight(log_path)
            end = time.monotonic() + grace
            while cut is not None and proc.poll() is None and time.monotonic() < end and in_flight(log_path) == cut:
                time.sleep(0.05)
            if proc.poll() is not None and proc.returncode != 0:
                ran_out = False
            proc.kill()
            proc.wait()
            if cut is not None and cut in load_times(log_path):
                cut = None
            break
    elapsed = time.monotonic() - start
    if not ran_out:
        return {"seconds": elapsed, "removed": 0, "cut": None}
    times = load_times(log_path)
    budget = seconds * 1000 - sum(times.get(p, 0) for p in before)
    ran = sorted(times[p] for _, p in files if p in times)
    slower = ran[len(ran) // 2:]
    unreached = sum(slower) / len(slower) if slower else math.inf
    costs = sorted((times.get(p, unreached), p not in times, size, p) for size, p in files if p != cut)
    spent, removed = 0, 0
    for cost, _, _, path in costs:
        spent += cost
        if spent > budget:
            os.remove(path)
            removed += 1
    return {"seconds": elapsed, "removed": removed, "cut": cut}


def load_times(log_path):
    """the milliseconds of every input a load pass finished"""
    text = open(log_path, encoding="utf-8", errors="replace").read()
    return {m.group(1): int(m.group(2)) for m in re.finditer(r"^Executed (.+) in (\d+) ms$", text, re.M)}


def in_flight(log_path):
    """the input a load pass started last and has not finished, or None"""
    text = open(log_path, encoding="utf-8", errors="replace").read()
    started = re.findall(r"^Running: (.+)$", text, re.M)
    return started[-1] if started and started[-1] not in load_times(log_path) else None


def cap_corpus(corpus, cap=CORPUS_CAP_BYTES):
    """remove the largest inputs of a corpus until the rest fits in `cap` bytes (the smallest first are kept); returns the number removed"""
    sizes = sorted((os.path.getsize(p), p) for p in (os.path.join(corpus, n) for n in os.listdir(corpus)) if os.path.isfile(p))
    total, removed = 0, 0
    for size, path in sizes:
        total += size
        if total > cap:
            os.remove(path)
            removed += 1
    return removed


def markdown(results):
    lines = ["| Harness | Result | Executions | Per second | Coverage (edges) | Features | Corpus | Finding |", "|---|---|---:|---:|---:|---:|---:|---|"]
    for r in results:
        crash = r.get("crash") or {}
        finding = ("%s in %s (%d bytes)" % (crash.get("summary", "")[:80], crash.get("frame", "?"), crash.get("size", 0))) if crash else r.get("note", "")
        lines.append("| %s | %s | %d | %d | %d | %d | %d | %s |" % (r["harness"], r["result"], r.get("execs", 0), r.get("exec_per_sec", 0), r.get("cov", 0),
                                                              r.get("ft", 0), r.get("corpus_files", 0), finding.replace("|", "/")))
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["run"])
    parser.add_argument("--build", required=True)
    parser.add_argument("--corpus", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--root", default=".")
    parser.add_argument("--seconds", type=int, default=120)
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--budget-minutes", type=int, default=30)
    parser.add_argument("--only", default="")
    args = parser.parse_args()
    replay = os.path.join(args.build, "tools", "fuzz", "jage_fuzz_replay")
    listed = subprocess.run([replay, "--list"], stdout=subprocess.PIPE, check=True).stdout.decode().split()
    names = [n for n in listed if not args.only or n in args.only.split(",")]
    if not names or not budget_ok(len(names), args.seconds, args.jobs, args.budget_minutes):
        print("nightly.py: %d harnesses of %d s on %d jobs exceed the budget of %d minutes" % (len(names), args.seconds, args.jobs, args.budget_minutes), file=sys.stderr)
        return 2
    os.makedirs(args.out, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(lambda n: run_harness_safely(n, args), names))
    with open(os.path.join(args.out, "summary.json"), "w") as f:
        json.dump({"seconds": args.seconds, "jobs": args.jobs, "harnesses": results}, f, indent=1)
    table = markdown(results)
    with open(os.path.join(args.out, "summary.md"), "w", encoding="utf-8") as f:
        f.write(table)
    print(table)
    bad = [r for r in results if r["result"] != "ok"]
    for r in bad:
        print("%s: %s %s" % (r["harness"], r["result"], json.dumps(r.get("crash") or r.get("note", ""))), file=sys.stderr)
    return 1 if bad else 0


def self_test():
    log = ("INFO: Seed: 1\n#2\tINITED cov: 10 ft: 11 corp: 1/1b exec/s: 0 rss: 30Mb\n#4096\tpulse  cov: 120 ft: 300 corp: 9/1Kb lim: 4 exec/s: 2048 rss: 40Mb\n"
           "#9000\tDONE   cov: 130 ft: 333 corp: 12/2Kb lim: 8 exec/s: 3000 rss: 41Mb\nDone 9000 runs in 3 second(s)\n"
           "stat::number_of_executed_units: 9000\nstat::average_exec_per_sec:     3000\nstat::peak_rss_mb:              41\n")
    assert parse_log(log) == {"execs": 9000, "exec_per_sec": 3000, "cov": 130, "ft": 333, "peak_rss_mb": 41, "inited": 2}, parse_log(log)
    assert not starved(parse_log(log))
    only_corpus = ("#283\tINITED cov: 900 ft: 2000 corp: 283/1Mb exec/s: 27 rss: 300Mb\n#283\tDONE   cov: 900 ft: 2000 corp: 283/1Mb lim: 4096 exec/s: 27 rss: 300Mb\n"
                   "stat::number_of_executed_units: 283\nstat::average_exec_per_sec:     27\nstat::peak_rss_mb:              300\n")
    assert starved(parse_log(only_corpus)), "a run that executed only the inputs it loaded proved nothing"
    assert starved(parse_log("INFO: Seed: 1\nstat::number_of_executed_units: 12\n")) and starved(parse_log("")), "a run that never reached INITED proved nothing"
    asan = ("==7==ERROR: AddressSanitizer: heap-buffer-overflow on address 0x6020 at pc 0x1 bp 0x2 sp 0x3\nREAD of size 4 at 0x6020 thread T0\n"
            "    #0 0x55 in jage::assets::(anonymous namespace)::Decoder::decode_scan(int, int const*) /src/engine/assets/src/textures/jpeg.cpp:152:9\n"
            "    #1 0x56 in jage::assets::decode_jpeg(std::span<unsigned char const>) /src/engine/assets/src/textures/jpeg.cpp:327:5\n"
            "    #2 0x57 in run(std::span<unsigned char const>) /src/tools/fuzz/assets_jpeg.cpp:12:11\n"
            "SUMMARY: AddressSanitizer: heap-buffer-overflow /src/engine/assets/src/textures/jpeg.cpp:152:9 in jage::assets::Decoder::decode_scan\n")
    assert failure_kind(asan) == "crash"
    assert signature(asan) == ("AddressSanitizer: heap-buffer-overflow /src/engine/assets/src/textures/jpeg.cpp:152:9 in jage::assets::Decoder::decode_scan",
                               "jage::assets::(anonymous namespace)::Decoder::decode_scan engine/assets/src/textures/jpeg.cpp:152:9"), signature(asan)
    assert failure_kind("==1== ERROR: libFuzzer: timeout after 10 seconds\n") == "timeout"
    assert failure_kind("==1== ERROR: libFuzzer: out-of-memory (malloc(4294967296))\n") == "oom"
    assert failure_kind("==1==ERROR: LeakSanitizer: detected memory leaks\n") == "leak"
    ubsan = "/src/engine/assets/src/audio/flac.cpp:90:14: runtime error: index 32 out of bounds for type 'int[32]'\n    #0 0x1 in jage::assets::decode_flac(x) /src/engine/assets/src/audio/flac.cpp:90:14\n"
    assert signature(ubsan) == ("runtime error: index 32 out of bounds for type 'int[32]'", "jage::assets::decode_flac engine/assets/src/audio/flac.cpp:90:14"), signature(ubsan)
    violated = ("[jage:fuzz] fatal: invariant violated: pixels.size() == width * height * 4 [/src/tools/fuzz/assets_blob_image.cpp:21] (/src/tools/fuzz/fuzz.cpp:48)\n==5==ERROR: libFuzzer: deadly signal\n"
                "    #4 0x1 in jage::fuzz::invariant_violated(char const*, char const*, int) /src/tools/fuzz/fuzz.cpp:48:5\n"
                "    #5 0x2 in (anonymous namespace)::run(std::span<unsigned char const, 18446744073709551615ul>) /src/tools/fuzz/assets_blob_image.cpp:21:9\n"
                "SUMMARY: libFuzzer: deadly signal\n")
    assert signature(violated) == ("invariant violated: pixels.size() == width * height * 4", "tools/fuzz/assets_blob_image.cpp:21"), signature(violated)
    start = time.monotonic()
    assert run_bounded([sys.executable, "-X", "utf8", "-c", "import time; time.sleep(60)"], 1) is None and time.monotonic() - start < 10, "a child past its bound is killed"
    done = run_bounded([sys.executable, "-X", "utf8", "-c", "print(1)"], 30, stdout=subprocess.PIPE)
    assert done is not None and done.stdout.strip() == b"1"
    assert run_harness_safely("x", argparse.Namespace(build="/nonexistent", out="/nonexistent", seconds=1))["result"] == "error"
    assert seed_failure([sys.executable, "-X", "utf8", "-c", "pass"]) is None
    assert seed_failure([sys.executable, "-X", "utf8", "-c", "import sys; sys.stderr.write('x: its seed generator built no seed\\n'); sys.exit(1)"]) == "x: its seed generator built no seed"
    assert budget_ok(74, 120, 8, 30) and not budget_ok(74, 240, 8, 30) and not budget_ok(74, 120, 4, 30) and budget_ok(1, 1800, 1, 30) and not budget_ok(2, 1800, 1, 30)
    assert "starved" in markdown([{"harness": "assets_font", "result": "starved", "note": "no input was mutated"}])
    table = markdown([{"harness": "assets_png", "result": "ok", "execs": 5, "exec_per_sec": 2, "cov": 3, "ft": 4, "corpus_files": 1},
                      {"harness": "assets_jpeg", "result": "crash", "crash": {"summary": "a|b", "frame": "f", "size": 7}}])
    assert table.count("\n") == 4 and "a/b in f (7 bytes)" in table, table
    fake = [sys.executable, "-X", "utf8", "-c",
            "import os, sys, time\nfor p in sys.argv[1:]:\n    print('Running: ' + p, flush=True)\n    t = time.monotonic()\n"
            "    n = os.path.basename(p)\n    time.sleep(100 if n.startswith('hang') else 0.4 if n.startswith('slow') else 0.03)\n"
            "    print('Executed %s in %d ms' % (p, (time.monotonic() - t) * 1000), flush=True)\n"]

    def corpus_of(tmp, names):
        corpus = os.path.join(tmp, "corpus")
        shutil.rmtree(corpus, ignore_errors=True)
        os.makedirs(corpus)
        for i, n in enumerate(names):
            with open(os.path.join(corpus, n), "wb") as f:
                f.write(bytes(i + 1))
        return corpus
    with temp_dir("nightly") as tmp:
        log = os.path.join(tmp, "load.log")
        fast = ["in%02d" % i for i in range(40)]
        corpus = corpus_of(tmp, fast)
        whole = bound_corpus(fake, corpus, 60, log)
        assert whole["removed"] == 0 and sorted(os.listdir(corpus)) == fast, "a pass that ends in time keeps all"
        pace = whole["seconds"]  # a slow machine sleeps longer than it is asked to
        load = bound_corpus(fake, corpus, 0.6 * pace, log)
        kept = sorted(os.listdir(corpus))
        assert load["removed"] > 0 and load["cut"] is None and len(kept) + load["removed"] == 40, (load, kept)
        corpus = corpus_of(tmp, ["slow0"] + fast)
        load = bound_corpus(fake, corpus, 0.8 * pace, log)
        kept = sorted(os.listdir(corpus))
        assert "slow0" not in kept and len(kept) >= 10, ("the slowest input goes first, the fast ones it held up stay", load, kept)
        corpus = corpus_of(tmp, fast[:3] + ["hang0"] + fast[3:])
        load = bound_corpus(fake, corpus, 1.0, log, grace=0.5)
        assert load["cut"] == os.path.join(corpus, "hang0") and os.path.exists(load["cut"]), ("an input in flight at the deadline is kept and named", load)
        failing = [sys.executable, "-X", "utf8", "-c", "import sys; sys.exit(1)"]
        corpus = corpus_of(tmp, fast)
        assert bound_corpus(failing, corpus, 0.5, log)["removed"] == 0 and len(os.listdir(corpus)) == 40, "a failing input is the run's finding"
        seed = os.path.join(tmp, "slow-seed")
        with open(seed, "wb") as f:
            f.write(b"s")
        load = bound_corpus(fake, corpus, 0.3, log, [seed])
        assert load["removed"] == 40 and os.listdir(corpus) == [] and os.path.exists(seed), ("seeds count against the time and stay", load)
    with temp_dir("nightly") as tmp:
        for name, size in (("a", 100), ("b", 300), ("c", 200), ("d", 900)):
            with open(os.path.join(tmp, name), "wb") as f:
                f.write(bytes(size))
        assert cap_corpus(tmp, 650) == 1 and sorted(os.listdir(tmp)) == ["a", "b", "c"], "the largest inputs go first"
        assert cap_corpus(tmp, 650) == 0 and cap_corpus(tmp, 0) == 3 and os.listdir(tmp) == []
    print("fuzz nightly self-test: ok")
    return 0


if __name__ == "__main__":
    sys.exit(self_test() if sys.argv[1:] == ["--self-test"] else main())
