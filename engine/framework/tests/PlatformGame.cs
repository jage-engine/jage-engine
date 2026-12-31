using System;
using System.Collections.Generic;
using System.IO;
using System.Threading.Tasks;
using Jage;
using Jage.Framework;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame, ISteamPlatformGateway, IPlayGamesGateway
{
    public static string Result = "setup";
    public PlatformUser User => new("123", "Lena", 123);
    public PlatformResult Authenticate() => PlatformResult.Ok;
    public uint GameId => 11;
    public bool SupportsBackgroundCommits => true;
    public bool Installed(uint app) => app == 55;
    public bool Subscribed(uint app) => false;
    public bool ShowOverlay(uint app) => app == GameId;
    private bool handheldMode;
    private bool keyboardOpen;
    public bool IsHandheldSession => handheldMode;
    public bool ShowTextInput(TextInputRequest request) { keyboardOpen = request.MaxChars > 0; return keyboardOpen; }
    public bool PollTextInput(out TextInputReply reply) { reply = new(false, ""); if (!keyboardOpen) return false; keyboardOpen = false; return true; }
    public void DismissTextInput() { keyboardOpen = false; }
    private readonly Dictionary<string, byte[]> cloud = [];
    private bool conflict;
    public SyncState State(string key) => conflict && key == "jage_island" ? SyncState.Conflict : SyncState.Synced;
    public StorageSpace Space => new(-1, 2000000, 0);
    public PlatformResult List(out string[] names) { names = [.. cloud.Keys]; return PlatformResult.Ok; }
    public PlatformResult Read(string name, bool remote, out byte[] data)
    {
        data = cloud.GetValueOrDefault(name) ?? [];
        return cloud.ContainsKey(name) ? PlatformResult.Ok : PlatformResult.NotFound;
    }
    public PlatformResult Replace(string name, byte[] data, StorageMetadata metadata, bool resolve)
    {
        if (metadata.Fields.ContainsKey("full")) return PlatformResult.NotEnoughSpace;
        cloud[name] = data;
        return PlatformResult.Ok;
    }
    public PlatformResult Delete(string name) { cloud.Remove(name); return PlatformResult.Ok; }

    public void Setup(GameSetup game)
    {
        var args = Application.CommandLineArgs;
        if (Array.IndexOf(args, "--save-on-exit") >= 0)
        {
            Application.Suspending += Suspend;
            Application.Resumed += Resume;
            Application.Ending += Leave;
            return;
        }
        int verify = Array.IndexOf(args, "--reopen");
        if (verify >= 0)
        {
            var local = PlatformStorage.Current;
            if (local.Read("journey", "data", out var current) == PlatformResult.Ok &&
                local.Read("journey", "data", out var previous, StorageVersion.Backup) == PlatformResult.Ok &&
                current.Length == 6_000_000 && current[0] == 2 && previous.Length == 6_000_000 && previous[0] == 1)
                File.WriteAllText(args[verify + 1], "resumed and left");
            return;
        }
        if (PlatformServices.PrimaryUser?.Id != "local") { Result = "local"; return; }
        PlatformServices.SetCatalog([new("extra", AppId: 55)]);
        PlatformServices.UseSteam(this);
        handheldMode = true;
        if (PlatformServices.PrimaryUser?.Name != "Lena" || !PlatformServices.IsOwned("extra") ||
            !PlatformServices.OpenStore() || !PlatformServices.IsHandheldSession || !PlatformServices.HasTextInput) { Result = "account"; return; }
        if (Menus.RequestTextInput() != PlatformResult.NotFound) { Result = "text input focus"; return; }
        PlatformServices.UseTextInput(null);
        if (!PlatformServices.HasTextInput || !PlatformServices.IsHandheldSession) { Result = "text input keep steam"; return; }
        handheldMode = false;
        if (PlatformServices.IsHandheldSession) { Result = "handheld"; return; }
        var saves = PlatformStorage.Current;
        if (saves.User != "p-313233" || saves.Write("round", "data", [0, 255]) != PlatformResult.Ok ||
            saves.Read("round", "data", out var data) != PlatformResult.Ok || data.Length != 2 || data[1] != 255 ||
            !cloud.ContainsKey("jage/round.jage")) { Result = "save"; return; }
        var rejected = new Dictionary<string, byte[]?> { ["data"] = [23] };
        var full = new StorageMetadata(new Dictionary<string, string> { ["full"] = "yes" }, []);
        var failed = saves.CommitAsync("round", rejected, full);
        if (saves.Commit("round", rejected, full) != PlatformResult.NotEnoughSpace ||
            !failed.IsCompletedSuccessfully || failed.Result != PlatformResult.NotEnoughSpace ||
            saves.Read("round", "data", out data) != PlatformResult.Ok || data.Length != 2 || data[1] != 255)
        { Result = "failed commit"; return; }
        var keys = PlatformKeyValueStore.Current;
        if (keys.Load() != PlatformResult.Ok || !keys.SetInt("score", 87) || keys.Save() != PlatformResult.Ok ||
            keys.Load() != PlatformResult.Ok || keys.GetInt("score") != 87 || keys.GetBool("score", false)) { Result = "keys"; return; }
        PlatformServices.ShowError(ErrorKind.Storage, detail: "No space", code: 4);
        PlatformServices.ShowError(ErrorKind.Network);
        if (Menus.Depth != 1 || !Menus.Back() || Menus.Depth != 1 || !Menus.Back() || Menus.Depth != 0)
        { Result = "dialog"; return; }
        PlatformServices.UsePlayGames(this);
        var play = PlatformStorage.Current;
        var metadata = new StorageMetadata(new Dictionary<string, string> { ["title"] = "At sea" }, [1, 2]);
        if (play.Commit("island", new Dictionary<string, byte[]?> { ["a"] = [5], ["b"] = [] }, metadata) != PlatformResult.Ok ||
            !cloud.ContainsKey("jage_island") || play.Info("island", out var info) != PlatformResult.Ok ||
            info == null || info.Blobs.Count != 2 || info.Metadata.Fields["title"] != "At sea" || info.Metadata.Icon.Length != 2 ||
            play.List(out var names) != PlatformResult.Ok || names.Length != 1 || names[0] != "island" ||
            saves.Write("round", "data", [9]) != PlatformResult.SignedOut)
        { Result = "play games"; return; }
        var users = PlatformStorage.Users;
        if (users.Count != 2 || users[1].User != "local" || !play.Capabilities.Cloud ||
            !play.Capabilities.SupportsRemoteRead || users[1].Capabilities.Cloud ||
            !PlatformServices.HasUserPicker || PlatformServices.CanSignOut || !PlatformServices.IsSignedIn("123"))
        { Result = "capabilities"; return; }
        int detected = 0;
        play.ConflictDetected += name => { if (name == "island") detected++; };
        conflict = true;
        if (play.Sync(out var state) != PlatformResult.Ok || state != SyncState.Conflict ||
            play.Sync(out _) != PlatformResult.Ok || detected != 1) { Result = "sync"; return; }
        PlatformServices.UseDesktop();
        if (PlatformServices.HasTextInput || saves.Write("round", "data", [9]) != PlatformResult.SignedOut) { Result = "stale access"; return; }
        Result = "ok";
    }

    private Task<PlatformResult>? checkpoint;
    private bool ready;
    private readonly byte[] world = new byte[6_000_000];
    private void Suspend()
    {
        Application.Suspending -= Suspend;
        world[0] = 1;
        checkpoint = PlatformStorage.Current.CommitAsync("journey", new Dictionary<string, byte[]?> { ["data"] = world });
        world[0] = 9;
    }

    private void Resume(double seconds)
    {
        Application.Resumed -= Resume;
        ready = checkpoint is { IsCompletedSuccessfully: true, Result: PlatformResult.Ok };
    }

    private void Leave()
    {
        Application.Ending -= Leave;
        world[0] = ready ? (byte)2 : (byte)0;
        _ = PlatformStorage.Current.CommitAsync("journey", new Dictionary<string, byte[]?> { ["data"] = world });
        world[0] = 9;
    }
}
