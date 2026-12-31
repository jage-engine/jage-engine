using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Text.Json;

namespace Jage.Framework;

public enum AchievementPlatform { Local, Steam, GooglePlay, GameCenter }
public enum AchievementSync { NoUser, Offline, Syncing, Pending, Synced }
public enum AchievementKind { Achievement, Int, Float }
public readonly record struct AchievementEntry(string Id, string Name, AchievementKind Kind, int Target,
    double Value, long UnlockedUtc, bool Pending, bool LocalOnly)
{
    public bool Unlocked => UnlockedUtc != 0;
}
public readonly record struct AchievementChange(string Id, string Operation, double Value, long Utc);
public readonly record struct AchievementResult(bool Succeeded, bool Stored, bool Corrected,
    int Applied, int Rejected, int Pending, string Error);
public sealed record AchievementSnapshot(string User, AchievementSync Sync, AchievementEntry[] Entries,
    AchievementChange[] Queue, AchievementResult Result);

/// <summary>One main-thread service for the enabled project. See manual 51 for the catalog format.</summary>
public static unsafe class Achievements
{
    private enum Op : uint
    {
        Start, Bind, Unlock, Report, Advance, SetInt, SetFloat, AddInt, AddFloat, Sync, Store,
        Debug, State, Events, Next, Finish, Overlay, DebugText, ToastText, Close, ShowUnlocked
    }

    private sealed class Session(Unit owner, AchievementBackend backend)
    {
        internal readonly Unit Owner = owner;
        internal readonly AchievementBackend Backend = backend;
        internal readonly ConcurrentQueue<(ulong Token, AchievementReply Reply)> Replies = new();
        internal string User = "";
        internal bool Pumping;
    }

    private static Session? _session;
    private static bool? _showUnlocked;
    public static event Action<string>? Unlocked;
    public static event Action<string>? ProgressChanged;
    public static event Action<string>? StatChanged;
    public static event Action<string>? UserChanged;
    public static event Action<AchievementResult>? Synced;
    public static bool IsInitialized => _session != null;
    public static string User => _session?.User ?? "";
    public static AchievementSync SyncState => Snapshot().Sync;
    public static int PendingOperationCount => Snapshot().Queue.Length;
    public static string DebugReport => Read(Op.Debug);
    public static string OverlayText => Read(Op.DebugText);
    public static string ToastText => Read(Op.ToastText);

    /// <summary>Whether the engine draws its box for an unlock. Off for a game that shows its own message; <see cref="Unlocked"/> fires either way.
    /// The project setting achievements.showUnlocked gives the start value.</summary>
    public static bool ShowUnlocked
    {
        get => _session != null ? Call(Op.ShowUnlocked, value: -1) : _showUnlocked ?? true;
        set { _showUnlocked = value; Call(Op.ShowUnlocked, value: value ? 1 : 0); }
    }

    /// <summary>Load assets/achievements.json or inline JSON. The default local account is named local.</summary>
    public static bool Initialize(GameSetup game, AchievementBackend? backend = null, string? catalog = null)
    {
        if (_session != null || !Engine.Attached) return false;
        backend ??= new LocalAchievements();
        if (!Call(Op.Start, catalog, (int)backend.Platform)) return false;
        var session = _session = new Session(game.Unit, backend);
        game.Unit.Releasing += Close;
        Services.FrameEnded += Frame;
        if (_showUnlocked is bool show) Call(Op.ShowUnlocked, value: show ? 1 : 0);
        if (!Bind(session)) { Close(); return false; }
        Pump();
        return true;
    }

    public static void Close()
    {
        if (_session is not Session session) return;
        _session = null;
        session.Owner.Releasing -= Close;
        Services.FrameEnded -= Frame;
        Call(Op.Close);
        _showUnlocked = null;
        Unlocked = ProgressChanged = StatChanged = UserChanged = null;
        Synced = null;
    }

    private static bool Call(Op op, string? id = null, double value = 0, ulong token = 0)
    {
        if (_session == null && op != Op.Start && op != Op.Close) return false;
        using var text = new Utf8(id, stackalloc byte[256]);
        bool ok = Engine.Api->achievement_command((uint)op, text.Ptr, text.Length, value, token, null) != 0;
        if (ok && _session != null) Events();
        return ok;
    }

    private static string Read(Op op)
    {
        if (_session == null) return "";
        byte* bytes = null;
        var n = Engine.Api->achievement_command((uint)op, null, 0, 0, 0, &bytes);
        return NativeText.Take(bytes, n);
    }

    private static void Events()
    {
        string json = Read(Op.Events);
        if (json.Length == 0) return;
        using var events = JsonDocument.Parse(json);
        foreach (var e in events.RootElement.EnumerateArray())
        {
            string id = e[1].GetString()!;
            switch (e[0].GetInt32())
            {
                case 0: Unlocked?.Invoke(id); break;
                case 1: ProgressChanged?.Invoke(id); break;
                case 2: StatChanged?.Invoke(id); break;
                case 3: Synced?.Invoke(Snapshot().Result); break;
                case 4:
                    if (_session != null) _session.User = id;
                    UserChanged?.Invoke(id);
                    break;
            }
        }
    }

    public static AchievementSnapshot Snapshot()
    {
        string json = Read(Op.State);
        if (json.Length == 0) return new("", AchievementSync.NoUser, [], [], default);
        using var doc = JsonDocument.Parse(json);
        var root = doc.RootElement;
        var entries = new List<AchievementEntry>();
        foreach (var e in root.GetProperty("entries").EnumerateArray())
            entries.Add(new(e.GetProperty("id").GetString()!, e.GetProperty("name").GetString()!,
                (AchievementKind)e.GetProperty("kind").GetInt32(), e.GetProperty("target").GetInt32(),
                e.GetProperty("value").GetDouble(), e.GetProperty("utc").GetInt64(),
                e.GetProperty("pending").GetBoolean(), e.GetProperty("local").GetBoolean()));
        var changes = new List<AchievementChange>();
        foreach (var e in root.GetProperty("queue").EnumerateArray())
            changes.Add(new(e.GetProperty("id").GetString()!, e.GetProperty("op").GetString()!,
                e.GetProperty("value").GetDouble(), e.GetProperty("utc").GetInt64()));
        return new(root.GetProperty("user").GetString()!, (AchievementSync)root.GetProperty("state").GetInt32(),
            entries.ToArray(), changes.ToArray(), new(root.GetProperty("ok").GetBoolean(),
                root.GetProperty("stored").GetBoolean(), root.GetProperty("corrected").GetBoolean(),
                root.GetProperty("applied").GetInt32(), root.GetProperty("rejected").GetInt32(), changes.Count,
                root.GetProperty("error").GetString()!));
    }

    public static AchievementEntry Get(string id)
    {
        foreach (var row in Snapshot().Entries) if (row.Id == id) return row;
        return default;
    }

    public static bool Unlock(string id) => Call(Op.Unlock, id);
    public static bool ReportProgress(string id, int value) => Call(Op.Report, id, value);
    public static bool AddProgress(string id, int delta) => Call(Op.Advance, id, delta);
    public static bool SetStat(string id, int value) => Call(Op.SetInt, id, value);
    public static bool SetStat(string id, float value) => Call(Op.SetFloat, id, value);
    public static bool IncrementStat(string id, int delta) => Call(Op.AddInt, id, delta);
    public static bool IncrementStat(string id, float delta) => Call(Op.AddFloat, id, delta);
    public static bool ShowDebug(bool visible) => Call(Op.Overlay, value: visible ? 1 : 0);
    public static void Sync() { Call(Op.Sync); Pump(); }
    public static void Store() { Call(Op.Store); Pump(); }

    private static bool Bind(Session session)
    {
        string user = session.Backend.User ?? "";
        return user == session.User || Call(Op.Bind, user);
    }

    private static void Frame(float dt) => Pump();

    private static void Finish(ulong token, AchievementReply reply)
    {
        if (reply.Rows == null) { Call(Op.Finish, value: (int)reply.Outcome, token: token); return; }
        using var buffer = new MemoryStream();
        using (var json = new Utf8JsonWriter(buffer))
        {
            json.WriteStartArray();
            foreach (var row in reply.Rows)
            {
                if (string.IsNullOrEmpty(row.Name) || !double.IsFinite(row.Value) || row.UnlockedUtc < 0)
                { Call(Op.Finish, value: (int)AchievementOutcome.Retry, token: token); return; }
                json.WriteStartArray();
                json.WriteStringValue(row.Name);
                json.WriteNumberValue(row.Value);
                json.WriteNumberValue(row.UnlockedUtc);
                json.WriteEndArray();
            }
            json.WriteEndArray();
        }
        Call(Op.Finish, Encoding.UTF8.GetString(buffer.GetBuffer(), 0, (int)buffer.Length), (int)reply.Outcome, token);
    }

    /// <summary>Poll the signed-in user and dispatch platform completions on the game thread. The player runs this each frame.</summary>
    public static void Pump()
    {
        if (_session is not Session s || s.Pumping) return;
        s.Pumping = true;
        bool reload = s.Backend.Poll();
        if (Bind(s) && _session == s)
        {
            if (reload) Call(Op.Sync);
            for (int i = 0; i < 128 && _session == s; ++i)
            {
                if (s.Replies.TryDequeue(out var result)) { Finish(result.Token, result.Reply); continue; }
                if (s.Backend.Platform == AchievementPlatform.Local || s.User.Length == 0) break;
                string json = Read(Op.Next);
                if (json.Length == 0) break;
                using var doc = JsonDocument.Parse(json);
                var row = doc.RootElement;
                ulong token = row[1].GetUInt64();
                var kind = (AchievementRequestKind)row[0].GetInt32();
                var request = new AchievementRequest(kind, row[2].GetString()!, row[3].GetDouble(), row[4].GetInt32());
                s.Backend.Begin(request, kind == AchievementRequestKind.Load ? Snapshot().Entries : [],
                    reply => s.Replies.Enqueue((token, reply)));
            }
        }
        s.Pumping = false;
    }
}
