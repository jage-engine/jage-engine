"""The starter ships all six themes, enough key art slots and one loading page."""
import json
from pathlib import Path
import re
import unittest

STARTER = Path(__file__).resolve().parents[1] / "starter"


class Starter(unittest.TestCase):
    def test_theme_stylesheets_and_art_slots(self):
        manifest = json.loads((STARTER / "assets.manifest.json").read_text(encoding="utf-8"))
        paths = [row["path"] for row in manifest["entries"]]
        for mode in ("base", "sci-fi", "fantasy", "minimal", "pixel", "mobile"):
            sheet = f"ui/themes/{mode}.uss"
            self.assertEqual(paths.count(sheet), 1)
            css = (STARTER / "assets" / sheet).read_text(encoding="utf-8")
            layers = re.findall(r"\.starter__art > \.art-(\d+) ", css)
            self.assertGreater(len(layers), 0)
            self.assertLessEqual(len(layers), 32)
            self.assertEqual(layers, [str(i) for i in range(len(layers))])
        self.assertEqual(paths.count("ui/menus/loading.xml"), 1)
        for filename in ("main.xml", "loading.xml"):
            markup = (STARTER / "assets/ui/menus" / filename).read_text(encoding="utf-8")
            for i in range(32):
                self.assertEqual(markup.count(f'class="art-{i}"'), 1)


if __name__ == "__main__":
    unittest.main()
