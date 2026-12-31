"""Public documentation acceptance tests, run by manual_coverage.py."""
from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import internal_names  # noqa: E402
import jage_manual as manual  # noqa: E402
from project_copy import copy_project  # noqa: E402

# made-up names only: this file is part of the open tree
LISTS = {"names.txt": "class: game | titles\nname: Amber Quarry\nclass: ticket | keys\nre: \\bQQX-[DS]?\\d+\\b\nclass: machine | hosts\nre: (?i)\\bbox7\\b\n",
         "package.txt": "title: share/jage/docs/api/* | Amber Quarry | a public title\n"}


def lists(folder):
    for name, text in LISTS.items():
        (folder / name).write_text(text, encoding="utf-8")
    return internal_names.Rules(folder)


class PublicManual(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.docs = manual.ROOT / "docs"
        cls.files = manual.edition(cls.docs)
        cls.pages = {k: v.decode() for k, v in cls.files.items() if k.startswith("manual/")}

    def test_every_released_chapter_is_a_readable_task(self):
        names = {name[:2] for name in manual.release_list()} | {"00"}
        self.assertEqual({name.split("/")[1][:2] for name in self.pages}, names)
        for name, page in self.pages.items():
            if name == "manual/00-index.md":
                continue
            with self.subTest(page=name):
                self.assertLessEqual(len(page.split("\n\n")[1].split()), 55)
                self.assertGreaterEqual(page.count("\n## "), 2)
                for marker in ("\n1. ", "\n2. ", "\n|---", "\n```"):
                    self.assertIn(marker, page)
                self.assertNotIn(manual.END, page)
        self.assertIn("## The documentation portal\n", self.pages["manual/14-editor.md"])
        self.assertIn("## Bench\n", self.pages["manual/27-replication.md"])

    def test_a_game_can_write_its_own_river_from_the_packed_guide(self):
        page = self.pages["manual/37-water.md"]
        for text in ("## Make a river and write its flow", "## Join two river reaches", "water.flow.bake", "water.flow.paint",
                     "water.flow.write", "WaterSampler.WriteFlowFile", "1 to 1024", "| 44 | u32 | White water flag",
                     "| 52 | u32 | Drop count", "44 D", "32 B", "flow_foam"):
            self.assertIn(text, page)

    def test_release_list_selects_public_chapters_from_the_index(self):
        release = [name for name in manual.release_list() if name != "05-jobs.md"]
        files = manual.edition(self.docs, release)
        self.assertNotIn("manual/05-jobs.md", files)
        self.assertNotIn("05-jobs.md", files["manual/00-index.md"].decode())
        self.assertNotIn("manual/05-jobs.md", files["llms.txt"].decode())
        self.assertEqual(len([name for name in files if name.startswith("manual/")]), len(release) + 1)
        for bad in (release + ["99-missing.md"], release + ["03-schema.md"], []):
            with self.subTest(release=bad[-1:]):
                with self.assertRaises(ValueError):
                    manual.edition(self.docs, bad)

    def test_a_page_ships_only_with_its_mark(self):
        files = manual.engine_edition(self.docs)
        marks = manual.marked()
        self.assertEqual({name for name in files if not name.startswith("manual/")}, {"guides/" + n for n in marks["guides"]} | {"api/" + n for n in marks["api"]})
        self.assertNotIn("api/bench.md", files)
        fewer = dict(marks, api=[n for n in marks["api"] if n != "ui.md"])
        self.assertNotIn("api/ui.md", manual.engine_edition(self.docs, fewer))
        with self.assertRaises(ValueError):
            manual.engine_edition(self.docs, dict(marks, guides=marks["guides"] + ["99-none.md"]))
        with manual.temp_dir("manual-marks") as tmp:
            for bad in ("35-physics.md\n", "docs/35-physics.md\n", "manual/35-physics.md\nmanual/35-physics.md\n"):
                (Path(tmp) / "marks.txt").write_text(bad, encoding="utf-8")
                with self.assertRaises(ValueError):
                    manual.marked(Path(tmp) / "marks.txt")

    def test_an_engine_carries_the_public_pages_and_no_other(self):
        files = manual.engine_edition(self.docs)
        self.assertNotIn(b"## Engine reference", files["manual/35-physics.md"])
        self.assertNotIn(b"| evidence |", files["api/quality.md"])
        self.assertNotIn(b"tools/gates/", b"".join(data for name, data in files.items() if name.endswith(".md")))
        with manual.temp_dir("manual-engine") as tmp:
            root = Path(tmp)
            (root / "manual/html").mkdir(parents=True)
            (root / "manual/99-old.md").write_bytes(b"old")
            (root / "manual/html/index.html").write_bytes(b"portal")
            manual.sync(files, root)
            self.assertEqual((False, True), ((root / "manual/99-old.md").exists(), (root / "manual/html/index.html").exists()))
            (root / "manual/html/index.html").unlink()
            self.assertEqual(manual.check_engine(files, root), [])
            (root / "manual/01-notes.md").write_bytes(b"own")
            (root / "manual/35-physics.md").write_bytes((self.docs / "manual/35-physics.md").read_bytes())
            (root / "api/ui.md").unlink()
            self.assertEqual(manual.check_engine(files, root), ["api/ui.md: a public page the engine does not carry", "manual/35-physics.md: not the public text",
                                                               "manual/01-notes.md: no public page"])
            # the portal links the Markdown beside it: a copy of a page in it is a finding
            (root / "manual/html/manual").mkdir()
            (root / "manual/html/manual/35-physics.md").write_bytes(files["manual/35-physics.md"])
            self.assertIn("manual/html/manual/35-physics.md: no public page", manual.check_engine(files, root))

    def test_a_link_to_a_guide_is_text_where_no_guide_ships(self):
        page = "manual/39-first-game.md"
        source = (self.docs / page).read_text(encoding="utf-8").replace("\n## Engine reference\n", "\nSee [the UI guide](../guides/04-ui-and-hud.md#a-hud).\n\n## Engine reference\n")
        with manual.temp_dir("manual-beside") as tmp:
            docs = Path(tmp) / "docs"
            copy_project(self.docs, docs, layout=True)
            (docs / page).write_text(source, encoding="utf-8")
            self.assertIn(b"See the UI guide.", manual.edition(docs)[page])
            self.assertIn(b"(../guides/04-ui-and-hud.md#a-hud)", manual.edition(docs, alone=False)[page])
            with self.assertRaises(ValueError):
                manual.engine_edition(docs)

    def test_links_and_named_sections_reach_public_text(self):
        files = {"manual/01-a.md": b"# A\n\n## One `task`\n\n[b](../guides/02-b.md#two-words) [own](#one-task)\n", "guides/02-b.md": b"# B\n\n## Two words\n"}
        self.assertEqual(manual.broken_links(files), [])
        files["guides/02-b.md"] = b"# B\n\n[c](../manual/03-c.md) [a](../manual/01-a.md#two)\n\n```\n[x](none.md)\n```\n"
        self.assertEqual([f.split(": ", 1)[0] for f in manual.broken_links(files)], ["manual/01-a.md:5", "guides/02-b.md:3", "guides/02-b.md:3"])
        with manual.temp_dir("manual-sections") as tmp:
            root = Path(tmp)
            (root / "cli").mkdir()
            (root / "cli/a.cpp").write_text('f("see manual 01, \\"One task\\"");\ng("see manual 01, \\"Private\\"");  // manual 01, "Comment"\nh("manual 07");\n', encoding="utf-8")
            found, missing = manual.unknown_sections(root, files, set())
            self.assertEqual(missing, {"01 Private": "cli/a.cpp"})
            self.assertEqual(len(found), 2)
            self.assertEqual(len(manual.unknown_sections(root, files, {"01 Private"})[0]), 1)
            # a shader goes to the user with its comments, and a template names the page by its file
            for name, text in (("engine/shaders/library/a.slang", '// manual 01, "Shaded"\n'), ("engine/renderer/src/a.slang", '// manual 01, "Ours"\n'), ("templates/a/AGENTS.md", 'Read `01-a.md` ("Lost") first.\n')):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text, encoding="utf-8")
            self.assertEqual(manual.unknown_sections(root, files, set())[1], {"01 Private": "cli/a.cpp", "01 Shaded": "engine/shaders/library/a.slang", "01 Lost": "templates/a/AGENTS.md"})
            # a source line of a shader is for whoever changes the engine; the comment beside it is not
            (root / "engine/shaders/library/a.slang").write_text('// manual 01, "Shaded"\n// source: own, manual 01, "Prose"\n// source: amber1999, own, manual 01 "Reason"\nfloat f() { return 1.0; }  // source: own, manual 01 "Reason"\n', encoding="utf-8")
            self.assertEqual(sorted(manual.unknown_sections(root, files, set())[1]), ["01 Lost", "01 Private", "01 Prose", "01 Shaded"])
            (root / "tools/internal").mkdir(parents=True)
            self.assertIsNone(manual.names(root / "tools/internal"))
            (root / ".forgejo").mkdir()
            with self.assertRaisesRegex(ValueError, "names.txt is missing"):
                manual.names(root / "tools/internal")

    def test_names_of_ours_fail_and_standard_names_pass(self):
        with manual.temp_dir("manual-names") as tmp:
            rules = lists(Path(tmp))
            titles = internal_names.titles(Path(tmp))
            for leak in ("QQX-123", "QQX-D3", "QQX-12-fix", "Amber\nQuarry", "AmberQuarry", "BOX7"):
                with self.subTest(leak=leak):
                    for strict in (True, False):
                        with self.assertRaises(ValueError):
                            manual.scrub("chapter.md", f"See {leak} first.", rules, strict=strict)
            manual.scrub("components.md", "### AmberQuarryMaterial", rules, strict=False, titles=titles)
            with self.assertRaises(ValueError):
                manual.scrub("components.md", "AmberQuarry of QQX-7", rules, strict=False, titles=titles)
        manual.scrub("chapter.md", "UTF-8, UTF-16, SHA-256, SHA-1, ISO-8601, x86-64, AES-128, CRC-32, "
                     "MPEG-4, IEEE-754, ECMA-262, CC0-1, Ed25519, H-264", manual.names())

    def test_both_model_files_cover_only_public_pages_and_links_resolve(self):
        index = self.files["llms.txt"].decode()
        full = self.files["llms-full.txt"].decode()
        self.assertEqual(set(re.findall(r"\((manual/[^)]+)\)", index)), set(self.pages))
        self.assertEqual(re.findall(r"^Path: `(.*?)`$", full, re.M), list(self.pages))
        self.assertIn("## Transform\n\n| Field | Type | Default", full)
        for name, text in (("llms.txt", index), ("llms-full.txt", full)):
            for target in re.findall(r"\]\(([^)#]+)[^)]*\)", text):
                self.assertIn(target, self.files, name)
        for page in self.pages.values():
            body = page.split("\n\n", 1)[1]
            self.assertTrue(re.sub(r"\]\(([^)]+)\)", r"](manual/\1)", body).strip() in full)

    def test_private_context_is_excluded_and_missing_boundaries_fail(self):
        text = (self.docs / "manual/39-first-game.md").read_text(encoding="utf-8")
        commands = manual.command_options(self.docs / "api")
        guide = manual.guide("test.md", text, commands)
        self.assertEqual(guide, manual.guide("test.md", "private\n" + text + "\nprivate", commands))
        for bad in (text.replace(manual.START, ""), text.replace(manual.END, ""), text + "\n" + manual.END,
                    text.replace("### ", "## "), text.replace("jage new", "jage missing"),
                    text.replace("--platform", "--unknown"), text.replace("`jage build info`", "`jage build about`"), text.replace("\n1. ", "\n- "),
                    text.replace("\n|---", "\n|"), text.replace("\n\n### ", "\n\n" + "word " * 90 + "\n\n### ")):
            with self.assertRaises(ValueError):
                manual.guide("test.md", bad, commands)

    def test_reject_private_text_and_paths_even_in_code_or_model_files(self):
        for leak in ("10.5.0.1", "172.31.0.2", "fd00::7", "forgejo", "host.local", "/Volumes/Disk", "/Users/person",
                     "/home/user", r"C:\Users\person", "Si" + "Fu Tool", "si" + "fu play", "user@example.org", "%2FUsers%2Fname", "a&#64;example.org"):
            with self.subTest(leak=leak):
                with self.assertRaises(ValueError):
                    manual.scrub("llms-full.txt", f"```text\n{leak}\n```", None)
                with self.assertRaises(ValueError):
                    manual.scrub(leak, "Clean body", None)
        manual.scrub("chapter.md", "Questions? info@silentfuture.de", manual.names())

    def test_deterministic_output_and_stale_directory(self):
        with manual.temp_dir("manual-test") as tmp:
            root = Path(tmp)
            manual.publish(self.files, root)
            manual.verify(root, manual.edition(self.docs))
            with self.assertRaises(ValueError):
                manual.publish(self.files, root)
            extra = root / "extra.md"
            extra.write_bytes(b"old")
            with self.assertRaises(ValueError):
                manual.verify(root, self.files)
            extra.unlink()
            stale = root / "llms.txt"
            stale.write_bytes(b"outdated")
            with self.assertRaises(ValueError):
                manual.verify(root, self.files)
            stale.unlink()
            with self.assertRaises(ValueError):
                manual.verify(root, self.files)


if __name__ == "__main__":
    unittest.main()
