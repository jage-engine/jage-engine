using System;
using Jage;
using Jage.Framework;
using Jage.Input;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame
{
    public void Setup(GameSetup game)
    {
        if (Accessibility.FontPixels(22) < 38 || Accessibility.Difficulty != "rough")
            Log.Error("game", "Missing startup preferences");
        if (Accessibility.SignalRgb("danger") != 0xabcd12 || !Settings.Choice("accessibility.signal.danger").Set("sky")
            || Accessibility.SignalRgb("danger") != 0x56b4e9 || Accessibility.SignalRgb("invalid") != -1)
            Log.Error("game", "Wrong signal");
        if (!Settings.Bool("subtitles.captions").Set(true) || !Settings.Choice("subtitles.color").Set("contrast")
            || !Accessibility.Subtitles.SoundCaptions || Accessibility.Subtitles.OpacityPercent != 100)
            Log.Error("game", "Wrong caption style");
        if (!Settings.Range("display.camera_speed").Set(200) || Accessibility.Camera.Speed != 2)
            Log.Error("game", "Wrong camera speed");
        ScreenReader.Announce("Harbour");
        var timing = new InputTiming("row");
        if (!Settings.Bool("controls.hold_mash").Set(true) || !timing.Sample(true, true, 0)
            || !timing.Sample(true, false, 1) || timing.Presses() != 11 || !timing.Held)
            Log.Error("game", "Wrong timing");
        timing.Reset();
        if (timing.Presses() != 0) Log.Error("game", "Mash was not reset");
        using var map = new InputActionMap("Sailing");
        var row = map.Add("Row", InputActionKind.Button).Bind("<Keyboard>/space");
        map.Add("Turn", InputActionKind.Axis).BindAxis("<Keyboard>/a", "<Keyboard>/d");
        var jump = map.Add("Jump", InputActionKind.Button).Bind("<Gamepad>/buttonSouth");
        if (!HasIssue("Sailing/Jump") || HasIssue("Sailing/Turn")) Log.Error("game", "Bad keyboard-only audit");
        jump.Bind("<Keyboard>/j");
        if (HasIssue("Sailing/Jump")) Log.Error("game", "Missed keyboard binding");
        var listen = Accessibility.Listen(row, 0);
        if (!float.IsPositiveInfinity(listen.Remaining)) Log.Error("game", "Timed remap");
        listen.Cancel();
        if (!Settings.Choice("controls.listen_time").Set("30")) Log.Error("game", "Missing listen setting");
        var timed = Accessibility.Listen(row, 0);
        if (timed.Remaining != 30) Log.Error("game", "Missing time limit");
        timed.Cancel();
    }

    private static bool HasIssue(string action)
    {
        foreach (var issue in Accessibility.KeyboardOnlyIssues()) if (issue == action) return true;
        return false;
    }
}
