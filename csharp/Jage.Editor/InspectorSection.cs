// source: own, manual 14 "Inspector sections"
using System;
using System.Buffers;
using System.Collections.Generic;
using System.Text.Json;
using System.Text.Json.Nodes;
using Jage.UI;

namespace Jage.Editor
{
    /// <summary>Add a section to the card of each selected component of this type.</summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false, AllowMultiple = true)]
    public sealed class InspectorSectionAttribute : Attribute
    {
        /// <summary>Give the type as typeof(MyComponent). The compiler reads its registered name.</summary>
        public InspectorSectionAttribute(Type component) { Component = component; }
        /// <summary>The type whose Inspector will contain this section.</summary>
        public Type Component { get; }
    }

    /// <summary>Build a retained part of a component's Inspector.</summary>
    public abstract class InspectorSection
    {
        /// <summary>Called once when this selection first shows the component. Use Info for changing text.</summary>
        public abstract void Build(InspectorBuilder inspector);
    }

    /// <summary>The primary entity, the number selected and the component's current fields for an information row.</summary>
    public readonly record struct InspectorValues(string Entity, int Count, JsonElement Component);

    /// <summary>Rows added to a component's Inspector. The other fields keep their generated widgets.</summary>
    public sealed class InspectorBuilder
    {
        private readonly Dictionary<string, string> _sheets;
        internal readonly JsonArray Rows = new();
        internal readonly JsonArray Styles = new();
        private readonly List<(JsonObject Row, Func<InspectorValues, string> Text)> _info = new();
        private JsonArray _current;
        private bool _finished;

        internal InspectorBuilder(Dictionary<string, string> sheets, string entity) { _sheets = sheets; _current = Rows; Entity = entity; }

        /// <summary>The primary entity id, for a button that acts on this object.</summary>
        public string Entity { get; }

        private JsonObject Row(string kind)
        {
            if (_finished) throw new InvalidOperationException("Add inspector rows during Build.");
            var row = new JsonObject { ["kind"] = kind };
            _current.Add(row);
            return row;
        }

        /// <summary>Move a field's normal widget into this section. Use a dotted path for a nested field.</summary>
        public void Field(string path) => Row("field")["path"] = path;

        /// <summary>Leave a field out of the card. Other fields stay visible.</summary>
        public void Hide(string path) => Row("hide")["path"] = path;

        /// <summary>Show a message and update it when the session changes.</summary>
        public void Info(Func<InspectorValues, string> text) => _info.Add((Row("info"), text));

        /// <summary>Show a button that runs an editor command with the given arguments.</summary>
        public void Button(string title, string command, JsonObject? args = null)
        {
            var row = Row("button");
            row["text"] = title;
            row["command"] = command;
            row["args"] = args?.DeepClone() ?? new JsonObject();
        }

        /// <summary>Put rows under a common heading.</summary>
        public void Group(string title, Action<InspectorBuilder> build)
        {
            var row = Row("group");
            row["text"] = title;
            var outer = _current;
            row["rows"] = _current = new JsonArray();
            try { build(this); }
            finally { _current = outer; }
        }

        /// <summary>Take the presentation of a detached UI tree. Put actions in Button and editable values in Field.</summary>
        public unsafe void Add(Element root)
        {
            if (!Engine.Attached || root.RawHandle == 0) throw new InvalidOperationException("Make the UI tree during Build.");
            if (root.Parent != null || root.Document != null) throw new ArgumentException("Pass a detached UI tree.");
            var row = Row("element");
            try { row["tree"] = Tree(root); }
            finally
            {
                Engine.Api->ui_element_release(root.Handle);
                root.Gone();
            }
        }

        internal static JsonObject Tree(Element e, HashSet<string>? previews = null)
        {
            var children = new JsonArray();
            foreach (var child in e.Children) children.Add(Tree(child, previews));
            var tree = new JsonObject { ["type"] = e.Type, ["name"] = e.Name, ["text"] = e.ReadText(), ["tooltip"] = e.Tooltip,
                ["classes"] = string.Join(" ", e.Classes), ["enabled"] = e.EnabledSelf, ["children"] = children };
            if (e is EditorPanel.ActionButton action)
            {
                tree["command"] = action.Command;
                tree["args"] = action.Arguments.DeepClone();
            }
            if (e is ModelPreview model)
            {
                if (previews == null) throw new ArgumentException("Add ModelPreview to an EditorPanel.");
                if (string.IsNullOrWhiteSpace(e.Name) || !previews.Add(e.Name))
                    throw new ArgumentException("Give each ModelPreview a unique name in this panel.");
                tree["preview"] = new JsonObject { ["entity"] = model.Entity ?? "", ["width"] = model.Width, ["height"] = model.Height };
            }
            return tree;
        }

        /// <summary>Use a token stylesheet from the editor folder. The compiler includes its text with the section.</summary>
        public void StyleSheet(string path)
        {
            if (_finished || !_sheets.TryGetValue(path, out string? text))
                throw new ArgumentException("During Build name a .uss file relative to editor/: " + path);
            Styles.Add(new JsonObject { ["name"] = "editor/" + path, ["text"] = text });
        }

        internal void Refresh(InspectorValues values, Utf8JsonWriter writer)
        {
            _finished = true;
            foreach (var (row, text) in _info) row["text"] = text(values);
            writer.WriteStartObject();
            writer.WriteBoolean("live", _info.Count != 0);
            writer.WritePropertyName("rows");
            Rows.WriteTo(writer);
            writer.WritePropertyName("styles");
            Styles.WriteTo(writer);
            writer.WriteEndObject();
        }
    }

    internal sealed class BuiltElements : IDisposable
    {
        private readonly List<Element>? _previous = Ui.Building;
        private readonly List<Element> _created = new();

        internal Element? Keep;
        internal BuiltElements() => Ui.Building = _created;

        public unsafe void Dispose()
        {
            Ui.Building = _previous;
            foreach (var e in _created)
            {
                if (e == Keep || e.RawHandle == 0 || e.Parent != null || e.Document != null) continue;
                Engine.Api->ui_element_release(e.Handle);
                e.Gone();
            }
        }
    }

    public sealed partial class EditorRegistration
    {
        private readonly Dictionary<string, string> _sheets = new(StringComparer.Ordinal);

        private sealed partial class Entry
        {
            internal Func<InspectorSection>? CreateInspector;
            internal InspectorBuilder? Inspector;
        }

        /// <summary>Registers a generated Inspector section for a component.</summary>
        public void AddInspector(string name, string component, Func<InspectorSection> create)
            => Register(new Entry { Name = name, Target = component, Kind = "inspector", CreateInspector = create });

        /// <summary>Receives a stylesheet from the project's compiler.</summary>
        public void AddStyleSheet(string path, string text) => _sheets[path] = text;

        private string Inspect(Entry entry, JsonElement request, Utf8JsonWriter json)
        {
            if (!entry.Enabled || entry.CreateInspector == null) return "Enable the Inspector section " + entry.Name + " first.";
            var buffer = new ArrayBufferWriter<byte>();
            if (!entry.Enter(() =>
            {
                if (entry.Inspector == null || request.GetProperty("build").GetBoolean())
                {
                    entry.Inspector = new InspectorBuilder(_sheets, request.GetProperty("entity").GetString()!);
                    using var elements = new BuiltElements();
                    entry.CreateInspector().Build(entry.Inspector);
                }
                var values = new InspectorValues(request.GetProperty("entity").GetString()!, request.GetProperty("count").GetInt32(),
                                                 request.GetProperty("component").Clone());
                using var output = new Utf8JsonWriter(buffer);
                entry.Inspector.Refresh(values, output);
            })) return entry.Name + " failed: " + entry.Fault;
            json.WritePropertyName("section");
            json.WriteRawValue(buffer.WrittenSpan);
            return "";
        }
    }
}
