using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Jage.Input;
using Jage.Native;

namespace Jage.Framework;

public enum Apply { Live, OnConfirm, AtRestart }
public enum UiProfile { Desktop, Handheld, Phone, Console }

public sealed record Visible(string[]? Profiles = null, string[]? Platforms = null, string[]? Capabilities = null)
{
    public static Visible On(params UiProfile[] profiles) =>
        new(Array.ConvertAll(profiles, p => p.ToString().ToLowerInvariant()));
}

public sealed class SettingGroup
{
    internal SettingGroup(string name) { Name = name; }
    public string Name { get; }
    public event Action<string>? Changed;
    internal void Notify(string key) => Changed?.Invoke(key);
    public void Reset() => Settings.ResetGroup(Name);
}

internal interface ISetting
{
    bool Valid { get; }
    void Receive(JsonElement row, uint kind);
    void Release();
}

/// <summary>A cached typed value. Reading the handle does not allocate or call the engine.</summary>
public abstract class Setting<T> : ISetting
{
    private readonly string _type;
    private readonly Func<JsonElement, T> _read;
    private readonly Func<T, string> _write;
    private readonly Action<T>? _apply;
    private readonly Func<string?, bool>? _accepts;
    private T _value = default!;

    internal Setting(string key, string type, Func<JsonElement, T> read, Func<T, string> write, Action<T>? apply,
        Func<string?, bool>? accepts = null)
    {
        Key = key;
        _type = type;
        _read = read;
        _write = write;
        _apply = apply;
        _accepts = accepts;
    }

    public string Key { get; }
    public string Group { get; private set; } = "";
    public bool Valid { get; private set; }
    public bool Visible { get; private set; }
    public T Default { get; private set; } = default!;
    public T Value { get => _value; set => Set(value); }
    public event Action<T>? Changed;
    public bool Set(T value) => Valid && Settings.Set(Key, _write(value));
    public void Reset() { if (Valid) Settings.Reset(Key); }

    private protected virtual void Describe(JsonElement row) { }
    private protected virtual void Commit(T value) { }

    void ISetting.Release() { Valid = false; Changed = null; }
    void ISetting.Receive(JsonElement row, uint kind)
    {
        if (!row.GetProperty("type").ValueEquals(_type)) return;
        if (kind == 0)
        {
            if (_accepts != null)
                foreach (var choice in row.GetProperty("choices").EnumerateArray())
                    if (!_accepts(choice.GetProperty("value").GetString())) return;
            Group = row.GetProperty("group").GetString()!;
            Visible = row.GetProperty("visible").GetBoolean();
            Default = _read(row.GetProperty("default"));
            Describe(row);
            Valid = true;
        }
        _value = _read(row.GetProperty("value"));
        if (kind == 1) { Changed?.Invoke(_value); return; }
        Commit(_value);
        if (Visible) _apply?.Invoke(_value);
    }
}

public sealed class BoolSetting : Setting<bool>
{
    internal BoolSetting(string key, Action<bool>? onApply)
        : base(key, "bool", v => v.GetBoolean(), v => v ? "true" : "false", onApply) { }
}

public sealed class RangeSetting : Setting<double>
{
    internal RangeSetting(string key, Action<double>? onApply)
        : base(key, "range", v => v.GetDouble(), v => v.ToString("R", CultureInfo.InvariantCulture), onApply) { }
}

public sealed class ChoiceSetting<T> : Setting<T>
{
    internal ChoiceSetting(string key, Func<JsonElement, T> read, Action<T>? onApply, Func<string?, bool>? accepts = null)
        : base(key, "choice", read, v => v?.ToString() ?? "", onApply, accepts) { }
}

/// <summary>One line of text the player types, such as a name.</summary>
public sealed class TextSetting : Setting<string>
{
    internal TextSetting(string key, Action<string>? onApply)
        : base(key, "text", v => v.GetString()!, v => v ?? "", onApply) { }
}

public sealed class BindingSetting : Setting<string>
{
    internal BindingSetting(string key, Action<string>? onApply)
        : base(key, "binding", v => v.GetString()!, v => v, onApply) { }

    /// <summary>The action map, the action, the binding's index and the device the row declares.</summary>
    public string MapName { get; private set; } = "";
    public string ActionName { get; private set; } = "";
    public string Device { get; private set; } = "";
    public int Slot { get; private set; }

    internal string Mode { get; private set; } = "live";
    internal string? Applied { get; set; }  // the last value that was applied, null since the settings screen opened

    private string _kept = "";     // the value in force
    private InputAction? _action;  // the action that has it

    private protected override void Commit(string value)
    {
        Applied = _kept = value;
        if (!BindingRows.Shows(Key)) Follow(anew: false, committed: true);
        else if (Mode == "confirm") BindingRows.Write();
    }

    // an action seen for the first time keeps its own control unless the player chose another
    internal void Follow(bool anew, bool committed = false)
    {
        if (!Valid || !Visible || BindingRows.Shows(Key) || BindingRows.ActionOf(this) is not InputAction action) return;
        bool first = anew || !ReferenceEquals(action, _action);
        _action = action;
        if (first ? _kept == Default : !committed) return;
        if (action.Bindings[Slot].Path == _kept || !InputControls.Known(_kept)) return;
        action.SetBinding(Slot, _kept);
        if (!first) BindingRows.Write();
    }

    private protected override void Describe(JsonElement row)
    {
        MapName = row.GetProperty("map").GetString() ?? "";
        ActionName = row.GetProperty("action").GetString() ?? "";
        Device = row.GetProperty("device").GetString() ?? "";
        Slot = row.GetProperty("slot").GetInt32();
        Mode = row.GetProperty("apply").GetString() ?? "live";
    }
}

public static unsafe partial class Settings
{
    private enum Op : uint { Attach, Register, Inspect, Set, Reset, Apply, Revert, Pending, Save, Detach, KeepDisplay, DisplaySeconds, Bindings }
    private static readonly Dictionary<string, ISetting> Handles = new(StringComparer.Ordinal);
    private static readonly Dictionary<string, SettingGroup> Groups = new(StringComparer.Ordinal);
    private static readonly List<BindingSetting> Bindings = new();
    private static int _maps;  // the generation of the action maps the binding rows were put on
    private static Unit? _owner;
    private static bool _attached;

    public static string LastError { get; private set; } = "";
    private static Action<string>? _changed;
    public static event Action<string>? Changed
    {
        add { Attach(); _changed += value; }
        remove { _changed -= value; }
    }

    public static SettingGroup Group(string group)
    {
        Attach();
        if (!Groups.TryGetValue(group, out var value)) Groups[group] = value = new(group);
        return value;
    }
    public static int DisplaySeconds => Attach() ? Engine.Api->setting_command((uint)Op.DisplaySeconds, null, 0, null, 0, null) : 0;
    public static bool KeepDisplay() => Call(Op.KeepDisplay);
    public static bool HasPending => Call(Op.Pending);
    /// <summary>Open the generated screen on the named tab, or the first visible tab.</summary>
    public static bool Open(string group = "") => Menus.OpenSettings(group);

    public static bool Apply() => Call(Op.Apply);
    public static void Revert() => Call(Op.Revert);
    public static bool Save() => Call(Op.Save);
    public static void ResetGroup(string group) { if (group.Length != 0) Call(Op.Reset, group); }
    public static void ResetAll() => Call(Op.Reset);
    internal static void Reset(string key) => Call(Op.Reset, key);
    internal static bool Set(string key, string text) => Call(Op.Set, key, text);

    private static bool Attach()
    {
        if (!_attached && Engine.Attached)
        {
            _attached = Engine.Api->setting_command((uint)Op.Attach, null, 0, null, 0, &Receive) != 0;
            if (_attached) Services.FrameEnded += FrameEnded;
        }
        if (!_attached) { LastError = "Framework settings unavailable"; return false; }
        if (_owner == null && Unit.Creating is Unit owner)
        {
            _owner = owner;
            owner.Releasing += Release;
        }
        return true;
    }

    private static bool Call(Op op, string? key = null, string? text = null)
    {
        LastError = "";
        if (!Attach()) return false;
        using var id = new Utf8(key, stackalloc byte[128]);
        using var data = new Utf8(text, stackalloc byte[512]);
        return Engine.Api->setting_command((uint)op, id.Ptr, id.Length, data.Ptr, data.Length, null) != 0;
    }

    // the start of a game: a binding row the settings file declares reaches its action without a line of C#
    internal static void StartBindings()
    {
        string error = LastError;
        if (Attach()) Call(Op.Bindings);
        LastError = error;
        FollowBindings();
    }

    private static void FrameEnded(float seconds)
    {
        if (_maps != InputActionMap.Generation) FollowBindings();
        BindingRows.WriteNow();
    }

    internal static void FollowBindings(bool anew = false)
    {
        _maps = InputActionMap.Generation;
        for (int i = 0; i < Bindings.Count; ++i) Bindings[i].Follow(anew);
    }

    private static void Release()
    {
        Services.FrameEnded -= FrameEnded;
        if (_attached) Call(Op.Detach);
        foreach (var handle in Handles.Values) handle.Release();
        Handles.Clear();
        Groups.Clear();
        Bindings.Clear();
        _changed = null;
        _owner = null;
        _attached = false;
    }

    [UnmanagedCallersOnly]
    private static void Receive(uint kind, byte* bytes, uint length)
    {
        string json = Encoding.UTF8.GetString(bytes, (int)length);
        if (kind == 3) { LastError = json; return; }
        using var doc = JsonDocument.Parse(json);
        var row = doc.RootElement;
        string key = row.GetProperty("key").GetString()!;
        using var scope = new RunsAs(_owner);
        bool known = Handles.TryGetValue(key, out var handle);
        if (kind == 4)
        {
            if (known) return;
            Handles[key] = handle = new BindingSetting(key, null);
            kind = 0;
        }
        handle?.Receive(row, kind);
        if (kind == 0 && handle is BindingSetting { Valid: true } binding && !Bindings.Contains(binding)) Bindings.Add(binding);
        if (kind != 1) return;
        if (Groups.TryGetValue(row.GetProperty("group").GetString()!, out var group)) group.Notify(key);
        _changed?.Invoke(key);
    }

    private static T Bind<T>(string key, T handle, string? declaration = null) where T : class, ISetting
    {
        if (Handles.TryGetValue(key, out var existing))
        {
            if (declaration == null && existing is T found) return found;
            LastError = "Duplicate or incompatible setting " + key;
            return handle;
        }
        Handles.Add(key, handle);
        if (!Call(declaration == null ? Op.Inspect : Op.Register, key, declaration) || !handle.Valid)
        {
            Handles.Remove(key);
            if (LastError.Length == 0) LastError = "Incompatible setting " + key;
        }
        return handle;
    }

    private static string Declare(string key, string type, string group, Apply apply, Visible? visible, bool affectsSimulation,
        string? label, string? hint, int order, Action<Utf8JsonWriter> fields)
    {
        using var buffer = new MemoryStream();
        using (var json = new Utf8JsonWriter(buffer))
        {
            json.WriteStartObject();
            json.WriteString("format", "jage-settings");
            json.WriteNumber("version", 1);
            json.WriteStartArray("settings");
            json.WriteStartObject();
            json.WriteString("key", key);
            json.WriteString("type", type);
            json.WriteString("group", group);
            json.WriteString("label", label ?? key);
            json.WriteString("hint", hint ?? key + ".hint");
            json.WriteNumber("order", order);
            json.WriteBoolean("affects_simulation", affectsSimulation);
            json.WriteString("apply", apply switch
            {
                Framework.Apply.OnConfirm => "confirm", Framework.Apply.AtRestart => "restart", _ => "live"
            });
            void List(string name, string[]? entries)
            {
                if (entries == null) return;
                json.WriteStartArray(name);
                foreach (var item in entries) json.WriteStringValue(item);
                json.WriteEndArray();
            }
            List("profiles", visible?.Profiles);
            List("platforms", visible?.Platforms);
            List("capabilities", visible?.Capabilities);
            fields(json);
            json.WriteEndObject();
            json.WriteEndArray();
            json.WriteEndObject();
        }
        return Encoding.UTF8.GetString(buffer.ToArray());
    }

    public static BoolSetting Bool(string key) => Bind(key, new BoolSetting(key, null));
    public static RangeSetting Range(string key) => Bind(key, new RangeSetting(key, null));
    public static BindingSetting Binding(string key) => Bind(key, new BindingSetting(key, null));
    public static TextSetting Text(string key) => Bind(key, new TextSetting(key, null));
    public static ChoiceSetting<string> Choice(string key) => Bind(key, new ChoiceSetting<string>(key, v => v.GetString()!, null));
    public static ChoiceSetting<T> Choice<T>(string key) where T : struct, Enum =>
        Bind(key, new ChoiceSetting<T>(key, ReadEnum<T>, null, EnumChoice<T>));

    public static BoolSetting Bool(string key, bool initial, string group = "game", Apply apply = Framework.Apply.Live,
        Visible? visible = null, bool affectsSimulation = false, Action<bool>? onApply = null,
        string? label = null, string? hint = null, int order = 0) =>
        Bind(key, new BoolSetting(key, onApply), Declare(key, "bool", group, apply, visible, affectsSimulation, label, hint, order,
            w => w.WriteBoolean("default", initial)));

    public static RangeSetting Range(string key, double initial, double min, double max, double step, string unit = "",
        string group = "game", Apply apply = Framework.Apply.Live, Visible? visible = null, bool affectsSimulation = false,
        Action<double>? onApply = null, string? label = null, string? hint = null, int order = 0)
    {
        var handle = new RangeSetting(key, onApply);
        if (!double.IsFinite(initial) || !double.IsFinite(min) || !double.IsFinite(max) || !double.IsFinite(step))
        { LastError = "Expected finite range values"; return handle; }
        return Bind(key, handle, Declare(key, "range", group, apply, visible, affectsSimulation, label, hint, order, w =>
        {
            w.WriteNumber("default", initial);
            w.WriteNumber("min", min);
            w.WriteNumber("max", max);
            w.WriteNumber("step", step);
            w.WriteString("unit", unit);
        }));
    }

    /// <summary>A row with a text field. maxLength is the most characters the field takes, 0 for no limit.</summary>
    public static TextSetting Text(string key, string initial, int maxLength = 0, string group = "game", Apply apply = Framework.Apply.Live,
        Visible? visible = null, bool affectsSimulation = false, Action<string>? onApply = null,
        string? label = null, string? hint = null, int order = 0) =>
        Bind(key, new TextSetting(key, onApply), Declare(key, "text", group, apply, visible, affectsSimulation, label, hint, order, w =>
        {
            w.WriteString("default", initial);
            w.WriteNumber("max_length", maxLength);
        }));

    private static void Choices(Utf8JsonWriter w, string key, string initial, string[] values)
    {
        w.WriteString("default", initial);
        w.WriteStartArray("choices");
        foreach (var value in values)
        {
            w.WriteStartObject();
            w.WriteString("value", value);
            w.WriteString("term", key + "." + value);
            w.WriteEndObject();
        }
        w.WriteEndArray();
    }

    private static bool EnumChoice<T>(string? text) where T : struct, Enum =>
        Enum.TryParse<T>(text, out var value) && value.ToString() == text && Enum.IsDefined(value);

    private static T ReadEnum<T>(JsonElement element) where T : struct, Enum =>
        Enum.TryParse<T>(element.GetString(), out var value) ? value : default;

    public static ChoiceSetting<T> Choice<T>(string key, T initial, string group = "game", Apply apply = Framework.Apply.Live,
        Visible? visible = null, bool affectsSimulation = false, Action<T>? onApply = null,
        string? label = null, string? hint = null, int order = 0) where T : struct, Enum =>
        Bind(key, new ChoiceSetting<T>(key, ReadEnum<T>, onApply), Declare(key, "choice", group, apply, visible,
            affectsSimulation, label, hint, order, w => Choices(w, key, initial.ToString(), Enum.GetNames<T>())));

    public static ChoiceSetting<string> Choice(string key, string initial, string[] values, string group = "game",
        Apply apply = Framework.Apply.Live, Visible? visible = null, bool affectsSimulation = false, Action<string>? onApply = null,
        string? label = null, string? hint = null, int order = 0) =>
        Bind(key, new ChoiceSetting<string>(key, v => v.GetString()!, onApply), Declare(key, "choice", group, apply, visible,
            affectsSimulation, label, hint, order, w => Choices(w, key, initial, values)));

    public static BindingSetting Binding(string key, string map, string action, int slot, string device, string initial,
        string group = "controls", Apply apply = Framework.Apply.Live, Visible? visible = null, bool affectsSimulation = false,
        Action<string>? onApply = null, string? label = null, string? hint = null, int order = 0) =>
        Bind(key, new BindingSetting(key, onApply), Declare(key, "binding", group, apply, visible, affectsSimulation, label, hint, order, w =>
        {
            w.WriteString("default", initial);
            w.WriteString("map", map);
            w.WriteString("action", action);
            w.WriteString("device", device);
            w.WriteNumber("slot", slot);
        }));
}
