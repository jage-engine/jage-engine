"""Survey workflow through the network command, including an optional field comparison."""
import json
import math
from pathlib import Path
import statistics
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

engine = Path(sys.argv[1]).resolve()
hand = "roads/hand.network.json"
base = "roads/data.network.json"


def store(path, body):
    (root / path).write_text(body if isinstance(body, str) else json.dumps(body), encoding="utf-8")


def call(*args, expected=0, stdin=None):
    process = subprocess.run([engine, *args], cwd=root, input=stdin, encoding="utf-8", capture_output=True, timeout=120)
    assert process.returncode == expected, (args, process.returncode, process.stdout[-800:], process.stderr[-800:])
    return process.stdout


def network(*args, expected=0):
    return json.loads(call("network", *args, expected=expected))


def source(path, **values):
    return dict(name=path, file=path, year=2014, licence="dl-de/zero-2-0", credit="Street survey 2014", **values)


def setup():
    (root / "roads").mkdir()
    store(hand, dict(format="jage-network", version=1, base=[base]))


def load(*paths, table=None, expected=0):
    args = ["import", ".", hand, "--lines", *paths]
    if table is not None:
        store("table.json", table)
        args.extend(["--table", "table.json"])
    before = (root / hand).read_bytes()
    reply = network(*args, expected=expected)
    assert before == (root / hand).read_bytes()
    if expected:
        assert not reply["ok"]
        return reply
    assert reply["ok"] and reply["report"]["baseChanged"] == base
    return json.loads((root / base).read_bytes()), reply["report"]


def changes():
    setup()

    def centres(step):
        return "id,x,z\n" + "".join(f"{i},{x},{20*i+step*(2 if i == 2 else int(i != 0))}\n"
                                    for i in range(32) if not step or i != 3 for x in (0, 100))

    store("lines.csv", centres(0))
    data, _ = load("lines.csv", table=dict(sources=[source("lines.csv")]))
    edits = []
    for way in data["ways"]:
        n = int(way["record"])
        if n < 10:
            point = way["points"][0]
            edits.append(dict(on=way["id"]+"."+point["id"], was=dict(at=point["at"]), set=dict(at=[0, 20*n+2])))
    store(hand, dict(format="jage-network", version=1, base=[base], edits=edits))
    store("lines.csv", centres(1)+"32,0,800\n32,100,800\n")
    _, report = load("lines.csv")
    assert len(report["new"]) == len(report["gone"]) == 1 and len(report["moved"]) == 30
    assert len(report["edits"]) == 10 and {e["case"] for e in report["edits"]} == {"kept", "matched", "conflict", "gone"}
    shown = network("show", hand)["network"]
    for way in shown["ways"]:
        n = int(way["record"])
        if n < 10:
            assert way["points"][0]["at"] == [0, 20*n+2]


def point_identity():
    setup()
    store("line.csv", "id,x,z\n1,0,0\n1,100,0\n")
    data, _ = load("line.csv", table=dict(sources=[source("line.csv", defaults=dict(bridge=True))]))
    way = data["ways"][0]
    key = way["points"][0]["id"]
    edit = dict(on=way["id"]+"."+key, was=dict(y=None), set=dict(y=7))
    store(hand, dict(format="jage-network", version=1, base=[base], edits=[edit]))
    store("line.csv", "id,x,z\n1,100,0\n1,0,0\n")
    reversed_base, report = load("line.csv")
    assert report["edits"][0]["case"] == "kept"
    assert reversed_base["stretches"][0]["to"] == key
    points = network("show", hand)["network"]["ways"][0]["points"]
    assert "y" not in points[0] and points[-1]["at"] == [0, 0] and points[-1]["y"] == 7
    store("line.csv", "id,x,z\n1,0,0\n1,100,0\n")
    restored, _ = load("line.csv")
    assert restored == data
    store("line.csv", "id,x,z\n1,-20,0\n1,0,0\n1,100,0\n")
    store("width.csv", "role,way,point,side,half\nwidth,1,20,left,5\n")
    extended, _ = load("line.csv", "width.csv", table=dict(sources=[source("line.csv"), source("width.csv")]))
    points = network("show", hand)["network"]["ways"][0]["points"]
    assert [p["at"] for p in points if p.get("y") == 7] == [[0, 0]]
    assert extended == load("line.csv", "width.csv")[0]
    before = (root / base).read_bytes()
    store("line.csv", "id,x,z\n1,-30,1\n1,100,0\n")
    refused = load("line.csv", table=dict(sources=[source("line.csv")]), expected=1)
    assert "ambiguous point edit" in str(refused["problems"]) and before == (root / base).read_bytes()


def project_kinds():
    setup()
    (root / "roads/kinds").mkdir()
    for kind, width in (("town-street", 4), ("pair", 5)):
        strips = [dict(type="lane", use="drive", direction=d, width=width) for d in ("forward", "backward")]
        store("roads/kinds/"+kind+".waykind.json", dict(format="jage-waykind", version=1, name=kind, strips=strips))
    store("line.csv", "id,x,z,class\n1,0,0,\n1,100,0,\n2,0,20,pair\n2,100,20,pair\n")
    table = dict(sources=[source("line.csv", columns=dict(kind="class"))])
    data, _ = load("line.csv", table=table)
    assert {w["kind"]: w["points"][0]["l"] for w in data["ways"]} == {"town-street": 4, "pair": 5}
    assert data == load("line.csv")[0]


def source_ids():
    setup()
    store("line.csv", "id,x,z\n-1,0,0\n-1,100,0\n")
    csv = source("line.csv")
    csv["name"] = "plan"
    first, _ = load("line.csv", table=dict(sources=[csv]))
    features = [dict(type="Feature", properties={}, id=n,
                     geometry=dict(type="LineString", coordinates=[[0, z], [100, z]]))
                for n, z in ((-1, 0), (2**64-1, 20))]
    store("line.geojson", dict(type="FeatureCollection", features=features))
    csv["file"] = "line.geojson"
    data, _ = load("line.geojson", table=dict(sources=[csv]))
    ids = {w["record"]: w["id"] for w in data["ways"]}
    assert ids["-1"] == first["ways"][0]["id"] and ids["-1"] != ids[str(2**64-1)]


def polyline_flags():
    setup()
    prefix = "0\nSECTION\n2\nENTITIES\n0\nLWPOLYLINE\n5\n77\n90\n3\n70\n"
    suffix = "\n10\n0\n20\n0\n10\n50\n20\n1\n10\n100\n20\n0\n0\nENDSEC\n0\nEOF\n"
    store("line.dxf", prefix+"128"+suffix)
    load("line.dxf", table=dict(sources=[source("line.dxf")]))
    before = (root / base).read_bytes()
    store("line.dxf", prefix+"129"+suffix)
    assert "open polyline" in str(load("line.dxf", expected=1)["problems"])
    assert before == (root / base).read_bytes()


def review():
    setup()
    store("streets.csv", "id,x,z,layer\n1,0,0,0\n1,200,0,0\n2,50,-40,0\n2,50,40,0\n"
          "3,150,-40,0\n3,150,40,0\n4,90,-40,1\n4,90,40,1\n5,200.08,0,0\n5,300,0,0\n")
    store("checks.csv", "id,role,way,point,distance,against,when\n" +
          "".join(f"{i},check,1,{m},{d},photo,2025-11\n" for i, (m, d) in enumerate([(49, 0.4), (52, 1), (149, 2.8)])))
    table = dict(sources=[source("streets.csv"), source("checks.csv")])
    data, report = load("streets.csv", "checks.csv", table=table)
    assert len(data["nodes"]) == 3 and len(data["areas"]) == 2 and len(report["joined"]) == 6
    assert sum(len(a.get("checks", [])) for a in data["areas"]) == 3
    assert [s["as"] for s in data["stretches"]] == ["bridge"]
    queue = report["review"]
    assert [e["type"] for e in queue] == ["corners"]*2+["difference"]*3
    assert [e["distance"] for e in queue[2:]] == [2.8, 1, 0.4]
    assert queue == network("show", hand)["review"]
    _, repeat = load("streets.csv", table=dict(sources=table["sources"][:1]))
    assert repeat["review"] == queue
    store(hand, dict(format="jage-network", version=1, base=[base], edits=[
        dict(on=queue[0]["on"], was=dict(corners=None), set=dict(corners={queue[0]["pairs"][0]: 4})),
        dict(on=queue[2]["on"], was=dict(corrected=None), set=dict(corrected=[queue[2]["id"]]))]))
    _, after = load("streets.csv")
    assert [e["on"] for e in after["review"]] == [e["on"] for e in (queue[1], queue[3], queue[4])]


def projection():
    setup()
    (root / "world").mkdir()
    store("world/scene.json", dict(terrain=dict(survey=dict(origin=[500, 300], crs=25833, scale=1)),
                                  grid=dict(origin=[0, -100], count=[10, 10], cell=10)))
    store("road.dxf", "0\nSECTION\n2\nENTITIES\n0\nLINE\n5\n77\n8\nMain\n10\n500\n20\n320\n11\n600\n21\n320\n0\nENDSEC\n0\nEOF\n")
    store("width.csv", "role,way,point,side,half,source,year,state\nwidth,77,0,left,4.5,width.csv,2014,measured\n")
    widths = source("width.csv", crs=25833)
    widths.update(licence="ODbL-1.0", credit="Open kerb contributors")
    table = dict(world="world", maxDistance=2, sources=[
        source("road.dxf", crs=25833, columns=dict(name="layerName"), defaults=dict(lanes=2, oneway=True, width=8)), widths])
    data, report = load("road.dxf", "width.csv", table=table)
    assert report["bounds"] == dict(min=[0, -20], max=[100, -20], centreDistance=30, outside=0, crs=25833)
    way = data["ways"][0]
    assert way["name"] == "Main" and way["oneway"] and way["lanes"] == 2 and way["points"][0]["l"] == 4.5
    assert data["survey"]["sources"][1]["credit"] == "Open kerb contributors"
    credits = network("credits", hand)["credits"]
    assert credits[1] == dict(name="width.csv", licence="ODbL-1.0", credit="Open kerb contributors")
    before = (root / base).read_bytes()
    load("road.dxf", "width.csv")
    assert before == (root / base).read_bytes()
    messages = [("initialize", dict(protocolVersion="2025-06-18", capabilities={}, clientInfo=dict(name="survey", version="1")))]
    for args in ("credits "+hand, "import . "+hand+" --lines road.dxf width.csv"):
        messages.append(("tools/call", dict(name="cli.network", arguments=dict(args=args))))
    stream = "".join(json.dumps(dict(jsonrpc="2.0", id=i, method=m, params=p))+"\n" for i, (m, p) in enumerate(messages))
    answers = [json.loads(v)["result"] for v in call("mcp", "--allow", str(root), stdin=stream).splitlines()]
    result = [json.loads(json.loads(a["content"][0]["text"])["output"]) for a in answers[1:]]
    assert result[0]["credits"] == credits and result[1]["report"]["baseChanged"] == base
    widths["licence"] = ""
    assert "width.csv" in str(load("road.dxf", "width.csv", table=table, expected=1)["problems"])
    widths["licence"] = "ODbL-1.0"
    widths["crs"] = 4326
    load("road.dxf", "width.csv", table=table, expected=1)
    store("road.dxf", (root / "road.dxf").read_text().replace("600", "610"))
    assert load("road.dxf", "width.csv", expected=1)["report"]["bounds"]["outside"] == 10
    assert before == (root / base).read_bytes()


def distance(point, a, b):
    dx, dz = b[0]-a[0], b[1]-a[1]
    u = max(0, min(1, ((point[0]-a[0])*dx+(point[1]-a[1])*dz)/(dx*dx+dz*dz or 1)))
    return math.hypot(point[0]-a[0]-u*dx, point[1]-a[1]-u*dz)


def surveyed(path):
    setup()
    features = json.loads(path.read_bytes())["features"]
    corners = [f for f in features if f["properties"].get("role") == "corner"]
    centres = [f for f in features if f not in corners]
    assert corners and centres
    store("centres.geojson", dict(type="FeatureCollection", features=centres))
    store("kerbs.geojson", dict(type="FeatureCollection", features=corners))
    sources = [source("centres.geojson"), source("kerbs.geojson")]
    predicted, _ = load("centres.geojson", table=dict(sources=sources[:1]))
    actual, _ = load("centres.geojson", "kerbs.geojson", table=dict(sources=sources))
    assert len(predicted["areas"]) == len(actual["areas"]) == 20
    samples = [f["geometry"]["coordinates"] for f in corners]
    groups = {a["id"]: [] for a in predicted["areas"]}

    def offsets(line, reference):
        return [min(distance(p, a, b) for a, b in zip(reference, reference[1:])) for p in line]

    for sample in samples:
        _, target, name = min((max(offsets(sample, c["line"])), a["id"], c["pair"])
                              for a in predicted["areas"] for c in a["surveyCorners"])
        groups[target].append((name, sample))
    for area, rows in groups.items():
        assert rows and len({name for name, _ in rows}) == len(rows)
        for label, data in [("widths", predicted), ("surveyed", actual)]:
            found = next(a for a in data["areas"] if a["id"] == area)
            errors = []
            for name, sample in rows:
                corner = next(c for c in found["surveyCorners"] if c["pair"] == name)
                errors += offsets(sample, corner["line"]) + offsets(corner["line"], sample)
                assert corner["state"] == ("filled" if label == "widths" else "measured")
            print(area, label, "median", statistics.median(errors), "largest", max(errors), "m")
            if label == "surveyed":
                assert max(errors) < 0.1


if len(sys.argv) > 2:
    fixture = Path(sys.argv[2])
    if not fixture.is_file():
        print("surveyed-kerbs fixture absent")
        sys.exit(77)
    with temp_dir("surveyed-kerbs") as directory:
        root = Path(directory)
        surveyed(fixture)
else:
    for case in (changes, point_identity, project_kinds, source_ids, polyline_flags, review, projection):
        with temp_dir("road-survey") as directory:
            root = Path(directory)
            case()
