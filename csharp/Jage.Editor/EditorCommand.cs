// source: own, manual 14 "Editor commands in C#"
using System;
using System.Buffers;
using System.Collections.Generic;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace Jage.Editor
{
    /// <summary>Makes a static void method an editor command. Take EditorContext first, then named string, bool, int, float or double arguments.</summary>
    [AttributeUsage(AttributeTargets.Method, Inherited = false)]
    public sealed class EditorCommandAttribute : Attribute
    {
        /// <summary>Give the command a project prefix such as garden.plant. The title in Tools defaults to the method name.</summary>
        public EditorCommandAttribute(string name, string title = "") { Name = name; Title = title; }

        /// <summary>The name in the command log, on the command line and in MCP.</summary>
        public string Name { get; }

        /// <summary>The label in Tools and the command palette.</summary>
        public string Title { get; }
    }

    /// <summary>One change to the active scene. Pass it to EditorContext.Apply inside an editor command.</summary>
    public readonly record struct SceneEdit(string Type, string Target = "", string Name = "", JsonNode? Payload = null,
                                             string Parent = "", uint Index = uint.MaxValue)
    {
        /// <summary>Add an entity at the end of the given parent's children, or at the root.</summary>
        public static SceneEdit Create(string name, string parent = "") => new("create-entity", Name: name, Parent: parent);

        /// <summary>Change an entity's name.</summary>
        public static SceneEdit Rename(string id, string name) => new("rename", id, name);

        /// <summary>Set a component field by its dotted path.</summary>
        public static SceneEdit SetProperty(string id, string component, string path, JsonNode? value)
            => new("set-property", id, component + "/" + path, value);
    }

    public sealed partial class EditorContext
    {
        internal List<SceneEdit>? Edits;
        internal string[] Selected = Array.Empty<string>();

        /// <summary>The local entity ids selected when this command started.</summary>
        public IReadOnlyList<string> Selection => Selected;

        /// <summary>Queue a change. The editor applies all changes together as one undo step when the command succeeds.</summary>
        public void Apply(SceneEdit edit)
        {
            if (Edits == null) throw new InvalidOperationException("Apply needs a running editor command.");
            Edits.Add(edit with { Payload = edit.Payload?.DeepClone() });
        }
    }

    public sealed partial class EditorRegistration
    {
        private sealed partial class Entry
        {
            internal Action<EditorContext, JsonElement>? Command;
            internal (string Name, string Type)[] Parameters = Array.Empty<(string, string)>();

            internal void WriteCommand(Utf8JsonWriter json)
            {
                if (Command == null) return;
                json.WriteStartArray("params");
                foreach (var (key, type) in Parameters)
                {
                    json.WriteStartObject();
                    json.WriteString("name", key);
                    json.WriteString("type", type);
                    json.WriteEndObject();
                }
                json.WriteEndArray();
            }
        }

        /// <summary>Registers a generated command with the C# types of its parameters.</summary>
        public void AddCommand(string name, string title, (string, string)[] parameters, Action<EditorContext, JsonElement> run)
            => Register(new Entry { Name = name, Target = title, Kind = "command", Parameters = parameters, Command = run });

        private static bool Accepts(string type, JsonElement value)
        {
            if (type == "string") return value.ValueKind == JsonValueKind.String;
            if (type == "bool") return value.ValueKind is JsonValueKind.True or JsonValueKind.False;
            if (value.ValueKind != JsonValueKind.Number || !value.TryGetDouble(out double n) || !double.IsFinite(n)) return false;
            if (type == "int") return n >= int.MinValue && n <= int.MaxValue && Math.Truncate(n) == n;
            return type == "double" || (type == "float" && float.IsFinite((float)n));
        }

        private string RunCommand(Entry entry, JsonElement request, Utf8JsonWriter json)
        {
            if (!entry.Enabled || entry.Command == null) return "Enable the command " + entry.Name + " first.";
            var args = request.GetProperty("params");
            foreach (var (key, type) in entry.Parameters)
                if (!args.TryGetProperty(key, out var value) || !Accepts(type, value))
                    return $"{entry.Name} needs a {type} for '{key}'.";
            var ids = request.GetProperty("selection");
            var selected = new string[ids.GetArrayLength()];
            for (int i = 0; i < selected.Length; ++i) selected[i] = ids[i].GetString()!;
            var edits = new List<SceneEdit>();
            var context = new EditorContext(_context.ProjectFolder) { Edits = edits, Selected = selected };
            var buffer = new ArrayBufferWriter<byte>();
            if (!entry.Enter(() =>
            {
                try { entry.Command(context, args); }
                finally { context.Edits = null; }
                using var output = new Utf8JsonWriter(buffer);
                WriteEdits(output, edits);
            })) return entry.Name + " failed: " + entry.Fault;
            json.WritePropertyName("edits");
            json.WriteRawValue(buffer.WrittenSpan);
            return "";
        }

        private static void WriteEdits(Utf8JsonWriter json, List<SceneEdit> edits)
        {
            json.WriteStartArray();
            foreach (SceneEdit edit in edits)
            {
                json.WriteStartObject();
                json.WriteString("type", edit.Type);
                json.WriteString("target", edit.Target);
                json.WriteString("name", edit.Name);
                json.WriteString("parent", edit.Parent);
                json.WriteNumber("index", edit.Index);
                if (edit.Payload != null)
                {
                    json.WritePropertyName("payload");
                    edit.Payload.WriteTo(json);
                }
                json.WriteEndObject();
            }
            json.WriteEndArray();
        }
    }
}
