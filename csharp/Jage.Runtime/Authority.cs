// source: eastlake2026, own, manual 27 "Server authority"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using Jage.Native;

namespace Jage
{
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class LedgerAttribute(string name) : Attribute { public string Name { get; } = name; }
    public enum CheckKind { Protocol, Movement, Teleport, Rate, Cooldown, Reach, LineOfSight, Ledger, Game, Provider, Report }
    public readonly record struct CheckResult(bool Passed, double Measured, double Limit)
    {
        public static CheckResult Pass => new(true, 0, 0);
    }
    public readonly unsafe ref struct CheckContext
    {
        private readonly void* _handle;
        public readonly Entity Connection, Sender;
        public readonly uint Tick, ViewTick;
        internal CheckContext(void* handle, ulong* ids)
        {
            _handle = handle;
            Connection = new(ids[0]); Sender = new(ids[1]); Tick = (uint)ids[2]; ViewTick = (uint)ids[3];
        }
        public CheckResult Fail(double measured, double limit) => new(false, measured, limit);
        public double Distance(Entity a, Entity b)
        {
            double value = double.PositiveInfinity;
            Engine.Api->authority_query(_handle, 1, a.Id, b.Id, &value);
            return value;
        }
        public bool LineOfSight(Entity a, Entity b)
        {
            double value;
            return Engine.Api->authority_query(_handle, 2, a.Id, b.Id, &value) != 0;
        }
        public bool PositionAt(Entity e, out Vec3 position)
        {
            double* p = stackalloc double[3];
            bool ok = Engine.Api->authority_query(_handle, 0, e.Id, 0, p) != 0;
            position = ok ? new((float)p[0], (float)p[1], (float)p[2]) : default;
            return ok;
        }
    }
    public delegate CheckResult EventCheck<T>(in CheckContext context, in T value) where T : unmanaged, IEvent;

    public static unsafe class Authority
    {
        private delegate CheckResult Handler(in CheckContext context, void* value);
        private sealed record Entry(World World, ulong Type, ulong Id, Delegate Game, uint Size, Handler Run);
        private static readonly Dictionary<nint, Entry> Checks = new();
        private static nint _serial;
        private static ulong Id(World w, string name, CheckKind kind)
        {
            if (!Engine.Attached || w.Handle == null) return 0;
            using var n = new Utf8(name, stackalloc byte[192]);
            return Engine.Api->authority_declare(w.Checked, n.Ptr, n.Length, (uint)kind);
        }
        public static bool Declare(World world, string name, CheckKind kind) => Id(world, name, kind) != 0;
        public static bool Declare(string name, CheckKind kind) => Declare(NetWorlds.Server, name, kind);
        public static bool Check<T>(string name, [CalledPerEvent] EventCheck<T> check) where T : unmanaged, IEvent => Check(NetWorlds.Server, name, check);
        public static bool Check<T>(World world, string name, [CalledPerEvent] EventCheck<T> check) where T : unmanaged, IEvent
        {
            if (!world.IsServer()) return false;
            ulong id = Hash(name);
            nint key = ++_serial;
            if (Engine.Api->authority_event_check(world.Checked, T.TypeHash, id, &Invoke, (void*)key) == 0) return false;
            foreach (var old in Checks)
                if (old.Value.World == world && old.Value.Type == T.TypeHash && old.Value.Id == id) Checks.Remove(old.Key);
            Checks[key] = new(world, T.TypeHash, id, check, (uint)sizeof(T), (in CheckContext c, void* p) => check(in c, in *(T*)p));
            return true;
        }
        internal static ulong Hash(string s)
        {
            ulong h = 14695981039346656037;
            foreach (var b in Encoding.UTF8.GetBytes(s)) h = unchecked((h ^ b) * 1099511628211);
            return h;
        }
        [UnmanagedCallersOnly]
        private static int Invoke(void* user, void* ptr, ulong* ids, void* value, uint size, double* result)
        {
            if (!Checks.TryGetValue((nint)user, out var entry) || entry.Size != size) return -1;
            try
            {
                var ctx = new CheckContext(ptr, ids);
                var r = entry.Run(in ctx, value);
                result[0] = r.Measured; result[1] = r.Limit;
                return r.Passed ? 1 : 0;
            }
            catch (Exception) { return -1; }
        }
        internal static void Forget(World world)
        {
            foreach (var pair in Checks) if (pair.Value.World == world) Checks.Remove(pair.Key);
        }
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            foreach (var pair in Checks)
            {
                var e = pair.Value;
                if (owner != null && !GameHandlers.Owns(owner, e.Game)) continue;
                if (Engine.Attached && e.World.IsValid) Engine.Api->authority_event_check(e.World.Checked, e.Type, e.Id, null, null);
                Checks.Remove(pair.Key);
            }
            AntiCheat.DropGameHandlers(owner);
        }
        public static bool Report(World world, Entity connection, string name, double measured, double limit, ulong detail = 0)
            => world.IsServer() && Engine.Api->authority_report(world.Checked, connection.Id, Hash(name), measured, limit, detail) != 0;
        public static bool ReportPlayer(World world, Entity reporter, Entity target, ulong category, string text)
        {
            using var t = new Utf8(text, stackalloc byte[256]);
            return world.IsServer() && Engine.Api->authority_report_player(world.Checked, reporter.Id, target.Id, category, t.Ptr, t.Length) != 0;
        }
        public static bool Allow(World world, Entity entity, CheckKind kind, uint ticks)
            => world.IsServer() && Engine.Api->authority_allow(world.Checked, entity.Id, (uint)kind, ticks) != 0;
        public static uint Score(World world, Entity connection) => world.IsServer() ? Engine.Api->authority_score(world.Checked, connection.Id) : 0;
        public static bool Mint(World world, string name, long amount) => Book(world, name, amount, 0);
        public static bool Burn(World world, string name, long amount) => Book(world, name, amount, 1);
        private static bool Book(World world, string name, long amount, uint burn)
        {
            using var n = new Utf8(name, stackalloc byte[128]);
            return world.IsServer() && Engine.Api->authority_ledger(world.Checked, n.Ptr, n.Length, amount, burn) != 0;
        }
        public static bool SetPolicy(World world, string json)
        {
            using var t = new Utf8(json, stackalloc byte[512]);
            return world.IsServer() && Engine.Api->authority_set_policy(world.Checked, t.Ptr, t.Length) != 0;
        }
        public static string Policy(World world) => Snapshot(world, Engine.Api->authority_policy_snapshot);
        public static string Violations(World world) => Snapshot(world, Engine.Api->authority_violations_snapshot);
        internal static string Snapshot(World world, delegate* unmanaged<JageWorld*, byte*, uint, uint> read)
        {
            if (!world.IsValid || read == null) return "";
            uint n = read(world.Checked, null, 0);
            if (n == 0) return "";
            byte[] data = new byte[n];
            fixed (byte* p = data) return read(world.Checked, p, n) == n ? Encoding.UTF8.GetString(data) : "";
        }
    }

    public enum Integrity { Unknown, Protected, Unprotected, Violated }
    public enum PeerAction { None, Kick, BanTemporary }
    public readonly record struct PeerIdentity(uint Connection, ulong Account, ulong Character, string Subject, string Address, bool UnprotectedPlatform);
    public readonly record struct LocalIntegrity(Integrity State, uint Reason, string Text);
    public interface IAntiCheatProvider
    {
        string Name { get; }
        string Version { get; }
        bool Client { get; }
        bool Server { get; }
        bool BeginClient(AntiCheatHost host, string subject);
        void EndClient();
        bool BeginServer(AntiCheatHost host, string name);
        void EndServer();
        void RegisterPeer(PeerIdentity peer);
        void UnregisterPeer(uint connection);
        void Receive(uint connection, ReadOnlySpan<byte> message);
        void ReceiveFrom(AntiCheatHost host, uint connection, ReadOnlySpan<byte> message) => Receive(connection, message);
        void Tick(uint tick);
        void Forward(JsonElement violation);
        void Sanction(uint connection, PeerAction action, uint seconds, string reason);
    }
    public sealed unsafe class AntiCheatHost
    {
        internal void* Handle;
        internal AntiCheatHost(void* ptr) { Handle = ptr; }
        public bool Send(uint connection, ReadOnlySpan<byte> bytes)
        {
            fixed (byte* p = bytes) return Handle != null && Engine.Api->anticheat_send(Handle, connection, p, (uint)bytes.Length) != 0;
        }
        public void LocalState(Integrity state, uint reason, string text)
        {
            using var t = new Utf8(text, stackalloc byte[256]);
            if (Handle == null) return;
            AntiCheat.Local = new(state, reason, text);
            Engine.Api->anticheat_local_state(Handle, (uint)state, reason, t.Ptr, t.Length);
        }
        public void PeerState(uint connection, Integrity state)
        {
            if (Handle != null) Engine.Api->anticheat_peer_state(Handle, connection, (uint)state);
        }
        public void Request(uint connection, PeerAction action, uint reason, string text)
        {
            using var t = new Utf8(text, stackalloc byte[256]);
            if (Handle != null) Engine.Api->anticheat_peer_action(Handle, connection, (uint)action, reason, t.Ptr, t.Length);
        }
    }
    public static unsafe class AntiCheat
    {
        private sealed class Registration(IAntiCheatProvider provider)
        {
            internal readonly IAntiCheatProvider Provider = provider;
            internal readonly Dictionary<nint, AntiCheatHost> Hosts = new();
        }
        private static readonly Dictionary<nint, Registration> Entries = new();
        private static nint _serial;
        public static LocalIntegrity Local { get; internal set; } = new(Integrity.Unknown, 0, "");
        public static string Providers(World world) => Authority.Snapshot(world, Engine.Api->anticheat_info_snapshot);
        public static bool Register(IAntiCheatProvider provider)
        {
            if (!Engine.Attached) return false;
            using var name = new Utf8(provider.Name, stackalloc byte[128]);
            using var version = new Utf8(provider.Version, stackalloc byte[128]);
            uint roles = (provider.Client ? 1u : 0u) | (provider.Server ? 2u : 0u);
            nint key = ++_serial;
            Entries.Add(key, new(provider));
            if (Engine.Api->anticheat_register(name.Ptr, name.Length, version.Ptr, version.Length, roles, &Dispatch, (void*)key) != 0) return true;
            Entries.Remove(key);
            return false;
        }
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            foreach (var pair in Entries)
            {
                var p = pair.Value.Provider;
                if (owner != null && AssemblyLoadContext.GetLoadContext(p.GetType().Assembly) != owner) continue;
                using var name = new Utf8(p.Name, Span<byte>.Empty);
                if (Engine.Attached) Engine.Api->anticheat_register(name.Ptr, name.Length, null, 0, 0, null, (void*)pair.Key);
                Entries.Remove(pair.Key);
            }
        }
        [UnmanagedCallersOnly]
        private static int Dispatch(void* user, uint op, void* host, uint id, byte* ptr, uint size)
        {
            if (!Entries.TryGetValue((nint)user, out var entry)) return 0;
            var p = entry.Provider;
            var bytes = new ReadOnlySpan<byte>(ptr, (int)size);
            try
            {
                switch (op)
                {
                    case 1:
                    case 3:
                        var bound = new AntiCheatHost(host);
                        bool started = false;
                        try
                        {
                            string name = Encoding.UTF8.GetString(bytes);
                            started = op == 1 ? p.BeginClient(bound, name) : p.BeginServer(bound, name);
                            if (started) entry.Hosts.Add((nint)host, bound);
                            return started ? 1 : 0;
                        }
                        finally { if (!started) bound.Handle = null; }
                    case 2:
                    case 4:
                        if (entry.Hosts.Remove((nint)host, out var closing)) closing.Handle = null;
                        if (op == 2) { Local = new(Integrity.Unknown, 0, ""); p.EndClient(); }
                        else p.EndServer();
                        break;
                    case 5:
                        using (var doc = JsonDocument.Parse(bytes.ToArray()))
                        {
                            var v = doc.RootElement;
                            p.RegisterPeer(new(id, v.GetProperty("account").GetUInt64(), v.GetProperty("character").GetUInt64(),
                                v.GetProperty("subject").GetString()!, v.GetProperty("address").GetString()!, v.GetProperty("unprotectedPlatform").GetBoolean()));
                        }
                        break;
                    case 6: p.UnregisterPeer(id); break;
                    case 7: p.ReceiveFrom(entry.Hosts[(nint)host], id, bytes); break;
                    case 8: p.Tick(id); break;
                    case 9: using (var doc = JsonDocument.Parse(bytes.ToArray())) p.Forward(doc.RootElement.Clone()); break;
                    case 10:
                        using (var doc = JsonDocument.Parse(bytes.ToArray()))
                        {
                            var v = doc.RootElement;
                            p.Sanction(id, (PeerAction)v.GetProperty("action").GetInt32(), v.GetProperty("seconds").GetUInt32(), v.GetProperty("reason").GetString()!);
                        }
                        break;
                    default: return 0;
                }
                return 1;
            }
            catch (Exception) { Log.Error("net", "Anti-cheat provider callback failed"); return 0; }
        }
    }
}
