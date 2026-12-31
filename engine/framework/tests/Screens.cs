using System;
using System.Threading.Tasks;
using Jage;
using Jage.Framework;
using Jage.Input;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

[ScreenAttribute("main", "ui/menus/main.xml", DefaultFocus = "play", Back = BackBehaviour.Ignore)]
public sealed class Main : Jage.Framework.Screen
{
    protected override void OnCreate() { Game.Trace += "main0 "; Button("play").Clicked += Menus.Pop; }
    protected override void OnEnter(object? args) { if (args is int n && n == 7) Game.Trace += "main1 "; }
    protected override void OnCovered() => Game.Trace += "main2 ";
    protected override void OnRevealed() => Game.Trace += "main3 ";
    protected override void OnExit() => Game.Trace += "main4 ";
    protected override BackAnswer OnBack() { Game.Trace += "main5 "; return BackAnswer.Default; }
}

[ScreenAttribute("pause", "ui/menus/main.xml", Overlay = true, Pauses = true)]
public sealed class Pause : Jage.Framework.Screen
{
    protected override void OnCreate() => Game.Trace += "pause0 ";
    protected override void OnEnter(object? args) => Game.Trace += "pause1 ";
    protected override void OnExit() => Game.Trace += "pause4 ";
    protected override BackAnswer OnBack() { Game.Trace += "pause5 "; return BackAnswer.Default; }
}

[ScreenAttribute("slow", "ui/menus/main.xml")]
public sealed class Slow : Jage.Framework.Screen
{
    internal static readonly TaskCompletionSource Done = new();
    protected override Task ExitTransition() => Done.Task;
}

public sealed class Game : IGame
{
    public static string Result = "setup not called";
    public static string Trace = "";
    public void Setup(GameSetup game)
    {
        Trace = "";
        var indicator = new SpeakingIndicator("Crew");
        if (indicator.Style.Display != Jage.UI.Display.None) { Result = "voice initial"; return; }
        indicator.SetSpeaking(true);
        if (indicator.Style.Display != Jage.UI.Display.Flex || indicator.Text != "Crew") { Result = "speaker"; return; }
        indicator.SetSpeaking(false);
        if (indicator.Style.Display != Jage.UI.Display.None) { Result = "silence"; return; }
        game.Menus.PauseScreen<Pause>();
        using var active = new InputActionMap("play");
        using var inactive = new InputActionMap("inactive");
        active.Enable();
        Menus.GameMaps.Add(active);
        Menus.GameMaps.Add(inactive);
        if (!Menus.Push("main", 7) || active.Enabled || !Menus.Push<Pause>() || Menus.Depth != 2 || Menus.Top != "pause")
        { Result = "open: " + Trace; return; }
        if (!Menus.Back() || Menus.Back() || Menus.Top != "main") { Result = "back: " + Trace; return; }
        Menus.Clear();
        if (!active.Enabled || inactive.Enabled || Trace != "main0 main1 main2 pause0 pause1 pause5 pause4 main3 main5 main4 ")
        { Result = "close: " + Trace; return; }
        Menus.GameMaps.Clear();
        var result = Menus.Push<Pause, int>();
        if (result.IsCompleted || Menus.Pop("bad type") || !Menus.Pop(42) || !result.IsCompletedSuccessfully || result.Result != 42)
        { Result = "typed result"; return; }
        var dismissed = Menus.Push<Pause, int>();
        if (!Menus.Back() || !dismissed.IsCanceled) { Result = "back result"; return; }
        Menus.Sounds.Move = "none";
        var confirm = Menus.Confirm("jage.settings.ask", destructive: true);
        if (!Menus.Back() || !confirm.IsCompletedSuccessfully || confirm.Result || Menus.IsOpen)
        { Result = "destructive back"; return; }
        var choose = Menus.Choose("jage.settings.title", ["jage.confirm", "jage.back"], cancel: 1, seconds: 1);
        for (int i = 0; i < 10; ++i) Services.Frame(game.Simulation, 0.125f);
        if (!choose.IsCompletedSuccessfully || choose.Result != 1 || Menus.IsOpen)
        { Result = "countdown"; return; }
        var message = Menus.Message("jage.settings.title");
        Menus.Clear();
        if (!message.IsCompletedSuccessfully || message.Result) { Result = "message"; return; }
        if (!Menus.WatchController(true, delaySeconds: 0.25f) || Menus.PreviousSessionEndedUnexpectedly ||
            !Menus.RunBoot([new("legal") { Text = "Copyright", Minimum = 0, Fade = 0 }]) || Menus.Top != "jage.boot.legal")
        { Result = "boot"; return; }
        Menus.Back();
        Services.Frame(game.Simulation, 0.016f);
        if (Menus.IsOpen) { Result = "boot back"; return; }
        string folder = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "jage-saves-" + Guid.NewGuid());
        using (var store = KeyValueStore.Open(folder))
        {
            if (store == null) { Result = "store"; return; }
            var saves = new Saves(store, manualSlots: 2);
            string? loaded = null;
            var ui = new SaveMenus(saves, () => new SaveData { Title = "Port", Game = "{\"level\":4}" },
                data => { loaded = data.Game; return saves.Quicksave(data) == SaveResult.Refused; });
            if (!ui.OpenSave() || Menus.Top != "jage.save") { Result = "save"; return; }
            Menus.TopDocument!.Key(Key.Enter);
            Services.Frame(game.Simulation, 0.016f);
            if (saves.List()[0].Title != "Port") { Result = "save row"; return; }
            Menus.Back();
            if (!ui.OpenLoad() || Menus.Top != "jage.load") { Result = "load"; return; }
            Menus.TopDocument!.Key(Key.Enter);
            Services.Frame(game.Simulation, 0.016f);
            if (Menus.IsOpen || loaded != "{\"level\":4}") { Result = "load row " + loaded + Menus.Top; return; }
        }
        System.IO.Directory.Delete(folder, true);
        var flag = Settings.Bool("game.flag", false);
        if (!flag.Valid || !Settings.Open(group: "game") || Menus.Top != "jage.settings" || !Menus.Back())
        { Result = "settings"; return; }
        Menus.Push<Slow>();
        Menus.Pop();
        if (Menus.Top != "slow") { Result = "early exit"; return; }
        Slow.Done.TrySetResult();
        Services.Frame(game.Simulation, 0.016f);
        if (Menus.IsOpen) { Result = "transition"; return; }
        var party = new LobbyMenus();
        var action = LobbyAction.Leave;
        party.Action = (a, id) => action = a;
        if (!party.Open()) { Result = "lobby entrance"; return; }
        Menus.TopDocument!.Key(Key.Enter);
        Services.Frame(game.Simulation, 0.016f);
        if (action != LobbyAction.Host) { Result = "host focus"; return; }
        party.Results([new LobbyResult(123456789, "Blue Harbour", 2, 4)]);
        if (Menus.Current!.Find<Jage.UI.Label>("selection")!.Text != "Blue Harbour (2/4)") { Result = "lobby selection"; return; }
        party.Results([new LobbyResult(1, "203.0.113.20:7800", 0, 0)]);
        if (Menus.Current!.Find<Jage.UI.Label>("selection")!.Text != "203.0.113.20:7800") { Result = "lobby result without a count"; return; }
        party.Finding = false;
        if (Menus.Current!.Button("find").Style.Display != Jage.UI.Display.None || Menus.Current!.Button("host").Style.Display == Jage.UI.Display.None)
        { Result = "lobby without finding"; return; }
        party.Finding = true;
        if (Menus.Current!.Button("join").Style.Display == Jage.UI.Display.None) { Result = "lobby finding again"; return; }
        if (Menus.Current!.Find<Jage.UI.Element>("by-code")!.Style.Display != Jage.UI.Display.None) { Result = "lobby with codes unasked"; return; }
        party.Codes = true;
        party.Results([]);
        ulong joined = 99;
        party.Action = (a, id) => { action = a; joined = id; };
        if (Menus.Current!.Find<Jage.UI.Element>("by-code")!.Style.Display == Jage.UI.Display.None || Menus.Current!.Button("join").EnabledSelf) { Result = "lobby codes"; return; }
        Services.Frame(game.Simulation, 0.016f);
        Menus.Current!.Find<Jage.UI.TextField>("address")!.Focus();
        Menus.TopDocument!.Type("10.0.0.5");
        Services.Frame(game.Simulation, 0.016f);
        if (party.Address != "10.0.0.5" || !Menus.Current!.Button("join").EnabledSelf) { Result = "lobby address"; return; }
        Menus.Current!.Find<Jage.UI.TextField>("code")!.Focus();
        Menus.TopDocument!.Type("424242");
        Services.Frame(game.Simulation, 0.016f);
        Menus.TopDocument!.Key(Key.Enter);
        Services.Frame(game.Simulation, 0.016f);
        if (party.Code != "424242" || action != LobbyAction.Join || joined != 0) { Result = "lobby join by code"; return; }
        party.Results([new LobbyResult(1, "One", 1, 4), new LobbyResult(2, "Two", 1, 4)]);
        Menus.Current!.Button("next").Focus();
        Menus.TopDocument!.Key(Key.Enter);
        Services.Frame(game.Simulation, 0.016f);
        party.Results([new LobbyResult(2, "Two", 1, 4), new LobbyResult(1, "One", 1, 4)]);
        if (party.Address.Length != 0 || Menus.Current!.Find<Jage.UI.Label>("selection")!.Text != "Two (1/4)") { Result = "lobby choice kept"; return; }
        party.Codes = false;
        party.Invitation = "Harbour\n424242";
        party.Room(12, 12, [new LobbyMember(12, "Lee", false)]);
        if (Menus.Current!.Find<Jage.UI.Label>("invitation")!.Text != "Harbour\n424242") { Result = "lobby invitation"; return; }
        party.Status("lost");
        string lost = Menus.Current!.Find<Jage.UI.Label>("status")!.Text;
        if (lost.Length == 0 || lost == "jage.lobby.lost") { Result = "loss text"; return; }
        if (Menus.Top != "jage.lobby.room") { Result = "lobby room"; return; }
        Menus.Current!.Button("ready").Focus();
        Menus.TopDocument!.Key(Key.Enter);
        Services.Frame(game.Simulation, 0.016f);
        if (action != LobbyAction.Ready || Menus.Current!.Button("start").EnabledSelf) { Result = "ready"; return; }
        party.Room(12, 12, [new LobbyMember(12, "Lee", true)]);
        if (!Menus.Current!.Button("start").EnabledSelf) { Result = "start"; return; }
        Menus.Back();
        if (action != LobbyAction.Leave) { Result = "leave"; return; }
        Menus.Clear();
        _ = Menus.IsOpen;
        var before = ThreadAllocations.StartEmpty();
        for (int i = 0; i < 1000; i++)
        {
            Services.Frame(game.Simulation, 0.016f);
            if (Menus.IsOpen) { Result = "still open"; return; }
        }
        var bytes = before.Bytes;
        Result = bytes == 0 ? "ok" : $"allocated {bytes} bytes";
    }
}
