using System;
using System.Collections.Generic;
using System.Threading;
using System.Threading.Tasks;
using Jage.Input;
using Jage.UI;
using Display = Jage.UI.Display;

namespace Jage.Framework;

// The binding rows of the settings screen: each shows its control as the player knows it and listens for a new one like the controls page.
internal static class BindingRows
{
    private sealed class Row(BindingSetting setting, Button button, InputGlyphImage image, string held)
    {
        public readonly BindingSetting Setting = setting;
        public readonly Button Button = button;
        public readonly InputGlyphImage Image = image;
        public readonly string Held = held;  // the action's control when the screen came to the top
        public bool Touched;
    }

    private static readonly List<Row> Rows = new();
    private static Document? _document;
    private static Label? _hint;
    private static Row? _selected;
    private static RebindOperation? _listen;
    private static string _previous = "";
    private static bool _write;
    private static InputDeviceClass _padClass = InputDeviceClass.GamepadLetters;

    private static string T(string key) => LocalizationManager.Current.Localize("jage.controls." + key);

    internal static void Top(Document? document)
    {
        if (ReferenceEquals(document, _document)) return;
        // a dialog over the screen ends the listening and leaves the rows as they are
        if (_document != null && Menus.Top == "jage.dialog") { _listen?.Cancel(); return; }
        Leave();
        if (document == null || Menus.Top != "jage.settings") return;
        Collect(document.Root);
        if (Rows.Count == 0) return;
        _document = document;
        _hint = document.Root.Find<Label>("hint");
        InputDevices.ActiveClassChanged += DeviceChanged;
        InputDevices.KeyboardLayoutChanged += Present;
        Settings.Changed += SettingChanged;
        if (InputDevices.KindOf(InputDevices.ActiveClass) == InputDevice.Gamepad) _padClass = InputDevices.ActiveClass;
        // a change from an earlier visit that waits for the next start
        foreach (var row in Rows)
        {
            if (row.Setting.Mode != "restart" || row.Held.Length == 0 || row.Setting.Value == row.Held) continue;
            row.Touched = true;
            Follow(row, row.Setting.Value);
        }
        Present();
    }

    internal static void Leave()
    {
        if (_document == null) return;
        if (_listen != null)
        {
            _listen.Completed -= Completed;
            _listen.Rejected -= Rejected;
            _listen.Cancel();
            _listen = null;
        }
        InputDevices.ActiveClassChanged -= DeviceChanged;
        InputDevices.KeyboardLayoutChanged -= Present;
        Settings.Changed -= SettingChanged;
        // an edit that waits for a confirmation or a restart leaves the action as it was
        foreach (var row in Rows)
            if (row.Touched || ReferenceEquals(row, _selected)) Follow(row, row.Setting.Applied ?? row.Held);
        Rows.Clear();
        _document = null;
        _hint = null;
        _selected = null;
        Settings.FollowBindings();
    }

    // while the screen shows a row the row decides what its action has
    internal static bool Shows(string key) => RowOf(key) != null;

    // the rows that change in one frame reach the game's file of overrides with one write at its end
    internal static void Write() => _write = true;

    // the file gets what is in force or waits for the next start, no edit that waits for a confirmation
    internal static void WriteNow()
    {
        if (!_write) return;
        _write = false;
        if (!Menus.BindingsLoaded) return;
        foreach (var row in Rows)
            if (row.Touched && row.Setting.Mode == "confirm") Follow(row, row.Setting.Applied ?? row.Held);
        Menus.SaveBindings();
        foreach (var row in Rows)
            if (row.Touched && row.Setting.Mode == "confirm") Follow(row, row.Setting.Value);
    }

    private static void Collect(Element element)
    {
        if (element is Button button && button.HasClass("jage-settings__binding"))
        {
            var setting = Settings.Binding(button.Name);
            if (!setting.Valid) return;
            // a screen that comes back to the top keeps the picture and the handler of its first visit
            bool known = button.GetAttribute("data-jage-listens") == "true";
            var image = known ? button.Find<InputGlyphImage>() : null;
            if (image == null) button.Add(image = new InputGlyphImage());
            if (!known)
            {
                button.SetAttribute("data-jage-listens", "true");
                button.Clicked += () => Listen(setting.Key);
            }
            var action = ActionOf(setting);
            setting.Applied = null;
            Rows.Add(new Row(setting, button, image, action == null ? "" : action.Bindings[setting.Slot].Path));
            return;
        }
        int count = element.ChildCount;
        for (int i = 0; i < count; ++i) Collect(element[i]);
    }

    internal static InputAction? ActionOf(BindingSetting setting)
    {
        var map = InputActionMap.Find(setting.MapName);
        if (map == null || !map.TryGet(setting.ActionName, out var action) || action == null) return null;
        return setting.Slot < action.Bindings.Count && !action.Bindings[setting.Slot].IsComposite ? action : null;
    }

    private static InputDeviceKinds KindsOf(BindingSetting setting) => setting.Device switch
    {
        "Keyboard" => InputDeviceKinds.Keyboard,
        "Mouse" => InputDeviceKinds.Mouse,
        "Gamepad" => InputDeviceKinds.Gamepad,
        _ => InputDeviceKinds.None
    };

    private static void Follow(Row row, string path)
    {
        if (path.Length == 0 || ActionOf(row.Setting) is not InputAction action) return;
        if (action.Bindings[row.Setting.Slot].Path != path) action.SetBinding(row.Setting.Slot, path);
    }

    private static void DeviceChanged(InputDeviceClass previous, InputDeviceClass current)
    {
        if (InputDevices.KindOf(current) == InputDevice.Gamepad) _padClass = current;
        Present();
    }

    private static void SettingChanged(string key)
    {
        foreach (var row in Rows)
        {
            if (row.Setting.Key != key) continue;
            row.Touched = true;
            // while the screen is open the action has what its row shows, so the next conflict is found
            if (_listen == null) Follow(row, row.Setting.Value);
            if (row.Setting.Mode != "confirm") Write();
            Present();
            return;
        }
    }

    private static void Present()
    {
        foreach (var row in Rows)
        {
            string path = row.Setting.Value;
            bool pad = row.Setting.Device == "Gamepad";
            var glyph = path.Length > 0 && InputControls.Known(path)
                ? new InputGlyph(GlyphMap.IdOf(InputControls.ResolveKey(path)), pad ? _padClass : InputDeviceClass.KeyboardMouse)
                : default;
            row.Image.Glyph = glyph;
            row.Image.Style.Display = glyph.IsEmpty ? Display.None : Display.Flex;
            string name = path.Length > 0 ? InputControls.Display(path) : T("unbound");
            row.Button.Text = glyph.IsEmpty ? name : "";
            row.Button.Tooltip = name;
        }
    }

    // the screen keeps a message while it listens, afterwards until the player moves to another row
    private static void Status(string text, bool listening = false)
    {
        if (_hint == null) return;
        _hint.SetAttribute("data-jage-status", listening ? "listening" : "shown");
        _hint.SetAttribute("loc", "");
        _hint.Text = text;
    }

    private static string Prompt(BindingSetting setting) =>
        T(setting.Device switch { "Gamepad" => "listen.pad", "Mouse" => "listen.mouse", _ => "listen.key" });

    private static List<InputActionMap> OtherMaps(InputAction action)
    {
        var maps = new List<InputActionMap>(InputActionMap.RegisteredMaps);
        maps.Remove(action.Map);
        return maps;
    }

    private static Row? RowOf(string key)
    {
        foreach (var row in Rows)
            if (row.Setting.Key == key) return row;
        return null;
    }

    private static void Listen(string key)
    {
        if (_selected != null || RebindOperation.Active != null || RowOf(key) is not Row row) return;
        var kinds = KindsOf(row.Setting);
        if (kinds == InputDeviceKinds.None || ActionOf(row.Setting) is not InputAction action) { Status(T("no_action")); return; }
        var options = new RebindOptions { Devices = kinds, TimeoutSeconds = Accessibility.ListenSeconds, Conflicts = RebindConflicts.Refuse };
        foreach (var map in OtherMaps(action)) options.ConflictMaps.Add(map);
        _selected = row;
        _previous = action.Bindings[row.Setting.Slot].Path;
        _listen = action.StartRebind(row.Setting.Slot, options);
        _listen.Completed += Completed;
        _listen.Rejected += Rejected;
        Status(Prompt(row.Setting), listening: true);
    }

    private static void Rejected(string path, RebindRejection rejection)
    {
        if (rejection != RebindRejection.Excluded || _selected is not Row row) return;
        Status(T("reserved") + " " + Prompt(row.Setting), listening: true);
    }

    private static void End(string term)
    {
        Status(T(term));
        _selected = null;
        Present();
    }

    // the setting takes the control; one it refuses goes back out of the action
    private static bool Store(Row row, InputAction action, string path)
    {
        if (row.Setting.Set(path)) return true;
        action.SetBinding(row.Setting.Slot, _previous);
        return false;
    }

    private static void Completed(RebindResult result)
    {
        _listen = null;
        if (_selected is not Row row) return;
        if (result.State == RebindState.Completed)
        {
            End(Store(row, result.Action, result.Path) ? "saved" : "no_action");
            return;
        }
        if (result.Reason != RebindReason.Conflict || result.Conflicts.Count == 0)
        {
            End(result.State == RebindState.TimedOut ? "timeout" : "unchanged");
            return;
        }
        var other = result.Conflicts[0];
        var held = other.Action.Bindings[other.Binding];
        string candidate = other.Part == BindingPart.Negative ? held.Negative : other.Part == BindingPart.Positive ? held.Positive : held.Path;
        var action = result.Action;
        var maps = OtherMaps(action);
        bool rows = false;
        foreach (var conflict in result.Conflicts) rows = rows || RowOf(conflict) != null;
        var partner = RowOf(other);
        // an edit that waits can be taken back, so it changes no action but those whose rows wait with it
        bool alone = !rows && row.Setting.Mode == "live";
        bool swap = result.Conflicts.Count == 1 && _previous.Length > 0 &&
            (partner != null ? partner.Setting.Mode == row.Setting.Mode : alone) &&
            action.CanSwap(row.Setting.Slot, BindingPart.Whole, candidate, maps);
        var answers = new List<string> { "jage.cancel" };
        if (swap) answers.Add("jage.controls.swap");
        if (alone) answers.Add("jage.controls.replace");
        string title = $"{T("used")} {Menus.MapName(other.Action.Map)} / {Menus.ActionName(other.Action, other.Part)}";
        _ = Menus.Ask(title, answers.ToArray(), cancel: 0).ContinueWith(asked =>
        {
            string answer = asked.IsCompletedSuccessfully && asked.Result > 0 && asked.Result < answers.Count ? answers[asked.Result] : "";
            Resolve(row, action, candidate, partner, maps, answer);
        }, CancellationToken.None, TaskContinuationOptions.ExecuteSynchronously, TaskScheduler.Default);
    }

    private static Row? RowOf(RebindConflict conflict)
    {
        foreach (var row in Rows)
            if (conflict.Part == BindingPart.Whole && row.Setting.Slot == conflict.Binding && ReferenceEquals(ActionOf(row.Setting), conflict.Action)) return row;
        return null;
    }

    private static void Resolve(Row row, InputAction action, string candidate, Row? partner, List<InputActionMap> maps, string answer)
    {
        if (!ReferenceEquals(_selected, row) || _document == null) return;
        if (answer.Length == 0) { End("unchanged"); return; }
        bool swap = answer == "jage.controls.swap";
        string previous = _previous;
        var result = action.SetBinding(row.Setting.Slot, candidate, swap ? RebindConflicts.Swap : RebindConflicts.Unbind, maps);
        if (result.State != RebindState.Completed) { End("no_swap"); return; }
        if (!row.Setting.Set(candidate))
        {
            action.SetBinding(row.Setting.Slot, previous, swap ? RebindConflicts.Swap : RebindConflicts.Report, maps);
            End("no_action");
            return;
        }
        if (swap && partner != null && !partner.Setting.Set(previous))
        {
            action.SetBinding(row.Setting.Slot, previous, RebindConflicts.Swap, maps);
            row.Setting.Set(previous);
            End("no_swap");
            return;
        }
        if (partner == null) Write();
        End("saved");
    }
}
