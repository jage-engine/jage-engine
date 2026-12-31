"""Fails when a build step that runs through cmd.exe would pass its 8191 characters in a checkout path of 60 (manual 01, "Whole archives").

check_link_lengths.py <ninja> <build folder> <checkout>, or --self-test."""
import re
import subprocess
import sys

LIMIT = 8191
PATH = 60


def longest(lines, root):
    """The longest step as it would be with a checkout path of PATH characters: its length there, its length here, what it writes."""
    here = root.replace("\\", "/").rstrip("/").lower()
    found = (0, 0, "")
    for line in lines:
        if "cmd.exe" not in line[:80].lower():
            continue
        times = line.replace("\\", "/").lower().count(here)
        out = re.search(r"[ /]out[:=]([^ \"]+)", line, re.IGNORECASE)
        found = max(found, (len(line) + times * max(0, PATH - len(here)), len(line), out.group(1) if out else line[:160]))
    return found


def verdict(found):
    there, here, what = found
    print(f"link_lengths: the longest step through cmd.exe has {here} characters, {there} in a checkout path of {PATH}, limit {LIMIT}: {what}")
    return 1 if there > LIMIT else 0


def self_test():
    root = "C:\\jage\\repo"
    step = 'C:\\WINDOWS\\system32\\cmd.exe /C "lld-link.exe /out:cli\\jage.exe ' + "C:/jage/repo/a.lib " * 60 + '"'
    direct = "clang-cl.exe " + "x" * 9000
    there, here, what = longest([direct, step], root)
    assert (here, what) == (len(step), "cli\\jage.exe") and there == here + 60 * (PATH - len(root)), (there, here, what)
    assert verdict((there, here, what)) == 0 and verdict(longest([step + "y" * 5000], root)) == 1
    return 0


def main():
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    ninja, build, root = sys.argv[1:]
    listed = subprocess.run([ninja, "-C", build, "-t", "commands"], capture_output=True, text=True, encoding="utf-8", errors="replace", check=True)
    return verdict(longest(listed.stdout.splitlines(), root))


if __name__ == "__main__":
    sys.exit(main())
