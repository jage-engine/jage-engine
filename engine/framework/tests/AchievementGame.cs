using System;
using System.Collections.Generic;
using Jage;
using Jage.Framework;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame
{
    public static string Result = "setup";
    public void Setup(GameSetup game)
    {
        Result = "local";
        int unlocked = 0, progress = 0, changed = 0, bound = 0, synced = 0;
        string? user = "first";
        Achievements.Unlocked += _ => ++unlocked;
        Achievements.ProgressChanged += _ => ++progress;
        Achievements.StatChanged += _ => ++changed;
        Achievements.UserChanged += _ => ++bound;
        Achievements.Synced += _ => ++synced;
        if (System.IO.File.Exists(System.IO.Path.Combine(Application.DataPath, "quiet-launch")))
        {
            Result = Quiet(game);
            return;
        }
        if (!Achievements.Initialize(game, new LocalAchievements(() => user))) return;
        if (System.IO.File.Exists(System.IO.Path.Combine(Application.DataPath, "second-launch")))
        {
            Result = Achievements.Get("cast").Unlocked && Achievements.Get("fish").Value == 4 &&
                !Achievements.Unlock("cast") && unlocked == 0 ? "ok" : "restart";
            Achievements.Close();
            return;
        }
        if (!Achievements.ShowDebug(true) || !Achievements.Unlock("cast") ||
            !Achievements.SetStat("fish", 4) || !Achievements.AddProgress("ports", 1) ||
            Achievements.SetStat("fish", 2f) || Achievements.SetStat("speed", float.NaN)) return;
        Services.Frame(game.Simulation, 0.016f);
        Result = "panels " + Achievements.OverlayText + " / " + Achievements.ToastText;
        if (!Achievements.OverlayText.Contains("[x] cast") || !Achievements.ToastText.Contains("cast") ||
            unlocked != 1 || changed != 1 || progress != 1 || bound != 1 || synced != 1) return;
        user = null;
        Services.Frame(game.Simulation, 0.016f);
        Result = "sign out";
        if (Achievements.SyncState != AchievementSync.NoUser || !Achievements.ToastText.Equals("")) return;
        user = "second";
        Services.Frame(game.Simulation, 0.016f);
        if (Achievements.Get("cast").Unlocked || bound != 3 || Achievements.User != "second") return;
        Achievements.Close();

        Result = "steam";
        var steam = new Steam();
        if (!Achievements.Initialize(game, new SteamAchievements(steam.Pump, steam)) ||
            !Achievements.IncrementStat("fish", 2) || !Achievements.SetStat("speed", 0.5f) ||
            !Achievements.AddProgress("ports", 1) || !Achievements.Unlock("cast")) return;
        Achievements.Pump();
        if (steam.Trace != "FISH=5 speed ports CAST store " || steam.Pumps < 2) { Result += steam.Trace; return; }
        steam.Stored = true;
        Achievements.Pump();
        if (Achievements.SyncState != AchievementSync.Syncing) return;
        steam.Stored = true;
        Achievements.Pump();
        if (Achievements.SyncState != AchievementSync.Synced) return;
        Achievements.Close();

        Result = "steam store retry";
        var backend = new SteamAchievements(steam.Pump, steam);
        backend.Poll();
        int completions = 0;
        AchievementRequest store = new(AchievementRequestKind.Store, "", 0, 0);
        backend.Begin(store, [], _ => completions += 10);
        // The native service resubmits after a timeout with no callback.
        backend.Begin(store, [], reply => completions += reply.Outcome == AchievementOutcome.Accepted ? 1 : 0);
        steam.Stored = true;
        backend.Poll();
        if (completions != 1) return;

        Result = "play";
        var mobile = new Mobile();
        if (!Achievements.Initialize(game, new GooglePlayAchievements(mobile)) ||
            !Achievements.AddProgress("ports", 2) || !Achievements.Unlock("cast")) return;
        Achievements.Pump();
        if (mobile.Trace != "g=2 cast ") return;
        Achievements.Close();

        Result = "center";
        if (!Achievements.Initialize(game, new GameCenterAchievements(mobile)) ||
            !Achievements.AddProgress("ports", 1) || !Achievements.Unlock("cast")) return;
        Achievements.Pump();
        if (mobile.Trace != "g=2 cast c=66 cast=100 ") return;
        Achievements.Close();
        Result = "ok";
    }

    // the project's settings.achievements.showUnlocked is false in this launch
    private static string Quiet(GameSetup game)
    {
        int unlocked = 0;
        Achievements.Unlocked += _ => ++unlocked;
        if (!Achievements.Initialize(game, new LocalAchievements(() => "quiet"))) return "no service";
        if (!Achievements.Unlock("cast")) return "no unlock";
        Services.Frame(game.Simulation, 0.016f);
        if (unlocked != 1 || Achievements.ToastText != "") return "box with the project key off: " + Achievements.ToastText;
        if (Achievements.ShowUnlocked) return "the project key was not read";
        Achievements.ShowUnlocked = true;
        Services.Frame(game.Simulation, 0.016f);
        if (!Achievements.ShowUnlocked || Achievements.ToastText != "") return "old unlock shown: " + Achievements.ToastText;
        if (!Achievements.AddProgress("ports", 3)) return "no progress";
        Services.Frame(game.Simulation, 0.016f);
        if (!Achievements.ToastText.Contains("ports")) return "no box after switching on";
        Achievements.ShowUnlocked = false;
        if (Achievements.ToastText != "") return "box stayed after switching off";
        Achievements.Close();
        Achievements.ShowUnlocked = true;
        if (!Achievements.Initialize(game, new LocalAchievements(() => "early"))) return "no second service";
        bool early = Achievements.ShowUnlocked;
        Achievements.Close();
        return early ? "ok" : "a choice before Initialize was lost";
    }
}

public sealed class Steam : ISteamUserStats
{
    public int Pumps;
    public void Pump() => ++Pumps;
    public string SteamId => "123";
    public string Trace = "";
    public bool Stored;
    public bool StatsReceived() => false;
    public bool TryStored(out AchievementOutcome result)
    {
        result = AchievementOutcome.Accepted;
        if (!Stored) return false;
        Stored = false;
        return true;
    }
    public bool GetAchievementAndUnlockTime(string name, out bool unlocked, out long utc)
    { unlocked = false; utc = 0; return true; }
    public bool GetInt(string name, out int value) { value = 3; return true; }
    public bool GetFloat(string name, out float value) { value = 0; return true; }
    public bool SetAchievement(string name) { Trace += name + " "; return true; }
    public bool SetInt(string name, int value) { Trace += $"{name}={value} "; return true; }
    public bool SetFloat(string name, float value) { Trace += name + " "; return value == 0.5f; }
    public bool IndicateAchievementProgress(string name, int value, int target)
    { Trace += name + " "; return value == 1 && target == 3; }
    public bool StoreStats() { Trace += "store "; return true; }
}

public sealed class Mobile : IPlayGamesAchievements, IGameCenterAchievements
{
    public string Trace = "";
    public string PlayerId => "player";
    public string GamePlayerId => "apple";
    public void LoadAchievements(Action<AchievementReply> complete)
        => complete(new(AchievementOutcome.Accepted, [new("g"), new("cast")]));
    void IGameCenterAchievements.LoadAchievements(Action<AchievementReply> complete)
        => complete(new(AchievementOutcome.Accepted, [new("c", 33)]));
    public void LoadDescriptions(Action<IReadOnlyList<string>?> complete) => complete(["c", "cast"]);
    public void UnlockAchievement(string name, Action<bool> complete) { Trace += name + " "; complete(true); }
    public void SetStepsAtLeast(string name, int steps, Action<bool> complete)
    { Trace += $"{name}={steps} "; complete(true); }
    public void Report(string name, int value, bool banner, Action<bool> complete)
    { Trace += $"{name}={value} "; complete(banner); }
}
