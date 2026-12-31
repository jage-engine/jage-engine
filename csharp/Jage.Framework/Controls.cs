using System;
using System.Collections.Generic;
using System.IO;
using Jage.Input;
using Jage.UI;
using Display = Jage.UI.Display;

namespace Jage.Framework;

public static unsafe partial class Menus
{
    private static string? _bindingsPath;
    private static string _bindingsText = "";  // the file as it was read or written last

    /// <summary>Call once after creating the project's action maps to restore the player's overrides before gameplay.</summary>
    public static bool LoadBindings(string? file = null)
    {
        Attach();
        file ??= Path.Combine(Application.PersistentDataPath, "controls.json");
        try
        {
            string path = Path.GetFullPath(file);
            string text = "";
            if (File.Exists(path))
            {
                text = File.ReadAllText(path);
                if (!InputOverrides.ApplyKnown(InputActionMap.RegisteredMaps, text, out var dropped, out var error))
                {
                    Log.Warning("framework", error);
                    return false;
                }
                if (dropped.Length > 0) Log.Warning("framework", dropped);
            }
            _bindingsPath = path;
            _bindingsText = text;
            Settings.FollowBindings(anew: true);
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException)
        {
            Log.Warning("framework", $"Cannot read bindings: {ex.Message}");
            return false;
        }
    }

    private static string? Term(string key) => LocalizationManager.Current.TryLocalize(key, out var text) && text.Length > 0 ? text : null;

    /// <summary>A map's name for the player: the game's term input.&lt;map&gt;, else the map's own name.</summary>
    public static string MapName(InputActionMap map) => Term("input." + map.Name) ?? map.Name;

    /// <summary>An action's name for the player: the game's term input.&lt;map&gt;.&lt;action&gt;, else the action's own name.</summary>
    public static string ActionName(InputAction action) => Term($"input.{action.Map.Name}.{action.Name}") ?? action.Name;

    /// <summary>One side of an axis for the player: the game's term input.&lt;map&gt;.&lt;action&gt;.negative or .positive, else the action's name with - or +.</summary>
    public static string ActionName(InputAction action, BindingPart part)
    {
        if (part != BindingPart.Negative && part != BindingPart.Positive) return ActionName(action);
        bool negative = part == BindingPart.Negative;
        return Term($"input.{action.Map.Name}.{action.Name}.{(negative ? "negative" : "positive")}") ?? ActionName(action) + (negative ? " -" : " +");
    }

    /// <summary>A scope's name for the player: the game's term input.&lt;map&gt;.scope.&lt;scope&gt;, null without one.</summary>
    public static string? ScopeName(InputActionMap map, string scope) => Term($"input.{map.Name}.scope.{scope}");

    /// <summary>Show the controls of all registered maps, including maps held by the menu stack.</summary>
    public static bool OpenControls() => (_bindingsPath != null || LoadBindings()) && Push<ControlsPage>();

    // a control from a settings row reaches the file only when the game loaded one
    internal static bool BindingsLoaded => _bindingsPath != null;

    /// <summary>Return the glyph of one binding or one side of an axis for the chosen device.</summary>
    public static InputGlyph BindingGlyph(InputBinding binding, InputDeviceClass deviceClass, BindingPart part = BindingPart.Whole)
    {
        var key = part switch
        {
            BindingPart.Negative => binding.NegativeKey,
            BindingPart.Positive => binding.PositiveKey,
            _ => binding.PathKey
        };
        return new InputGlyph(GlyphMap.IdOf(key), deviceClass);
    }

    /// <summary>Return the display name of a control path as shown on the controls page.</summary>
    public static string ControlName(string path) => InputControls.Display(path);

    /// <summary>Save the registered maps' overrides to the loaded profile, returning false without a profile or on a write failure.</summary>
    public static bool SaveBindings()
    {
        if (_bindingsPath is not string path) return false;
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            string text = InputOverrides.ToJson(InputActionMap.RegisteredMaps, _bindingsText);
            File.WriteAllText(path + ".tmp", text);
            File.Move(path + ".tmp", path, overwrite: true);
            _bindingsText = text;
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException)
        {
            Log.Warning("framework", $"Cannot save bindings: {ex.Message}");
            return false;
        }
    }
}

/// <summary>The framework's controls screen. Open with Menus.OpenControls.</summary>
[ScreenAttribute("jage.controls", "jage/controls.xml")]
public sealed class ControlsPage : Screen
{
    private sealed record Cell(InputAction Action, int Index, BindingPart Part, bool Pad, Button Button, InputGlyphImage Image);
    private readonly List<Cell> _cells = new();
    private readonly List<(InputAction Action, int Index, Label Summary)> _summaries = new();
    private readonly List<(TextElement Element, Func<string> Text)> _texts = new();
    private Func<string>? _statusText;
    private Element _rows = null!, _conflict = null!, _stop = null!;
    private Label _status = null!;
    private Cell? _selected;
    private RebindOperation? _listen;
    private string? _candidate;
    private InputDeviceClass _padClass = InputDeviceClass.GamepadLetters;

    protected override void OnCreate()
    {
        _rows = Root.Find("jage-actions")!;
        _status = Find<Label>("jage-status")!;
        _conflict = Root.Find("jage-conflict")!;
        _stop = Root.Find("jage-stop")!;
        _stop.OnClick(_ => _listen?.Cancel());
        Button("jage-cancel").Clicked += () => Finish("unchanged");
        Button("jage-swap").Clicked += () => Resolve(RebindConflicts.Swap);
        Button("jage-replace").Clicked += () => Resolve(RebindConflicts.Unbind);
        Button("jage-defaults").Clicked += () =>
        {
            foreach (var map in InputActionMap.RegisteredMaps) map.ResetBindings();
            Save();
        };
        foreach (var map in InputActionMap.RegisteredMaps)
        {
            if (map.Actions.Count == 0) continue;
            var heading = new Label();
            Bind(heading, () => Menus.MapName(map));
            heading.AddClass("jage-map");
            _rows.Add(heading);
            foreach (var action in map.Actions) AddAction(action);
        }
        InputDevices.ActiveClassChanged += DeviceChanged;
        InputDevices.KeyboardLayoutChanged += Refresh;
        LocalizationManager.Current.LanguageChanged += LanguageChanged;
        DeviceChanged(InputDeviceClass.None, InputDevices.ActiveClass);
        if (_cells.Count == 0) Status(() => T("empty"));
    }

    private static string T(string key) => LocalizationManager.Current.Localize("jage.controls." + key);

    private void Bind(TextElement element, Func<string> text)
    {
        _texts.Add((element, text));
        element.Text = text();
    }

    private void Status(Func<string> text)
    {
        _statusText = text;
        _status.SetAttribute("loc", "");
        _status.Text = text();
    }

    private void LanguageChanged(Language language) => Refresh();

    private static string Named(InputAction action)
    {
        string name = Menus.ActionName(action);
        var scopes = new List<string>();
        foreach (string scope in action.Scopes)
            if (Menus.ScopeName(action.Map, scope) is string known) scopes.Add(known);
        return scopes.Count == 0 ? name : $"{name} ({string.Join(", ", scopes)})";
    }

    protected override void OnEnter(object? args)
    {
        if (_cells.Count > 0) _cells[0].Button.Focus();
    }

    private void DeviceChanged(InputDeviceClass previous, InputDeviceClass current)
    {
        if (InputDevices.KindOf(current) == InputDevice.Gamepad) _padClass = current;
        Refresh();
    }

    private static string PathOf(InputBinding binding, BindingPart part) => part switch
    {
        BindingPart.Negative => binding.Negative,
        BindingPart.Positive => binding.Positive,
        _ => binding.Path
    };

    private void Refresh()
    {
        foreach (var (element, text) in _texts) element.Text = text();
        if (_statusText != null) _status.Text = _statusText();
        foreach (var (action, index, summary) in _summaries)
            summary.Text = action.Bindings[index].DisplayName;
        foreach (var cell in _cells)
        {
            var b = cell.Action.Bindings[cell.Index];
            var glyph = Menus.BindingGlyph(b, cell.Pad ? _padClass : InputDeviceClass.KeyboardMouse, cell.Part);
            string path = PathOf(b, cell.Part);
            cell.Image.Glyph = glyph;
            cell.Image.Style.Display = glyph.IsEmpty ? Display.None : Display.Flex;
            cell.Button.Text = !glyph.IsEmpty ? "" : path.Length > 0 ? Menus.ControlName(path) : T("unbound");
            cell.Button.Tooltip = path.Length > 0 ? Menus.ControlName(path) : "";
        }
    }

    private void AddAction(InputAction action)
    {
        int keyboard = -1, pad = -1;
        for (int i = 0; i < action.Bindings.Count; ++i)
        {
            var device = action.Bindings[i].Device;
            if (device == InputDevice.None && i < action.DefaultBindings.Count) device = action.DefaultBindings[i].Device;
            if (device == InputDevice.Gamepad) { if (pad < 0) pad = i; }
            else if (keyboard < 0) keyboard = i;
        }
        bool Composite(int index) => index >= 0 && action.Bindings[index].IsComposite;
        string id = ActionId(action);
        void Row(BindingPart part)
        {
            bool whole = part == BindingPart.Whole;
            var row = new Element { Name = whole ? id : $"{id}-{part}" };
            row.AddClass("jage-row");
            _rows.Add(row);
            var label = new Label();
            Bind(label, () => whole ? Named(action) : Menus.ActionName(action, part));
            label.AddClass("jage-action");
            row.Add(label);
            Slot(keyboard, false);
            Slot(pad, true);
            Element reset = whole ? new Button(() => { action.ResetBindings(); Save(); }) { Name = id + "-reset" } : new Element();
            if (reset is Button resetButton) Bind(resetButton, () => T("reset"));
            reset.AddClass("jage-reset");
            row.Add(reset);

            void Slot(int index, bool gamepad)
            {
                if (index < 0 || Composite(index) == whole)
                {
                    var summary = new Label(index >= 0 && whole ? action.Bindings[index].DisplayName : "");
                    if (index >= 0 && whole) _summaries.Add((action, index, summary));
                    else if (whole) Bind(summary, () => T("unbound"));
                    summary.AddClass("jage-slot");
                    if (index >= 0 && whole) summary.AddClass("jage-key");
                    row.Add(summary);
                    return;
                }
                var button = new Button { Name = row.Name + (gamepad ? "-pad" : "-keys") };
                button.AddClass("jage-slot");
                button.AddClass("jage-key");
                var image = new InputGlyphImage();
                button.Add(image);
                var cell = new Cell(action, index, part, gamepad, button, image);
                button.Clicked += () => Listen(cell);
                _cells.Add(cell);
                row.Add(button);
            }
        }
        Row(BindingPart.Whole);
        if (Composite(keyboard) || Composite(pad)) { Row(BindingPart.Negative); Row(BindingPart.Positive); }
    }

    private void SetMode(bool listening, bool conflict)
    {
        _rows.SetEnabled(!listening && !conflict);
        Button("jage-defaults").SetEnabled(!listening && !conflict);
        _stop.Style.Display = listening ? Display.Flex : Display.None;
        Root.Find("jage-hints")!.Style.Display = listening ? Display.None : Display.Flex;
        _conflict.Style.Display = conflict ? Display.Flex : Display.None;
    }

    private void Listen(Cell cell)
    {
        if (_selected != null || RebindOperation.Active != null) return;
        var options = new RebindOptions
        {
            Devices = cell.Pad ? InputDeviceKinds.Gamepad : InputDeviceKinds.Keyboard | InputDeviceKinds.Mouse,
            Part = cell.Part, TimeoutSeconds = Accessibility.ListenSeconds, Conflicts = RebindConflicts.Refuse
        };
        foreach (var map in InputActionMap.RegisteredMaps)
            if (map != cell.Action.Map) options.ConflictMaps.Add(map);
        _selected = cell;
        _listen = cell.Action.StartRebind(cell.Index, options);
        _listen.Completed += Completed;
        _listen.Rejected += Rejected;
        bool pad = cell.Pad;
        Status(() => T(pad ? "listen.pad" : "listen.keys"));
        SetMode(true, false);
    }

    private void Rejected(string path, RebindRejection rejection)
    {
        if (rejection != RebindRejection.Excluded || _selected is not Cell cell) return;
        bool pad = cell.Pad;
        Status(() => T("reserved") + " " + T(pad ? "listen.pad" : "listen.keys"));
    }

    private static IReadOnlyList<InputActionMap> OtherMaps(Cell cell)
    {
        var maps = new List<InputActionMap>(InputActionMap.RegisteredMaps);
        maps.Remove(cell.Action.Map);
        return maps;
    }

    private void Completed(RebindResult result)
    {
        _listen = null;
        if (result.State == RebindState.Completed) { Save(); return; }
        if (result.Reason == RebindReason.Conflict && result.Conflicts.Count > 0)
        {
            var other = result.Conflicts[0];
            string candidate = PathOf(other.Action.Bindings[other.Binding], other.Part);
            _candidate = candidate;
            bool bound = _selected is Cell selected && PathOf(selected.Action.Bindings[selected.Index], selected.Part).Length > 0;
            bool canSwap = result.Conflicts.Count == 1 && bound && _selected is Cell target &&
                target.Action.CanSwap(target.Index, target.Part, candidate, OtherMaps(target));
            bool blocked = bound && !canSwap;
            Status(() => $"{T("used")} {Menus.MapName(other.Action.Map)} / {Menus.ActionName(other.Action, other.Part)}" + (blocked ? " " + T("no_swap") : ""));
            SetMode(false, true);
            Button("jage-swap").Style.Display = canSwap ? Display.Flex : Display.None;
            Button("jage-cancel").Focus();
            return;
        }
        Finish(result.State == RebindState.TimedOut ? "timeout" : "unchanged");
    }

    private void Resolve(RebindConflicts policy)
    {
        if (_selected is not Cell cell || _candidate == null) return;
        var maps = OtherMaps(cell);
        var result = cell.Part == BindingPart.Whole
            ? cell.Action.SetBinding(cell.Index, _candidate, policy, maps)
            : cell.Action.SetBindingPart(cell.Index, cell.Part, _candidate, policy, maps);
        if (result.State == RebindState.Completed) Save();
        else Finish("no_swap");
    }

    private void Save()
    {
        Refresh();
        Finish(Menus.SaveBindings() ? "saved" : "save_failed");
    }

    private void Finish(string term)
    {
        Status(() => T(term));
        _candidate = null;
        SetMode(false, false);
        _selected?.Button.Focus();
        _selected = null;
    }

    protected override BackAnswer OnBack()
    {
        if (_listen != null) { _listen.Cancel(); return BackAnswer.Handled; }
        if (_candidate == null) return BackAnswer.Default;
        Finish("unchanged");
        return BackAnswer.Handled;
    }

    protected override void OnCovered() => _listen?.Cancel();
    protected override void OnExit()
    {
        InputDevices.ActiveClassChanged -= DeviceChanged;
        InputDevices.KeyboardLayoutChanged -= Refresh;
        LocalizationManager.Current.LanguageChanged -= LanguageChanged;
        if (_listen == null) return;
        if (_listen.State == RebindState.Completed) Menus.SaveBindings();
        _listen.Completed -= Completed;
        _listen.Rejected -= Rejected;
        _listen.Cancel();
    }
}
