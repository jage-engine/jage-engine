using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Jage.Native;

namespace Jage.Framework;

public enum PlatformResult
{
    Ok, NotFound, NotEnoughSpace, Corrupt, SignedOut, Busy, InvalidName, NotSupported,
    Conflict, IoFailure, NotPersisted, Cancelled, Closed, InvalidArgument
}
public enum ErrorKind { General, Network, Account, Storage, Entitlement, PlatformInit, Requirements, Content, Unexpected }
public sealed record PlatformUser(string Id, string Name, ulong Handle = 0);
public sealed record Entitlement(string Id, string Url = "", uint AppId = 0, bool RequireInstalled = true);

/// <summary>Input mode requested from a native handheld on-screen keyboard.</summary>
public enum TextInputMode { SingleLine = 0, MultiLine = 1, Password = 2 }

/// <summary>Parameters passed to a native on-screen keyboard provider.</summary>
public sealed record TextInputRequest(string Description, string Initial, TextInputMode Mode, uint MaxChars, int X, int Y, int Width, int Height);

/// <summary>Completion reply from a native on-screen keyboard provider.</summary>
public sealed record TextInputReply(bool Submitted, string Text);

/// <summary>Optional native on-screen keyboard provider for handheld sessions (such as Steamworks gamepad text input).</summary>
public interface ITextInputProvider
{
    bool IsHandheldSession { get; }
    bool ShowTextInput(TextInputRequest request);
    bool PollTextInput(out TextInputReply reply);
    void DismissTextInput() { }
}

/// <summary>Account-scoped archive operations. Replace publishes one complete version or leaves the old one intact.</summary>
public interface ICloudGateway
{
    PlatformUser? User { get; }
    SyncState State(string key);
    StorageSpace Space { get; }
    PlatformResult List(out string[] names);
    PlatformResult Read(string name, bool remote, out byte[] data);
    PlatformResult Replace(string name, byte[] data, StorageMetadata metadata, bool resolve);
    PlatformResult Delete(string name);
}

/// <summary>The jage-steam module supplies the live user, app checks, overlay and Remote Storage operations.</summary>
public interface ISteamPlatformGateway : ICloudGateway
{
    /// <summary>Opt in only if User, State, Read and Replace can run beside the frame without calling engine services.</summary>
    bool SupportsBackgroundCommits => false;
    uint GameId { get; }
    bool Installed(uint app);
    bool Subscribed(uint app);
    bool ShowOverlay(uint app);
    bool IsHandheldSession => false;
    bool ShowTextInput(TextInputRequest request) => false;
    bool PollTextInput(out TextInputReply reply) { reply = new(false, ""); return false; }
    void DismissTextInput() { }
}

/// <summary>The signed-in player and the saved games client with manual conflict resolution.</summary>
public interface IPlayGamesGateway : ICloudGateway
{
    PlatformResult Authenticate();
}

internal static class PlatformBridge
{
    private static Unit? _owner;
    private static bool _attached;
    internal static ICloudGateway? Gateway;
    internal static ITextInputProvider? TextInput;
    private enum Op : uint { User, Installed, Subscribed, Overlay, List, Read, Remote, Replace, Resolve, Delete, State, Space, Authenticate, AccountEvent, OwnershipEvent, Dismissed, Handheld, TextInputShow, TextInputPoll, TextInputDismiss, Committed }

    internal static byte[] Json(Action<Utf8JsonWriter> write)
    {
        using var buffer = new MemoryStream();
        using (var json = new Utf8JsonWriter(buffer)) write(json);
        return buffer.ToArray();
    }

    private static void Release()
    {
        if (_attached && Send("flush") is var status && status != PlatformResult.Ok)
            Log.Error("framework", $"Saving platform data on exit failed with {status}");
        PlatformStorage.CloseRequests();
        _attached = false;
        _owner = null;
        Gateway = null;
        TextInput = null;
        PlatformServices.Reset();
    }

    internal static unsafe PlatformResult Call(string op, out byte[] reply, Action<Utf8JsonWriter>? fields = null, ReadOnlySpan<byte> payload = default)
    {
        reply = [];
        if (!Engine.Attached) return PlatformResult.NotSupported;
        if (_owner == null && Unit.Creating is Unit owner)
        {
            _owner = owner;
            owner.Releasing += Release;
        }
        if (!_attached && op != "attach")
        {
            var attached = Call("attach", out _);
            if (attached != PlatformResult.Ok) return attached;
            _attached = true;
        }
        byte[] request = Json(w => {
            w.WriteStartObject();
            w.WriteString("op", op);
            fields?.Invoke(w);
            w.WriteEndObject();
        });
        fixed (byte* input = request, data = payload)
        {
            void* output = null;
            uint count = 0;
            int result = Engine.Api->framework_platform(input, (uint)request.Length, data, (uint)payload.Length, &Dispatch, &count, &output);
            reply = NativeData.Take<byte>(output, count);
            return result < 0 ? PlatformResult.NotSupported : (PlatformResult)result;
        }
    }

    internal static PlatformResult Send(string op, Action<Utf8JsonWriter>? fields = null) => Call(op, out _, fields);
    internal static JsonElement Query(string op, Action<Utf8JsonWriter>? fields = null)
    {
        if (Call(op, out var bytes, fields) != PlatformResult.Ok || bytes.Length == 0) return default;
        using var doc = JsonDocument.Parse(bytes);
        return doc.RootElement.Clone();
    }

    private static PlatformResult Run(Op op, string key, ReadOnlySpan<byte> data, out byte[] output)
    {
        output = [];
        if (op == Op.Committed)
        {
            PlatformStorage.Complete(long.Parse(key, CultureInfo.InvariantCulture), (PlatformResult)data[0]);
            return PlatformResult.Ok;
        }
        var gateway = Gateway;
        if (op == Op.AccountEvent)
        {
            using var doc = JsonDocument.Parse(key);
            var row = doc.RootElement;
            PlatformServices.UserEvent(row.GetProperty("event").GetInt32(), PlatformServices.User(row.GetProperty("user")));
            return PlatformResult.Ok;
        }
        if (op == Op.OwnershipEvent) { PlatformServices.Changed(); return PlatformResult.Ok; }
        if (op == Op.Dismissed) { PlatformServices.Dismissed(); return PlatformResult.Ok; }
        if (op == Op.Handheld)
        {
            bool handheld = TextInput != null ? TextInput.IsHandheldSession : gateway is ISteamPlatformGateway s && s.IsHandheldSession;
            return handheld ? PlatformResult.Ok : PlatformResult.NotFound;
        }
        if (op == Op.TextInputShow)
        {
            using var doc = JsonDocument.Parse(key);
            var root = doc.RootElement;
            var mode = (TextInputMode)root.GetProperty("mode").GetInt32();
            var req = new TextInputRequest(
                root.GetProperty("description").GetString() ?? "",
                mode == TextInputMode.Password ? "" : root.GetProperty("initial").GetString() ?? "",
                mode,
                (uint)Math.Max(1, root.GetProperty("maxChars").GetInt32()),
                root.GetProperty("x").GetInt32(),
                root.GetProperty("y").GetInt32(),
                root.GetProperty("width").GetInt32(),
                root.GetProperty("height").GetInt32());
            bool opened = TextInput != null ? TextInput.ShowTextInput(req) : gateway is ISteamPlatformGateway s && s.ShowTextInput(req);
            return opened ? PlatformResult.Ok : PlatformResult.NotSupported;
        }
        if (op == Op.TextInputPoll)
        {
            TextInputReply reply = new(false, "");
            bool done = TextInput != null ? TextInput.PollTextInput(out reply)
                : gateway is ISteamPlatformGateway s && s.PollTextInput(out reply);
            if (!done) return PlatformResult.NotFound;
            output = Json(w => {
                w.WriteStartObject();
                w.WriteBoolean("submitted", reply.Submitted);
                w.WriteString("text", reply.Submitted ? reply.Text ?? "" : "");
                w.WriteEndObject();
            });
            return PlatformResult.Ok;
        }
        if (op == Op.TextInputDismiss)
        {
            if (TextInput != null) TextInput.DismissTextInput();
            else if (gateway is ISteamPlatformGateway s) s.DismissTextInput();
            return PlatformResult.Ok;
        }
        if (gateway == null) return PlatformResult.NotSupported;
        switch (op)
        {
            case Op.User:
                var user = gateway.User;
                output = Json(w => {
                    w.WriteStartObject();
                    w.WriteString("id", user?.Id);
                    w.WriteString("name", user?.Name);
                    w.WriteNumber("handle", user?.Handle ?? 0);
                    w.WriteEndObject();
                });
                break;
            case Op.Installed:
            case Op.Subscribed:
            case Op.Overlay:
                if (gateway is not ISteamPlatformGateway steam || !uint.TryParse(key, CultureInfo.InvariantCulture, out uint app))
                    return PlatformResult.NotSupported;
                bool success = op == Op.Installed ? steam.Installed(app) : op == Op.Subscribed ? steam.Subscribed(app) : steam.ShowOverlay(app);
                return success ? PlatformResult.Ok : PlatformResult.NotFound;
            case Op.Authenticate:
                return gateway is IPlayGamesGateway play ? play.Authenticate() : PlatformResult.NotSupported;
            case Op.State:
                output = Json(w => w.WriteNumberValue((int)gateway.State(key)));
                break;
            case Op.Space:
                var space = gateway.Space;
                output = Json(w => {
                    w.WriteStartObject();
                    w.WriteNumber("free", space.Free);
                    w.WriteNumber("quota", space.Quota);
                    w.WriteNumber("used", space.Used);
                    w.WriteEndObject();
                });
                break;
            case Op.List:
                var status = gateway.List(out var names);
                if (status != PlatformResult.Ok) return status;
                output = Json(w => {
                    w.WriteStartArray();
                    foreach (var name in names) w.WriteStringValue(name);
                    w.WriteEndArray();
                });
                break;
            case Op.Read:
            case Op.Remote:
                return gateway.Read(key, op == Op.Remote, out output);
            case Op.Replace:
            case Op.Resolve:
                using (var doc = JsonDocument.Parse(key))
                {
                    var item = doc.RootElement;
                    return gateway.Replace(item.GetProperty("name").GetString()!, data.ToArray(),
                        StorageMetadata.Read(item.GetProperty("metadata")), op == Op.Resolve);
                }
            case Op.Delete: return gateway.Delete(key);
            default: return PlatformResult.NotSupported;
        }
        return PlatformResult.Ok;
    }

    [UnmanagedCallersOnly]
    private static unsafe int Dispatch(uint operation, byte* key, uint length, byte* bytes, uint size, uint* count, void** output)
    {
        try
        {
            using var scope = new RunsAs(_owner);
            var result = Run((Op)operation, length == 0 ? "" : Encoding.UTF8.GetString(key, (int)length), new(bytes, (int)size), out var reply);
            if (result == PlatformResult.Ok && reply.Length != 0)
            {
                *output = Engine.Api->memory_alloc((ulong)reply.Length, 1);
                if (*output == null) return (int)PlatformResult.IoFailure;
                reply.CopyTo(new Span<byte>(*output, reply.Length));
                *count = (uint)reply.Length;
            }
            return (int)result;
        }
        catch (Exception error)
        {
            Log.Error("framework", $"Platform callback failed: {error.Message}");
            return (int)PlatformResult.IoFailure;
        }
    }
}

/// <summary>Account, content and error services for a framework game. Configure providers during Setup.</summary>
public static class PlatformServices
{
    public static event Action<PlatformUser>? SignedIn;
    public static event Action<PlatformUser>? SignedOut;
    public static event Action<PlatformUser?>? PrimaryChanged;
    public static event Action? EntitlementsChanged;
    public static event Action? ErrorDismissed;
    internal static void Reset()
    {
        SignedIn = SignedOut = null;
        PrimaryChanged = null;
        EntitlementsChanged = ErrorDismissed = null;
    }
    internal static void UserEvent(int kind, PlatformUser user)
    {
        if (kind == 0) SignedOut?.Invoke(user);
        else if (kind == 1) SignedIn?.Invoke(user);
        else PrimaryChanged?.Invoke(user.Id.Length == 0 ? null : user);
    }
    internal static void Changed() => EntitlementsChanged?.Invoke();
    internal static void Dismissed() => ErrorDismissed?.Invoke();
    internal static PlatformUser User(JsonElement row) => new(row.GetProperty("id").GetString()!,
        row.GetProperty("name").GetString()!, row.GetProperty("handle").GetUInt64());

    public static IReadOnlyList<PlatformUser> Users
    {
        get
        {
            var result = new List<PlatformUser>();
            var users = PlatformBridge.Query("users");
            if (users.ValueKind == JsonValueKind.Array)
                foreach (var item in users.EnumerateArray()) result.Add(User(item));
            return result;
        }
    }
    public static PlatformUser? PrimaryUser => Users is { Count: > 0 } users ? users[0] : null;
    public static bool HasUserPicker => PlatformBridge.Send("picker") == PlatformResult.Ok;
    public static bool CanSignOut => PlatformBridge.Send("canSignOut") == PlatformResult.Ok;
    public static bool IsSignedIn(string id) => PlatformBridge.Send("signedIn", w => w.WriteString("user", id)) == PlatformResult.Ok;
    public static PlatformResult RequestUser(bool add = false, bool online = false) =>
        PlatformBridge.Send("request", w => { w.WriteBoolean("add", add); w.WriteBoolean("online", online); });
    public static PlatformResult SignOut(string user) => PlatformBridge.Send("signOut", w => w.WriteString("user", user));

    private static PlatformResult Use(StorageKind kind, ICloudGateway? gateway)
    {
        var saved = PlatformBridge.Send("flush");
        if (saved != PlatformResult.Ok) return saved;
        var previous = PlatformBridge.Gateway;
        PlatformBridge.Gateway = gateway;
        var result = PlatformBridge.Send("provider", w => {
            w.WriteNumber("kind", (int)kind);
            w.WriteBoolean("keepTextInput", PlatformBridge.TextInput != null);
            if (gateway is ISteamPlatformGateway steam)
            {
                w.WriteNumber("game", steam.GameId);
                w.WriteBoolean("background", steam.SupportsBackgroundCommits);
            }
        });
        if (result != PlatformResult.Ok) PlatformBridge.Gateway = previous;
        return result;
    }

    public static PlatformResult UseSteam(ISteamPlatformGateway gateway) => Use(StorageKind.Steam, gateway);
    public static PlatformResult UsePlayGames(IPlayGamesGateway gateway) => Use(StorageKind.PlayGames, gateway);
    public static PlatformResult UseICloud() => Use(StorageKind.ICloud, null);
    public static PlatformResult UseDesktop() => Use(StorageKind.Desktop, null);
    public static PlatformResult SetCatalog(IEnumerable<Entitlement> catalog, string gameUrl = "") =>
        PlatformBridge.Send("catalog", w => {
            w.WriteString("url", gameUrl);
            w.WriteStartArray("items");
            foreach (var item in catalog)
            {
                w.WriteStartObject();
                w.WriteString("id", item.Id);
                w.WriteString("url", item.Url);
                w.WriteNumber("app", item.AppId);
                w.WriteBoolean("installed", item.RequireInstalled);
                w.WriteEndObject();
            }
            w.WriteEndArray();
        });
    public static PlatformResult SetOwned(IEnumerable<string> ids) => PlatformBridge.Send("owned", w => {
        w.WriteStartArray("ids");
        foreach (var id in ids) w.WriteStringValue(id);
        w.WriteEndArray();
    });
    public static IReadOnlyDictionary<string, bool> Entitlements
    {
        get
        {
            var result = new Dictionary<string, bool>();
            var rows = PlatformBridge.Query("entitlements");
            if (rows.ValueKind == JsonValueKind.Object)
                foreach (var item in rows.EnumerateObject()) result[item.Name] = item.Value.GetBoolean();
            return result;
        }
    }
    public static bool IsOwned(string id) => PlatformBridge.Send("has", w => w.WriteString("name", id)) == PlatformResult.Ok;
    public static bool OpenStore(string id = "") => PlatformBridge.Send("store", w => w.WriteString("name", id)) == PlatformResult.Ok;
    public static PlatformResult Refresh() => PlatformBridge.Send("refresh");
    /// <summary>True when running in a handheld or Big Picture session where focused text fields request native on-screen text input.</summary>
    public static bool IsHandheldSession => PlatformBridge.Send("handheld") == PlatformResult.Ok;
    /// <summary>True when a native text-input provider is installed.</summary>
    public static bool HasTextInput => PlatformBridge.Send("hasTextInput") == PlatformResult.Ok;
    /// <summary>True while a native text-input session is open and waiting for submit or cancel.</summary>
    public static bool TextInputActive => PlatformBridge.Send("textInputActive") == PlatformResult.Ok;
    /// <summary>Installs or clears an optional standalone native text-input provider.</summary>
    public static PlatformResult UseTextInput(ITextInputProvider? provider)
    {
        var previous = PlatformBridge.TextInput;
        PlatformBridge.TextInput = provider;
        var result = PlatformBridge.Send("textInputProvider", w => w.WriteBoolean("enabled", provider != null || PlatformBridge.Gateway is ISteamPlatformGateway));
        if (result != PlatformResult.Ok) PlatformBridge.TextInput = previous;
        return result;
    }
    public static PlatformResult ShowError(ErrorKind kind, string? title = null, string? message = null, string? detail = null, int code = -1)
    {
        Menus.Attach();
        return PlatformBridge.Send("error", w => {
            w.WriteNumber("kind", (int)kind);
            w.WriteString("title", title);
            w.WriteString("message", message);
            w.WriteString("detail", detail);
            w.WriteNumber("code", code);
            w.WriteString("language", LocalizationManager.Current.LanguageCode);
        });
    }
}
