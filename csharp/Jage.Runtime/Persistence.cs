// source: own, manual 33 "C# surface"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text;
using System.Text.Json;
using Jage.Native;

namespace Jage
{
    // Persistence (chapter 33): the durable key-value store, save records and slots, content releases.
    internal static unsafe class PersistAbi
    {
        public static string Call([CalledInline] Func<IntPtr, uint> fill)
        {
            byte* data = null;
            uint n = fill((IntPtr)(&data));
            return NativeText.Take(data, n);
        }

        /// <summary>A row without a snapshot form (updates_request): the caller's buffer, a larger one when the answer did not fit</summary>
        public static string CallCopy([CalledInline] Func<IntPtr, uint, uint> fill)
        {
            byte* b = stackalloc byte[4096];
            uint n = fill((IntPtr)b, 4096);
            if (n <= 4096) return Encoding.UTF8.GetString(b, (int)n);
            byte[] big = new byte[n];
            fixed (byte* p = big) n = fill((IntPtr)p, n);
            return Encoding.UTF8.GetString(big, 0, (int)Math.Min(n, (uint)big.Length));
        }

        public static string Json([CalledInline] Action<Utf8JsonWriter> write)
        {
            var buffer = new System.IO.MemoryStream();
            using (var w = new Utf8JsonWriter(buffer)) { w.WriteStartObject(); write(w); w.WriteEndObject(); }
            return Encoding.UTF8.GetString(buffer.ToArray());
        }
    }

    /// <summary>A durable key-value store in a folder: every write is committed whole, a crash keeps the last commit (PlayerPrefs' successor).</summary>
    public sealed unsafe class KeyValueStore : IDisposable
    {
        internal ulong Handle { get; private set; }
        private readonly object _worldCommit = new();

        private KeyValueStore(ulong handle) { Handle = handle; }

        public static KeyValueStore? Open(string folder)
        {
            if (!Engine.Attached) return null;
            using var p = new Utf8(folder, stackalloc byte[512]);
            ulong h = Engine.Api->kv_open(p.Ptr, p.Length);
            return h == 0 ? null : new KeyValueStore(h);
        }

        public string? Get(string key)
        {
            using var k = new Utf8(key, stackalloc byte[256]);
            byte* data = null;
            long n = Engine.Api->kv_get_snapshot(Handle, k.Ptr, k.Length, &data);
            return n < 0 ? null : NativeText.Take(data, (uint)n);
        }

        public bool Set(string key, string value)
        {
            using var k = new Utf8(key, stackalloc byte[256]);
            using var v = new Utf8(value, stackalloc byte[1024]);
            return Engine.Api->kv_put(Handle, k.Ptr, k.Length, v.Ptr, v.Length) != 0;
        }

        public int GetInt(string key, int fallback = 0) => int.TryParse(Get(key), NumberStyles.Integer, CultureInfo.InvariantCulture, out int v) ? v : fallback;
        public float GetFloat(string key, float fallback = 0) => float.TryParse(Get(key), NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : fallback;
        public bool SetInt(string key, int value) => Set(key, value.ToString(CultureInfo.InvariantCulture));
        public bool SetFloat(string key, float value) => Set(key, value.ToString("R", CultureInfo.InvariantCulture));
        public bool Has(string key) => Get(key) != null;

        public bool Delete(string key)
        {
            using var k = new Utf8(key, stackalloc byte[256]);
            return Engine.Api->kv_erase(Handle, k.Ptr, k.Length) != 0;
        }

        /// <summary>Applies every operation of the batch in order as one durable commit: after a crash the store holds all of them or none.
        /// Any thread may call it, also with a world that Sessions.CaptureWorld put into the batch.</summary>
        public bool Commit(KeyValueBatch batch)
        {
            ArgumentNullException.ThrowIfNull(batch);
            if (!batch.HoldsWorld) return Write(batch);
            // no later capture may reach the store between this batch's check and its write
            lock (_worldCommit)
            {
                if (!batch.MayStore(this) || !Write(batch)) return false;
                batch.Stored(this);
                return true;
            }
        }

        private bool Write(KeyValueBatch batch)
        {
            int count = batch.Count;
            long size = batch.ByteCount();
            if (size < 0) return false;
            byte[] bytes = new byte[size];
            uint[] ops = new uint[3 * count];
            int at = 0;
            for (int i = 0; i < count; ++i)
            {
                (bool set, string key, string value) = batch.At(i);
                int keyLength = Encoding.UTF8.GetBytes(key, 0, key.Length, bytes, at);
                at += keyLength;
                int valueLength = set ? Encoding.UTF8.GetBytes(value, 0, value.Length, bytes, at) : 0;
                at += valueLength;
                ops[3 * i] = set ? Abi.JAGE_KV_SET : Abi.JAGE_KV_DELETE;
                ops[3 * i + 1] = (uint)keyLength;
                ops[3 * i + 2] = (uint)valueLength;
            }
            fixed (uint* o = ops)
            fixed (byte* b = bytes)
                return Engine.Api->kv_commit(Handle, o, (uint)count, b, (ulong)at) != 0;
        }

        public string[] Keys(string prefix = "")
        {
            string text = PersistAbi.Call(o => { using var p = new Utf8(prefix, stackalloc byte[256]); return Engine.Api->kv_keys_snapshot(Handle, p.Ptr, p.Length, (byte**)o); });
            return text.Split('\n', StringSplitOptions.RemoveEmptyEntries);
        }

        public void Dispose()
        {
            if (Handle != 0 && Engine.Attached) Engine.Api->kv_close(Handle);
            Handle = 0;
        }
    }

    /// <summary>The world of one hosted server in its Save store. It touches no engine memory: a commit may end on any thread, also after the server's world.</summary>
    internal sealed class WorldCaptures
    {
        internal readonly KeyValueStore Save;
        private ulong _stored;
        internal WorldCaptures(KeyValueStore save) => Save = save;
        // The last capture a commit stored: the next CaptureWorld hands it to the engine.
        internal ulong Stored { get => System.Threading.Volatile.Read(ref _stored); set => System.Threading.Volatile.Write(ref _stored, value); }
    }

    /// <summary>Writes for one KeyValueStore.Commit, kept in managed memory until then: a crash before the commit leaves the store as it was.</summary>
    public sealed unsafe class KeyValueBatch
    {
        private readonly List<(bool Set, string Key, string Value, WorldCaptures? World)> _ops = new();
        private readonly List<(WorldCaptures World, ulong Number)> _captures = new();

        public int Count => _ops.Count;

        public KeyValueBatch Set(string key, string value) { _ops.Add((true, key ?? "", value ?? "", null)); return this; }
        public KeyValueBatch SetInt(string key, int value) => Set(key, value.ToString(CultureInfo.InvariantCulture));
        public KeyValueBatch SetFloat(string key, float value) => Set(key, value.ToString("R", CultureInfo.InvariantCulture));
        public KeyValueBatch Delete(string key) { _ops.Add((false, key ?? "", "", null)); return this; }
        public void Clear()
        {
            _ops.Clear();
            _captures.Clear();
        }

        internal bool HoldsWorld => _captures.Count != 0;

        // Sessions.CaptureWorld: a server's newer capture takes the place of its older one, which it holds as far as no commit stored it.
        internal void Capture(WorldCaptures world, ulong number)
        {
            _ops.RemoveAll(o => o.World == world);
            _captures.RemoveAll(c => c.World == world);
            _captures.Add((world, number));
        }

        internal void Captured(WorldCaptures world, bool set, string key, string value) => _ops.Add((set, key, value, world));

        internal bool MayStore(KeyValueStore store)
        {
            foreach ((WorldCaptures world, ulong number) in _captures)
                if (world.Save == store && number < world.Stored)
                {
                    Log.Error("persist", "Commit: the store holds a later capture of the world than this batch, which would take it back");
                    return false;
                }
            return true;
        }

        internal void Stored(KeyValueStore store)
        {
            foreach ((WorldCaptures world, ulong number) in _captures)
                if (world.Save == store) world.Stored = number;
        }

        internal (bool Set, string Key, string Value) At(int index) => (_ops[index].Set, _ops[index].Key, _ops[index].Value);

        // The UTF-8 bytes of every key and value, -1 past the 1 GiB one commit may hold (9 bytes of framing per operation counted).
        internal long ByteCount()
        {
            long n = 0, framed = 0;
            foreach (var op in _ops)
            {
                long one = Encoding.UTF8.GetByteCount(op.Key) + Encoding.UTF8.GetByteCount(op.Value);
                n += one;
                framed += one + 9;
                if (framed > MaxCommitBytes) return -1;
            }
            return n;
        }

        internal const long MaxCommitBytes = 1L << 30;
    }

    /// <summary>Save records: an entity's persistent components with their schema versions, migrated forward when they load.</summary>
    public static unsafe class SaveRecords
    {
        public static string Capture(World world, Entity entity) =>
            PersistAbi.Call(o => Engine.Api->save_capture_snapshot(world.Checked, entity.Id, (byte**)o));

        public static bool Apply(World world, Entity entity, string record)
        {
            using var r = new Utf8(record, stackalloc byte[1024]);
            return Engine.Api->save_apply(world.Checked, entity.Id, r.Ptr, r.Length) != 0;
        }
    }

    public enum SaveSlotKind { Manual, Autosave, Quicksave }
    public enum SaveResult { Saved, Refused, Queued, Delayed, Skipped, Conflict, Failed }

    public sealed class SaveSlotInfo
    {
        public SaveSlotKind Kind;
        public int Index;
        public bool IsEmpty;
        public long SavedUtc;
        public double Playtime;
        public string Title = "", Detail = "", Trigger = "", Build = "";
        public bool IsCompatible, HasBackup;
    }

    public sealed class SaveData
    {
        public List<string> Records = new();
        public string? Game;
        public string Title = "", Detail = "";
    }

    /// <summary>The save model of SilentFuture's game framework on a store: manual slots, the autosave ring, the quicksave, the guard, the write budget.</summary>
    public sealed unsafe class Saves
    {
        private readonly KeyValueStore _store;

        public Saves(KeyValueStore store, int manualSlots = 10, int autosaveSlots = 3, int gameSchema = 1, bool platformBudget = false)
        {
            _store = store;
            Request(w =>
            {
                w.WriteString("op", "options");
                w.WriteStartObject("options");
                w.WriteNumber("manual_slots", manualSlots);
                w.WriteNumber("autosave_slots", autosaveSlots);
                w.WriteNumber("game_schema", gameSchema);
                w.WriteBoolean("platform_budget", platformBudget);
                w.WriteEndObject();
            });
        }

        private JsonElement Request(Action<Utf8JsonWriter> body)
        {
            string req = PersistAbi.Json(w => { w.WriteNumber("store", _store.Handle); body(w); });
            string answer = PersistAbi.Call(o => { using var r = new Utf8(req, stackalloc byte[2048]); return Engine.Api->save_request_snapshot(r.Ptr, r.Length, (byte**)o); });
            using var doc = JsonDocument.Parse(answer.Length == 0 ? "{}" : answer);
            return doc.RootElement.Clone();
        }

        internal ulong StoreHandle => _store.Handle;

        internal static void WritePayload(Utf8JsonWriter w, SaveData data)
        {
            w.WriteStartObject("payload");
            w.WriteString("title", data.Title);
            w.WriteString("detail", data.Detail);
            if (data.Game != null) { w.WritePropertyName("game"); using var g = JsonDocument.Parse(data.Game); g.WriteTo(w); }
            w.WriteStartArray("entities");
            foreach (string r in data.Records) { using var d = JsonDocument.Parse(r); d.WriteTo(w); }
            w.WriteEndArray();
            w.WriteEndObject();
        }

        private static SaveResult ResultOf(JsonElement e) => e.TryGetProperty("result", out var r) ? r.GetString() switch
        {
            "saved" => SaveResult.Saved, "refused" => SaveResult.Refused, "queued" => SaveResult.Queued, "delayed" => SaveResult.Delayed,
            "skipped" => SaveResult.Skipped, "conflict" => SaveResult.Conflict, _ => SaveResult.Failed,
        } : SaveResult.Failed;

        public SaveResult Save(int manualSlot, SaveData data) => ResultOf(Request(w =>
        {
            w.WriteString("op", "save");
            w.WriteStartObject("slot"); w.WriteString("kind", "manual"); w.WriteNumber("index", manualSlot); w.WriteEndObject();
            WritePayload(w, data);
        }));

        public SaveResult Quicksave(SaveData data) => ResultOf(Request(w => { w.WriteString("op", "quicksave"); WritePayload(w, data); }));
        public SaveResult Autosave(SaveData data, string trigger = "requested") => ResultOf(Request(w => { w.WriteString("op", "autosave"); w.WriteString("trigger", trigger); WritePayload(w, data); }));

        public SaveData? Load(SaveSlotKind kind, int index)
        {
            var e = Request(w => { w.WriteString("op", "load"); w.WriteStartObject("slot"); w.WriteString("kind", KindText(kind)); w.WriteNumber("index", index); w.WriteEndObject(); });
            if (!e.TryGetProperty("ok", out var ok) || !ok.GetBoolean()) return null;
            return ReadPayload(e.GetProperty("payload"));
        }

        internal static SaveData ReadPayload(JsonElement p)
        {
            var data = new SaveData { Title = p.GetProperty("title").GetString() ?? "", Detail = p.GetProperty("detail").GetString() ?? "" };
            if (p.TryGetProperty("game", out var g) && g.ValueKind != JsonValueKind.Null) data.Game = g.GetRawText();
            foreach (var r in p.GetProperty("entities").EnumerateArray()) data.Records.Add(r.GetRawText());
            return data;
        }

        public List<SaveSlotInfo> List()
        {
            var e = Request(w => w.WriteString("op", "list"));
            var list = new List<SaveSlotInfo>();
            if (!e.TryGetProperty("slots", out var slots)) return list;
            foreach (var s in slots.EnumerateArray())
                list.Add(new SaveSlotInfo
                {
                    Kind = s.GetProperty("kind").GetString() switch { "autosave" => SaveSlotKind.Autosave, "quicksave" => SaveSlotKind.Quicksave, _ => SaveSlotKind.Manual },
                    Index = s.GetProperty("index").GetInt32(), IsEmpty = s.GetProperty("empty").GetBoolean(), SavedUtc = s.GetProperty("saved").GetInt64(),
                    Playtime = s.GetProperty("playtime").GetDouble(), Title = s.GetProperty("title").GetString() ?? "", Detail = s.GetProperty("detail").GetString() ?? "",
                    Trigger = s.GetProperty("trigger").GetString() ?? "", Build = s.GetProperty("build").GetString() ?? "",
                    IsCompatible = s.GetProperty("compatible").GetBoolean(), HasBackup = s.GetProperty("backup").GetBoolean(),
                });
            return list;
        }

        public bool Remove(SaveSlotKind kind, int index) =>
            Request(w => { w.WriteString("op", "remove"); w.WriteStartObject("slot"); w.WriteString("kind", KindText(kind)); w.WriteNumber("index", index); w.WriteEndObject(); }).GetProperty("ok").GetBoolean();

        /// <summary>A phase nothing should be saved in (loading, a cutscene): manual saves are refused with the reason, autosaves wait for its end.</summary>
        public IDisposable Guard(string reason)
        {
            long handle = Request(w => { w.WriteString("op", "guard"); w.WriteString("reason", reason); }).GetProperty("guard").GetInt64();
            return new GuardScope(this, handle);
        }

        /// <summary>Once per frame: queued autosaves run when the guard and the budget allow, and the interval autosave.</summary>
        public void Tick(double playtime) => Request(w => { w.WriteString("op", "tick"); w.WriteNumber("playtime", playtime); });

        private static string KindText(SaveSlotKind k) => k == SaveSlotKind.Autosave ? "autosave" : k == SaveSlotKind.Quicksave ? "quicksave" : "manual";

        private sealed class GuardScope : IDisposable
        {
            private readonly Saves _saves;
            private long _handle;
            public GuardScope(Saves saves, long handle) { _saves = saves; _handle = handle; }
            public void Dispose()
            {
                if (_handle == 0) return;
                long h = _handle;
                _handle = 0;
                _saves.Request(w => { w.WriteString("op", "guard"); w.WriteNumber("end", h); });
            }
        }
    }

    /// <summary>The player's content releases of its streamed world (manual 33, "Content patches on the client"): JSON answers with ok and error.</summary>
    public static unsafe class Updates
    {
        static string Request(string op)
        {
            if (!Engine.Attached) return "{\"ok\": false, \"error\": \"no engine\"}";
            string req = PersistAbi.Json(w => w.WriteString("op", op));
            return PersistAbi.CallCopy((o, c) => { using var r = new Utf8(req, stackalloc byte[64]); return Engine.Api->updates_request(r.Ptr, r.Length, (byte*)o, c); });
        }

        /// <summary>State, build, sequence, world version, the world's release and each chunk's release.</summary>
        public static string Status() => Request("status");
        /// <summary>The origin's newest release against the running one: its sequence, the paths it changes, the packages and bytes to fetch (reads the manifest).</summary>
        public static string Check() => Request("check");
        /// <summary>Fetches the origin's newest release on the content thread; the player mounts it and swaps the changed chunks between frames.</summary>
        public static string Apply() => Request("apply");
    }

    /// <summary>How a body reaches its next server (ZoneHandover.kind; manual 33, "Handover on the client"): the border rule, or one of game code's kinds.</summary>
    public enum ZoneHandoverKind : byte { Border = 0, Teleport = 1, Departure = 2, Resurrection = 3 }
}

namespace Jage.Components
{
    public partial struct ZoneHandover
    {
        /// <summary>the destination's connect token, the first 1024 bytes: NetWorlds.SwitchServer takes it</summary>
        public byte[] Token { get { Span<NetByte> b = bytes.AsSpan(); var t = new byte[Math.Min(b.Length, 1024)]; for (int i = 0; i < t.Length; i++) t[i] = b[i].value; return t; } }
        public string Endpoint { get { Span<NetByte> b = bytes.AsSpan(); return b.Length > 1024 ? NetText.Of(b.Slice(1024)) : ""; } }
        public string Zone => NetText.Of(zone.AsSpan());
        /// <summary>the graph chunk of a region-local pose, empty for an exterior one</summary>
        public string Chunk => NetText.Of(chunk.AsSpan());
    }

    public partial struct ZoneHandoverRefused
    {
        public string Zone => NetText.Of(zone.AsSpan());
        public string Service => NetText.Of(service.AsSpan());
    }

    internal static class NetText
    {
        internal static string Of(Span<NetByte> bytes)
        {
            var b = new byte[bytes.Length];
            for (int i = 0; i < b.Length; i++) b[i] = bytes[i].value;
            return System.Text.Encoding.UTF8.GetString(b);
        }
    }

    public partial struct ZoneDrainNotice
    {
        public readonly string Source => EngineMemory.Text(source) ?? "";
    }

    public partial struct ZoneRecord
    {
        /// <summary>the record's name in the store of a server that keeps world records; the same key finds the entity's record after a restart (manual 33, "Hosted server")</summary>
        public readonly string Key => EngineMemory.Text(key) ?? "";
        public static StringId Named(string text) => EngineMemory.Intern(text);
        public static ZoneRecord Of(string text) => new ZoneRecord { key = Named(text) };
    }

    public partial struct NetAdmission
    {
        /// <summary>the approval token a server burns at its backend: JAGE's transport checked the connect token, nothing is left to burn</summary>
        public readonly NetTicket Token => default;
    }
}
