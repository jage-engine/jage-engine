using System;
using Jage;
using Jage.Audio;
using Jage.Framework;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame
{
    public void Setup(GameSetup game)
    {
        if (Quality.VSyncCount != 0 || Application.TargetFrameRate != 120 ||
            Math.Abs(AudioSettings.GetUserVolume("music") - 0.65f) > 0.001f || !Settings.Bool("controls.invert_y").Value)
            Log.Error("game", "Wrong standard values in Setup");
        var mute = Settings.Bool("audio.mute.music");
        if (!mute.Set(true) || AudioSettings.GetUserVolume("music") != 0 || !mute.Set(false) ||
            Math.Abs(AudioSettings.GetUserVolume("music") - 0.65f) > 0.001f)
            Log.Error("game", "Mute lost the user volume");
        if (!Settings.Choice("display.mode").Set("fullscreen") || !Settings.Apply() || Settings.DisplaySeconds != 15)
            Log.Error("game", "Missing display confirmation");
        _ = Menus.IsOpen;
        Services.Frame(game.Simulation, 0.1f);
        if (Menus.Top != "jage.display.confirm" || !Menus.Back()) Log.Error("game", "No display prompt");

        if (Settings.DisplaySeconds != 0 || Settings.Choice("display.mode").Value != "windowed")
            Log.Error("game", "Display was not restored");

        var shadows = Settings.Bool("graphics.shadows.enabled");
        bool before = shadows.Default;
        shadows.Changed += _ => Log.Info("game", $"shadows by default: {before}, then {shadows.Default}");
        if (!Settings.Choice("graphics.tier").Set("harbour")) Log.Error("game", Settings.LastError);
    }
}
