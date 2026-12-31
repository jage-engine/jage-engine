#!/usr/bin/env python3
"""A package names the commit it was built from, and holds that commit's files (manual 01, "Engine packages").
Usage: check_package_commit.py tree <checkout>            before the configure: no file of the checkout differs from HEAD
       check_package_commit.py stamp <checkout> <jage>    after the install: `jage version` names HEAD
       check_package_commit.py --self-test
Exit 1 and one line that says what differs otherwise."""
import pathlib
import re
import subprocess
import sys

# folders whose content reaches an engine: a file git does not know there would be built or copied in
SHIPPED = ("cli", "cmake", "csharp", "docs", "engine", "templates")


def git(root, *arguments):
    done = subprocess.run(["git", "-c", "core.quotePath=false", "-C", str(root), *arguments], capture_output=True, text=True, encoding="utf-8")
    if done.returncode != 0:
        raise OSError(f"git {arguments[0]} in {root} failed: {done.stderr.strip()}")
    return done.stdout


def tree(root):
    head = git(root, "rev-parse", "--short=12", "HEAD").strip()
    changed = [line[3:] for line in git(root, "status", "--porcelain", "--untracked-files=no").splitlines()]
    unknown = git(root, "ls-files", "--others", "--exclude-standard", "--", *SHIPPED).splitlines()
    if not changed and not unknown:
        return ""
    names = changed + unknown
    more = f" and {len(names) - 5} more" if len(names) > 5 else ""
    return f"{len(changed)} files differ from commit {head} and {len(unknown)} are not in it, so a package would name a commit it was not built from: {', '.join(names[:5])}{more}"


def stamp(root, version):
    head = git(root, "rev-parse", "--short=12", "HEAD").strip()
    named = re.search(r"\+([0-9a-f]+|unknown)\b", version)
    if named and named.group(1) == head:
        return ""
    return f"the installed engine names commit {named.group(1) if named else 'none'}, but the checkout is at {head}: configure the build folder again"


def self_test():
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    from test_git import isolated_git
    from test_temp import temp_dir
    findings = []

    def expect(what, text, *words):
        if bool(text) != bool(words) or any(word not in text for word in words):
            findings.append(f"{what}: {text!r}, expected {'a refusal with ' + ', '.join(words) if words else 'no refusal'}")

    with isolated_git(), temp_dir("package-commit") as work:
        root = pathlib.Path(work) / "checkout"
        (root / "engine").mkdir(parents=True)
        git(root, "init", "-q")
        source = root / "engine" / "a.cpp"

        def commit(text):
            source.write_text(text, encoding="utf-8")
            git(root, "add", "-A")
            git(root, "-c", "user.name=test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false", "commit", "-qm", text)
            return git(root, "rev-parse", "--short=12", "HEAD").strip()

        first = commit("one")
        expect("a clean checkout", tree(root))
        expect("an engine of HEAD", stamp(root, f"JAGE Engine 0.1.0-dev+{first} (editor profile)"))
        # files of a later commit copied over the checkout: HEAD and the stamp agree, the files do not
        source.write_text("two", encoding="utf-8")
        expect("a file that differs from HEAD", tree(root), first, "engine/a.cpp")
        source.write_text("one", encoding="utf-8")
        (root / "engine" / "Für mich.cpp").write_text("new", encoding="utf-8")
        expect("a file HEAD lacks", tree(root), "Für mich.cpp")
        (root / "engine" / "Für mich.cpp").unlink()
        (root / "notes.txt").write_text("outside of what an engine holds", encoding="utf-8")
        expect("a file no engine holds", tree(root))
        (root / "notes.txt").unlink()
        # a build folder that was not configured again
        second = commit("two")
        expect("an engine of the commit before", stamp(root, f"JAGE Engine 0.1.0-dev+{first} (editor profile)"), first, second)
        expect("an engine without a commit", stamp(root, "JAGE Engine 0.1.0-dev+unknown (editor profile)"), "unknown", second)
    return findings


def main(arguments):
    if arguments == ["--self-test"]:
        findings = self_test()
    elif len(arguments) == 2 and arguments[0] == "tree":
        findings = [tree(arguments[1])]
    elif len(arguments) == 3 and arguments[0] == "stamp":
        findings = [stamp(arguments[1], subprocess.run([arguments[2], "version"], capture_output=True, text=True, encoding="utf-8", check=True).stdout)]
    else:
        raise SystemExit(__doc__)
    findings = [text for text in findings if text]
    for text in findings:
        print(f"package commit: {text}", file=sys.stderr)
    return 1 if findings else 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"package commit: {error}")
