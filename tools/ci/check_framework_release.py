#!/usr/bin/env python3
"""Verify the framework release checklist integration in .forgejo/workflows/release.yml and
run UI evidence export + gating for framework-enabled games using check_ui_evidence."""
import argparse
import json
import os
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import check_ui_evidence  # noqa: E402
from test_temp import temp_dir  # noqa: E402


def project_framework_enabled(project_dir):
    pj = pathlib.Path(project_dir) / "project.json"
    if not pj.is_file():
        return False
    data = json.loads(pj.read_text(encoding="utf-8"))
    settings = data.get("settings")
    return isinstance(settings, dict) and settings.get("framework") is True


def export_project_ui_evidence(jage_exe, project_dir, out_dir, report_path, profile="desktop",
                               targets="pc", resolutions="1280x720", checker_exe=None, no_captures=False,
                               tag="", revision=""):
    project_dir = pathlib.Path(project_dir).resolve()
    out_dir = pathlib.Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    if not project_framework_enabled(project_dir):
        report = {
            "schemaVersion": 1,
            "project": project_dir.name,
            "profile": profile,
            "status": "skipped",
            "reason": "settings.framework is not enabled",
            "targets": [],
            "findings": [],
        }
        if tag:
            report["tag"] = tag
        if revision:
            report["revision"] = revision
        if report_path:
            pathlib.Path(report_path).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        return 0, report

    summary, manifest_path = check_ui_evidence.run_exporter(
        jage_exe, project_dir, out_dir, targets, resolutions, no_captures
    )
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    check_ui_evidence.verify_manifest_structure(out_dir, manifest, expect_captures=not no_captures)
    eval_res = check_ui_evidence.evaluate_manifest(manifest)
    findings = list(eval_res.get("findings", []))

    ext_result = None
    if checker_exe:
        ext_code, ext_payload, ext_text, ext_err = check_ui_evidence.run_external_checker(checker_exe, out_dir)
        ext_result = {"returncode": ext_code, "payload": ext_payload, "output": ext_text, "stderr": ext_err}
        if ext_code != 0:
            findings.append({
                "severity": "error",
                "rule": "external.checker_failed",
                "screen": "",
                "id": "",
                "message": "external UI checker failed (" + str(ext_code) + ")",
            })

    has_error = any(f.get("severity") == "error" for f in findings)
    status = "fail" if has_error else "pass"
    mp_resolved = manifest_path.resolve()
    if mp_resolved.is_relative_to(out_dir):
        rel_manifest = out_dir.name + "/" + mp_resolved.relative_to(out_dir).as_posix()
    else:
        rel_manifest = mp_resolved.name
    report = {
        "schemaVersion": 1,
        "project": project_dir.name,
        "profile": profile,
        "manifest": rel_manifest,
        "screens": summary.get("screens", len(manifest.get("screens", []))),
        "status": status,
        "builtin": {"status": status, "errorCount": sum(1 for f in findings if f.get("severity") == "error")},
        "targets": [{"name": project_dir.name, "status": status, "manifest": rel_manifest}],
        "findings": findings,
    }
    if tag:
        report["tag"] = tag
    if revision:
        report["revision"] = revision
    if ext_result is not None:
        report["external"] = ext_result
    if report_path:
        rp = pathlib.Path(report_path)
        rp.parent.mkdir(parents=True, exist_ok=True)
        rp.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return (0 if status == "pass" else 1), report


def split_jobs(text):
    jobs = {}
    current = None
    lines = []
    in_jobs = False
    for line in text.splitlines():
        if re.match(r"^jobs:\s*$", line):
            in_jobs = True
            continue
        if not in_jobs:
            continue
        m = re.match(r"^  ([a-zA-Z0-9_-]+):\s*$", line)
        if m:
            if current is not None:
                jobs[current] = "\n".join(lines)
            current = m.group(1)
            lines = [line]
        elif current is not None:
            lines.append(line)
    if current is not None:
        jobs[current] = "\n".join(lines)
    return jobs


def check_workflow_text(text):
    findings = []
    jobs = split_jobs(text)

    vt = jobs.get("verify-tag", "")
    if not vt:
        findings.append("release.yml must define verify-tag")
    else:
        if "framework_enabled: ${{ steps.resolve.outputs.framework_enabled }}" not in vt:
            findings.append("verify-tag must expose framework_enabled output")
        if "FRAMEWORK_ENABLED=" not in vt or "settings" not in vt or "framework" not in vt:
            findings.append("verify-tag must detect settings.framework from tagged project.json")

    bm = jobs.get("build-macos", "")
    if not bm:
        findings.append("release.yml must define build-macos")
    else:
        if bm.count("needs.verify-tag.outputs.framework_enabled == 'true'") < 2:
            findings.append("build-macos must gate both framework check and artifact upload behind framework_enabled == 'true'")
        if "jage menu validate" not in bm:
            findings.append("build-macos must run jage menu validate for framework-enabled games")
        if "check_framework_release.py --export-ui-evidence" not in bm:
            findings.append("build-macos must run check_framework_release.py --export-ui-evidence for framework-enabled games")
        if "name: release-framework-evidence" not in bm:
            findings.append("build-macos must upload release-framework-evidence when framework_enabled is true")
        if "tar --no-xattrs -cf build/ship/project.tar -C build/ship project\n" in bm:
            findings.append("build-macos must pack only checklist input files into project.tar, not the entire staged project")

    up = jobs.get("upload", "")
    if not up:
        findings.append("release.yml must define upload")
    else:
        if "FRAMEWORK_ENABLED: ${{ needs.verify-tag.outputs.framework_enabled }}" not in up:
            findings.append("upload must receive FRAMEWORK_ENABLED from verify-tag")
        if 'if [ "$FRAMEWORK_ENABLED" = "true" ]; then' not in up:
            findings.append("upload must only enforce framework checklist when FRAMEWORK_ENABLED is true")
        if "incoming/release-framework-evidence/ui-evidence-report.json" not in up:
            findings.append("upload must require ui-evidence-report.json when framework is enabled")
        if "jage release verify" not in up or "--release-gate-report" not in up or "--require-release-gate" not in up:
            findings.append("upload must run jage release verify and pass --release-gate-report --require-release-gate to framework-release check")
        if "jage framework-release check" not in up:
            findings.append("upload must run jage framework-release check for framework-enabled games")
        if "--framework-enabled --framework-checklist" not in up:
            findings.append("upload must pass --framework-enabled --framework-checklist into jage release")

    return findings


def verify_repo(repo_root):
    wf = repo_root / ".forgejo" / "workflows" / "release.yml"
    if not wf.is_file():
        print("FAIL: missing " + str(wf))
        return 1
    findings = check_workflow_text(wf.read_text(encoding="utf-8"))
    if findings:
        for f in findings:
            print("FAIL: " + f)
        return 1
    print("framework_release_checklist: ok")
    return 0


def verify_real_jage(jage_exe, repo_root):
    """Run check_framework_release against the real jage binary on a framework template and a non-framework template."""
    with temp_dir("jage-fw-release-real") as tmp:
        plain = repo_root / "templates" / "game"
        rc_plain, rep_plain = export_project_ui_evidence(
            jage_exe, plain, tmp / "plain-out", tmp / "plain-report.json",
            profile="desktop", targets="pc", resolutions="1280x720", no_captures=True,
        )
        if rc_plain != 0 or rep_plain["status"] != "skipped":
            raise RuntimeError("real jage: non-framework template must skip: " + str(rep_plain))

        coop = repo_root / "templates" / "coop"
        rc_coop, rep_coop = export_project_ui_evidence(
            jage_exe, coop, tmp / "coop-out", tmp / "coop-report.json",
            profile="desktop", targets="pc", resolutions="1280x720", no_captures=True,
        )
        if rc_coop != 0 or rep_coop["status"] != "pass" or rep_coop.get("profile") != "desktop":
            raise RuntimeError("real jage: framework template coop failed UI evidence export/gate: " + str(rep_coop))
    print("framework_release_evidence (real jage): ok")
    return 0


def self_test():
    repo_root = pathlib.Path(__file__).resolve().parents[2]
    wf_text = (repo_root / ".forgejo" / "workflows" / "release.yml").read_text(encoding="utf-8")
    if check_workflow_text(wf_text):
        raise RuntimeError("self-test: current release.yml failed: " + str(check_workflow_text(wf_text)))

    for label, old, new in [
        ("missing framework_enabled output", "framework_enabled: ${{ steps.resolve.outputs.framework_enabled }}", ""),
        ("missing conditional guard", "needs.verify-tag.outputs.framework_enabled == 'true'", "true"),
        ("missing framework-release check", "jage framework-release check", "true"),
        ("missing release-gate-report", "--require-release-gate", ""),
        ("missing --framework-checklist", "--framework-enabled --framework-checklist", "--profile desktop"),
    ]:
        mutated = wf_text.replace(old, new, 1)
        if not check_workflow_text(mutated):
            raise RuntimeError("self-test: failed to catch " + label)

    with temp_dir("jage-fw-release-selftest") as tmp:
        mock_jage = tmp / "mock_jage.py"
        mock_jage.write_text(
            "import json, pathlib, sys\n"
            "args = sys.argv[1:]\n"
            "proj = pathlib.Path(args[args.index('--project') + 1])\n"
            "out = pathlib.Path(args[args.index('--out') + 1])\n"
            "out.mkdir(parents=True, exist_ok=True)\n"
            "pj = json.loads((proj / 'project.json').read_text(encoding='utf-8'))\n"
            "fg = '#2b2f3a' if pj.get('bad_contrast') else '#faf9f5'\n"
            "manifest = {\n"
            "    'schemaVersion': 1,\n"
            "    'screens': [{'id': 'main', 'initialFocus': 'play', 'nodes': [{'id': 'play'}], 'edges': [], 'screenReader': {'present': True, 'title': 'Main', 'nodes': [{'id': 'play', 'label': 'Play'}]}}],\n"
            "    'text': [{'screen': 'main', 'id': 'play', 'role': 'button', 'capture': '1280x720', 'bodyHeightPx': 18.0, 'smallestGlyphPx': 9.4}],\n"
            "    'contrast': [{'screen': 'main', 'id': 'play', 'role': 'text', 'fg': fg, 'layers': ['#20232b'], 'backdrop': 'opaque'}, {'screen': 'main', 'id': 'play-focus', 'role': 'focus-indicator', 'fg': '#ffd273', 'layers': ['#20232b'], 'backdrop': 'opaque'}],\n"
            "}\n"
            "mp = out / 'manifest.json'\n"
            "mp.write_text(json.dumps(manifest), encoding='utf-8')\n"
            "print(json.dumps({'manifest': str(mp), 'screens': 1}))\n",
            encoding="utf-8",
        )

        plain = tmp / "plain"
        plain.mkdir()
        (plain / "project.json").write_text('{"name":"Plain","settings":{}}\n', encoding="utf-8")
        rc_plain, rep_plain = export_project_ui_evidence(
            mock_jage, plain, tmp / "out-plain", tmp / "rep-plain.json", profile="desktop", no_captures=True
        )
        if rc_plain != 0 or rep_plain["status"] != "skipped" or rep_plain["profile"] != "desktop":
            raise RuntimeError("self-test: plain game must skip cleanly: " + str(rep_plain))
        if rep_plain["project"] != "plain" or "/" in rep_plain["project"] or "\\" in rep_plain["project"]:
            raise RuntimeError("self-test: skipped report must record only the project folder name: " + str(rep_plain))

        fw = tmp / "fw"
        fw.mkdir()
        (fw / "project.json").write_text('{"name":"Fw","settings":{"framework":true}}\n', encoding="utf-8")
        rc_ok, rep_ok = export_project_ui_evidence(
            mock_jage, fw, tmp / "out-fw", tmp / "rep-fw.json", profile="mobile", no_captures=True,
            tag="release-1.0.0", revision="0123456789abcdef0123456789abcdef01234567"
        )
        if rc_ok != 0 or rep_ok["status"] != "pass" or rep_ok["profile"] != "mobile":
            raise RuntimeError("self-test: valid framework game must pass with profile preserved: " + str(rep_ok))
        if rep_ok["project"] != "fw" or pathlib.Path(rep_ok["manifest"]).is_absolute() or pathlib.Path(rep_ok["targets"][0]["manifest"]).is_absolute():
            raise RuntimeError("self-test: UI evidence report must not contain absolute paths: " + str(rep_ok))
        if rep_ok.get("tag") != "release-1.0.0" or rep_ok.get("revision") != "0123456789abcdef0123456789abcdef01234567":
            raise RuntimeError("self-test: UI evidence report must preserve tag and revision: " + str(rep_ok))

        (fw / "project.json").write_text('{"name":"Fw","bad_contrast":true,"settings":{"framework":true}}\n', encoding="utf-8")
        rc_bad, rep_bad = export_project_ui_evidence(
            mock_jage, fw, tmp / "out-bad", tmp / "rep-bad.json", profile="desktop", no_captures=True
        )
        if rc_bad == 0 or rep_bad["status"] != "fail":
            raise RuntimeError("self-test: low-contrast framework game must fail: " + str(rep_bad))

        mock_checker = tmp / "mock_checker.py"
        mock_checker.write_text('import json, sys\nprint(json.dumps({"status": "pass"}))\n', encoding="utf-8")
        (fw / "project.json").write_text('{"name":"Fw","settings":{"framework":true}}\n', encoding="utf-8")
        rc_ext, rep_ext = export_project_ui_evidence(
            mock_jage, fw, tmp / "out-ext", tmp / "rep-ext.json", profile="desktop", checker_exe=mock_checker, no_captures=True
        )
        if rc_ext != 0 or rep_ext["status"] != "pass" or not rep_ext.get("external") or rep_ext["external"]["returncode"] != 0:
            raise RuntimeError("self-test: external checker must pass cleanly: " + str(rep_ext))

    print("check_framework_release self-test: ok")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Verify framework release checklist workflow and export project UI evidence.")
    parser.add_argument("root", nargs="?", default=".", help="Repository root for workflow verification")
    parser.add_argument("--self-test", action="store_true", help="Run structural and UI evidence self-tests")
    parser.add_argument("--verify-real-jage", action="store_true", help="Run UI evidence export against a real jage binary on templates")
    parser.add_argument("--export-ui-evidence", action="store_true", help="Export and evaluate UI evidence for one project")
    parser.add_argument("--jage", help="Path to jage CLI executable")
    parser.add_argument("--project", help="Project directory")
    parser.add_argument("--profile", default="desktop", help="Release profile")
    parser.add_argument("--out", help="Output directory for exported UI evidence")
    parser.add_argument("--report", help="Path to write JSON gate report")
    parser.add_argument("--targets", default="pc", help="Comma-separated target list")
    parser.add_argument("--resolutions", default="1280x720", help="Comma-separated WxH resolutions")
    parser.add_argument("--checker", default=os.environ.get("JAGE_UI_CHECKER", ""), help="Optional external UI checker executable")
    parser.add_argument("--tag", default="", help="Optional release tag recorded in the UI evidence report")
    parser.add_argument("--revision", default="", help="Optional source revision recorded in the UI evidence report")
    parser.add_argument("--no-captures", action="store_true", help="Skip PNG screenshot verification (manifest-only export)")
    args = parser.parse_args()

    if args.self_test:
        return self_test()
    if args.verify_real_jage:
        if not args.jage:
            parser.error("--verify-real-jage requires --jage")
        return verify_real_jage(pathlib.Path(args.jage), pathlib.Path(args.root).resolve())
    if args.export_ui_evidence:
        if not args.jage or not args.project or not args.out:
            parser.error("--export-ui-evidence requires --jage, --project and --out")
        rc, _ = export_project_ui_evidence(
            pathlib.Path(args.jage), pathlib.Path(args.project), pathlib.Path(args.out),
            args.report, args.profile, args.targets, args.resolutions,
            pathlib.Path(args.checker) if args.checker else None, args.no_captures,
            tag=args.tag, revision=args.revision,
        )
        return rc
    return verify_repo(pathlib.Path(args.root).resolve())


if __name__ == "__main__":
    sys.exit(main())
