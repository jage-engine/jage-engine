using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text.Json;
using System.Text.Json.Serialization.Metadata;
using System.Threading.Tasks;

namespace Jage.Framework;

public enum StorageKind { Desktop, Steam, Web, ICloud, Android, PlayGames }
public enum StorageVersion { Local, Backup, Remote }
public enum SyncState { LocalOnly, Syncing, Synced, Offline, Conflict }
public readonly record struct StorageSpace(long Free, long Quota, long Used)
{
    public long Available => Quota < 0 ? Free : Free < 0 ? Math.Max(0, Quota - Used) : Math.Min(Free, Math.Max(0, Quota - Used));
}

public readonly record struct StorageCapabilities(bool Cloud, bool SupportsRemoteRead, bool PersistsAfterCommit, long MaxContainerBytes)
{
    public bool SupportsBackgroundCommits { get; init; }
}

public readonly record struct StorageBudget(long Writes, long Bytes, int CallsPerMinute, long BytesPerMinute, int WindowSeconds,
    double AutomaticShare, bool HasUnpersistedChanges);

public sealed record StorageMetadata(IReadOnlyDictionary<string, string> Fields, byte[] Icon)
{
    internal static StorageMetadata Read(JsonElement value)
    {
        var fields = new Dictionary<string, string>();
        foreach (var pair in value.GetProperty("fields").EnumerateObject()) fields.Add(pair.Name, pair.Value.GetString()!);
        var icon = new List<byte>();
        foreach (var item in value.GetProperty("icon").EnumerateArray()) icon.Add(item.GetByte());
        return new(fields, icon.ToArray());
    }
}

public sealed record StorageInfo(StorageMetadata Metadata, long Bytes, long ModifiedNs, IReadOnlyDictionary<string, long> Blobs);

/// <summary>A storage handle bound to the account that was active when Current was read.</summary>
public sealed class PlatformStorage
{
    public string User { get; }
    public StorageKind Kind { get; }
    private PlatformStorage(string user, StorageKind kind) { User = user; Kind = kind; }
    public static PlatformStorage Current
    {
        get
        {
            var data = PlatformBridge.Query("storage");
            return data.ValueKind == JsonValueKind.Object
                ? new(data.GetProperty("user").GetString()!, (StorageKind)data.GetProperty("kind").GetInt32()) : new("", default);
        }
    }

    public static IReadOnlyList<PlatformStorage> Users
    {
        get
        {
            var result = new List<PlatformStorage>();
            var data = PlatformBridge.Query("storageUsers");
            if (data.ValueKind != JsonValueKind.Object) return result;
            var kind = (StorageKind)data.GetProperty("kind").GetInt32();
            foreach (var id in data.GetProperty("users").EnumerateArray()) result.Add(new(id.GetString()!, kind));
            return result;
        }
    }

    public StorageCapabilities Capabilities
    {
        get
        {
            var data = PlatformBridge.Query("capabilities", w => Target(w));
            return data.ValueKind == JsonValueKind.Object
                ? new(data.GetProperty("cloud").GetBoolean(), data.GetProperty("remote").GetBoolean(),
                    data.GetProperty("persist").GetBoolean(), data.GetProperty("max").GetInt64())
                    { SupportsBackgroundCommits = data.TryGetProperty("background", out var value) && value.GetBoolean() } : default;
        }
    }

    public static bool IsValidName(string name) =>
        PlatformBridge.Send("validName", w => w.WriteString("name", name)) == PlatformResult.Ok;
    public event Action<string>? ConflictDetected;
    public event Action<string>? ExternalChange;

    public PlatformResult Sync(out SyncState state)
    {
        state = SyncState.Offline;
        var status = PlatformBridge.Call("sync", out var data, w => Target(w));
        if (status != PlatformResult.Ok) return status;
        using var doc = JsonDocument.Parse(data);
        var row = doc.RootElement;
        state = (SyncState)row.GetProperty("state").GetInt32();
        foreach (var id in row.GetProperty("conflicts").EnumerateArray()) ConflictDetected?.Invoke(id.GetString()!);
        foreach (var id in row.GetProperty("changes").EnumerateArray()) ExternalChange?.Invoke(id.GetString()!);
        return status;
    }

    private void Target(Utf8JsonWriter w, string name = "", string blob = "", StorageVersion side = StorageVersion.Local)
    {
        w.WriteString("user", User);
        w.WriteNumber("backend", (int)Kind);
        w.WriteString("name", name);
        w.WriteString("blob", blob);
        w.WriteNumber("side", (int)side);
    }

    public PlatformResult Read(string container, string blob, out byte[] data, StorageVersion side = StorageVersion.Local) =>
        PlatformBridge.Call("read", out data, w => Target(w, container, blob, side));
    public PlatformResult Write(string container, string blob, ReadOnlySpan<byte> data, bool automatic = false) =>
        PlatformBridge.Call("write", out _, w => { Target(w, container, blob); w.WriteBoolean("automatic", automatic); }, data);
    public PlatformResult Delete(string container, string blob) => string.IsNullOrEmpty(blob) ? PlatformResult.InvalidName :
        PlatformBridge.Send("delete", w => Target(w, container, blob));
    public PlatformResult DeleteContainer(string container) => PlatformBridge.Send("delete", w => Target(w, container));
    public PlatformResult Resolve(string container, StorageVersion side) =>
        PlatformBridge.Send("resolve", w => Target(w, container, side: side));
    public PlatformResult Persist() => PlatformBridge.Send("persist", w => Target(w));

    /// <summary>Atomically apply all changes. A null value deletes a blob. A merge replaces the entire conflicted container.</summary>
    public PlatformResult Commit(string container, IReadOnlyDictionary<string, byte[]?> changes, StorageMetadata? metadata = null,
        bool merge = false, bool create = true, bool automatic = false) =>
        Submit(container, changes, metadata, merge, create, automatic, 0);

    private static long nextCommit;
    private static readonly Dictionary<long, TaskCompletionSource<PlatformResult>> pending = new();

    internal static void Complete(long id, PlatformResult result)
    {
        if (pending.Remove(id, out var source)) source.SetResult(result);
    }

    internal static void CloseRequests()
    {
        foreach (var source in pending.Values) source.SetResult(PlatformResult.Closed);
        pending.Clear();
    }

    /// <summary>Snapshot an autosave now. Await the result or poll IsCompleted on a subsequent frame. Never block the frame on the task.</summary>
    public Task<PlatformResult> CommitAsync(string container, IReadOnlyDictionary<string, byte[]?> changes, StorageMetadata? metadata = null,
        bool merge = false, bool create = true, bool automatic = false)
    {
        var source = new TaskCompletionSource<PlatformResult>(TaskCreationOptions.RunContinuationsAsynchronously);
        long id = ++nextCommit;
        pending.Add(id, source);
        var status = Submit(container, changes, metadata, merge, create, automatic, id);
        if (status != PlatformResult.Ok) Complete(id, status);
        return source.Task;
    }

    private PlatformResult Submit(string container, IReadOnlyDictionary<string, byte[]?> changes, StorageMetadata? metadata,
        bool merge, bool create, bool automatic, long id)
    {
        byte[]? first = null;
        using var buffer = new MemoryStream();
        void Append(byte[] bytes)
        {
            if (bytes.Length == 0) return;
            if (first == null) { first = bytes; return; }
            if (buffer.Length == 0) buffer.Write(first);
            buffer.Write(bytes);
        }
        var lengths = new Dictionary<string, int?>();
        foreach (var pair in changes)
        {
            lengths.Add(pair.Key, pair.Value?.Length);
            if (pair.Value != null) Append(pair.Value);
        }
        if (metadata != null) Append(metadata.Icon);
        return PlatformBridge.Call(id == 0 ? "commit" : "commitAsync", out _, w => {
            if (id != 0) w.WriteNumber("id", id);
            Target(w, container);
            w.WriteBoolean("merge", merge);
            w.WriteBoolean("create", create);
            w.WriteBoolean("automatic", automatic);
            w.WriteStartObject("changes");
            foreach (var pair in lengths)
                if (pair.Value is int n) w.WriteNumber(pair.Key, n); else w.WriteNull(pair.Key);
            w.WriteEndObject();
            if (metadata != null)
            {
                w.WriteStartObject("fields");
                foreach (var field in metadata.Fields) w.WriteString(field.Key, field.Value);
                w.WriteEndObject();
            }
        }, buffer.Length == 0 ? first.AsSpan() : buffer.GetBuffer().AsSpan(0, (int)buffer.Length));
    }

    public PlatformResult List(out string[] names, bool conflictsOnly = false)
    {
        names = [];
        var status = PlatformBridge.Call(conflictsOnly ? "conflicts" : "list", out var data, w => Target(w));
        if (status != PlatformResult.Ok) return status;
        using var doc = JsonDocument.Parse(data);
        var result = new List<string>();
        foreach (var item in doc.RootElement.EnumerateArray()) result.Add(item.GetString()!);
        names = result.ToArray();
        return status;
    }

    public PlatformResult Info(string container, out StorageInfo? info, StorageVersion side = StorageVersion.Local)
    {
        info = null;
        var status = PlatformBridge.Call("info", out var data, w => Target(w, container, side: side));
        if (status != PlatformResult.Ok) return status;
        using var doc = JsonDocument.Parse(data);
        var row = doc.RootElement;
        var blobs = new Dictionary<string, long>();
        foreach (var item in row.GetProperty("blobs").EnumerateObject()) blobs.Add(item.Name, item.Value.GetInt64());
        info = new(StorageMetadata.Read(row.GetProperty("metadata")), row.GetProperty("bytes").GetInt64(), row.GetProperty("time").GetInt64(), blobs);
        return status;
    }

    public SyncState State(string container = "")
    {
        var value = PlatformBridge.Query("state", w => Target(w, container));
        return value.ValueKind == JsonValueKind.Number ? (SyncState)value.GetInt32() : SyncState.Offline;
    }

    public StorageSpace Space
    {
        get
        {
            var value = PlatformBridge.Query("space", w => Target(w));
            return value.ValueKind == JsonValueKind.Object
                ? new(value.GetProperty("free").GetInt64(), value.GetProperty("quota").GetInt64(), value.GetProperty("used").GetInt64())
                : new(-1, -1, 0);
        }
    }

    public StorageBudget Budget
    {
        get
        {
            var value = PlatformBridge.Query("budget", w => Target(w));
            if (value.ValueKind != JsonValueKind.Object) return default;
            return new(value.GetProperty("writes").GetInt64(), value.GetProperty("bytes").GetInt64(),
                value.GetProperty("calls").GetInt32(), value.GetProperty("size").GetInt64(),
                value.GetProperty("seconds").GetInt32(), value.GetProperty("automatic").GetDouble(), value.GetProperty("dirty").GetBoolean());
        }
    }
}

/// <summary>Load before use. Save writes the primary user's typed values as a single transaction.</summary>
public sealed class PlatformKeyValueStore
{
    public static PlatformKeyValueStore Current { get; } = new();
    private PlatformKeyValueStore() { }
    public PlatformResult Load() => PlatformBridge.Send("loadKeys");
    public PlatformResult Save() => PlatformBridge.Send("saveKeys");
    public PlatformResult Erase() => PlatformBridge.Send("eraseKeys");
    private static bool Flag(string key) => PlatformBridge.Query("keyState") is { ValueKind: JsonValueKind.Object } state && state.GetProperty(key).GetBoolean();
    public bool IsStale => Flag("stale");
    public bool IsReadOnly => Flag("readOnly");
    public bool IsDirty => Flag("dirty");
    public bool DeleteKey(string key) => PlatformBridge.Send("removeKey", w => w.WriteString("name", key)) == PlatformResult.Ok;
    private static JsonElement Get(string key) => PlatformBridge.Query("getKey", w => w.WriteString("name", key));
    public bool HasKey(string key) => Get(key).ValueKind != JsonValueKind.Undefined;
    private static bool Set(string key, Action<Utf8JsonWriter> write) => PlatformBridge.Send("setKey", w => {
        w.WriteString("name", key);
        w.WritePropertyName("value");
        write(w);
    }) == PlatformResult.Ok;

    public bool SetInt(string key, int value) => Set(key, w => w.WriteNumberValue(value));
    public bool SetBool(string key, bool value) => Set(key, w => w.WriteBooleanValue(value));
    public bool SetString(string key, string? value) => Set(key, w => w.WriteStringValue(value ?? ""));
    public bool SetFloat(string key, float value) => Set(key, w => {
        w.WriteStartObject();
        w.WriteString("float", value.ToString("R", CultureInfo.InvariantCulture));
        w.WriteEndObject();
    });
    public bool SetJson(string key, JsonElement value) => Set(key, w => {
        w.WriteStartObject();
        w.WritePropertyName("json");
        value.WriteTo(w);
        w.WriteEndObject();
    });
    public bool SetObject<T>(string key, T value, JsonTypeInfo<T> type) =>
        value != null && SetJson(key, JsonSerializer.SerializeToElement(value, type));
    public int GetInt(string key, int fallback = 0) => Get(key) is { ValueKind: JsonValueKind.Number } number && number.TryGetInt32(out int n) ? n : fallback;
    public bool GetBool(string key, bool fallback = false) => Get(key).ValueKind switch
    {
        JsonValueKind.True => true, JsonValueKind.False => false, _ => fallback
    };
    public string GetString(string key, string fallback = "") => Get(key) is { ValueKind: JsonValueKind.String } text ? text.GetString()! : fallback;
    public float GetFloat(string key, float fallback = 0) => Get(key) is { ValueKind: JsonValueKind.Object } obj &&
        obj.TryGetProperty("float", out var text) && text.ValueKind == JsonValueKind.String &&
        float.TryParse(text.GetString(), CultureInfo.InvariantCulture, out float value) ? value : fallback;
    public JsonElement GetJson(string key) => Get(key) is { ValueKind: JsonValueKind.Object } obj &&
        obj.TryGetProperty("json", out var value) ? value : default;
    public T? GetObject<T>(string key, JsonTypeInfo<T> type) => GetJson(key) is { ValueKind: not JsonValueKind.Undefined } value
        ? value.Deserialize(type) : default;
}
