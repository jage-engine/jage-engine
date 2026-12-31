#!/usr/bin/env python3
"""Export UI evidence for enabled templates and starter, verify focus reachability,
WCAG 2.1 AA text and focus-indicator contrast, legible text height, and screen-reader
coverage across passing templates and deliberately broken cases, and optionally run an
external UI checker (--checker / JAGE_UI_CHECKER)."""
import argparse
import json
import os
import pathlib
import struct
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

MIN_TEXT_CONTRAST = 4.5
MIN_FOCUS_CONTRAST = 3.0
MIN_BODY_HEIGHT_720P = 12.0


def png_dimensions(path):
    data = path.read_bytes()
    if len(data) < 24 or data[:8] != b"\x89PNG\r\n\x1a\n" or data[12:16] != b"IHDR":
        raise ValueError("not a PNG file: " + str(path))
    return struct.unpack(">II", data[16:24])


def parse_hex_rgba(text):
    raw = str(text or "").strip()
    if raw.startswith("#"):
        raw = raw[1:]
    if len(raw) == 6:
        r, g, b = int(raw[0:2], 16), int(raw[2:4], 16), int(raw[4:6], 16)
        return r / 255.0, g / 255.0, b / 255.0, 1.0
    if len(raw) == 8:
        r, g, b, a = int(raw[0:2], 16), int(raw[2:4], 16), int(raw[4:6], 16), int(raw[6:8], 16)
        return r / 255.0, g / 255.0, b / 255.0, a / 255.0
    raise ValueError("invalid hex colour: " + str(text))


def alpha_over(top, bottom):
    tr, tg, tb, ta = top
    br, bg, bb, ba = bottom
    out_a = ta + ba * (1.0 - ta)
    if out_a <= 1e-6:
        return 0.0, 0.0, 0.0, 0.0
    r = (tr * ta + br * ba * (1.0 - ta)) / out_a
    g = (tg * ta + bg * ba * (1.0 - ta)) / out_a
    b = (tb * ta + bb * ba * (1.0 - ta)) / out_a
    return r, g, b, out_a


def relative_luminance(rgb):
    def chan(c):
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4
    return 0.2126 * chan(rgb[0]) + 0.7152 * chan(rgb[1]) + 0.0722 * chan(rgb[2])


def contrast_ratio(fg_hex, layers, backdrop, scene_samples):
    fg = parse_hex_rgba(fg_hex)
    layer_rgba = [parse_hex_rgba(c) for c in (layers or [])]
    if backdrop == "scene":
        samples = [parse_hex_rgba(c) for c in (scene_samples or ["#000000", "#ffffff"])]
    else:
        samples = [(0.0, 0.0, 0.0, 1.0)]
    worst = None
    for base in samples:
        bg = base
        for lay in layer_rgba:
            bg = alpha_over(lay, bg)
        comp_fg = alpha_over(fg, bg)
        l1 = relative_luminance(comp_fg)
        l2 = relative_luminance(bg)
        hi, lo = (l1, l2) if l1 >= l2 else (l2, l1)
        ratio = (hi + 0.05) / (lo + 0.05)
        if worst is None or ratio < worst:
            worst = ratio
    return worst if worst is not None else 1.0


def evaluate_manifest(manifest):
    """Evaluate engine-native UI evidence invariants: focus reachability, WCAG 2.1 AA
    text and focus-indicator contrast, legible body height, and screen-reader coverage."""
    findings = []

    def fail(rule, screen, item_id, message):
        findings.append({
            "severity": "error",
            "rule": rule,
            "screen": screen,
            "id": item_id,
            "message": message,
        })

    focus_indicators = {}
    for entry in manifest.get("contrast", []):
        role = entry.get("role", "")
        scr = entry.get("screen", "")
        cid = entry.get("id", "")
        if role == "focus-indicator":
            focus_indicators.setdefault(scr, set()).add(cid)
        if role in ("text", "focus-indicator"):
            ratio = contrast_ratio(
                entry.get("fg", "#000000"),
                entry.get("layers", []),
                entry.get("backdrop", "opaque"),
                entry.get("sceneSamples", []),
            )
            limit = MIN_TEXT_CONTRAST if role == "text" else MIN_FOCUS_CONTRAST
            if ratio + 1e-6 < limit:
                rule = "contrast.text" if role == "text" else "contrast.focus_indicator"
                fail(rule, scr, cid, "contrast %.2f:1 below %.1f:1" % (ratio, limit))

    for scr in manifest.get("screens", []):
        sid = scr.get("id", "")
        nodes = scr.get("nodes", [])
        node_ids = [n.get("id", "") for n in nodes if n.get("id")]
        node_set = set(node_ids)
        if not node_ids:
            continue

        initial = scr.get("initialFocus", "")
        if not initial or initial not in node_set:
            fail("focus.missing_initial", sid, initial, "initialFocus missing or not in focus nodes")
        else:
            adj = {nid: [] for nid in node_ids}
            for edge in scr.get("edges", []):
                src, dst = edge.get("from", ""), edge.get("to", "")
                if src in adj and dst in node_set:
                    adj[src].append(dst)
            reached = set()
            stack = [initial]
            while stack:
                cur = stack.pop()
                if cur in reached:
                    continue
                reached.add(cur)
                for nxt in adj.get(cur, ()):
                    if nxt not in reached:
                        stack.append(nxt)
            for nid in node_ids:
                if nid not in reached:
                    fail("focus.unreachable", sid, nid, "focus node unreachable from " + initial)
            if len(node_ids) > 1:
                for nid in node_ids:
                    if not adj.get(nid):
                        fail("focus.dead_end", sid, nid, "focus node has no outgoing navigation edge")

        scr_focus_cues = focus_indicators.get(sid, set())
        for nid in node_ids:
            expected_id = nid + "-focus"
            if expected_id not in scr_focus_cues and not any(c.startswith(expected_id) for c in scr_focus_cues):
                fail("contrast.missing_focus_indicator", sid, nid, "focusable node has no visual :focus style change")

        sr = scr.get("screenReader")
        if not isinstance(sr, dict) or not isinstance(sr.get("nodes"), list) or not sr.get("nodes"):
            fail("screen_reader.missing_tree", sid, "", "screenReader tree absent on screen with focus nodes")
        else:
            sr_by_id = {n.get("id", ""): n for n in sr.get("nodes", []) if n.get("id")}
            for nid in node_ids:
                sr_node = sr_by_id.get(nid)
                if sr_node is None or not str(sr_node.get("label", "")).strip():
                    fail("screen_reader.missing_node", sid, nid, "focusable node missing accessible screenReader entry")

    for entry in manifest.get("text", []):
        scr = entry.get("screen", "")
        tid = entry.get("id", "")
        res = str(entry.get("capture") or entry.get("resolution") or "1280x720")
        height = 720.0
        if "x" in res:
            try:
                height = float(res.split("x", 1)[1])
            except ValueError:
                height = 720.0
        min_body = MIN_BODY_HEIGHT_720P * (height / 720.0)
        body = float(entry.get("bodyHeightPx", 0.0))
        if body + 1e-6 < min_body:
            fail("text.body_too_small", scr, tid, "bodyHeightPx %.2f below %.2f at %s" % (body, min_body, res))

    status = "pass" if not findings else "fail"
    return {"status": status, "findings": findings}


def discover_enabled_projects(repo_root):
    projects = []
    starter = repo_root / "engine" / "framework" / "starter"
    if (starter / "assets" / "ui" / "menus" / "menus.json").is_file():
        projects.append(("starter", starter))
    templates_dir = repo_root / "templates"
    if templates_dir.is_dir():
        for child in sorted(templates_dir.iterdir()):
            pj = child / "project.json"
            if not pj.is_file():
                continue
            data = json.loads(pj.read_text(encoding="utf-8"))
            if data.get("settings", {}).get("framework") is True:
                projects.append((child.name, child))
    return projects


def run_exporter(jage_exe, project_dir, out_dir, targets, resolutions, no_captures):
    base = [sys.executable, "-X", "utf8", str(jage_exe)] if str(jage_exe).endswith(".py") else [str(jage_exe)]
    cmd = base + [
        "ui", "evidence",
        "--project", str(project_dir),
        "--out", str(out_dir),
        "--targets", targets,
        "--resolutions", resolutions,
        "--json",
    ]
    if no_captures:
        cmd.append("--no-captures")
    env = dict(os.environ)
    env["JAGE_BATCH"] = "1"
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    if proc.returncode != 0:
        raise RuntimeError(
            "jage ui evidence failed (" + str(proc.returncode) + "): "
            + (proc.stdout.strip() + " " + proc.stderr.strip()).strip()
        )
    try:
        summary = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise RuntimeError("jage ui evidence wrote invalid JSON on stdout: " + str(exc) + " stderr=" + proc.stderr.strip())
    manifest_path = pathlib.Path(summary["manifest"])
    if not manifest_path.is_file():
        raise RuntimeError("manifest missing at " + str(manifest_path))
    return summary, manifest_path


def verify_manifest_structure(evidence_dir, manifest, expect_captures):
    if manifest.get("schemaVersion") != 1:
        raise RuntimeError("unexpected schemaVersion")
    screens = manifest.get("screens", [])
    if not screens:
        raise RuntimeError("manifest has no screens")
    if not manifest.get("text"):
        raise RuntimeError("manifest has no text entries")
    if not manifest.get("contrast"):
        raise RuntimeError("manifest has no contrast entries")
    gen = manifest.get("generator")
    if isinstance(gen, dict) and isinstance(gen.get("command"), str):
        cmd = gen["command"]
        if "/" in cmd or "\\" in cmd or ":" in cmd:
            raise RuntimeError("manifest generator.command must not contain caller paths: " + cmd)
    if expect_captures:
        shots = manifest.get("screenshots", [])
        if not shots:
            raise RuntimeError("manifest has no screenshots")
        for shot in shots:
            img_path = evidence_dir / shot["file"]
            if not img_path.is_file():
                raise RuntimeError("missing screenshot " + str(img_path))
            ew, eh = (int(x) for x in shot["resolution"].split("x", 1))
            aw, ah = png_dimensions(img_path)
            if (aw, ah) != (ew, eh):
                raise RuntimeError(
                    "screenshot " + shot["file"] + " size " + str(aw) + "x" + str(ah) + " != " + shot["resolution"]
                )


def run_external_checker(checker_exe, evidence_dir):
    base = [sys.executable, "-X", "utf8", str(checker_exe)] if str(checker_exe).endswith(".py") else [str(checker_exe)]
    cmd = base + ["ui-check", str(evidence_dir), "--json"]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    payload = None
    text = proc.stdout.strip()
    if text:
        try:
            payload = json.loads(text)
        except json.JSONDecodeError:
            payload = None
    return proc.returncode, payload, proc.stdout, proc.stderr


def has_rule_prefix(findings, prefix):
    if not isinstance(findings, list):
        return False
    for item in findings:
        if item.get("severity") == "error" and str(item.get("rule", "")).startswith(prefix):
            return True
    return False


def make_broken_projects(starter_dir, work_dir):
    cases = []

    focus_dir = work_dir / "broken-focus"
    copy_project(starter_dir, focus_dir)
    main_xml = focus_dir / "assets" / "ui" / "menus" / "main.xml"
    main_xml.write_text(
        "<UI><VisualElement class=\"starter starter--main\"><VisualElement class=\"starter__panel\">"
        "<Label class=\"starter__title\" text=\"BrokenFocus\"/>"
        "<Button name=\"play\" class=\"jage-menu__button starter__primary\" loc=\"menu.play\" "
        "style=\"position: absolute; left: 0px; top: 0px; width: 90px; height: 36px;\"/>"
        "<Button name=\"stranded\" class=\"jage-menu__button\" text=\"Stranded\" "
        "style=\"position: absolute; left: 0px; top: 0px; width: 90px; height: 36px;\"/>"
        "</VisualElement></VisualElement></UI>\n",
        encoding="utf-8",
    )
    cases.append(("broken-focus", focus_dir, "focus."))

    contrast_dir = work_dir / "broken-contrast"
    copy_project(starter_dir, contrast_dir)
    uss = contrast_dir / "assets" / "ui" / "menus" / "starter.uss"
    uss.write_text(
        uss.read_text(encoding="utf-8") + "\n.starter__primary { background-color: #20232b; color: #2b2f3a; }\n",
        encoding="utf-8",
    )
    cases.append(("broken-contrast", contrast_dir, "contrast."))

    size_dir = work_dir / "broken-size"
    copy_project(starter_dir, size_dir)
    uss = size_dir / "assets" / "ui" / "menus" / "starter.uss"
    uss.write_text(
        uss.read_text(encoding="utf-8") + "\n.starter .jage-menu__button { font-size: 6px; }\n",
        encoding="utf-8",
    )
    cases.append(("broken-size", size_dir, "text."))

    return cases


def run_gate(jage_exe, repo_root, checker_exe, out_dir, report_path, targets, resolutions, require_checker, no_captures):
    enabled = discover_enabled_projects(repo_root)
    if not enabled:
        raise RuntimeError("no enabled templates or starter found under " + str(repo_root))
    starter_dir = repo_root / "engine" / "framework" / "starter"
    if not starter_dir.is_dir():
        raise RuntimeError("starter project missing at " + str(starter_dir))

    if require_checker and not checker_exe:
        raise RuntimeError("--require-checker set but neither --checker nor JAGE_UI_CHECKER is provided")

    report = {
        "schemaVersion": 1,
        "builtinChecker": True,
        "checker": str(checker_exe) if checker_exe else None,
        "targets": [],
        "status": "pass",
    }
    failures = []

    with temp_dir("jage-ui-evidence-gate") as tmp_path:
        work_root = pathlib.Path(out_dir) if out_dir else tmp_path
        work_root.mkdir(parents=True, exist_ok=True)
        broken_root = tmp_path / "broken-projects"
        broken_root.mkdir(parents=True, exist_ok=True)

        for name, proj_dir in enabled:
            ev_dir = work_root / name
            summary, manifest_path = run_exporter(jage_exe, proj_dir, ev_dir, targets, resolutions, no_captures)
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            verify_manifest_structure(ev_dir, manifest, not no_captures)
            builtin = evaluate_manifest(manifest)
            entry = {
                "name": name,
                "expected": "pass",
                "evidence": str(manifest_path),
                "exportSummary": summary,
                "builtin": builtin,
                "status": builtin["status"],
            }
            if builtin["status"] != "pass":
                failures.append(
                    name + ": built-in UI gate failed (" + str(len(builtin["findings"])) + " findings): "
                    + "; ".join(f["rule"] + "@" + f["screen"] + "/" + f["id"] + ": " + f["message"] for f in builtin["findings"][:5])
                )
            if checker_exe:
                rc, payload, raw_out, raw_err = run_external_checker(checker_exe, ev_dir)
                entry["checkerExit"] = rc
                entry["checkerReport"] = payload if payload is not None else {"raw": raw_out, "stderr": raw_err}
                if rc != 0 or not isinstance(payload, dict) or payload.get("status") != "pass":
                    entry["status"] = "fail"
                    failures.append(name + ": external checker expected pass (exit 0), got exit " + str(rc))
            report["targets"].append(entry)

        for name, proj_dir, rule_prefix in make_broken_projects(starter_dir, broken_root):
            ev_dir = work_root / name
            summary, manifest_path = run_exporter(jage_exe, proj_dir, ev_dir, targets, resolutions, True)
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            verify_manifest_structure(ev_dir, manifest, False)
            builtin = evaluate_manifest(manifest)
            entry = {
                "name": name,
                "expected": "fail:" + rule_prefix,
                "evidence": str(manifest_path),
                "exportSummary": summary,
                "builtin": builtin,
                "status": "pass",
            }
            if builtin["status"] != "fail" or not has_rule_prefix(builtin["findings"], rule_prefix):
                entry["status"] = "fail"
                failures.append(
                    name + ": built-in UI gate expected fail with rule " + rule_prefix + "*, got " + str(builtin["status"])
                )
            if checker_exe:
                rc, payload, raw_out, raw_err = run_external_checker(checker_exe, ev_dir)
                entry["checkerExit"] = rc
                entry["checkerReport"] = payload if payload is not None else {"raw": raw_out, "stderr": raw_err}
                findings = payload.get("findings", []) if isinstance(payload, dict) else []
                if rc != 1 or not isinstance(payload, dict) or payload.get("status") != "fail" or not has_rule_prefix(findings, rule_prefix):
                    entry["status"] = "fail"
                    failures.append(
                        name + ": external checker expected fail (exit 1) with rule " + rule_prefix + "*, got exit " + str(rc)
                    )
            report["targets"].append(entry)

    if failures:
        report["status"] = "fail"
        report["failures"] = failures
    if report_path:
        rp = pathlib.Path(report_path)
        rp.parent.mkdir(parents=True, exist_ok=True)
        rp.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if failures:
        for line in failures:
            print("FAIL: " + line)
        return 1
    print(
        "ui-evidence-gate: " + report["status"] + " (" + str(len(report["targets"])) + " targets, builtin=on"
        + (", checker=" + str(report["checker"]) if report["checker"] else "") + ")"
    )
    return 0


def self_test():
    # Direct unit checks of evaluate_manifest on edge cases: passing, unreachable focus, low contrast, missing :focus cue, tiny text, missing screen-reader node.
    good_manifest = {
        "schemaVersion": 1,
        "screens": [{
            "id": "main",
            "initialFocus": "play",
            "nodes": [{"id": "play"}, {"id": "quit"}],
            "edges": [{"from": "play", "dir": "down", "to": "quit"}, {"from": "quit", "dir": "up", "to": "play"}],
            "screenReader": {"title": "Main", "nodes": [{"id": "play", "label": "Play"}, {"id": "quit", "label": "Quit"}]},
        }],
        "text": [{"screen": "main", "id": "play", "role": "button", "capture": "1280x720", "bodyHeightPx": 18.0, "smallestGlyphPx": 9.4}],
        "contrast": [
            {"screen": "main", "id": "play", "role": "text", "fg": "#faf9f5", "layers": ["#20232b"], "backdrop": "opaque"},
            {"screen": "main", "id": "play-focus", "role": "focus-indicator", "fg": "#ffd273", "layers": ["#20232b"], "backdrop": "opaque"},
            {"screen": "main", "id": "quit-focus", "role": "focus-indicator", "fg": "#ffd273", "layers": ["#20232b"], "backdrop": "opaque"},
        ],
    }
    res_good = evaluate_manifest(good_manifest)
    if res_good["status"] != "pass":
        raise RuntimeError("self-test: expected good_manifest to pass: " + str(res_good))

    # generator.command without caller paths passes verify_manifest_structure; a path in command is refused.
    good_with_cmd = json.loads(json.dumps(good_manifest))
    good_with_cmd["generator"] = {"command": "jage ui evidence --project"}
    verify_manifest_structure(pathlib.Path("."), good_with_cmd, expect_captures=False)
    bad_with_path = json.loads(json.dumps(good_manifest))
    bad_with_path["generator"] = {"command": "jage ui evidence --project /Users/alice/game"}
    try:
        verify_manifest_structure(pathlib.Path("."), bad_with_path, expect_captures=False)
    except RuntimeError as exc:
        if "caller paths" not in str(exc):
            raise
    else:
        raise RuntimeError("self-test: generator.command with host path must fail verify_manifest_structure")

    # Missing :focus cue fails with contrast.missing_focus_indicator
    no_focus_cue = json.loads(json.dumps(good_manifest))
    no_focus_cue["contrast"] = [c for c in no_focus_cue["contrast"] if c["id"] != "quit-focus"]
    res_nfc = evaluate_manifest(no_focus_cue)
    if res_nfc["status"] != "fail" or not has_rule_prefix(res_nfc["findings"], "contrast.missing_focus_indicator"):
        raise RuntimeError("self-test: missing focus cue must fail: " + str(res_nfc))

    # Missing screenReader node fails with screen_reader.missing_node
    no_sr = json.loads(json.dumps(good_manifest))
    no_sr["screens"][0]["screenReader"]["nodes"] = [{"id": "play", "label": "Play"}]
    res_nsr = evaluate_manifest(no_sr)
    if res_nsr["status"] != "fail" or not has_rule_prefix(res_nsr["findings"], "screen_reader.missing_node"):
        raise RuntimeError("self-test: missing screenReader node must fail: " + str(res_nsr))

    with temp_dir("jage-ui-evidence-selftest") as tmp:
        repo = tmp / "repo"
        for rel in ("engine/framework/starter", "templates/coop"):
            p = repo / rel
            (p / "assets/ui/menus").mkdir(parents=True, exist_ok=True)
            (p / "assets/ui/menus/menus.json").write_text('{"format":"jage-menus","version":1,"screens":[]}\n', encoding="utf-8")
            (p / "assets/ui/menus/main.xml").write_text("<UI><Button name=\"play\" text=\"Play\"/></UI>\n", encoding="utf-8")
            (p / "assets/ui/menus/starter.uss").write_text(".starter {}\n", encoding="utf-8")
            if rel.startswith("templates/"):
                (p / "project.json").write_text('{"settings":{"framework":true}}\n', encoding="utf-8")

        mock_jage = tmp / "mock_jage.py"
        mock_jage.write_text(
            "import json, pathlib, sys\n"
            "sys.stderr.write('diagnostic noise on stderr must not break JSON parsing\\n')\n"
            "args = sys.argv[1:]\n"
            "proj = pathlib.Path(args[args.index('--project') + 1])\n"
            "out = pathlib.Path(args[args.index('--out') + 1])\n"
            "out.mkdir(parents=True, exist_ok=True)\n"
            "xml = (proj / 'assets/ui/menus/main.xml').read_text(encoding='utf-8')\n"
            "uss = (proj / 'assets/ui/menus/starter.uss').read_text(encoding='utf-8')\n"
            "nodes = [{'id': 'play'}]\n"
            "edges = []\n"
            "sr_nodes = [{'id': 'play', 'label': 'Play'}]\n"
            "contrast = [\n"
            "    {'screen': 'main', 'id': 'play', 'role': 'text', 'fg': '#2b2f3a' if '#2b2f3a' in uss else '#faf9f5', 'layers': ['#20232b'], 'backdrop': 'opaque'},\n"
            "    {'screen': 'main', 'id': 'play-focus', 'role': 'focus-indicator', 'fg': '#ffd273', 'layers': ['#20232b'], 'backdrop': 'opaque'},\n"
            "]\n"
            "if 'stranded' in xml:\n"
            "    nodes.append({'id': 'stranded'})\n"
            "    sr_nodes.append({'id': 'stranded', 'label': 'Stranded'})\n"
            "    contrast.append({'screen': 'main', 'id': 'stranded-focus', 'role': 'focus-indicator', 'fg': '#ffd273', 'layers': ['#20232b'], 'backdrop': 'opaque'})\n"
            "body_px = 6.0 if '6px' in uss else 18.0\n"
            "manifest = {\n"
            "    'schemaVersion': 1,\n"
            "    'screens': [{'id': 'main', 'initialFocus': 'play', 'nodes': nodes, 'edges': edges, 'screenReader': {'title': 'Main', 'nodes': sr_nodes}}],\n"
            "    'text': [{'screen': 'main', 'id': 'play', 'role': 'button', 'capture': '1280x720', 'bodyHeightPx': body_px, 'smallestGlyphPx': body_px * 0.52}],\n"
            "    'contrast': contrast,\n"
            "}\n"
            "mp = out / 'manifest.json'\n"
            "mp.write_text(json.dumps(manifest), encoding='utf-8')\n"
            "print(json.dumps({'manifest': str(mp), 'screens': 1}))\n",
            encoding="utf-8",
        )

        # 1. Built-in gate alone (no external checker): passes valid templates and fails all 3 broken fixtures (also verifies stderr isolation)
        report_builtin = tmp / "report-builtin.json"
        rc_b = run_gate(mock_jage, repo, None, tmp / "out-builtin", report_builtin, "pc", "1280x720", False, True)
        if rc_b != 0:
            raise RuntimeError("self-test: built-in gate failed")
        saved_b = json.loads(report_builtin.read_text(encoding="utf-8"))
        if saved_b["status"] != "pass" or len(saved_b["targets"]) != 5:
            raise RuntimeError("self-test: unexpected built-in gate report: " + str(saved_b))
        for t in saved_b["targets"]:
            if t["status"] != "pass":
                raise RuntimeError("self-test: unexpected target status: " + str(t))

        # 2. --require-checker without checker fails cleanly
        try:
            run_gate(mock_jage, repo, None, tmp / "out-req", None, "pc", "1280x720", True, True)
            raise RuntimeError("self-test: --require-checker without checker must raise")
        except RuntimeError as exc:
            if "--require-checker" not in str(exc):
                raise

        # 3. External checker alongside built-in gate
        mock_checker = tmp / "mock_checker.py"
        mock_checker.write_text(
            "import json, pathlib, sys\n"
            "ev = pathlib.Path(sys.argv[2])\n"
            "m = json.loads((ev / 'manifest.json').read_text(encoding='utf-8'))\n"
            "findings = []\n"
            "if any(n['id'] == 'stranded' for n in m['screens'][0]['nodes']):\n"
            "    findings.append({'severity': 'error', 'rule': 'focus.unreachable'})\n"
            "if any(c['fg'] == '#2b2f3a' for c in m['contrast']):\n"
            "    findings.append({'severity': 'error', 'rule': 'contrast.text'})\n"
            "if any(t['bodyHeightPx'] < 12.0 for t in m['text']):\n"
            "    findings.append({'severity': 'error', 'rule': 'text.body_too_small'})\n"
            "status = 'fail' if findings else 'pass'\n"
            "print(json.dumps({'status': status, 'findings': findings}))\n"
            "sys.exit(1 if findings else 0)\n",
            encoding="utf-8",
        )
        report_file = tmp / "report-ext.json"
        rc = run_gate(mock_jage, repo, mock_checker, tmp / "out-ext", report_file, "pc", "1280x720", True, True)
        if rc != 0:
            raise RuntimeError("self-test: expected external checker gate to pass")
        saved = json.loads(report_file.read_text(encoding="utf-8"))
        if saved["status"] != "pass" or len(saved["targets"]) != 5:
            raise RuntimeError("self-test: unexpected external gate report: " + str(saved))

        # 4. A template with poor contrast MUST fail the built-in gate (no silent pass)
        (repo / "templates/coop/assets/ui/menus/starter.uss").write_text(".starter__primary { color: #2b2f3a; }\n", encoding="utf-8")
        rc_fail = run_gate(mock_jage, repo, None, tmp / "out-fail", None, "pc", "1280x720", False, True)
        if rc_fail == 0:
            raise RuntimeError("self-test: low-contrast template must fail built-in gate")

    print("check_ui_evidence self-test: ok")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Export UI evidence and run built-in + optional external UI gate.")
    parser.add_argument("--self-test", action="store_true", help="Run built-in and external checker self-test")
    parser.add_argument("--jage", help="Path to the jage CLI executable")
    parser.add_argument("--root", default=".", help="Repository root containing starter and templates")
    parser.add_argument("--checker", default=os.environ.get("JAGE_UI_CHECKER", ""), help="External UI checker executable")
    parser.add_argument("--out", help="Directory to keep exported evidence directories")
    parser.add_argument("--report", help="Path to write the JSON gate report")
    parser.add_argument("--targets", default="pc", help="Comma-separated target list")
    parser.add_argument("--resolutions", default="1280x720", help="Comma-separated WxH capture resolutions")
    parser.add_argument("--require-checker", action="store_true", help="Fail if no external checker executable is configured")
    parser.add_argument("--no-captures", action="store_true", help="Skip PNG screenshot capture on passing templates")
    args = parser.parse_args()

    if args.self_test:
        return self_test()
    if not args.jage:
        parser.error("--jage is required unless --self-test is passed")
    return run_gate(
        pathlib.Path(args.jage),
        pathlib.Path(args.root).resolve(),
        pathlib.Path(args.checker) if args.checker else None,
        args.out,
        args.report,
        args.targets,
        args.resolutions,
        args.require_checker,
        args.no_captures,
    )


if __name__ == "__main__":
    sys.exit(main())
