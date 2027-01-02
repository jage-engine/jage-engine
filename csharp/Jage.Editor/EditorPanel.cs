// source: own, manual 14 "Project windows"
using System;
using System.Buffers;
using System.Collections.Generic;
using System.Text.Json;
using System.Text.Json.Nodes;
using Jage.UI;

namespace Jage.Editor
{
    /// <summary>A dockable window or one of the four corners inside the Scene view.</summary>
    public enum PanelCorner
    {
        /// <summary>Show a tab in the editor dock.</summary>
        Dock,
        /// <summary>Place the panel in the top left.</summary>
        TopLeft,
        /// <summary>Place the panel in the top right.</summary>
        TopRight,
        /// <summary>Place the panel in the bottom left.</summary>
        BottomLeft,
        /// <summary>Place the panel in the bottom right.</summary>
        BottomRight
    }

    /// <summary>Register a retained window or Scene view overlay in the Window menu.</summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class EditorPanelAttribute : Attribute
    {
        /// <summary>Use a unique id with a project prefix, for example waves.planner.</summary>
        public EditorPanelAttribute(string id, string title = "", PanelCorner corner = PanelCorner.Dock)
            => (Id, Title, Corner) = (id, title, corner);
        /// <summary>The panel argument of window.show and panel.read.</summary>
        public string Id { get; }
        /// <summary>The tab and menu text. Defaults to the class name.</summary>
        public string Title { get; }
        /// <summary>Choose a docked tab or a corner of the Scene view.</summary>
        public PanelCorner Corner { get; }
    }

    /// <summary>A window with a retained tree. Keep view data in State and make edits through commands.</summary>
    public abstract class EditorPanel
    {
        /// <summary>View data kept by panel id over a reload. Store only JSON values.</summary>
        public JsonObject State { get; internal set; } = new();
        /// <summary>The selected entity ids, updated before Build and Refresh.</summary>
        public IReadOnlyList<string> Selection { get; internal set; } = Array.Empty<string>();
        /// <summary>Build the panel once. Add labels, groups and command buttons to root.</summary>
        public abstract void Build(Element root);
        /// <summary>Update the existing controls after Build and when the session changes.</summary>
        public virtual void Refresh() { }
        /// <summary>Make a button that runs a named editor command with the given arguments.</summary>
        public Button CommandButton(string title, string command, JsonObject? args = null)
            => new ActionButton(title, command, args ?? new());
        /// <summary>Use a token stylesheet from the editor folder during Build.</summary>
        public void StyleSheet(string path)
        {
            if (Sheets == null || !Sheets.TryGetValue(path, out string? text))
                throw new ArgumentException("During Build name a .uss file relative to editor/: " + path);
            Styles.Add(new JsonObject { ["name"] = "editor/" + path, ["text"] = text });
        }

        internal sealed class ActionButton : Button
        {
            internal readonly string Command;
            internal readonly JsonObject Arguments;
            internal ActionButton(string title, string command, JsonObject args)
            {
                Text = title;
                AddClass("jage-button");
                Command = command;
                Arguments = args;
            }
        }

        internal Dictionary<string, string>? Sheets;
        internal readonly JsonArray Styles = new();
    }

    public sealed partial class EditorRegistration
    {
        private sealed partial class Entry
        {
            internal Func<EditorPanel>? CreatePanel;
            internal PanelCorner Corner;
            internal EditorPanel? Panel;
            internal Element? Root;

            internal unsafe void ClosePanel()
            {
                if (Root is { RawHandle: not 0 } root)
                {
                    Engine.Api->ui_element_release(root.Handle);
                    root.Gone();
                }
                Panel = null;
                Root = null;
            }
        }

        /// <summary>Register a generated panel factory.</summary>
        public void AddPanel(string id, string title, PanelCorner corner, Func<EditorPanel> create)
            => Register(new Entry { Name = id, Target = title, Kind = "panel", Corner = corner, CreatePanel = create });

        private string ReadPanel(Entry entry, JsonElement request, Utf8JsonWriter json)
        {
            if (!entry.Enabled || entry.CreatePanel == null) return "Enable the panel " + entry.Name + " first.";
            var buffer = new ArrayBufferWriter<byte>();
            if (!entry.Enter(() =>
            {
                using var elements = new BuiltElements();
                var selection = request.GetProperty("selection");
                var ids = new string[selection.GetArrayLength()];
                for (int i = 0; i < ids.Length; ++i) ids[i] = selection[i].GetString()!;
                if (entry.Panel == null)
                {
                    var created = entry.CreatePanel!();
                    created.State = JsonNode.Parse(request.GetProperty("state").GetRawText())!.AsObject();
                    created.Selection = ids;
                    created.Sheets = _sheets;
                    entry.Root = new Element();
                    created.Build(entry.Root);
                    created.Sheets = null;
                    entry.Panel = created;
                }
                var panel = entry.Panel!;
                panel.Selection = ids;
                panel.Refresh();
                using var output = new Utf8JsonWriter(buffer);
                output.WriteStartObject();
                output.WritePropertyName("state");
                panel.State.WriteTo(output);
                output.WritePropertyName("styles");
                panel.Styles.WriteTo(output);
                output.WritePropertyName("tree");
                InspectorBuilder.Tree(entry.Root!).WriteTo(output);
                output.WriteEndObject();
                elements.Keep = entry.Root;
            })) return entry.Name + " failed: " + entry.Fault;
            json.WritePropertyName("panel");
            json.WriteRawValue(buffer.WrittenSpan);
            return "";
        }
    }
}
