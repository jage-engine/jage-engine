using System;
using System.Collections.Generic;

namespace Jage.Framework;

public enum AchievementRequestKind { None, Load, SetInt, SetFloat, Indicate, Steps, Percent, Unlock, Store }
public enum AchievementOutcome { Accepted, Retry, Rejected, Corrected }
public readonly record struct AchievementRequest(AchievementRequestKind Kind, string Name, double Value, int Target);
public readonly record struct RemoteAchievement(string Name, double Value = 0, long UnlockedUtc = 0);
public readonly record struct AchievementReply(AchievementOutcome Outcome, IReadOnlyList<RemoteAchievement>? Rows = null);

/// <summary>Sign-in and SDK lifetime belong to the game. A load omits unknown names. Poll reports a remote change.</summary>
public abstract class AchievementBackend(AchievementPlatform platform)
{
    public AchievementPlatform Platform => platform;
    public abstract string? User { get; }
    public virtual bool Poll() => false;
    public abstract void Begin(AchievementRequest request, AchievementEntry[] catalog, Action<AchievementReply> complete);
}

public sealed class LocalAchievements(Func<string?>? primaryUser = null) : AchievementBackend(AchievementPlatform.Local)
{
    public override string? User => primaryUser == null ? "local" : primaryUser();
    public override void Begin(AchievementRequest request, AchievementEntry[] catalog, Action<AchievementReply> complete)
        => complete(new(AchievementOutcome.Accepted));
}

/// <summary>The jage-steam client's user stats extension. Read callbacks only for this app and account.</summary>
public interface ISteamUserStats
{
    string? SteamId { get; }
    bool StatsReceived();
    bool TryStored(out AchievementOutcome result);
    bool GetAchievementAndUnlockTime(string name, out bool unlocked, out long utc);
    bool GetInt(string name, out int value);
    bool GetFloat(string name, out float value);
    bool SetAchievement(string name);
    bool SetInt(string name, int value);
    bool SetFloat(string name, float value);
    bool IndicateAchievementProgress(string name, int value, int target);
    bool StoreStats();
}

/// <summary>Pass Jage.Steam.ISteamGateway.Pump from the module that owns the session and its stats extension.</summary>
public sealed class SteamAchievements(Action pump, ISteamUserStats stats) : AchievementBackend(AchievementPlatform.Steam)
{
    private int _indications;
    private Action<AchievementReply>? _store;
    private string? _user;
    public override string? User => stats.SteamId;

    public override bool Poll()
    {
        pump();
        if (User != _user)
        {
            _indications = 0;
            _store = null;
            _user = User;
        }
        if (string.IsNullOrEmpty(_user)) return false;
        while (stats.TryStored(out var status))
        {
            if (_indications > 0) { --_indications; continue; }
            var complete = _store;
            _store = null;
            complete?.Invoke(new(status));
        }
        return stats.StatsReceived();
    }

    private List<RemoteAchievement> Load(AchievementEntry[] catalog)
    {
        var rows = new List<RemoteAchievement>();
        foreach (var item in catalog)
        {
            string name = item.Name;
            switch (item.Kind)
            {
                case AchievementKind.Int:
                    if (stats.GetInt(name, out int n)) rows.Add(new(name, n));
                    break;
                case AchievementKind.Float:
                    if (stats.GetFloat(name, out float f)) rows.Add(new(name, f));
                    break;
                case AchievementKind.Achievement:
                    if (stats.GetAchievementAndUnlockTime(name, out bool unlocked, out long utc))
                        rows.Add(new(name, unlocked ? item.Target : 0,
                            unlocked ? (utc > 0 ? utc : DateTimeOffset.UtcNow.ToUnixTimeSeconds()) : 0));
                    break;
            }
        }
        return rows;
    }

    public override void Begin(AchievementRequest request, AchievementEntry[] catalog, Action<AchievementReply> complete)
    {
        if (request.Kind == AchievementRequestKind.Load)
        {
            complete(new(AchievementOutcome.Accepted, Load(catalog)));
            return;
        }
        if (request.Kind == AchievementRequestKind.Store)
        {
            // The native service has one store in flight. A retry replaces an expired completion.
            _store = null;
            if (stats.StoreStats()) _store = complete;
            else complete(new(AchievementOutcome.Retry));
            return;
        }
        bool ok = request.Kind switch
        {
            AchievementRequestKind.SetInt => stats.SetInt(request.Name, (int)request.Value),
            AchievementRequestKind.SetFloat => stats.SetFloat(request.Name, (float)request.Value),
            AchievementRequestKind.Unlock => stats.SetAchievement(request.Name),
            AchievementRequestKind.Indicate => stats.IndicateAchievementProgress(request.Name, (int)request.Value, request.Target),
            _ => false
        };
        // An indication also produces a stored callback, before the next StoreStats callback.
        if (ok && request.Kind == AchievementRequestKind.Indicate) ++_indications;
        complete(new(ok ? AchievementOutcome.Accepted : AchievementOutcome.Rejected));
    }
}

public interface IPlayGamesAchievements
{
    string? PlayerId { get; }
    void LoadAchievements(Action<AchievementReply> complete);
    void UnlockAchievement(string name, Action<bool> complete);
    void SetStepsAtLeast(string name, int steps, Action<bool> complete);
}

/// <summary>Loads current step counts. A completed standard achievement carries its unlock time.</summary>
public sealed class GooglePlayAchievements(IPlayGamesAchievements games) : AchievementBackend(AchievementPlatform.GooglePlay)
{
    public override string? User => games.PlayerId;
    public override void Begin(AchievementRequest request, AchievementEntry[] catalog, Action<AchievementReply> complete)
    {
        void Applied(bool ok) => complete(new(ok ? AchievementOutcome.Accepted : AchievementOutcome.Retry));
        switch (request.Kind)
        {
            case AchievementRequestKind.Load: games.LoadAchievements(complete); break;
            case AchievementRequestKind.Unlock: games.UnlockAchievement(request.Name, Applied); break;
            case AchievementRequestKind.Steps: games.SetStepsAtLeast(request.Name, (int)request.Value, Applied); break;
            default: complete(new(AchievementOutcome.Rejected)); break;
        }
    }
}

public interface IGameCenterAchievements
{
    string? GamePlayerId { get; }
    void LoadDescriptions(Action<IReadOnlyList<string>?> complete);
    void LoadAchievements(Action<AchievementReply> complete);
    void Report(string identifier, int percentComplete, bool showCompletionBanner, Action<bool> complete);
}

public sealed class GameCenterAchievements(IGameCenterAchievements games, bool banner = true)
    : AchievementBackend(AchievementPlatform.GameCenter)
{
    public override string? User => games.GamePlayerId;
    public override void Begin(AchievementRequest request, AchievementEntry[] catalog, Action<AchievementReply> complete)
    {
        if (request.Kind == AchievementRequestKind.Load)
        {
            games.LoadDescriptions(ids =>
            {
                if (ids == null) { complete(new(AchievementOutcome.Retry)); return; }
                games.LoadAchievements(result =>
                {
                    if (result.Outcome != AchievementOutcome.Accepted || result.Rows == null)
                    { complete(new(AchievementOutcome.Retry)); return; }
                    var rows = new Dictionary<string, RemoteAchievement>(StringComparer.Ordinal);
                    foreach (string id in ids) rows[id] = new(id);
                    foreach (var row in result.Rows) if (rows.ContainsKey(row.Name)) rows[row.Name] = row;
                    complete(new(AchievementOutcome.Accepted, new List<RemoteAchievement>(rows.Values)));
                });
            });
        }
        else if (request.Kind == AchievementRequestKind.Percent)
            games.Report(request.Name, (int)request.Value, banner,
                ok => complete(new(ok ? AchievementOutcome.Accepted : AchievementOutcome.Retry)));
        else complete(new(AchievementOutcome.Rejected));
    }
}
