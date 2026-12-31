using System;
using System.Threading;
using System.Collections.Generic;
using Jage;
using Jage.Collections;
using Jage.Framework;
using Jage.UI;
using PrivacySample;

[assembly: Game(typeof(PrivacyGame))]

namespace PrivacySample
{
    [SchemaEnum("TelemetryTier")]
    public enum TelemetryTier : byte { Tutorial = 0, Ranked = 1 }

    [TelemetryEvent("LevelOpened", 2, Category = TelemetryCategory.Usage)]
    public partial struct LevelOpened
    {
        [Range(1, 100)]
        [Group("Level")]
        public int level;
        public TelemetryTier tier;
        public float duration;
    }

    [TelemetryEvent("CrashMarker", 1, Category = TelemetryCategory.Crash)]
    public partial struct CrashMarker
    {
        [Range(0, 1000)]
        public int code;
    }

    [SchemaEnum("AliasOutcome")]
    public enum AliasOutcome : byte { Ok = 0, Success = 0, CompletedWithMaximumBonusRank = 200 }

    [SchemaStruct("NestedTag", 2)]
    public partial struct NestedTag
    {
        public int rank;
    }

    [TelemetryEvent("RichTelemetry", 1, Category = TelemetryCategory.Usage)]
    public partial struct RichTelemetry
    {
        public Entity actor;
        public EntityRef target;
        public AssetRef asset;
        public FixedList<int, FixedStorage60> scores;
        public FixedString64Bytes contact;
        public AliasOutcome outcome;
        public NestedTag detail;
    }
}

[ScreenAttribute("welcome", "ui/welcome.xml", DefaultFocus = "play")]
public sealed class Welcome : Jage.Framework.Screen { }

public sealed class PrivacyGame : IGame, ISystem
{
    private readonly List<Func<Element, bool, Action, ConsentStep?>> steps = new();
    private int frames;
    private string mode = "";
    private Document? document;
    private Button? export;

    public void Setup(GameSetup setup)
    {
        setup.Add(this);
        mode = Environment.GetEnvironmentVariable("JAGE_TEST_MODE") ?? "";
        if (mode == "auto") setup.Menus.Start<Welcome>();
        if (mode == "ui") { Privacy.AppendBoot(steps); Privacy.AppendBoot(steps); }
    }

    public void Declare(SystemBuilder b) => b.Name("PrivacyGame.Tick").Doc("exercise player privacy");

    public void OnUpdate(ref SystemContext ctx) => Drive();

    private void Drive()
    {
        if (++frames == 3 && mode == "auto")
        {
            foreach (var doc in Document.All)
                if (doc.Root.Find("telemetry-consent-0") != null && doc.Modal && Menus.Top == "welcome")
                { Log.Info("probe", "verified-boot"); return; }
            Application.Quit(21);
        }
        if (mode == "ui" && frames > 1 && export != null)
        {
            if (export.EnabledSelf) { Log.Info("probe", "verified-export"); export = null; Application.Quit(0); }
            else Thread.Sleep(2);
            return;
        }
        if (frames != 1) return;
        if (mode == "interrupted" || mode == "clean")
        {
            bool interrupted = mode == "interrupted";
            bool notified = FatalExit.PreviousNotice.Length != 0;
            FatalExit.DismissPrevious();
            if (notified != interrupted || FatalExit.PreviousNotice.Length != 0 ||
                Menus.PreviousSessionEndedUnexpectedly != interrupted)
                Log.Error("probe", "Previous session state disagrees with player notice");
            else Log.Info("probe", "verified-session-" + mode);
            return;
        }
        if (mode == "disabled")
        {
            if (Privacy.Configured || Privacy.NeedsConsent || Privacy.SetConsent(true, true)) Application.Quit(11);
            return;
        }
        if (!Privacy.Configured) { Application.Quit(12); return; }
        if (mode == "bundle")
        {
            if (PlayerLog.CreateBundle().Length == 0) Application.Quit(37);
            return;
        }
        if (mode == "ui")
        {
            document = new Document();
            var root = document.Root;
            if (steps.Count != 1) { Application.Quit(22); return; }
            var step = steps[0](root, true, () => { });
            if (step == null || step.Choices.Count != 5 || step.Choose(0)) { Application.Quit(13); return; }
            step.Update(0.6f);
            if (!step.Choose(4) || step.Page != 1 || step.Choose(0) ||
                !step.Body.Contains("Example Games") || !step.Body.Contains("privacy@example.invalid")) { Application.Quit(14); return; }
            step.Update(0.6f);
            if (!step.Choose(0) || step.Page != 2 || !step.Body.Contains("Rechte")) { Application.Quit(15); return; }
            step.Update(0.6f);
            if (!step.Choose(0) || step.Page != 1) { Application.Quit(23); return; }
            step.Update(0.6f);
            if (!step.Choose(1) || step.Page != 0) { Application.Quit(24); return; }
            step.Update(0.6f);
            if (!step.Choose(3) || Privacy.NeedsConsent || Privacy.Crashes || Privacy.Usage) { Application.Quit(25); return; }
            using var store = KeyValueStore.Open(System.IO.Path.Combine(PlayerLog.Folder, "saves"));
            if (store == null) { Application.Quit(27); return; }
            var saves = new Saves(store);
            if (saves.Save(0, new SaveData { Title = "PrivateName", Game = "{\"data\":\"payload\"}" }) != SaveResult.Saved)
            { Application.Quit(28); return; }
            var rows = Privacy.Settings(root, true, saves, () => "{\"scale\":2,\"nickname\":\"PrivateName\"}");
            if (rows.Crashes == null || rows.Usage == null || !PlayerLog.Available) { Application.Quit(16); return; }
            rows.Crashes.Value = true;
            if (!Privacy.Crashes || Privacy.Usage) { Application.Quit(18); return; }
            rows.Reset();
            Log.Info("probe", "user=PrivateName");
            export = rows.Support;
            if (Privacy.Crashes || Privacy.Usage || export == null) { Application.Quit(19); return; }
            export.Focus();
            document.Key(Jage.Input.Key.Enter);
            if (export.EnabledSelf) { Application.Quit(29); return; }
            Log.Info("probe", "verified-ui");
            return;
        }
        Log.Info("probe", "before-choice");
        if (mode == "unanswered" && !Privacy.NeedsConsent) { Application.Quit(20); return; }
        if (mode == "abort") { Privacy.SetConsent(true, false); Log.Info("probe", "after-choice user=PrivateName"); Environment.Exit(17); }
        if (mode == "requested")
        {
            if (FatalExit.Show("invalid") || !FatalExit.Show("storage", "managed-detail") || FatalExit.Show("unexpected")) Application.Quit(26);
            return;
        }
        if (mode == "unanswered")
        {
            var deniedUsage = new LevelOpened { level = 1, tier = TelemetryTier.Tutorial, duration = 0.5f };
            var deniedCrash = new CrashMarker { code = 1 };
            if (deniedUsage.Record() || deniedCrash.Record()) Application.Quit(31);
        }
        if (mode == "usage")
        {
            Privacy.SetConsent(false, true);
            Privacy.SettingsSaved("{\"music\":1,\"subtitles\":true,\"nickname\":\"PrivateName\"}");
            Privacy.SettingsSaved("{\"music\":2,\"subtitles\":false}");
            Privacy.Count("hints");
            var opened = new LevelOpened { level = 3, tier = TelemetryTier.Ranked, duration = 12.5f };
            var rich = new RichTelemetry
            {
                actor = new Entity((1UL << 32) | 42UL),
                target = new EntityRef { id = (2UL << 32) | 99UL },
                asset = new AssetRef { id = 9876543210123UL },
                contact = new FixedString64Bytes("contact alice@example.com"),
                outcome = AliasOutcome.CompletedWithMaximumBonusRank,
                detail = new NestedTag { rank = 5 },
            };
            rich.scores.Add(10);
            rich.scores.Add(25);
            var outOfRange = new LevelOpened { level = 999, tier = TelemetryTier.Tutorial, duration = 1.0f };
            var crashOnly = new CrashMarker { code = 7 };
            if (!opened.Record() || !rich.Record() || Privacy.Record(in outOfRange) || Privacy.Record(in crashOnly) ||
                Privacy.RecordJson("LevelOpened", "{\"$v\":2,\"level\":3,\"tier\":\"Ranked\",\"duration\":1.5,\"extra\":\"bad\"}"))
            { Application.Quit(32); return; }
        }
        if (mode == "typed_crash")
        {
            Privacy.SetConsent(true, false);
            var deniedUsage = new LevelOpened { level = 2, tier = TelemetryTier.Tutorial, duration = 1.0f };
            var crashEv = new CrashMarker { code = 42 };
            if (deniedUsage.Record() || !crashEv.Record()) { Application.Quit(33); return; }
        }
        if (mode == "burst")
        {
            Privacy.SetConsent(true, false);
            foreach (var name in new[] { "red", "orange", "yellow", "green", "blue", "purple" }) Log.Error("probe", name);
        }
        if (mode == "batch")
        {
            Privacy.SetConsent(false, true);
            for (int i = 0; i < 25; ++i)
                Privacy.Track("batch.item", $"item-{i:D2}");
            Privacy.Flush();
            if (!SpinWait.SpinUntil(() => !Privacy.Sending, 15000)) Application.Quit(30);
            return;
        }
        if (mode == "resume_retry")
        {
            Privacy.Flush();
            if (!SpinWait.SpinUntil(() => !Privacy.Sending, 15000)) Application.Quit(30);
            Privacy.Flush();
            if (!SpinWait.SpinUntil(() => !Privacy.Sending, 15000)) Application.Quit(36);
            return;
        }
        if (mode == "both")
        {
            if (Privacy.QueueMaxAgeSeconds != Privacy.DefaultQueueMaxAgeSeconds) { Application.Quit(35); return; }
            Privacy.SetConsent(true, true);
        }
        if (mode == "crashes")
        {
            Privacy.SetConsent(true, false);
            var deniedUsage = new LevelOpened { level = 1, tier = TelemetryTier.Tutorial, duration = 0.5f };
            if (deniedUsage.Record()) { Application.Quit(34); return; }
        }
        if (mode == "withdraw") Privacy.SetConsent(false, false);
        if (mode != "resume" && mode != "typed_crash")
        {
            Privacy.Track("opened", "user=PrivateName");
            Log.Error("probe", "sample 1 user=PrivateName");
            Log.Error("probe", "sample 2 user=PrivateName");
        }
        Privacy.Flush();
        if (!SpinWait.SpinUntil(() => !Privacy.Sending, 15000)) Application.Quit(30);
    }
}
