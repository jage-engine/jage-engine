"""cli.project: `jage project` and `jage new` as a reader of the tool contract sees them (manual 39, "Templates"). Usage: project.py <jage>.

jage project templates --json lists every template folder of templates/ that holds template.json and project.json, and the built-in empty;
jage new makes a project from each of them, a template whose project.json enables the framework with its own menus and --framework adding nothing; --check answers with exit 0 whatever it found and writes nothing, an empty name, no name and an
unknown argument among them; a new project holds no CI files; after -- the name is read as typed; a refusal exits 1 with its sentence as the last line of stdout, a usage error
without --check exits 2."""
import json
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

root = pathlib.Path(__file__).resolve().parents[1]
jage = os.path.abspath(sys.argv[1])
findings = []
env = dict(os.environ, JAGE_BATCH="1")


def run(*args):
    return subprocess.run([jage, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=600)


def last_line(text):
    lines = [line for line in text.splitlines() if line.strip()]
    return lines[-1] if lines else ""


listing = run("project", "templates", "--json")
if listing.returncode != 0:
    print(f"cli.project: jage project templates --json exits {listing.returncode}: {listing.stdout.strip()[-400:]}")
    sys.exit(1)
templates = json.loads(listing.stdout)["templates"]
ids = [t["id"] for t in templates]
folders = sorted(p.name for p in (root / "templates").iterdir() if (p / "template.json").is_file() and (p / "project.json").is_file())
if sorted(t["id"] for t in templates if not t["builtin"]) != folders:
    findings.append(f"jage project templates lists {ids}, the template folders are {folders}")
if "empty" not in ids or "project-repo" in ids:
    findings.append(f"jage project templates lists {ids}: the built-in empty belongs in it, project-repo does not")
if [(t["order"], t["id"]) for t in templates] != sorted((t["order"], t["id"]) for t in templates):
    findings.append(f"jage project templates does not sort by order and id: {[(t['order'], t['id']) for t in templates]}")
text = run("project", "templates")
if text.returncode != 0 or any(not line.startswith(i + "  ") for i, line in zip(ids, text.stdout.splitlines())):
    findings.append(f"jage project templates without --json exits {text.returncode} and prints {text.stdout.strip()[:300]!r}")

with temp_dir("cli-project") as work:
    work = pathlib.Path(work)
    markup = work / "Größe Ä" / "Bäume Wald 木.uxml"
    markup.parent.mkdir()
    markup.write_text('<UI><Label name="oak"/></UI>', encoding="utf-8")
    opened = run("ui", "validate", str(markup))
    if opened.returncode != 0 or "0 issues" not in opened.stdout:
        findings.append(f"ui validate on a Unicode path exited {opened.returncode}: {opened.stdout} {opened.stderr}")
    for t in templates:
        folder = work / t["id"]
        check = run("new", "Tpl", "--folder", str(folder), "--template", t["id"], "--check")
        answer = json.loads(check.stdout) if check.returncode == 0 else {}
        if check.returncode != 0 or answer.get("ok") is not True or answer.get("conflicts") != [] or folder.exists():
            findings.append(f"new --check --template {t['id']} on a free folder exits {check.returncode} with {check.stdout.strip()[:300]!r}, the folder written: {folder.exists()}")
        made = run("project", "new", "Tpl", "--folder", str(folder), "--template", t["id"])
        if made.returncode != 0 or json.loads(made.stdout).get("template") != t["id"] or not (folder / "project.json").is_file():
            findings.append(f"project new --template {t['id']} exits {made.returncode}: {made.stdout.strip()[-300:]}")
            continue
        checked = run("ui", "check", str(folder))
        if checked.returncode != 0 or " 0 errors" not in checked.stdout:
            findings.append(f"the screens of a new project from {t['id']} have mistakes: {checked.stdout.strip()[-600:]}")
        if (folder / "template.json").exists() or (folder / "template.png").exists():
            findings.append(f"new --template {t['id']} copied the descriptor or the thumbnail into the project")
        ci = [name for name in (".forgejo", ".gitea", ".github", "tools") if (folder / name).exists()]
        if ci:
            findings.append(f"new --template {t['id']} wrote {ci}: a new project is the game and holds no CI files")
        taken = run("new", "Tpl", "--folder", str(folder), "--template", t["id"], "--check")
        answer = json.loads(taken.stdout) if taken.returncode == 0 else {}
        if taken.returncode != 0 or answer.get("ok") is not False or "a project exists" not in answer.get("error", "") or "project.json" not in answer.get("conflicts", []):
            findings.append(f"new --check --template {t['id']} on its own project exits {taken.returncode} with {taken.stdout.strip()[:300]!r}")
        again = run("new", "Tpl", "--folder", str(folder), "--template", t["id"])
        if again.returncode != 1 or "a project exists" not in last_line(again.stdout):
            findings.append(f"new --template {t['id']} on its own project exits {again.returncode} with the last line {last_line(again.stdout)!r}")
        # a framework template (its project.json enables the framework) brings its own menus; any other is plain without --framework
        own = bool(json.loads((root / "templates" / t["id"] / "project.json").read_text(encoding="utf-8"))["settings"].get("framework")) if not t["builtin"] else False
        if t.get("framework") is not own:
            findings.append(f"jage project templates --json says framework {t.get('framework')!r} for {t['id']}, its project.json says {own}")
        plain = bool(json.loads((folder / "project.json").read_text(encoding="utf-8"))["settings"].get("framework")) or (folder / "source/Menus.cs").exists()
        if plain != own:
            findings.append(f"plain {t['id']} {'did not enable' if own else 'unexpectedly enabled'} the framework")
        if own and ((folder / "assets/ui/menus/starter.uss").exists() or (folder / "assets.manifest.json").read_bytes() != (root / "templates" / t["id"] / "assets.manifest.json").read_bytes()):
            findings.append(f"framework template {t['id']} got the starter's menus or a manifest other than its own")
        enabled = work / (t["id"] + "-menus")
        args = ["Tpl", "--framework", "--template", t["id"], "--folder", str(enabled)]
        check = run("new", *args, "--check")
        if check.returncode or not json.loads(check.stdout)["ok"] or enabled.exists():
            findings.append(f"framework check for {t['id']} failed or wrote files: {check.stdout}")
        made = run("project", "new", *args)
        if made.returncode or not json.loads((enabled / "project.json").read_text(encoding="utf-8"))["settings"].get("framework"):
            findings.append(f"framework creation for {t['id']} failed: {made.stdout}")
        checked = run("ui", "check", str(enabled))
        if checked.returncode != 0 or " 0 errors" not in checked.stdout:
            findings.append(f"the screens of a new project from {t['id']} with the menus have mistakes: {checked.stdout.strip()[-600:]}")
    repeat = work / "repeat"
    copy = run("new", "Tpl", "--framework", "--folder", str(repeat))
    if copy.returncode or (repeat / "assets.manifest.json").read_bytes() != (work / "game-menus/assets.manifest.json").read_bytes():
        findings.append("framework asset ids changed between two projects")
    conflict = work / "conflict"
    source = conflict / "source/Menus.cs"
    source.parent.mkdir(parents=True)
    source.write_text("original", encoding="utf-8")
    args = ["Tpl", "--framework", "--folder", str(conflict)]
    check = run("new", *args, "--check")
    if json.loads(check.stdout)["conflicts"] != ["source/Menus.cs"] or run("new", *args).returncode != 1:
        findings.append("framework check and creation must refuse an existing screen file")
    if source.read_text(encoding="utf-8") != "original" or (conflict / "project.json").exists():
        findings.append("framework creation changed a conflicting folder")
    unknown = run("new", "Tpl", "--folder", str(work / "racing"), "--template", "racing")
    if unknown.returncode != 1 or not last_line(unknown.stdout).startswith("no project template racing: the templates are ") or (work / "racing").exists():
        findings.append(f"an unknown template exits {unknown.returncode} with the last line {last_line(unknown.stdout)!r}")
    named = run("new", "2 fast", "--folder", str(work / "named"), "--check")
    if named.returncode != 0 or json.loads(named.stdout).get("ok") is not False or (work / "named").exists():
        findings.append(f"new --check of a refused name exits {named.returncode} with {named.stdout.strip()[:300]!r}")
    refused = run("new", "2 fast", "--folder", str(work / "named"))
    if refused.returncode != 1 or "letters, digits and underscores" not in last_line(refused.stdout):
        findings.append(f"a refused name exits {refused.returncode} with the last line {last_line(refused.stdout)!r}")
    for args, part in ((["new", "", "--folder", str(work / "blank"), "--check"], "letters, digits and underscores"),
                       (["new", "--folder", str(work / "blank"), "--check"], "letters, digits and underscores"),
                       (["new", "--folder", str(work / "blank"), "--check", "--", "--fast"], "letters, digits and underscores"),
                       (["new", "--fast", "--folder", str(work / "blank"), "--check"], "unknown argument --fast"),
                       (["new", "Tpl", "--folder", str(work / "blank"), "--check", "Other"], "unknown argument Other")):
        typed = run(*args)
        answer = json.loads(typed.stdout) if typed.returncode == 0 else {}
        if typed.returncode != 0 or answer.get("ok") is not False or part not in answer.get("error", "") or answer.get("conflicts") != [] or (work / "blank").exists():
            findings.append(f"jage {' '.join(args)} exits {typed.returncode} with {typed.stdout.strip()[:300]!r}, not exit 0 with ok false and {part!r}")
    dashed = run("new", "--folder", str(work / "blank"), "--", "--fast")
    if dashed.returncode != 1 or "letters, digits and underscores" not in last_line(dashed.stdout) or (work / "blank").exists():
        findings.append(f"a name after -- that begins with -- exits {dashed.returncode} with the last line {last_line(dashed.stdout)!r}")
    plain = work / "plain.txt"
    plain.write_text("x\n")
    below = run("new", "Tpl", "--folder", str(plain / "Tpl"), "--check")
    answer = json.loads(below.stdout) if below.returncode == 0 else {}
    if below.returncode != 0 or answer.get("ok") is not False or "is a file, not a folder" not in answer.get("error", ""):
        findings.append(f"new --check below a file exits {below.returncode} with {below.stdout.strip()[:300]!r}")
    for args in (["new", "Tpl", "--nope"], ["new", "Tpl", "--check", "--progress"], ["project"], ["project", "nope"], ["project", "templates", "--nope"], ["project", "new"]):
        usage = run(*args)
        if usage.returncode != 2:
            findings.append(f"jage {' '.join(args)} exits {usage.returncode}, not 2 for a usage error")

for f in findings:
    print(f"cli.project: {f}")
print(f"cli.project: {len(templates)} templates ({', '.join(ids)}), {len(findings)} findings")
sys.exit(1 if findings else 0)
