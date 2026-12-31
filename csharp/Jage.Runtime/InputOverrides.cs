// source: own, manual 22 "Overrides"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;

namespace Jage.Input
{
    /// <summary>The jage-input-overrides v1 document over one or several action maps (manual 22, "Overrides").</summary>
    public static class InputOverrides
    {
        public static string ToJson(IReadOnlyList<InputActionMap> maps) => ToJson(maps, "");

        // a map that is not in the list keeps what the earlier document has for it
        internal static string ToJson(IReadOnlyList<InputActionMap> maps, string earlier)
        {
            using var stream = new MemoryStream();
            using (var w = new Utf8JsonWriter(stream, new JsonWriterOptions { Indented = true }))
            {
                WriteDocument(w, maps, earlier);
            }
            return Encoding.UTF8.GetString(stream.ToArray());
        }

        private static void WriteOthers(Utf8JsonWriter w, IReadOnlyList<InputActionMap> maps, string earlier)
        {
            if (earlier.Length == 0 || !Read(earlier, out var document, out _)) return;
            using (document)
            {
                if (!document!.RootElement.TryGetProperty("maps", out var entries)) return;
                foreach (var entry in entries.EnumerateArray())
                {
                    string name = entry.GetProperty("name").GetString() ?? "";
                    bool listed = false;
                    for (int i = 0; i < maps.Count && !listed; ++i) listed = maps[i] != null && string.Equals(maps[i].Name, name, StringComparison.Ordinal);
                    if (!listed) entry.WriteTo(w);
                }
            }
        }

        internal static void WriteDocument(Utf8JsonWriter w, IReadOnlyList<InputActionMap> maps, string earlier = "")
        {
            w.WriteStartObject();
            w.WriteString("format", "jage-input-overrides");
            w.WriteNumber("version", 1);
            w.WriteStartArray("maps");
            for (int mi = 0; mi < maps.Count; ++mi)
            {
                InputActionMap map = maps[mi];
                if (map == null || !map.HasOverrides) continue;
                w.WriteStartObject();
                w.WriteString("name", map.Name);
                w.WriteStartArray("actions");
                for (int ai = 0; ai < map.Actions.Count; ++ai)
                {
                    InputAction a = map.Actions[ai];
                    if (!a.HasAnyOverride) continue;
                    w.WriteStartObject();
                    w.WriteString("name", a.Name);
                    if (a.IsReplaced)
                    {
                        w.WriteStartArray("replace");
                        for (int bi = 0; bi < a.Bindings.Count; ++bi) a.Bindings[bi].Write(w);
                        w.WriteEndArray();
                    }
                    else
                    {
                        w.WriteStartArray("bindings");
                        var defaults = a.DefaultBindings;
                        var current = a.Bindings;
                        int defCount = defaults.Count;
                        for (int bi = 0; bi < current.Count; ++bi)
                        {
                            if (bi < defCount)
                            {
                                if (current[bi].SameBinding(defaults[bi])) continue;
                                w.WriteStartObject();
                                w.WriteNumber("index", bi);
                                w.WritePropertyName("was");
                                defaults[bi].Write(w);
                                w.WritePropertyName("now");
                                current[bi].Write(w, defaults[bi]);
                                w.WriteEndObject();
                            }
                            else
                            {
                                w.WriteStartObject();
                                w.WriteNumber("index", bi);
                                w.WritePropertyName("was");
                                w.WriteStartObject();
                                w.WriteEndObject();
                                w.WritePropertyName("now");
                                current[bi].Write(w);
                                w.WriteEndObject();
                            }
                        }
                        w.WriteEndArray();
                    }
                    w.WriteEndObject();
                }
                w.WriteEndArray();
                w.WriteEndObject();
            }
            WriteOthers(w, maps, earlier);
            w.WriteEndArray();
            w.WriteEndObject();
        }

        public static bool Apply(IReadOnlyList<InputActionMap> maps, string json, out string dropped, out string error)
        {
            return ApplyCore(maps, singleScope: false, json, out dropped, out error);
        }

        // a document that keeps entries of maps the game has not made: their lines are left out of dropped
        internal static bool ApplyKnown(IReadOnlyList<InputActionMap> maps, string json, out string dropped, out string error)
        {
            return ApplyCore(maps, singleScope: true, json, out dropped, out error);
        }

        internal static bool ApplySingle(InputActionMap map, string json, out string dropped, out string error)
        {
            return ApplyCore(new[] { map }, singleScope: true, json, out dropped, out error);
        }

        internal static bool IsOverridesFormat(string json)
        {
            try
            {
                using var doc = JsonDocument.Parse(json);
                return doc.RootElement.ValueKind == JsonValueKind.Object
                    && doc.RootElement.TryGetProperty("format", out var f)
                    && f.ValueKind == JsonValueKind.String
                    && f.GetString() == "jage-input-overrides";
            }
            catch
            {
                return false;
            }
        }

        // Reader ladder: validates format, version and structural invariants before mutating any map.
        private static bool Read(string json, out JsonDocument? document, out string error)
        {
            document = null;
            error = "";
            try
            {
                var doc = JsonDocument.Parse(json);
                JsonElement root = doc.RootElement;
                if (root.ValueKind != JsonValueKind.Object)
                {
                    doc.Dispose();
                    error = "not a jage-input-overrides document";
                    return false;
                }
                if (!root.TryGetProperty("format", out var format) || format.ValueKind != JsonValueKind.String || format.GetString() != "jage-input-overrides")
                {
                    doc.Dispose();
                    error = "not a jage-input-overrides document";
                    return false;
                }
                int version = 1;
                if (root.TryGetProperty("version", out var versionEl))
                {
                    if (versionEl.ValueKind != JsonValueKind.Number || !versionEl.TryGetInt32(out version))
                    {
                        doc.Dispose();
                        error = "invalid version";
                        return false;
                    }
                    if (version > 1)
                    {
                        doc.Dispose();
                        error = $"version {version} is newer than this reader's 1";
                        return false;
                    }
                    if (version < 1)
                    {
                        doc.Dispose();
                        error = $"invalid version {version}";
                        return false;
                    }
                }
                if (root.TryGetProperty("maps", out var mapsEl))
                {
                    if (mapsEl.ValueKind != JsonValueKind.Array)
                    {
                        doc.Dispose();
                        error = "maps must be an array";
                        return false;
                    }
                    Dictionary<(string, string), int>? actionModes = null;
                    foreach (var m in mapsEl.EnumerateArray())
                    {
                        if (m.ValueKind != JsonValueKind.Object || !m.TryGetProperty("name", out var mn) || mn.ValueKind != JsonValueKind.String)
                        {
                            doc.Dispose();
                            error = "each map entry needs a string name";
                            return false;
                        }
                        string mapName = mn.GetString() ?? "";
                        if (m.TryGetProperty("actions", out var actsEl))
                        {
                            if (actsEl.ValueKind != JsonValueKind.Array)
                            {
                                doc.Dispose();
                                error = $"map {mapName}: actions must be an array";
                                return false;
                            }
                            foreach (var a in actsEl.EnumerateArray())
                            {
                                if (a.ValueKind != JsonValueKind.Object || !a.TryGetProperty("name", out var an) || an.ValueKind != JsonValueKind.String)
                                {
                                    doc.Dispose();
                                    error = $"map {mapName}: each action entry needs a string name";
                                    return false;
                                }
                                string actName = an.GetString() ?? "";
                                bool hasReplace = a.TryGetProperty("replace", out var repEl);
                                bool hasBindings = a.TryGetProperty("bindings", out var bindEl);
                                int bits = (hasReplace ? 1 : 0) | (hasBindings ? 2 : 0);
                                if (bits != 0)
                                {
                                    actionModes ??= new Dictionary<(string, string), int>();
                                    var key = (mapName, actName);
                                    actionModes.TryGetValue(key, out int prevBits);
                                    int combined = prevBits | bits;
                                    if (combined == 3)
                                    {
                                        doc.Dispose();
                                        error = $"action {actName}: cannot have both replace and bindings";
                                        return false;
                                    }
                                    actionModes[key] = combined;
                                }
                                if (hasReplace)
                                {
                                    if (repEl.ValueKind != JsonValueKind.Array)
                                    {
                                        doc.Dispose();
                                        error = $"action {actName}: replace must be an array";
                                        return false;
                                    }
                                    foreach (var repItem in repEl.EnumerateArray())
                                    {
                                        if (!InputBinding.ValidateShape(repItem, actName, allowEmpty: true, out error))
                                        {
                                            doc.Dispose();
                                            return false;
                                        }
                                    }
                                }
                                if (hasBindings)
                                {
                                    if (bindEl.ValueKind != JsonValueKind.Array)
                                    {
                                        doc.Dispose();
                                        error = $"action {actName}: bindings must be an array";
                                        return false;
                                    }
                                    foreach (var entry in bindEl.EnumerateArray())
                                    {
                                        if (entry.ValueKind != JsonValueKind.Object
                                            || !entry.TryGetProperty("index", out var idxEl) || idxEl.ValueKind != JsonValueKind.Number || !idxEl.TryGetInt32(out _)
                                            || !entry.TryGetProperty("was", out var wasEl) || wasEl.ValueKind != JsonValueKind.Object
                                            || !entry.TryGetProperty("now", out var nowEl) || nowEl.ValueKind != JsonValueKind.Object)
                                        {
                                            doc.Dispose();
                                            error = $"action {actName}: malformed binding override entry";
                                            return false;
                                        }
                                        if (!IsEmptyObject(wasEl) && !InputBinding.ValidateShape(wasEl, actName, allowEmpty: true, out error))
                                        {
                                            doc.Dispose();
                                            return false;
                                        }
                                        if (!InputBinding.ValidateShape(nowEl, actName, allowEmpty: true, out error))
                                        {
                                            doc.Dispose();
                                            return false;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                document = doc;
                return true;
            }
            catch (JsonException e)
            {
                error = e.Message;
                return false;
            }
            catch (InvalidOperationException e)
            {
                error = e.Message;
                return false;
            }
            catch (FormatException e)
            {
                error = e.Message;
                return false;
            }
        }

        private static bool ApplyCore(IReadOnlyList<InputActionMap> maps, bool singleScope, string json, out string dropped, out string error)
        {
            dropped = "";
            error = "";
            if (!Read(json, out var doc, out error)) return false;
            using (doc)
            {
                JsonElement root = doc!.RootElement;
                if (!root.TryGetProperty("maps", out var mapsEl)) return true;

                var droppedLines = new List<string>();
                foreach (var mapEntry in mapsEl.EnumerateArray())
                {
                    string mapName = mapEntry.GetProperty("name").GetString() ?? "";
                    InputActionMap? targetMap = null;
                    for (int i = 0; i < maps.Count; ++i)
                    {
                        if (maps[i] != null && string.Equals(maps[i].Name, mapName, StringComparison.Ordinal))
                        {
                            targetMap = maps[i];
                            break;
                        }
                    }
                    if (targetMap == null)
                    {
                        if (!singleScope) droppedLines.Add($"{mapName}: unknown input action map");
                        continue;
                    }
                    if (!mapEntry.TryGetProperty("actions", out var actionsEl)) continue;

                    List<InputAction>? changed = null;
                    foreach (var actionEntry in actionsEl.EnumerateArray())
                    {
                        string actionName = actionEntry.GetProperty("name").GetString() ?? "";
                        if (!targetMap.TryGet(actionName, out var action) || action == null)
                        {
                            droppedLines.Add($"{mapName}/{actionName}: unknown input action");
                            continue;
                        }
                        if (actionEntry.TryGetProperty("replace", out var replaceEl))
                        {
                            var list = new List<InputBinding>();
                            bool ok = true;
                            int idx = 0;
                            foreach (var bEl in replaceEl.EnumerateArray())
                            {
                                if (idx >= InputAction.MaxBindings)
                                {
                                    droppedLines.Add($"{mapName}/{actionName}[{idx}]: exceeds the maximum of 8 bindings");
                                    ++idx;
                                    continue;
                                }
                                if (!InputBinding.TryRead(bEl, actionName, allowEmpty: true, null, out var parsed, out string bErr))
                                {
                                    droppedLines.Add($"{mapName}/{actionName}: {bErr}");
                                    ok = false;
                                    break;
                                }
                                list.Add(parsed!);
                                ++idx;
                            }
                            if (ok)
                            {
                                action.Replace(list, markReplaced: true);
                                changed ??= new List<InputAction>();
                                changed.Add(action);
                            }
                        }
                        else if (actionEntry.TryGetProperty("bindings", out var bindingsEl))
                        {
                            bool actionChanged = false;
                            foreach (var entry in bindingsEl.EnumerateArray())
                            {
                                if (entry.ValueKind != JsonValueKind.Object
                                    || !entry.TryGetProperty("index", out var idxEl) || idxEl.ValueKind != JsonValueKind.Number || !idxEl.TryGetInt32(out int index)
                                    || !entry.TryGetProperty("was", out var wasEl) || wasEl.ValueKind != JsonValueKind.Object
                                    || !entry.TryGetProperty("now", out var nowEl) || nowEl.ValueKind != JsonValueKind.Object)
                                {
                                    droppedLines.Add($"{mapName}/{actionName}: malformed binding override entry");
                                    continue;
                                }

                                bool emptyWas = IsEmptyObject(wasEl);
                                var defaults = action.DefaultBindings;
                                if (emptyWas)
                                {
                                    if (index >= InputAction.MaxBindings)
                                    {
                                        droppedLines.Add($"{mapName}/{actionName}[{index}]: exceeds the maximum of 8 bindings");
                                        continue;
                                    }
                                    if (index != action.Bindings.Count)
                                    {
                                        droppedLines.Add($"{mapName}/{actionName}[{index}]: added binding index does not follow {action.Bindings.Count}");
                                        continue;
                                    }
                                    if (!InputBinding.TryRead(nowEl, actionName, allowEmpty: true, null, out var added, out string bErr))
                                    {
                                        droppedLines.Add($"{mapName}/{actionName}[{index}]: {bErr}");
                                        continue;
                                    }
                                    action.AppendOverride(added!);
                                    actionChanged = true;
                                }
                                else
                                {
                                    if (index < 0 || index >= defaults.Count || index >= action.Bindings.Count)
                                    {
                                        droppedLines.Add($"{mapName}/{actionName}[{index}]: binding index out of range");
                                        continue;
                                    }
                                    InputBinding defBinding = defaults[index];
                                    string wasDesc = DescribeRawBinding(wasEl);
                                    if (!InputBinding.TryRead(wasEl, actionName, allowEmpty: true, null, out var wasBinding, out _)
                                        || !wasBinding!.SameControls(defBinding))
                                    {
                                        droppedLines.Add($"{mapName}/{actionName}[{index}]: the default changed from {wasDesc} to {defBinding.DescribeControls()}");
                                        continue;
                                    }
                                    if (!InputBinding.TryRead(nowEl, actionName, allowEmpty: true, defBinding, out var nowBinding, out string nErr))
                                    {
                                        droppedLines.Add($"{mapName}/{actionName}[{index}]: {nErr}");
                                        continue;
                                    }
                                    action.SetOverrideAt(index, nowBinding!);
                                    actionChanged = true;
                                }
                            }
                            if (actionChanged)
                            {
                                changed ??= new List<InputAction>();
                                changed.Add(action);
                            }
                        }
                    }

                    if (changed != null)
                    {
                        targetMap.BumpEpoch();
                        for (int i = 0; i < changed.Count; ++i) targetMap.RaiseBindingsChanged(changed[i]);
                    }
                }

                dropped = droppedLines.Count == 0 ? "" : string.Join("\n", droppedLines);
                return true;
            }
        }

        private static bool IsEmptyObject(JsonElement obj)
        {
            foreach (var _ in obj.EnumerateObject()) return false;
            return true;
        }

        private static string DescribeRawBinding(JsonElement obj)
        {
            bool hasNeg = obj.TryGetProperty("negative", out var nEl) && nEl.ValueKind == JsonValueKind.String;
            bool hasPos = obj.TryGetProperty("positive", out var pEl) && pEl.ValueKind == JsonValueKind.String;
            if (hasNeg || hasPos) return (hasNeg ? nEl.GetString() ?? "" : "") + "|" + (hasPos ? pEl.GetString() ?? "" : "");
            if (obj.TryGetProperty("path", out var pathEl) && pathEl.ValueKind == JsonValueKind.String) return pathEl.GetString() ?? "";
            return "";
        }
    }

    /// <summary>Managed entry for `jage input-overrides` and MCP `cli.input-overrides` (manual 22, "Overrides").</summary>
    public static unsafe class InputOverridesCommand
    {
        [UnmanagedCallersOnly]
        public static int Run(byte* utf8, int length)
        {
            try
            {
                string raw = utf8 != null && length > 0 ? Encoding.UTF8.GetString(utf8, length) : "";
                string[] parts = raw.Split('\0');
                return RunParsed(parts);
            }
            catch (Exception e)
            {
                Log.Error("input", "input-overrides failed: " + e.Message);
                return 1;
            }
        }

        private static int RunParsed(string[] parts)
        {
            if (parts.Length == 0 || string.IsNullOrEmpty(parts[0]))
                return Fail(false, "input-overrides: missing subcommand", Array.Empty<string>());

            string sub = parts[0];
            string filePath = "";
            string inPath = "";
            string mapName = "";
            string actionName = "";
            string indexText = "";
            bool hasPath = false;
            string pathValue = "";
            string partText = "";
            string scaleText = "";
            string invertText = "";
            string deadzoneText = "";
            string policyText = "report";
            bool allFlag = false;
            bool pruneFlag = false;
            bool jsonFlag = false;

            for (int i = 1; i < parts.Length; ++i)
            {
                string key = parts[i];
                if (key == "--all") { allFlag = true; continue; }
                if (key == "--prune") { pruneFlag = true; continue; }
                if (key == "--json") { jsonFlag = true; continue; }
                if (i + 1 >= parts.Length) continue;
                string val = parts[++i];
                switch (key)
                {
                    case "--file": filePath = val; break;
                    case "--in": inPath = val; break;
                    case "--map": mapName = val; break;
                    case "--action": actionName = val; break;
                    case "--index": indexText = val; break;
                    case "--path": hasPath = true; pathValue = val; break;
                    case "--part": partText = val; break;
                    case "--scale": scaleText = val; break;
                    case "--invert": invertText = val; break;
                    case "--deadzone": deadzoneText = val; break;
                    case "--policy": policyText = val; break;
                }
            }

            var maps = new List<InputActionMap>(InputActionMap.RegisteredMaps);
            return sub switch
            {
                "get" => RunGet(maps, filePath, jsonFlag),
                "set" => RunSet(maps, filePath, mapName, actionName, indexText, hasPath, pathValue, partText, scaleText, invertText, deadzoneText, policyText, pruneFlag, jsonFlag),
                "reset" => RunReset(maps, filePath, mapName, actionName, indexText, allFlag, pruneFlag, jsonFlag),
                "apply" => RunApply(maps, filePath, inPath, pruneFlag, jsonFlag),
                _ => Fail(jsonFlag, "input-overrides: unknown subcommand " + sub, Array.Empty<string>()),
            };
        }

        private static string[] SplitLines(string text) => string.IsNullOrEmpty(text) ? Array.Empty<string>() : text.Split('\n');

        private static int RunGet(List<InputActionMap> maps, string filePath, bool json)
        {
            string[] dropped = Array.Empty<string>();
            if (!string.IsNullOrEmpty(filePath) && File.Exists(filePath))
            {
                string text = File.ReadAllText(filePath, Encoding.UTF8);
                if (!InputOverrides.Apply(maps, text, out string dropText, out string error))
                    return Fail(json, error, Array.Empty<string>());
                dropped = SplitLines(dropText);
            }
            if (json)
            {
                WriteDocJson(maps, dropped, null);
                return 0;
            }
            PrintHumanDocument(maps, dropped);
            return 0;
        }

        private static int RunSet(List<InputActionMap> maps, string filePath, string mapName, string actionName, string indexText,
            bool hasPath, string pathValue, string partText, string scaleText, string invertText, string deadzoneText, string policyText,
            bool prune, bool json)
        {
            if (string.IsNullOrEmpty(filePath)) return Fail(json, "set requires --file <overrides.json>", Array.Empty<string>());
            if (string.IsNullOrEmpty(mapName)) return Fail(json, "set requires --map <map>", Array.Empty<string>());
            if (string.IsNullOrEmpty(actionName)) return Fail(json, "set requires --action <action>", Array.Empty<string>());
            if (!int.TryParse(indexText, NumberStyles.Integer, CultureInfo.InvariantCulture, out int index))
                return Fail(json, "set requires an integer --index <n>", Array.Empty<string>());
            if (!hasPath && string.IsNullOrEmpty(scaleText) && string.IsNullOrEmpty(invertText) && string.IsNullOrEmpty(deadzoneText))
                return Fail(json, "set requires at least one of --path, --scale, --invert or --deadzone", Array.Empty<string>());

            if (!TryParsePolicy(policyText, out RebindConflicts policy))
                return Fail(json, "unknown --policy " + policyText + " (report, refuse, swap or unbind)", Array.Empty<string>());

            BindingPart part = BindingPart.Whole;
            if (!string.IsNullOrEmpty(partText))
            {
                if (partText == "negative") part = BindingPart.Negative;
                else if (partText == "positive") part = BindingPart.Positive;
                else return Fail(json, "unknown --part " + partText + " (negative or positive)", Array.Empty<string>());
            }

            float? scale = null;
            if (!string.IsNullOrEmpty(scaleText))
            {
                if (!float.TryParse(scaleText, NumberStyles.Float, CultureInfo.InvariantCulture, out float s))
                    return Fail(json, "invalid --scale " + scaleText, Array.Empty<string>());
                scale = s;
            }
            bool? invert = null;
            if (!string.IsNullOrEmpty(invertText))
            {
                if (invertText == "true") invert = true;
                else if (invertText == "false") invert = false;
                else return Fail(json, "invalid --invert " + invertText + " (true or false)", Array.Empty<string>());
            }
            float? deadzone = null;
            if (!string.IsNullOrEmpty(deadzoneText))
            {
                if (!float.TryParse(deadzoneText, NumberStyles.Float, CultureInfo.InvariantCulture, out float dz))
                    return Fail(json, "invalid --deadzone " + deadzoneText, Array.Empty<string>());
                deadzone = dz;
            }

            string[] dropped = Array.Empty<string>();
            if (File.Exists(filePath))
            {
                string text = File.ReadAllText(filePath, Encoding.UTF8);
                if (!InputOverrides.Apply(maps, text, out string dropText, out string error))
                    return Fail(json, error, Array.Empty<string>());
                dropped = SplitLines(dropText);
                if (dropped.Length > 0 && !prune)
                    return Fail(json, "--file has stale or unknown entries; run 'jage input-overrides apply --prune' to prune them first, or pass --prune", dropped);
            }

            InputActionMap? map = InputActionMap.Find(mapName);
            if (map == null) return Fail(json, "unknown input action map " + mapName, dropped);
            if (!map.TryGet(actionName, out var action) || action == null) return Fail(json, "unknown input action " + actionName, dropped);
            if (index < 0 || index >= action.Bindings.Count) return Fail(json, "no binding at index " + index, dropped);

            var conflictMaps = new List<InputActionMap>();
            for (int i = 0; i < maps.Count; ++i)
                if (!ReferenceEquals(maps[i], map)) conflictMaps.Add(maps[i]);

            RebindResult result;
            try
            {
                if (hasPath)
                {
                    result = action.Bindings[index].IsComposite
                        ? action.SetBindingPart(index, part, pathValue, policy, conflictMaps)
                        : (part != BindingPart.Whole
                            ? throw new ArgumentException("--part cannot be used on a plain binding")
                            : action.SetBinding(index, pathValue, policy, conflictMaps));
                }
                else
                {
                    InputBinding cur = action.Bindings[index];
                    string p = cur.IsComposite ? cur.Negative + "|" + cur.Positive : cur.Path;
                    result = new RebindResult(RebindState.Completed, RebindReason.None, action, index, p, p, cur.Negative, cur.Positive, 0f, Array.Empty<RebindConflict>());
                }

                if (result.State == RebindState.Refused)
                {
                    PrintSetResult(result, part, maps, dropped, json, includeDocument: false);
                    return 1;
                }

                if (scale.HasValue || invert.HasValue || deadzone.HasValue)
                    action.SetBindingParameters(index, scale, invert, deadzone);
            }
            catch (Exception e) when (e is ArgumentException or ArgumentOutOfRangeException)
            {
                return Fail(json, e.Message, dropped);
            }

            if (!WriteAtomic(filePath, InputOverrides.ToJson(maps), out string writeError))
                return Fail(json, writeError, dropped);

            PrintSetResult(result, part, maps, dropped, json, includeDocument: true);
            return 0;
        }

        private static int RunReset(List<InputActionMap> maps, string filePath, string mapName, string actionName, string indexText, bool all, bool prune, bool json)
        {
            if (string.IsNullOrEmpty(filePath)) return Fail(json, "reset requires --file <overrides.json>", Array.Empty<string>());
            if (!all && (string.IsNullOrEmpty(mapName) || string.IsNullOrEmpty(actionName)))
                return Fail(json, "reset requires --all or --map <map> --action <action>", Array.Empty<string>());

            string[] dropped = Array.Empty<string>();
            if (File.Exists(filePath))
            {
                string text = File.ReadAllText(filePath, Encoding.UTF8);
                if (!InputOverrides.Apply(maps, text, out string dropText, out string error))
                    return Fail(json, error, Array.Empty<string>());
                dropped = SplitLines(dropText);
                if (dropped.Length > 0 && !prune)
                    return Fail(json, "--file has stale or unknown entries; run 'jage input-overrides apply --prune' to prune them first, or pass --prune", dropped);
            }

            if (all)
            {
                for (int i = 0; i < maps.Count; ++i) maps[i].ResetBindings();
            }
            else
            {
                InputActionMap? map = InputActionMap.Find(mapName);
                if (map == null) return Fail(json, "unknown input action map " + mapName, dropped);
                if (!map.TryGet(actionName, out var action) || action == null) return Fail(json, "unknown input action " + actionName, dropped);
                if (!string.IsNullOrEmpty(indexText))
                {
                    if (!int.TryParse(indexText, NumberStyles.Integer, CultureInfo.InvariantCulture, out int index) || index < 0 || index >= action.Bindings.Count)
                        return Fail(json, "no binding at index " + indexText, dropped);
                    action.ResetBinding(index);
                }
                else
                {
                    action.ResetBindings();
                }
            }

            if (!WriteAtomic(filePath, InputOverrides.ToJson(maps), out string writeError))
                return Fail(json, writeError, dropped);

            if (json) WriteDocJson(maps, dropped, null);
            else PrintHumanDocument(maps, dropped);
            return 0;
        }

        private static int RunApply(List<InputActionMap> maps, string filePath, string inPath, bool prune, bool json)
        {
            if (string.IsNullOrEmpty(filePath)) return Fail(json, "apply requires --file <overrides.json>", Array.Empty<string>());
            if (string.IsNullOrEmpty(inPath)) return Fail(json, "apply requires --in <input.json | ->", Array.Empty<string>());

            string inputText;
            if (inPath == "-")
            {
                inputText = Console.In.ReadToEnd();
            }
            else
            {
                if (!File.Exists(inPath)) return Fail(json, "input file not found: " + inPath, Array.Empty<string>());
                inputText = File.ReadAllText(inPath, Encoding.UTF8);
            }

            if (!InputOverrides.Apply(maps, inputText, out string dropText, out string error))
                return Fail(json, error, Array.Empty<string>());

            string[] dropped = SplitLines(dropText);
            if (dropped.Length > 0 && !prune)
                return Fail(json, "--in has stale or unknown entries; pass --prune to write the pruned document", dropped);

            if (!WriteAtomic(filePath, InputOverrides.ToJson(maps), out string writeError))
                return Fail(json, writeError, dropped);

            if (json) WriteDocJson(maps, dropped, null);
            else PrintHumanDocument(maps, dropped);
            return 0;
        }

        private static bool TryParsePolicy(string text, out RebindConflicts policy)
        {
            switch (text)
            {
                case "report": policy = RebindConflicts.Report; return true;
                case "refuse": policy = RebindConflicts.Refuse; return true;
                case "swap": policy = RebindConflicts.Swap; return true;
                case "unbind": policy = RebindConflicts.Unbind; return true;
                default: policy = RebindConflicts.Report; return false;
            }
        }

        private static bool WriteAtomic(string filePath, string content, out string error)
        {
            error = "";
            try
            {
                string full = Path.GetFullPath(filePath);
                string? dir = Path.GetDirectoryName(full);
                if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
                string tmp = full + ".tmp-" + Environment.ProcessId.ToString(CultureInfo.InvariantCulture);
                File.WriteAllText(tmp, content, new UTF8Encoding(false));
                File.Move(tmp, full, overwrite: true);
                return true;
            }
            catch (Exception e)
            {
                error = "cannot write " + filePath + ": " + e.Message;
                return false;
            }
        }

        private static int Fail(bool json, string error, string[] dropped)
        {
            if (json)
            {
                using var stream = new MemoryStream();
                using (var w = new Utf8JsonWriter(stream, new JsonWriterOptions { Indented = true }))
                {
                    w.WriteStartObject();
                    w.WriteString("error", error);
                    w.WriteStartArray("dropped");
                    for (int i = 0; i < dropped.Length; ++i) w.WriteStringValue(dropped[i]);
                    w.WriteEndArray();
                    w.WriteEndObject();
                }
                Console.Out.WriteLine(Encoding.UTF8.GetString(stream.ToArray()));
            }
            else
            {
                for (int i = 0; i < dropped.Length; ++i) Console.Out.WriteLine("dropped: " + dropped[i]);
                Log.Error("input", error);
            }
            return 1;
        }

        private static void WriteDocJson(List<InputActionMap> maps, string[] dropped, string? error)
        {
            using var stream = new MemoryStream();
            using (var w = new Utf8JsonWriter(stream, new JsonWriterOptions { Indented = true }))
            {
                w.WriteStartObject();
                w.WritePropertyName("document");
                InputOverrides.WriteDocument(w, maps);
                w.WriteStartArray("dropped");
                for (int i = 0; i < dropped.Length; ++i) w.WriteStringValue(dropped[i]);
                w.WriteEndArray();
                if (error != null) w.WriteString("error", error);
                bool scoped = false;
                for (int mi = 0; mi < maps.Count; ++mi) scoped = scoped || maps[mi].Scopes.Count > 0;
                if (scoped)
                {
                    w.WriteStartArray("scopes");
                    for (int mi = 0; mi < maps.Count; ++mi)
                    {
                        for (int ai = 0; ai < maps[mi].Actions.Count; ++ai)
                        {
                            InputAction a = maps[mi].Actions[ai];
                            if (a.Scopes.Count == 0) continue;
                            w.WriteStartObject();
                            w.WriteString("map", maps[mi].Name);
                            w.WriteString("action", a.Name);
                            w.WriteStartArray("scopes");
                            for (int si = 0; si < a.Scopes.Count; ++si) w.WriteStringValue(a.Scopes[si]);
                            w.WriteEndArray();
                            w.WriteEndObject();
                        }
                    }
                    w.WriteEndArray();
                }
                w.WriteEndObject();
            }
            Console.Out.WriteLine(Encoding.UTF8.GetString(stream.ToArray()));
        }

        private static void PrintHumanDocument(List<InputActionMap> maps, string[] dropped)
        {
            bool any = false;
            for (int mi = 0; mi < maps.Count; ++mi)
            {
                InputActionMap map = maps[mi];
                if (!map.HasOverrides) continue;
                for (int ai = 0; ai < map.Actions.Count; ++ai)
                {
                    InputAction a = map.Actions[ai];
                    if (!a.HasAnyOverride) continue;
                    for (int bi = 0; bi < a.Bindings.Count; ++bi)
                    {
                        if (!a.IsOverridden(bi)) continue;
                        any = true;
                        Console.Out.WriteLine($"{map.Name}/{a.Name}[{bi}]: {a.Bindings[bi].DescribeControls()}");
                    }
                }
            }
            if (!any) Console.Out.WriteLine("(no overrides)");
            for (int mi = 0; mi < maps.Count; ++mi)
            {
                for (int ai = 0; ai < maps[mi].Actions.Count; ++ai)
                {
                    InputAction a = maps[mi].Actions[ai];
                    if (a.Scopes.Count > 0) Console.Out.WriteLine($"{maps[mi].Name}/{a.Name} scopes: {string.Join(", ", a.Scopes)}");
                }
            }
            for (int i = 0; i < dropped.Length; ++i)
            {
                Log.Warning("input", dropped[i]);
                Console.Out.WriteLine("dropped: " + dropped[i]);
            }
        }

        private static string FormatState(RebindState state) => state switch
        {
            RebindState.Completed => "completed",
            RebindState.Refused => "refused",
            RebindState.Cancelled => "cancelled",
            RebindState.TimedOut => "timed-out",
            _ => "waiting",
        };

        private static string FormatReason(RebindReason reason) => reason switch
        {
            RebindReason.None => "none",
            RebindReason.Conflict => "conflict",
            RebindReason.SwapIncompatible => "swap-incompatible",
            RebindReason.CancelControl => "cancel-control",
            RebindReason.CancelCall => "cancel-call",
            RebindReason.FocusLost => "focus-lost",
            RebindReason.MapDisposed => "map-disposed",
            RebindReason.Superseded => "superseded",
            _ => "none",
        };

        private static string FormatPart(BindingPart part) => part switch
        {
            BindingPart.Negative => "negative",
            BindingPart.Positive => "positive",
            _ => "whole",
        };

        private static void PrintSetResult(RebindResult result, BindingPart part, List<InputActionMap> maps, string[] dropped, bool json, bool includeDocument)
        {
            if (json)
            {
                using var stream = new MemoryStream();
                using (var w = new Utf8JsonWriter(stream, new JsonWriterOptions { Indented = true }))
                {
                    w.WriteStartObject();
                    w.WriteString("state", FormatState(result.State));
                    w.WriteString("reason", FormatReason(result.Reason));
                    w.WriteString("map", result.Action.Map.Name);
                    w.WriteString("action", result.Action.Name);
                    w.WriteNumber("index", result.Binding);
                    w.WriteString("part", FormatPart(part));
                    w.WriteString("path", result.Path);
                    w.WriteString("previous_path", result.PreviousPath);
                    w.WriteStartArray("conflicts");
                    for (int i = 0; i < result.Conflicts.Count; ++i)
                    {
                        RebindConflict c = result.Conflicts[i];
                        w.WriteStartObject();
                        w.WriteString("map", c.Action.Map.Name);
                        w.WriteString("action", c.Action.Name);
                        w.WriteNumber("index", c.Binding);
                        w.WriteString("part", FormatPart(c.Part));
                        w.WriteEndObject();
                    }
                    w.WriteEndArray();
                    w.WriteStartArray("dropped");
                    for (int i = 0; i < dropped.Length; ++i) w.WriteStringValue(dropped[i]);
                    w.WriteEndArray();
                    if (includeDocument)
                    {
                        w.WritePropertyName("document");
                        InputOverrides.WriteDocument(w, maps);
                    }
                    w.WriteEndObject();
                }
                Console.Out.WriteLine(Encoding.UTF8.GetString(stream.ToArray()));
                return;
            }
            string status = result.Reason == RebindReason.None ? FormatState(result.State) : FormatState(result.State) + ", " + FormatReason(result.Reason);
            Console.Out.WriteLine($"{result.Action.Map.Name}/{result.Action.Name}[{result.Binding}]: {result.PreviousPath} -> {result.Path} ({status})");
            for (int i = 0; i < result.Conflicts.Count; ++i)
            {
                RebindConflict c = result.Conflicts[i];
                Console.Out.WriteLine($"conflict: {c.Action.Map.Name}/{c.Action.Name}[{c.Binding}] ({FormatPart(c.Part)})");
            }
            for (int i = 0; i < dropped.Length; ++i) Console.Out.WriteLine("dropped: " + dropped[i]);
        }
    }
}
