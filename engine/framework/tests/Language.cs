using System;
using System.Collections.Generic;
using System.IO;
using Jage;
using Jage.Framework;
using Jage.Input;
using Jage.UI;
using Display = Jage.UI.Display;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame
{
    public void Setup(GameSetup game)
    {
        var args = Application.CommandLineArgs;
        string? file = null, language = null;
        for (int i = 0; i + 1 < args.Length; ++i)
        {
            if (args[i] == "--walk") file = args[i + 1];
            if (args[i] == "--language") language = args[i + 1];
        }
        if (file != null && language != null) game.Add(new LanguageWalk(file, language));
    }
}

// Opens every framework screen in one language and writes each visible text as "screen<TAB>kind<TAB>text".
internal sealed class LanguageWalk(string file, string language) : ISystem
{
    private readonly InputActionMap _play = new("Play");
    private readonly InputActionMap _map = new("Map");
    private readonly string _file = file;
    private readonly string _language = language;
    private readonly List<string> _lines = new();
    private IEnumerator<int>? _steps;
    private KeyValueStore? _store;
    private int _wait;
    private bool _done;

    public void Declare(SystemBuilder b) => b.Name("language-walk").Group(SystemGroup.Presentation).Doc("Collect the texts of the framework's screens");

    public void OnCreate(World world)
    {
        _play.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/g").Bind("<Gamepad>/buttonSouth");
        _play.Add("Move", InputActionKind.Axis).BindAxis("<Keyboard>/a", "<Keyboard>/d").Bind("<Gamepad>/leftStick/x");
        _map.Add("Marker", InputActionKind.Button).Bind("<Mouse>/leftButton");
        _map.Add("Zeta", InputActionKind.Button);
        Menus.GameMaps.Add(_play);
        _play.Enable();
        Settings.Binding("controls.jump", "Play", "Jump", 0, "Keyboard", "<Keyboard>/g");
        if (!Menus.LoadBindings(_file + ".controls.json")) Fail("bindings");
        _steps = Walk();
    }

    public void OnDestroy() { _play.Dispose(); _map.Dispose(); _store?.Dispose(); }

    public void OnUpdate(ref SystemContext ctx)
    {
        if (_done || _steps == null) return;
        if (_wait-- > 0) return;
        if (_steps.MoveNext()) { _wait = _steps.Current; return; }
        _lines.Add("walk\tend\tok");
        Flush();
        _done = true;
    }

    private void Flush() => File.WriteAllLines(_file, _lines);
    private void Fail(string step) { _lines.Add("walk\tfail\t" + step); Flush(); }

    private void Add(string screen, string kind, string? text)
    {
        if (string.IsNullOrWhiteSpace(text)) return;
        _lines.Add(screen + "\t" + kind + "\t" + text.Replace('\t', ' ').Replace('\r', ' ').Replace('\n', ' '));
    }

    private void Visit(string screen, Element e, bool key)
    {
        if (e.ComputedStyle.Display == Display.None) return;
        key = key || e.HasClass("jage-key");
        string kind = key ? "key" : "text";
        string text = e switch
        {
            TextElement t => t.Text,
            InputPrompt p => p.Text,
            Dropdown d => string.Join(" ", d.Choices),
            _ => ""
        };
        Add(screen, kind, text);
        Add(screen, kind, e.GetAttribute("tooltip"));
        if (e is TextField) Add(screen, "text", e.GetAttribute("label"));
        int n = e.ChildCount;
        for (int i = 0; i < n; ++i) Visit(screen, e[i], key);
    }

    private bool Dump(string screen)
    {
        var doc = Menus.TopDocument;
        if (doc == null) { Fail(screen); return false; }
        doc.Update();
        Visit(screen, doc.Root, false);
        Flush();
        return true;
    }

    private static void Tabs(Element e, List<string> into)
    {
        if (e is Button && e.Name.StartsWith("tab.", StringComparison.Ordinal)) into.Add(e.Name);
        foreach (var child in e.Children) Tabs(child, into);
    }

    // Find takes a selector, in which a dot starts a class: the tabs and rows are looked up by their whole name
    private static Button? Named(Element e, string name)
    {
        if (e is Button button && e.Name == name) return button;
        foreach (var child in e.Children) if (Named(child, name) is { } found) return found;
        return null;
    }

    private static void Keys(params Key[] keys) => Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(keys));

    private static void Press(ControlsPage page, string name)
    {
        page.Button(name).Focus();
        page.Document.Key(Key.Enter);
        page.Document.Update();
    }

    private IEnumerator<int> Walk()
    {
        var code = Settings.Choice("language.code");
        if (code.Valid) code.Set(_language);
        if (LocalizationManager.Current.LanguageCode != _language) LocalizationManager.Current.SetLanguage(_language, persist: false);
        yield return 1;
        if (LocalizationManager.Current.LanguageCode != _language) { Fail("language"); yield break; }

        BootStep[] boot =
        [
            new("legal") { Text = "game.legal", Minimum = 0, Fade = 0 },
            new("photosensitivity") { Minimum = 0, Fade = 0 },
            new("autosave") { Minimum = 0, Fade = 0 },
            new("notice") { Id = "notice", Title = "game.notice.title", Text = "game.notice", Minimum = 0, Fade = 0 },
            new("language") { Minimum = 0, Fade = 0 },
        ];
        foreach (var step in boot)
        {
            if (!Menus.RunBoot([step])) { Fail("boot." + step.Kind); continue; }
            yield return 1;
            Dump("boot." + step.Kind);
            Menus.Clear();
            yield return 1;
        }

        if (!Settings.Open()) Fail("settings");
        else
        {
            yield return 1;
            var doc = Menus.TopDocument!;
            var tabs = new List<string>();
            Tabs(doc.Root, tabs);
            if (tabs.Count < 5) Fail("settings tabs: " + string.Join(" ", tabs));
            foreach (string tab in tabs)
            {
                string screen = "settings." + tab["tab.".Length..];
                Named(doc.Root, tab)!.Focus();
                yield return 0;
                Dump(screen);
                // each row's hint stands below the list while the row has the focus
                for (int row = 0; row < 40; ++row)
                {
                    doc.Key(Key.Down);
                    yield return 0;
                    if (doc.Focused is not Element focused || focused.Name is "back" or "") break;
                    Add(screen, "text", doc.Root.Find<Label>("hint")!.Text);
                }
            }
            Flush();
            Menus.Clear();
            yield return 1;
        }

        if (!Settings.Open(group: "controls") || Menus.TopDocument is not { } rowsPage || Named(rowsPage.Root, "controls.jump") is not { } jumpRow) Fail("settings.binding");
        else
        {
            var rowsDoc = Menus.TopDocument!;
            yield return 1;
            Dump("settings.binding");
            jumpRow.Focus();
            rowsDoc.Key(Key.Enter);
            rowsDoc.Update();
            if (RebindOperation.Active == null) Fail("settings.listen");
            Dump("settings.listen");
            yield return 2;
            Keys(Key.A);
            yield return 2;
            Keys();
            yield return 2;
            if (Menus.Top != "jage.dialog") Fail("settings.conflict");
            Dump("settings.conflict");
            if (Menus.Top == "jage.dialog") Menus.Back();
            yield return 1;
            Dump("settings.cancelled");
            jumpRow.Focus();
            rowsDoc.Key(Key.Enter);
            rowsDoc.Update();
            yield return 2;
            Keys(Key.H);
            yield return 2;
            Keys();
            yield return 2;
            if (Settings.Binding("controls.jump").Value != "<Keyboard>/h" || _play["Jump"].Bindings[0].Path != "<Keyboard>/h") Fail("settings.saved");
            Dump("settings.saved");
        }
        Menus.Clear();
        yield return 1;

        if (!Credits.Open()) Fail("credits");
        else
        {
            yield return 1;
            Dump("credits");
            Menus.Clear();
            yield return 1;
        }

        var confirm = Menus.Confirm("jage.settings.ask", destructive: true, seconds: 30);
        yield return 1;
        Dump("dialog");
        Menus.Clear();
        yield return 1;
        _ = confirm.IsCompleted;

        string folder = Path.Combine(Path.GetDirectoryName(_file)!, "saves-" + _language);
        _store = KeyValueStore.Open(folder);
        if (_store == null) Fail("store");
        else
        {
            var saves = new Saves(_store, manualSlots: 2);
            var pages = new SaveMenus(saves, () => new SaveData { Title = "1", Game = "{}" }, _ => true);
            if (!pages.OpenSave()) Fail("save");
            else
            {
                yield return 1;
                Dump("save");
                Menus.TopDocument!.Key(Key.Enter);
                yield return 1;
                Dump("save.saved");
                Menus.Clear();
                yield return 1;
            }
            if (!pages.OpenLoad()) Fail("load");
            else
            {
                yield return 1;
                Dump("load");
                Menus.Clear();
                yield return 1;
            }
        }

        var party = new LobbyMenus();
        party.Action = (_, _) => { };
        if (!party.Open()) Fail("lobby");
        else
        {
            yield return 1;
            Dump("lobby");
            party.Results([new LobbyResult(1, "203.0.113.20:7800", 2, 4)]);
            Dump("lobby.results");
            party.Codes = true;
            yield return 1;
            Dump("lobby.codes");
            party.Room(12, 12, [new LobbyMember(12, "12", false)]);
            yield return 1;
            Dump("lobby.room");
            foreach (var status in new[] { "pending", "error", "lost", "kicked" })
            {
                party.Status(status);
                Dump("lobby." + status);
            }
            Menus.Clear();
            yield return 1;
        }

        if (!Menus.OpenControls() || Menus.Current is not ControlsPage page) { Fail("controls"); yield break; }
        page.Document.SetSize(960, 600);
        yield return 1;
        Dump("controls");
        Press(page, "jage-Play-Jump-keys");
        Dump("controls.listen.keys");
        yield return 2;
        Keys(Key.A);
        yield return 2;
        Keys();
        yield return 2;
        if (page.Document.Focused?.Name != "jage-cancel") Fail("controls.conflict");
        Dump("controls.conflict");
        Press(page, "jage-cancel");
        Dump("controls.cancelled");
        Press(page, "jage-Play-Jump-pad");
        Dump("controls.listen.pad");
        yield return 2;
        Keys(Key.Escape);
        yield return 2;
        Keys();
        yield return 2;
        if (RebindOperation.Active != null || Menus.Current != page) { Fail("controls.stopped"); yield break; }
        Dump("controls.stopped");
        Press(page, "jage-Play-Jump-keys");
        yield return 2;
        Keys(Key.F);
        yield return 2;
        Keys();
        yield return 2;
        if (_play["Jump"].Bindings[0].Path != "<Keyboard>/f") Fail("controls.saved");
        Dump("controls.saved");
        // a change of language keeps the page's message and speaks it anew
        string saved = page.Find<Label>("jage-status")!.Text;
        LocalizationManager.Current.SetLanguage("en", persist: false);
        yield return 2;
        string english = page.Find<Label>("jage-status")!.Text;
        LocalizationManager.Current.SetLanguage(_language, persist: false);
        yield return 2;
        if (saved == english || page.Find<Label>("jage-status")!.Text != saved) Fail("controls.changed: " + saved + " / " + english + " / " + page.Find<Label>("jage-status")!.Text);
        Dump("controls.changed");
        Menus.Clear();
        yield return 1;
    }
}
