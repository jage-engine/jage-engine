using System;
using System.Collections.Generic;
using System.Globalization;
using Jage.Input;
using Jage.Native;

namespace Jage.Framework;

public static unsafe partial class Settings
{
    internal enum Access : uint { Announce = 100, Signal, Handheld, ResetTiming, Held, Presses, Sample = 112 }

    internal static int ReadAccess(Access operation, string? action = null, string? value = null)
    {
        if (!Attach()) return operation == Access.Signal ? -1 : 0;
        using var id = new Utf8(action, stackalloc byte[128]);
        using var data = new Utf8(value, stackalloc byte[256]);
        return Engine.Api->setting_command((uint)operation, id.Ptr, id.Length, data.Ptr, data.Length, null);
    }
}

public static class ScreenReader
{
    /// <summary>Send a localized announcement to the system reader for game-owned screens or notices.</summary>
    public static void Announce(string text) => Settings.ReadAccess(Settings.Access.Announce, value: text);
}

public readonly record struct SubtitleStyle(bool Enabled, bool SpeakerNames, bool SoundCaptions,
    double Scale, int OpacityPercent, int TextRgb);
public readonly record struct CameraComfort(double Shake, double Bob, double Speed, bool Blur, bool AutoCamera, bool ReduceMotion);

/// <summary>Game-side effects use these values on setup and on Settings.Changed.</summary>
public static class Accessibility
{
    public static bool Handheld => Settings.ReadAccess(Settings.Access.Handheld) != 0;
    public static double TextScale => Settings.Range("accessibility.text_size").Value / 100;
    public static int FontPixels(double pixels) => (int)Math.Round(Math.Max(Handheld ? 23 : 22, pixels) * TextScale,
        MidpointRounding.AwayFromZero);
    public static string Contrast => Settings.Choice("accessibility.contrast").Value;
    public static bool Opaque => Handheld || Contrast == "maximum" || Settings.Bool("accessibility.opaque").Value;
    public static string Difficulty => Settings.Choice("game.difficulty").Value;
    /// <summary>Returns 0xRRGGBB or -1 for an undeclared signal.</summary>
    public static int SignalRgb(string id) => Settings.ReadAccess(Settings.Access.Signal, id);
    public static double AudibleGain(string bus) =>
        Settings.Bool("audio.mute." + bus).Value ? 0 : Settings.Range("audio.volume." + bus).Value / 100;
    public static CameraComfort Camera => new(Settings.Range("display.shake").Value / 100,
        Settings.Range("display.bob").Value / 100, Settings.Range("display.camera_speed").Value / 100,
        Settings.Bool("display.blur").Value, Settings.Bool("display.auto_camera").Value,
        Settings.Bool("accessibility.reduced_motion").Value);
    public static SubtitleStyle Subtitles
    {
        get
        {
            var color = Settings.Choice("subtitles.color").Value;
            return new(Settings.Bool("subtitles.enabled").Value, Settings.Bool("subtitles.speaker").Value,
                Settings.Bool("subtitles.captions").Value, Settings.Range("subtitles.size").Value / 100,
                color == "contrast" ? 100 : (int)Settings.Range("subtitles.opacity").Value,
                color switch { "yellow" => 0xffff00, "cyan" => 0x00ffff, "green" => 0x00ff00, _ => 0xffffff });
        }
    }

    public static float ListenSeconds => Settings.Choice("controls.listen_time").Value switch
    {
        "5" => 5, "10" => 10, "30" => 30, _ => 0
    };

    public static RebindOperation Listen(InputAction action, int slot, RebindOptions? options = null)
    {
        options ??= new RebindOptions();
        options.TimeoutSeconds = ListenSeconds;
        return action.StartRebind(slot, options);
    }

    /// <summary>List actions without a keyboard slot. Axes need a pair of keys.</summary>
    public static IReadOnlyList<string> KeyboardOnlyIssues()
    {
        var issues = new List<string>();
        foreach (var map in InputActionMap.RegisteredMaps)
        foreach (var action in map.Actions)
        {
            bool bound = false;
            foreach (var b in action.Bindings)
            {
                static bool Key(string path) => path.StartsWith("<Keyboard>/", StringComparison.OrdinalIgnoreCase)
                    || path.StartsWith("/Keyboard/", StringComparison.OrdinalIgnoreCase);
                if (b.IsComposite ? Key(b.Negative) && Key(b.Positive) :
                    action.Kind == InputActionKind.Button && b.Device == InputDevice.Keyboard) { bound = true; break; }
            }
            if (!bound) issues.Add(map.Name + "/" + action.Name);
        }
        return issues;
    }
}

/// <summary>Sample a declared action once per frame. A held button supplies ten presses per second.</summary>
public sealed class InputTiming(string id)
{
    public void Reset() => Settings.ReadAccess(Settings.Access.ResetTiming, id);
    public bool Held => Settings.ReadAccess(Settings.Access.Held, id) != 0;
    public int Presses(double windowSeconds = 0) => Settings.ReadAccess(Settings.Access.Presses, id,
        windowSeconds.ToString("R", CultureInfo.InvariantCulture));
    public bool Sample(InputAction action, double seconds, bool paused = false) =>
        Sample(action.IsPressed, action.WasPressed, seconds, paused);
    public bool Sample(bool down, bool pressed, double seconds, bool paused = false)
    {
        uint flags = (down ? 1u : 0u) | (pressed ? 2u : 0u) | (paused ? 4u : 0u);
        return Settings.ReadAccess((Settings.Access)((uint)Settings.Access.Sample + flags), id,
            seconds.ToString("R", CultureInfo.InvariantCulture)) != 0;
    }
}
