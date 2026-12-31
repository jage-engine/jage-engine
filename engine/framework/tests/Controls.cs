using System;
using System.Collections.Generic;
using System.IO;
using Jage;
using Jage.Framework;
using Jage.Input;
using Jage.UI;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame
{
    public void Setup(GameSetup game)
    {
        var args = Application.CommandLineArgs;
        for (int i = 0; i + 1 < args.Length; ++i)
        {
            if (args[i] == "--bindings") game.Add(new ControlsTrace(args[i + 1]));
            if (args[i] == "--rows") game.Add(new RowsTrace(args[i + 1]));
            if (args[i] == "--rows-again") game.Add(new RowsAgain(args[i + 1]));
            if (args[i] == "--mouse") game.Add(new MouseTrace(args[i + 1]));
        }
    }
}

internal sealed class ControlsTrace(string file) : ISystem
{
    private readonly InputActionMap _play = new("Play");
    private readonly InputActionMap _map = new("Map");
    private readonly string _file = file;
    private InputAction _jump = null!;
    private ControlsPage _page = null!;
    private InputPrompt _hint = null!;
    private int _frame;
    private bool _restart, _done;

    public void Declare(SystemBuilder b) => b.Name("controls-test").Group(SystemGroup.Presentation).Doc("Check player bindings");
    public void OnCreate(World world)
    {
        _jump = _play.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
        _play.Add("Move", InputActionKind.Axis).BindAxis("<Keyboard>/a", "<Keyboard>/d").Bind("<Gamepad>/leftStick/x");
        _map.Add("Marker", InputActionKind.Button).Bind("<Mouse>/leftButton");
        _map.Add("Ping", InputActionKind.Button);
        Menus.GameMaps.Add(_play);
        _play.Enable();
        _restart = File.Exists(_file);
        if (!Menus.LoadBindings(_file)) End("load");
    }

    private void Press(string name)
    {
        _page.Button(name).Focus();
        _page.Document.Key(Key.Enter);
        _page.Document.Update();
    }

    private void End(string result)
    {
        File.WriteAllText(_file + ".result", result);
        _done = true;
    }

    public void OnDestroy() { _play.Dispose(); _map.Dispose(); }

    public void OnUpdate(ref SystemContext ctx)
    {
        if (_done) return;
        ++_frame;
        if (_frame == 1)
        {
            if (!Menus.OpenControls() || Menus.Current is not ControlsPage page) { End("open"); return; }
            _page = page;
            page.Document.SetSize(960, 600);
            page.Document.Update();
            if (_play.Enabled || page.Find<Element>("jage-Map-Ping") == null || page.Find<Element>("jage-Map-Marker") == null ||
                page.Find<Element>("jage-Play-Move-Negative") == null || page.Find<Element>("jage-Play-Move-Positive") == null ||
                page.Find<Button>("jage-Play-Move-pad") == null || page.Find<Button>("jage-Play-Jump-keys") == null)
            { End("map rows"); return; }
            if (_restart)
            {
                if (_jump.Bindings[0].Path != "<Keyboard>/f" || _jump.Bindings[1].Path != "<Gamepad>/buttonWest") { End("restart"); return; }
                Press("jage-Play-Jump-reset");
                Menus.Clear();
                End(_jump.IsOverridden(0) ? "reset" : "ok");
                return;
            }
            var button = _jump.Bindings[1];
            if (Menus.BindingGlyph(button, InputDeviceClass.GamepadLetters).Name != "pad/south" ||
                Menus.ControlName(button.Path) != button.DisplayName || button.DisplayName.Length == 0 || !Menus.SaveBindings())
            { End("custom controls"); return; }
            _hint = page.AddHint(_jump, "Jump");
            if (_hint.GetAttribute("glyph-keyboard") != "key/space") { End("action hint"); return; }
            Press("jage-Play-Jump-pad");
        }
        if (_frame == 4 && (RebindOperation.Active is not { } op || !float.IsPositiveInfinity(op.Remaining)))
            End("device filter or timeout");
        if (_frame == 7)
        {
            if (RebindOperation.Active != null || Menus.Current != _page || _play.HasOverrides) { End("cancel"); return; }
            Press("jage-Play-Jump-keys");
        }
        if (_frame == 11)
        {
            if (_play.HasOverrides || _page.Document.Focused?.Name != "jage-cancel") { End("conflict"); return; }
            _page.Document.Update();
            var cancel = _page.Button("jage-cancel").WorldBound;
            var hints = _page.Root.Find("jage-hints")!.WorldBound;
            if (cancel.height < 40 || cancel.Max.y > hints.y) { End("covered cancel"); return; }
            Press("jage-cancel");
            Press("jage-Play-Jump-keys");
        }
        if (_frame == 15)
        {
            if (_jump.Bindings[0].Path != "<Keyboard>/f" || _hint.GetAttribute("glyph-keyboard") != "key/f")
            { End("rebind or hint refresh"); return; }
            Press("jage-Play-Jump-pad");
        }
        if (_frame == 19)
        {
            if (_jump.Bindings[1].Path != "<Gamepad>/buttonWest" || _hint.GetAttribute("glyph-gamepad") != "pad/west")
            { End("pad binding"); return; }
            Press("jage-Play-Jump-keys");
            if (RebindOperation.Active == null) { End("listen"); return; }
            Menus.Clear();
        }
        if (_frame == 21) End(RebindOperation.Active == null && _play.Enabled ? "ok" : "cleanup");
    }
}

internal static class Rows
{
    // declared as in the manual, without an apply function; the row of Roll stands in the settings file alone
    public static void Declare()
    {
        Settings.Binding("controls.jump", "Play", "Jump", 0, "Keyboard", "<Keyboard>/g");
        Settings.Binding("controls.dash", "Play", "Dash", 0, "Keyboard", "<Keyboard>/h");
        Settings.Binding("controls.crouch", "Play", "Crouch", 0, "Keyboard", "<Keyboard>/c", apply: Apply.OnConfirm);
        Settings.Binding("controls.fire", "Play", "Fire", 0, "Keyboard", "<Keyboard>/x", apply: Apply.AtRestart);
    }

    public static InputActionMap Play()
    {
        var map = new InputActionMap("Play");
        string[] keys = ["g", "h", "c", "x", "u", "r"];
        string[] names = ["Jump", "Dash", "Crouch", "Fire", "Use", "Roll"];
        for (int i = 0; i < names.Length; ++i) map.Add(names[i], InputActionKind.Button).Bind("<Keyboard>/" + keys[i]);
        return map;
    }

    public static string File(string trace) => trace + ".controls.json";

    // Find takes a selector, in which a dot starts a class: a row is looked up by its whole name
    public static Button? Named(Element e, string name)
    {
        if (e is Button button && e.Name == name) return button;
        foreach (var child in e.Children) if (Named(child, name) is { } found) return found;
        return null;
    }
}

// The next start: the actions have the controls of the rows, also when their map comes late or the game's file has an older one.
internal sealed class RowsAgain(string file) : ISystem
{
    private readonly string _file = file;
    private InputActionMap? _play;
    private int _frame;

    public void Declare(SystemBuilder b) => b.Name("rows-again").Group(SystemGroup.Presentation).Doc("Check the binding rows after a new start");
    public void OnCreate(World world) => Rows.Declare();
    public void OnDestroy() => _play?.Dispose();

    private string Have()
    {
        var have = new List<string>();
        foreach (var action in _play!.Actions) have.Add(action.Name + " " + action.Bindings[0].Path);
        return string.Join(", ", have);
    }

    public void OnUpdate(ref SystemContext ctx)
    {
        ++_frame;
        if (_frame == 3) _play = Rows.Play();
        if (_frame == 6) Tell();
    }

    private void Tell()
    {
        string late = Have();
        bool loaded = Menus.LoadBindings(Rows.File(_file));
        File.WriteAllText(_file, late + "\n" + (loaded ? Have() : "no file") + "\n");
    }
}

// Escape ends the listening of a row for a mouse button and leaves the screen open.
internal sealed class MouseTrace(string file) : ISystem
{
    private readonly InputActionMap _play = new("Play");
    private readonly string _file = file;
    private int _frame;

    public void Declare(SystemBuilder b) => b.Name("mouse-row").Group(SystemGroup.Presentation).Doc("Check a binding row for a mouse button");

    public void OnCreate(World world)
    {
        _play.Add("Aim", InputActionKind.Button).Bind("<Mouse>/rightButton");
        Settings.Binding("controls.aim", "Play", "Aim", 0, "Mouse", "<Mouse>/rightButton");
    }

    public void OnDestroy() => _play.Dispose();

    public void OnUpdate(ref SystemContext ctx)
    {
        ++_frame;
        if (_frame == 1 && Settings.Open(group: "controls"))
        {
            var doc = Menus.TopDocument!;
            Rows.Named(doc.Root, "controls.aim")!.Focus();
            doc.Key(Key.Enter);
            doc.Update();
            if (RebindOperation.Active != null) File.WriteAllText(_file, "listens");
        }
        if (_frame == 9 && File.Exists(_file)) Tell();
    }

    private void Tell()
    {
        string hint = Menus.TopDocument?.Root.Find<Label>("hint")?.Text ?? "";
        bool said = hint == LocalizationManager.Current.Localize("jage.controls.unchanged");
        File.WriteAllText(_file, RebindOperation.Active == null && Menus.Top == "jage.settings" && said ? "ok" : $"after Escape: {Menus.Top} {hint}");
    }
}

// The binding rows of the settings screen: live, confirmed and restart rows, swap, replace and the message line.
internal sealed class RowsTrace(string file) : ISystem
{
    private readonly InputActionMap _play = Rows.Play();
    private readonly string _file = file;
    private IEnumerator<int>? _steps;
    private int _wait;

    public void Declare(SystemBuilder b) => b.Name("rows-test").Group(SystemGroup.Presentation).Doc("Check the binding rows of the settings screen");

    public void OnCreate(World world)
    {
        Rows.Declare();
        if (!Menus.LoadBindings(Rows.File(_file))) End("load");
        Menus.GameMaps.Add(_play);
        _play.Enable();
        _steps = Walk();
    }

    public void OnDestroy() => _play.Dispose();

    public void OnUpdate(ref SystemContext ctx)
    {
        if (_steps == null || _wait-- > 0) return;
        if (_steps.MoveNext()) { _wait = _steps.Current; return; }
        _steps = null;
    }

    private string Has(string name) => _play[name].Bindings[0].Path;
    private static string Row(string name) => Settings.Binding("controls." + name).Value;
    private static string Hint => Menus.TopDocument!.Root.Find<Label>("hint")!.Text;
    private static string T(string key) => LocalizationManager.Current.Localize("jage.controls." + key);
    private void End(string result) => File.WriteAllText(_file, result);

    private static void Press(string name)
    {
        var doc = Menus.TopDocument!;
        Rows.Named(doc.Root, name)!.Focus();
        doc.Key(Key.Enter);
        doc.Update();
    }

    private static void Keys(params Key[] keys) => Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(keys));

    // presses the row and answers its listening with a key
    private static IEnumerable<int> Bind(string row, Key key)
    {
        Press("controls." + row);
        yield return 2;
        Keys(key);
        yield return 2;
        Keys();
        yield return 2;
    }

    private IEnumerator<int> Walk()
    {
        // two rows of one frame are one write at its end
        Settings.Binding("controls.jump").Set("<Keyboard>/p");
        Settings.Binding("controls.dash").Set("<Keyboard>/o");
        string before = File.ReadAllText(Rows.File(_file));
        yield return 1;
        string after = File.ReadAllText(Rows.File(_file));
        if (Has("Jump") != "<Keyboard>/p" || before.Contains("/p\"") || !after.Contains("/p\"") || !after.Contains("/o\"")) { End("one write: " + before + after); yield break; }
        Settings.ResetGroup("controls");
        yield return 1;
        if (Has("Jump") != "<Keyboard>/g" || File.ReadAllText(Rows.File(_file)).Contains("/p\"")) { End("reset: " + Has("Jump")); yield break; }

        if (!Settings.Open(group: "controls")) { End("open"); yield break; }
        yield return 1;
        var jump = Rows.Named(Menus.TopDocument!.Root, "controls.jump");
        if (jump == null || jump.Tooltip != "G" || jump.Find<InputGlyphImage>() == null) { End("row: " + jump?.Tooltip); yield break; }
        Press("controls.jump");
        if (RebindOperation.Active == null || Hint != T("listen.key")) { End("listen: " + Hint); yield break; }
        yield return 2;
        Keys(Key.J);
        yield return 2;
        Keys();
        yield return 2;
        if (Row("jump") != "<Keyboard>/j" || Has("Jump") != "<Keyboard>/j" || jump.Tooltip != "J") { End($"live: {Row("jump")} {Has("Jump")}"); yield break; }
        if (Hint != T("saved")) { End("message: " + Hint); yield break; }
        Rows.Named(Menus.TopDocument!.Root, "controls.dash")!.Focus();
        yield return 2;
        if (Hint == T("saved")) { End("message stays"); yield break; }

        foreach (int wait in Bind("jump", Key.H)) yield return wait;
        if (Menus.Top != "jage.dialog" || Menus.TopDocument!.Root.Find<Button>("answer-2") != null) { End("swap offer: " + Menus.Top); yield break; }
        Press("answer-1");
        yield return 2;
        if (Row("jump") != "<Keyboard>/h" || Row("dash") != "<Keyboard>/j" || Has("Jump") != "<Keyboard>/h" || Has("Dash") != "<Keyboard>/j")
        { End($"swap: {Row("jump")} {Row("dash")} {Has("Jump")} {Has("Dash")}"); yield break; }

        foreach (int wait in Bind("jump", Key.U)) yield return wait;
        if (Menus.Top != "jage.dialog" || Menus.TopDocument!.Root.Find<Button>("answer-2") == null) { End("replace offer: " + Menus.Top); yield break; }
        Press("answer-2");
        yield return 2;
        if (Row("jump") != "<Keyboard>/u" || Has("Jump") != "<Keyboard>/u" || Has("Use") != "") { End($"replace: {Row("jump")} {Has("Use")}"); yield break; }

        foreach (int wait in Bind("crouch", Key.U)) yield return wait;
        if (Menus.Top != "jage.dialog" || Menus.TopDocument!.Root.Find<Button>("answer-1") != null) { End("a waiting row takes from a live one: " + Menus.Top); yield break; }
        Menus.Back();
        yield return 2;
        foreach (int wait in Bind("crouch", Key.K)) yield return wait;
        if (!Settings.HasPending || Row("crouch") != "<Keyboard>/k") { End("pending: " + Row("crouch")); yield break; }
        foreach (int wait in Bind("roll", Key.M)) yield return wait;
        if (Has("Roll") != "<Keyboard>/m") { End("a row of the file alone: " + Has("Roll")); yield break; }
        foreach (int wait in Bind("fire", Key.Z)) yield return wait;
        string kept = File.ReadAllText(Rows.File(_file));
        if (!kept.Contains("/z\"") || kept.Contains("/k\"") || Has("Crouch") != "<Keyboard>/k") { End("file with a waiting edit: " + kept); yield break; }
        Menus.Clear();
        yield return 2;
        if (Row("crouch") != "<Keyboard>/c" || Has("Crouch") != "<Keyboard>/c") { End($"taken back: {Row("crouch")} {Has("Crouch")}"); yield break; }
        if (Row("fire") != "<Keyboard>/z" || Has("Fire") != "<Keyboard>/x") { End($"restart: {Row("fire")} {Has("Fire")}"); yield break; }

        Settings.Open(group: "controls");
        yield return 1;
        foreach (int wait in Bind("dash", Key.Z)) yield return wait;
        if (Menus.Top != "jage.dialog") { End("the control of a row that waits for the next start is free"); yield break; }
        Menus.Back();
        yield return 2;
        foreach (int wait in Bind("crouch", Key.K)) yield return wait;
        Settings.Apply();
        yield return 1;
        Press("controls.dash");
        yield return 2;
        Menus.Clear();
        yield return 2;
        if (Row("crouch") != "<Keyboard>/k" || Has("Crouch") != "<Keyboard>/k") { End($"confirmed: {Row("crouch")} {Has("Crouch")}"); yield break; }
        End(RebindOperation.Active == null && _play.Enabled && Has("Dash") == "<Keyboard>/j" ? "ok" : "cleanup");
    }
}
