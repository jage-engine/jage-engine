"""Walk every framework screen in every language the framework ships and fail on a word of the English table."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()
tables = Path(__file__).resolve().parents[1] / "assets/loc"
# what the game of this test names itself: its actions, maps and boot texts, per language
GAME = {
    "input.Play": {"en": "On foot", "de": "Zu Fuß"},
    "input.Play.Jump": {"en": "Jump", "de": "Springen"},
    "input.Play.Move": {"en": "Move", "de": "Laufen"},
    "input.Play.Move.negative": {"en": "Move left", "de": "Nach links"},
    "input.Play.Move.positive": {"en": "Move right", "de": "Nach rechts"},
    "input.Map": {"en": "Map", "de": "Karte"},
    "input.Map.Marker": {"en": "Marker", "de": "Markierung"},
    "controls.jump": {"en": "Jump", "de": "Springen"},
    "controls.jump.hint": {"en": "Choose the key for a jump.", "de": "Lege die Taste zum Springen fest."},
    "game.legal": {"en": "All rights reserved.", "de": "Alle Rechte vorbehalten."},
    "game.notice.title": {"en": "Notice", "de": "Hinweis"},
    "game.notice": {"en": "Headphones recommended.", "de": "Kopfhörer empfohlen."},
}
ENGINE_LINE = "Made with JAGE Engine"


def run(*args, player=None):
    # the player's settings of a walk stay in the folder of the test, each language with its own
    home = player or tmp / "home"
    home.mkdir(exist_ok=True)
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(tmp / "cache"), JAGE_USER_DATA_DIR=str(home / "data"),
               XDG_DATA_HOME=str(home), APPDATA=str(home), JAGE_BATCH="1")
    p = subprocess.run([cli, *args], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    if p.returncode:
        raise RuntimeError(p.stdout)
    return p.stdout


def words(text):
    return {w.lower() for w in re.findall(r"[^\W\d_]+", text) if len(w) > 1}


def table_words(code):
    terms = json.loads((tables / f"{code}.json").read_text(encoding="utf-8"))["terms"]
    found = set()
    for term in terms.values():
        found |= words(term.get("value", ""))
    return found


source = json.loads((tables / "source.json").read_text(encoding="utf-8"))
base = source["base_language"]
languages = [row["code"] for row in source["languages"] if row["enabled"] and row["code"] != base]
assert languages, "the framework ships one language only"
english = table_words(base)

with temp_dir("jage-language") as tmp:
    project = tmp / "Harbour"
    run("new", "Harbour", "--folder", project, "--template", "game")
    settings = project / "project.json"
    config = json.loads(settings.read_text(encoding="utf-8"))
    config["settings"]["framework"] = True
    config["settings"]["player"]["product_name"] = tmp.name
    settings.write_text(json.dumps(config), encoding="utf-8")
    for folder in ["source", "tests"]:
        for path in (project / folder).glob("*.cs"):
            path.unlink()
    src = Path(__file__).with_name("Language.cs")
    (project / "source/Game.cs").write_text(src.read_text(encoding="utf-8"), encoding="utf-8")
    loc = project / "localization"
    loc.mkdir(exist_ok=True)
    game_source = dict(source, name="game", terms={key: {"type": "text"} for key in GAME})
    (loc / "source.json").write_text(json.dumps(game_source, indent=2), encoding="utf-8")
    for row in source["languages"]:
        code = row["code"]
        terms = {key: {"value": texts.get(code, texts[base])} for key, texts in GAME.items()}
        (loc / f"{code}.json").write_text(json.dumps(dict(format="jage-language", version=1, code=code, terms=terms),
                                                     indent=2, ensure_ascii=False), encoding="utf-8")
    # the credits page shows the people of the game and the engine's line, names in every language
    people = {"format": "jage-credits", "version": 1, "title": "Harbour", "sections": [{"title": "Harbour", "roles": [{"role": "Harbour", "names": ["Ada"]}]}]}
    (project / "assets/ui/credits.json").write_text(json.dumps(people), encoding="utf-8")
    failed = []
    for code in languages:
        own = table_words(code)
        for texts in GAME.values():
            own |= words(texts.get(code, ""))
        foreign = english - own
        trace = tmp / f"walk-{code}.txt"
        result = run("play", project, "--headless", "--frames", "500", "--fixed-hz", "60", "--size", "960x600", "--json",
                     "--", "--walk", trace, "--language", code, player=tmp / f"player-{code}")
        assert trace.exists(), result
        rows = [line.split("\t", 2) for line in trace.read_text(encoding="utf-8").splitlines() if line.count("\t") >= 2]
        walk = [f"{kind} {text}" for screen, kind, text in rows if screen == "walk"]
        screens = sorted({screen for screen, _, _ in rows if screen != "walk"})
        print(f"{code}: {len(screens)} screens, walk: {', '.join(walk)}")
        seen = set()
        for screen, kind, text in rows:
            if screen == "walk" or kind != "text" or text == ENGINE_LINE or (screen.split(".")[0], text) in seen:
                continue
            seen.add((screen.split(".")[0], text))
            hits = sorted(words(text) & foreign)
            unknown = sorted(words(text) - own - english)
            if hits:
                failed.append((code, screen, text))
                print(f"{code}: ENGLISH {screen}: {text!r} ({', '.join(hits)})")
            elif unknown:
                print(f"{code}: in no table {screen}: {text!r} ({', '.join(unknown)})")
        if walk != ["end ok"]:
            failed.append((code, "walk", ", ".join(walk)))
    assert not failed, f"{len(failed)} texts with a word of the English table or a screen that did not open: {failed}"
