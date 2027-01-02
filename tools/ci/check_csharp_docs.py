#!/usr/bin/env python3
"""The C# SDK folder carries the XML documentation IDEs show on hover (manual 22, "IDE help").

check_csharp_docs.py <folder> reads Jage.Runtime.xml, Jage.Editor.xml and Jage.Testing.xml beside the assemblies in the folder (csharp/bin of a
build tree or an installed engine): each parses, names its assembly, and holds documented members; Jage.Runtime.xml has a
summary of two words or more for each member a new script and the core API use (entities, worlds, systems, components with their
field docs, input, physics, scenes, audio, rendering, UI, time, the log). A missing file or member, or a summary that only names
its member, prints its name and exits 1.
"""

import pathlib
import sys
import xml.etree.ElementTree as ET

REQUIRED = [
    "T:Jage.Entity", "T:Jage.World", "T:Jage.Commands", "T:Jage.Chunk", "M:Jage.Chunk.Get``1",
    "T:Jage.ComponentAttribute", "T:Jage.SystemBuilder", "M:Jage.SystemBuilder.Name(System.String)", "M:Jage.SystemBuilder.Write``1",
    "T:Jage.SystemContext", "P:Jage.SystemContext.DeltaTime", "T:Jage.ISystem", "T:Jage.IChunkSystem",
    "M:Jage.IChunkSystem.Execute(Jage.SystemContext@,Jage.Chunk@)",
    "T:Jage.Vec3", "T:Jage.Quat", "T:Jage.Components.Transform", "F:Jage.Components.Transform.position",
    "T:Jage.Input.Input", "T:Jage.Physics", "T:Jage.Scene", "T:Jage.Scenes", "T:Jage.Audio.AudioClip",
    "T:Jage.Rendering.Graphics", "T:Jage.UI.Document", "T:Jage.WorldTime", "T:Jage.Log", "M:Jage.Log.Info(System.String,System.String)",
    "T:Jage.Assets",
]

EDITOR = [
    "T:Jage.Editor.EditorExtension", "T:Jage.Editor.EditorCommandAttribute", "T:Jage.Editor.EditorContext",
    "M:Jage.Editor.EditorContext.Apply(Jage.Editor.SceneEdit)", "T:Jage.Editor.InspectorSectionAttribute",
    "M:Jage.Editor.InspectorSection.Build(Jage.Editor.InspectorBuilder)", "M:Jage.Editor.InspectorBuilder.Field(System.String)",
    "M:Jage.Editor.InspectorBuilder.StyleSheet(System.String)",
    "T:Jage.Editor.ModelPreview", "P:Jage.Editor.ModelPreview.Entity",
    "T:Jage.Editor.BakeStepAttribute", "T:Jage.Editor.BakeContext", "M:Jage.Editor.BakeContext.Read(System.String)",
    "M:Jage.Editor.BakeContext.Write(System.String,System.ReadOnlySpan{System.Byte})",
    "T:Jage.Editor.GizmoDrawerAttribute", "T:Jage.Editor.GizmoChunk`1", "T:Jage.Editor.GizmoWriter",
    "M:Jage.Editor.GizmoWriter.Begin(System.Int32)", "M:Jage.Editor.GizmoWriter.Line(Jage.Vec3,Jage.Vec3)",
]


def members(path, assembly, problems):
    if not path.is_file():
        problems.append(f"{path.name}: missing")
        return {}
    try:
        root = ET.parse(path).getroot()
    except ET.ParseError as e:
        problems.append(f"{path.name}: {e}")
        return {}
    name = root.findtext("assembly/name")
    if name != assembly:
        problems.append(f"{path.name}: names the assembly {name!r}")
    found = {}
    for m in root.iter("member"):
        summary = (m.findtext("summary") or "").strip()
        if summary:
            found[m.get("name")] = summary
    if not found:
        problems.append(f"{path.name}: no member has a summary")
    return found


def main(argv):
    if len(argv) != 2:
        print(__doc__.strip())
        return 2
    folder = pathlib.Path(argv[1])
    problems = []
    runtime = members(folder / "Jage.Runtime.xml", "Jage.Runtime", problems)
    testing = members(folder / "Jage.Testing.xml", "Jage.Testing", problems)
    editor = members(folder / "Jage.Editor.xml", "Jage.Editor", problems)
    if editor:
        problems.extend(f"Jage.Editor.xml: no summary for {m}" for m in EDITOR if m not in editor)
    if runtime:
        problems.extend(f"Jage.Runtime.xml: no summary for {m}" for m in REQUIRED if m not in runtime)
        # a summary that only repeats the member's name says nothing on hover
        for m in REQUIRED:
            text = runtime.get(m, "")
            bare = m.split(":", 1)[1].split("(")[0].split("``")[0].rsplit(".", 1)[-1]
            if text and (len(text.split()) < 2 or text.rstrip(".").strip().lower() == bare.lower()):
                problems.append(f"Jage.Runtime.xml: the summary of {m} only names it: {text!r}")
    for p in problems:
        print(p)
    print(f"Jage.Runtime.xml: {len(runtime)} members with a summary, Jage.Testing.xml: {len(testing)}, Jage.Editor.xml: {len(editor)}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
