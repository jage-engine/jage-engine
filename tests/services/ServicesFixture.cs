// The engine services through their C# surface (manual chapter 22, "Engine services"): each entry point makes calls of one
// family and writes what the surface answered as key=value lines; engine/scripting/bindings/tests checks them against C++.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Text.Json.Serialization.Metadata;
using Jage;
using Jage.Collections;
using Jage.Components;
using Jage.Input;
using Jage.Native;
using Jage.Particles;
using Jage.Rendering;
using Jage.UI;
using Jage.Audio;

// a game without systems, so editor play can load the fixture as a project's game code (editor.liveplay)
[assembly: Game(typeof(ServicesFixture.FixtureGame))]

namespace ServicesFixture
{
    public sealed class FixtureGame : IGame
    {
        // a world with UiDocument entities (services.ui_document): sort order 0 gets SvSceneHud, 5 gets SvPromptMap
        public void Setup(GameSetup game)
        {
            if (SvSceneHud.Find(game.World, 0) != Entity.Null) game.Add(new SvSceneHud());
            if (SvSceneHud.Find(game.World, 5) != Entity.Null) game.Add(new SvPromptMap());
            // a world with navigation settings gets the creatures of chapter 47 (navigation.creatures)
            if (game.World.TryGetSingleton<NavSettings>(out _))
            {
                game.Add(new Creatures.CreatureSpawning());
                game.Add(new Creatures.CreatureBrain());
                game.Add(new Creatures.CreatureMotor());
            }
        }
    }

    // asks for the scene's document of the sort order 0 entity in OnCreate, writes what it got into the document's data and counts
    // the clicks of its button "press" there by this load of the code
    public sealed class SvSceneHud : ISystem
    {
        private static readonly string Load = Guid.NewGuid().ToString("N");

        public static Entity Find(World world, int order)
        {
            using var huds = world.Query<UiDocument>();
            foreach (var chunk in huds.Chunks)
            {
                var values = chunk.Get<UiDocument>();
                for (int i = 0; i < chunk.Count; ++i) if (values[i].sort_order == order) return chunk.Entities[i];
            }
            return Entity.Null;
        }

        public void Declare(SystemBuilder b) => b.Name("ServicesFixture.SvSceneHud").Group(SystemGroup.Presentation);

        public void OnCreate(World world)
        {
            Entity e = Find(world, 0);
            Document? d = EntityDocuments.Get(world, e);
            if (d == null) return;
            EntityDocuments.Get(world, e);
            var before = ThreadAllocations.StartEmpty();
            Document? again = EntityDocuments.Get(world, e);
            long bytes = before.Bytes;
            d.SetData(string.Create(CultureInfo.InvariantCulture, $"{{\"valid\": {(d.IsValid ? "true" : "false")}, \"entity\": {(d.Entity == e ? "true" : "false")}, \"same\": {(ReferenceEquals(again, d) ? "true" : "false")}, \"bytes\": {bytes}, \"load\": \"{Load}\", \"clicked\": []}}"));
            if (d.Root.Find<Button>(name: "press") is { } press)
                press.Clicked += () =>
                {
                    var data = JsonNode.Parse(d.Data)!.AsObject();
                    var clicked = data["clicked"] as JsonArray ?? new JsonArray();
                    clicked.Add(Load);
                    d.SetValue("clicked", clicked.ToJsonString());
                };
            // a saved markup (services.ui_hot_reload): the count of Reloaded and the rebuilt tree's title
            d.Reloaded += () => d.SetValue("reloaded", JsonValue.Create($"{++_reloads} {d.Root.Find<Label>(name: "title")?.Text}")!.ToJsonString());
        }

        private int _reloads;

        public void OnUpdate(ref SystemContext ctx) { }
        public void OnDestroy() { }
    }

    // registers the map SvPrompts with the action Jump on its second update, after the scene's prompts first looked for it
    public sealed class SvPromptMap : ISystem
    {
        private int _updates;
        private InputActionMap? _map;
        public void Declare(SystemBuilder b) => b.Name("ServicesFixture.SvPromptMap");
        public void OnCreate(World world) { }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (++_updates != 2) return;
#pragma warning disable JAGE0001
            if (InputActionMap.TryParse("""{"format": "jage-input-actions", "version": 1, "name": "SvPrompts", "actions": [{"name": "Jump", "kind": "Button", "bindings": [{"path": "<Keyboard>/space"}]}]}""", out var map, out _)) _map = map;
#pragma warning restore JAGE0001
        }

        public void OnDestroy() => _map?.Dispose();
    }

    [Component(version: 2)]
    public partial struct SvMigratedLedger
    {
        public int gold;
        public int silver;
    }

    [Component(version: 2)]
    public partial struct SvUnmigratedLedger
    {
        public int gold;
    }

    public static class SvMigrations
    {
        [Migration(typeof(SvMigratedLedger), 1)]
        public static void MigrateLedgerFrom1(JsonObject o)
        {
            int coins = o["coins"]?.GetValue<int>() ?? 0;
            o.Remove("coins");
            o["gold"] = coins / 10;
            o["silver"] = coins % 10;
        }
    }

    public sealed class SvTuning : DataAsset
    {
        public float speed;
    }

    public sealed class SvLook : DataAsset
    {
        public float speed;
        public PanelSettings? Panel;
        public Entity Ship;
    }

    // a behaviour that writes each lifecycle message it gets, in order
    public sealed class SvProbe : IBehaviour
    {
        public readonly System.Collections.Generic.List<string> Seen = new();
        public string? Asset;
        private Entity _host;
        public void Declare(SystemBuilder b) => b.Name("ServicesFixture.SvProbe");
        public void Attach(World world, Entity host) => _host = host;
        public Entity HostEntity => _host;
        public bool Enabled => On;
        public bool On = true;
        public void Run(BehaviourMessage message, in SystemContext ctx) => Seen.Add(message + (message == BehaviourMessage.OnEnable ? ":" + Asset : ""));
        public void OnUpdate(ref SystemContext ctx) => Seen.Add("Update");
        public void OnDestroy() { }
    }

    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int ProbeCapture(byte* utf8, int length) => Call(utf8, length, r =>
        {
            ulong value = ulong.Parse(r.Args[1], CultureInfo.InvariantCulture);
            var entity = new Entity(value);
            switch (r.Args[0])
            {
                case "lamp":
                    r.World.Get<Light>(entity).intensity = 5000000;
                    r.Put("on", true);
                    return;
                case "server":
                    var server = NetWorlds.CreateServer("probe server");
                    r.Put("server", server.IsServer());
                    r.Put("id", ReflectionProbes.Render(server, entity));
                    NetWorlds.Destroy(server);
                    return;
            }
            uint id = r.Args[0] == "poll" ? (uint)value : ReflectionProbes.Render(r.World, entity);
            r.Put("id", id);
            r.Put("status", ReflectionProbes.Status(r.World, id).ToString());
            r.Put("done", ReflectionProbes.IsDone(r.World, id));
        });

        private static Document? DeferredPanel;
        private static int DeferredPanelDetaches;
        private static bool DeferredPanelIdentity;
        // arguments: world pointer, simulation pointer (hex), the result file
        private sealed class Run
        {
            public World World;
            public Simulation Simulation;
            public string Out = "";
            public string[] Args = [];
            public readonly StringBuilder Lines = new();
            public void Put(string key, object value) => Lines.Append(key).Append('=').Append(Convert.ToString(value, CultureInfo.InvariantCulture)).Append('\n');
        }

        private static int Call(byte* utf8, int length, Action<Run> body)
        {
            var run = new Run();
            try
            {
                string[] args = Encoding.UTF8.GetString(utf8, length).Split('\0');
                run.World = new World((JageWorld*)ulong.Parse(args[0], NumberStyles.HexNumber, CultureInfo.InvariantCulture));
                run.Simulation = new Simulation((JageSim*)ulong.Parse(args[1], NumberStyles.HexNumber, CultureInfo.InvariantCulture));
                run.Out = args[2];
                run.Args = args[3..];
                body(run);
                File.WriteAllText(run.Out, run.Lines.ToString());
                return 0;
            }
            catch (Exception e)
            {
                if (run.Out.Length > 0) File.WriteAllText(run.Out, "error=" + e.ToString().Replace('\n', ' ') + "\n");
                return 1;
            }
        }

        // one Temp allocation of the frame arena: 1 when the arena handed out memory (it holds a block of engine memory from then on)
        [UnmanagedCallersOnly]
        public static int TempArenaTake(byte* utf8, int length) => Jage.Collections.TempArena.Alloc(64, 16) != null ? 1 : 0;

        private struct EmptyRange : IJobParallelFor { public void Execute(int i) { } }

        private struct SeenThread : IJob
        {
            internal static readonly HashSet<System.Threading.Thread> All = new();
            public void Execute() { lock (All) All.Add(System.Threading.Thread.CurrentThread); }
        }

        // `utf8` rounds of three jobs that overlap, each waiting for the one before: the job threads that ran one so far
        [UnmanagedCallersOnly]
        public static int OverlappingJobs(byte* utf8, int length)
        {
            int rounds = int.Parse(Encoding.UTF8.GetString(utf8, length), CultureInfo.InvariantCulture);
            for (int i = 0; i < rounds; ++i)
                Jobs.Schedule(new SeenThread(), Jobs.ScheduleParallelFor(new EmptyRange(), 64, 16, Jobs.Schedule(new SeenThread()))).Wait();
            lock (SeenThread.All) return SeenThread.All.Count;
        }

        // reads Gamepad info properties in a host without JAGE_SERVICE_INPUT
        [UnmanagedCallersOnly]
        public static int GamepadReadInfoWithoutInputService(byte* utf8, int length)
        {
            var pad = Jage.Input.Gamepad.At(0)!;
            bool ok = pad.DeviceClass == Jage.Input.InputDeviceClass.None
                && pad.VendorId == 0
                && pad.ProductId == 0
                && !pad.RumbleSupported
                && pad.Name == ""
                && Jage.Input.InputDevices.ActiveGamepad == null;
            return ok ? 1 : 0;
        }

        // the scene's document of the first UiDocument entity outside any unit: Destroy() on it is refused and it stands
        [UnmanagedCallersOnly]
        public static int UiSceneDocument(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var huds = r.World.Query<UiDocument>();
            foreach (var chunk in huds.Chunks)
            {
                if (chunk.Count == 0) continue;
                Entity e = chunk.Entities[0];
                Document? d = EntityDocuments.Get(r.World, e);
                r.Put("found", d != null && d.IsValid && d.Entity == e);
                if (d == null) return;
                r.Put("label", d.Root.Find<Label>(name: "title")?.Text ?? "");
                d.Destroy();
                r.Put("standing", d.IsValid && ReferenceEquals(EntityDocuments.Get(r.World, e), d));
                EntityDocuments.Remove(r.World, e);
                r.Put("removed_stands", d.IsValid && ReferenceEquals(EntityDocuments.Get(r.World, e), d));
                var panel = PanelSettings.FromAsset(Jage.Assets.FindPath("ui/panel.json"));
                r.Put("panel", panel == null ? "missing" : string.Create(CultureInfo.InvariantCulture, $"{panel.Name} {panel.SortingOrder} {panel.ScaleMode} {panel.ScreenMatchMode} {panel.ReferenceSize.x}x{panel.ReferenceSize.y} {panel.Match} {panel.Theme.Count} {panel.Fonts.Count}"));
                r.Put("resolved", StyleSheet.ResolveUrls(".a { background-image: url(\"../bg.png\"); }", "ui/hud"));
                return;
            }
            r.Put("found", false);
        });

        // a document with a box of half its width and a label inside: the layout the C# surface reads
        [UnmanagedCallersOnly]
        public static int Ui(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(200, 100);
            var box = new Element { Name = "box" };
            box.Style.Width = Length.Percent(50);
            box.Style.Height = 40;
            box.Style.PaddingLeft = 4;
            doc.Root.Add(box);
            var label = new Label("hello");
            label.AddClass("caption");
            box.Add(label);
            doc.Update();
            var l = box.Layout;
            r.Put("box", $"{l.x} {l.y} {l.width} {l.height}");
            var t = label.Layout;
            r.Put("label", $"{t.x} {t.y} {t.width} {t.height}");
            r.Put("found", doc.Root.Find<Label>(className: "caption")?.Text ?? "");
            // MeasureTextSize: one line, the same words wrapped at three quarters of its width, a detached label in the default style
            var one = label.MeasureText("hello hello");
            var two = label.MeasureText("hello hello", one.x * 0.75f);
            var free = new Label().MeasureText("hello hello");
            r.Put("measure", $"{one.x} {one.y} {two.x} {two.y} {free.x} {free.y} {label.MeasureText("").x}");
            doc.Destroy();
            // a length the style holds as a keyword or no finite number reads as 0, a number in any culture as itself
            var raw = new Document(100, 100);
            raw.Load("<UI><VisualElement name=\"raw\" style=\"width: none; height: 12.5px; min-width: 1e999px\"/></UI>");
            var re = raw.Root.Find<Element>(name: "raw");
            r.Put("lengths", re == null ? "missing" : string.Create(CultureInfo.InvariantCulture, $"{re.Style.Width.Value} {re.Style.Height.Value} {re.Style.MinWidth.Value}"));
            raw.Destroy();
            var gd = new Document(240, 160);
            var grid = new Element();
            grid.Style.Display = Display.Grid;
            grid.Style.Width = 210;
            grid.Style.GridTemplateColumns = "repeat(2, 1fr)";
            grid.Style.GridAutoFlow = GridAutoFlow.RowDense;
            grid.Style.Gap = 10;
            grid.Style.JustifyItems = Align.Stretch;
            var cell = new Element();
            cell.Style.AspectRatio = 16f / 9f;
            cell.Style.ZIndex = 4;
            cell.Style.BoxShadow = "0 4px 8px rgba(0, 0, 0, 0.4)";
            cell.Style.BackgroundGradient = "linear-gradient(90deg, #ff0000, #0000ff)";
            cell.Style.GridColumn = "1";
            cell.Style.JustifySelf = Align.Stretch;
            grid.Add(cell);
            gd.Root.Add(grid);
            gd.Update();
            var cl = cell.Layout;
            bool depthOk = grid.Style.Display == Display.Grid && grid.ComputedStyle.Display == Display.Grid
                && grid.Style.GridAutoFlow == GridAutoFlow.RowDense && grid.Style.Gap.Value == 10f
                && cell.Style.ZIndex == 4 && MathF.Abs(cell.Style.AspectRatio - (16f / 9f)) < 0.01f
                && cell.Style.BoxShadow.StartsWith("0 4px") && cell.Style.BackgroundGradient.StartsWith("linear-gradient(")
                && MathF.Abs(cl.width - 100f) < 0.5f && MathF.Abs(cl.height - 56.25f) < 0.5f;
            r.Put("layout_depth", depthOk ? "ok" : string.Create(CultureInfo.InvariantCulture, $"bad {cl.width}x{cl.height} d={grid.ComputedStyle.Display}"));
            gd.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int UiComponentBinding(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Entity entity = r.World.Create<UiDocument>();
            r.World.Get<UiDocument>(entity).sort_order = 7;
            var doc = new Document(320, 120);
            doc.Load("<UI><Label name=\"value\" bind=\"stats.value\"/><TextField name=\"edit\" bind=\"stats.value\"/><Label name=\"locked\" bind=\"stats.locked\"/><Label name=\"json\" bind=\"json.kept\"/></UI>");
            doc.SetData("{\"stats\":{\"value\":999},\"json\":{\"kept\":\"fallback\"}}");
            bool bound = doc.BindComponent<UiDocument>("stats.value", r.World, entity, "sort_order")
                && doc.BindComponent<UiDocument>("stats.locked", r.World, entity, "sort_order", false);
            bool refused = !doc.BindComponent<UiDocument>("stats.missing", r.World, entity, "missing");
            doc.Update();
            Label? value = doc.Root.Find<Label>(name: "value");
            TextField? edit = doc.Root.Find<TextField>(name: "edit");
            Label? locked = doc.Root.Find<Label>(name: "locked");
            Label? json = doc.Root.Find<Label>(name: "json");
            r.Put("initial", bound && refused && value?.Text == "7" && edit?.Text == "7" && locked?.Text == "7" && json?.Text == "fallback");
            if (value != null) value.Text = "unchanged";
            doc.Update();
            r.Put("unchanged", value?.Text ?? "missing");
            r.World.Get<UiDocument>(entity).sort_order = 12;
            doc.Update();
            r.Put("changed", $"{value?.Text} {edit?.Text}");
            bool queued = !doc.SetValue("stats.locked", "18") && doc.SetValue("stats.value", "19")
                && r.World.Read<UiDocument>(entity).sort_order == 12;
            r.Simulation.Run(1);
            bool wrote = queued && r.World.Read<UiDocument>(entity).sort_order == 19;
            r.World.Remove<UiDocument>(entity);
            bool removed = !doc.SetValue("stats.value", "23") && !r.World.Has<UiDocument>(entity);
            r.World.Destroy(entity);
            Entity reused = r.World.Create<UiDocument>();
            r.World.Get<UiDocument>(reused).sort_order = 55;
            bool stale = reused.Index == entity.Index && reused != entity && !doc.SetValue("stats.value", "29")
                && r.World.Read<UiDocument>(reused).sort_order == 55;
            bool unbound = doc.UnbindComponent("stats.value");
            doc.Update();
            r.Put("write_lifetime", wrote && removed && stale);
            r.Put("json", unbound && value?.Text == "999" && JsonNode.Parse(doc.Data)?["json"]?["kept"]?.GetValue<string>() == "fallback");
            r.World.Destroy(reused);
            doc.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int UiPanelLifecycle(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var first = new Document(200, 100);
            var second = new Document(200, 100);
            var left = new Element();
            var right = new Element();
            first.Root.Add(left);
            first.Root.Add(right);
            var branch = new Element();
            var leaf = new Label("leaf");
            branch.Add(leaf);
            int attached = 0, detached = 0;
            bool identities = true;
            string move = "";
            Document expectedAttach = first, expectedDetach = first;
            Action<AttachToPanelEvent> onAttach = e => { ++attached; move += "A"; identities &= ReferenceEquals(e.DestinationPanel, expectedAttach) && ReferenceEquals(e.DestinationPanel, branch.Document); };
            Action<DetachFromPanelEvent> onDetach = e => { ++detached; move += "D"; identities &= ReferenceEquals(e.OriginPanel, expectedDetach); };
            branch.OnAttachToPanel(onAttach); branch.OnDetachFromPanel(onDetach);
            leaf.OnAttachToPanel(onAttach); leaf.OnDetachFromPanel(onDetach);
            left.Add(branch);
            bool inserted = attached == 2 && detached == 0 && ReferenceEquals(branch.Document, first);
            move = "";
            right.Add(branch);
            bool reordered = move.Length == 0 && attached == 2 && detached == 0 && ReferenceEquals(branch.Document, first);
            move = "";
            expectedAttach = second;
            second.Root.Add(branch);
            int firstA = move.IndexOf('A'), lastD = move.LastIndexOf('D');
            bool moved = move.Length == 4 && firstA > lastD && attached == 4 && detached == 2 && ReferenceEquals(branch.Document, second);
            string moveOrder = move;
            expectedDetach = second;
            second.Root.Remove(branch);
            bool removed = attached == 4 && detached == 4 && branch.Document == null;
            second.Root.Add(branch);
            second.Root.Clear();
            bool cleared = attached == 6 && detached == 6 && branch.Document == null;
            int reloads = 0;
            Element oldRoot = first.Root;
            oldRoot.OnDetachFromPanel(e => { if (ReferenceEquals(e.OriginPanel, first)) ++reloads; });
            bool reloaded = first.Load("<UI><Label name=\"fresh\"/></UI>") && reloads == 1;

            var self = new Element();
            int selfAttach = 0, selfDetach = 0;
            self.OnAttachToPanel(_ => { ++selfAttach; self.RemoveFromParent(); });
            self.OnDetachFromPanel(_ => ++selfDetach);
            first.Root.Add(self);
            bool mutating = selfAttach == 1 && selfDetach == 1 && self.Parent == null && self.Document == null;

            var mutatingParent = new Element();
            var descendant = new Element();
            mutatingParent.Add(descendant);
            int descendantAttach = 0, descendantDetach = 0;
            descendant.OnAttachToPanel(_ => ++descendantAttach);
            descendant.OnDetachFromPanel(e => { ++descendantDetach; identities &= ReferenceEquals(e.OriginPanel, first); });
            mutatingParent.OnAttachToPanel(e => { identities &= ReferenceEquals(e.DestinationPanel, first); mutatingParent.Remove(descendant); });
            first.Root.Add(mutatingParent);
            mutating &= descendantAttach == 1 && descendantDetach == 1 && descendant.Parent == null && descendant.Document == null;

            var ending = new Document(100, 100);
            var endingChild = new Element();
            int endingDetach = 0;
            endingChild.OnDetachFromPanel(e => { ++endingDetach; identities &= ReferenceEquals(e.OriginPanel, ending); });
            ending.Root.Add(endingChild);
            ending.Destroy();
            bool destroyed = endingDetach == 1 && !ending.IsValid && endingChild.Document == null;
            branch.OffAttachToPanel(onAttach); branch.OffDetachFromPanel(onDetach);
            leaf.OffAttachToPanel(onAttach); leaf.OffDetachFromPanel(onDetach);
            r.Put("lifecycle", inserted && reordered && moved && removed && cleared && reloaded && mutating && destroyed && identities);
            r.Put("move", moveOrder);
            first.Destroy();
            second.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int UiDeferredPanelDestroy(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var deferred = new Document(100, 100);
            DeferredPanel = deferred;
            DeferredPanelDetaches = 0;
            DeferredPanelIdentity = false;
            var child = new Element();
            child.OnAttachToPanel(_ => deferred.Destroy());
            child.OnDetachFromPanel(e => { ++DeferredPanelDetaches; DeferredPanelIdentity = ReferenceEquals(e.OriginPanel, deferred); });
            deferred.Root.Add(child);
            Jage.Services.EndFrame(0);
            bool live = false;
            foreach (Document document in Document.All) if (ReferenceEquals(document, deferred)) live = true;
            r.Put("queued", !deferred.IsValid && DeferredPanelDetaches == 0 && live);
        });

        [UnmanagedCallersOnly]
        public static int UiDeferredPanelDestroyResult(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Services.EndFrame(0);
            bool live = false;
            foreach (Document document in Document.All) if (ReferenceEquals(document, DeferredPanel)) live = true;
            r.Put("detached", DeferredPanelDetaches == 1 && DeferredPanelIdentity);
            r.Put("ended", DeferredPanel != null && !DeferredPanel.IsValid && !live);
            DeferredPanel = null;
        });

        private static LanguageTableLoad? PendingSlowTableLoad;
        private static int AsyncLocChanges;
        private static Action<Language>? AsyncLocHandler;

        [UnmanagedCallersOnly]
        public static int LocalizationAsyncSource(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mgr = LocalizationManager.Current;
            int changes = 0;
            Action<Language> handler = _ => ++changes;
            mgr.LanguageChanged += handler;
            try
            {
                bool enStart = mgr.SetLanguage("en", persist: false) && mgr.Localize("Title") == "English Title";
                int baseChanges = changes;
                using var load = mgr.LoadLanguageTableAsync("de", "base", "localization/updates/de_v2.json");
                bool usableDuring = mgr.LanguageCode == "en" && mgr.Localize("Title") == "English Title";
                for (int i = 0; i < 2000 && !load.IsDone; ++i) System.Threading.Thread.Sleep(1);
                bool ready = load.Succeeded && load.Status == LanguageTableLoadStatus.Ready && changes == baseChanges + 1;
                Jage.Services.EndFrame(0);
                bool oneNotify = changes == baseChanges + 1;

                bool switchedDe = mgr.SetLanguage("de", persist: false)
                    && mgr.Localize("Title") == "Neu Titel"
                    && mgr.Localize("OnlyEn") == "English Fallback"
                    && mgr.Localize("Overridden") == "Override De";
                bool switchedAt = mgr.SetLanguage("de-AT", persist: false) && mgr.Localize("Title") == "Neu Titel";
                mgr.SetLanguage("de", persist: false);
                int beforeBad = changes;

                using var bad = mgr.LoadLanguageTableAsync("de", "base", "localization/updates/de_bad.json");
                for (int i = 0; i < 2000 && !bad.IsDone; ++i) System.Threading.Thread.Sleep(1);
                bool badOk = bad.Status == LanguageTableLoadStatus.Failed && bad.Error.Length > 0 && mgr.Localize("Title") == "Neu Titel" && changes == beforeBad;

                using var wrong = mgr.LoadLanguageTableAsync("de", "base", "localization/updates/de_wrong.json");
                for (int i = 0; i < 2000 && !wrong.IsDone; ++i) System.Threading.Thread.Sleep(1);
                bool wrongOk = wrong.Status == LanguageTableLoadStatus.Failed && mgr.Localize("Title") == "Neu Titel" && changes == beforeBad;

                using var escaped = mgr.LoadLanguageTableAsync("de", "base", "../outside.json");
                bool escapedOk = escaped.Status == LanguageTableLoadStatus.Invalid && escaped.Error.Length > 0 && changes == beforeBad;

                r.Put("source_ok", enStart && usableDuring && ready && oneNotify && switchedDe && switchedAt && badOk && wrongOk && escapedOk);
            }
            finally { mgr.LanguageChanged -= handler; }
        });

        [UnmanagedCallersOnly]
        public static int LocalizationAsyncPackedStart(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mgr = LocalizationManager.Current;
            AsyncLocChanges = 0;
            if (AsyncLocHandler != null) mgr.LanguageChanged -= AsyncLocHandler;
            AsyncLocHandler = _ => ++AsyncLocChanges;
            mgr.LanguageChanged += AsyncLocHandler;
            mgr.SetLanguage("de", persist: false);
            AsyncLocChanges = 0;
            PendingSlowTableLoad?.Dispose();
            PendingSlowTableLoad = mgr.LoadLanguageTableAsync("de", "packed", "localization/v1/de.json");
            bool pendingWhileUsable = PendingSlowTableLoad.Status == LanguageTableLoadStatus.Pending && mgr.Localize("Title") == "Packed Initial";
            using var fast = mgr.LoadLanguageTableAsync("de", "packed", "localization/v2/de.json");
            for (int i = 0; i < 2000 && !fast.IsDone; ++i) System.Threading.Thread.Sleep(1);
            Jage.Services.EndFrame(0);
            bool fastWon = fast.Succeeded && mgr.Localize("Title") == "Packed V2" && AsyncLocChanges == 1;
            r.Put("started", pendingWhileUsable && fastWon);
        });

        [UnmanagedCallersOnly]
        public static int LocalizationAsyncPackedFinish(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mgr = LocalizationManager.Current;
            bool staleDiscarded = false;
            if (PendingSlowTableLoad != null)
            {
                for (int i = 0; i < 2000 && !PendingSlowTableLoad.IsDone; ++i) System.Threading.Thread.Sleep(1);
                Jage.Services.EndFrame(0);
                staleDiscarded = PendingSlowTableLoad.Status == LanguageTableLoadStatus.Cancelled && mgr.Localize("Title") == "Packed V2" && AsyncLocChanges == 1;
                PendingSlowTableLoad.Dispose();
                PendingSlowTableLoad = null;
            }
            using var cancelLoad = mgr.LoadLanguageTableAsync("de", "packed", "localization/v3/de.json");
            bool cancelled = cancelLoad.Cancel() && cancelLoad.Status == LanguageTableLoadStatus.Cancelled;
            using var direct = mgr.LoadLanguageTableAsync("de");
            for (int i = 0; i < 2000 && !direct.IsDone; ++i) System.Threading.Thread.Sleep(1);
            Jage.Services.EndFrame(0);
            bool directOk = direct.Succeeded && mgr.Localize("Title") == "Packed V3" && mgr.Localize("OnlyEn") == "Packed Fallback" && AsyncLocChanges == 2;
            if (AsyncLocHandler != null) { mgr.LanguageChanged -= AsyncLocHandler; AsyncLocHandler = null; }
            r.Put("finished", staleDiscarded && cancelled && directOk);
        });

        [UnmanagedCallersOnly]
        public static int UiCustomStyle(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var accentProp = new CustomStyleProperty<Color>("--accent");
            var accentTextProp = new CustomStyleProperty<string>("--accent");
            var padProp = new CustomStyleProperty<float>("--pad");
            var padLenProp = new CustomStyleProperty<Length>("--pad");
            var countProp = new CustomStyleProperty<int>("--count");
            var enabledProp = new CustomStyleProperty<bool>("--enabled");
            var aliasProp = new CustomStyleProperty<string>("--alias");
            var extraProp = new CustomStyleProperty<string>("--extra");
            var missingProp = new CustomStyleProperty<string>("--missing");
            var secretProp = new CustomStyleProperty<string>("--secret");

            var doc = new Document(320, 240);
            doc.AddStyle(new StyleSheet("theme",
                ":root { --accent: #112233; --pad: 12px; --count: 4; --enabled: true; --alias: var(--accent); }\n" +
                ".theme { --accent: rgb(10, 20, 30); --pad: 24px; --extra: inherited; }\n" +
                ".local { --accent: red; --count: 9; --enabled: false; }\n" +
                ".sibling { --secret: leaked; }\n" +
                ".shadowed { --accent: #445566; }\n" +
                ".plain { opacity: 0.5; }\n"));
            var host = new Element();
            var mid = new Element();
            var leaf = new Element();
            var sibling = new Element();
            sibling.AddClass("sibling");
            var shadow = new Element();
            shadow.AddClass("shadowed");
            mid.Add(leaf);
            host.Add(mid);
            doc.Root.Add(host);
            doc.Root.Add(sibling);
            doc.Root.Add(shadow);

            int calls = 0, shadowCalls = 0;
            Color accent = default;
            string accentText = "", aliasText = "", extraText = "";
            float pad = -1;
            Length padLen = default;
            int count = -1;
            bool enabled = false, missing = true, secret = true;
            Action<CustomStyleResolvedEvent> onLeaf = e =>
            {
                ++calls;
                e.CustomStyle.TryGetValue(accentProp, out accent);
                e.CustomStyle.TryGetValue(accentTextProp, out accentText);
                e.CustomStyle.TryGetValue(aliasProp, out aliasText);
                e.CustomStyle.TryGetValue(extraProp, out extraText);
                e.CustomStyle.TryGetValue(padProp, out pad);
                e.CustomStyle.TryGetValue(padLenProp, out padLen);
                e.CustomStyle.TryGetValue(countProp, out count);
                e.CustomStyle.TryGetValue(enabledProp, out enabled);
                missing = e.CustomStyle.TryGetValue(missingProp, out _);
                secret = e.CustomStyle.TryGetValue(secretProp, out _);
            };
            leaf.OnCustomStyleResolved(onLeaf);
            shadow.OnCustomStyleResolved(_ => ++shadowCalls);

            // First cascade
            doc.Update();
            bool firstOk = calls == 1 && shadowCalls == 1 && accentText == "#112233" && aliasText == "#112233" && extraText == ""
                && MathF.Abs(accent.r - 0x11 / 255f) < 0.01f && MathF.Abs(accent.g - 0x22 / 255f) < 0.01f && MathF.Abs(accent.b - 0x33 / 255f) < 0.01f
                && MathF.Abs(pad - 12f) < 0.01f && padLen.Unit == LengthUnit.Pixel && MathF.Abs(padLen.Value - 12f) < 0.01f
                && count == 4 && enabled && !missing && !secret && !leaf.CustomStyle.Has("--missing");

            // Unchanged updates and non-custom changes emit zero notifications
            doc.Update();
            leaf.Style.Opacity = 0.7f;
            doc.Update();
            leaf.AddClass("plain");
            doc.Update();
            bool unchangedOk = calls == 1 && shadowCalls == 1;

            // Inherited override through plain middle element
            host.AddClass("theme");
            doc.Update();
            bool inheritedOk = calls == 2 && shadowCalls == 1 && accentText == "rgb(10, 20, 30)" && extraText == "inherited"
                && MathF.Abs(accent.r - 10f / 255f) < 0.01f && MathF.Abs(accent.g - 20f / 255f) < 0.01f && MathF.Abs(accent.b - 30f / 255f) < 0.01f
                && MathF.Abs(pad - 24f) < 0.01f;

            // Local class and inline override
            leaf.AddClass("local");
            doc.Update();
            bool localClassOk = calls == 3 && accentText == "red" && MathF.Abs(accent.r - 1f) < 0.01f && MathF.Abs(accent.g) < 0.01f && count == 9 && !enabled;
            leaf.Style.SetCustomProperty("--accent", "#abcdef");
            doc.Update();
            bool localInlineOk = calls == 4 && accentText == "#abcdef";

            // Removal and fallback: inline -> local -> inherited -> :root
            leaf.Style.RemoveCustomProperty("--accent");
            doc.Update();
            bool fallbackLocalOk = calls == 5 && accentText == "red";
            leaf.RemoveClass("local");
            doc.Update();
            bool fallbackInheritedOk = calls == 6 && accentText == "rgb(10, 20, 30)" && count == 4 && enabled;
            host.RemoveClass("theme");
            doc.Update();
            bool fallbackRootOk = calls == 7 && accentText == "#112233" && extraText == "" && MathF.Abs(pad - 12f) < 0.01f;

            // Sheet reload: changed custom property notifies once; unchanged custom properties with changed non-custom rule notify zero
            bool replaced1 = doc.ReplaceStyle(new StyleSheet("theme",
                ":root { --accent: #778899; --pad: 12px; --count: 4; --enabled: true; --alias: #112233; }\n" +
                ".shadowed { --accent: #445566; }\n"));
            doc.Update();
            bool reloadChangedOk = replaced1 && calls == 8 && shadowCalls == 1 && accentText == "#778899";
            bool replaced2 = doc.ReplaceStyle(new StyleSheet("theme",
                ":root { --accent: #778899; --pad: 12px; --count: 4; --enabled: true; --alias: #112233; }\n" +
                ".shadowed { --accent: #445566; }\n" +
                ".plain { opacity: 0.25; }\n"));
            doc.Update();
            bool reloadUnchangedOk = replaced2 && calls == 8 && shadowCalls == 1;
            int removedSheets = doc.RemoveStyle("theme");
            doc.Update();
            bool removeSheetOk = removedSheets == 1 && calls == 9 && accentText == "" && !leaf.CustomStyle.Has("--accent");

            // Safe handler removal: self-removal and sibling-handler removal during callback
            leaf.OffCustomStyleResolved(onLeaf);
            int h1Count = 0, h2Count = 0, h3Count = 0;
            Action<CustomStyleResolvedEvent>? h1 = null;
            Action<CustomStyleResolvedEvent>? h2 = null;
            Action<CustomStyleResolvedEvent>? h3 = null;
            h1 = _ => { ++h1Count; leaf.OffCustomStyleResolved(h1!); leaf.OffCustomStyleResolved(h2!); };
            h2 = _ => ++h2Count;
            h3 = _ => ++h3Count;
            leaf.OnCustomStyleResolved(h1);
            leaf.OnCustomStyleResolved(h2);
            leaf.OnCustomStyleResolved(h3);
            leaf.Style.SetCustomProperty("--phase", "1");
            doc.Update();
            leaf.Style.SetCustomProperty("--phase", "2");
            doc.Update();
            bool removalOk = h1Count == 1 && h2Count == 0 && h3Count == 2;
            leaf.OffCustomStyleResolved(h3);

            // Warmed steady dispatch allocates zero managed bytes when reading value-type custom properties
            int allocCalls = 0;
            float warmPad = 0;
            int warmCount = 0;
            bool warmBool = false, warmMissing = false;
            Color warmColor = default;
            Length warmLen = default;
            var warm = new Element();
            doc.Root.Add(warm);
            doc.AddStyle(new StyleSheet("warm", ".a { --pad: 10px; --count: 1; --enabled: true; --accent: #102030; } .b { --pad: 20px; --count: 2; --enabled: false; --accent: #405060; }"));
            Action<CustomStyleResolvedEvent> onWarm = e =>
            {
                ++allocCalls;
                e.CustomStyle.TryGetValue(padProp, out warmPad);
                e.CustomStyle.TryGetValue(countProp, out warmCount);
                e.CustomStyle.TryGetValue(enabledProp, out warmBool);
                e.CustomStyle.TryGetValue(accentProp, out warmColor);
                e.CustomStyle.TryGetValue(padLenProp, out warmLen);
                warmMissing = e.CustomStyle.TryGetValue(missingProp, out _);
            };
            warm.OnCustomStyleResolved(onWarm);
            warm.AddClass("a");
            doc.Update();
            warm.RemoveClass("a");
            warm.AddClass("b");
            doc.Update();
            var beforeAlloc = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 16; ++i)
            {
                if ((i & 1) == 0) { warm.RemoveClass("b"); warm.AddClass("a"); }
                else { warm.RemoveClass("a"); warm.AddClass("b"); }
                doc.Update();
            }
            long allocBytes = beforeAlloc.Bytes;
            bool zeroAllocOk = allocCalls == 18 && allocBytes == 0 && MathF.Abs(warmPad - 20f) < 0.01f && warmCount == 2 && !warmBool && !warmMissing && MathF.Abs(warmLen.Value - 20f) < 0.01f && MathF.Abs(warmColor.r - 0x40 / 255f) < 0.01f;

            // Released element throws ObjectDisposedException on custom style read; Destroy inside callback is safe
            var doomedDoc = new Document(100, 100);
            var doomedEl = new Element();
            int destroyCalls = 0;
            doomedEl.OnCustomStyleResolved(_ => { ++destroyCalls; doomedDoc.Destroy(); });
            doomedDoc.Root.Add(doomedEl);
            doomedDoc.Update();
            doc.Destroy();
            bool releasedThrew = false;
            try { _ = leaf.CustomStyle.Has("--accent"); }
            catch (ObjectDisposedException) { releasedThrew = true; }

            r.Put("first", firstOk);
            r.Put("unchanged", unchangedOk);
            r.Put("inherited", inheritedOk);
            r.Put("local", localClassOk && localInlineOk);
            r.Put("fallback", fallbackLocalOk && fallbackInheritedOk && fallbackRootOk);
            r.Put("reload", reloadChangedOk && reloadUnchangedOk && removeSheetOk);
            r.Put("removal", removalOk);
            r.Put("zero_alloc", zeroAllocOk);
            r.Put("alloc_bytes", allocBytes);
            r.Put("lifecycle", destroyCalls == 1 && !doomedDoc.IsValid && releasedThrew);
        });

        [UnmanagedCallersOnly]
        public static int UiWrappedCaret(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var field = new MultilineField();
            field.TheCaretStartsTheNextDrawnLineWithWhiteSpaceFromCodeOrAStyleSheet();
            r.Put("pictures", field.Pictures);
        });

        [UnmanagedCallersOnly]
        public static int UiInteraction(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(320, 240);
            var parent = new Element();
            parent.Style.Width = 200; parent.Style.Height = 100;
            var child = new Element { Focusable = true, Tooltip = "Hint" };
            child.Style.Width = 80; child.Style.Height = 40;
            child.Style.Scale = new Vec2(2, 1);
            child.Style.TransformOrigin = new Offset(0, Length.Percent(0));
            child.Style.TooltipDelay = 0.25f;
            parent.Add(child); doc.Root.Add(parent); doc.Update();
            var world = child.LocalToWorld(new Vec2(3, 4));
            var local = child.WorldToLocal(world);
            var sibling = child.ChangeCoordinatesTo(parent, new Vec2(3, 4));
            bool converted = child.TryChangeCoordinatesTo(parent, new Vec2(3, 4), out var checkedPoint);
            r.Put("coordinates", (MathF.Abs(local.x - 3) < 0.001f && MathF.Abs(local.y - 4) < 0.001f && MathF.Abs(sibling.x - 6) < 0.001f && converted && checkedPoint == sibling).ToString());
            r.Put("tooltip", (child.Tooltip == "Hint" && child.Style.TooltipDelay == 0.25f && child.Style.TransformOrigin.X.Value == 0).ToString());
            int gain = 0, loss = 0;
            child.OnFocus(_ => ++gain); child.OnBlur(_ => ++loss);
            child.Focus(); child.Blur(); child.Blur(); child.Focus();
            r.Put("focus", $"{gain} {loss}");
            string order = "";
            Action<Jage.UI.PointerEvent> capture = e => { order += "c"; if (!e.TrickleDown) order += "bad"; };
            Action<Jage.UI.PointerEvent> bubble = _ => order += "b";
            parent.OnPointerDown(capture, true); child.OnPointerDown(bubble);
            doc.Pointer(Abi.JAGE_UI_POINTER_DOWN, new Vec2(10, 10), pointerId: 7);
            doc.Pointer(Abi.JAGE_UI_POINTER_UP, new Vec2(10, 10), pointerId: 7);
            parent.OffPointerDown(capture, true); child.OffPointerDown(bubble);
            int moves = 0, cancels = 0;
            Action<Jage.UI.PointerEvent> move = e => { if (e.PointerId == 7) ++moves; };
            Action<Jage.UI.PointerEvent> cancel = e => { if (e.Kind == PointerKind.Cancel) ++cancels; };
            child.OnPointerMove(move); child.OnPointerCancel(cancel);
            bool captured = child.CapturePointer(7) && parent.CapturePointer(9);
            doc.Pointer(Abi.JAGE_UI_POINTER_MOVE, new Vec2(500, 500), pointerId: 7);
            doc.Pointer(Abi.JAGE_UI_POINTER_UP, new Vec2(500, 500), pointerId: 7);
            captured &= child.HasPointerCapture(7) && parent.HasPointerCapture(9);
            child.ReleasePointer(7);
            captured &= !child.HasPointerCapture(7);
            child.CapturePointer(7);
            doc.Pointer(Abi.JAGE_UI_POINTER_CANCEL, default, pointerId: 7);
            child.OffPointerMove(move); child.OffPointerCancel(cancel);
            parent.ReleasePointer(9);
            Action<Jage.UI.PointerEvent> unused = _ => { };
            child.OnPointerUp(unused, true); child.OffPointerUp(unused, true);
            child.OnWheel(unused, true); child.OffWheel(unused, true);
            child.OnPointerCancel(unused, true); child.OffPointerCancel(unused, true);
            r.Put("pointer", $"{order} {captured} {moves} {cancels} {child.HasPointerCapture(7)}");
            int keys = 0;
            Action<Jage.UI.KeyEvent> key = e => { if (e.KeyCode == Key.B && e.Shift && e.Ctrl && e.Alt && e.Super && !e.Repeat) ++keys; };
            child.OnKeyDown(key); child.OnKeyUp(key, true);
            doc.Key(Key.B, Abi.JAGE_MOD_SHIFT | Abi.JAGE_MOD_CONTROL | Abi.JAGE_MOD_ALT | Abi.JAGE_MOD_SUPER);
            doc.KeyUp(Key.B, Abi.JAGE_MOD_SHIFT | Abi.JAGE_MOD_CONTROL | Abi.JAGE_MOD_ALT | Abi.JAGE_MOD_SUPER);
            child.OffKeyDown(key); child.OffKeyUp(key, true);
            r.Put("keys", keys.ToString());
            Action<Jage.UI.PointerEvent> countMove = _ => ++moves;
            Action<Jage.UI.KeyEvent> countKey = _ => ++keys;
            Action<NavigationMoveEvent> countNavigation = e => e.PreventDefault();
            child.OnPointerMove(countMove, true); child.OnKeyDown(countKey); child.OnNavigationMove(countNavigation);
            child.CapturePointer(7);
            for (int i = 0; i < 16; ++i) { doc.Pointer(Abi.JAGE_UI_POINTER_MOVE, default, pointerId: 7); doc.Key(Key.B); doc.Key(Key.Down); }
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 32; ++i) { doc.Pointer(Abi.JAGE_UI_POINTER_MOVE, default, pointerId: 7); doc.Key(Key.B); doc.Key(Key.Down); }
            long allocated = before.Bytes;
            child.ReleasePointer(7); child.OffPointerMove(countMove, true); child.OffKeyDown(countKey); child.OffNavigationMove(countNavigation);
            r.Put("allocated", allocated.ToString());
            using (var sent = Jage.UI.PointerEvent.Move(new PointerInput { PointerId = 11, Position = new Vec2(10, 10) })) child.Send(sent);
            var field = new TextField { Multiline = true };
            field.Style.Height = 30; doc.Root.Add(field); doc.Update(); field.Focus();
            doc.Type("abcd\nx\nabcd"); doc.Key(Key.Up); doc.Key(Key.Up);
            bool multiline = field.CaretIndex == 4;
            field.CaretIndex = 11; doc.Key(Key.Enter); doc.Type("z");
            multiline &= field.Value == "abcd\nx\nabcd\nz" && field.Multiline && field.ScrollOffset.y >= 0;
            field.ScrollOffset = default;
            r.Put("multiline", multiline.ToString());
            var list = new ListView { FixedRowHeight = 20, ItemCount = 400000 };
            list.Style.Height = 60; list.Style.Width = 100; list.Style.BorderTopWidth = 0; list.Style.BorderBottomWidth = 0;
            list.Style.Position = Position.Absolute; list.Style.Left = 210; list.Style.Top = 0;
            int binds = 0, selection = -1;
            Action<Element, int> bind = (row, index) => { ++binds; ((Label)row).Text = index.ToString(); };
            Action<ValueChange<int>> selected = e => selection = e.Value;
            list.OnBindRow(bind); list.OnValueChanged(selected); doc.Root.Add(list); doc.Update();
            bool virtualized = list.ChildCount == 4 && binds == 4;
            doc.Update(); virtualized &= binds == 4;
            list.ScrollOffset = new Vec2(0, 20); doc.Update(); virtualized &= binds == 5;
            list.SelectedIndex = 399999; doc.Update();
            virtualized &= list.SelectedIndex == 399999 && selection == 399999 && list.ChildCount == 4;
            list.ScrollToIndex(0); list.RefreshItems(); doc.Update();
            virtualized &= list.ScrollOffset.y == 0 && list.FixedRowHeight == 20 && list.ItemCount == 400000;
            list.OffBindRow(bind); list.OffValueChanged(selected);
            r.Put("list", virtualized.ToString());
            var settings = new PanelSettings { SortingOrder = 5 };
            doc.Panel = settings.Clone();
            bool sorting = doc.SortingOrder == 5;
            doc.SortingOrder = -3;
            r.Put("sorting", (sorting && doc.SortingOrder == -3).ToString());
            var pixels = new byte[320 * 240 * 4];
            static int Red(byte[] p) { int n = 0; for (int i = 0; i < p.Length; i += 4) if (p[i] > 150 && p[i + 1] < 80 && p[i + 2] < 80) ++n; return n; }
            bool rendered = doc.Render(pixels, 320, 240);
            int without = Red(pixels);
            parent.Paint += c => c.Painter.DrawText("Text", new Vec2(4, 4), new Color(1, 0, 0));
            parent.Repaint(); doc.Update();
            rendered &= doc.Render(pixels, 320, 240);
            r.Put("paint", rendered ? (Red(pixels) > without).ToString() : "no device");
            doc.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int UiSelectionAndCapture(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var rect = new Rect(1, 2, 3, 4);
            bool rectOk = rect.Position == new Vec2(1, 2) && rect.Size == new Vec2(3, 4);
            rect.Position = new Vec2(5, 6);
            rect.Size = new Vec2(7, 8);
            rectOk &= rect.x == 5 && rect.y == 6 && rect.width == 7 && rect.height == 8;
            r.Put("rect", rectOk.ToString());
            var doc = new Document(320, 240);
            var a = new Button(); a.Style.Width = 40; a.Style.Height = 30; a.Style.FlexDirection = FlexDirection.Row;
            var b = new Button(); b.Style.Width = 40; b.Style.Height = 30; b.Style.FlexDirection = FlexDirection.RowReverse;
            var c = new Element(); c.Style.FlexDirection = FlexDirection.ColumnReverse;
            var leaf = new Label("leaf");
            c.Add(leaf);
            doc.Root.Add(a); doc.Root.Add(b); doc.Root.Add(c);
            doc.Update();
            bool containsOk = doc.Root.Contains(leaf) && c.Contains(leaf) && !c.Contains(c) && !a.Contains(leaf) && !c.Contains(null);
            r.Put("contains", containsOk.ToString());
            bool flexOk = doc.Root.ComputedStyle.FlexDirection == FlexDirection.Column
                && a.ComputedStyle.FlexDirection == FlexDirection.Row
                && b.ComputedStyle.FlexDirection == FlexDirection.RowReverse
                && c.ComputedStyle.FlexDirection == FlexDirection.ColumnReverse
                && Jage.UI.PointerEvent.WheelStep == 40f;
            r.Put("flex", flexOk.ToString());
            int lostA = 0, lostB = 0;
            uint lastId = 0;
            Action<Jage.UI.PointerEvent> onLostA = e => { ++lostA; lastId = e.PointerId; };
            Action<Jage.UI.PointerEvent> onLostB = e => { ++lostB; lastId = e.PointerId; };
            a.OnPointerCaptureOut(onLostA); b.OnPointerCaptureOut(onLostB);
            a.CapturePointer(7); b.CapturePointer(7); b.ReleasePointer(7);
            a.CapturePointer(5); doc.Pointer(Abi.JAGE_UI_POINTER_CANCEL, default, pointerId: 5);
            a.OffPointerCaptureOut(onLostA);
            a.CapturePointer(3); a.ReleasePointer(3);
            b.OffPointerCaptureOut(onLostB);
            r.Put("capture_out", $"{lostA} {lostB} {lastId}");
            var field = new TextField { Multiline = true };
            field.Style.Width = 120; field.Style.Height = 24;
            doc.Root.Add(field);
            doc.Update();
            bool defaultsOk = !field.SelectAllOnFocus && !field.SelectAllOnMouseUp && field.VerticalScrollbar == ScrollbarVisibility.Hidden;
            field.VerticalScrollbar = ScrollbarVisibility.Auto;
            bool scrollbarOk = field.VerticalScrollbar == ScrollbarVisibility.Auto;
            field.VerticalScrollbar = ScrollbarVisibility.AlwaysVisible;
            scrollbarOk &= field.VerticalScrollbar == ScrollbarVisibility.AlwaysVisible;
            field.VerticalScrollbar = ScrollbarVisibility.Hidden;
            scrollbarOk &= field.VerticalScrollbar == ScrollbarVisibility.Hidden;
            field.Value = "hello";
            field.CaretIndex = 2;
            field.Focus();
            bool selOk = field.CaretIndex == 2 && field.SelectionIndex == 2;
            field.SelectRange(4, 1);
            selOk &= field.CaretIndex == 4 && field.SelectionIndex == 1;
            doc.Type("Z");
            selOk &= field.Value == "hZo" && field.CaretIndex == 2 && field.SelectionIndex == 2;
            field.Blur();
            field.SelectAllOnFocus = true;
            field.Focus();
            selOk &= field.SelectionIndex == 0 && field.CaretIndex == 3;
            field.Blur();
            field.SelectAllOnFocus = false;
            field.SelectAllOnMouseUp = true;
            var fbox = field.WorldBound;
            doc.Click(new Vec2(fbox.x + 2, fbox.y + 4));
            selOk &= field.SelectionIndex == 0 && field.CaretIndex == 3;
            r.Put("textfield", $"{defaultsOk} {scrollbarOk} {selOk}");
            doc.Destroy();
        });

        // a password field through the surface; its document stays for the host to read the UI dump, UiPasswordFieldEnd destroys it
        private static Document? _passwordDoc;
        [UnmanagedCallersOnly]
        public static int UiPasswordField(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(200, 60);
            _passwordDoc = doc;
            var field = new TextField { IsPassword = true, MaskChar = '*' };
            field.Style.Width = 120; field.Style.Height = 24;
            doc.Root.Add(field);
            field.Value = "s3cre\u0301t";
            doc.Update();
            field.Focus();
            field.CaretIndex = 5;
            r.Put("caret", field.CaretIndex);
            doc.Type("Z");
            r.Put("value", field.Value);
            r.Put("text", field.Text == field.Value);
            r.Put("mask", field.MaskChar);
            field.MaskChar = '\u0301';
            r.Put("mask_refused", field.MaskChar);
            field.SetAttribute("text", "authored");
            field.Value = "s3crZe\u0301t";
            r.Put("attribute", field.GetAttribute("text") ?? "null");
            field.IsPasswordRevealed = true;
            doc.Update();
            r.Put("revealed", $"{field.IsPassword} {field.IsPasswordRevealed}");
            field.Blur();
            r.Put("blurred", field.IsPasswordRevealed);
        });

        // a labelled password field (a wrapper, a caption and the input), a throwing change handler and a silent clear without a listener
        [UnmanagedCallersOnly]
        public static int UiLabelledPasswordField(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(300, 120);
            _passwordDoc = doc;
            var field = new TextField("Password") { IsPassword = true };
            doc.Root.Add(field);
            field.SetAttribute("text", "q29-authored-secret");
            field.Value = "replacement";
            doc.Update();
            int focused = 0, blurred = 0;
            bool targetIsField = false;
            field.OnFocus(e => { ++focused; targetIsField = ReferenceEquals(e.Target, field); });
            field.OnBlur(_ => ++blurred);
            field.Focus();
            r.Put("focus_target", targetIsField);
            r.Put("is_focused", field.IsFocused);
            r.Put("document_focused", ReferenceEquals(doc.Focused, field));
            r.Put("on_focus", focused);
            doc.Type("q29-typed");
            r.Put("value", field.Value);
            r.Put("attribute", field.GetAttribute("text") ?? "null");
            int calls = 0;
            field.OnValueChanged(_ => { ++calls; throw new InvalidOperationException("handler refused the change"); });
            doc.Type("Z");
            r.Put("thrown", calls);
            var plain = new TextField { IsPassword = true };
            plain.Style.Width = 120; plain.Style.Height = 24;
            doc.Root.Add(plain);
            plain.SetValueWithoutNotify("");
            doc.Update();
            plain.Focus();
            doc.Type("q29-cleared");
            plain.SetValueWithoutNotify("");
            r.Put("cleared", plain.Value.Length);
            r.Put("on_blur", blurred);
            field.RemoveClass("jage-text-field");
            field.SetAttribute("class", "other");
            field.SetAttribute("text", "q29-set-on-field");
            field.SetAttribute("label", "Password");
            r.Put("attribute_after_unclass", field.GetAttribute("text") ?? "null");
            doc.Update();
        });

        // a labelled field and a labelled password field: label, loc and bind-loc reach each caption, text and bind the input; terms from the host
        [UnmanagedCallersOnly]
        public static int UiLabelledFieldCaption(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(400, 120);
            _passwordDoc = doc;
            r.Put("language", doc.SetLanguage(r.Out + ".terms", "en"));
            var user = new TextField("User");
            var pw = new TextField("Pw") { IsPassword = true };
            doc.Root.Add(user);
            doc.Root.Add(pw);
            doc.Update();
            foreach (var (field, name, typed) in new[] { (user, "user", "plain-typed"), (pw, "pw", "q29-pw-typed") })
            {
                field.SetAttribute("placeholder", "Type here");
                r.Put("hint_" + name, field[1].GetAttribute("placeholder") ?? "");
                field.Focus();
                doc.Type(typed);
                field.SetAttribute("label", "Username");
                r.Put("label_" + name, $"{field.GetAttribute("label")}|{field.Value}");
                field.SetAttribute("loc", "login/user");
                doc.SetLanguage(null, "en");
                r.Put("loc_" + name, $"{field.GetAttribute("label")}|{field.Value}");
                field.SetAttribute("bind-loc", "login.caption");
            }
            pw.SetAttribute("bind", "login.secret");
            doc.SetData("{\"login\": {\"caption\": \"login/account\", \"secret\": \"q29-data\"}}");
            doc.Update();
            doc.SetLanguage(null, "de");
            doc.Update();
            r.Put("final_user", $"{user.GetAttribute("label")}|{user.Value}");
            r.Put("final_pw", $"{pw.GetAttribute("label")}|{pw.Value}|{pw.GetAttribute("text")}|{pw.GetAttribute("bind")}");
            r.Put("wrapper", (ulong)typeof(Element).GetField("_handle", BindingFlags.NonPublic | BindingFlags.Instance)!.GetValue(pw)!);
        });

        // a C#-built labelled password field kept for the host's profile of its texts; the wrapper's handle by reflection
        [UnmanagedCallersOnly]
        public static int UiProfileLabelledPassword(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(300, 80);
            _passwordDoc = doc;
            var field = new TextField("Pw") { IsPassword = true };
            doc.Root.Add(field);
            field.Value = "abc";
            doc.Update();
            r.Put("wrapper", (ulong)typeof(Element).GetField("_handle", BindingFlags.NonPublic | BindingFlags.Instance)!.GetValue(field)!);
        });

        [UnmanagedCallersOnly]
        public static int UiPasswordFieldEnd(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _passwordDoc?.Destroy();
            _passwordDoc = null;
            r.Put("ended", true);
        });

        [UnmanagedCallersOnly]
        public static int UiNumberField(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(320, 480);
            doc.Load("<UI><NumberField name=\"width\" value=\"10\" low=\"1\" high=\"100\" decimal-places=\"1\" unit=\"mm\"/></UI>");
            var field = doc.Root.Find<NumberField>("width")!;
            int changes = 0, confirms = 0;
            double confirmed = 0;
            field.OnValueChanged(_ => ++changes);
            field.OnConfirmed(value => { ++confirms; confirmed = value; });
            doc.Update();
            field.Focus();
            for (int i = 0; i < 4; ++i) doc.Key(Key.Backspace);
            doc.Key(Key.D2);
            doc.Key(Key.D5);
            doc.Key(Key.Period);
            doc.Key(Key.D5);
            doc.Key(Key.Enter);
            r.Put("number", field.Value.ToString(CultureInfo.InvariantCulture));
            r.Put("settings", field.LowValue + " " + field.HighValue + " " + field.DecimalPlaces + " " + field.Unit);
            r.Put("events", (changes > 0) + " " + confirms + " " + confirmed.ToString(CultureInfo.InvariantCulture));
            doc.Key(Key.Enter);
            doc.Key(Key.Backspace);
            doc.Key(Key.Escape);
            r.Put("cancel", field.Value.ToString(CultureInfo.InvariantCulture));
            var created = new NumberField { LowValue = 2, HighValue = 20, DecimalPlaces = 0, Unit = "px" };
            created.SetValueWithoutNotify(4);
            doc.Root.Add(created);
            doc.Update();
            r.Put("created", created.Text + " " + created.Unit);
            doc.Destroy();
        });

        // a field focused in the step that shows its box, by a property and by a class, then one whose box stays hidden
        [UnmanagedCallersOnly]
        public static int UiFocusInShownBox(byte* utf8, int length) => Call(utf8, length, r =>
        {
            foreach (string way in new[] { "display", "visibility", "display_class", "visibility_class" })
            {
                var doc = new Document(300, 160);
                doc.AddStyle(new StyleSheet("hiding", ".shut { display: none; } .veiled { visibility: hidden; }"));
                var old = new TextField { Name = "old" };
                var box = new Element { Name = way };
                var field = new TextField { Name = "chat" };
                foreach (TextField f in new[] { old, field }) { f.Style.Width = 120; f.Style.Height = 24; }
                box.Add(field);
                doc.Root.Add(old);
                doc.Root.Add(box);
                void Show(bool on)
                {
                    switch (way)
                    {
                        case "display": box.Style.Display = on ? Display.Flex : Display.None; break;
                        case "visibility": box.Style.Visibility = on ? Visibility.Visible : Visibility.Hidden; break;
                        case "display_class": box.SetClass("shut", !on); break;
                        default: box.SetClass("veiled", !on); break;
                    }
                }
                Show(false);
                doc.Update();
                old.Focus();
                string order = "";
                old.OnBlur(_ => order += "old-");
                field.OnFocus(_ => order += "chat+");
                field.Focus();
                field.Focus();
                doc.Update();
                string hidden = old.IsFocused + " " + order;
                Show(true);
                field.Focus();
                doc.Update();
                doc.Type("hi");
                r.Put(way, $"{hidden}{field.IsFocused} {order} {field.Value}");
                doc.Destroy();
            }
        });

        // a dropdown filled from C#: its texts hold a comma, a bar and a backslash; a pick from the open list; a list of markup; the two words of a long list
        [UnmanagedCallersOnly]
        public static int UiDropdown(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(320, 480);
            doc.Load("<UI><Dropdown name=\"size\" choices=\"One,Two\" style=\"width: 160px; height: 24px\"/></UI>");
            var field = doc.Root.Find<Dropdown>("size")!;
            string Read() => string.Join(';', field.Choices);
            void Open() { var b = field.WorldBound; doc.Click(new Vec2(b.x + 8, b.y + 8)); doc.Update(); }
            string[] Texts(string of) { var texts = new System.Collections.Generic.List<string>(); foreach (var e in doc.Root.Query<Label>(className: of)) texts.Add(e.Text); return texts.ToArray(); }
            doc.Update();
            r.Put("markup", Read());
            field.Choices = new[] { "1,280 x 800", "a|b", "c\\d" };
            r.Put("read", Read());
            var picks = new System.Collections.Generic.List<string>();
            field.OnValueChanged(e => picks.Add(e.Previous + ">" + e.Value));
            doc.Update();
            Open();
            r.Put("open", string.Join(';', Texts("jage-dropdown__item")));
            doc.Key(Key.Down);
            doc.Key(Key.Enter);
            doc.Update();
            r.Put("pick", field.Index + " " + Texts("jage-dropdown__label")[0]);
            field.Index = 0;
            doc.Update();
            r.Put("set", field.Index + " " + Texts("jage-dropdown__label")[0]);
            r.Put("events", string.Join(' ', picks));
            field.Choices = new[] { "a", "" };
            r.Put("refused", Read());
            field.Choices = new[] { "1", "2", "3", "4", "5", "6", "7", "8" };
            field.FilterText = "Suchen";
            field.EmptyText = "Nichts gefunden";
            doc.Update();
            Open();
            r.Put("words", Texts("jage-dropdown__filter")[0] + ";" + Texts("jage-dropdown__empty")[0]);
            doc.Destroy();
        });

        // a key and the mouse injected as device states, a device key by its raw code: what the surface reads in the input frame
        [UnmanagedCallersOnly]
        public static int Input(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.Inject(Keyboard.Current!, new KeyboardState(Key.A));
            Jage.Input.Input.Inject(Mouse.Current!, new MouseState { PositionFromTop = new Vec2(30, 40), Buttons = 1 });
            Jage.Input.Input.Update();
            var keyboard = Keyboard.Current!;
            r.Put("a.down", keyboard[Key.A].IsPressed);
            r.Put("a.pressed", keyboard[Key.A].WasPressed);
            r.Put("b.down", keyboard[Key.B].IsPressed);
            r.Put("mouse", $"{Mouse.Current!.Position.x} {Mouse.Current!.Position.y}");
            r.Put("left", Mouse.Current!.Left.IsPressed);
            r.Put("native", $"{keyboard.NativeKey(1015).IsPressed} {keyboard.NativeKey(1015).WasPressed} {keyboard.NativeKey(1016).IsPressed} {keyboard.NativeKey(1015).Path}");
        });

        // touches routed by the UI frame to C# pointer callbacks: a finger on an element is held by the UI from its first frame, one beside it is not
        [UnmanagedCallersOnly]
        public static int TouchDispatch(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(320, 240);
            var pad = new Element();
            pad.Style.Position = Position.Absolute;
            pad.Style.Left = 20; pad.Style.Top = 20; pad.Style.Width = 100; pad.Style.Height = 100;
            doc.Root.Add(pad); doc.Update();
            int downs = 0, moves = 0, ups = 0;
            uint pointer = 0;
            bool held = true, free = true;
            Action<Jage.UI.PointerEvent> down = e => { ++downs; pointer = e.PointerId; };
            Action<Jage.UI.PointerEvent> move = _ => ++moves;
            Action<Jage.UI.PointerEvent> up = _ => ++ups;
            pad.OnPointerDown(down); pad.OnPointerMove(move); pad.OnPointerUp(up);
            void Round(float x)
            {
                Jage.Input.Input.InjectTouch(4, TouchPhase.Began, new Vec2(50, 50));
                Jage.Input.Input.InjectTouch(9, TouchPhase.Began, new Vec2(250, 200));
                Jage.Input.Input.Update();
                held &= Jage.Input.Input.TryGetTouch(4, out var a) && a.HeldByUi;
                free &= Jage.Input.Input.TryGetTouch(9, out var b) && !b.HeldByUi;
                Engine.Api->services_frame(1f / 60f);
                Jage.Input.Input.InjectTouch(4, TouchPhase.Moved, new Vec2(x, 60));
                Jage.Input.Input.InjectTouch(9, TouchPhase.Moved, new Vec2(260, 210));
                Jage.Input.Input.Update();
                Engine.Api->services_frame(1f / 60f);
                Jage.Input.Input.InjectTouch(4, TouchPhase.Ended, new Vec2(x, 60));
                Jage.Input.Input.InjectTouch(9, TouchPhase.Ended, new Vec2(260, 210));
                Jage.Input.Input.Update();
                Engine.Api->services_frame(1f / 60f);
            }
            for (int i = 0; i < 4; ++i) Round(60 + i);
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 16; ++i) Round(70 + i);
            long allocated = before.Bytes;
            pad.OffPointerDown(down); pad.OffPointerMove(move); pad.OffPointerUp(up);
            r.Put("touch", $"{downs} {moves} {ups} {pointer} {held} {free}");
            r.Put("allocated", allocated.ToString());
        });

        [UnmanagedCallersOnly]
        public static int Touches(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.InjectTouch(41, TouchPhase.Began, new Vec2(40, 60));
            Jage.Input.Input.InjectTouch(73, TouchPhase.Began, new Vec2(160, 60));
            Jage.Input.Input.Update();
            bool indexed = Jage.Input.Input.GetTouch(0, out var first);
            bool identified = Jage.Input.Input.TryGetTouch(73, out var second);
            r.Put("began", $"{Jage.Input.Input.TouchCount} {indexed} {first.Id} {first.Phase} {identified} {second.Id} {second.Phase}");
            r.Put("position", $"{first.Position.x} {first.Position.y} {first.NormalizedPosition.x} {first.NormalizedPosition.y} {first.Delta.x} {first.TimestampNanoseconds} {first.IsMouse}");
            Jage.Input.Input.InjectTouch(41, TouchPhase.Moved, new Vec2(80, 40));
            Jage.Input.Input.Update();
            Jage.Input.Input.TryGetTouch(41, out first);
            Jage.Input.Input.TryGetTouch(73, out second);
            r.Put("moved", $"{first.Phase} {first.Delta.x} {first.Delta.y} {second.Phase} {second.Delta.x}");
            var before = ThreadAllocations.StartEmpty();
            bool reads = true;
            for (int i = 0; i < 100; ++i)
                reads &= Jage.Input.Input.TouchCount == 2 && Jage.Input.Input.GetTouch(0, out first) && Jage.Input.Input.TryGetTouch(73, out second);
            long allocated = before.Bytes;
            r.Put("reads", $"{reads} {allocated}");
            Jage.Input.Input.InjectTouch(41, TouchPhase.Ended, new Vec2(80, 40));
            Jage.Input.Input.InjectTouch(73, TouchPhase.Cancelled, new Vec2(160, 60));
            Jage.Input.Input.Update();
            Jage.Input.Input.TryGetTouch(41, out first);
            Jage.Input.Input.TryGetTouch(73, out second);
            r.Put("terminal", $"{Jage.Input.Input.TouchCount} {first.Phase} {second.Phase}");
            Jage.Input.Input.Update();
            r.Put("absent", $"{Jage.Input.Input.TouchCount} {Jage.Input.Input.GetTouch(0, out first)} {Jage.Input.Input.TryGetTouch(73, out second)}");
        });

        // snapshots every gamepad control through InputActionMap on Gamepad.Current for cross-backend parity tests
        [UnmanagedCallersOnly]
        public static int InputActionsGamepadSnapshot(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var map = new InputActionMap("parity");
            var lx = map.Add("LX", InputActionKind.Axis).Bind("<Gamepad>/leftStick/x");
            var ly = map.Add("LY", InputActionKind.Axis).Bind("<Gamepad>/leftStick/y");
            var rx = map.Add("RX", InputActionKind.Axis).Bind("<Gamepad>/rightStick/x");
            var ry = map.Add("RY", InputActionKind.Axis).Bind("<Gamepad>/rightStick/y");
            var lt = map.Add("LT", InputActionKind.Axis).Bind("<Gamepad>/leftTrigger");
            var rt = map.Add("RT", InputActionKind.Axis).Bind("<Gamepad>/rightTrigger");
            var south = map.Add("South", InputActionKind.Button).Bind("<Gamepad>/buttonSouth");
            var east = map.Add("East", InputActionKind.Button).Bind("<Gamepad>/buttonEast");
            var west = map.Add("West", InputActionKind.Button).Bind("<Gamepad>/buttonWest");
            var north = map.Add("North", InputActionKind.Button).Bind("<Gamepad>/buttonNorth");
            var lb = map.Add("LB", InputActionKind.Button).Bind("<Gamepad>/leftShoulder");
            var rb = map.Add("RB", InputActionKind.Button).Bind("<Gamepad>/rightShoulder");
            var start = map.Add("Start", InputActionKind.Button).Bind("<Gamepad>/start");
            var select = map.Add("Select", InputActionKind.Button).Bind("<Gamepad>/select");
            var ls = map.Add("LS", InputActionKind.Button).Bind("<Gamepad>/leftStickPress");
            var rs = map.Add("RS", InputActionKind.Button).Bind("<Gamepad>/rightStickPress");
            var du = map.Add("DU", InputActionKind.Button).Bind("<Gamepad>/dpad/up");
            var dr = map.Add("DR", InputActionKind.Button).Bind("<Gamepad>/dpad/right");
            var dd = map.Add("DD", InputActionKind.Button).Bind("<Gamepad>/dpad/down");
            var dl = map.Add("DL", InputActionKind.Button).Bind("<Gamepad>/dpad/left");
            map.Enable();
            static string Fmt(float v) => (v == 0f ? 0f : v).ToString("0.###", CultureInfo.InvariantCulture);
            r.Put("lx", Fmt(lx.Value));
            r.Put("ly", Fmt(ly.Value));
            r.Put("rx", Fmt(rx.Value));
            r.Put("ry", Fmt(ry.Value));
            r.Put("lt", Fmt(lt.Value));
            r.Put("rt", Fmt(rt.Value));
            r.Put("south", south.IsPressed);
            r.Put("east", east.IsPressed);
            r.Put("west", west.IsPressed);
            r.Put("north", north.IsPressed);
            r.Put("lb", lb.IsPressed);
            r.Put("rb", rb.IsPressed);
            r.Put("start", start.IsPressed);
            r.Put("select", select.IsPressed);
            r.Put("ls", ls.IsPressed);
            r.Put("rs", rs.IsPressed);
            r.Put("du", du.IsPressed);
            r.Put("dr", dr.IsPressed);
            r.Put("dd", dd.IsPressed);
            r.Put("dl", dl.IsPressed);
        });

        // local input users: join on button with two virtual pads, reject duplicate join, independent rebinding, unplug/reconnect recovery, leave/rejoin, combined K/M scheme
        [UnmanagedCallersOnly]
        public static int InputUsersFlow(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();

            var pad0 = Gamepad.AddVirtual(InputDeviceClass.GamepadLetters);
            var pad1 = Gamepad.AddVirtual(InputDeviceClass.GamepadShapes);
            Jage.Input.Input.Update();

            using var template = new InputActionMap("gameplay");
            template.Add("Jump", InputActionKind.Button).Bind("<Gamepad>/buttonSouth").Bind("<Keyboard>/space");
            template.Add("Fire", InputActionKind.Button).Bind("<Gamepad>/rightShoulder").Bind("<Mouse>/leftButton");
            template.Add("MoveX", InputActionKind.Axis).Bind("<Gamepad>/leftStick/x").BindAxis("<Keyboard>/a", "<Keyboard>/d");

            using var mgr = new InputUserManager(template);
            var log = new List<string>();
            mgr.UserJoined += u => log.Add($"joined:{u.PlayerIndex}:{u.Scheme.Name}:{u.DeviceClass}");
            mgr.UserLeft += u => log.Add($"left:{u.PlayerIndex}");
            mgr.DeviceLost += u => log.Add($"lost:{u.PlayerIndex}");
            mgr.DeviceRegained += u => log.Add($"regained:{u.PlayerIndex}");
            mgr.JoinRejected += e => log.Add($"rejected:{e.RejectReason}:{e.Devices}");

            void Step(Key[]? keys, MouseState? mouse, Gamepad? pA, GamepadState? sA, Gamepad? pB, GamepadState? sB)
            {
                if (keys != null) Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(keys));
                if (mouse.HasValue) Jage.Input.Input.Inject(Mouse.Current, mouse.Value);
                if (pA != null && sA.HasValue) Jage.Input.Input.Inject(pA, sA.Value);
                if (pB != null && sB.HasValue) Jage.Input.Input.Inject(pB, sB.Value);
                Jage.Input.Input.Update();
            }

            // 1. Join User 0 on pad0 South, then User 1 on pad1 Start.
            Step(null, null, pad0, new GamepadState().WithButton(GamepadButton.South), pad1, new GamepadState());
            var u0 = mgr.UserForGamepad(pad0.Slot);
            bool u0JoinJumpEdge = u0 != null && u0.ActionMap["Jump"].WasPressed;
            Services.EndFrame(0);

            Step(null, null, pad0, new GamepadState(), pad1, new GamepadState().WithButton(GamepadButton.Start));
            var u1 = mgr.UserForGamepad(pad1.Slot);
            r.Put("join.count", mgr.Users.Count);
            r.Put("join.ids_distinct", u0 != null && u1 != null && u0.Id != u1.Id && u0.PlayerIndex == 0 && u1.PlayerIndex == 1);
            r.Put("join.no_spurious_edge", !u0JoinJumpEdge);
            Services.EndFrame(0);

            // 2. Reject second join on paired pad0 (button) and paired pad1 (explicit).
            Step(null, null, pad0, new GamepadState().WithButton(GamepadButton.South), pad1, new GamepadState());
            bool dupButtonRejected = mgr.Users.Count == 2 && u0!.ActionMap["Jump"].WasPressed && !u1!.ActionMap["Jump"].IsPressed;
            var dupExplicit = mgr.JoinGamepad(pad1, out var explicitReason);
            r.Put("dup.rejected", dupButtonRejected && dupExplicit == null && explicitReason == JoinRejectReason.AlreadyPaired);
            Services.EndFrame(0);

            // 3. Rebind u0's Jump to East without affecting u1 or template.
            mgr.JoiningEnabled = false;
            u0!.ActionMap["Jump"].SetBinding(0, "<Gamepad>/buttonEast");
            Step(null, null, pad0, new GamepadState(), pad1, new GamepadState());
            Services.EndFrame(0);

            Step(null, null,
                pad0, new GamepadState { LeftStick = new Vec2(0.75f, 0f) }.WithButton(GamepadButton.East),
                pad1, new GamepadState { LeftStick = new Vec2(-0.6f, 0f) }.WithButton(GamepadButton.South));
            bool rebindIsolated = u0.ActionMap["Jump"].WasPressed && u1!.ActionMap["Jump"].WasPressed &&
                                  u0.ActionMap["MoveX"].Value > 0.5f && u1.ActionMap["MoveX"].Value < -0.4f;
            Services.EndFrame(0);

            Step(null, null, pad0, new GamepadState().WithButton(GamepadButton.South), pad1, new GamepadState().WithButton(GamepadButton.East));
            bool noCrossLeak = !u0.ActionMap["Jump"].IsPressed && !u1!.ActionMap["Jump"].IsPressed;
            r.Put("rebind.isolated", rebindIsolated && noCrossLeak);
            Services.EndFrame(0);

            // 4. Unplug pad0 -> u0 receives DeviceLost (and reads neutral) while u1 keeps working; reconnect pad0 -> u0 receives DeviceRegained.
            int u0LostCount = 0, u0RegainedCount = 0, u1LostCount = 0;
            u0.DeviceLost += _ => ++u0LostCount;
            u0.DeviceRegained += _ => ++u0RegainedCount;
            u1!.DeviceLost += _ => ++u1LostCount;

            pad0.RemoveVirtual();
            Step(null, null, null, null, pad1, new GamepadState().WithButton(GamepadButton.South));
            bool lostRight = u0LostCount == 1 && u1LostCount == 0 && u0.IsDeviceLost && !u1.IsDeviceLost &&
                             !u0.ActionMap["Jump"].IsPressed && u1.ActionMap["Jump"].WasPressed;
            Services.EndFrame(0);

            var pad0Back = Gamepad.AddVirtual(InputDeviceClass.GamepadLetters);
            Step(null, null, pad0Back, new GamepadState(), pad1, new GamepadState());
            bool regainedRight = u0RegainedCount == 1 && !u0.IsDeviceLost && u0.GamepadSlot == (int)pad0Back.Slot;
            Services.EndFrame(0);

            Step(null, null, pad0Back, new GamepadState().WithButton(GamepadButton.East), pad1, new GamepadState());
            bool regainedAction = u0.ActionMap["Jump"].WasPressed && !u1.ActionMap["Jump"].IsPressed;
            r.Put("recover.ok", lostRight && regainedRight && regainedAction);
            Services.EndFrame(0);

            // 5. Leave u0, then rejoin on pad0Back -> fresh user id on index 0 with template South binding.
            uint oldId = u0.Id;
            int u0LeftCount = 0;
            u0.Left += _ => ++u0LeftCount;
            u0.Leave();
            Step(null, null, pad0Back, new GamepadState(), pad1, new GamepadState());
            Services.EndFrame(0);

            mgr.JoiningEnabled = true;
            Step(null, null, pad0Back, new GamepadState().WithButton(GamepadButton.South), pad1, new GamepadState());
            var u2 = mgr.UserForGamepad(pad0Back.Slot);
            Services.EndFrame(0);

            Step(null, null, pad0Back, new GamepadState(), pad1, new GamepadState());
            Services.EndFrame(0);
            Step(null, null, pad0Back, new GamepadState().WithButton(GamepadButton.South), pad1, new GamepadState());
            bool rejoinOk = u0LeftCount == 1 && !u0.IsActive && u2 != null && u2.Id != oldId && u2.PlayerIndex == 0 &&
                            mgr.Users.Count == 2 && u2.ActionMap["Jump"].WasPressed && !u1.ActionMap["Jump"].IsPressed;
            r.Put("rejoin.ok", rejoinOk);
            Services.EndFrame(0);

            // 6. Combined Keyboard + Mouse scheme joins on Enter, rejects mouse duplicate join, routes Space + Left click + A/D only to K/M user.
            Step(new[] { Key.Enter }, null, pad0Back, new GamepadState(), pad1, new GamepadState());
            var km = mgr.UserForKeyboardMouse();
            Services.EndFrame(0);

            Step(new[] { Key.Space, Key.D }, new MouseState { Buttons = 1u << (int)MouseButton.Left },
                pad0Back, new GamepadState(), pad1, new GamepadState());
            bool kmOk = km != null && mgr.Users.Count == 3 && km.Scheme.Name == "KeyboardMouse" &&
                        km.PairedDevices == InputDeviceMask.KeyboardMouse &&
                        km.ActionMap["Jump"].WasPressed && km.ActionMap["Fire"].WasPressed && km.ActionMap["MoveX"].Value > 0.9f &&
                        !u1.ActionMap["Jump"].IsPressed && !u1.ActionMap["Fire"].IsPressed &&
                        !u2!.ActionMap["Jump"].IsPressed && !u2.ActionMap["Fire"].IsPressed;
            Services.EndFrame(0);

            // Gamepad buttons never leak to K/M user.
            Step(Array.Empty<Key>(), new MouseState(), pad0Back, new GamepadState().WithButton(GamepadButton.South).WithButton(GamepadButton.RightShoulder), pad1, new GamepadState());
            bool kmIsolated = u2!.ActionMap["Jump"].WasPressed && u2.ActionMap["Fire"].WasPressed &&
                              !km!.ActionMap["Jump"].IsPressed && !km.ActionMap["Fire"].IsPressed;
            r.Put("km.ok", kmOk && kmIsolated);
            r.Put("events", string.Join("|", log));
            Services.EndFrame(0);

            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        // actions over injected keys and a virtual gamepad: a composite, a dead zone, triggers, edges, the largest magnitude, JSON, the last device
        [UnmanagedCallersOnly]
        public static int InputActions(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            var map = new InputActionMap("boat");
            var throttle = map.Add("Throttle", InputActionKind.Axis).BindAxis("<Keyboard>/s", "<Keyboard>/w").Bind("<Gamepad>/rightTrigger").Bind("<Gamepad>/leftTrigger", -1);
            var steer = map.Add("Steer", InputActionKind.Axis).BindAxis("<Keyboard>/a", "<Keyboard>/d").Bind("<Gamepad>/leftStick/x");
            var dock = map.Add("Dock", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
            map.Enable();
            void Frame(Key[] keys, GamepadState? state, Gamepad? pad)
            {
                Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(keys));
                if (pad != null && state.HasValue) Jage.Input.Input.Inject(pad, state.Value);
                Jage.Input.Input.Update();
            }
            Frame(new[] { Key.W }, null, null);
            r.Put("f1.throttle", throttle.Value);
            r.Put("f1.device", throttle.ActiveDevice);
            r.Put("f1.dock", dock.IsPressed);
            Services.EndFrame(0);
            // the virtual pad's slot, so a real controller on the machine changes nothing
            var pad = Gamepad.AddVirtual();
            map.GamepadSlot = (int)pad.Slot;
            Frame(new[] { Key.W, Key.Space }, new GamepadState { LeftStick = new Vec2(0.1f, 0), LeftTrigger = 0.8f }, pad);
            r.Put("f2.steer", steer.Value);
            r.Put("f2.throttle", throttle.Value);
            r.Put("f2.dock", $"{dock.IsPressed} {dock.WasPressed} {dock.WasReleased}");
            // two simulation steps in the frame: the press is the first step's, again within it, not the second's
            r.Put("f2.steps", $"{dock.WasPressedAt(10)} {dock.WasPressedAt(10)} {dock.WasPressedAt(11)}");
            Services.EndFrame(0);
            Frame(Array.Empty<Key>(), new GamepadState { LeftStick = new Vec2(0.6f, 0), LeftTrigger = 0.8f }.WithButton(GamepadButton.South), pad);
            r.Put("f3.steer", steer.Value);
            r.Put("f3.throttle", throttle.Value);
            r.Put("f3.dock", $"{dock.IsPressed} {dock.WasPressed} {dock.WasReleased}");
            r.Put("f3.device", throttle.ActiveDevice);
            Services.EndFrame(0);
            r.Put("f3.last", map.LastDevice);
            float previous = throttle.PreviousValue;
            Frame(Array.Empty<Key>(), new GamepadState(), pad);
            r.Put("f4.throttle", throttle.Value);
            r.Put("f4.dock", $"{dock.IsPressed} {dock.WasPressed} {dock.WasReleased} {dock.WasReleasedAt(20)} {dock.WasReleasedAt(21)}");
            Services.EndFrame(0);
            // after an idle frame: the previous value is that frame's, the last device the one held before
            r.Put("f4.previous", $"{previous.ToString(CultureInfo.InvariantCulture)} {throttle.PreviousValue.ToString(CultureInfo.InvariantCulture)} {map.LastDevice}");
            r.Put("display", throttle.DisplayBinding(InputDevice.Keyboard) + "|" + dock.DisplayBinding(InputDevice.Gamepad) + "|" + throttle.DisplayBinding(InputDevice.Gamepad));
            // half axes read their side of the stick past the dead zone, a trigger below its dead zone reads 0
            var probe = new InputActionMap("probe") { GamepadSlot = (int)pad.Slot };
            var up = probe.Add("Up", InputActionKind.Axis).Bind("<Gamepad>/leftStick/up");
            var left = probe.Add("Left", InputActionKind.Axis).Bind("<Gamepad>/leftStick/left");
            var right = probe.Add("Right", InputActionKind.Axis).Bind("<Gamepad>/leftStick/right");
            var trigger = probe.Add("Trigger", InputActionKind.Axis).Bind("<Gamepad>/rightTrigger", 1, 0.3f);
            probe.Enable();
            Frame(Array.Empty<Key>(), new GamepadState { LeftStick = new Vec2(-0.6f, 0.6f), RightTrigger = 0.2f }, pad);
            string low = $"{up.Value.ToString(CultureInfo.InvariantCulture)} {left.Value.ToString(CultureInfo.InvariantCulture)} {right.Value.ToString(CultureInfo.InvariantCulture)} {trigger.Value.ToString(CultureInfo.InvariantCulture)}";
            Services.EndFrame(0);
            Frame(Array.Empty<Key>(), new GamepadState { RightTrigger = 0.5f }, pad);
            r.Put("half", low + " " + trigger.Value.ToString(CultureInfo.InvariantCulture));
            Services.EndFrame(0);
            probe.Dispose();
            // the mouse: motion scaled and inverted, unclamped, the wheel in notches, a button clamped to 1
            var look = new InputActionMap("look");
            var yaw = look.Add("Yaw", InputActionKind.Axis).Bind("<Mouse>/delta/x", 0.25f);
            var pitch = look.Add("Pitch", InputActionKind.Axis).Bind(new InputBinding("<Mouse>/delta/y") { Invert = true });
            var wheel = look.Add("Wheel", InputActionKind.Axis).Bind("<Mouse>/scroll/y");
            var orbit = look.Add("Orbit", InputActionKind.Button).Bind("<Mouse>/rightButton", 2);
            look.Enable();
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(100, 100) });
            Jage.Input.Input.Update();
            Services.EndFrame(0);
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(140, 80), Scroll = new Vec2(0, 2), Buttons = 1u << (int)MouseButton.Right });
            Jage.Input.Input.Update();
            var delta = Mouse.Current.Delta;
            string F(float v) => v.ToString(CultureInfo.InvariantCulture);
            r.Put("mouse", $"{F(delta.x)} {F(delta.y)} {F(yaw.Value)} {F(pitch.Value)} {F(wheel.Value)} {F(orbit.Value)}");
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(140, 80) });
            Jage.Input.Input.Update();
            Services.EndFrame(0);
            look.Dispose();
            // the devices' own paths bind like the saved form; an unknown control throws at Bind
            var slash = new InputActionMap("slash");
            var w = slash.Add("W", InputActionKind.Button).Bind("/Keyboard/w");
            slash.Enable();
            Frame(new[] { Key.W }, null, null);
            bool threw = false;
            try { slash.Add("Bad", InputActionKind.Button).Bind("<Keyboard>/notakey"); }
            catch (ArgumentException) { threw = true; }
            r.Put("grammar", $"{w.IsPressed} {threw}");
            Services.EndFrame(0);
            slash.Dispose();
            // the JSON round trip, a rebinding and a refused document
            string json = map.ToJson();
            bool parsed = InputActionMap.TryParse(json, out var again, out string error);
            r.Put("json", parsed && again.ToJson() == json && again.Actions.Count == 3 && again["Throttle"].Bindings.Count == 3);
            bool rebound = map.ApplyOverrides("{\"format\": \"jage-input-actions\", \"actions\": [{\"name\": \"Dock\", \"kind\": \"Button\", \"bindings\": [{\"path\": \"<Keyboard>/e\"}]}]}", out string rebindError);
            Frame(new[] { Key.Space }, null, null);
            bool spaceAfter = dock.IsPressed;
            Services.EndFrame(0);
            Frame(new[] { Key.E }, null, null);
            r.Put("rebind", $"{rebound} {spaceAfter} {dock.IsPressed} {rebindError.Length}");
            Services.EndFrame(0);
            // an override naming an unknown action changes nothing, not even the actions before it
            bool half = map.ApplyOverrides("{\"format\": \"jage-input-actions\", \"actions\": [{\"name\": \"Dock\", \"bindings\": [{\"path\": \"<Keyboard>/q\"}]}, {\"name\": \"Nope\", \"bindings\": [{\"path\": \"<Keyboard>/x\"}]}]}", out string halfError);
            r.Put("atomic", $"{half} {dock.Bindings.Count} {dock.Bindings[0].Path} {halfError}");
            bool refused = InputActionMap.TryParse("{\"format\": \"jage-input-actions\", \"actions\": [{\"name\": \"X\", \"bindings\": [{\"path\": \"<Keyboard>/notakey\"}]}]}", out _, out string refusal);
            r.Put("refused", $"{refused}|{refusal}|{error.Length}");
            string Refusal(string doc) => InputActionMap.TryParse(doc, out _, out string e) ? "accepted" : e;
            r.Put("reject.kind", Refusal("{\"format\": \"jage-input-actions\", \"actions\": [{\"name\": \"X\", \"kind\": \"Trigger\"}]}"));
            r.Put("reject.twice", Refusal("{\"format\": \"jage-input-actions\", \"actions\": [{\"name\": \"X\"}, {\"name\": \"X\"}]}"));
            r.Put("reject.path", Refusal("{\"format\": \"jage-input-actions\", \"actions\": [{\"name\": \"X\", \"bindings\": [{\"path\": \"\"}]}]}"));
            r.Put("reject.version", Refusal("{\"format\": \"jage-input-actions\", \"version\": 3, \"actions\": []}"));
            // a map disabled while a button is held and enabled after its release raises no release
            Frame(new[] { Key.E }, null, null);
            Services.EndFrame(0);
            map.Disable();
            Frame(Array.Empty<Key>(), null, null);
            Services.EndFrame(0);
            map.Enable();
            Frame(Array.Empty<Key>(), null, null);
            r.Put("phantom", $"{dock.WasReleased} {dock.WasPressed}");
            Services.EndFrame(0);
            map.Disable();
            Frame(new[] { Key.W }, null, null);
            r.Put("disabled", throttle.Value);
            Services.EndFrame(0);
            // a disposed map leaves nothing behind: FrameEnded does not keep it alive
            r.Put("leak", DisposedMapIsCollected());
            pad.RemoveVirtual();
            Jage.Input.Input.ResetInjected();
        });

        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static WeakReference EnabledThenDisposed()
        {
            var m = new InputActionMap("gone");
            m.Add("A", InputActionKind.Button).Bind("<Keyboard>/a");
            m.Enable();
            m.Dispose();
            return new WeakReference(m);
        }

        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static WeakReference VirtualGamepadAddedThenRemoved(bool withClass)
        {
            var pad = withClass ? Gamepad.AddVirtual(InputDeviceClass.GamepadLetters) : Gamepad.AddVirtual();
            pad.RemoveVirtual();
            return new WeakReference(pad);
        }

        private static int FrameEndedHandlerCount()
        {
            var f = typeof(Services).GetField("FrameEnded", System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.NonPublic);
            return (f?.GetValue(null) as Delegate)?.GetInvocationList().Length ?? 0;
        }

        [UnmanagedCallersOnly]
        public static int GamepadFrameEndedCleanup(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            var warm = Gamepad.AddVirtual();
            warm.RemoveVirtual();
            int before = FrameEndedHandlerCount();
            var weaks = new WeakReference[16];
            for (int i = 0; i < weaks.Length; ++i) weaks[i] = VirtualGamepadAddedThenRemoved((i & 1) != 0);
            int after = FrameEndedHandlerCount();
            for (int g = 0; g < 3; ++g)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            int alive = 0;
            foreach (var w in weaks) if (w.IsAlive) ++alive;
            var first = Gamepad.AddVirtual();
            first.RemoveVirtual();
            var second = Gamepad.AddVirtual();
            first.RemoveVirtual();
            double t0 = second.LastUpdateTime;
            Jage.Input.Input.Inject(second, new GamepadState().WithButton(GamepadButton.South, true));
            Jage.Input.Input.Update();
            Services.EndFrame(0);
            bool stamped = second.LastUpdateTime > t0 && second.IsConnected;
            second.RemoveVirtual();
            Jage.Input.Input.ResetInjected();
            r.Put("delta", after - before);
            r.Put("alive", alive);
            r.Put("stamped", stamped);
        });

        private static bool DisposedMapIsCollected()
        {
            var weak = EnabledThenDisposed();
            for (int i = 0; i < 3 && weak.IsAlive; ++i)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            return !weak.IsAlive;
        }

        [UnmanagedCallersOnly]
        public static int FirstStartCheck(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var sample = Quality.FirstStart;
            r.Put("none", sample is null);
            r.Put("checking", sample is { Ended: false });
            r.Put("measured", sample is { Ended: true, Tier: "high", Width: 1920, Height: 1080, RenderScale: 0.5, GpuMs: 15.25 });
        });

        private static int _qualityChanges;
        private static void QualityChanged() => ++_qualityChanges;

        [UnmanagedCallersOnly]
        public static int QualityChange(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _qualityChanges = 0;
            Quality.Changed += QualityChanged;
            var metres = new ShadowLevelEnds(8, 25.25, 60);
            Quality.ShadowLevelEnds = metres;
            r.Put("ends_metres", Quality.ShadowLevelEnds == metres);
            Quality.ShadowLevelEnds = null;
            r.Put("ends_auto", Quality.ShadowLevelEnds is null);
            var shares = new ShadowLevelEnds(0.1, 0.25, Shares: true);
            Quality.ShadowLevelEnds = shares;
            r.Put("ends_shares", Quality.ShadowLevelEnds == shares);
            const string mesh = "lod.mesh_threshold";
            var original = Quality.Get(mesh);
            r.Put("unset", original != null && Quality.Set(mesh, 0.001f, false) && Quality.Get(mesh) != original
                && Quality.Unset(mesh) && Quality.Get(mesh) == original && Quality.Unset(mesh) && !Quality.Unset("missing.key"));
            r.Put("saved_untouched", Quality.Set("shadows.levels", 4) && Quality.Unset("shadows.levels") && Quality.Get("shadows.levels") == "2");
            r.Put("set", Quality.Set("shadows.levels", 3));
            r.Put("player", Quality.Get("shadows.levels") ?? "missing");
            r.Put("lock", Quality.Lock("shadows.levels"));
            r.Put("locked", Quality.Get("shadows.levels") ?? "missing");
            r.Put("tier_before", Quality.Tier);
            r.Put("tiers", string.Join(",", Quality.Tiers));
            r.Put("pending_before", Quality.ChangePending);
            r.Put("bad_tier", !Quality.SetTier("nonexistent"));
            r.Put("variant", Quality.Set("aa.msaa", 1));
            r.Put("pending_after", Quality.ChangePending);
            r.Put("cull_set", Quality.Set("culling.stage", "gpu") && Quality.Set("culling.occlusion", "on"));
            r.Put("bake_set", Quality.Set("impostors.frames", 6));
            Quality.WaterWeatherTier = WaterWeatherTier.Medium;
            r.Put("alias", Quality.Get("water.tier") ?? "missing");
            r.Put("visibility", Quality.Get("gi.sky_visibility") == "false" && Quality.Get("shadows.local_visibility") == "false"
                && Quality.Set("gi.sky_visibility", true) && Quality.Set("shadows.local_visibility", true)
                && Quality.Get("gi.sky_visibility") == "true" && Quality.Get("shadows.local_visibility") == "true");
            r.Put("alias_read", (int)Quality.WaterWeatherTier);
            r.Put("unknown", Quality.Get("missing.key") == null && !Quality.Set("missing.key", true));
            r.Put("invalid", !Quality.Set("aa.msaa", 3));
            r.Put("choice", Quality.Set("post.enabled", false, playerChoice: true));
            r.Put("saved", Quality.Save());
            var features = Quality.Features;
            r.Put("count", features.Length);
            foreach (var f in features)
            {
                if (f.Key == "shadows.levels") r.Put("feature", $"{f.State}|{f.Source}|{f.ActiveState}|{f.RestartRequired}|{f.Reason}");
                if (f.Key == "gi.bounce") r.Put("bounce_row", $"{f.Group}|{f.Label}|{f.Description.EndsWith('.')}|{f.States}");
                if (f.Key == "post.enabled") r.Put("choice_source", f.Source);
                if (f.Key == "aa.msaa") r.Put("variant_info", $"{f.State}|{f.ActiveState}|{f.RestartRequired}|{f.ApplyClass}|{f.CostClass}");
                if (f.Key == "impostors.frames") r.Put("bake_info", $"{f.State}|{f.ActiveState}|{f.RestartRequired}|{f.ApplyClass}|{f.Reason}");
                if (f.Key == "culling.stage") r.Put("cull_stage", $"{f.State}|{f.ActiveState}|{f.RestartRequired}|{f.ApplyClass}|{f.Reason}");
                if (f.Key == "culling.occlusion") r.Put("cull_occlusion", $"{f.State}|{f.ActiveState}|{f.RestartRequired}|{f.ApplyClass}|{f.Reason}");
            }
            Services.EndFrame(0);
            r.Put("changes_before", _qualityChanges);
        });

        [UnmanagedCallersOnly]
        public static int HardwareReport(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("api", SystemInfo.GraphicsApi);
            r.Put("name", SystemInfo.GraphicsDeviceName);
            r.Put("async_copy", SystemInfo.AsyncCopy);
            r.Put("vendor", SystemInfo.GraphicsDeviceVendorId);
            r.Put("device", SystemInfo.GraphicsDeviceId);
            r.Put("driver", SystemInfo.GraphicsDriverVersion);
            var ft = new FrameTime[1];
            uint n = FrameTimes.Latest(1, ft);
            r.Put("ft_n", n);
            if (n > 0)
            {
                r.Put("ft_main", ft[0].MainThreadMs.ToString("F3", CultureInfo.InvariantCulture));
                r.Put("ft_busy", ft[0].CpuBusyMs.ToString("F3", CultureInfo.InvariantCulture));
                r.Put("ft_gpu", ft[0].GpuMs.ToString("F3", CultureInfo.InvariantCulture));
            }
            var st = Application.Startup;
            r.Put("st_ready", st.Ready);
            r.Put("st_first_frame", st.FirstFrameMs.ToString("F3", CultureInfo.InvariantCulture));
            r.Put("st_first_pixel", st.FirstPixelMs.ToString("F3", CultureInfo.InvariantCulture));
            r.Put("st_shaders", $"{st.ShadersFromSource}+{st.ShadersFromLibrary}={st.Shaders}");
            r.Put("st_pipelines", st.Pipelines);
            r.Put("st_shader_ms", st.ShaderMs.ToString("F3", CultureInfo.InvariantCulture));
            r.Put("st_pipeline_ms", st.PipelineMs.ToString("F3", CultureInfo.InvariantCulture));
            r.Put("st_replay", $"{st.ReplayedPipelines}@{st.ReplayMs.ToString("F3", CultureInfo.InvariantCulture)}");
            r.Put("st_cache", $"{st.PipelineHits}/{st.PipelineMisses}");
            r.Put("st_replay_in_play", st.ReplayInPlay);
            r.Put("st_replay_done", st.ReplayDone);
            r.Put("pipelines_ready", Application.PipelinesReady);
            var h1 = FrameTimes.CollectGpu();
            var h2 = Profiler.Attach();
            r.Put("attached_two", (int)Engine.Api->app_get(Abi.JAGE_APP_PROFILER_ATTACH));
            h1.Dispose();
            h1.Dispose();
            r.Put("attached_one", (int)Engine.Api->app_get(Abi.JAGE_APP_PROFILER_ATTACH));
            h2.Dispose();
            r.Put("attached_zero", (int)Engine.Api->app_get(Abi.JAGE_APP_PROFILER_ATTACH));
        });

        private static int _pipelineReplayEvents;
        private static bool _pipelineReplayEventReady, _pipelineReplayEventDone;
        private static Action? _onPipelineReplay;

        [UnmanagedCallersOnly]
        public static int PipelineReplayInit(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (_onPipelineReplay != null) Application.PipelinesReplayed -= _onPipelineReplay;
            _pipelineReplayEvents = 0;
            _pipelineReplayEventReady = false;
            _pipelineReplayEventDone = false;
            _onPipelineReplay = () =>
            {
                ++_pipelineReplayEvents;
                _pipelineReplayEventReady = Application.PipelinesReady;
                _pipelineReplayEventDone = Application.Startup.ReplayDone;
            };
            Application.PipelinesReplayed += _onPipelineReplay;
            Services.EndFrame(0);
            var st = Application.Startup;
            r.Put("ready", Application.PipelinesReady);
            r.Put("in_play", st.ReplayInPlay);
            r.Put("done", st.ReplayDone);
            r.Put("events", _pipelineReplayEvents);
        });

        [UnmanagedCallersOnly]
        public static int PipelineReplayStep(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Services.EndFrame(0);
            var st = Application.Startup;
            r.Put("ready", Application.PipelinesReady);
            r.Put("in_play", st.ReplayInPlay);
            r.Put("done", st.ReplayDone);
            r.Put("events", _pipelineReplayEvents);
            r.Put("event_ready", _pipelineReplayEventReady);
            r.Put("event_done", _pipelineReplayEventDone);
            r.Put("replay_ms", st.ReplayMs.ToString("F3", CultureInfo.InvariantCulture));
            r.Put("replayed", st.ReplayedPipelines);
            r.Put("hits", st.PipelineHits);
            r.Put("misses", st.PipelineMisses);
        });

        [UnmanagedCallersOnly]
        public static int PipelineReplayCleanup(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (_onPipelineReplay != null)
            {
                Application.PipelinesReplayed -= _onPipelineReplay;
                _onPipelineReplay = null;
            }
            r.Put("cleaned", 1);
        });

        [UnmanagedCallersOnly]
        public static int QualityObserve(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Services.EndFrame(0);
            Services.EndFrame(0);
            r.Put("changes", _qualityChanges);
            foreach (var f in Quality.Features)
                if (f.Key == "shadows.levels") r.Put("active", f.ActiveState);
            r.Put("unlock", Quality.Lock("shadows.levels", false));
            r.Put("player_again", Quality.Get("shadows.levels") ?? "missing");
            r.Put("set_tier", Quality.SetTier("low"));
            r.Put("tier_still", Quality.Tier);
            r.Put("tier_pending", Quality.ChangePending);
        });

        [UnmanagedCallersOnly]
        public static int QualityAfterCommit(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Services.EndFrame(0);
            r.Put("tier", Quality.Tier);
            r.Put("pending", Quality.ChangePending);
            r.Put("changes", _qualityChanges);
            Quality.Changed -= QualityChanged;
        });

        // the application settings, the preferences and a simulation's capture frame rate written through the surface
        // speech on the null backend through the ABI: events at the frame's end with C# string indexes, the voice rule, no handler before use
        [UnmanagedCallersOnly]
        public static int Speech(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var watching = typeof(Jage.Speech).GetProperty("Watching", System.Reflection.BindingFlags.NonPublic | System.Reflection.BindingFlags.Static)!;
            Services.EndFrame(0f);
            r.Put("watching_before", watching.GetValue(null)!);
            Jage.Speech.Select(SpeechBackend.Null);
            Jage.Speech.Null.Configure();
            var log = new StringBuilder();
            const string text = "Grüße \U0001F600 dir";
            Jage.Speech.Started += id => log.Append("started ").Append(id).Append('|');
            Jage.Speech.WordBoundary += (id, at, n) => log.Append("word ").Append(text.Substring(at, n)).Append('|');
            Jage.Speech.Finished += id => log.Append("finished ").Append(id).Append('|');
            Jage.Speech.Failed += (id, f, why) => log.Append("failed ").Append(f).Append(' ').Append(why).Append('|');
            r.Put("watching_after", watching.GetValue(null)!);
            // the per-frame reads allocate no managed byte
            bool reads = false;
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 1000; ++i) reads ^= Jage.Speech.IsSpeaking | Jage.Speech.IsPaused | Jage.Speech.WordEvents | Jage.Speech.IsWarming | Jage.Speech.State == SpeechState.Ready;
            r.Put("read_bytes", before.Bytes + (reads ? 0 : 0));
            var request = Jage.Speech.Speak(text, language: "de", rate: 0.85f);
            r.Put("request", $"{request.Ok} {request.Id} {Jage.Speech.IsSpeaking}");
            r.Put("before_frame", log.ToString());
            Services.EndFrame(0f);
            r.Put("events", log.ToString());
            r.Put("speaking", Jage.Speech.IsSpeaking);
            log.Clear();
            Jage.Speech.Speak("eins", voice: "no.such.voice");
            Services.EndFrame(0f);
            r.Put("unknown", log.ToString());
            r.Put("refused", $"{Jage.Speech.Speak("").Status} {Jage.Speech.Speak("eins", rate: 3f).Status}");
            r.Put("voices", $"{Jage.Speech.State} {Jage.Speech.Backend} {Jage.Speech.Voices.Count} {Jage.Speech.HasVoice("de")} {Jage.Speech.HasVoice("fr")}");
        });

        // the gallery and share sheet through the ABI: the desktop's stated refusal, outcomes at the frame's end on the null backend, Busy while open
        [UnmanagedCallersOnly]
        public static int Share(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var watching = typeof(Jage.Share).GetProperty("Watching", System.Reflection.BindingFlags.NonPublic | System.Reflection.BindingFlags.Static)!;
            r.Put("watching_before", watching.GetValue(null)!);
            string photo = r.Out + ".png", notes = r.Out + ".txt";
            System.IO.File.WriteAllText(photo, "png");
            System.IO.File.WriteAllText(notes, "notes");
            r.Put("system", $"{Jage.Share.Backend} {Jage.Share.GalleryAvailable} {Jage.Share.SheetAvailable} {Jage.Share.SaveToGallery(photo).Status} {Jage.Share.OpenSheet("s", "t").Status}");
            r.Put("reason", Jage.Share.Reason);
            Jage.Share.Select(ShareBackend.Null);
            Jage.Share.Null.Configure();
            var log = new StringBuilder();
            Jage.Share.Completed += (id, outcome, detail) => log.Append(id).Append(' ').Append(outcome).Append(' ').Append(detail).Append('|');
            r.Put("watching_after", watching.GetValue(null)!);
            var save = Jage.Share.SaveToGallery(photo, "Card");
            r.Put("save", $"{save.Ok} {save.Id} {Jage.Share.IsOpen} {Jage.Share.OpenSheet("s", "t").Status}");
            r.Put("before_frame", log.ToString());
            Services.EndFrame(0f);
            r.Put("saved", $"{log}{Jage.Share.IsOpen}");
            log.Clear();
            Jage.Share.Null.Configure(hold: true);
            var sheet = Jage.Share.OpenSheet("Rainbow Scratch", "I scratched a rainbow!", photo, notes);
            Services.EndFrame(0f);
            r.Put("held", $"{sheet.Ok} {sheet.Id} {Jage.Share.IsOpen} [{log}]");
            r.Put("completed", $"{Jage.Share.Null.Complete(ShareOutcome.Shared, "com.example/.Mail")} {Jage.Share.Null.Complete(ShareOutcome.Shared)}");
            Services.EndFrame(0f);
            r.Put("shared", log.ToString());
            r.Put("refused", $"{Jage.Share.OpenSheet(null, null).Status} {Jage.Share.SaveToGallery(notes).Status} {Jage.Share.SaveToGallery(r.Out + ".none.png").Status} {Jage.Share.OpenSheet("", "x", "a\nb").Status}");
            log.Clear();
            Jage.Share.Null.Configure(albumSkip: "no read-write access");
            var flat = Jage.Share.SaveToGallery(photo);
            Services.EndFrame(0f);
            r.Put("flat", $"{Jage.Share.AlbumAvailable} {flat.Status} {log}[{Jage.Share.AlbumSkipped}]");
            log.Clear();
            var album = Jage.Share.SaveToGallery(photo, "Card", "Rainbow Scratch");
            Services.EndFrame(0f);
            r.Put("album", $"{album.Status} {log}[{Jage.Share.AlbumSkipped}]");
            r.Put("album_refused", $"{Jage.Share.SaveToGallery(photo, null, "").Status} {Jage.Share.SaveToGallery(photo, null, "a/b").Status} {Jage.Share.SaveToGallery(photo, null, new string('x', 101)).Status}");
            Jage.Share.Null.Configure(album: false, reason: "no albums here");
            r.Put("album_none", $"{Jage.Share.AlbumAvailable} {Jage.Share.SaveToGallery(photo, null, "Rainbow Scratch").Status} {Jage.Share.AlbumReason}");
            Jage.Share.Null.Configure();
            Jage.Share.Select(ShareBackend.System);
        });

        // device haptics through the ABI: the desktop's stated refusal, the null backend's record, the touch-feedback setting
        [UnmanagedCallersOnly]
        public static int Haptics(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("system", $"{Jage.Haptics.Backend} {Jage.Haptics.Available} {Jage.Haptics.Impact()} {Jage.Haptics.Vibrate()}");
            r.Put("reason", Jage.Haptics.Reason);
            Jage.Haptics.Select(HapticBackend.Null);
            Jage.Haptics.Null.Configure();
            r.Put("null", $"{Jage.Haptics.Backend} {Jage.Haptics.Available} {Jage.Haptics.SettingOff}");
            r.Put("played", $"{Jage.Haptics.Impact(HapticImpact.Light)} {Jage.Haptics.Impact()} {Jage.Haptics.Selection()} {Jage.Haptics.Notification(HapticNotification.Warning)} {Jage.Haptics.Vibrate(0.25f)}");
            r.Put("refused", $"{Jage.Haptics.Vibrate(0f)} {Jage.Haptics.Vibrate(6f)} {Jage.Haptics.Vibrate(float.NaN)} {Jage.Haptics.Impact((HapticImpact)7)}");
            r.Put("record", string.Join(",", Jage.Haptics.Null.Played));
            Jage.Haptics.Null.Configure(settingOff: true, reason: "touch feedback is off");
            r.Put("off", $"{Jage.Haptics.Available} {Jage.Haptics.SettingOff} {Jage.Haptics.Selection()} {Jage.Haptics.Reason} {Jage.Haptics.Null.Played.Count}");
            Jage.Haptics.Null.Configure(available: false, reason: "no vibrator here");
            r.Put("none", $"{Jage.Haptics.Available} {Jage.Haptics.Impact(HapticImpact.Heavy)} {Jage.Haptics.Reason}");
            Jage.Haptics.Null.Configure();
            Jage.Haptics.Select(HapticBackend.System);
        });

        [DllImport("jage_testplugin")]
        private static extern uint jage_testplugin_checksum(byte* data, uint size);

        // the test plugin by name, as a package's P/Invoke under jage script test asks it: the checksum of bytes 0..255
        [UnmanagedCallersOnly]
        public static int NativeByName(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var bytes = new byte[256];
            for (int i = 0; i < bytes.Length; ++i) bytes[i] = (byte)i;
            fixed (byte* b = bytes) r.Put("checksum", jage_testplugin_checksum(b, (uint)bytes.Length).ToString("x8", CultureInfo.InvariantCulture));
        });

        [UnmanagedCallersOnly]
        public static int App(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Application.TargetFrameRate = 24;
            bool previousLate = Application.LateInput;
            Application.LateInput = true;
            bool requested = Application.LateInput;
            Application.LateInput = false;
            r.Put("late_input", $"{requested} {Application.LateInput}");
            Application.LateInput = previousLate;
            Preferences.SetString("services.test", "harbour");
            r.Simulation.CaptureFramerate = 50;
            r.Simulation.Run(2);
            r.Put("frame_rate", Application.TargetFrameRate);
            r.Put("preference", Preferences.GetString("services.test"));
            r.Put("capture", r.Simulation.CaptureFramerate);
            r.Put("elapsed", r.Simulation.ElapsedSeconds.ToString("R", CultureInfo.InvariantCulture));
            r.Put("processors", SystemInfo.ProcessorCount);
            r.Put("gpu_vendor", SystemInfo.GraphicsDeviceVendorId);
            r.Put("gpu_device", SystemInfo.GraphicsDeviceId);
            r.Put("gpu_driver", SystemInfo.GraphicsDriverVersion);
            // the water and weather tier: Medium read back from the engine, a value out of range refused, Auto again
            Quality.WaterWeatherTier = WaterWeatherTier.Medium;
            var tier = Quality.WaterWeatherTier;
            Quality.WaterWeatherTier = (WaterWeatherTier)7;
            r.Put("tier", $"{(int)tier} {(int)Quality.WaterWeatherTier}");
            Quality.WaterWeatherTier = WaterWeatherTier.Auto;
            r.Put("tier_after", (int)Quality.WaterWeatherTier);
            // keep-screen-on held and let go through the surface
            Screen.KeepScreenOn = true;
            var held = Screen.KeepScreenOn;
            Screen.KeepScreenOn = false;
            r.Put("screen", $"{(held ? 1 : 0)} {(Screen.KeepScreenOn ? 1 : 0)} {(Screen.KeepScreenOnSupported ? 1 : 0)}");
            // frozen culling held and let go, and the renderer's counters as JSON
            RendererDebug.FreezeCulling = true;
            var frozen = RendererDebug.FreezeCulling;
            RendererDebug.FreezeCulling = false;
            r.Put("freeze_culling", $"{(frozen ? 1 : 0)} {(RendererDebug.FreezeCulling ? 1 : 0)}");
            r.Put("render_stats", RendererDebug.Stats());
            var choice = Renderers.LodChoice(r.World, default);
            r.Put("lod_choice", $"{choice.Wanted} {choice.Drawn}");
            Application.BeginCover();
            Application.WaitForLighting(2);
            Application.EndCover();
            r.Put("lighting", $"{Application.LightingSettled} {Application.IsHidden}");
            Application.WaitForLighting(0);
            r.Put("released", !Application.IsHidden);
            // the light changed at once: everywhere, and in an area
            Application.RefreshLighting();
            Application.RefreshLighting(new Bounds(new Vec3(0, 1, 0), new Vec3(4, 3, 4)));
            // JAGE's xorshift stream from seed 5 (the seed mixed, no step dropped), its NextUInt, and the streams of two indices
            var rng = new Rng(5);
            var first = rng.State;
            r.Put("rng", $"{first} {rng.NextUInt()} {Rng.FromIndex(0).State} {Rng.FromIndex(5).State}");
            // every member's mapping of its draws, in draw order on the same stream; floats and doubles by their bits
            string B(float f) => BitConverter.SingleToUInt32Bits(f).ToString();
            string D(double d) => BitConverter.DoubleToInt64Bits(d).ToString("X16");
            string draws = $"{(rng.NextBool() ? 1 : 0)}{(rng.NextBool() ? 1 : 0)}{(rng.NextBool() ? 1 : 0)} {rng.NextInt()} {rng.NextInt(10)} {rng.NextInt(-5, 5)} {rng.NextUInt(10u)} {rng.NextUInt(3u, 9u)}";
            draws += $" {B(rng.NextFloat())} {B(rng.NextFloat(2f))} {B(rng.NextFloat(-1f, 1f))} {D(rng.NextDouble())} {D(rng.NextDouble(-1.0, 1.0))}";
            var d2 = rng.NextDirection2();
            var d3 = rng.NextDirection3();
            r.Put("rng_draws", draws + $" {B(d2.x)} {B(d2.y)} {B(d3.x)} {B(d3.y)} {B(d3.z)} {rng.State} {new Rng(0).State}");
            // a default Rng (state 0) draws as the zero seed's stream through every member
            string Every(Rng g) => $"{g.NextState()} {(g.NextBool() ? 1 : 0)} {g.NextInt()} {g.NextInt(10)} {g.NextInt(-5, 5)} {g.NextUInt()} {g.NextUInt(10u)} {g.NextUInt(3u, 9u)} {B(g.NextFloat())} {B(g.NextFloat(2f))} {B(g.NextFloat(-1f, 1f))} {D(g.NextDouble())} {D(g.NextDouble(-1.0, 1.0))} {B(g.NextDirection2().x)} {B(g.NextDirection3().z)} {B(g.NextVec2().y)} {B(g.NextVec3().z)} {g.NextInt2(new Int2(4, 4)).x} {B(g.Next(0f, 1f))} {g.Next(0, 9)}";
            r.Put("rng_zero", Every(default) == Every(new Rng(0)) ? Every(default) : "differs");
            // the draws two range calls take from states 0, 1 and 0xFFFFFFFF: bounded, the walk stops at 100
            string Steps(uint start)
            {
                var g = new Rng { state = start };
                g.NextUInt(0x80000001u);
                g.NextInt(10);
                var w = new Rng { state = start };
                int k = 0;
                while (w.state != g.state && k < 100) { w.NextState(); ++k; }
                return k.ToString(CultureInfo.InvariantCulture);
            }
            r.Put("rng_bounded", $"{Steps(0u)} {Steps(1u)} {Steps(0xFFFFFFFFu)}");
            // empty, reversed and single ranges: their minimum (or 0) after exactly one draw each
            var e = new Rng(9);
            var after = new Rng(9);
            string edges = $"{e.NextInt(5, 5)} {e.NextInt(7, 3)} {e.NextInt(0)} {e.NextInt(-3)} {e.NextInt(1)} {e.NextUInt(1u)} {e.NextUInt(9u, 2u)} {e.NextUInt(0u)}";
            for (int i = 0; i < 8; ++i) after.NextState();
            r.Put("rng_edges", edges + (e.State == after.State ? " one draw each" : " other"));
            // JAGE's own hash of each vector type: the components folded through the 32-bit Hash from the component count
            r.Put("hash", $"{Maths.Hash(new Int2(3, -7))} {Maths.Hash(new Int3(1, -2, 3))} {Maths.Hash(new UInt2(5, 9))} {Maths.Hash(new Vec2(1.5f, -2f))} {Maths.Hash(new Vec3(0.25f, 4f, -8f))} {Maths.Hash(new UInt3(1, 2, 3))} {Maths.Hash(new UInt4(1, 2, 3, 4))}");
        });

        [UnmanagedCallersOnly]
        public static int ProfileRecording(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("started", Profiler.StartRecording());
            r.Put("long_frames", Profiler.IsRecordingLongFrames);
            r.Put("busy", Profiler.IsRecording);
            r.Put("duplicate", Profiler.StartRecording());
            r.Put("lost", Profiler.LostRecords);
            r.Put("stopped", Profiler.StopRecording());
        });

        [UnmanagedCallersOnly]
        public static int ApplicationVersion(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("version", Application.Version);
            r.Put("engine_version", Application.EngineVersion);
        });

        [UnmanagedCallersOnly]
        public static int LooseData(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("data", Application.DataPath);
            r.Put("loose", Application.LooseDataPath);
            r.Put("file", System.IO.File.ReadAllText(System.IO.Path.Combine(Application.LooseDataPath, "data", "application.txt")));
        });

        // the window's safe area and orientation as the host bound them
        [UnmanagedCallersOnly]
        public static int ScreenGeometry(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var area = Jage.Screen.SafeArea;
            r.Put("safe_area", $"{area.x.ToString(CultureInfo.InvariantCulture)} {area.y.ToString(CultureInfo.InvariantCulture)} {area.width.ToString(CultureInfo.InvariantCulture)} {area.height.ToString(CultureInfo.InvariantCulture)}");
            r.Put("orientation", Jage.Screen.Orientation.ToString());
        });

        // Application.Suspending and Resumed (manual 22, "Application"): a first handler, then two more (one throws); the test suspends from C++
        private static readonly StringBuilder SuspendHeard = new();
        private static readonly Action SuspendTrace = () => SuspendHeard.Append("suspending ").Append(Application.IsSuspended).Append(';');
        private static readonly Action SuspendThrows = () => throw new InvalidOperationException("a Suspending handler that throws");
        private static readonly Action<double> ResumeTrace = slept => SuspendHeard.Append("resumed ").Append(slept.ToString("R", CultureInfo.InvariantCulture)).Append(' ').Append(Application.IsSuspended).Append(';');

        [UnmanagedCallersOnly]
        public static int AppSuspendFirst(byte* utf8, int length) => Call(utf8, length, r =>
        {
            SuspendHeard.Clear();
            Application.Suspending += SuspendTrace;
            r.Put("watching", "suspending");
        });

        // the second and third handlers come after a whole suspension the first one heard alone
        [UnmanagedCallersOnly]
        public static int AppSuspendWatch(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Application.Suspending += SuspendThrows;
            Application.Resumed += ResumeTrace;
            r.Put("save", Application.SuspendSaveSeconds.ToString("R", CultureInfo.InvariantCulture));
            r.Put("previous", Application.PreviousRunEndedSuspended + " " + (Application.PreviousSuspendUtc == DateTime.MinValue));
        });

        [UnmanagedCallersOnly]
        public static int AppSuspendRead(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("heard", SuspendHeard.ToString());
            r.Put("state", Application.IsSuspended + " " + Application.LastSleepSeconds.ToString("R", CultureInfo.InvariantCulture) + " " + Application.SuspendCause);
            Application.Suspending -= SuspendTrace;
            Application.Suspending -= SuspendThrows;
            Application.Resumed -= ResumeTrace;
        });

        [UnmanagedCallersOnly]
        public static int PendingStart(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var scene = Jage.Scenes.Load(r.World, "start", SceneMode.Additive);
            r.Put("held", scene.IsValid && !scene.IsReady(LoadDetail.Coarse) && !scene.IsReady(LoadDetail.Whole) &&
                !scene.WaitFor(LoadDetail.Coarse).IsDone && !scene.WaitFor(LoadDetail.Whole).IsDone);
        });

        [UnmanagedCallersOnly]
        public static int PendingDetail(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var batch = global::Jage.Assets.Bind(new[] { new AssetRef { id = 0x1357000000000009ul } });
            var coarse = batch.WaitFor(LoadDetail.Coarse);
            var whole = batch.WaitFor(LoadDetail.Whole);
            r.Put("waiting", batch.Pending == 1 && !batch.IsReady(LoadDetail.Coarse) && !batch.IsReady(LoadDetail.Whole) &&
                !coarse.IsDone && !whole.IsDone);
            batch.Dispose();
            r.Put("ended", coarse.IsDone && whole.IsDone);
        });

        // a scene of the bound project loaded additively into the world, its name and entity names
        [UnmanagedCallersOnly]
        public static int Scenes(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var scene = Jage.Scenes.Load(r.World, "harbour", SceneMode.Additive);
            r.Put("detail", scene.IsReady(LoadDetail.Coarse) && scene.IsReady(LoadDetail.Whole) &&
                scene.WaitFor(LoadDetail.Coarse).IsDone && scene.WaitFor(LoadDetail.Whole).IsDone);
            r.Put("valid", scene.IsValid);
            r.Put("name", scene.Name);
            using var q = r.World.Query<Transform>();
            using var all = q.CollectEntities(Jage.Collections.Allocator.Temp);
            var names = new System.Collections.Generic.List<string>();
            foreach (var e in all.AsSpan()) names.Add(Names.Get(r.World, e));
            names.Sort(StringComparer.Ordinal);
            r.Put("entities", all.Length);
            r.Put("names", string.Join(",", names));
        });

        // awaits and Completed handlers resume in their own world's pump, once each; a destroyed world's and a cancelled load end as failed
        [UnmanagedCallersOnly]
        public static int SceneOperations(byte* utf8, int length) => Call(utf8, length, r =>
        {
            World other = World.CreateWorld(), doomed = World.CreateWorld();
            var load = Jage.Scenes.LoadAsync(other, "harbour", SceneMode.Additive, false, false);
            int resumed = 0, first = 0, second = 0;
            Scene got = default;
            SceneAwaits.Then(load, s => { got = s; resumed++; });
            load.Completed += _ => first++;
            load.AllowActivation = true;
            var deadline = System.Environment.TickCount64 + 10000;
            while (!load.IsDone && System.Environment.TickCount64 < deadline) System.Threading.Thread.Yield();
            r.Put("done", load.IsDone);
            var ids = load.Assets;
            if (ids.Length != 0) ids[0] = default;
            r.Put("assets", load.Assets is [{ id: 0x1abc00000000000aUL }]);
            Jage.Scenes.Pump(r.World);
            r.Put("in_other_world", resumed + " " + first);
            Jage.Scenes.Pump(other);
            r.Put("in_own_world", resumed + " " + first + " " + got.IsLoaded);
            load.Completed += _ => second++;
            Jage.Scenes.Pump(other);
            r.Put("handlers", first + " " + second);
            // unloaded before it came in: failed, and the await says so with an invalid scene
            var cancelled = Jage.Scenes.LoadAsync(other, "harbour", SceneMode.Additive, false, false);
            Scene late = new Scene(other, 99);
            SceneAwaits.Then(cancelled, s => late = s);
            r.Put("unloaded", Jage.Scenes.Unload(cancelled.Scene));
            Jage.Scenes.Pump(other);
            r.Put("cancelled", cancelled.IsDone + " " + cancelled.Failed + " " + late.IsValid);
            // a world destroyed under a held load: what waits for it resumes, failed
            var held = Jage.Scenes.LoadAsync(doomed, "harbour", SceneMode.Additive, false, false);
            bool heldFailed = false;
            SceneAwaits.Then(held, _ => heldFailed = held.Failed);
            doomed.DestroyWorld();
            r.Put("destroyed", heldFailed + " " + held.IsDone);
            other.DestroyWorld();
        });

        // a scene load's Ready, the load and an unload, each awaited: every continuation resumes on the thread that pumps the scenes
        [UnmanagedCallersOnly]
        public static int SceneAwaitThreads(byte* utf8, int length) => Call(utf8, length, r =>
        {
            int main = System.Environment.CurrentManagedThreadId;
            var seen = new System.Collections.Generic.List<string>();
            var finished = new bool[1];
            SceneAwaits.Chain(Jage.Scenes.LoadAsync(r.World, "harbour", SceneMode.Additive, false, false), main, seen, finished);
            var deadline = System.Environment.TickCount64 + 30000;
            while (!finished[0] && System.Environment.TickCount64 < deadline)
            {
                Services.Frame(r.Simulation, 1f / 60f);
                Jage.Scenes.Pump(r.World);
                System.Threading.Thread.Yield();
            }
            r.Put("finished", finished[0]);
            var owner = Jage.Behaviours.Attach(r.World, r.World.Create<Transform>(), new SvProbe());
            var target = new SvProbe();
            var load = Jage.Scenes.LoadAsync(r.World, "harbour", SceneMode.Additive, false, false);
            Jage.Behaviours.RunAsync(owner, _ => SceneAwaits.Setup(load, target.Seen));
            deadline = System.Environment.TickCount64 + 30000;
            while (!load.IsDone && System.Environment.TickCount64 < deadline)
            {
                Services.Frame(r.Simulation, 1f / 60f);
                Jage.Scenes.Pump(r.World);
                if (load.IsReady) load.AllowActivation = true;
                System.Threading.Thread.Yield();
            }
            Jage.Scenes.Pump(r.World);
            using var query = r.World.Query<Transform>();
            using var hosts = query.CollectEntities(Jage.Collections.Allocator.Temp);
            foreach (var host in hosts.AsSpan())
            {
                if (Names.Get(r.World, host) != "quay") continue;
                Jage.Behaviours.Attach(r.World, host, target);
                SystemContext ctx = default;
                if (Jage.Behaviours.Ready(target)) target.OnUpdate(ref ctx);
                Jage.Behaviours.Detach(target);
                break;
            }
            r.Put("order", string.Join(" ", target.Seen));
            Jage.Behaviours.Detach(owner);
            r.Put("threads", string.Join(" ", seen));
        });

        // polls IsDone of an in-flight held load once per frame across 80 frames, then activates and finishes
        [UnmanagedCallersOnly]
        public static int SceneLoadPollAcrossFrames(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var load = Jage.Scenes.LoadAsync(r.World, "harbour", SceneMode.Additive, loadingScreen: true, allowActivation: false);
            int notDone = 0;
            for (int f = 0; f < 80; f++)
            {
                Services.Frame(r.Simulation, 1f / 60f);
                if (!load.IsDone) notDone++;
            }
            load.AllowActivation = true;
            var deadline = System.Environment.TickCount64 + 10000;
            while (!load.IsDone && System.Environment.TickCount64 < deadline)
            {
                Services.Frame(r.Simulation, 1f / 60f);
                Jage.Scenes.Pump(r.World);
            }
            r.Put("across_not_done", notDone);
            r.Put("activated_done", load.IsDone && load.Scene.IsLoaded);
        });

        // polls IsDone of an in-flight held load 200 times inside one frame, then 200 times in the next frame, then activates
        [UnmanagedCallersOnly]
        public static int SceneLoadPollSameFrame(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var load = Jage.Scenes.LoadAsync(r.World, "harbour", SceneMode.Additive, loadingScreen: true, allowActivation: false);
            int polls = 0;
            for (int i = 0; i < 200; i++) if (!load.IsDone) polls++;
            Services.Frame(r.Simulation, 1f / 60f);
            for (int i = 0; i < 200; i++) if (!load.IsDone) polls++;
            load.AllowActivation = true;
            var deadline = System.Environment.TickCount64 + 10000;
            while (!load.IsDone && System.Environment.TickCount64 < deadline)
            {
                Services.Frame(r.Simulation, 1f / 60f);
                Jage.Scenes.Pump(r.World);
            }
            r.Put("polls", polls);
            r.Put("activated_done", load.IsDone && load.Scene.IsLoaded);
        });

        // the colliders fixture's scene Late loaded and its prefab Spawned spawned, as a game in editor play does
        [UnmanagedCallersOnly]
        public static int LiveAssets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var scene = Jage.Scenes.Load(r.World, "Late", SceneMode.Additive);
            var spawned = r.World.Instantiate(Entity.Prefab("prefabs/Spawned"));
            r.Put("loaded", scene.IsValid);
            r.Put("spawned", spawned != Entity.Null);
        });

        [UnmanagedCallersOnly]
        public static int ReadImportedMesh(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (r.Args.Length == 0) { r.Put("warm", true); return; }
            var entity = r.World.Create<MeshRenderer>();
            var id = ulong.Parse(r.Args[0], NumberStyles.HexNumber, CultureInfo.InvariantCulture);
            r.World.Set(entity, new MeshRenderer { mesh = new AssetRef { id = id } });
            var mesh = Renderers.Mesh(r.World, entity)!;
            bool readable = mesh.IsReadable;
            r.Put("readable", readable);
            if (readable) r.Put("geometry", mesh.Vertices.Length > 0 && mesh.SubMeshCount > 0);
            r.World.Destroy(entity);
        });

        // a project without cache/index.json: material, texture, mesh and prefab loaded by id, and a missing id looked up twice
        [UnmanagedCallersOnly]
        public static int ColdAssets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mat = Material.FromAsset(global::Jage.Assets.Find("1357000000000001"))!;
            var copy = new Material(mat);
            var tex = RuntimeTexture.FromAsset(global::Jage.Assets.Find("1357000000000002"))!;
            ShaderGlobals.SetTexture("_ColdSail", tex);
            var mesh = Mesh.FromAsset(global::Jage.Assets.Find("1357000000000003"))!;
            var lookInfo = (JsonTypeInfo<SvLook>)new JsonSerializerOptions { IncludeFields = true, TypeInfoResolver = new DefaultJsonTypeInfoResolver() }.GetTypeInfo(typeof(SvLook));
            var look = DataAsset.Load(global::Jage.Assets.Find("1357000000000004"), lookInfo);
            var spawned = look != null ? r.World.Instantiate(look.Ship) : Entity.Null;
            // look up the missing material id twice to prove the diagnostic fires once
            Engine.Api->material_asset_bind(0x1357000000000099ul);
            Engine.Api->material_asset_bind(0x1357000000000099ul);
            r.Put("shader", copy.Shader?.Name ?? "");
            r.Put("smoothness", copy.GetFloat("_Smoothness").ToString(CultureInfo.InvariantCulture));
            r.Put("mesh", mesh.VertexCount + " " + mesh.SubMeshCount);
            r.Put("spawned", spawned != Entity.Null);
            copy.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int MissingAssetRequester(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var missingTex = RuntimeTexture.FromAsset(new AssetRef { id = 0x1445000000000003ul })!;
            // ask twice from ShaderGlobals.SetTexture (one warning), then once from Mesh.VertexCount (second warning for same id)
            ShaderGlobals.SetTexture("_MissingA", missingTex);
            ShaderGlobals.SetTexture("_MissingB", missingTex);
            var missingMesh = Mesh.FromAsset(new AssetRef { id = 0x1445000000000003ul })!;
            r.Put("verts", missingMesh.VertexCount);
            var bytes = global::Jage.Assets.Bytes(new AssetRef { id = 0x1445000000000004ul });
            r.Put("bytes", bytes == null ? 0 : bytes.Length);
        });

        // the hand release (Unity's Resources.UnloadUnusedAssets): what it freed at once
        [UnmanagedCallersOnly]
        public static int ReleaseUnused(byte* utf8, int length) => Call(utf8, length, r => r.Put("released", Jage.Scenes.ReleaseUnusedAssets(r.World)));

        // from a thread other than the main one: load the scene Late, wait for it, spawn the prefab Spawned and look up an asset, while
        // the editor's main thread imports new files into the same database (editor.liveplay)
        [UnmanagedCallersOnly]
        public static int LiveRace(byte* utf8, int length) => Call(utf8, length, r =>
        {
            int loads = 0, spawns = 0, found = 0;
            for (var i = 0; i < 24; i++)
            {
                var load = Jage.Scenes.LoadAsync(r.World, "Late", SceneMode.Additive);
                var deadline = System.Environment.TickCount64 + 10000;
                while (!load.IsDone && System.Environment.TickCount64 < deadline) System.Threading.Thread.Yield();
                if (load.IsDone && load.Scene.IsValid) loads++;
                if (r.World.Instantiate(Entity.Prefab("prefabs/Spawned")) != Entity.Null) spawns++;
                if (Jage.Assets.Path(Jage.Assets.FindPath("colliders/pair.gltf")) == "colliders/pair.gltf") found++;
            }
            r.Put("loads", loads);
            r.Put("spawns", spawns);
            r.Put("found", found);
        });

        // an asset by its Unity guid and by its Resources key, and its text
        [UnmanagedCallersOnly]
        public static int Assets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var byGuid = Jage.Assets.FindLegacy("0123456789abcdef0123456789abcdef");
            var byKey = Jage.Assets.FindResource("Tuning/balance");
            r.Put("guid", byGuid.id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("key", byKey.id.ToString("x16", CultureInfo.InvariantCulture));
            var loaded = TextAsset.Load(byGuid)!;
            var before = ThreadAllocations.StartEmpty();
            string text = loaded.Text;
            long allocated = before.Bytes;
            r.Put("text_budget", allocated <= 2L * text.Length + 1024);
            r.Put("text", text.Trim());
            var mutable = TextAsset.Load(byGuid)!;
            mutable.Bytes[0] = 0;
            bool separate = mutable.Text == text && loaded.Bytes[0] != 0;
            mutable.Release();
            r.Put("text_isolated", separate && mutable.Bytes[0] != 0 && mutable.Text == text);
            r.Put("path", Jage.Assets.Path(byKey));
            // the same file as a data asset: one object however often it is loaded
            var info = (JsonTypeInfo<SvTuning>)new JsonSerializerOptions { IncludeFields = true, TypeInfoResolver = new DefaultJsonTypeInfoResolver() }.GetTypeInfo(typeof(SvTuning));
            var data = DataRef<SvTuning>.Load(byKey, info);
            var again = DataRef<SvTuning>.Load(byKey, info);
            r.Put("data", data.Value.speed.ToString(CultureInfo.InvariantCulture) + " " + (data.Id != 0 && data.Id == again.Id) + " " + data.Value.Name);
            data.Dispose();
            r.Put("disposed", !again.IsCreated);
            var lookInfo = (JsonTypeInfo<SvLook>)new JsonSerializerOptions { IncludeFields = true, TypeInfoResolver = new DefaultJsonTypeInfoResolver() }.GetTypeInfo(typeof(SvLook));
            var look = DataAsset.Load(Jage.Assets.Find("0000000000000a12"), lookInfo)!;
            var panel = look.Panel!;
            r.Put("converted", look.speed.ToString(CultureInfo.InvariantCulture) + " " + look.Name + " " + panel.ScaleWithScreen + " " + panel.ReferenceSize.x.ToString(CultureInfo.InvariantCulture)
                + " " + panel.ReferenceSize.y.ToString(CultureInfo.InvariantCulture) + " " + panel.Match.ToString(CultureInfo.InvariantCulture) + " " + look.Ship.PrefabName + " " + look.Ship.IsPrefab);
        });

        // Material.Name and Texture.Name of a model part say the part's own name; standalone files keep their name; Assets.Path stays the model file
        [UnmanagedCallersOnly]
        public static int AssetPartNames(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string raw = global::Jage.Assets.Text(global::Jage.Assets.FindPath("ids.txt")) ?? "";
            var ids = new System.Collections.Generic.Dictionary<string, ulong>();
            foreach (string line in raw.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                string[] parts = line.Trim().Split('=');
                if (parts.Length == 2) ids[parts[0]] = ulong.Parse(parts[1], NumberStyles.HexNumber, CultureInfo.InvariantCulture);
            }
            var wood = Material.Of(ids["wood"])!;
            var brass = Material.Of(ids["brass"])!;
            var dotMat = Material.Of(ids["dot_mat"])!;
            var standaloneMat = Material.Of(ids["standalone_mat"])!;
            var embTex = Texture.Of(ids["emb_tex"])!;
            var namedTex = Texture.Of(ids["named_tex"])!;
            var rtTex = RuntimeTexture.FromAsset(new AssetRef { id = ids["named_tex"] })!;
            var standaloneTex = Texture.Of(ids["standalone_tex"])!;
            r.Put("wood_name", wood.Name);
            r.Put("brass_name", brass.Name);
            r.Put("dot_mat_name", dotMat.Name);
            r.Put("standalone_mat_name", standaloneMat.Name);
            r.Put("emb_tex_name", embTex.Name);
            r.Put("named_tex_name", namedTex.Name);
            r.Put("rt_tex_name", rtTex.Name);
            r.Put("standalone_tex_name", standaloneTex.Name);
            r.Put("wood_asset_name", global::Jage.Assets.Name(new AssetRef { id = ids["wood"] }));
            r.Put("standalone_asset_name", global::Jage.Assets.Name(new AssetRef { id = ids["standalone_mat"] }));
            r.Put("wood_path", global::Jage.Assets.Path(new AssetRef { id = ids["wood"] }));
            r.Put("brass_path", global::Jage.Assets.Path(new AssetRef { id = ids["brass"] }));
            r.Put("emb_tex_path", global::Jage.Assets.Path(new AssetRef { id = ids["emb_tex"] }));
            r.Put("standalone_mat_path", global::Jage.Assets.Path(new AssetRef { id = ids["standalone_mat"] }));
        });

        [UnmanagedCallersOnly]
        public static int LocalAmbient(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var carrier = w.Create<Transform, AmbientVolume>();
            var parts = new Entity[64];
            for (int i = 0; i < parts.Length; ++i) parts[i] = w.Create<MeshRenderer, RendererAmbient>();
            var box = new AmbientVolume { priority = 7, c7 = Vec3.One };
            var own = new RendererAmbient { c3 = Vec3.One };
            var above = new Color(1, 0, 0);
            var sides = new Color(0, 1, 0);
            var below = new Color(0, 0, 1);
            void Update(int frame)
            {
                box.SetTrilight(above, sides, below);
                own.SetTrilight(above, sides, below);
                w.Set(carrier, in box);
                foreach (var e in parts)
                {
                    w.Set(e, in own);
                    w.Get<RendererAmbient>(e).c7 = new Vec3(frame, -frame, 2);
                }
            }
            Update(0);
            var before = ThreadAllocations.StartEmpty();
            for (int frame = 1; frame <= 32; ++frame) Update(frame);
            long bytes = before.Bytes;
            r.Put("alloc", bytes);
            r.Put("box", carrier.Id);
            r.Put("own", parts[63].Id);
            var custom = w.Create<AmbientVolume, RendererAmbient>();
            box.c0 = own.c0 = new Vec3(1, 2, 3);
            box.c1 = own.c1 = new Vec3(4, 5, 6);
            box.c2 = own.c2 = new Vec3(7, 8, 9);
            box.c3 = own.c3 = new Vec3(10, 11, 12);
            box.c4 = own.c4 = new Vec3(13, 14, 15);
            box.c5 = own.c5 = new Vec3(16, 17, 18);
            box.c6 = own.c6 = new Vec3(19, 20, 21);
            box.c7 = own.c7 = new Vec3(22, 23, 24);
            box.c8 = own.c8 = new Vec3(25, 26, 27);
            w.Set(custom, in box);
            w.Set(custom, in own);
            r.Put("custom", custom.Id);
            w.Remove<RendererAmbient>(parts[0]);
            r.Put("removed", !w.Has<RendererAmbient>(parts[0]));
        });

        // CombineMeshes of a coloured triangle and an empty mesh (a coast game's town with a palm that loaded no vertices)
        [UnmanagedCallersOnly]
        public static int Combine(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var tri = new Mesh("tri");
            tri.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(1, 0, 0), new Vec3(0, 1, 0) });
            tri.SetNormals(new[] { new Vec3(0, 0, 1), new Vec3(0, 0, 1), new Vec3(0, 0, 1) });
            tri.SetColors(new[] { new Color(1, 0, 0, 1), new Color(0, 1, 0, 1), new Color(0, 0, 1, 1) });
            tri.SetTriangles(new[] { 0, 1, 2 });
            var empty = new Mesh("empty");
            var merged = new Mesh("merged");
            merged.CombineMeshes(new[] { new MeshPart { Mesh = tri, Transform = Mat4.Identity }, new MeshPart { Mesh = empty, Transform = Mat4.Identity } });
            r.Put("merged", $"{merged.VertexCount} {merged.Normals.Length} {merged.Colors.Length} {merged.Colors[2].b}");
            tri.Destroy();
            empty.Destroy();
            merged.Destroy();
        });

        // a grid built in code goes through the importer's mesher at three LODs: the test meshes the same cells with build_vox_model and compares;
        // its footprint is asymmetric in x and y, so a mirrored axis moves the bounds and the weighted vertex sum
        [UnmanagedCallersOnly]
        public static int Voxel(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var grid = new VoxelGrid(8, 6, 5);
            for (int z = 0; z < 2; z++)
                for (int y = 0; y < 5; y++)
                    for (int x = 0; x < 7; x++)
                        if (!(x == 4 && y == 3)) grid[x, y, z] = 5;
            for (int z = 2; z < 5; z++)
                for (int y = 1; y < 4; y++)
                    for (int x = 1; x < 4; x++)
                        grid[x, y, z] = 7;
            grid[6, 4, 2] = 9;
            grid[6, 4, 3] = 9;
            grid.Palette[9] = 0xc8004080u;
            r.Put("count", grid.Count.ToString());
            for (int lod = 0; lod < 3; lod++)
            {
                var settings = new VoxelMeshSettings { VoxelSize = 0.25f, AoStrength = 0.35f, BoundsPadding = 1, EmissiveFromAlpha = true, Lod = lod };
                var mesh = VoxelMesher.Build(grid, settings, out var glowing);
                var b = mesh.Bounds;
                var lo = b.Min;
                var hi = b.Max;
                var vertices = mesh.Vertices;
                double weightedX = 0, weightedZ = 0;
                for (int i = 0; i < vertices.Length; i++) { weightedX += (i + 1) * (double)vertices[i].x; weightedZ += (i + 1) * (double)vertices[i].z; }
                r.Put("lod" + lod, $"{mesh.VertexCount} {mesh.SubMeshCount} {glowing.Length} {(glowing.Length > 0 ? glowing[0] : 0)} {lo.x:R} {lo.y:R} {lo.z:R} {hi.x:R} {hi.y:R} {hi.z:R} {mesh.GetIndexCount(0)} {weightedX:R} {weightedZ:R}");
                mesh.Destroy();
            }
            var bad = new Mesh("bad");
            r.Put("refused", VoxelMesher.Fill(bad, grid, new VoxelMeshSettings { AoStrength = 2 }, out _) ? "False" : "True");
            r.Put("range", ((Func<bool>)(() => { try { grid[8, 0, 0] = 1; return false; } catch (ArgumentOutOfRangeException) { return true; } }))() ? "True" : "False");
            // a coordinate outside the grid, a colour index 0 and a size of 0 go straight to the engine, which refuses them and leaves the mesh as it was
            var target = new Mesh("target");
            var mesher = new VoxelMesher();
            var plain = new VoxelMeshSettings { VoxelSize = 0.25f };
            bool filled = mesher.Fill(target, grid, plain);
            int vertexCount = target.VertexCount;
            var one = new byte[] { 0, 0, 0, 5 };
            r.Put("raw", $"{RawVoxel(target.Id, 8, 6, 5, new byte[] { 8, 0, 0, 5 })} {RawVoxel(target.Id, 8, 6, 5, new byte[] { 0, 6, 0, 5 })} {RawVoxel(target.Id, 8, 6, 5, new byte[] { 0, 0, 5, 5 })} {RawVoxel(target.Id, 8, 6, 5, new byte[] { 0, 0, 0, 0 })} {RawVoxel(target.Id, 0, 6, 5, one)} {RawVoxel(target.Id, 257, 6, 5, one)} {target.VertexCount == vertexCount} {RawVoxel(target.Id, 8, 6, 5, one)}");
            // the second Fill of a grid of the same size allocates nothing on the managed side, and gives the first one's mesh again
            var before = ThreadAllocations.StartEmpty();
            bool again = mesher.Fill(target, grid, plain);
            long second = before.Bytes;
            before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 20; i++) mesher.Fill(target, grid, plain);
            long twenty = before.Bytes;
            r.Put("alloc", $"{filled} {again} {second} {twenty} {target.VertexCount == vertexCount} {mesher.Glowing.Length}");
            bad.Destroy();
            target.Destroy();
        });

        static int RawVoxel(ulong mesh, uint sx, uint sy, uint sz, byte[] voxels)
        {
            var palette = VoxelGrid.DefaultPalette();
            var glow = new byte[256];
            var found = new byte[256];
            uint* size = stackalloc uint[3] { sx, sy, sz };
            float* options = stackalloc float[3] { 0.1f, 1f, 0f };
            fixed (byte* v = voxels)
            fixed (uint* p = palette)
            fixed (byte* g = glow)
            fixed (byte* f = found)
                return Engine.Api->voxel_mesh(mesh, size, v, (uint)(voxels.Length / 4), p, g, options, 3u, 0u, f);
        }

        // an imported mesh is shared by every reader of its asset: the mesher refuses it in C# and in the engine, and it keeps its data
        [UnmanagedCallersOnly]
        public static int VoxelAsset(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var asset = Mesh.FromAsset(global::Jage.Assets.FindPath("colliders/pair.gltf"))!;
            var grid = new VoxelGrid(2, 2, 2);
            grid[0, 0, 0] = 5;
            int vertices = asset.VertexCount;
            r.Put("asset", $"{asset.IsRuntime} {vertices > 0}");
            r.Put("fill", new VoxelMesher().Fill(asset, grid) ? "True" : "False");
            r.Put("engine", RawVoxel(asset.Id, 2, 2, 2, new byte[] { 0, 0, 0, 5 }).ToString());
            r.Put("kept", (asset.VertexCount == vertices).ToString());
            var made = new Mesh("made");
            r.Put("runtime", new VoxelMesher().Fill(made, grid) ? "True" : "False");
            made.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int VoxelAxes(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var settings = new VoxelMeshSettings { VoxelSize = 1f, AmbientOcclusion = false };
            string BoundsOf(int gx, int gy, int gz)
            {
                var g = new VoxelGrid(6, 4, 3);
                g[gx, gy, gz] = 5;
                var m = VoxelMesher.Build(g, settings);
                Bounds b = m.Bounds;
                Vec3 lo = b.Min, hi = b.Max;
                m.Destroy();
                return string.Create(CultureInfo.InvariantCulture, $"{lo.x:F1} {lo.y:F1} {lo.z:F1} {hi.x:F1} {hi.y:F1} {hi.z:F1}");
            }
            r.Put("x_end", BoundsOf(5, 0, 0));
            r.Put("y_end", BoundsOf(0, 3, 0));
            r.Put("z_end", BoundsOf(0, 0, 2));
            Vec3 yawed = Quat.AxisAngle(Vec3.Up, MathF.PI * 0.5f) * Vec3.Forward;
            Vec3 looked = Quat.LookRotation(new Vec3(0, 0, -1), Vec3.Up) * Vec3.Forward;
            r.Put("yaw", string.Create(CultureInfo.InvariantCulture, $"{yawed.x:F2} {yawed.y:F2} {yawed.z:F2}"));
            r.Put("look", string.Create(CultureInfo.InvariantCulture, $"{looked.x:F2} {looked.y:F2} {looked.z:F2}"));
        });

        [UnmanagedCallersOnly]
        public static int MeshFromAssetUv23(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var asset = Mesh.FromAsset(global::Jage.Assets.FindPath("meshes/Uv23.glb"))!;
            var copy = asset.Copy();
            var u2 = asset.GetUVs(2);
            var u3 = asset.GetUVs(3);
            var cu2 = copy.GetUVs(2);
            var cu3 = copy.GetUVs(3);
            static string Fmt(Vec2[] u) => u.Length == 0 ? "0" : $"{u.Length}:{u[0].x.ToString("F2", CultureInfo.InvariantCulture)},{u[0].y.ToString("F2", CultureInfo.InvariantCulture)}";
            r.Put("uv2", Fmt(u2) + "|" + Fmt(cu2));
            r.Put("uv3", Fmt(u3) + "|" + Fmt(cu3));
            copy.Destroy();
        });

        // a mesh with two Mesh LODs: its triangles are LOD 0, so CombineMeshes takes LOD 0 only
        [UnmanagedCallersOnly]
        public static int CombineLods(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var palm = new Mesh("palm");
            palm.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(1, 0, 0), new Vec3(0, 1, 0), new Vec3(1, 1, 0) });
            palm.SetTriangles(new[] { 0, 1, 2, 2, 1, 3, 0, 1, 3 });
            palm.LodCount = 2;
            palm.SetLods(new[] { new LodRange(0, 6), new LodRange(6, 3) });
            var merged = new Mesh("merged");
            merged.CombineMeshes(new[] { new MeshPart { Mesh = palm, Transform = Mat4.Identity }, new MeshPart { Mesh = palm, Transform = Mat4.Translation(new Vec3(2, 0, 0)) } });
            var copy = palm.Copy();
            r.Put("lods", $"{palm.GetTriangles(0).Length} {palm.GetIndexCount(0)} {palm.GetTriangles(0, 1, true).Length} {palm.GetTriangles(0, -1, true).Length}");
            r.Put("merged", $"{merged.GetIndexCount(0)} {merged.LodCount} {copy.GetTriangles(0, -1, true).Length} {copy.LodCount}");
            palm.Destroy();
            merged.Destroy();
            copy.Destroy();
        });

        private static readonly System.Threading.ManualResetEventSlim ResumeCreation = new();
        private static System.Threading.Tasks.Task<bool>? _oldCreation;
        private static void StartCreation()
        {
            ResumeCreation.Reset();
            using var started = new System.Threading.ManualResetEventSlim();
            _oldCreation = System.Threading.Tasks.Task.Run(() =>
            {
                started.Set();
                if (!ResumeCreation.Wait(TimeSpan.FromSeconds(15))) return false;
                try { _ = new Mesh("old run"); return false; }
                catch (InvalidOperationException) { return true; }
            });
            if (!started.Wait(TimeSpan.FromSeconds(10))) throw new TimeoutException();
        }

        // two runs of one script; the second makes one mesh more before it asks for the cube
        [UnmanagedCallersOnly]
        public static int RenderRunIds(byte* utf8, int length) => Call(utf8, length, r => RunIds(r, false));
        [UnmanagedCallersOnly]
        public static int RenderRunIdsAgain(byte* utf8, int length) => Call(utf8, length, r => RunIds(r, true));
        private static void RunIds(Run r, bool again)
        {
            if (again)
            {
                ResumeCreation.Set();
                r.Put("refused", _oldCreation!.GetAwaiter().GetResult().ToString());
                _oldCreation = null;
            }
            else StartCreation();
            var mesh = new Mesh("hull");
            mesh.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(1, 0, 0), new Vec3(0, 1, 0) });
            mesh.SetTriangles(new[] { 0, 1, 2 });
            var texture = new RuntimeTexture(4, 4, name: "atlas");
            var material = new Material("Lit");
            material.SetTexture("_BaseMap", texture);
            var e = r.World.Create<Transform>();
            Renderers.SetMesh(r.World, e, mesh);
            Renderers.SetMaterial(r.World, e, material);
            var profile = new VolumeProfile();
            profile.Add<ColorAdjustments>(true).Saturation.Override(-20);
            Volumes.SetProfile(r.World, r.World.Create<Jage.Components.Volume>(), profile);
            var extra = again ? new Mesh("extra") : null;
            var cube = Primitives.Of(PrimitiveShape.Cube);
            r.Put("mesh", mesh.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("texture", texture.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("material", material.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("profile", profile.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("extra", (extra?.Id ?? 0).ToString("x16", CultureInfo.InvariantCulture));
            r.Put("cube", cube.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("meshes", Mesh.All().Length - (extra != null ? 1 : 0));
        }

        // UI sprite images through the game's provider (manual 13, "Sprite images"): a sheet's sprite by Image.Sprite, name and alias (ids in
        // ui/ids.txt), a runtime sprite before and after its texture is resized too small and destroyed; each draws its rect or nothing
        [UnmanagedCallersOnly]
        public static int UiSprites(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const int size = 16;
            var rgba = new byte[size * size * 4];
            string Drawn(Action<Image> set)
            {
                var doc = new Document(size, size);
                var image = new Image();
                image.Style.Position = Position.Absolute; image.Style.Left = 0; image.Style.Top = 0; image.Style.Width = size; image.Style.Height = size;
                doc.Root.Add(image);
                set(image);
                doc.Update();
                int at = (8 * size + 8) * 4;
                bool drawn = false;
                for (int i = 0; i < 50 && !drawn; ++i) { drawn = doc.Render(rgba, size, size) && rgba[at + 3] > 200; if (!drawn) System.Threading.Thread.Sleep(10); }
                doc.Destroy();
                return drawn ? $"{rgba[at]} {rgba[at + 1]} {rgba[at + 2]}" : "none";
            }
            string[] ids = (Jage.Assets.Text(Jage.Assets.FindPath("ui/ids.txt")) ?? "").Trim().Split(' ');
            var sheet = ids.Length == 2 ? Sprite.Of(ulong.Parse(ids[0], NumberStyles.HexNumber, CultureInfo.InvariantCulture)) : null;
            r.Put("sheet", Drawn(i => i.Sprite = sheet));
            r.Put("named", Drawn(i => i.SetAttribute("src", "sprite:ui/sheet.png#bottom")));
            r.Put("alias", ids.Length == 2 ? Drawn(i => i.SetAttribute("src", "sprite:" + ids[1])) : "no ids");
            r.Put("unknown", Drawn(i => i.SetAttribute("src", "sprite:ui/sheet.png#nothing")) + " " + Drawn(i => i.SetAttribute("src", "sprite:ui/sheet.png#nothing")));
            var measured = new Document(64, 64);
            measured.Root.Style.AlignItems = Align.FlexStart;
            var free = new Image { Sprite = sheet };
            measured.Root.Add(free);
            measured.Update();
            r.Put("measured", $"{free.Layout.width} {free.Layout.height}");
            measured.Destroy();
            // the runtime texture: red on the left, on the right green below and blue above, bottom-up
            var texture = new RuntimeTexture(32, 16, mipChain: false, name: "ui-sheet");
            void Fill()
            {
                for (int y = 0; y < texture.Height; ++y)
                    for (int x = 0; x < texture.Width; ++x) texture.SetPixelBottomUp(x, y, x < 16 ? new Color(1, 0, 0, 1) : y < 8 ? new Color(0, 1, 0, 1) : new Color(0, 0, 1, 1));
                texture.Apply();
            }
            Fill();
            var made = Sprite.Create(texture, new RectInt(16, 0, 16, 8), new Vec2(0.5f, 0.5f), 16);
            r.Put("made", made == null ? "none" : made.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("runtime", Drawn(i => i.Sprite = made));
            texture.Resize(8, 8);
            texture.Apply();
            r.Put("small", Drawn(i => i.Sprite = made));
            texture.Resize(32, 16);
            Fill();
            r.Put("again", Drawn(i => i.Sprite = made));
            texture.Destroy();
            r.Put("destroyed", Drawn(i => i.Sprite = made));
        });

        // vegetation cells of the meadow's resident chunk (manual 48, "C#"): set a rect, read it back, the source's statistics, refusals
        [UnmanagedCallersOnly]
        public static int Vegetation(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var chunk = new Int2(0, 0);
            var cells = new[] { new VegetationCell(1, 200, 128, true), new VegetationCell(2, 50, 255), new VegetationCell(0, 0, 0) };
            r.Put("available", Jage.Rendering.Vegetation.Available);
            var levels = Jage.Rendering.Vegetation.GetLevels(0);
            r.Put("levels", levels.Length == 1 && levels[0].Triangles == 4 && levels[0].Share == 1 && levels[0].From == 0 &&
                Jage.Rendering.Vegetation.GetLevels(-1).Length == 0 && Jage.Rendering.Vegetation.GetLevels(1024).Length == 0);
            Span<SurfaceCue> mix = stackalloc SurfaceCue[SurfaceAudio.MaxVoices];
            var layer = new SurfaceProfile(new SurfaceCue(1), default, new SurfaceCue(2));
            int n = SurfaceAudio.MixTerrain(12.5, 11.5, new[] { layer }, 0.25f, mix);
            r.Put("paint", n == 2 && mix[0].Id == 1 && mix[1].Id == 2 && mix[1].Gain == 0.5f);
            n = SurfaceAudio.MixTerrain(12.5, 11.5, ReadOnlySpan<SurfaceProfile>.Empty, 1, mix, layer);
            r.Put("fallback", n == 1 && mix[0].Id == 2 && mix[0].Gain == 1);
            var clip = AudioClip.Create("svc-paint", 4800, 1, 48000, false);
            var wet = new SoundGroup { id = "svc/paint", variations = new[] { new SoundGroup.Variation { clip = clip } } };
            var bank = new SoundGroup?[] { null, null, wet };
            r.Put("contact", wet.Prepare() && AudioDirector.EnsureExists().PlaySurface(mix[..n], bank, new Vec3(12.5f, 0, 11.5f)) == 1);
            r.Put("set", Jage.Rendering.Vegetation.SetCells(chunk, new RectInt(10, 12, 3, 1), cells));
            var back = Jage.Rendering.Vegetation.GetCells(chunk, new RectInt(10, 12, 3, 1));
            r.Put("back", back == null ? "none" : string.Join(",", Array.ConvertAll(back, c => c.Word.ToString("x8", CultureInfo.InvariantCulture))));
            r.Put("still", back != null && back[0].Still && !back[1].Still);
            var stats = Jage.Rendering.Vegetation.Stats;
            r.Put("stats", $"{stats.Slots} {stats.Blocks} {stats.Draws} {stats.Instances > 0} {stats.Frames > 0}");
            r.Put("occlusion", $"{stats.OcclusionTestedBlocks} {stats.OccludedBlocks} {stats.OccludedInstances}");
            // a rect past the chunk, an unknown cover, a chunk not resident and a length that is not width * height
            r.Put("refused", $"{!Jage.Rendering.Vegetation.SetCells(chunk, new RectInt(127, 0, 2, 1), cells.AsSpan(0, 2))} {!Jage.Rendering.Vegetation.SetCells(chunk, new RectInt(0, 0, 1, 1), new[] { new VegetationCell(9, 1, 1) })} " +
                             $"{Jage.Rendering.Vegetation.GetCells(new Int2(4, 4), new RectInt(0, 0, 1, 1)) == null} {!Jage.Rendering.Vegetation.SetCells(chunk, new RectInt(0, 0, 2, 2), cells)}");
        });

        // sprites, sorting layers and a draw's sorting fields through the surface (manual 46, "Scripts"): the project's Single icon,
        // a runtime sprite over a runtime texture, a SpriteRenderer's sprite, the layer table, a preload handle
        [UnmanagedCallersOnly]
        public static int Sprites(byte* utf8, int length) => Call(utf8, length, r =>
        {
            AssetRef iconTexture = Jage.Assets.FindPath("loose/icon.png");
            var icon = Sprite.Of(iconTexture.id);
            var actor = r.World.Create<SpriteAnimator, SpriteRenderer>();
            var key = r.World.Create<SpriteFrame2D>();
            r.World.SetParent(key, actor);
            r.World.Get<SpriteFrame2D>(key).sprite = iconTexture;
            r.World.Get<SpriteFrame2D>(key).clip = EngineMemory.Intern("ready");
            r.World.Get<SpriteFrame2D>(key).marker = EngineMemory.Intern("spark");
            r.World.Get<SpriteAnimator>(actor).request = EngineMemory.Intern("ready");
            r.Put("icon", icon == null ? "none" : $"{icon.Rect.x} {icon.Rect.y} {icon.Rect.width} {icon.Rect.height} {icon.Pivot.x} {icon.Pivot.y} {icon.PixelsPerUnit} {icon.IsRuntime} {icon.Texture?.Id == iconTexture.id}");
            if (icon != null) { var b = icon.Bounds; r.Put("bounds", $"{b.center.x} {b.center.y} {b.Size.x} {b.Size.y}"); }
            r.Put("unknown", Sprite.Of(0x1234) == null);
            var texture = new RuntimeTexture(32, 16, name: "sheet");
            var made = Sprite.Create(texture, new RectInt(16, 0, 16, 16), new Vec2(0, 0), 8, new Vec4(2, 3, 4, 5));
            r.Put("made", made == null ? "none" : $"{made.Rect.x} {made.Rect.width} {made.Pivot.x} {made.PixelsPerUnit} {made.Border.x} {made.Border.y} {made.Border.z} {made.Border.w} {made.IsRuntime} {made.Texture?.Id == texture.Id}");
            r.Put("refused", (Sprite.Create(texture, new RectInt(20, 0, 16, 16), new Vec2(0.5f, 0.5f), 8) == null) + " " + (Sprite.Create(texture, new RectInt(0, 0, 4, 4), new Vec2(0.5f, 0.5f), 8, new Vec4(3, 0, 3, 0)) == null));
            var e = r.World.Create<Transform>();
            Renderers.SetSprite(r.World, e, made);
            var sr = r.World.Read<SpriteRenderer>(e);
            r.Put("renderer", (Renderers.Sprite(r.World, e) == made) + " " + sr.color.a + " " + sr.layers + " " + sr.size.x);
            var layers = SortingLayer.Layers;
            var names = new System.Collections.Generic.List<string>();
            foreach (var l in layers) names.Add($"{l.Id}:{l.Name}:{l.Value}");
            r.Put("layers", string.Join(",", names));
            r.Put("lookups", SortingLayer.NameToID("Front") + " " + SortingLayer.NameToID("Nowhere") + " " + SortingLayer.IDToName(7) + "|" + SortingLayer.IDToName(99) + " " + SortingLayer.GetLayerValueFromID(7) + " " + SortingLayer.GetLayerValueFromID(99));
            using (var preload = Jage.Rendering.Sprites.Preload(new[] { icon! }))
                r.Put("preload", preload.Pending + " " + preload.IsDone);
            var mesh = new Mesh("sorted");
            mesh.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(1, 0, 0), new Vec3(0, 1, 0) });
            mesh.SetTriangles(new[] { 0, 1, 2 });
            Graphics.DrawMesh(new DrawParams(new Material("Lit")) { SortingLayer = 7, OrderInLayer = -3 }, mesh, 0, Mat4.Identity);
            ulong id = made?.Id ?? 0;
            made?.Dispose();
            r.Put("disposed", (Sprite.Of(id) == null) + " " + (made?.Id ?? 1));
        });

        // a runtime mesh with two LODs: its bounds, counts and LOD ranges as the surface reads them back
        [UnmanagedCallersOnly]
        public static int Render(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mesh = new Mesh("services");
            mesh.SetVertices(new[] { new Vec3(-1, 0, 2), new Vec3(3, 1, 0), new Vec3(0, -2, 1), new Vec3(1, 1, 1) });
            mesh.SetTriangles(new[] { 0, 1, 2, 1, 3, 2, 0, 1, 3 });
            mesh.LodCount = 2;
            mesh.SetLods(new[] { new LodRange(0, 6), new LodRange(6, 3) });
            mesh.LodSelectionCurve = new LodCurve(1.5f, 0.25f);
            mesh.RecalculateBounds();
            var b = mesh.Bounds;
            r.Put("min", $"{b.Min.x} {b.Min.y} {b.Min.z}");
            r.Put("max", $"{b.Max.x} {b.Max.y} {b.Max.z}");
            r.Put("vertices", mesh.VertexCount);
            r.Put("lods", mesh.LodCount);
            var lods = mesh.Lods(0);
            r.Put("lod1", $"{lods[1].IndexStart} {lods[1].IndexCount}");
            r.Put("curve", $"{mesh.LodSelectionCurve.Slope} {mesh.LodSelectionCurve.Bias}");
            mesh.Destroy();
        });

        // an audio package's shape through the surface: a bus tree, a 2D sound group of a clip made in code, a user volume, an AudioSource
        [UnmanagedCallersOnly]
        public static int Csg(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var e = r.World.Create<Transform, CsgBody>();
            ref var body = ref r.World.Get<CsgBody>(e);
            body.source = Jage.Csg.Box(new Vec3 { x = 4, y = 2, z = 1 });
            body.density = 1000;
            Jage.Csg.Update(r.World, true);
            for (int i = 0; i < 3; i++) r.Put("sequence" + i, Jage.Csg.Subtract(r.World, e, Jage.Csg.Sphere(0.6f), Mat4.Translation(new Vec3 { x = -1 + i, y = 0, z = 0.5f })));
            Jage.Csg.Update(r.World, true);
            var events = Jage.Csg.TakeEvents(r.World);
            r.Put("events", events.Count);
            r.Put("last", events.Count > 0 ? events[events.Count - 1].Sequence : 0);
            r.Put("state", Jage.Csg.State(r.World, e).Replace('\n', ' '));
            r.Put("entity", e.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("reset", Jage.Csg.Reset(r.World, e));
            // Carve answers 0 for an entity that is no body
            var plain = r.World.Create<Transform>();
            r.Put("applied", (Jage.Csg.Carve(r.World, e, CsgOp.Subtract, Jage.Csg.Sphere(0.5f), Mat4.Identity) != 0) + " " + (Jage.Csg.Carve(r.World, plain, CsgOp.Subtract, Jage.Csg.Sphere(0.5f), Mat4.Identity) != 0));
            // a one-shot boolean as a body: the first object's shape carved by the second where it stands
            var wall = Jage.Csg.Brush(r.World, Jage.Csg.Box(new Vec3 { x = 2, y = 2, z = 2 }));
            var hole = Jage.Csg.Brush(r.World, Jage.Csg.Sphere(1.2f));
            var joined = Jage.Csg.Combine(r.World, CsgOp.Subtract, wall, hole);
            Jage.Csg.Update(r.World, true);
            Jage.Csg.Update(r.World, true);
            var made = r.World.Read<CsgBody>(joined);
            r.Put("combine", made.sequence + " " + (made.volume > 6.9f && made.volume < 8f) + " " + Jage.Csg.IsEmpty(r.World, joined) + " " + (Jage.Csg.Triangles(r.World, joined) > 12));
            // one line in a game's Setup keeps the layout from before for what it makes; a combine follows its first body
            CsgUvLayout Of(Entity shape) => r.World.Read<CsgBody>(shape).uv_layout;
            string layouts = Of(wall) + " " + Of(joined);
            Jage.Csg.DefaultUvLayout = CsgUvLayout.Legacy;
            var old = Jage.Csg.Brush(r.World, Jage.Csg.Box(new Vec3 { x = 2, y = 2, z = 2 }));
            layouts += " " + Of(old) + " " + Of(Jage.Csg.Combine(r.World, CsgOp.Subtract, wall, hole));
            Jage.Csg.DefaultUvLayout = CsgUvLayout.Upright;
            r.Put("layouts", layouts + " " + Of(Jage.Csg.Combine(r.World, CsgOp.Subtract, old, hole)) + " " + Of(Jage.Csg.Brush(r.World, Jage.Csg.Sphere(1))));
        });

        // physics through the surface: a crate dropped on a floor, an impulse at a point, the queries, a character move and motor step
        [UnmanagedCallersOnly]
        public static int Physics(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var floor = w.Create<Transform, Collider>();
            w.Get<Transform>(floor).position = new Vec3(0, -0.5f, 0);
            w.Get<Collider>(floor).size = new Vec3(20, 1, 20);
            var crate = w.Create<Transform, RigidBody, Collider>();
            w.Get<Transform>(crate).position = new Vec3(0, 1, 0);
            var drifter = w.Create<Transform, RigidBody, Collider>();
            w.Get<Transform>(drifter).position = new Vec3(10, 5, 0);
            w.Get<RigidBody>(drifter).gravity_scale = 0;
            w.Get<RigidBody>(drifter).linear_damping = 0;
            w.Get<RigidBody>(drifter).angular_damping = 0;
            Jage.Physics.Sync(w);
            r.Put("state", Jage.Physics.TryGetState(w, crate, out var s) ? s.Motion + " " + s.Mass.ToString("F1", CultureInfo.InvariantCulture) + " " + s.Sleeping : "none");
            Jage.Physics.AddForceAtPosition(w, drifter, new Vec3(0, 0, 1000), new Vec3(10.5f, 5, 0), ForceMode.Impulse);
            for (int i = 0; i < 60; i++) Jage.Physics.Step(w, 1f / 60);
            var events = Jage.Physics.TakeEvents(w);
            r.Put("events", events.Count + " " + (events.Count > 0 ? events[0].Kind + " " + (events[0].A == floor) + " " + (events[0].B == crate) : ""));
            r.Put("crate", BitConverter.SingleToInt32Bits(w.Read<Transform>(crate).position.y).ToString("x8", CultureInfo.InvariantCulture));
            Jage.Physics.TryGetState(w, drifter, out var d);
            r.Put("drifter", BitConverter.SingleToInt32Bits(d.Position.z).ToString("x8", CultureInfo.InvariantCulture) + " " + BitConverter.SingleToInt32Bits(d.AngularVelocity.y).ToString("x8", CultureInfo.InvariantCulture));
            var platform = w.Create<Transform, Collider, Body2D>();
            w.Get<Transform>(platform).position = new Vec3(0, 3, 5);
            Jage.Physics.SetCollider2D(ref w.Get<Collider>(platform), Jage.Physics.Shape2D.Box, new Vec2(6, 1));
            Jage.Physics.Sync(w);
            bool ray2 = Jage.Physics.Raycast2D(w, new Vec2(0, 5), new Vec2(0, -1), 10, out var h2) && h2.Collider == platform;
            bool sweep2 = Jage.Physics.Sweep2D(w, Jage.Physics.Shape2D.Circle, new Vec2(1, 1), new Vec2(0, 5), new Vec2(0, -1), 10, out h2) && h2.Body == platform;
            Span<Jage.Physics.Hit> planar = stackalloc Jage.Physics.Hit[2];
            uint count2 = Jage.Physics.Overlap2D(w, Jage.Physics.Shape2D.Capsule, new Vec2(1, 2), new Vec2(0, 3), planar);
            r.Put("plane", ray2 + " " + sweep2 + " " + (count2 == 1 && planar[0].Body == platform));
            r.Put("ray", Jage.Physics.Raycast(w, new Vec3(0, 5, 0), new Vec3(0, -1, 0), 10, out var hit) ? (hit.Collider == crate) + " " + (hit.Normal.y > 0.99f) : "miss");
            r.Put("overlap", string.Join(",", Jage.Physics.OverlapSphere(w, new Vec3(0, 0.5f, 0), 0.2f)) == crate.ToString());
            var moved = Jage.Physics.Move(w, new Vec3(3, 0.5f, 0), new Vec3(0, -1, 0), new Jage.Physics.MoveSettings());
            r.Put("move", moved.Grounded + " " + (moved.Ground == floor) + " " + (MathF.Abs(moved.Position.y - 0.01f) < 0.005f));
            var hero = w.Create<Transform, CharacterMotor>();
            w.Get<Transform>(hero).position = new Vec3(-3, 0.025f, 0);
            Jage.Physics.MotorStep(w, hero, new MotorInput { gait = Gait.Run }, 1f / 30);
            bool grounded = w.Read<CharacterMotor>(hero).grounded;
            Jage.Physics.MotorStep(w, hero, new MotorInput { gait = Gait.Run, jump = true }, 1f / 30);
            r.Put("motor", grounded + " " + (w.Read<CharacterMotor>(hero).vertical_velocity > 4) + " " + (w.Read<Transform>(hero).position.y > 0.1f));
            // straight back from +Z, asked round the falling side
            w.Get<CharacterMotor>(hero).facing = MotorFacing.Wish;
            Jage.Physics.MotorStep(w, hero, new MotorInput { gait = Gait.Run, y = -1, turn_side = -1 }, 1f / 30);
            r.Put("motor_side", (w.Read<CharacterMotor>(hero).yaw < -1).ToString());
            // a ceiling 1.7 m over the floor: a capsule of 1.8 m and the motor's of 1.73 m under it are pinched and keep their footing
            var ceiling = w.Create<Transform, Collider>();
            w.Get<Transform>(ceiling).position = new Vec3(-6, 1.95f, 0);
            w.Get<Collider>(ceiling).size = new Vec3(2, 0.5f, 2);
            Jage.Physics.Sync(w);
            var pinched = Jage.Physics.Move(w, new Vec3(-6, 0.05f, 0), new Vec3(0, 0, 0), new Jage.Physics.MoveSettings());
            var crouched = w.Create<Transform, CharacterMotor>();
            w.Get<Transform>(crouched).position = new Vec3(-6, 0.025f, 0);
            Jage.Physics.MotorStep(w, crouched, new MotorInput { gait = Gait.Idle }, 1f / 30);
            r.Put("pinch", pinched.Pinched + " " + (MathF.Abs(pinched.Position.y - 0.01f) < 0.001f) + " " + w.Read<CharacterMotor>(crouched).pinched);
            // the pinch names the floor holding it, the ceiling and how deep the head is in it: 1.81 and 1.755 m tops under 1.7 m
            var held = w.Read<CharacterMotor>(crouched);
            r.Put("pinched_by", (pinched.PinchFloor == floor) + " " + (pinched.PinchBody == ceiling) + " " + (MathF.Abs(pinched.PinchDepth - 0.11f) < 0.002f) + " " + (held.pinch_floor == floor) + " "
                + (held.pinch_body == ceiling) + " " + (MathF.Abs(held.pinch_depth - 0.055f) < 0.002f));
            // a follow camera stepped by hand settles behind and above the drifter; an entity without one is refused
            var eye = w.Create<Transform, FollowCamera>();
            w.Get<FollowCamera>(eye).target = drifter;
            bool followed = Jage.Physics.FollowStep(w, eye, 1f / 30);
            var at = w.Read<Transform>(eye).position;
            var dp = w.Read<Transform>(drifter).position;
            float flat = MathF.Sqrt((at.x - dp.x) * (at.x - dp.x) + (at.z - dp.z) * (at.z - dp.z));
            r.Put("follow", followed + " " + (MathF.Abs(flat - 9) < 0.01f && MathF.Abs(at.y - dp.y - 3.5f) < 0.01f) + " " + Jage.Physics.FollowStep(w, hero, 1f / 30));
            Jage.Physics.Release(w);
            r.Put("released", Jage.Physics.TryGetState(w, crate, out _) ? "alive" : "gone");
        });

        // water, weather and sky through the surface: the ocean and a lake sampled, the wave height, the weather in a transition, the wind,
        // the sky's bodies and the weather inside and at the edge of a weather zone, as bits
        [UnmanagedCallersOnly]
        public static int Water(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            using (var fields = w.Query<Jage.Components.Water>())
            {
                var falling = fields.Single();
                Span<WaterSampler.FlowDrop> span = stackalloc WaterSampler.FlowDrop[2];
                span.Clear();
                int count = WaterSampler.GetFlowDrops(w, falling);
                bool shortRead = WaterSampler.GetFlowDrops(w, falling, span[..1]) == 2 && span[1].Width == 0;
                r.Put("drops", count == 2 && shortRead && WaterSampler.GetFlowDrops(w, falling, span) == 2
                    && span[0].Foot.x == 2 && span[0].Foot.y == 5 && span[0].Foot.z == 4 && span[0].Width == 12
                    && span[0].Height == 4 && span[0].Flow == 51 && span[1].Flow == 27);
            }
            var ocean = w.Create<Transform, Jage.Components.Ocean>();
            var lake = w.Create<Transform, Jage.Components.Water>();
            w.Get<Transform>(lake).position = new Vec3(100, -1, 0);
            w.Get<Jage.Components.Water>(lake).size = new Vec3(20, 2, 20);
            var weather = w.Create<Jage.Components.Weather>();
            w.Get<Jage.Components.Weather>(weather).preset = WeatherPreset.Overcast;
            w.Get<Jage.Components.Weather>(weather).target = WeatherPreset.Storm;
            w.Get<Jage.Components.Weather>(weather).transition_seconds = 30;
            w.Get<Jage.Components.Weather>(weather).fog_layer_height = 120;
            w.Get<Jage.Components.Weather>(weather).fog_layer_albedo = 0.97f;
            var sky = w.Create<Jage.Components.Sky>();
            w.Get<Jage.Components.Sky>(sky).time_of_day = 16.5f;
            w.Get<Jage.Components.Sky>(sky).day_length_minutes = 2;
            w.Get<Jage.Components.Sky>(sky).sun_by_location = true;
            w.Get<Jage.Components.Sky>(sky).day_of_year = 172;
            w.Get<Jage.Components.Sky>(sky).latitude = 47.3f;
            w.Get<Jage.Components.Sky>(sky).north_degrees = 73;
            w.Get<Jage.Components.Sky>(sky).mirror_east = true;
            var zone = w.Create<Transform, Jage.Components.WeatherZone>();
            w.Get<Transform>(zone).position = new Vec3(300, 0, 0);
            w.Get<Jage.Components.WeatherZone>(zone).size = new Vec3(400, 200, 400);
            w.Get<Jage.Components.WeatherZone>(zone).blend = 50;
            w.Get<Jage.Components.WeatherZone>(zone).preset = WeatherPreset.Custom;
            w.Get<Jage.Components.WeatherZone>(zone).wind_speed = 20;
            w.Get<Jage.Components.WeatherZone>(zone).gustiness = 0.8f;
            w.Get<Jage.Components.WeatherZone>(zone).cloud_coverage = 0.9f;
            w.Get<Jage.Components.WeatherZone>(zone).rain = 0.7f;
            w.Get<Jage.Components.WeatherZone>(zone).fog_density = 0.002f;
            w.Get<Jage.Components.WeatherZone>(zone).fog_layer_density = 0.003f;
            var clear = w.Create<Transform, Jage.Components.WeatherZone>();
            w.Get<Transform>(clear).position = new Vec3(3000, 0, 0);
            w.Get<Jage.Components.WeatherZone>(clear).size = new Vec3(400, 200, 400);
            w.Get<Jage.Components.WeatherZone>(clear).blend = 50;
            w.Get<Jage.Components.WeatherZone>(clear).preset = WeatherPreset.Clear;
            w.Get<Jage.Components.Weather>(weather).cloud_spread = 250;
            w.Get<Jage.Components.Weather>(weather).second_coverage = 0.3f;
            w.Get<Jage.Components.WeatherZone>(zone).cloud_altitude = 700;
            string Bits(float v) => BitConverter.SingleToInt32Bits(v).ToString("x8", CultureInfo.InvariantCulture);
            string V(Vec3 v) => Bits(v.x) + " " + Bits(v.y) + " " + Bits(v.z);
            string Surface(WaterSampler.Surface s) => Bits(s.Height) + " " + V(s.Normal) + " " + V(s.Velocity) + " " + (s.Owner == lake ? "lake" : "ocean");
            r.Put("sea", WaterSampler.TrySample(w, new Vec3(12.5f, 0, -40.25f), 300, 30, out var sea) ? Surface(sea) : "none");
            r.Put("lake", WaterSampler.TrySample(w, new Vec3(104, 0, 2), 300, 30, out var still) ? Surface(still) : "none");
            r.Put("waves", Bits(WaterSampler.WaveHeight(w, 450, 30)));
            var hull = w.Create<Transform, WaterExcluder>();
            w.Get<Transform>(hull).position = new Vec3(104, 0, 2);
            bool Wet() => WaterSampler.TrySample(w, new Vec3(104, 0, 2), 300, 30, out _);
            bool pond = w.Read<WaterExcluder>(hull).waters == ExcluderWaters.Sea && Wet();
            w.Get<WaterExcluder>(hull).waters = ExcluderWaters.All;
            bool dry = !Wet();
            w.Get<WaterExcluder>(hull).waters = ExcluderWaters.Off;
            r.Put("flood", pond && dry && Wet());
            w.Get<Transform>(lake).position = new Vec3(100, 9, 0);
            var cells = new WaterSampler.FlowCell[] { new(-4, 2), new(3, -1, 0.8f) };
            string flowPath = r.Out + ".jageflow";
            bool Write(ReadOnlySpan<byte> white = default) =>
                WaterSampler.WriteFlowFile(flowPath, new Vec2(92, -4), new Vec2(108, 4), 2, 1, cells, white);
            r.Put("flowFile", Write() && Write(new byte[] { 0, 237 }) && !Write(new byte[] { 1 }));
            bool Set(uint width) => WaterSampler.SetFlowField(w, lake, new Vec2(92, -4), new Vec2(108, 4), width, 1, cells);
            bool Current(float x, float z) => WaterSampler.TrySample(w, new Vec3(104, 10, 0), 300, 30, out var s)
                && s.Owner == lake && s.Velocity.x == x && s.Velocity.z == z;
            bool installed = Set(2);
            cells[1] = new(7, 2);
            r.Put("flowSet", installed && Current(3, -1));
            r.Put("flowUpdate", Set(2) && Current(7, 2));
            r.Put("flowReject", !Set(uint.MaxValue) && !Set(1) && Current(7, 2));
            r.Put("bank", WaterBanks.Apply(w, lake, "lake-shore", 73) && w.Read<Jage.Components.Water>(lake).bank_seed == 73
                && EngineMemory.Text(w.Read<Jage.Components.Water>(lake).bank_rule) == "lake-shore"
                && !WaterBanks.Apply(w, lake, "../escape") && !WaterBanks.Apply(w, weather, "built-quay")
                && WaterBanks.Apply(w, lake, "") && w.Read<Jage.Components.Water>(lake).bank_rule.hash == 0);
            r.Put("flowClear", WaterSampler.ClearFlowField(w, lake) && Current(0, 0) && !WaterSampler.ClearFlowField(w, weather));
            w.Add<LakeOutline>(lake);
            var border = w.ResizeBuffer<Vec2>(lake, LakeOutline.pointsField, 6);
            border[0] = new(-10, -10); border[1] = new(10, -10); border[2] = new(10, -2);
            border[3] = new(0, -2); border[4] = new(0, 10); border[5] = new(-10, 10);
            bool Arm(float x) => WaterSampler.TrySample(w, new Vec3(x, 10, 0), 300, 30, out var hit) && hit.Owner == lake;
            bool clipped = Arm(96) && !Arm(104);
            w.Remove<LakeOutline>(lake);
            r.Put("shore", clipped && Arm(104));
            var resolved = WeatherState.Resolve(w, 450, 30);
            r.Put("weather", resolved.Present + " " + Bits(resolved.WindSpeed) + " " + Bits(resolved.Rain) + " " + Bits(resolved.CloudCoverage) + " " + Bits(resolved.Lighting) + " " + Bits(resolved.Blend));
            r.Put("wind", V(WeatherState.Wind(w, 450, 30)));
            WeatherState.WindAt open = WeatherState.Wind(w, 450, 30, new Vec3(-40, 2, 17)), edge = WeatherState.Wind(w, 450, 30, new Vec3(120, 1, 0));
            r.Put("windAt", open.Present + " " + V(open.Velocity) + " " + Bits(open.Share) + " " + Bits(open.Exposure) + " " + V(edge.Velocity) + " " + Bits(edge.Share));
            var inZone = WeatherState.Resolve(w, 450, 30, new Vec3(300, 1, 0));
            var atEdge = WeatherState.Resolve(w, 450, 30, new Vec3(120, 1, 0));
            Vec3[] gustPoints = { new Vec3(300, 1, 0), new Vec3(120, 1, 0), new Vec3(-5000, 1, 0) };
            r.Put("gust_at", string.Join(" ", Array.ConvertAll(gustPoints, x => Bits(WeatherState.Gust(w, 450, 30, x)))));
            r.Put("zone", inZone.Present + " " + Bits(inZone.WindSpeed) + " " + Bits(inZone.Rain) + " " + Bits(inZone.FogDensity) + " " + Bits(atEdge.WindSpeed) + " " + Bits(atEdge.Rain) + " " + Bits(atEdge.CloudCoverage) + " " + Bits(atEdge.Lighting));
            r.Put("layer", Bits(inZone.FogLayerDensity) + " " + Bits(atEdge.FogLayerDensity) + " " + Bits(inZone.FogLayerHeight) + " " + Bits(resolved.FogLayerAlbedo));
            r.Put("cloud_type", Bits(resolved.CloudType) + " " + Bits(inZone.CloudType) + " " + Bits(WeatherState.Resolve(w, 450, 30, new Vec3(3000, 1, 0)).CloudType) + " "
                                + Bits(WeatherState.Resolve(w, 450, 30, new Vec3(2820, 1, 0)).CloudType));
            var clouds = WeatherState.ResolveClouds(w, 450, 30);
            var over = WeatherState.CloudsOver(w, 450, 30, new Vec3(300, 1, 0));
            r.Put("clouds", clouds.Present + " " + Bits(clouds.Altitude) + " " + Bits(clouds.Spread) + " " + Bits(clouds.SecondCoverage) + " " + Bits(WeatherState.ResolveClouds(w, 450, 30, new Vec3(300, 1, 0)).Altitude));
            r.Put("cloud_over", over.IsCloud + " " + Bits(over.Base) + " " + Bits(over.Top) + " " + Bits(over.Coverage) + " " + WeatherState.TryCloudLand(w, out _));
            r.Put("daylight", SkyState.TryDaylight(w, out var sunlight) ? Bits(sunlight.Sunrise) + " " + Bits(sunlight.Sunset) + " " + Bits(sunlight.NoonHeight) + " " + sunlight.State : "none");
            r.Put("sky", SkyState.TryAt(w, 900, 30, out var bodies) ? Bits(bodies.Hours) + " " + V(bodies.Sun) + " " + V(bodies.Moon) : "none");
            // a river over an edge into the sea: its fall, and a span with no room for it
            var river = w.Create<Transform, Jage.Components.Spline, Jage.Components.SplineSweep, Jage.Components.Water, Jage.Components.WaterFall>();
            var bed = w.ResizeBuffer<Vec3>(river, Jage.Components.Spline.pointsField, 4);
            bed[0] = new Vec3(600, 20, -48); bed[1] = new Vec3(600, 20, -24); bed[2] = new Vec3(600, 20, 0); bed[3] = new Vec3(600, -5, 1);
            w.Get<Jage.Components.Water>(river).kind = WaterKind.River;
            w.Get<Jage.Components.Water>(river).flow_speed = 2;
            w.Get<Jage.Components.WaterFall>(river).mist = 0;
            Span<WaterFalls.Fall> falls = stackalloc WaterFalls.Fall[2];
            int found = WaterFalls.Read(w, river, falls);
            var f = falls[0];
            r.Put("falls", found + " " + WaterFalls.Read(w, river, default) + " " + WaterFalls.Read(w, lake, falls));
            r.Put("fall", found == 0 ? "none" : string.Join(" ", V(f.Edge), V(f.Landing), V(f.Along), Bits(f.Width), Bits(f.WidthFoot), Bits(f.Height), Bits(f.Seconds), Bits(f.Launch), Bits(f.Impact), Bits(f.Discharge),
                                                                  Bits(f.Strands), Bits(f.Foam), Bits(f.Spray), Bits(f.Mist), Bits(f.Wet), f.Pool, f.PoolBody == ocean));
        });

        // splines through the surface: the length, the frame at a distance and the frames every 7.5 m of an S-curve through seven points
        [UnmanagedCallersOnly]
        public static int Spline(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var e = w.Create<Transform, Jage.Components.Spline>();
            float[] xz = { 0, 0, 10, 8, 20, -8, 30, 0, 40, 8, 50, -8, 60, 0 };
            var points = w.ResizeBuffer<Vec3>(e, Jage.Components.Spline.pointsField, 7);
            for (int i = 0; i < 7; i++) points[i] = new Vec3(xz[i * 2], 0, xz[i * 2 + 1]);
            string Bits(float v) => BitConverter.SingleToInt32Bits(v).ToString("x8", CultureInfo.InvariantCulture);
            string FrameBits(Splines.Frame f) => string.Join(" ", Bits(f.Distance), Bits(f.Position.x), Bits(f.Position.y), Bits(f.Position.z), Bits(f.Tangent.x), Bits(f.Tangent.y), Bits(f.Tangent.z),
                                                            Bits(f.Normal.x), Bits(f.Normal.y), Bits(f.Normal.z), Bits(f.Binormal.x), Bits(f.Binormal.y), Bits(f.Binormal.z));
            r.Put("length", BitConverter.DoubleToInt64Bits(Splines.Length(w, e)).ToString("x16", CultureInfo.InvariantCulture));
            r.Put("at", Splines.TryEvaluate(w, e, 30.0, out var at) ? FrameBits(at) : "none");
            r.Put("past", Splines.TryEvaluate(w, e, Splines.Length(w, e) + 10.0, out var past) ? FrameBits(past) : "none");
            r.Put("before", Splines.TryEvaluate(w, e, -5.0, out var before) ? FrameBits(before) : "none");
            var frames = Splines.Frames(w, e, 7.5f);
            r.Put("count", frames.Length);
            r.Put("first", frames.Length > 0 ? FrameBits(frames[0]) : "none");
            r.Put("middle", frames.Length > 0 ? FrameBits(frames[frames.Length / 2]) : "none");
            r.Put("last", frames.Length > 0 ? FrameBits(frames[^1]) : "none");
            var bare = w.Create<Transform>();
            r.Put("bare", Splines.TryEvaluate(w, bare, 1.0, out _) + " " + Splines.Length(w, bare) + " " + Splines.Frames(w, bare, 1f).Length);
        });

        // phone AR through the surface: resume the paused session, place the AR camera, hit test at the recorded tap, anchor an entity on the
        // hit, pause and resume, replay to the end; the C++ test runs the same steps through the C++ API
        [UnmanagedCallersOnly]
        public static int Ar(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var sim = r.Simulation;
            string Bits(float v) => BitConverter.SingleToInt32Bits(v).ToString("x8", CultureInfo.InvariantCulture);
            string PoseBits(Vec3 p, Quat q) => string.Join(" ", Bits(p.x), Bits(p.y), Bits(p.z), Bits(q.x), Bits(q.y), Bits(q.z), Bits(q.w));
            var session = w.GetSingletonEntity<ArSession>();
            sim.StepOnce();
            r.Put("opened", w.Read<ArSession>(session).state);
            r.Put("configs", string.Join(" ", Array.ConvertAll(Jage.Ar.CameraConfigs(w), c => c.ImageWidth + "x" + c.ImageHeight + " " + c.MaxFps + " " + c.Stabilization)));
            w.Get<ArSession>(session).focus = ArFocusMode.Fixed;
            w.Get<ArSession>(session).paused = false;
            var camera = w.Create<Transform, ArCamera>();
            while (w.Read<ArSession>(session).frame < 11) sim.StepOnce();
            if (!Jage.Ar.TryFrame(w, out var frame)) throw new InvalidOperationException("no AR frame");
            r.Put("frame", frame.Index + " " + frame.Tracking + " " + PoseBits(frame.Camera.Position, frame.Camera.Rotation) + " " + Bits(frame.Lens.y) + " " + frame.ViewWidth);
            r.Put("projection", Jage.Ar.TryProjection(w, 0.1f, 50f, out var projection) ? Bits(projection.m0) + " " + Bits(projection.m10) + " " + Bits(projection.m14) : "none");
            var hits = Jage.Ar.HitTest(w, new Vec2(frame.ViewWidth * 0.5f, frame.ViewHeight * 0.625f));
            r.Put("hits", hits.Length > 0 ? hits.Length + " " + hits[0].Kind + " " + hits[0].Trackable + " " + PoseBits(hits[0].Pose.Position, hits[0].Pose.Rotation) : "none");
            var animal = w.Create<Transform>();
            r.Put("anchor", hits.Length > 0 ? Jage.Ar.Anchor(w, animal, hits[0]) : 0UL);
            r.Put("planes", string.Join(" ", Array.ConvertAll(Jage.Ar.Planes(w), p => p.Id + ":" + p.PolygonVertices)));
            byte[] luminance = Array.Empty<byte>();
            r.Put("image", Jage.Ar.TryCameraImage(w, ref luminance, out uint iw, out uint ih) ? iw + "x" + ih + " " + luminance[0] + " " + luminance[iw * ih - 1] : "none");
            w.Get<ArSession>(session).paused = true;
            sim.StepOnce();
            r.Put("paused", w.Read<ArSession>(session).state + " " + w.Read<ArSession>(session).frame);
            r.Put("focus", w.Read<ArSession>(session).focus);
            bool setCap = Jage.Ar.SetMaxExposureMs(w, 4.0f);
            sim.StepOnce();
            bool gotCap = Jage.Ar.TryCameraExposure(w, out var exp);
            float capMs = w.Read<ArSession>(session).max_exposure_ms;
            r.Put("exposure", (setCap && gotCap) ? $"{exp.CapSupported} {exp.RequestedMaxNs} {exp.AppliedMaxNs} {capMs.ToString("0.0", CultureInfo.InvariantCulture)}" : "none");
            w.Get<ArSession>(session).paused = false;
            int steps = 0;
            while (w.Read<ArSession>(session).state == ArSessionState.Running && steps++ < 10000) sim.StepOnce();
            ref readonly var placed = ref w.Read<Transform>(animal);
            ref readonly var seen = ref w.Read<Transform>(camera);
            r.Put("end", w.Read<ArSession>(session).state + " " + w.Read<ArSession>(session).frame + " " + w.Read<ArAnchor>(animal).tracking);
            r.Put("anchored", PoseBits(placed.position, placed.rotation));
            r.Put("camera", PoseBits(seen.position, seen.rotation));
            r.Put("released", Jage.Ar.ReleaseAnchor(w, animal) + " " + w.Has<ArAnchor>(animal));
        });

        // marker observations through the surface: the replay's recorded detections delivered by the world's tracker, step by step
        [UnmanagedCallersOnly]
        public static int ArMarkers(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var sim = r.Simulation;
            string Bits(float v) => BitConverter.SingleToInt32Bits(v).ToString("x8", CultureInfo.InvariantCulture);
            var session = w.GetSingletonEntity<ArSession>();
            var seen = new System.Text.StringBuilder();
            int steps = 0;
            while (w.Read<ArSession>(session).state != ArSessionState.Finished && steps++ < 10000)
            {
                sim.StepOnce();
                foreach (var o in Jage.Ar.Observations(w))
                    seen.Append(o.Frame).Append(':').Append(o.Id).Append(':').Append(o.Region).Append(':').Append(o.FrameTimestampNs).Append(':').Append(Bits(o.BottomLeft.x)).Append(Bits(o.TopRight.y)).Append(Bits(o.Margin)).Append(' ');
            }
            r.Put("observations", seen.ToString());
            var tracker = w.GetSingletonEntity<ArMarkerTracker>();
            r.Put("tracker", w.Read<ArMarkerTracker>(tracker).running + " " + w.Read<ArMarkerTracker>(tracker).observations);
        });

        // the route through the surface: the ArRoute entity's state, visibility and Transform each step, as the system writes them
        [UnmanagedCallersOnly]
        public static int ArRouteSteps(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var sim = r.Simulation;
            string Bits(float v) => BitConverter.SingleToInt32Bits(v).ToString("x8", CultureInfo.InvariantCulture);
            var session = w.GetSingletonEntity<ArSession>();
            var route = w.GetSingletonEntity<ArRoute>();
            var seen = new System.Text.StringBuilder();
            int steps = 0;
            while (w.Read<ArSession>(session).state != ArSessionState.Finished && steps++ < 10000)
            {
                sim.StepOnce();
                var c = w.Read<ArRoute>(route);
                var t = w.Read<Transform>(route);
                seen.Append(c.state).Append(':').Append(c.visible).Append(':').Append(c.measurements).Append(':').Append(Bits(t.position.x)).Append(Bits(t.position.z)).Append(Bits(t.rotation.y)).Append(' ');
            }
            r.Put("route", seen.ToString());
            r.Put("anchors", w.Read<ArRoute>(route).anchors.ToString(CultureInfo.InvariantCulture));
            r.Put("snaps", w.Read<ArRoute>(route).snaps.ToString(CultureInfo.InvariantCulture) + ":" + w.Read<ArRoute>(route).filter);
        });

        // the route's stations through the surface: the events taken each step and the progress, as the system fires them
        [UnmanagedCallersOnly]
        public static int ArStations(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var sim = r.Simulation;
            var session = w.GetSingletonEntity<ArSession>();
            var seen = new System.Text.StringBuilder();
            int steps = 0;
            double last = 0;
            // the event form: the three events, raised in order by the pump each step
            void Add(Jage.Ar.StationEvent e) => seen.Append(e.Station.Id).Append(':').Append((int)e.Kind).Append(':').Append(e.Late ? 1 : 0).Append(':').Append(e.Lap).Append(':')
                .Append(BitConverter.DoubleToInt64Bits(e.Progress).ToString("x16", CultureInfo.InvariantCulture)).Append(' ');
            Action<Jage.Ar.StationEvent> handler = Add;
            // a subscriber that throws on its first event: it alone stops, every event still reaches the others
            int thrown = 0;
            Action<Jage.Ar.StationEvent> thrower = _ => { ++thrown; throw new InvalidOperationException("a station handler"); };
            Jage.Ar.StationEntered += thrower;
            Jage.Ar.StationEntered += handler;
            Jage.Ar.StationLeft += handler;
            Jage.Ar.StationSkipped += handler;
            try
            {
                while (w.Read<ArSession>(session).state != ArSessionState.Finished && steps++ < 10000)
                {
                    sim.StepOnce();
                    Jage.Ar.PumpStations(w);
                    if (Jage.Ar.TryTrackProgress(w, out var p)) last = p.Progress;
                }
            }
            finally
            {
                Jage.Ar.StationEntered -= handler;
                Jage.Ar.StationLeft -= handler;
                Jage.Ar.StationSkipped -= handler;
                Jage.Ar.StationEntered -= thrower;
            }
            r.Put("events", seen.ToString());
            r.Put("thrown", thrown.ToString(CultureInfo.InvariantCulture));
            r.Put("progress", BitConverter.DoubleToInt64Bits(last).ToString("x16", CultureInfo.InvariantCulture));
            var route = w.GetSingletonEntity<ArRoute>();
            r.Put("component", BitConverter.SingleToInt32Bits(w.Read<ArRoute>(route).progress).ToString("x8", CultureInfo.InvariantCulture));
        });

        // a mapping pass through the surface: started after the session's first step, stopped at the replay's end
        [UnmanagedCallersOnly]
        public static int ArMappingCapture(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var sim = r.Simulation;
            var session = w.GetSingletonEntity<ArSession>();
            sim.StepOnce();
            r.Put("started", Jage.Ar.StartMappingCapture(w, "jage-services-mapping-cs.jagear").ToString());
            int steps = 0;
            while (w.Read<ArSession>(session).state != ArSessionState.Finished && steps++ < 10000) sim.StepOnce();
            r.Put("stopped", Jage.Ar.StopCapture(w).ToString());
        });

        [UnmanagedCallersOnly]
        public static int TextSnapshots(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(100, 100);
            var label = new Label();
            doc.Root.Add(label);
            bool values = true;
            foreach (string value in new[] { new string('x', 8192) + "ä", "short", "" })
            {
                Application.LoadingStatus = value;
                Preferences.SetString("snapshot.text", value);
                label.Name = value;
                label.SetAttribute("snapshot", value);
                values &= Application.LoadingStatus == value && Preferences.Get("snapshot.text") == value;
                values &= label.Name == value && label.GetAttribute("snapshot") == value;
                values &= doc.SetData("{\"value\":\"" + value + "\"}");
                using var json = JsonDocument.Parse(doc.Data);
                values &= json.RootElement.GetProperty("value").GetString() == value;
            }
            Preferences.Delete("snapshot.text");
            r.Put("values", values);
            r.Put("missing", Preferences.Get("snapshot.text") == null && label.GetAttribute("absent") == null);
            doc.Destroy();
            using var store = KeyValueStore.Open(r.Out + ".store");
            bool stored = store != null;
            if (store != null)
            {
                string large = new string('z', 8192);
                stored &= store.Set("value", large) && store.Get("value") == large;
                stored &= store.Set("value", "") && store.Get("value") == "";
                stored &= store.Delete("value") && store.Get("value") == null;
                var saves = new Saves(store, manualSlots: 64);
                stored &= saves.List().Count >= 64;
            }
            r.Put("stored", stored);
        });

        // The batch of the crash cases: age group and picture count together, the stale flag removed.
        private static KeyValueBatch AgeBatch() => new KeyValueBatch().SetInt("settings/age", 6).Set("settings/pictures", "12").Delete("settings/stale");

        // One commit of AgeBatch on r.Out + ".store", then the batch's other edges.
        [UnmanagedCallersOnly]
        public static int KvBatchCommit(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using (var store = KeyValueStore.Open(r.Out + ".store"))
            {
                if (store == null) { r.Put("opened", false); return; }
                var batch = AgeBatch();
                r.Put("count", batch.Count);
                r.Put("before", $"{store.Get("settings/age")} {store.Get("settings/pictures")} {store.Get("settings/stale")}");
                r.Put("commit", store.Commit(batch));
                r.Put("after", $"{store.Get("settings/age")} {store.Get("settings/pictures")} {store.Has("settings/stale")}");
            }
            using (var other = KeyValueStore.Open(r.Out + ".other"))
            {
                if (other == null) { r.Put("opened", false); return; }
                bool empty = other.Commit(new KeyValueBatch());
                string text = "gr\u00fc\u00dfe " + new string('z', 9000);
                var ordered = new KeyValueBatch().Set("k", "first").Delete("k").Set("k", text).Set("gone", "x").Delete("gone").SetFloat("f", 0.1f);
                bool committed = other.Commit(ordered);
                r.Put("ordered", $"{empty} {committed} {other.Get("k") == text} {other.Has("gone")} {other.GetFloat("f") == 0.1f} {ordered.Count}");
                ordered.Clear();
                r.Put("cleared", ordered.Count);
                other.Dispose();
                r.Put("disposed", other.Commit(AgeBatch()));
            }
        });

        // A child process of the crash cases (argument: mode, then the store folder), killed by its parent; it ends on its own after a minute.
        // build: a batch is built and never committed. loop: batch after batch commits, generation g writing age g, pictures "g:" and
        // padding, and the flag g on even g, deleted on odd g.
        [UnmanagedCallersOnly]
        public static int KvBatchChild(byte* utf8, int length)
        {
            string[] args = Encoding.UTF8.GetString(utf8, length).Split('\0');
            using var store = KeyValueStore.Open(args[1]);
            if (store == null) return 2;
            var stop = DateTime.UtcNow.AddMinutes(1);
            if (args[0] == "build")
            {
                var batch = AgeBatch();
                Console.Out.Write($"built {batch.Count}\n");
                Console.Out.Flush();
                while (DateTime.UtcNow < stop) System.Threading.Thread.Sleep(100);
                return 3;
            }
            string padding = new string('p', 256 * 1024);
            for (int g = 1; DateTime.UtcNow < stop; ++g)
            {
                var batch = new KeyValueBatch().SetInt("settings/age", g).Set("settings/pictures", g.ToString(CultureInfo.InvariantCulture) + ":" + padding);
                if (g % 2 == 0) batch.SetInt("settings/flag", g);
                else batch.Delete("settings/flag");
                if (!store.Commit(batch)) return 4;
                if (g == 1) { Console.Out.Write("committing\n"); Console.Out.Flush(); }
            }
            return 3;
        }

        [UnmanagedCallersOnly]
        public static int SnapshotEvents(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using (var world = World.CreateWorld())
            {
                var body = world.Create<Transform, CsgBody>();
                world.Get<CsgBody>(body).source = Jage.Csg.Box(new Vec3(2, 2, 2));
                Jage.Csg.Update(world, true);
                _ = Jage.Csg.TakeEvents(world);
                for (int i = 0; i < 64; ++i)
                    _ = Jage.Csg.Subtract(world, body, Jage.Csg.Box(new Vec3(1, 1, 1)), Mat4.Translation(new Vec3(100, 0, 0)));
                Jage.Csg.Update(world, true);
                var events = Jage.Csg.TakeEvents(world);
                bool ordered = events.Count == 64;
                for (int i = 0; i < events.Count; ++i) ordered &= events[i].Sequence == (uint)(i + 1);
                r.Put("csg", ordered && Jage.Csg.TakeEvents(world).Count == 0);
            }
            using (var world = World.CreateWorld())
            {
                var floor = world.Create<Transform, Collider>();
                world.Get<Transform>(floor).position = new Vec3(0, -0.5f, 0);
                world.Get<Collider>(floor).size = new Vec3(400, 1, 20);
                for (int i = 0; i < 64; ++i)
                {
                    var box = world.Create<Transform, RigidBody, Collider>();
                    world.Get<Transform>(box).position = new Vec3(i * 3 - 96, 0.49f, 0);
                }
                Jage.Physics.Sync(world);
                var overlaps = Jage.Physics.OverlapSphere(world, new Vec3(0, 0, 0), 200);
                r.Put("overlap", overlaps.Count == 65 && overlaps.Contains(floor));
                Jage.Physics.Step(world, 1f / 60);
                var events = Jage.Physics.TakeEvents(world);
                bool contacts = events.Count == 64;
                foreach (var e in events) contacts &= e.A == floor || e.B == floor;
                r.Put("physics", contacts && Jage.Physics.TakeEvents(world).Count == 0);
                Jage.Physics.Release(world);
            }
        });

        [UnmanagedCallersOnly]
        public static int AudioSnapshots(byte* utf8, int length) => Call(utf8, length, r =>
        {
            int nuls = 0, statsParsed = 0, parametersParsed = 0;
            bool freshMeters = true;
            var statsLengths = new System.Collections.Generic.HashSet<int>();
            var parameterLengths = new System.Collections.Generic.HashSet<int>();
            for (int i = 0; i < 2000; ++i)
            {
                string text = AudioEngine.Stats();
                nuls += text.Contains('\0') ? 1 : 0;
                statsLengths.Add(text.Length);
                using var doc = JsonDocument.Parse(text);
                if (i == 0)
                {
                    freshMeters &= doc.RootElement.GetProperty("buses").GetArrayLength() > 0;
                    foreach (var bus in doc.RootElement.GetProperty("buses").EnumerateArray())
                        foreach (string field in new[] { "peak", "rms" })
                            freshMeters &= bus.GetProperty(field).ValueKind == JsonValueKind.Number && bus.GetProperty(field).GetDouble() == 0;
                }
                ++statsParsed;
            }
            for (int i = 0; i < 2000; ++i)
            {
                string text = AudioParameters.List();
                nuls += text.Contains('\0') ? 1 : 0;
                parameterLengths.Add(text.Length);
                using var doc = JsonDocument.Parse(text);
                if (doc.RootElement.ValueKind == JsonValueKind.Array) ++parametersParsed;
            }
            r.Put("stats_parsed", statsParsed);
            r.Put("parameters_parsed", parametersParsed);
            r.Put("nuls", nuls);
            r.Put("fresh_meters", freshMeters);
            r.Put("lengths", statsLengths.Count > 1 && parameterLengths.Count > 1);
        });

        private sealed class ClipUpdates : ISystem
        {
            public string Path = "";
            public string MissingPath = "";
            public readonly AudioClip?[] Clips = new AudioClip?[13];
            public int Step;
            public bool Accepted;
            public void Declare(SystemBuilder b) => b.Name("services.clip_updates").Group(SystemGroup.Presentation);
            public void OnUpdate(ref SystemContext ctx)
            {
                if (Step == 0) return;
                if (Step == 1)
                {
                    Clips[0] = AudioClip.Load(new AssetRef { id = 1 });
                    Clips[1] = AudioClip.LoadResource("tone2");
                    Accepted = AudioClip.TryLoad(Path, out Clips[2], out string error) && error == "";
                    Clips[3] = AudioClip.Load(MissingPath);
                    for (int i = 0; i < 3; ++i) AudioSources.PlayClipAtPoint(Clips[i], default);
                    return;
                }
                int first = 4 + (Step - 2) * 3;
                for (int i = first; i < first + 3; ++i) Clips[i] = AudioClip.Load(new AssetRef { id = (ulong)i });
            }
        }

        private static ClipUpdates? clipUpdates;
        private static World clipWorld;

        [UnmanagedCallersOnly]
        public static int AudioClipUpdates(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (r.Args[0] == "setup")
            {
                clipWorld = NetBootstrap.CreateClientWorld("clip-updates");
                clipUpdates = new ClipUpdates { Path = r.Args[1], MissingPath = r.Args[1] + ".missing" };
                SystemGroups.Add(clipWorld, clipUpdates);
                WorldTime.Of(clipWorld).Frame(16_666_667);
                r.Put("setup", true);
                return;
            }
            var updates = clipUpdates!;
            var clips = updates.Clips;
            if (r.Args[0] == "held")
            {
                updates.Step = 1;
                WorldTime.Of(clipWorld).Frame(16_666_667);
                bool pending = updates.Accepted;
                bool dimensions = true;
                for (int i = 0; i < 4; ++i)
                {
                    pending &= clips[i] is { IsDone: false, IsReady: false } c &&
                               !c.GetData(new float[8], 0) && !c.SetData(new float[8], 0);
                    dimensions &= i < 3
                        ? clips[i] is { samples: 48000, channels: 2, frequency: 48000, length: 1 }
                        : clips[i] is { samples: 0, channels: 0, frequency: 0, length: 0 };
                }
                r.Put("pending", pending);
                r.Put("dimensions", dimensions);
                return;
            }
            if (r.Args[0] == "cold")
            {
                var sim = WorldTime.Of(clipWorld);
                for (int i = 2; i < 5; ++i)
                {
                    updates.Step = i;
                    sim.Frame(16_666_667);
                }
                return;
            }
            bool ready = true;
            for (int i = 0; i < clips.Length; ++i)
            {
                if (i == 3) continue;
                ready &= clips[i] is { IsReady: true, samples: 48000, length: 1, channels: 2 } c &&
                         c.Asset.id != 0 && c.GetData(new float[8], 0);
            }
            r.Put("ready", ready);
            r.Put("failed", clips[3] is { IsDone: true, IsReady: false, LoadFailed: true });
            foreach (var clip in clips) clip?.Release();
            NetWorlds.Destroy(clipWorld);
            clipUpdates = null;
        });

        // a clip is data: making, filling, reading and loading one starts no audio engine
        [UnmanagedCallersOnly]
        public static int AudioClipData(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var clip = AudioClip.Create("svc-data", 480, 1, 48000, false);
            var data = new float[480];
            for (int i = 0; i < data.Length; i++) data[i] = i / 480f;
            var back = new float[480];
            r.Put("created", clip.samples + " " + clip.SetData(data, 0) + " " + clip.GetData(back, 0) + " " + (back[240] == data[240]));
            r.Put("loaded", AudioClip.Load(new AssetRef { id = 0x5EEDu }) == null ? "none" : "clip");
        });

        [UnmanagedCallersOnly]
        public static int AudioClipFileNoEngine(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string infoPath = Path.Combine(Application.PersistentDataPath, "jage_audio_file_test_info.txt");
            string[] lines = File.ReadAllLines(infoPath);
            string subdir = lines[0];
            bool okWav = AudioClip.TryLoad(subdir + "/short.wav", out AudioClip? wav, out string errWav);
            bool okOgg = AudioClip.TryLoad(Path.Combine(Application.PersistentDataPath, subdir, "tone.ogg"), out AudioClip? ogg, out string errOgg);
            float[] buf = new float[64];
            bool got = wav != null && wav.GetData(buf, 0);
            r.Put("wav", $"{okWav} {errWav.Length == 0} {wav?.IsReady} {wav?.Name} {wav?.samples} {wav?.channels} {wav?.frequency} {got}");
            r.Put("ogg", $"{okOgg} {errOgg.Length == 0} {ogg?.IsReady} {ogg?.Name} {ogg?.channels} {ogg?.frequency}");
            wav?.Release();
            ogg?.Release();
        });

        private static bool RenderStream(AudioVoice? voice, double block)
        {
            if (voice == null) return false;
            long deadline = System.Environment.TickCount64 + 30000;
            do
            {
                AudioEngine.Frame(block);
                if (voice.Time > 0) return voice.IsActive;
                System.Threading.Thread.Sleep(1);
            } while (voice.IsActive && System.Environment.TickCount64 < deadline);
            return false;
        }

        [UnmanagedCallersOnly]
        public static int AudioClipFile(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string infoPath = Path.Combine(Application.PersistentDataPath, "jage_audio_file_test_info.txt");
            string[] lines = File.ReadAllLines(infoPath);
            string subdir = lines[0];
            string outsideWav = lines[1];
            string dir = Path.Combine(Application.PersistentDataPath, subdir);

            // Short WAV via relative path (inside PersistentDataPath)
            AudioClip? wav = AudioClip.Load(subdir + "/short.wav", out string wavErr);
            float[] wavWin = new float[256];
            bool wavRead = wav != null && wav.GetData(wavWin, 100);
            float wavPeak = 0;
            foreach (float s in wavWin) wavPeak = MathF.Max(wavPeak, MathF.Abs(s));
            bool wavWrite = wav != null && wav.SetData(wavWin, 0);
            r.Put("wav", $"{wav != null} {wavErr.Length == 0} {wav?.IsReady} {wav?.Name} {wav?.samples} {wavRead} {wavPeak > 0.2f} {wavWrite}");

            // Short Ogg Vorbis via absolute path
            bool oggOk = AudioClip.TryLoad(Path.Combine(dir, "tone.ogg"), out AudioClip? ogg, out string oggErr);
            float[] oggWin = new float[512];
            bool oggRead = ogg != null && ogg.GetData(oggWin, 2000);
            float oggPeak = 0;
            foreach (float s in oggWin) oggPeak = MathF.Max(oggPeak, MathF.Abs(s));
            r.Put("ogg", $"{oggOk} {ogg != null} {oggErr.Length == 0} {ogg?.IsReady} {ogg?.Name} {ogg?.channels} {ogg?.frequency} {oggRead} {oggPeak > 0.2f}");

            // Long WAV (> 10 s default threshold): streamed, windowed GetData works, SetData refused
            bool longOk = AudioClip.TryLoad(Path.Combine(dir, "long.wav"), out AudioClip? longWav, out string longErr);
            float[] longWin = new float[256];
            bool longRead = longWav != null && longWav.GetData(longWin, 40000);
            float longPeak = 0;
            foreach (float s in longWin) longPeak = MathF.Max(longPeak, MathF.Abs(s));
            bool longWrite = longWav != null && longWav.SetData(longWin, 0);
            bool badGet = longWav != null && (longWav.GetData(null!, 0) || longWav.GetData(longWin, -1));
            r.Put("long_wav", $"{longOk} {longErr.Length == 0} {longWav?.IsReady} {longWav?.samples} {longRead} {longPeak > 0.2f} {longWrite} {badGet}");

            // Play short Ogg through AudioSources.PlayOneShot, AudioSources.SetClip+PlayDelayed (runtime Asset id), and long streamed WAV through AudioDirector
            var e = r.World.Create<Transform, AudioSource>();
            AudioSources.PlayOneShot(r.World, e, ogg);
            var srcEntity = r.World.Create<Transform, AudioSource>();
            AudioSources.SetClip(r.World, srcEntity, ogg);
            AudioSources.PlayDelayed(r.World, srcEntity, 0);
            bool hasAsset = ogg != null && ogg.Asset.id != 0 && r.World.Get<AudioSource>(srcEntity).clip.id == ogg.Asset.id;
            var group = new SoundGroup { id = "svc/file-long", spatial = SpatialMode.TwoD, occludable = false, variations = new[] { new SoundGroup.Variation { clip = longWav } } };
            var vLong = AudioDirector.EnsureExists().Play(group);
            r.Put("played", RenderStream(vLong, 0.05) && hasAsset);
            vLong?.Stop();

            // Error cases and quiet vs warning behaviour
            int warnings = 0;
            Action<int, string, string> onLog = (sev, sub, _) => { if (sev == 2 && sub == "audio") warnings++; };
            Log.Emitted += onLog;
            try
            {
                bool eMissing = !AudioClip.TryLoad(Path.Combine(dir, "missing.ogg"), out var c1, out string m1) && c1 == null && m1.Length > 0;
                bool eBadOgg = !AudioClip.TryLoad(Path.Combine(dir, "bad.ogg"), out var c2, out string m2) && c2 == null && m2.Length > 0;
                bool eBadWav = !AudioClip.TryLoad(Path.Combine(dir, "bad.wav"), out var c3, out string m3) && c3 == null && m3.Length > 0;
                bool eFlac = !AudioClip.TryLoad(Path.Combine(dir, "tone.flac"), out var c4, out string m4) && c4 == null && m4.Contains("unsupported");
                bool eEmpty = !AudioClip.TryLoad("", out var c5, out string m5) && c5 == null && m5.Contains("empty");
                bool eNull = !AudioClip.TryLoad(null!, out var c6, out string m6) && c6 == null && m6.Contains("empty");
                bool eOutside = !AudioClip.TryLoad(outsideWav, out var c7, out string m7) && c7 == null && m7.Contains("outside");
                bool eClimb = !AudioClip.TryLoad("../outside.wav", out var c8, out string m8) && c8 == null && m8.Length > 0;
                bool eSymlink = !AudioClip.TryLoad(subdir + "/escape/outside.wav", out var c9, out string m9) && c9 == null && m9.Length > 0;
                int quietWarnings = warnings;
                AudioClip? singleWarn = AudioClip.Load(Path.Combine(dir, "missing.ogg"));
                r.Put("errors", $"{eMissing} {eBadOgg} {eBadWav} {eFlac} {eEmpty} {eNull} {eOutside} {eClimb} {eSymlink} {quietWarnings == 0} {singleWarn == null && warnings == 1}");
            }
            finally
            {
                Log.Emitted -= onLog;
            }
            wav?.Release();
            ogg?.Release();
            longWav?.Release();
        });

        [UnmanagedCallersOnly]
        public static int AudioClipFileStreamedOgg(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string infoPath = Path.Combine(Application.PersistentDataPath, "jage_audio_file_test_info.txt");
            string subdir = File.ReadAllLines(infoPath)[0];
            bool ok = AudioClip.TryLoad(subdir + "/tone.ogg", out AudioClip? ogg, out string err);
            float[] win = new float[512];
            bool read = ogg != null && ogg.GetData(win, 2000);
            float peak = 0;
            foreach (float s in win) peak = MathF.Max(peak, MathF.Abs(s));
            bool writeRefused = ogg != null && !ogg.SetData(win, 0);
            var group = new SoundGroup { id = "svc/file-stream-ogg", spatial = SpatialMode.TwoD, occludable = false, variations = new[] { new SoundGroup.Variation { clip = ogg } } };
            var v = AudioDirector.EnsureExists().Play(group);
            r.Put("stream_ogg", $"{ok} {err.Length == 0} {ogg?.IsReady} {read} {peak > 0.2f} {writeRefused} {RenderStream(v, 0.04)}");
            v?.Stop();
            ogg?.Release();
        });

        [UnmanagedCallersOnly]
        public static int AudioMixReturn(byte* utf8, int length) => Call(utf8, length, r =>
        {
            static double Level()
            {
                using var doc = JsonDocument.Parse(AudioEngine.Stats());
                foreach (var bus in doc.RootElement.GetProperty("buses").EnumerateArray())
                    if (bus.GetProperty("id").GetString() == "room") return bus.GetProperty("snapshot_db").GetDouble();
                return double.NaN;
            }
            var inside = new AudioMixerSnapshot("inside");
            var normal = new AudioMixerSnapshot("");
            inside.TransitionTo(0.5f);
            AudioEngine.Frame(0.25);
            r.Put("half", Level());
            normal.TransitionTo(0.25f);
            AudioEngine.Frame(0.125);
            r.Put("returning", Level());
            AudioEngine.Frame(0.125);
            r.Put("normal", Level());
            inside.TransitionTo(0);
            normal.TransitionTo(0);
            r.Put("instant", Level());
        });

        [UnmanagedCallersOnly]
        public static int AudioBusReference(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var clip = AudioClip.Create("tick", 256, 1, 48000, false);
            var route = new Bus { id = "room" };
            var group = new SoundGroup { id = "ticks", bus = route, variations = new[] { new SoundGroup.Variation { clip = clip } } };
            AudioSettings.SetUserVolume("room", 0.25f);
            r.Put("prepared", group.Prepare());
            r.Put("inherited", AudioBuses.GetVolume(route));
            route.volume = 1;
            group.Prepare();
            r.Put("explicit_one", AudioBuses.GetVolume(route));
            route.volume = 0.5f;
            group.Prepare();
            r.Put("edited", AudioBuses.GetVolume(route));
            r.Put("user", AudioSettings.GetUserVolume("room"));
            clip.Release();
        });

        [UnmanagedCallersOnly]
        public static int AudioDocumentId(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var director = AudioDirector.EnsureExists();
            var voice = director.PlayById("room/bell", default);
            r.Put("found", voice?.IsActive == true && voice.Group == null);
            voice?.Stop();
            r.Put("missing", director.PlayById("unknown/bell", default) == null && director.PlayById("unknown/bell", default) == null);
            var asset = new AssetRef { id = 0xA1 };
            var streamed = AudioClip.Load(asset);
            var resident = AudioClip.Load(asset, keepInMemory: true);
            r.Put("copies", streamed?.IsReady == true && !streamed.KeepInMemory && resident?.KeepInMemory == true);
            streamed?.Release();
            resident?.Release();
        });

        [UnmanagedCallersOnly]
        public static int AudioPlayCost(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var director = AudioDirector.EnsureExists();
            var clip = AudioClip.Create("note", 4800, 1, 48000, false);
            var pick = new SoundGroup.Variation { clip = clip };
            var curve = new ParameterCurve("intensity", new Vec2(0, 1), new Vec2(1, 1));
            var group = new SoundGroup { id = "notes", bus = new Bus { id = "instrument", volume = 0.75f },
                variations = new[] { pick }, volumeCurve = curve, spatial = SpatialMode.TwoD };
            for (int i = 0; i < 8; ++i) { director.Play(group)?.Stop(); director.PlayOnce(group, default); }
            var before = ThreadAllocations.StartEmpty();
            var voice = director.Play(group);
            long bytes = before.Bytes;
            before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 12; ++i) director.PlayOnce(group, default);
            long once = before.Bytes;
            r.Put("bytes", bytes);
            r.Put("once", once);
            r.Put("played", voice != null && !voice.IsActive && director.ActiveVoiceCount(group) == group.voiceLimit);
            pick.pitchRange = new Vec2(1.25f, 1.25f);
            r.Put("pitch", director.Play(group)?.Pitch == 1.25f);
            curve.points[0] = new Vec2(0, 0.25f);
            group.Prepare();
            director.StopAll();
            clip.Release();
        });

        [UnmanagedCallersOnly]
        public static int AudioWindow(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var clip = AudioClip.Create("window", 4800, 1, 48000, false);
            var menu = new Bus { id = "menu", bypassWindow = true };
            SoundGroup Make(string id, float db, Bus? bus = null) => new SoundGroup {
                id = id, loudnessDb = db, loop = true, bus = bus, spatial = SpatialMode.TwoD,
                variations = new[] { new SoundGroup.Variation { clip = clip } } };
            var director = AudioDirector.EnsureExists();
            r.Put("enabled", AudioSettings.SetLoudnessWindow(true, 20, 0, 0.5f));
            var quiet = director.Play(Make("quiet", 30));
            var prompt = director.Play(Make("prompt", 10, menu));
            var blast = director.Play(Make("blast", 60));
            AudioEngine.Frame(0.01);
            r.Put("mix", quiet?.Virtualized == true && prompt?.Virtualized == false && blast?.Virtualized == false);
            using var stats = JsonDocument.Parse(AudioEngine.Stats());
            r.Put("hidden", stats.RootElement.GetProperty("loudness_window").GetProperty("hidden").GetInt32());
            r.Put("disabled", AudioSettings.SetLoudnessWindow(false));
            director.StopAll();
        });

        [UnmanagedCallersOnly]
        public static int Audio(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var master = new Bus { id = "master", Name = "Master bus" };
            var ui = new Bus { id = "svc-interface", parent = master };
            var clip = AudioClip.Create("svc-click", 4800, 1, 48000, false);
            var data = new float[4800];
            for (int i = 0; i < data.Length; i++) data[i] = MathF.Sin(i * 0.05f) * 0.2f;
            clip.SetData(data, 0);
            var group = new SoundGroup { id = "svc/ui", bus = ui, spatial = SpatialMode.TwoD, voiceLimit = 2, occludable = false, variations = new[] { new SoundGroup.Variation { clip = clip } } };
            AudioSettings.SetUserVolume("svc-interface", 0.5f);
            var voice = AudioDirector.EnsureExists().Play(group);
            AudioEngine.Frame(0.02);
            r.Put("active", voice != null && voice.IsActive);
            r.Put("gain", voice?.CurrentGain ?? -1);
            r.Put("samples", clip.samples);
            r.Put("user", AudioSettings.GetUserVolume("svc-interface"));
            var e = r.World.Create<Transform, AudioSource>();
            AudioSources.Play(r.World, e);
            r.Put("entity", e.Id.ToString("x16", CultureInfo.InvariantCulture));
            // a source a helper adds starts by the helper's call alone, never by its wake
            var carrier = r.World.Create<Transform>();
            AudioSources.SetClip(r.World, carrier, clip);
            r.Put("helper_wakes", r.World.Get<AudioSource>(carrier).play_on_awake);
            // a source's own chain: two effects with their defaults, values changed by reference
            AudioSources.AddEffect(r.World, carrier, SourceEffectType.Echo).time_ms = 250;
            AudioSources.AddEffect(r.World, carrier, SourceEffectType.LowPass);
            AudioSources.Effects(r.World, carrier)[1].cutoff_hz = 1200;
            r.Put("chained", carrier.Id.ToString("x16", CultureInfo.InvariantCulture));
            // a game parameter: defined, clamped into its range, reached by the mixer; a group's curves over it; the weather's ranges
            r.Put("param_define", AudioParameters.Define("svc.speed", 0, 10, 2));
            r.Put("param_default", AudioParameters.Get("svc.speed"));
            r.Put("param_set", AudioParameters.Set("svc.speed", 25));
            r.Put("param_unknown", AudioParameters.Set("svc.none", 1) || AudioParameters.Exists("svc.none"));
            var engine = new SoundGroup { id = "svc/engine", spatial = SpatialMode.TwoD, loop = true, occludable = false, variations = new[] { new SoundGroup.Variation { clip = clip } },
                volumeCurve = new ParameterCurve("svc.speed", new Vec2(0, 0), new Vec2(10, 0.25f)), pitchCurve = new ParameterCurve("svc.speed", new Vec2(0, 1), new Vec2(10, 2)) };
            var revving = AudioDirector.EnsureExists().Play(engine);
            AudioEngine.Frame(0.02);
            r.Put("param_value", AudioParameters.Get("svc.speed"));
            r.Put("param_mixer", AudioParameters.Mixer("svc.speed"));
            var range = AudioParameters.Range("svc.speed");
            r.Put("param_range", $"{range.x} {range.y} {AudioParameters.Default("svc.speed")}");
            var rain = AudioParameters.Range(AudioParameters.WeatherRain);
            r.Put("rain_range", $"{rain.x} {rain.y} {AudioParameters.Exists(AudioParameters.SeaSurface)}");
            r.Put("curve_gain", revving?.CurrentGain ?? -1);
            r.Put("curve_eval", engine.volumeCurve.Evaluate(5));
            bool listed = false;
            using (var list = JsonDocument.Parse(AudioParameters.List()))
                foreach (var p in list.RootElement.EnumerateArray()) listed |= p.GetProperty("name").GetString() == "svc.speed";
            r.Put("param_list", listed);
            // a 5.1 clip keeps its channels, other counts become stereo; the head's pose set, ended and set again
            r.Put("clip_channels", $"{AudioClip.Create("svc-bed", 480, 6, 48000, false).channels} {AudioClip.Create("svc-quad", 480, 4, 48000, false).channels}");
            AudioSettings.SetHeadPose(new Quat(0, 0.6f, 0, 0.8f));
            bool tracked = AudioSettings.HeadTracked;
            AudioSettings.ClearHeadPose();
            r.Put("head", $"{tracked} {AudioSettings.HeadTracked}");
            AudioSettings.SetHeadPose(new Quat(0, 0, 0, 1), new Vec3(0, 0.25f, 0), inListener: true);
            r.Put("output", $"{AudioSettings.outputChannels} {AudioSettings.ObjectPlaces} {AudioSettings.ObjectVoices}");
            // a track with bars, a marker and a stem over a parameter; a transition waits and ends, one to a track with a wrong tempo list is refused
            var pad = AudioClip.Create("svc-pad", 96000, 1, 48000, false);
            var theme = new MusicTrack
            {
                id = "svc/theme", offset = 0.25, tempo = new[] { new MusicTrack.TempoChange(1, 120) }, markers = new[] { new MusicTrack.Marker("drop", 1, 2.5) },
                stems = new[] { new MusicTrack.Stem { clip = pad, stemId = "pad", volumeCurve = new ParameterCurve("svc.speed", new Vec2(0, 0), new Vec2(10, 0.5f)) } },
            };
            var music = MusicPlayer.EnsureExists();
            music.PlayTrack(theme, 0);
            string waits = $"{music.TransitionTo(null, MusicSync.Marker, marker: "drop")} {music.TransitionWaiting} {music.CurrentTrack == theme} {music.PlayStinger(pad, MusicSync.Bar)}";
            music.CancelTransition();
            var wrong = new MusicTrack { id = "svc/wrong", tempo = new[] { new MusicTrack.TempoChange(2, 120) }, stems = theme.stems };
            r.Put("music", $"{waits} {music.TransitionWaiting} {music.StemGain("pad").ToString(System.Globalization.CultureInfo.InvariantCulture)} {music.TransitionTo(wrong)} {music.TransitionWaiting}");
            music.StopImmediate();
        });

        private static AudioClip? s_madeClip;
        private static Entity s_madeEntity;

        // a clip made in code, set on a source and played: its runtime asset id is the source's clip
        [UnmanagedCallersOnly]
        public static int AudioClipMade(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var made = AudioClip.Create("svc-made", 4800, 1, 48000, false);
            var data = new float[4800];
            for (int i = 0; i < data.Length; i++) data[i] = MathF.Sin(i * 0.05f) * 0.2f;
            made.SetData(data, 0);
            var e = r.World.Create<Transform, AudioSource>();
            AudioSources.SetClip(r.World, e, made);
            AudioSources.Play(r.World, e);
            s_madeClip = made;
            s_madeEntity = e;
            r.Put("asset", made.Asset.id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("entity", e.Id.ToString("x16", CultureInfo.InvariantCulture));
        });

        // the made clip released, then its source played again
        [UnmanagedCallersOnly]
        public static int AudioClipMadeReleased(byte* utf8, int length) => Call(utf8, length, r =>
        {
            s_madeClip?.Release();
            r.Put("asset", s_madeClip?.Asset.id ?? 0);
            AudioSources.Stop(r.World, s_madeEntity);
            AudioSources.Play(r.World, s_madeEntity);
        });

        private static AudioVoice? s_generator;

        [UnmanagedCallersOnly]
        public static int GeneratedAudio(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (r.Args.Length != 0)
            {
                r.Put("gaps", s_generator?.StreamUnderruns ?? ulong.MaxValue);
                s_generator?.Stop();
                r.Put("stopped", s_generator is { IsActive: false });
                s_generator = null;
                return;
            }
            var bus = new Bus { id = "svc-generator", parent = new Bus { id = "master" }, volume = 0.5f };
            r.Put("defined", AudioBuses.Define(bus));
            int caller = System.Environment.CurrentManagedThreadId;
            s_generator = AudioEngine.PlayStream((samples, first, rate) =>
            {
                if (rate != 48000 || samples.Length != 512 || System.Environment.CurrentManagedThreadId == caller) return;
                for (int i = 0; i < samples.Length / 2; ++i)
                {
                    samples[i * 2] = 0.25f * (float)Math.Sin(2 * Math.PI * 375 * (first + (ulong)i) / rate);
                    samples[i * 2 + 1] = -0.125f;
                }
            }, 2, bus.id);
            r.Put("started", s_generator is { IsActive: true });
        });

        // a generator that throws ends its voice; the game's unload stops one whose callback has not returned
        [UnmanagedCallersOnly]
        public static int GeneratorEnds(byte* utf8, int length) => Call(utf8, length, r =>
        {
            static bool Within(Func<bool> done) => System.Threading.SpinWait.SpinUntil(done, 10000);
            int thrown = 0, running = 0;
            // null when the callback threw before the call returned
            var throwing = AudioEngine.PlayStream((samples, first, rate) =>
            {
                System.Threading.Interlocked.Increment(ref thrown);
                throw new InvalidOperationException("svc-generator-throws");
            }, 1);
            r.Put("throwing_ended", Within(() => System.Threading.Volatile.Read(ref thrown) > 0) && (throwing == null || Within(() => !throwing.IsActive)));
            var entered = new System.Threading.ManualResetEventSlim();
            var leave = new System.Threading.ManualResetEventSlim();
            var held = AudioEngine.PlayStream((samples, first, rate) =>
            {
                System.Threading.Interlocked.Increment(ref running);
                entered.Set();
                leave.Wait(10000);
            }, 1);
            r.Put("held_entered", held is { IsActive: true } && entered.Wait(10000));
            // no owner: what the last game's unload drops
            typeof(AudioEngine).Assembly.GetType("Jage.Audio.AudioStreams")!.GetMethod("DropGameHandlers", BindingFlags.Static | BindingFlags.NonPublic)!.Invoke(null, new object?[] { null });
            r.Put("held_stopped", held is { IsActive: false } && !leave.IsSet);
            leave.Set();
            System.Threading.Thread.Sleep(50);
            r.Put("calls", FormattableString.Invariant($"{thrown} {running}"));
        });

        // a bus defined ahead of its first voice: muted by the player's volume, then a voice on it
        [UnmanagedCallersOnly]
        public static int AudioBusDefine(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var master = new Bus { id = "master" };
            var music = new Bus { id = "svc-music", parent = master, volume = 0.8f };
            AudioSettings.SetUserVolume("svc-music", 0.25f);
            r.Put("defined", AudioBuses.Define(music));
            r.Put("exists", AudioBuses.Exists("svc-music"));
            var clip = AudioClip.Create("svc-loud", 4800, 1, 48000, false);
            var data = new float[4800];
            for (int i = 0; i < data.Length; i++) data[i] = MathF.Sin(i * 0.05f) * 0.5f;
            clip.SetData(data, 0);
            var group = new SoundGroup { id = "svc/music", bus = music, spatial = SpatialMode.TwoD, occludable = false, variations = new[] { new SoundGroup.Variation { clip = clip } } };
            var voice = AudioDirector.EnsureExists().Play(group);
            r.Put("voice", voice != null);
        });

        [UnmanagedCallersOnly]
        public static int VoiceListener(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("no_inputs", VoiceChat.Devices().Length == 0);
            var server = NetWorlds.CreateServer("voice server");
            var client = NetWorlds.CreateClient("voice listener");
            r.Put("relay", NetWorlds.VoiceRelay(server, true) && !NetWorlds.VoiceRelay(client, true) &&
                !NetWorlds.VoiceRoute(server, 1, 2, false) && !NetWorlds.VoiceRoute(client, 1, 2, false));
            var speaker = client.Create<Transform, VoiceSpeaker>();
            client.Get<VoiceSpeaker>(speaker).player = 7;
            VoiceChat.Configure(false, 0.02f, true);
            r.Put("listen", VoiceChat.Start(client, false) == MicrophoneState.Off &&
                VoiceChat.Frame(client, 0.02, false) == MicrophoneState.Off &&
                !VoiceChat.Speaking(client, 7) && VoiceChat.Bytes(client) == 0 &&
                VoiceChat.Concealed(client, 7) == 0 && AudioEngine.Stats().Contains("\"player\":"));
            VoiceChat.Stop(client);
            VoiceChat.Configure(false, 0.02f, false);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        [UnmanagedCallersOnly]
        public static int AudioSurface(byte* utf8, int length) => Call(utf8, length, r =>
        {
            AudioEngine.Reset();
            var clip = AudioClip.Create("svc-contact", 4800, 1, 48000, false);
            SoundGroup Step(string name) => new SoundGroup { id = name, spatial = SpatialMode.TwoD, occludable = false,
                variations = new[] { new SoundGroup.Variation { clip = clip } } };
            var bank = new SoundGroup?[] { null, Step("svc/dry"), Step("svc/damp"), Step("svc/wet") };
            var profile = new SurfaceProfile(new SurfaceCue(1), new SurfaceCue(2), new SurfaceCue(3, 0.8f));
            Span<SurfaceCue> mix = stackalloc SurfaceCue[SurfaceAudio.MaxVoices];
            r.Put("missing", SurfaceAudio.MixTerrain(0, 0, new[] { profile }, 0, mix) == 0);
            r.Put("short", SurfaceAudio.MixMaterial(profile, 0, mix[..1]) == 0);
            int n = SurfaceAudio.MixMaterial(profile, 0.75f, mix);
            r.Put("blend", n == 2 && mix[0].Id == 2 && mix[1].Id == 3 && Math.Abs(mix[1].Gain - 0.8f * mix[0].Gain) < 1e-6f);
            var director = AudioDirector.EnsureExists();
            r.Put("played", director.PlaySurface(mix[..n], bank, default) == 2);
            n = SurfaceAudio.MixMaterial(profile, 0.5f, mix);
            r.Put("one", n == 1 && director.PlaySurface(mix[..n], bank, default) == 1);
        });

        // A fixed roll source for two plays, then cleared: plays 2 to 4 come from the group's stream.
        [UnmanagedCallersOnly]
        public static int AudioRollCleared(byte* utf8, int length) => Call(utf8, length, r =>
        {
            AudioEngine.Reset();
            var clip = AudioClip.Create("svc-step", 4800, 1, 48000, false);
            var variations = new SoundGroup.Variation[4];
            for (int i = 0; i < 4; i++) variations[i] = new SoundGroup.Variation { clip = clip, pitchRange = new Vec2(0.5f, 1.5f), volumeRange = new Vec2(0.25f, 1) };
            var group = new SoundGroup { id = "footstep", spatial = SpatialMode.TwoD, variations = variations };
            var director = AudioDirector.EnsureExists();
            director.SetRollSource(() => 0.5f);
            for (int i = 0; i < 2; i++) director.Play(group)?.Stop();
            director.SetRollSource(null);
            var pitches = new string[3];
            for (int i = 0; i < 3; i++)
            {
                var v = director.Play(group);
                pitches[i] = (v?.Pitch ?? -1).ToString("R", CultureInfo.InvariantCulture);
                v?.Stop();
            }
            r.Put("pitches", string.Join(" ", pitches));
        });

        // a particle emitter's modules written through the surface, then four particles emitted at a point
        [UnmanagedCallersOnly]
        public static int Particles(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var e = r.World.Create<Transform, ParticleEmitter>();
            var main = Jage.Particles.Particles.Main(r.World, e);
            main.Loop = false;
            main.StartSize = 0.5f;
            var emission = Jage.Particles.Particles.Emission(r.World, e);
            emission.RateOverTime = 10;
            main.MaxParticles = 4;
            r.Put("accepted", Jage.Particles.Particles.Emit(r.World, e, new EmitParams { PositionValue = new Vec3(1, 2, 3), SizeValue = 2 }, 6));
            r.Put("full", Jage.Particles.Particles.Emit(r.World, e, 1));
            main.MaxParticles = 16;
            r.Put("entity", e.Id.ToString("x16", CultureInfo.InvariantCulture));
            r.Put("count", Jage.Particles.Particles.Count(r.World, e));
            // a seed above 2^24 comes back whole; particles a script adds take the next ids, in order
            Jage.Particles.Particles.SetRandomSeed(r.World, e, 0xFEDCBA98u);
            r.Put("seed", Jage.Particles.Particles.RandomSeed(r.World, e).ToString(CultureInfo.InvariantCulture));
            var buffer = new Particle[8];
            int n = Jage.Particles.Particles.GetParticles(r.World, e, buffer);
            buffer[n] = new Particle { size = 1, lifetime = 1, remaining = 1 };
            buffer[n + 1] = new Particle { size = 1, lifetime = 1, remaining = 1 };
            (buffer[0], buffer[n + 1]) = (buffer[n + 1], buffer[0]);
            Jage.Particles.Particles.SetParticles(r.World, e, buffer, n + 2);
            int m = Jage.Particles.Particles.GetParticles(r.World, e, buffer);
            var ids = new StringBuilder();
            for (int i = 0; i < m; ++i) ids.Append(i == 0 ? "" : " ").Append(buffer[i].id.ToString(CultureInfo.InvariantCulture));
            r.Put("ids", ids.ToString());
            // the collision decal module and the world's run-time switch
            var decals = Jage.Particles.Particles.CollisionDecals(r.World, e);
            decals.Enabled = true;
            decals.Look = ParticleDecalLook.Wet;
            decals.Size = 0.5f;
            decals.Lifetime = 3;
            Jage.Particles.Particles.SetCollisionDecals(r.World, false);
            r.Put("decals_off", Jage.Particles.Particles.CollisionDecalCount(r.World));
            Jage.Particles.Particles.SetCollisionDecals(r.World, true);
            r.Put("stop", Jage.Particles.Particles.IsFinished(r.World, e) + " " + Jage.Particles.Particles.StopTicksRemaining(r.World, e).ToString(CultureInfo.InvariantCulture) + " " +
                          Jage.Particles.Particles.StopSecondsRemaining(r.World, e).ToString(CultureInfo.InvariantCulture));
            // particles without a shape leave along -z: up, once +y is turned onto a wall that faces +z
            var hit = r.World.Create<Transform, ParticleEmitter>();
            var thrown = Jage.Particles.Particles.Main(r.World, hit);
            thrown.Loop = thrown.PlayOnAwake = false;
            thrown.SimulationSpace = ParticleSpace.World;
            thrown.StartSpeed = 2;
            var cone = Jage.Particles.Particles.Shape(r.World, hit);
            cone.Enabled = false;
            Jage.Particles.Particles.Emission(r.World, hit).SetBursts(new[] { new Burst(0, 2) });
            Jage.Particles.Particles.BurstAt(r.World, hit, new Vec3(1, 2, 3), new Vec3(0, 0, 1), 1.5f);
            var grains = new Particle[4];
            int made = Jage.Particles.Particles.GetParticles(r.World, hit, grains);
            r.Put("burst_at", made + " " + Vec3.Distance(grains[0].position, new Vec3(1, 2, 3)).ToString("F3", CultureInfo.InvariantCulture) + " " + Vec3.Distance(grains[0].velocity, new Vec3(0, 3, 0)).ToString("F3", CultureInfo.InvariantCulture));
            // with the engine, SetParticles into an emitter that lacks its particle components writes nothing at frame time
            var bare = r.World.Create<Transform, ParticleEmitter>();
            r.World.Remove<ParticleData>(bare);
            Jage.Particles.Particles.SetParticles(r.World, bare, buffer, 1);
            r.Put("bare", r.World.Has<ParticleData>(bare) ? "added" : "skipped");
        });

        [UnmanagedCallersOnly]
        public static int InputHistoryEnumerate(byte* utf8, int length) => Call(utf8, length, r =>
        {
            foreach (var world in new[] { NetWorlds.CreateServer("history server"), NetWorlds.CreateClient("history client") })
            {
                var history = new InputHistory<Transform>(world, world.Create<Transform>());
                history.AddCommand(new NetTick { value = 10 }, Transform.At(new Vec3(10, 0, 0)));
                history.AddCommand(new NetTick { value = 8 }, Transform.At(new Vec3(8, 0, 0)));
                history.AddCommand(new NetTick { value = 9 }, Transform.At(new Vec3(9, 0, 0)));
                history.AddCommand(new NetTick { value = 9 }, Transform.At(new Vec3(90, 0, 0)));
                var seen = new StringBuilder();
                foreach (var entry in history) seen.Append(entry.Tick.value).Append(':').Append(entry.Input.position.x).Append(' ');
                r.Put(NetWorlds.NameOf(world), seen.ToString());
                int count = 0;
                foreach (var entry in (System.Collections.Generic.IEnumerable<InputCommand<Transform>>)history) count += (int)entry.Tick.value;
                r.Put(NetWorlds.NameOf(world) + ".interface", count);
                history.Clear();
                history.AddCommand(new NetTick { value = 1 }, Transform.Identity);
                history.AddCommand(new NetTick { value = uint.MaxValue }, Transform.Identity);
                history.AddCommand(new NetTick { value = uint.MaxValue - 1 }, Transform.Identity);
                seen.Clear();
                foreach (var entry in history) seen.Append(entry.Tick.value).Append(' ');
                r.Put(NetWorlds.NameOf(world) + ".wrap", seen.ToString());
                NetWorlds.Destroy(world);
            }
        });

        [UnmanagedCallersOnly]
        public static int InputHistoryClear(byte* utf8, int length) => Call(utf8, length, r =>
        {
            foreach (var world in new[] { NetWorlds.CreateServer("clear server"), NetWorlds.CreateClient("clear client") })
            {
                var history = new InputHistory<Transform>(world, world.Create<Transform>());
                var other = new InputHistory<Transform>(world, world.Create<Transform>());
                history.Clear();
                history.AddCommand(new NetTick { value = 4 }, Transform.Identity);
                other.AddCommand(new NetTick { value = 5 }, Transform.Identity);
                var copy = history;
                history.Clear();
                int count = 0;
                foreach (var entry in copy) ++count;
                r.Put(NetWorlds.NameOf(world), $"{copy.Length} {count} {copy.GetDataAtTick(new NetTick { value = 4 }, out _)} {other.Length}");
                history.AddCommand(new NetTick { value = 6 }, Transform.At(new Vec3(6, 0, 0)));
                r.Put(NetWorlds.NameOf(world) + ".reused", $"{history.Length} {history[0].Tick.value} {history[0].Input.position.x}");
                NetWorlds.Destroy(world);
            }
        });

        [UnmanagedCallersOnly]
        public static int WhiteSpacePre(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var document = new Document(800, 400);
            var label = new Label("a   b\nc   d");
            document.Root.Add(label);
            label.Style.AlignSelf = Align.FlexStart;
            label.Style.WhiteSpace = WhiteSpace.Normal;
            document.Update();
            var normal = label.MeasureText("a   b");
            var normalBox = label.Layout;
            label.Style.WhiteSpace = WhiteSpace.Pre;
            document.Update();
            var preBox = label.Layout;
            r.Put("layout", $"{preBox.width > normalBox.width + 2} {preBox.height == normalBox.height} {normalBox.height > 0}");
            r.Put("layout_px", $"{normalBox.width} {preBox.width} {normalBox.height} {preBox.height}");
            var one = label.MeasureText("a   b");
            var two = label.MeasureText("a   b\nc   d");
            var collapsed = label.MeasureText("a b");
            r.Put("preserved", $"{label.Style.WhiteSpace == WhiteSpace.Pre} {one.x > normal.x} {one.x > collapsed.x} {two.y > one.y}");
            label.Style.WhiteSpace = WhiteSpace.NoWrap;
            r.Put("nowrap", label.Style.WhiteSpace == WhiteSpace.NoWrap);
            label.Style.WhiteSpace = WhiteSpace.Normal;
            r.Put("normal", label.Style.WhiteSpace == WhiteSpace.Normal);
            document.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int MaterialById(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var asset = global::Jage.Assets.FindPath("mats/Lookup.material.json");
            var material = Material.Of(asset.id)!;
            r.Put("lookup", $"{asset.id != 0} {material.AssetId.id == asset.id} {ReferenceEquals(material, Material.FromAsset(asset))} {Material.Of(0) == null}");
            r.Put("value", material.GetFloat("_Smoothness"));
            var copy = new Material(material);
            r.Put("copy", copy.GetFloat("_Smoothness"));
            copy.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int SkyboxMaterialCopy(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var asset = global::Jage.Assets.FindPath("Default-Skybox.skybox.json");
            var envSky = Environments.Skybox(r.World);
            var byId = Material.Of(asset.id);
            r.Put("loaded", $"{asset.id != 0} {envSky != null} {ReferenceEquals(envSky, byId)}");
            if (envSky == null) return;
            var copy = new Material(envSky) { Name = "Script sky" };
            r.Put("shader", copy.Shader?.Name ?? "");
            r.Put("props", $"{copy.HasProperty("tint")} {copy.HasProperty("exposure")} {copy.HasProperty("rayleigh")} {copy.HasProperty("_SkyTint")} {copy.HasProperty("_Exposure")} {copy.HasProperty("_AtmosphereThickness")}");
            copy.SetFloat("_AtmosphereThickness", 1.8f);
            copy.SetFloat("rayleigh", 1.8f);
            copy.SetColor("tint", new Color(2.5f, 0.15f, 0.08f, 1.0f));
            copy.SetFloat("exposure", 1.5f);
            var origTint = envSky.GetColor("tint");
            r.Put("orig", $"{origTint.r:F2} {origTint.g:F2} {origTint.b:F2} {envSky.GetFloat("exposure"):F2}");
            Environments.SetSkybox(r.World, copy);
            r.Put("assigned", Environments.Of(r.World).Skybox?.Id == copy.Id);
            var lit = new Material("Lit") { Name = "NotASky" };
            Environments.SetSkybox(r.World, lit);
            r.Put("kept_sky", Environments.Of(r.World).Skybox?.Id == copy.Id);
            lit.Destroy();
        });

        // a server and a client world over the process loopback: a ghost spawned on the server arrives on the client in game
        [UnmanagedCallersOnly]
        public static int Net(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetWorlds.CreateServer("services server");
            var client = NetWorlds.CreateClient("services client");
            foreach (var w in new[] { server, client })
                r.Put("prefab." + NetWorlds.NameOf(w), NetGhosts.RegisterPrefab(w, w.Create<Transform>(),
                    new NetGhostConfig { Name = "services.box", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated }));
            r.Put("roles", $"{server.IsServer()} {client.IsClient()} {client.IsServer()}");
            r.Put("listen", NetWorlds.Listen(server, "loopback"));
            r.Put("connect", NetWorlds.Connect(client, "loopback"));
            var ghost = NetGhosts.Spawn(server, "services.box");
            server.Set(ghost, new Transform { position = new Vec3(3, 4, 5), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            long now = 0;
            bool asked = false;
            for (int i = 0; i < 150; ++i)
            {
                now += 1_000_000_000L / 30;
                NetWorlds.Update(now);
                // the game puts the client's connection in game
                if (asked) continue;
                using var connections = client.Query<NetConnection>();
                using var found = connections.CollectEntities(Jage.Collections.Allocator.Temp);
                if (found.Length == 0) continue;
                client.Add<NetInGame>(found[0]);
                asked = true;
            }
            using var ghosts = client.Query().With<NetGhost>().Without<NetGhostPrefab>().Build();
            using var arrived = ghosts.CollectEntities(Jage.Collections.Allocator.Temp);
            r.Put("ghosts", arrived.Length);
            if (arrived.Length == 1)
            {
                var p = client.Read<Transform>(arrived[0]).position;
                r.Put("position", $"{p.x} {p.y} {p.z}");
            }
            using var serverConnections = server.Query<NetConnection>();
            using var conns = serverConnections.CollectEntities(Jage.Collections.Allocator.Temp);
            r.Put("connections", conns.Length);
            if (conns.Length == 1)
            {
                var driver = server.GetSingleton<NetDriver>();
                r.Put("remote", driver.GetRemoteEndPoint(server.Read<NetConnection>(conns[0])).IsValid);
                r.Put("in_game", server.Has<NetInGame>(conns[0]));
            }
            r.Put("stats", NetWorlds.Stats(client).Length > 0);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
            r.Put("worlds", NetWorlds.All.Count);
        });

        [UnmanagedCallersOnly]
        public static int DisconnectCode(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetBootstrap.CreateServerWorld("disconnect server");
            var client = NetBootstrap.CreateClientWorld("disconnect client");
            r.Put("listen", NetWorlds.Listen(server, "loopback"));
            r.Put("join", Jage.Sessions.Join(client, "loopback"));
            long now = 0;
            for (int i = 0; i < 120; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            using var connections = server.Query<NetConnection>();
            using var remote = client.Query<NetConnection>();
            Entity connection = remote.Single();
            Jage.Sessions.Disconnect(server, connections.Single(), 0xf123);
            int eventCode = -1;
            for (int i = 0; i < 60 && client.Read<NetConnection>(connection).state != NetLinkState.Disconnected; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                foreach (var e in NetWorlds.ConnectionEvents(client)) if (e.State == NetLinkState.Disconnected) eventCode = e.GameCode;
            }
            r.Put("closed", client.Read<NetConnection>(connection).state == NetLinkState.Disconnected);
            r.Put("event_code", eventCode);
            r.Put("code", client.Read<NetConnection>(connection).game_code);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        // a typed event the server sent before a close no step listed reaches the game after the Join, marked as the earlier connection's
        [UnmanagedCallersOnly]
        public static int NetEarlierEvent(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetBootstrap.CreateServerWorld("earlier server");
            var client = NetBootstrap.CreateClientWorld("earlier client");
            long now = 1_000_000_000L / 30;
            NetWorlds.Update(now);
            r.Put("listen", NetWorlds.Listen(server, "loopback"));
            r.Put("join", Jage.Sessions.Join(client, "loopback"));
            for (int i = 0; i < 120; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            using var connections = server.Query<NetConnection>();
            using var remote = client.Query<NetConnection>();
            Entity connection = remote.Single();
            using var peers = connections.CollectEntities(Jage.Collections.Allocator.Temp);
            Entity peer = default;
            bool found = false;
            string states = "";
            foreach (var e in peers)
            {
                states += server.Read<NetConnection>(e).state + " ";
                if (server.Read<NetConnection>(e).state == NetLinkState.Connected) { peer = e; found = true; }
            }
            r.Put("peers", states + "| client " + client.Read<NetConnection>(connection).state + " " + client.Read<NetConnection>(connection).reason);
            if (!found)
            {
                r.Put("closed", false); r.Put("rejoin", false); r.Put("seen", ""); r.Put("sent", false);
                NetWorlds.Destroy(client);
                NetWorlds.Destroy(server);
                return;
            }
            // a paused client reads the close in an update without a step and keeps the event for the next step
            var sim = NetWorlds.SimulationOf(client);
            sim.TimeScale = 0;
            r.Put("sent", NetEvents.Send(server, new CsgNetOperation { ghost = -2, sequence = 7 }, peer));
            for (int i = 0; i < 4; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            Jage.Sessions.Disconnect(server, peer, 0xf125);
            for (int i = 0; i < 30; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            r.Put("closed", client.Read<NetConnection>(connection).state == NetLinkState.Disconnected);
            sim.TimeScale = 1;
            r.Put("rejoin", Jage.Sessions.Join(client, "loopback"));
            string seen = "";
            // every update's list read, the one that lists the event and those after it
            for (int i = 0; i < 60; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                int n = NetEvents.ReceivedCount(client);
                for (int k = 0; k < n; ++k)
                    if (NetEvents.Received<CsgNetOperation>(client, k, out var op, out _, out bool earlier) && op.ghost == -2) seen += (earlier ? "E" : "N") + op.sequence;
            }
            r.Put("seen", seen);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        // events read outside the steps (the game's frame): every step's events once, with frames shorter and longer than a step
        [UnmanagedCallersOnly]
        public static int NetEventsOnce(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetWorlds.CreateServer("events server");
            var client = NetWorlds.CreateClient("events client");
            NetWorlds.Listen(server, "loopback");
            NetWorlds.Connect(client, "loopback");
            long now = 0;
            // a broadcast reaches the connections the server welcomed: wait for the client's
            bool connected = false;
            for (int i = 0; i < 600 && !connected; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                using var mine = client.Query<NetConnection>();
                using var found = mine.CollectEntities(Jage.Collections.Allocator.Temp);
                connected = found.Length == 1 && client.Read<NetConnection>(found[0]).state == NetLinkState.Connected;
            }
            for (int i = 0; i < 30; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            r.Put("connected", connected);
            var seen = new int[241];
            int reads = 0, refused = 0;
            for (int f = 0; f < 480; ++f)
            {
                if ((f < 120 || (f >= 240 && f < 360)) && !NetEvents.Send(server, new CsgNetOperation { ghost = -1, sequence = (uint)(f < 120 ? f + 1 : f - 119) })) ++refused;
                NetWorlds.Update(now += (f / 20) % 2 == 0 ? 1_000_000_000L / 90 : 1_000_000_000L / 10);
                // from frame 240 on the game reads every third frame only: what two updates brought waits for its read
                if (f >= 240 && f % 3 != 0) continue;
                int n = NetEvents.ReceivedCount(client);
                for (int i = 0; i < n; ++i)
                    if (NetEvents.Received<CsgNetOperation>(client, i, out var op, out _) && op.ghost == -1 && op.sequence >= 1 && op.sequence <= 240)
                    {
                        ++seen[op.sequence];
                        ++reads;
                    }
            }
            int once = 0;
            for (int i = 1; i <= 240; ++i) once += seen[i] == 1 ? 1 : 0;
            r.Put("once", once);
            r.Put("reads", reads);
            r.Put("refused", refused);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        // the surface game netcode needs: process worlds, the IPv4 loopback, connection events and reasons, the game version, input history, numbers
        [UnmanagedCallersOnly]
        public static int NetSurface(byte* utf8, int length) => Call(utf8, length, r =>
        {
            NetWorlds.GameVersion = 3;
            var server = NetWorlds.CreateServer("surface server");
            var client = NetWorlds.CreateClient("surface client");
            NetWorlds.GameVersion = 4;
            var other = NetWorlds.CreateClient("surface other");
            NetWorlds.GameVersion = 0;
            r.Put("worlds", $"{NetWorlds.NameOf(NetWorlds.Server)}|{NetWorlds.NameOf(NetWorlds.Client)}|{NetWorlds.Clients.Count}");
            r.Put("game", server.GetSingleton<NetProtocolVersion>().game);
            foreach (var w in new[] { server, client, other })
                NetGhosts.RegisterPrefab(w, w.Create<Transform>(), new NetGhostConfig { Name = "surface.box", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated });
            long now = 0;
            ushort port = server.GetSingleton<NetDriver>().Listen(NetEndpoint.LoopbackIpv4);
            r.Put("listen", port != 0);
            bool dialled = client.GetSingleton<NetDriver>().Connect(client, NetEndpoint.LoopbackIpv4.WithPort(port));
            dialled &= other.GetSingleton<NetDriver>().Connect(other, NetEndpoint.LoopbackIpv4.WithPort(port));
            r.Put("connect", dialled);
            var ghost = NetGhosts.Spawn(server, "surface.box");
            var seen = new System.Collections.Generic.HashSet<string>();
            void Note(string who, ReadOnlySpan<NetConnectionEvent> events)
            {
                foreach (var e in events) seen.Add($"{who}:{e.State}:{e.Reason}");
            }
            void Frames(int n)
            {
                for (int i = 0; i < n; ++i)
                {
                    NetWorlds.Update(now += 1_000_000_000L / 30);
                    Note("server", NetWorlds.ConnectionEvents(server));
                    Note("client", client.GetSingleton<NetDriver>().ConnectionEventsForTick);
                    Note("other", other.GetSingleton<NetDriver>().ConnectionEventsForTick);
                    if (client.TryGetSingletonEntity<NetConnection>(out var mine) && !client.Has<NetInGame>(mine)) client.Add<NetInGame>(mine);
                    if (other.TryGetSingletonEntity<NetConnection>(out var theirs) && !other.Has<NetInGame>(theirs)) other.Add<NetInGame>(theirs);
                }
            }
            Frames(150);
            other.TryGetSingletonEntity<NetConnection>(out var otherConnection);
            r.Put("other", other.Read<NetConnection>(otherConnection).reason);
            r.Put("other_status", NetWorlds.VersionStatus(other).ToString());
            r.Put("client_status", NetWorlds.VersionStatus(client).ToString());
            r.Put("other_text", NetWorlds.VersionRefusalText(other));
            r.Put("client_text", NetWorlds.VersionRefusalText(client).Length);
            var stats = NetWorlds.Statistics(client);
            r.Put("snapshots", stats.Snapshots > 0 && stats.InGame == 1 && stats.NewestTick > 0);
            using var serverConnections = server.Query<NetConnection>();
            using var conns = serverConnections.CollectEntities(Jage.Collections.Allocator.Temp);
            r.Put("connections", conns.Length);
            if (conns.Length == 1)
                r.Put("statistics", NetWorlds.ConnectionStatistics(server, conns[0], out var cs) && cs.Snapshots > 0 && cs.PacketsSent > 0 && cs.NewestSnapshot.IsValid);
            var types = NetGhosts.Types(server);
            r.Put("types", types.Length == 1 ? $"{types[0].Name} {types[0].ImageBytes > 0} {server.Exists(types[0].Prefab)} {types[0].Ghosts}" : types.Length.ToString(CultureInfo.InvariantCulture));
            NetInputs.Register<NetFocus>();
            var history = NetInputs.History<NetFocus>(server, ghost);
            history.AddCommand(new NetTick(5), new NetFocus { position = new Vec3d(1, 2, 3) });
            history.AddCommand(new NetTick(6), new NetFocus { position = new Vec3d(4, 5, 6) });
            var walked = new System.Text.StringBuilder();
            foreach (var command in history) walked.Append(command.Tick.Index).Append(':').Append(command.Input.position.x).Append(' ');
            r.Put("history", walked.ToString().Trim());
            history.Clear();
            r.Put("cleared", history.Length);
            r.Put("close", NetWorlds.Disconnect(client, NetDisconnectReason.NotApproved));
            Frames(60);
            r.Put("closed_text", NetWorlds.VersionRefusalText(client).Length);
            r.Put("events", string.Join(" ", Array.FindAll(new[] { "client:Connected:None", "server:Connected:None", "server:Disconnected:NotApproved", "client:Disconnected:NotApproved", "other:Disconnected:VersionMismatch" }, seen.Contains)));
            NetWorlds.Destroy(other);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        [UnmanagedCallersOnly]
        public static int NetLargeWorld(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetWorlds.CreateServer("lw server");
            var client = NetWorlds.CreateClient("lw client");
            r.Put("space", NetWorlds.SetWorldSpace(server, WorldSpace.Flat));
            var sp = server.Create();
            server.Add(sp, new Transform { position = default, rotation = Quat.Identity, scale = new Vec3(1) });
            server.Add(sp, new WorldPosition { ecef = new Vec3d(0, 0, 0), rotation = new Quatd { x = 0, y = 0, z = 0, w = 1 } });
            server.Add(sp, new NetHitShape { radius = 2.0f, center = default });
            var cp = client.Create();
            client.Add(cp, new Transform { position = default, rotation = Quat.Identity, scale = new Vec3(1) });
            client.Add(cp, new WorldPosition { ecef = new Vec3d(0, 0, 0), rotation = new Quatd { x = 0, y = 0, z = 0, w = 1 } });
            var cfg = new NetGhostConfig { Name = "lw.ship", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated };
            NetGhosts.RegisterPrefab(server, sp, cfg);
            NetGhosts.RegisterPrefab(client, cp, cfg);
            r.Put("origin_attach", FloatingOrigins.Attach(client, WorldSpace.Flat, new Vec3d(700000.0, 0.0, 200000.0), 500.0));
            long t = 2_000_000_000_000L;
            NetWorlds.Update(t);
            NetWorlds.Listen(server, "loopback");
            NetWorlds.Connect(client, "loopback");
            void Step(int frames)
            {
                for (int i = 0; i < frames; ++i)
                {
                    t += 33_333_333;
                    NetWorlds.Update(t);
                    using var q = client.Query<NetConnection>();
                    using var es = q.CollectEntities(Jage.Collections.Allocator.Temp);
                    for (int k = 0; k < es.Length; ++k)
                        if (client.Read<NetConnection>(es[k]).state == NetLinkState.Connected && !client.Has<NetInGame>(es[k]))
                            client.Add<NetInGame>(es[k]);
                }
            }
            Step(20);
            var ship = NetGhosts.Spawn(server, "lw.ship");
            var targetPos = new Vec3d(700010.25, 1.5, 200000.5);
            server.Get<WorldPosition>(ship).ecef = targetPos;
            // keep connection focus near 700 km so interest delivers the ship
            using (var cq = server.Query<NetConnection>())
            using (var ces = cq.CollectEntities(Jage.Collections.Allocator.Temp))
                for (int k = 0; k < ces.Length; ++k)
                    server.Set(ces[k], new NetFocus { position = targetPos });
            Step(45);
            Entity clientShip = Entity.Null;
            using (var gq = client.Query<NetGhost, WorldPosition>())
            using (var ges = gq.CollectEntities(Jage.Collections.Allocator.Temp))
                if (ges.Length > 0) clientShip = ges[0];
            r.Put("spawned", !clientShip.IsNull);
            if (!clientShip.IsNull)
            {
                var globalBefore = Transforms.GlobalPosition(client, clientShip);
                r.Put("global_err_mm", ((globalBefore - targetPos).Length * 1000.0).ToString("F3", CultureInfo.InvariantCulture));
                r.Put("req", FloatingOrigins.Request(client, new Vec3d(700010.0, 0.0, 200000.0)));
                Step(5);
                var renderAfter = Transforms.RenderPosition(client, clientShip);
                var backToWorld = FloatingOrigins.ToWorld(client, renderAfter);
                var roundLocal = FloatingOrigins.ToLocal(client, targetPos);
                r.Put("render_err_mm", ((new Vec3d(renderAfter.x, renderAfter.y, renderAfter.z) - new Vec3d(0.25, 1.5, 0.5)).Length * 1000.0).ToString("F3", CultureInfo.InvariantCulture));
                r.Put("toworld_err_mm", ((backToWorld - targetPos).Length * 1000.0).ToString("F3", CultureInfo.InvariantCulture));
                r.Put("tolocal_err_mm", ((new Vec3d(roundLocal.x, roundLocal.y, roundLocal.z) - new Vec3d(0.25, 1.5, 0.5)).Length * 1000.0).ToString("F3", CultureInfo.InvariantCulture));
            }
            var stats = NetWorlds.Statistics(server);
            var tick = new NetTick((uint)stats.NewestTick);
            bool hasPos = NetLag.PositionWorld(server, tick, 1.0f, ship, out var lagPos);
            bool hit = NetLag.RaycastWorld(server, tick, 1.0f, new Vec3d(700000.25, 1.5, 200000.5), new Vec3d(1, 0, 0), 20.0, out var rhit);
            Span<Entity> ov = stackalloc Entity[4];
            int ovCount = NetLag.OverlapWorld(server, tick, 1.0f, new Vec3d(700011.0, 1.5, 200000.5), 1.5, ov);
            r.Put("lag_pos", hasPos && (lagPos - targetPos).Length < 0.002);
            r.Put("lag_hit", hit && rhit.entity == ship && Math.Abs(rhit.distance - 8.0) < 0.005);
            r.Put("lag_overlap", ovCount == 1 && ov[0] == ship);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        // a client world's system whose OnDestroy ends both worlds while the game's systems are released at its end
        private sealed class EndsWorlds : ISystem
        {
            internal World Server, Client;
            internal static int Destroyed;
            public void Declare(SystemBuilder b) => b.Name("ServicesFixture.EndsWorlds");
            public void OnUpdate(ref SystemContext ctx) { }
            public void OnDestroy()
            {
                NetWorlds.Destroy(Server);
                NetWorlds.Destroy(Client);
                ++Destroyed;
            }
        }

        // a server system listed before the client's: destroying the client ends the server from the client system's OnDestroy
        private sealed class Idle : ISystem
        {
            public void Declare(SystemBuilder b) => b.Name("ServicesFixture.Idle");
            public void OnUpdate(ref SystemContext ctx) { }
        }

        private sealed class EndsServer : ISystem
        {
            internal World Server;
            public void Declare(SystemBuilder b) => b.Name("ServicesFixture.EndsServer");
            public void OnUpdate(ref SystemContext ctx) { }
            public void OnDestroy() => NetWorlds.Destroy(Server);
        }

        [UnmanagedCallersOnly]
        public static int NetDestroyNested(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var ends = new EndsServer();
            NetWorlds.SetInstaller((setup, role) => { if (role == NetRole.Server) setup.Add(new Idle()); else setup.Add(ends); });
            ends.Server = NetWorlds.CreateServer("nested server");
            var client = NetWorlds.CreateClient("nested client");
            NetWorlds.SetInstaller((setup, role) => { });
            r.Put("before", NetWorlds.All.Count);
            NetWorlds.Destroy(client);
            r.Put("after", NetWorlds.All.Count);
        });

        [UnmanagedCallersOnly]
        public static int NetDestroyAtExit(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var ends = new EndsWorlds();
            NetWorlds.SetInstaller((setup, role) => { if (role == NetRole.Client) setup.Add(ends); });
            ends.Server = NetWorlds.CreateServer("ending server");
            ends.Client = NetWorlds.CreateClient("ending client");
            NetWorlds.SetInstaller((setup, role) => { });
            NetWorlds.Listen(ends.Server, "loopback");
            NetWorlds.Connect(ends.Client, "loopback");
            long now = 0;
            for (int i = 0; i < 30; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            r.Put("before", NetWorlds.All.Count);
            Jage.Hosting.GameRunner.Exit();
            r.Put("after", NetWorlds.All.Count);
            r.Put("on_destroy", EndsWorlds.Destroyed);
        });

        // networked worlds the game leaves alive: the process must still end cleanly
        [UnmanagedCallersOnly]
        public static int NetLeftAlive(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetWorlds.CreateServer("left server");
            var client = NetWorlds.CreateClient("left client");
            NetWorlds.Listen(server, "loopback");
            NetWorlds.Connect(client, "loopback");
            long now = 0;
            for (int i = 0; i < 90; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            r.Put("worlds", NetWorlds.All.Count);
        });

        // a local host through hosting: a hosted server admits a joined client that steers its player
        [UnmanagedCallersOnly]
        public static int Sessions(byte* utf8, int length) => Call(utf8, length, r =>
        {
            ServerSettings.Next = new ServerSettings { Name = "harbour", Port = 0 };
            var server = NetBootstrap.CreateServerWorld("hosted server");
            var client = NetBootstrap.CreateClientWorld("joined client");
            foreach (var w in new[] { server, client })
            {
                var prefab = w.Create<Transform>();
                w.Set(prefab, new Transform { rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                w.Add<NetActor>(prefab);
                NetGhosts.RegisterPrefab(w, prefab, new NetGhostConfig { Name = "services.player", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
                if (w.IsServer()) w.Set(w.Create<NetPlayerPrefab>(), new NetPlayerPrefab { prefab = prefab });
            }
            long now = 0;
            for (int i = 0; i < 10 && !server.TryGetSingletonEntity<NetListening>(out _); ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            var info = server.GetSingleton<NetServerInfo>();
            r.Put("server", info.Name + " " + (info.port != 0) + " " + (server.GetSingleton<NetListening>().port == info.port));
            r.Put("join", Jage.Sessions.Join(client, "udp://127.0.0.1:" + info.port.ToString(CultureInfo.InvariantCulture)));
            for (int i = 0; i < 300 && !Jage.Sessions.IsJoined(client); ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
            }
            for (int i = 0; i < 60; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
            }
            r.Put("joined", Jage.Sessions.IsJoined(client));
            // a client beside its server in one process joins over the in-process link, not the UDP socket
            using (var serverConns = server.Query<NetConnection>())
            using (var serverFound = serverConns.CollectEntities(Jage.Collections.Allocator.Temp))
                r.Put("in_process", serverFound.Length == 1 && server.GetSingleton<NetDriver>().GetRemoteEndPoint(server.Read<NetConnection>(serverFound[0])).Address.StartsWith("local", StringComparison.Ordinal));
            using var conns = client.Query<NetConnection>();
            using var found = conns.CollectEntities(Jage.Collections.Allocator.Temp);
            if (found.Length == 1)
            {
                Entity target = client.Read<NetCommandTarget>(found[0]).target;
                r.Put("steers", client.Has<NetActor>(target) && client.Has<NetOwnedLocally>(target));
            }
            // the disabled prefab matches the query too: collecting skips it as EntityCount does
            using var players = client.Query<NetActor>();
            using var collected = players.CollectEntities(Jage.Collections.Allocator.Temp);
            r.Put("collected", collected.Length + " " + players.EntityCount);
            using (var approved = server.Query<NetApproved>()) r.Put("approved", approved.EntityCount);
            // the server goes: the client is no longer joined once its transport reports it
            NetWorlds.Destroy(server);
            for (int i = 0; i < 30; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
            }
            r.Put("joined_after_server", Jage.Sessions.IsJoined(client));
            using (var inGame = client.Query<NetInGame>()) r.Put("in_game_after_server", inGame.EntityCount);
            NetWorlds.Destroy(client);
        });

        private sealed class JoinFromSetupSystem : ISystem
        {
            private readonly string _endpoint;
            public bool Joined;
            public int Runs;
            public JoinFromSetupSystem(string endpoint) { _endpoint = endpoint; }
            public void Declare(SystemBuilder b) => b.Name("services.join_from_setup").Group(SystemGroup.Simulation);
            public void OnUpdate(ref SystemContext ctx)
            {
                ++Runs;
                if (Runs == 1) Joined = Jage.Sessions.Join(ctx.World, _endpoint);
            }
        }

        [UnmanagedCallersOnly]
        public static int SessionsJoinFromSetup(byte* utf8, int length) => Call(utf8, length, r =>
        {
            ServerSettings.Next = new ServerSettings { Name = "harbour-setup-join", Port = 0 };
            var server = NetBootstrap.CreateServerWorld("hosted setup server");
            var client = NetBootstrap.CreateClientWorld("setup join client");
            foreach (var w in new[] { server, client })
            {
                var prefab = w.Create<Transform>();
                w.Set(prefab, new Transform { rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                w.Add<NetActor>(prefab);
                NetGhosts.RegisterPrefab(w, prefab, new NetGhostConfig { Name = "services.setup_player", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
                if (w.IsServer()) w.Set(w.Create<NetPlayerPrefab>(), new NetPlayerPrefab { prefab = prefab });
            }
            long now = (long)(System.Diagnostics.Stopwatch.GetTimestamp() * (1e9 / System.Diagnostics.Stopwatch.Frequency));
            for (int i = 0; i < 30 && !server.TryGetSingletonEntity<NetListening>(out _); ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            ushort port = server.GetSingleton<NetServerInfo>().port;
            var setup = new JoinFromSetupSystem("udp://127.0.0.1:" + port.ToString(CultureInfo.InvariantCulture));
            SystemGroups.Add(client, setup);
            using var owned = client.Query<NetOwnedLocally>();
            for (int i = 0; i < 300 && !(Jage.Sessions.IsJoined(client) && owned.EntityCount > 0); ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
            }
            for (int i = 0; i < 10; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
            }
            bool steers = false;
            using (var conns = client.Query<NetConnection>())
            using (var found = conns.CollectEntities(Jage.Collections.Allocator.Temp))
            {
                if (found.Length == 1)
                {
                    Entity target = client.Read<NetCommandTarget>(found[0]).target;
                    steers = client.Has<NetActor>(target) && client.Has<NetOwnedLocally>(target);
                }
            }
            r.Put("join", setup.Joined);
            r.Put("runs", setup.Runs >= 2);
            r.Put("joined", Jage.Sessions.IsJoined(client));
            r.Put("steers", steers);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        sealed class TargetMainSystem : ISystem
        {
            public int Runs, Destroys;
            public void Declare(SystemBuilder b) => b.Name("services.defer_target_main").Group(SystemGroup.Simulation).Order(10);
            public void OnUpdate(ref SystemContext ctx) => ++Runs;
            public void OnDestroy() => ++Destroys;
        }

        sealed class InvalidLodSystem : ISystem
        {
            public bool Created;
            public void Declare(SystemBuilder b) => b.Name("services.invalid_lod").WithSimulationLod();
            public void OnCreate(World world) => Created = true;
            public void OnUpdate(ref SystemContext ctx) { }
        }

        [UnmanagedCallersOnly]
        public static int InvalidLodRegistration(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var world = NetBootstrap.CreateClientWorld("invalid-lod");
            var system = new InvalidLodSystem();
            r.Put("refused", SystemGroups.Add(world, system) == uint.MaxValue);
            r.Put("created", system.Created);
            NetWorlds.Destroy(world);
        });

        sealed class ScheduledLodSystem : IChunkSystem
        {
            public uint Rate, Phase;
            public SystemGroup Group = SystemGroup.Simulation;
            public void Declare(SystemBuilder b) => b.Name("services.scheduled_lod").Read<Transform>().WithSimulationLod().Hz(Rate).Phase(Phase).Group(Group);
            public void Execute(ref SystemContext ctx, in Chunk chunk) { }
        }

        [UnmanagedCallersOnly]
        public static int LodChunkRegistration(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var world = NetBootstrap.CreateClientWorld("lod-registration");
            var hz = WorldTime.Of(world).State.base_hz;
            r.Put("rate", SystemGroups.Add(world, new ScheduledLodSystem { Rate = 10 }) == uint.MaxValue);
            r.Put("phase", SystemGroups.Add(world, new ScheduledLodSystem { Phase = 1 }) == uint.MaxValue);
            r.Put("presentation", SystemGroups.Add(world, new ScheduledLodSystem { Group = SystemGroup.Presentation }) == uint.MaxValue);
            r.Put("absent", SystemGroups.Find(world, typeof(ScheduledLodSystem)) == null);
            r.Put("base", SystemGroups.Add(world, new ScheduledLodSystem { Rate = hz }) != uint.MaxValue);
            NetWorlds.Destroy(world);
        });

        sealed class LodChunkSystem : IChunkSystem
        {
            public int Rows;
            public long TimeNs;
            public void Declare(SystemBuilder b) => b.Name("services.lod").Read<Transform>().WithSimulationLod();
            public void Execute(ref SystemContext ctx, in Chunk chunk)
            {
                System.Threading.Interlocked.Add(ref Rows, chunk.Count);
                System.Threading.Interlocked.Add(ref TimeNs, ctx.DeltaTimeNs * chunk.Count);
            }
        }

        [UnmanagedCallersOnly]
        public static int SimulationLodGroups(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var world = NetBootstrap.CreateClientWorld("lod-groups");
            var sim = WorldTime.Of(world);
            var active = world.Create<Transform>();
            var asleep = world.Create<Transform>();
            world.Create<Transform>();
            var rate = new SimulationLod { period = 3, phase = 1 };
            world.SetShared(active, rate);
            world.SetShared(asleep, SimulationLod.Sleeping);
            var system = new LodChunkSystem();
            SystemGroups.Add(world, system);
            sim.Run(6);
            r.Put("before", system.Rows);
            r.Put("phase", world.GetShared<SimulationLod>(active).phase);
            world.SetShared(asleep, rate);
            sim.Run(3);
            r.Put("after", system.Rows);
            r.Put("time", system.TimeNs > 0);
            NetWorlds.Destroy(world);
        });

        sealed class TargetChunkSystem : IChunkSystem
        {
            public int Runs;
            public void Declare(SystemBuilder b) => b.Name("services.defer_target_chunk").Group(SystemGroup.Simulation).Order(20).Read<Transform>();
            public void Execute(ref SystemContext ctx, in Chunk chunk) => System.Threading.Interlocked.Increment(ref Runs);
        }

        sealed class SelfRemoveSystem : ISystem
        {
            public Simulation Sim;
            public uint Id;
            public int Runs, Destroys;
            public void Declare(SystemBuilder b) => b.Name("services.defer_self").Group(SystemGroup.LateSimulation).Order(5);
            public void OnUpdate(ref SystemContext ctx) { ++Runs; Sim.RemoveSystem(Id); }
            public void OnDestroy() => ++Destroys;
        }

        sealed class RemoveDriverSystem : ISystem
        {
            public Simulation Sim;
            public uint MainId, ChunkId;
            public TargetMainSystem Target = null!;
            public int Runs, DestroysAtRemove = -1;
            public bool RemovedFirst, RemovedSecond = true, ChunkRemoved;
            public void Declare(SystemBuilder b) => b.Name("services.defer_driver").Group(SystemGroup.Input).Order(0);
            public void OnUpdate(ref SystemContext ctx)
            {
                ++Runs;
                if (Runs == 1)
                {
                    RemovedFirst = Sim.RemoveSystem(MainId);
                    DestroysAtRemove = Target.Destroys;
                    RemovedSecond = Sim.RemoveSystem(MainId);
                    ChunkRemoved = Sim.RemoveSystem(ChunkId);
                }
            }
        }

        [UnmanagedCallersOnly]
        public static int RemoveSystemDuringStep(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var world = NetBootstrap.CreateClientWorld("defer-remove-test");
            var sim = WorldTime.Of(world);
            var e = world.Create<Transform>();
            world.Set(e, new Transform { rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            var targetMain = new TargetMainSystem();
            var targetChunk = new TargetChunkSystem();
            var selfSys = new SelfRemoveSystem { Sim = sim };
            var driver = new RemoveDriverSystem { Sim = sim, Target = targetMain };
            driver.MainId = SystemGroups.Add(world, targetMain);
            driver.ChunkId = SystemGroups.Add(world, targetChunk);
            selfSys.Id = SystemGroups.Add(world, selfSys);
            SystemGroups.Add(world, driver);
            sim.Run(5);
            r.Put("removed_first", driver.RemovedFirst);
            r.Put("removed_second", driver.RemovedSecond);
            r.Put("chunk_removed", driver.ChunkRemoved);
            r.Put("destroys_at_remove", driver.DestroysAtRemove);
            r.Put("driver_runs", driver.Runs);
            r.Put("target_runs", targetMain.Runs);
            r.Put("chunk_runs", targetChunk.Runs);
            r.Put("target_destroys", targetMain.Destroys);
            r.Put("self_runs", selfSys.Runs);
            r.Put("self_destroys", selfSys.Destroys);
            NetWorlds.Destroy(world);
        });

        static void RejoinPrefab(World w)
        {
            var prefab = w.Create<Transform>();
            w.Set(prefab, new Transform { rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            w.Add<NetActor>(prefab);
            NetGhosts.RegisterPrefab(w, prefab, new NetGhostConfig { Name = "services.rejoin", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
            if (w.IsServer()) w.Set(w.Create<NetPlayerPrefab>(), new NetPlayerPrefab { prefab = prefab });
        }

        // the client's own body: the live command target of its connection, else default
        static Entity OwnBody(World w, Entity connection)
        {
            if (!w.Has<NetCommandTarget>(connection)) return default;
            Entity target = w.Read<NetCommandTarget>(connection).target;
            return target.Id != 0 && w.Exists(target) && w.Has<NetActor>(target) ? target : default;
        }

        // an update can run two steps and the list is a step's own, so a system reads the close
        private sealed class ReadsClose : ISystem
        {
            internal string Reason = "none";
            public void Declare(SystemBuilder b) => b.Name("ServicesFixture.ReadsClose");
            public void OnUpdate(ref SystemContext ctx)
            {
                foreach (var e in NetWorlds.ConnectionEvents(ctx.World))
                    if (e.State == NetLinkState.Disconnected) Reason = e.Reason.ToString();
            }
        }

        // the server's lost: the client reads Disconnected with its reason; a second Join with a fresh ticket connects in place and
        // ends in game with a body again; the waits watch the state they wait for, under the network budget
        [UnmanagedCallersOnly]
        public static int SessionsRejoin(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var claims = new NetTicket { account = 5, character = 42 };
            long now = (long)(System.Diagnostics.Stopwatch.GetTimestamp() * (1e9 / System.Diagnostics.Stopwatch.Frequency));
            var close = new ReadsClose();
            NetWorlds.SetInstaller((setup, role) => { if (role == NetRole.Client) setup.Add(close); });
            var client = NetBootstrap.CreateClientWorld("rejoin client");
            NetWorlds.SetInstaller((setup, role) => { });
            RejoinPrefab(client);
            // the world's own time goes on across both servers while its step takes each one's: a time that went back or stood still shows as steps it did not make
            long Ran() => (long)Math.Round(NetWorlds.SimulationOf(client).ElapsedSeconds * 1e9);
            long lastTime = long.MinValue;
            int stall = 0, longestStall = 0;
            bool across = false;
            void Step()
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
                long t = Ran();
                stall = t > lastTime ? 0 : stall + 1;
                if (across) longestStall = Math.Max(longestStall, stall);
                lastTime = t;
            }
            long simAt = 0, netAt = 0;
            void Mark() { simAt = Ran(); netAt = now; }
            long Behind() => ((now - netAt) - (Ran() - simAt)) / (1_000_000_000L / 30);
            bool Wait(Func<bool> done, double seconds = 60)
            {
                var clock = System.Diagnostics.Stopwatch.StartNew();
                while (!done()) { if (clock.Elapsed.TotalSeconds > seconds) return false; Step(); }
                return true;
            }
            World Host()
            {
                ServerSettings.Next = new ServerSettings { Name = "rejoin", Port = 0 };
                var s = NetBootstrap.CreateServerWorld("rejoin server");
                RejoinPrefab(s);
                Wait(() => s.TryGetSingletonEntity<NetListening>(out _));
                return s;
            }
            string Endpoint(World s) => "udp://127.0.0.1:" + s.GetSingleton<NetServerInfo>().port.ToString(CultureInfo.InvariantCulture);
            Entity Connection() { using var q = client.Query<NetConnection>(); return q.Single(); }

            var server = Host();
            string? first = Jage.Sessions.IssueTicket(Endpoint(server), claims);
            r.Put("join", first != null && Jage.Sessions.Join(client, Endpoint(server), first));
            Entity conn = Connection();
            Entity ServerBody()
            {
                using var q = server.Query<NetConnection, NetAccount>();
                using var found = q.CollectEntities(Jage.Collections.Allocator.Temp);
                return found.Length == 1 ? OwnBody(server, found[0]) : default;
            }
            r.Put("joined", Wait(() => Jage.Sessions.IsJoined(client) && OwnBody(client, conn).Id != 0 && ServerBody().Id != 0));
            Mark();
            across = true;
            NetWorlds.Destroy(server);
            // the server is gone: the client waits for its transport's close, up to the token's timeout
            int updates = 0;
            ulong stepsAt = NetWorlds.SimulationOf(client).Step;
            Wait(() =>
            {
                if (client.Read<NetConnection>(conn).state == NetLinkState.Disconnected) return true;
                ++updates;
                return false;
            }, 30);
            r.Put("lost", client.Read<NetConnection>(conn).state + " " + close.Reason + " " + Jage.Sessions.IsJoined(client));
            r.Put("lost_updates", updates + " updates, " + (NetWorlds.SimulationOf(client).Step - stepsAt) + " steps");

            server = Host();
            string? second = Jage.Sessions.IssueTicket(Endpoint(server), claims);
            r.Put("rejoin", second != null && Jage.Sessions.Join(client, Endpoint(server), second));
            bool atJoin = false;
            foreach (var e in NetWorlds.ConnectionEvents(client)) atJoin = atJoin || (e.Connection == conn && e.State == NetLinkState.Connecting);
            string afterJoin = client.Read<NetConnection>(conn).state + " " + client.Read<NetConnection>(conn).reason;
            bool connecting = false;
            bool joinedEarly = Jage.Sessions.IsJoined(client), idEarly = client.Has<NetConnectionId>(conn);
            Wait(() =>
            {
                foreach (var e in NetWorlds.ConnectionEvents(client)) connecting = connecting || (e.Connection == conn && e.State == NetLinkState.Connecting);
                if (client.Read<NetConnection>(conn).state == NetLinkState.Connected) return true;
                joinedEarly = joinedEarly || Jage.Sessions.IsJoined(client);
                idEarly = idEarly || client.Has<NetConnectionId>(conn);
                return false;
            });
            r.Put("connecting", atJoin + " " + afterJoin + " " + connecting);
            r.Put("before_welcome", (joinedEarly ? "joined" : "not joined") + " " + (idEarly ? "id" : "no id"));
            r.Put("welcome_close", client.Read<NetConnection>(conn).reason + " " + client.Read<NetConnection>(conn).game_code);
            Entity mine = default;
            Wait(() => Jage.Sessions.IsJoined(client) && client.Has<NetConnectionId>(conn) && (mine = OwnBody(client, conn)).Id != 0);
            mine = OwnBody(client, conn);
            r.Put("in_game", Jage.Sessions.IsJoined(client) + " " + (Connection() == conn) + " " + (client.Has<NetConnectionId>(conn) && client.Read<NetConnectionId>(conn).value > 0));
            if (mine.Id != 0) r.Put("body", client.Read<NetActor>(mine).Id);
            using (var actors = client.Query<NetActor>())
            using (var all = actors.CollectEntities(Jage.Collections.Allocator.Temp))
            {
                r.Put("actors", all.Length);
                var who = new StringBuilder();
                foreach (var e in all.AsSpan())
                {
                    var at = client.Read<Transform>(e).position;
                    who.Append(client.Read<NetActor>(e).Id).Append(' ').Append(client.Read<NetActor>(e).kind).Append(' ').Append(client.Has<NetOwnedLocally>(e)).Append(' ').Append(at.x.ToString("F1", CultureInfo.InvariantCulture)).Append(',').Append(at.z.ToString("F1", CultureInfo.InvariantCulture)).Append("; ");
                }
                r.Put("who", who.ToString() + "target " + ((Entity)client.Read<NetCommandTarget>(conn).target).Id);
            }
            r.Put("time_steps", longestStall.ToString(CultureInfo.InvariantCulture) + " " + Behind().ToString(CultureInfo.InvariantCulture));
            NetWorlds.Destroy(server);
            NetWorlds.Destroy(client);
        });

        // a Join on a world still connected is refused with an Error naming the state, and the connection stays in game
        [UnmanagedCallersOnly]
        public static int SessionsJoinTwice(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var heard = new System.Collections.Generic.List<string>();
            Action<int, string, string> hear = (_, subsystem, message) => { lock (heard) heard.Add(subsystem + ": " + message); };
            Application.LogReceived += hear;
            long now = (long)(System.Diagnostics.Stopwatch.GetTimestamp() * (1e9 / System.Diagnostics.Stopwatch.Frequency));
            void Step() { NetWorlds.Update(now += 1_000_000_000L / 30); System.Threading.Thread.Sleep(1); }
            ServerSettings.Next = new ServerSettings { Name = "twice", Port = 0 };
            var server = NetBootstrap.CreateServerWorld("twice server");
            var client = NetBootstrap.CreateClientWorld("twice client");
            RejoinPrefab(server);
            RejoinPrefab(client);
            var clock = System.Diagnostics.Stopwatch.StartNew();
            while (clock.Elapsed.TotalSeconds < 60 && !server.TryGetSingletonEntity<NetListening>(out _)) Step();
            string endpoint = "udp://127.0.0.1:" + server.GetSingleton<NetServerInfo>().port.ToString(CultureInfo.InvariantCulture);
            r.Put("join", Jage.Sessions.Join(client, endpoint));
            while (clock.Elapsed.TotalSeconds < 60 && !Jage.Sessions.IsJoined(client)) Step();
            r.Put("joined", Jage.Sessions.IsJoined(client));
            r.Put("again", Jage.Sessions.Join(client, endpoint));
            for (int i = 0; i < 30; ++i) Step();
            r.Put("still", Jage.Sessions.IsJoined(client));
            Application.LogReceived -= hear;
            lock (heard) r.Put("error", heard.Find(line => line.Contains("was refused", StringComparison.Ordinal)) ?? "none");
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        // a ticket with claims from the process's key (the test sets JAGE_TOKEN_KEY): admitted with them; another key or key id is refused, visibly on both sides
        [UnmanagedCallersOnly]
        public static int SessionTickets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            // the test's sink appends the engine's warnings to this file as they are emitted; the waits read it, bounded by the network budget
            string logFile = r.Out + ".log";
            var budget = System.Diagnostics.Stopwatch.StartNew();
            bool InBudget() => budget.Elapsed.TotalSeconds < 60;
            static bool Logged(string file, string part) => File.Exists(file) && File.ReadAllText(file).Contains(part, StringComparison.Ordinal);
            ServerSettings.Next = new ServerSettings { Name = "tickets", Port = 0 };
            var server = NetBootstrap.CreateServerWorld("ticket server");
            var client = NetBootstrap.CreateClientWorld("ticket client");
            var wrongKey = NetBootstrap.CreateClientWorld("wrong key client");
            var wrongId = NetBootstrap.CreateClientWorld("wrong key id client");
            // the stepped network clock only moves forward: start past the times an earlier test of this process stepped to
            long now = (long)(System.Diagnostics.Stopwatch.GetTimestamp() * (1e9 / System.Diagnostics.Stopwatch.Frequency));
            void Step()
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
            }
            static NetConnection Link(World w) { using var q = w.Query<NetConnection>(); return w.Read<NetConnection>(q.Single()); }
            while (InBudget() && !server.TryGetSingletonEntity<NetListening>(out _)) Step();
            string endpoint = "udp://127.0.0.1:" + server.GetSingleton<NetServerInfo>().port.ToString(CultureInfo.InvariantCulture);
            var claims = new NetTicket { account = 7, character = 42, flags = NetTicket.GameMasterFlag };
            string? ticket = Jage.Sessions.IssueTicket(endpoint, claims);
            r.Put("issued", ticket != null && Convert.FromBase64String(ticket).Length == 1024);
            r.Put("join", ticket != null && Jage.Sessions.Join(client, endpoint, ticket));
            r.Put("long_expiry", Jage.Sessions.IssueTicket(endpoint, claims, 3601) == null && Jage.Sessions.IssueTicket(endpoint, claims, 3600) != null);
            r.Put("short_key", Jage.Sessions.IssueTicket(endpoint, claims, new byte[16], 1) == null);
            r.Put("bad_endpoint", Jage.Sessions.IssueTicket("loopback", claims) == null);
            // the client is in game at the welcome, the server's admission reads the claims at its next step; a client whose handshake a stalled
            // loopback held past the token's timeout joins again with a new ticket
            while (InBudget() && !server.TryGetSingletonEntity<NetAccount>(out _))
            {
                Step();
                if (Link(client).state == NetLinkState.Disconnected && Jage.Sessions.IssueTicket(endpoint, claims) is { } again) Jage.Sessions.Join(client, endpoint, again);
            }
            r.Put("joined", Jage.Sessions.IsJoined(client));
            using (var accounts = server.Query<NetConnection, NetAccount>())
            using (var found = accounts.CollectEntities(Jage.Collections.Allocator.Temp))
                r.Put("account", found.Length == 1 ? server.Read<NetAccount>(found[0]).account + " " + server.Read<NetAccount>(found[0]).character + " " + server.Read<NetAccount>(found[0]).game_master : "connections " + found.Length);
            byte[] other = System.Security.Cryptography.RandomNumberGenerator.GetBytes(32);
            const string sealLine = "its token of key id 1 does not open with this server's key 1", idLine = "its token's key id 9 is none of this server's (1 255)";
            bool JoinWrong(World w, byte id) => Jage.Sessions.IssueTicket(endpoint, claims, other, id) is { } t && Jage.Sessions.Join(w, endpoint, t);
            r.Put("other_join", JoinWrong(wrongKey, 1) && JoinWrong(wrongId, 9));
            // the refused clients give up at the token's timeout; one whose requests never reached the server tries again
            while (InBudget() && !(Link(wrongKey).state == NetLinkState.Disconnected && Link(wrongId).state == NetLinkState.Disconnected && Logged(logFile, sealLine) && Logged(logFile, idLine)))
            {
                Step();
                if (Link(wrongKey).state == NetLinkState.Disconnected && !Logged(logFile, sealLine)) JoinWrong(wrongKey, 1);
                if (Link(wrongId).state == NetLinkState.Disconnected && !Logged(logFile, idLine)) JoinWrong(wrongId, 9);
            }
            r.Put("wrong_key", Link(wrongKey).state + " " + Link(wrongKey).reason + " " + Jage.Sessions.IsJoined(wrongKey));
            r.Put("wrong_key_id", Link(wrongId).state + " " + Link(wrongId).reason + " " + Jage.Sessions.IsJoined(wrongId));
            foreach (var w in new[] { wrongId, wrongKey, client, server }) NetWorlds.Destroy(w);
        });

        // the test sets the run's flags: a shipped windowed client refuses the process key's tickets, a caller's key still issues
        [UnmanagedCallersOnly]
        public static int SessionTicketProfile(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var claims = new NetTicket { account = 7, character = 42 };
            r.Put("process_key", Jage.Sessions.IssueTicket("udp://127.0.0.1:7800", claims) == null ? "null" : "issued");
            r.Put("caller_key", Jage.Sessions.IssueTicket("udp://127.0.0.1:7800", claims, System.Security.Cryptography.RandomNumberGenerator.GetBytes(32), 1) == null ? "null" : "issued");
        });

        // the test sets the process's role and line: which worlds the bootstrap makes where the line names no server
        [UnmanagedCallersOnly]
        public static int BootstrapWithoutServer(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var before = new System.Collections.Generic.List<World>(NetWorlds.All);
            r.Put("handled", new SessionBootstrap().Initialize("bootstrap"));
            var made = new System.Collections.Generic.List<World>(NetWorlds.All);
            made.RemoveAll(before.Contains);
            r.Put("clients", made.FindAll(w => w.IsClient()).Count);
            r.Put("worlds", made.Count);
            foreach (var world in made) NetWorlds.Destroy(world);
        });

        // the test unset JAGE_TOKEN_KEY: no ticket, never an empty one
        [UnmanagedCallersOnly]
        public static int SessionTicketWithoutKey(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("ticket", Jage.Sessions.IssueTicket("udp://127.0.0.1:7800", new NetTicket { account = 7 }) == null ? "null" : "issued");
        });

        // a disabled template (a prefab, a hidden subtree) and one enabled instance of the same archetype: the row helpers and the singleton
        // accessors the Unity converter maps GetSingleton, GetSingletonEntity and SetSingleton to see the instance, as EntityCount does
        [UnmanagedCallersOnly]
        public static int DisabledRows(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var template = w.Create<Transform, Collider, RigidBody>();
            w.Get<Transform>(template) = Transform.At(new Vec3(100, 0, 0));
            w.SetEnabled(template, false);
            var instance = w.Create<Transform, Collider, RigidBody>();
            w.Get<Transform>(instance) = Transform.At(new Vec3(1, 0, 0));
            using var q = w.Query<Transform, Collider, RigidBody>();
            r.Put("count", q.EntityCount);
            var one = new System.Collections.Generic.List<float>();
            foreach (var row in q.Rows<Transform>()) one.Add(row.Item1.position.x);
            var two = new System.Collections.Generic.List<float>();
            foreach (var row in q.Rows<Transform, Collider>()) two.Add(row.Item1.position.x);
            var three = new System.Collections.Generic.List<float>();
            foreach (var row in q.Rows<Transform, Collider, RigidBody>()) three.Add(row.Item1.position.x);
            r.Put("rows", $"{string.Join(",", one)} {string.Join(",", two)} {string.Join(",", three)}");
            r.Put("single", q.Single() == instance);
            r.Put("first", q.First() == instance);
            r.Put("try", q.TryGetSingleEntity(out var found) && found == instance);
            // the converter's GetSingleton and SetSingleton on this query
            r.Put("read", q.World.Read<Transform>(q.Single()).position.x);
            q.World.Set(q.Single(), Transform.At(new Vec3(2, 0, 0)));
            r.Put("after_set", $"{w.Read<Transform>(instance).position.x} {w.Read<Transform>(template).position.x}");
            using var every = w.Query().With<Transform>().With<Collider>().With<RigidBody>().IncludeDisabled().Build();
            var all = new System.Collections.Generic.List<float>();
            foreach (var row in every.Rows<Transform>()) all.Add(row.Item1.position.x);
            string single;
            try { single = every.Single() == template ? "template" : "other"; } catch (InvalidOperationException) { single = "throws"; }
            r.Put("included", $"{every.EntityCount} {string.Join(",", all)} {single} {every.First() == template}");
            // enabling the template makes both rows and ends the single
            w.SetEnabled(template, true);
            int enabled = 0;
            foreach (var row in q.Rows<Transform>()) enabled++;
            string again;
            try { again = q.Single() == instance ? "instance" : "other"; } catch (InvalidOperationException) { again = "throws"; }
            r.Put("enabled", $"{enabled} {again}");
        });

        // the lifecycle of a behaviour attached to a disabled entity: nothing until SetEnabled, then Awake and OnEnable at once,
        // Start before the first update, OnDisable with the behaviour's own switch, OnDestroy on detach
        [UnmanagedCallersOnly]
        public static int Behaviours(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var e = r.World.Create<Transform>();
            r.World.SetEnabled(e, false);
            var b = Jage.Behaviours.Attach(r.World, e, new SvProbe());
            r.Put("attached", string.Join(" ", b.Seen));
            b.Asset = "set";
            r.World.SetEnabled(e, true);
            r.Put("enabled", string.Join(" ", b.Seen));
            b.Seen.Clear();
            r.Put("ready", Jage.Behaviours.Ready(b) + " " + Jage.Behaviours.Ready(b) + " " + string.Join(" ", b.Seen));
            b.Seen.Clear();
            b.On = false;
            Jage.Behaviours.Refresh(b);
            r.Put("off", Jage.Behaviours.Ready(b) + " " + string.Join(" ", b.Seen));
            b.Seen.Clear();
            b.On = true;
            Jage.Behaviours.Refresh(b);
            Jage.Behaviours.Detach(b);
            r.Put("detached", string.Join(" ", b.Seen) + " " + Jage.Behaviours.Count);
        });

        // raw vertex and index buffers: positions and triangles as given, a uv channel with four components
        [UnmanagedCallersOnly]
        public static int RawMeshBuffers(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mesh = new Mesh();
            mesh.SetVertexBufferParams(3, new VertexLayout(VertexAttribute.Position), new VertexLayout(VertexAttribute.TexCoord3, VertexFormat.Float32, 4, 1));
            var positions = new NativeArray<Vec3>(new[] { new Vec3(0, 0, 1), new Vec3(1, 0, 2), new Vec3(0, 1, 3) }, Allocator.Temp);
            mesh.SetVertexBufferData(positions, 0, 0, 3);
            // uv channel 3 with four components (the ground's layer weights) keeps all four
            var splat = new NativeArray<Vec4>(new[] { new Vec4(1, 0, 0, 0), new Vec4(0.25f, 0.25f, 0.25f, 0.25f), new Vec4(0, 0, 0.5f, 0.5f) }, Allocator.Temp);
            mesh.SetVertexBufferData(splat, 0, 0, 3, 1);
            r.Put("splat", string.Join(" ", System.Array.ConvertAll(mesh.GetUVs4(3), v => v.w.ToString(CultureInfo.InvariantCulture))) + " | " + string.Join(" ", System.Array.ConvertAll(mesh.GetUVs(3), v => v.x.ToString(CultureInfo.InvariantCulture))));
            splat.Dispose();
            mesh.SetIndexBufferParams(3, IndexFormat.UInt32);
            var indices = new NativeArray<int>(new[] { 0, 1, 2 }, Allocator.Temp);
            mesh.SetIndexBufferData(indices, 0, 0, 3);
            mesh.SetSubMesh(0, new SubMesh(0, 3));
            r.Put("z", string.Join(" ", System.Array.ConvertAll(mesh.Vertices, v => v.z.ToString(CultureInfo.InvariantCulture))));
            r.Put("triangle", string.Join(" ", mesh.GetTriangles(0)));
            positions.Dispose();
            indices.Dispose();
            mesh.Destroy();
        });

        // a stylesheet's relative urls resolve below the project's assets, as a document's images do
        [UnmanagedCallersOnly]
        public static int StyleUrls(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const string sheet = ".a { background-image: url(\"OldWorld/parchment.png\"); } .b { background-image: url('../Art/../Goods/coin.png'); } .c { background-image: url(\"unity-theme://default\"); }";
            string resolved = StyleSheet.ResolveUrls(sheet, "MyGame/UI");
            r.Put("first", resolved.Contains("url(\"asset:MyGame/UI/OldWorld/parchment.png\")").ToString());
            r.Put("up", resolved.Contains("url(\"asset:MyGame/Goods/coin.png\")").ToString());
            r.Put("scheme", resolved.Contains("url(\"unity-theme://default\")").ToString());
        });

        [UnmanagedCallersOnly]
        public static int StyleReattach(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(100, 100);
            var label = new Label("x");
            label.AddClass("a");
            doc.Root.Add(label);
            var shared = new StyleSheet("shared", ".a { width: 17px; }");
            var theme = new StyleSheet("theme", ".a { width: 29px; }");
            doc.AddStyle(shared);
            doc.AddStyle(theme);
            doc.Update();
            float before = label.Layout.width;
            bool sameOk = doc.AddStyle(shared);
            doc.Update();
            float afterSame = label.Layout.width;
            doc.AddStyle(theme);
            doc.Update();
            float afterTheme = label.Layout.width;
            bool copyOk = doc.AddStyle(new StyleSheet("shared", shared.Text));
            doc.Update();
            float afterCopy = label.Layout.width;
            r.Put("sameOk", sameOk.ToString());
            r.Put("copyOk", copyOk.ToString());
            r.Put("widths", $"{before:0} {afterSame:0} {afterTheme:0} {afterCopy:0}");
            doc.Destroy();
        });

        // the element hierarchy past a content container, the computed borders, transforms and background, a keyword clearing an
        // inline colour, and a painted mesh with Unity's bottom-up texture coordinates (rendered when a device is bound)
        // a dialog built on a detached root that the caller lets go of, keeping only the dialog's label
        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static Label DialogKeepingOnlyItsLabel()
        {
            var root = new Element();
            root.Style.Display = Display.None;
            var label = new Label { Text = "open?" };
            root.Add(label);
            return label;
        }

        private static ulong HandleOf(Element e) => (ulong)typeof(Element).GetField("_handle", BindingFlags.NonPublic | BindingFlags.Instance)!.GetValue(e)!;

        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static (WeakReference root, WeakReference label, ulong rootHandle, ulong labelHandle) TreeNobodyHolds()
        {
            var root = new Element();
            var label = new Label();
            root.Add(label);
            return (new WeakReference(root), new WeakReference(label), HandleOf(root), HandleOf(label));
        }

        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static ulong ElementNobodyHolds() => HandleOf(new Element());

        // the collected wrappers' entries in the drain's queue, the root's first: the order a finalizer thread may give them
        private static void RootFirstInTheQueue(ulong root)
        {
            object queue = typeof(Element).Assembly.GetType("Jage.UI.Ui")!.GetField("Finalized", BindingFlags.NonPublic | BindingFlags.Static)!.GetValue(null)!;
            var dequeue = queue.GetType().GetMethod("TryDequeue")!;
            var enqueue = queue.GetType().GetMethod("Enqueue")!;
            var entries = new System.Collections.Generic.List<object>();
            for (var args = new object?[] { null }; (bool)dequeue.Invoke(queue, args)!; args[0] = null) entries.Add(args[0]!);
            entries.Sort((a, b) => ((ulong)((System.Runtime.CompilerServices.ITuple)b)[0]! == root).CompareTo((ulong)((System.Runtime.CompilerServices.ITuple)a)[0]! == root));
            foreach (var e in entries) enqueue.Invoke(queue, new[] { e });
        }

        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static Element ParentOfAFreshButton(Action clicked)
        {
            var parent = new Element();
            parent.Add(new Button(clicked) { Text = "go" });
            return parent;
        }

        private static void CollectAndDrain()
        {
            for (int i = 0; i < 3; ++i)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            new Element().Add(new Element());  // an insert drains the released handles first
        }

        // Clear keeps a child that has no wrapper when an element below it has one, frees a wrapper-less sibling, and reports nothing
        [UnmanagedCallersOnly]
        public static int UiClearKeepsHeldSubtree(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var markup = new Document(64, 64);
            markup.Load("<UI><VisualElement name=\"box\"><VisualElement name=\"inner\"><Label name=\"deep\" text=\"kept\"/></VisualElement>"
                        + "<VisualElement name=\"gone\"><Label text=\"freed\"/></VisualElement></VisualElement></UI>");
            var box = markup.Root.Find<Element>(name: "box")!;
            var deep = markup.Root.Find<Label>(name: "deep")!;
            box.Clear();
            CollectAndDrain();
            r.Put("clear_keeps_held_subtree", (deep.IsAlive && deep.Text == "kept" && deep.Parent?.Name == "inner" && box.ChildCount == 0).ToString());
            markup.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int UiTreeLifetime(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var label = DialogKeepingOnlyItsLabel();
            CollectAndDrain();
            var root = label.Parent;
            r.Put("child_holds_tree", (label.IsAlive && root != null && root.IsAlive && root.Style.Display == Display.None && label.Text == "open?").ToString());
            var (weakRoot, weakLabel, rootHandle, labelHandle) = TreeNobodyHolds();
            for (int i = 0; i < 3; ++i) { GC.Collect(); GC.WaitForPendingFinalizers(); }
            // wrappers made now would take a GCHandle a finalizer freed; the root's release must not reach any of them
            var bystanders = new System.Collections.Generic.List<Element>();
            for (int i = 0; i < 8; ++i) bystanders.Add(new Element());
            RootFirstInTheQueue(rootHandle);
            new Element().Add(new Element());
            bool bystandersAlive = bystanders.TrueForAll(b => b.IsAlive);
            r.Put("unheld_tree_collected", (!weakRoot.IsAlive && !weakLabel.IsAlive && Engine.Api->ui_element_alive(rootHandle) == 0 && Engine.Api->ui_element_alive(labelHandle) == 0 && bystandersAlive).ToString());
            // a button added straight into a detached parent keeps its handler through a collection (not proven: a collection inside Regroup)
            int clicks = 0;
            var holder = ParentOfAFreshButton(() => ++clicks);
            CollectAndDrain();
            var button = holder.ChildCount == 1 ? holder[0] as Button : null;
            if (button != null) Engine.Api->ui_element_send(HandleOf(button), Abi.JAGE_UI_CLICK);
            r.Put("added_button_kept", (button != null && clicks == 1).ToString());
            // the frame that lets go of what a collection took
            Services.EndFrame(0);
            ulong dropped = ElementNobodyHolds();
            for (int i = 0; i < 3; ++i) { GC.Collect(); GC.WaitForPendingFinalizers(); }
            bool waited = Engine.Api->ui_element_alive(dropped) != 0;
            var frame = ThreadAllocations.StartEmpty();
            Services.EndFrame(0);
            long bytes = frame.Bytes;
            r.Put("drain", $"{waited} {bytes} {Engine.Api->ui_element_alive(dropped)}");
            // the cost of moving a 10,000-element detached tree into another detached parent
            var big = new Element();
            for (int i = 0; i < 9999; ++i) big.Add(new Element());
            var target = new Element();
            var watch = System.Diagnostics.Stopwatch.StartNew();
            target.Add(big);
            r.Put("regroup_10000_ms", watch.Elapsed.TotalMilliseconds.ToString("F1", CultureInfo.InvariantCulture));
            var doc = new Document(64, 64);
            var shown = new Element();
            shown.Style.Display = Display.None;
            doc.Root.Add(shown);
            doc.Destroy();
            string read = "no exception";
            try { _ = shown.Style.Display; }
            catch (ObjectDisposedException x) { read = x.ObjectName ?? ""; }
            r.Put("released_read", read + " " + shown.IsAlive);
        });

        [UnmanagedCallersOnly]
        public static int UiSurface(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(20, 20);
            var scroll = new ScrollView();
            scroll.Add(new Label("row"));
            doc.Root.Add(scroll);
            r.Put("hierarchy", scroll.ChildCount + " " + scroll.Hierarchy.ChildCount + " " + (scroll.Hierarchy[0].Parent == scroll));
            scroll.RemoveFromParent();

            var tex = new RuntimeTexture(2, 2);
            var red = new Color32(255, 0, 0, 255);
            var blue = new Color32(0, 0, 255, 255);
            tex.SetPixels32(new[] { red, red, blue, blue });
            var box = new Element();
            box.Style.Position = Position.Absolute;
            box.Style.Width = 20;
            box.Style.Height = 20;
            box.Style.BorderTopWidth = 3;
            box.Style.BorderColor = new Color(0, 1, 0, 1);
            box.Style.Scale = new Vec2(2, 0.5f);
            box.Style.BackgroundImage = tex;
            box.Style.Color = new Color(1, 1, 1, 1);
            box.Style.Color = Keyword.Unset;
            doc.Root.Add(box);
            doc.Update();
            var s = box.ComputedStyle;
            r.Put("border", s.BorderTopWidth + " " + s.BorderLeftWidth + " " + s.BorderColor.g);
            r.Put("scale", s.Scale.x + " " + s.Scale.y);
            r.Put("background", (s.BackgroundImage.Texture == tex) + " " + s.BackgroundImage.Source.StartsWith("jage-texture:"));
            r.Put("keyword", box.Style.Color.IsSet.ToString());
            // inline style numbers read back as written: "x y" of translate threw, "0.####" cut 0.123456789 to 0.1235
            box.Style.Translate = new Offset(12.5f, Length.Percent(33.333332f));
            var moved = box.Style.Translate;
            box.Style.Opacity = 0.123456789f;
            r.Put("translate", (moved.X.Value == 12.5f && moved.Y.Value == 33.333332f && moved.Y.Unit == LengthUnit.Percent) + " " + (box.Style.Opacity == 0.123456789f));
            box.Style.Opacity = 1;
            box.Style.Translate = new Offset(0, 0);

            box.Style.Scale = new Vec2(1, 1);
            box.Style.BackgroundImage = null;
            box.Paint += ctx => PaintUiSurfaceQuad(ctx, tex);
            doc.Update();
            var rgba = new byte[20 * 20 * 4];
            if (doc.Render(rgba, 20, 20))
            {
                int top = (2 * 20 + 10) * 4, bottom = (17 * 20 + 10) * 4;
                r.Put("mesh", (rgba[top] > 200 && rgba[top + 2] < 60) + " " + (rgba[bottom + 2] > 200 && rgba[bottom] < 60));
            }
            else r.Put("mesh", "no device");
            doc.Destroy();
            tex.Destroy();
        });

        [PerEvent("UiSurface renders one frame once before destroying the document")]
        private static void PaintUiSurfaceQuad(PaintContext ctx, RuntimeTexture tex)
        {
            var mesh = ctx.Allocate(4, 6, tex);
            var white = new Color32(255, 255, 255, 255);
            mesh.SetNextVertexBottomUp(new UiVertex { position = new Vec3(0, 0, UiVertex.NearZ), tint = white, uv = new Vec2(0, 1) });
            mesh.SetNextVertexBottomUp(new UiVertex { position = new Vec3(20, 0, UiVertex.NearZ), tint = white, uv = new Vec2(1, 1) });
            mesh.SetNextVertexBottomUp(new UiVertex { position = new Vec3(20, 20, UiVertex.NearZ), tint = white, uv = new Vec2(1, 0) });
            mesh.SetNextVertexBottomUp(new UiVertex { position = new Vec3(0, 20, UiVertex.NearZ), tint = white, uv = new Vec2(0, 0) });
            foreach (ushort i in new ushort[] { 0, 1, 2, 0, 2, 3 }) mesh.SetNextIndex(i);
        }

        // managed bytes a frame of painting allocates, the least of three rounds of 20 renders after a warm round (manual 22, "Calls a game makes every frame")
        static long BytesPerFrame(Document doc, byte[] rgba, int size)
        {
            for (int i = 0; i < 20; ++i) doc.Render(rgba, size, size);
            long least = long.MaxValue;
            for (int round = 0; round < 3; ++round)
            {
                var before = ThreadAllocations.StartEmpty();
                for (int i = 0; i < 20; ++i) doc.Render(rgba, size, size);
                least = Math.Min(least, before.Bytes);
            }
            return least / 20;
        }

        // the painter's path calls from C#: joins and caps reach the tessellator, both fill rules, arcs, arcTo, curves, the clip to
        // the element's box, antialiased edges, and no managed bytes on a frame that paints the paths again
        [UnmanagedCallersOnly]
        public static int UiVectorPainter(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const int size = 64;
            var rgba = new byte[size * size * 4];
            Document Doc(Action<Painter> paint)
            {
                var doc = new Document(size, size);
                var box = new Element();
                box.Style.Position = Position.Absolute;
                box.Style.Left = 8; box.Style.Top = 8; box.Style.Width = 48; box.Style.Height = 48;
                box.Style.BackgroundColor = new Color(1, 1, 1, 1);
                box.Paint += c => paint(c.Painter);
                doc.Root.Add(box);
                doc.Update();
                return doc;
            }
            // red of the pixel at the element's (x, y)
            int Red(Document d, int x, int y) { d.Render(rgba, size, size); return rgba[((y + 8) * size + x + 8) * 4]; }
            int Channel(int x, int y, int c) => rgba[((y + 8) * size + x + 8) * 4 + c];
            var probe = Doc(p => { });
            if (!probe.Render(rgba, size, size)) { r.Put("device", "none"); probe.Destroy(); return; }
            probe.Destroy();
            r.Put("device", "yes");
            var black = new Color(0, 0, 0, 1);
            // joins: the outer corner of a right angle, inside a miter and outside a round join
            int Join(LineJoin j)
            {
                var d = Doc(p => { p.BeginPath(); p.MoveTo(new Vec2(4, 10)); p.LineTo(new Vec2(30, 10)); p.LineTo(new Vec2(30, 40)); p.LineWidth = 12; p.LineJoin = j; p.StrokeColor = black; p.Stroke(); });
                int v = Red(d, 35, 5);
                d.Destroy();
                return v;
            }
            r.Put("joins", Join(LineJoin.Miter) + " " + Join(LineJoin.Round) + " " + Join(LineJoin.Bevel));
            // caps: past the end of a line, a square cap covers, a butt cap does not
            int Cap(LineCap c)
            {
                var d = Doc(p => { p.BeginPath(); p.MoveTo(new Vec2(10, 24)); p.LineTo(new Vec2(30, 24)); p.LineWidth = 10; p.LineCap = c; p.StrokeColor = black; p.Stroke(); });
                int v = Red(d, 33, 24);
                d.Destroy();
                return v;
            }
            r.Put("caps", Cap(LineCap.Butt) + " " + Cap(LineCap.Square) + " " + Cap(LineCap.Round));
            // fill rules: the centre of a pentagram
            int Star(FillRule rule)
            {
                var d = Doc(p =>
                {
                    p.BeginPath();
                    for (int i = 0; i < 5; ++i)
                    {
                        float a = -MathF.PI / 2 + i * 4 * MathF.PI / 5;
                        var q = new Vec2(24 + 20 * MathF.Cos(a), 24 + 20 * MathF.Sin(a));
                        if (i == 0) p.MoveTo(q); else p.LineTo(q);
                    }
                    p.ClosePath();
                    p.FillColor = black;
                    p.Fill(rule);
                });
                int v = Red(d, 24, 24);
                d.Destroy();
                return v;
            }
            r.Put("rules", Star(FillRule.NonZero) + " " + Star(FillRule.OddEven));
            // a full circle filled, then stroked: its centre, a pixel on its edge between, and the ring
            var circle = Doc(p => { p.BeginPath(); p.Arc(new Vec2(24, 24), 10.5f, 0, 360); p.FillColor = new Color(0, 1, 0, 1); p.Fill(); });
            Red(circle, 0, 0);
            r.Put("circle", Channel(24, 24, 0) + " " + Channel(24, 24, 1) + " " + Channel(34, 24, 0));
            circle.Destroy();
            // arcTo rounds the corner of a square: its corner pixel stays white, its middle is black
            var rounded = Doc(p =>
            {
                p.BeginPath();
                p.MoveTo(new Vec2(24, 4)); p.ArcTo(new Vec2(44, 4), new Vec2(44, 44), 12); p.ArcTo(new Vec2(44, 44), new Vec2(4, 44), 12);
                p.ArcTo(new Vec2(4, 44), new Vec2(4, 4), 12); p.ArcTo(new Vec2(4, 4), new Vec2(44, 4), 12); p.ClosePath();
                p.FillColor = black; p.Fill();
            });
            r.Put("arcTo", Red(rounded, 5, 5) + " " + Channel(24, 24, 0));
            rounded.Destroy();
            // curves: a quadratic's apex and a cubic's middle are on the stroke
            var curves = Doc(p =>
            {
                p.BeginPath();
                p.MoveTo(new Vec2(4, 20)); p.QuadraticCurveTo(new Vec2(24, 0), new Vec2(44, 20));
                p.MoveTo(new Vec2(4, 44)); p.BezierCurveTo(new Vec2(4, 28), new Vec2(44, 28), new Vec2(44, 44));
                p.LineWidth = 3; p.StrokeColor = black; p.Stroke();
            });
            r.Put("curves", Red(curves, 24, 10) + " " + Channel(24, 32, 0));
            curves.Destroy();
            // the element's box clips: a circle around its corner shows inside, not outside
            var clipped = Doc(p => { p.BeginPath(); p.Arc(new Vec2(48, 48), 14, 0, 360); p.FillColor = new Color(0, 0, 1, 1); p.Fill(); });
            clipped.Render(rgba, size, size);
            int inside = ((8 + 44) * size + 8 + 44) * 4, outside = ((8 + 52) * size + 8 + 52) * 4;
            r.Put("clip", rgba[inside + 2] + " " + rgba[inside] + " " + rgba[outside + 2] + " " + rgba[outside]);
            // Fill and then Stroke draw the same path: the fill inside, the stroke on its edge
            var kept = Doc(p =>
            {
                p.BeginPath(); p.MoveTo(new Vec2(8, 8)); p.LineTo(new Vec2(40, 8)); p.LineTo(new Vec2(40, 40)); p.LineTo(new Vec2(8, 40)); p.ClosePath();
                p.FillColor = new Color(1, 0, 0, 1); p.Fill();
                p.LineWidth = 4; p.StrokeColor = new Color(0, 0, 1, 1); p.Stroke();
            });
            Red(kept, 24, 24);
            r.Put("kept", Channel(24, 24, 0) + " " + Channel(24, 24, 2) + " " + Channel(24, 8, 0) + " " + Channel(24, 8, 2));
            kept.Destroy();
            // repainting paths every frame allocates nothing
            var every = Doc(p =>
            {
                p.BeginPath();
                p.MoveTo(new Vec2(2, 2)); p.LineTo(new Vec2(40, 6)); p.Arc(new Vec2(24, 24), 10, 0, 270); p.ArcTo(new Vec2(40, 40), new Vec2(4, 40), 6);
                p.QuadraticCurveTo(new Vec2(4, 20), new Vec2(10, 10)); p.BezierCurveTo(new Vec2(20, 4), new Vec2(30, 30), new Vec2(40, 20)); p.ClosePath();
                p.Fill(FillRule.OddEven); p.LineJoin = LineJoin.Round; p.LineCap = LineCap.Round; p.MiterLimit = 4; p.Stroke();
            });
            r.Put("bytes", BytesPerFrame(every, rgba, size).ToString(CultureInfo.InvariantCulture));
            every.Destroy();
            clipped.Destroy();
        });

        // a paint that draws what it drew before: a handler that draws nothing, a path and a text, a mesh fan of the minimap kind
        [UnmanagedCallersOnly]
        public static int UiPaintAllocations(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const int size = 64;
            var rgba = new byte[size * size * 4];
            Document Doc(Action<PaintContext>? paint)
            {
                var doc = new Document(size, size);
                var box = new Element();
                box.Style.Position = Position.Absolute;
                box.Style.Width = 48;
                box.Style.Height = 48;
                if (paint != null) box.Paint += paint;
                doc.Root.Add(box);
                doc.Update();
                return doc;
            }
            var plain = Doc(null);
            if (!plain.Render(rgba, size, size)) { r.Put("device", "none"); plain.Destroy(); return; }
            r.Put("device", "yes");
            r.Put("render", BytesPerFrame(plain, rgba, size).ToString(CultureInfo.InvariantCulture));
            plain.Destroy();
            var quiet = Doc(c => { });
            r.Put("dispatch", BytesPerFrame(quiet, rgba, size).ToString(CultureInfo.InvariantCulture));
            quiet.Destroy();
            var path = Doc(c =>
            {
                var p = c.Painter;
                p.BeginPath();
                p.MoveTo(new Vec2(2, 2));
                p.LineTo(new Vec2(40, 6));
                p.Arc(new Vec2(24, 24), 10, Angle.FromDegrees(0), Angle.FromDegrees(270));
                p.ClosePath();
                p.Fill();
                p.Stroke();
                p.DrawText("N", new Vec2(4, 30), new Color(1, 1, 1, 1));
            });
            r.Put("path", BytesPerFrame(path, rgba, size).ToString(CultureInfo.InvariantCulture));
            path.Destroy();
            int drawn = 0;
            var fan = Doc(c =>
            {
                const int rim = 32;
                var mesh = c.Allocate(rim + 1, rim * 3);
                var tint = new Color32(40, 200, 80, 255);
                mesh.SetNextVertex(new UiVertex { position = new Vec3(24, 24, UiVertex.NearZ), tint = tint });
                for (int i = 0; i < rim; ++i)
                {
                    float a = i * MathF.Tau / rim;
                    mesh.SetNextVertex(new UiVertex { position = new Vec3(24 + 20 * MathF.Cos(a), 24 + 20 * MathF.Sin(a), UiVertex.NearZ), tint = tint });
                }
                for (int i = 0; i < rim; ++i) { mesh.SetNextIndex((ushort)0); mesh.SetNextIndex((ushort)(1 + i)); mesh.SetNextIndex((ushort)(1 + (i + 1) % rim)); }
                ++drawn;
            });
            r.Put("mesh", BytesPerFrame(fan, rgba, size).ToString(CultureInfo.InvariantCulture));
            fan.Render(rgba, size, size);
            int centre = (24 * size + 24) * 4;
            r.Put("meshDrawn", (drawn > 0 && rgba[centre + 1] > 150 && rgba[centre] < 100).ToString());
            // two meshes in one paint, and a writer kept past its paint draws nothing and throws nothing
            MeshWriter? kept = null;
            var twice = Doc(c =>
            {
                for (int m = 0; m < 2; ++m)
                {
                    var w = c.Allocate(3, 3);
                    float x = m * 20;
                    w.SetNextVertex(new UiVertex { position = new Vec3(x + 2, 2, 0), tint = new Color32(255, 0, 0, 255) });
                    w.SetNextVertex(new UiVertex { position = new Vec3(x + 18, 2, 0), tint = new Color32(255, 0, 0, 255) });
                    w.SetNextVertex(new UiVertex { position = new Vec3(x + 2, 18, 0), tint = new Color32(255, 0, 0, 255) });
                    w.SetNextIndex((ushort)0); w.SetNextIndex((ushort)1); w.SetNextIndex((ushort)2);
                    kept = w;
                }
            });
            r.Put("twice", BytesPerFrame(twice, rgba, size).ToString(CultureInfo.InvariantCulture));
            twice.Render(rgba, size, size);
            int left = (5 * size + 5) * 4, right = (5 * size + 25) * 4;
            r.Put("twiceDrawn", (rgba[left] > 150 && rgba[right] > 150).ToString());
            bool keptQuiet = true;
            try { kept!.SetNextIndex((ushort)0); kept.SetNextVertex(default); } catch (Exception) { keptQuiet = false; }
            r.Put("keptQuiet", keptQuiet.ToString());
            twice.Destroy();
            fan.Destroy();

            // a writer element A kept from its paint, written during element B's paint after B allocated its own mesh: B's mesh draws unchanged
            var shared = new Document(size, size);
            MeshWriter? fromA = null;
            int bVertices = -1, bFaults = 0;
            var a = new Element();
            a.Style.Position = Position.Absolute; a.Style.Width = 20; a.Style.Height = 20;
            a.Paint += c =>
            {
                var w = c.Allocate(3, 3);
                w.SetNextVertex(new UiVertex { position = new Vec3(0, 0, 0), tint = new Color32(0, 0, 255, 255) });
                w.SetNextVertex(new UiVertex { position = new Vec3(4, 0, 0), tint = new Color32(0, 0, 255, 255) });
                w.SetNextVertex(new UiVertex { position = new Vec3(0, 4, 0), tint = new Color32(0, 0, 255, 255) });
                w.SetNextIndex((ushort)0); w.SetNextIndex((ushort)1); w.SetNextIndex((ushort)2);
                fromA ??= w;
            };
            var b = new Element();
            b.Style.Position = Position.Absolute; b.Style.Left = 30; b.Style.Top = 30; b.Style.Width = 20; b.Style.Height = 20;
            b.Paint += c =>
            {
                var mine = c.Allocate(3, 3);
                try { fromA?.SetNextVertex(new UiVertex { position = new Vec3(10, 10, 0), tint = new Color32(0, 0, 255, 255) }); } catch (Exception) { ++bFaults; }
                mine.SetNextVertex(new UiVertex { position = new Vec3(0, 0, 0), tint = new Color32(255, 0, 0, 255) });
                mine.SetNextVertex(new UiVertex { position = new Vec3(18, 0, 0), tint = new Color32(255, 0, 0, 255) });
                mine.SetNextVertex(new UiVertex { position = new Vec3(0, 18, 0), tint = new Color32(255, 0, 0, 255) });
                mine.SetNextIndex((ushort)0); mine.SetNextIndex((ushort)1); mine.SetNextIndex((ushort)2);
                bVertices = mine.VertexCount;
            };
            shared.Root.Add(a);
            shared.Root.Add(b);
            shared.Update();
            int staleWarnings = 0;
            Action<int, string, string> count = (severity, subsystem, text) => { if (subsystem == "ui" && text.Contains("MeshWriter was written after", StringComparison.Ordinal)) ++staleWarnings; };
            Log.Emitted += count;
            for (int frame = 0; frame < 3; ++frame) shared.Render(rgba, size, size);
            Log.Emitted -= count;
            r.Put("staleWarnings", staleWarnings.ToString(CultureInfo.InvariantCulture));
            int inB = (33 * size + 33) * 4;
            r.Put("aliasSafe", (rgba[inB] > 150 && rgba[inB + 2] < 100 && bVertices == 3 && bFaults == 0).ToString());
            // one huge mesh, then small ones: the element keeps no more than the kept size
            bool huge = true;
            Element? bigElement = null;
            var big = Doc(c =>
            {
                bigElement = c.Element;
                var w = c.Allocate(huge ? 100000 : 3, 3);
                huge = false;
                w.SetNextVertex(default); w.SetNextVertex(default); w.SetNextVertex(default);
                w.SetNextIndex((ushort)0); w.SetNextIndex((ushort)1); w.SetNextIndex((ushort)2);
            });
            for (int frame = 0; frame < 3; ++frame) big.Render(rgba, size, size);
            r.Put("keptBytes", PaintContext.KeptMeshBytes(bigElement!).ToString(CultureInfo.InvariantCulture));
            // Allocate with no paint running: the one writer that takes nothing, no byte, one warning in the process
            PaintContext? outside = null;
            var keeper = Doc(c => outside = c);
            keeper.Render(rgba, size, size);
            int outsideWarnings = 0;
            Action<int, string, string> countOutside = (severity, subsystem, text) => { if (subsystem == "ui" && text.Contains("outside a Paint handler", StringComparison.Ordinal)) ++outsideWarnings; };
            Log.Emitted += countOutside;
            var first = outside!.Allocate(3, 3);
            var beforeOutside = ThreadAllocations.StartEmpty();
            var second = outside.Allocate(3, 3);
            second.SetNextVertex(default);
            long outsideBytes = beforeOutside.Bytes;
            Log.Emitted -= countOutside;
            r.Put("outside", (ReferenceEquals(first, second) && outsideBytes == 0 && outsideWarnings == 1 && second.VertexCount == 0).ToString());
            keeper.Destroy();
            big.Destroy();
            shared.Destroy();
        });

        // navigation moves and submits through the trickle-down and bubble phases, StopPropagation and PreventDefault from C#
        [UnmanagedCallersOnly]
        public static int UiNavigation(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(200, 200);
            int clicks = 0;
            var panel = new Element { Name = "panel" };
            var a = new Button(() => clicks++) { Name = "a", Text = "A" };
            var b = new Button { Name = "b", Text = "B" };
            panel.Add(a);
            panel.Add(b);
            doc.Root.Add(panel);
            doc.Update();
            var order = new System.Collections.Generic.List<string>();
            panel.OnNavigationMove(e => order.Add("panel-trickle:" + e.Direction), trickleDown: true);
            panel.OnNavigationMove(e => order.Add("panel"));
            a.OnNavigationMove(e => order.Add("a"));
            a.Focus();
            a.Send(new NavigationMoveEvent(NavigationDirection.Down));
            r.Put("order", string.Join(" ", order));
            r.Put("moved", b.IsFocused + " " + a.IsFocused);
            order.Clear();
            Action<NavigationMoveEvent> keep = e => { e.StopPropagation(); e.PreventDefault(); };
            panel.OnNavigationMove(keep, trickleDown: true);
            b.Send(new NavigationMoveEvent(NavigationDirection.Up));
            r.Put("kept", b.IsFocused + " " + string.Join(" ", order));
            panel.OffNavigationMove(keep, trickleDown: true);
            order.Clear();
            doc.Key(Key.Up);
            r.Put("key", a.IsFocused + " " + string.Join(" ", order));
            var submits = new System.Collections.Generic.List<string>();
            panel.OnSubmit(e => submits.Add("panel-trickle"), trickleDown: true);
            a.OnSubmit(e => submits.Add("a"));
            a.Send(new SubmitEvent());
            r.Put("submit", clicks + " " + string.Join(" ", submits));
            Action<SubmitEvent> veto = e => e.PreventDefault();
            panel.OnSubmit(veto, trickleDown: true);
            doc.Key(Key.Enter);
            r.Put("vetoed", clicks.ToString());
            panel.OffSubmit(veto, trickleDown: true);
            doc.Key(Key.Space);
            r.Put("space", clicks.ToString());
            doc.Destroy();
        });

        // navigation cancels from C#: Escape and Element.Cancel trickle down and bubble, PreventDefault takes one, warmed dispatch allocates nothing
        [UnmanagedCallersOnly]
        public static int UiCancel(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(200, 200);
            var menu = new Element { Name = "menu" };
            var a = new Button { Name = "a", Text = "A" };
            menu.Add(a);
            doc.Root.Add(menu);
            doc.Update();
            var order = new System.Collections.Generic.List<string>();
            Action<CancelEvent> trickle = e => order.Add("menu-trickle:" + e.TrickleDown);
            Action<CancelEvent> bubble = e => order.Add("menu:" + e.TrickleDown);
            menu.OnCancel(trickle, trickleDown: true);
            menu.OnCancel(bubble);
            a.Focus();
            doc.Key(Key.Escape);
            r.Put("escape", string.Join(" ", order) + " " + a.IsFocused);
            order.Clear();
            bool untaken = a.Cancel();
            Action<CancelEvent> take = e => e.PreventDefault();
            a.OnCancel(take);
            bool taken = a.Cancel();
            using (var sent = new CancelEvent()) a.Send(sent);
            r.Put("taken", untaken + " " + taken + " " + order.Count);
            menu.OffCancel(trickle, trickleDown: true);
            menu.OffCancel(bubble);
            order.Clear();
            a.Cancel();
            r.Put("off", order.Count.ToString());
            int heard = 0, trickled = 0;
            Action<CancelEvent> count = e => { ++heard; e.PreventDefault(); };
            Action<CancelEvent> countTrickle = e => ++trickled;
            a.OffCancel(take);
            a.OnCancel(count);
            menu.OnCancel(countTrickle, trickleDown: true);
            for (int i = 0; i < 16; ++i) { doc.Key(Key.Escape); a.Cancel(); }
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 32; ++i) { doc.Key(Key.Escape); a.Cancel(); }
            long allocated = before.Bytes;
            r.Put("allocated", allocated + " " + heard + " " + trickled);
            // a disabled element still sends a cancel (Escape cannot: it never holds the focus)
            a.SetEnabled(false);
            heard = 0;
            r.Put("disabled", a.Cancel() + " " + heard);
            a.OffCancel(count);
            menu.OffCancel(countTrickle, trickleDown: true);
            doc.Destroy();
        });

        // the safe rectangle from C#: insets set and read back, the number pad kept inside, sanitised members, the reset
        [UnmanagedCallersOnly]
        public static int UiSafeInsets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(400, 300);
            var field = new NumberField();
            field.Style.Position = Position.Absolute; field.Style.Right = 0; field.Style.Bottom = 0; field.Style.Width = 100;
            doc.Root.Add(field);
            doc.SafeInsets = new Insets(40, 0, 40, 20);
            var safe = doc.SafeRect;
            r.Put("rect", $"{safe.x} {safe.y} {safe.width} {safe.height} {doc.SafeInsets}");
            doc.Update();
            field.Focus();
            doc.Update();
            doc.Update();
            var pad = doc.Root.Find(className: "jage-number-pad");
            var p = pad?.WorldBound ?? default;
            r.Put("pad", (pad != null && p.x >= safe.x - 0.5f && p.y >= safe.y - 0.5f && p.x + p.width <= safe.x + safe.width + 0.5f && p.y + p.height <= safe.y + safe.height + 0.5f).ToString());
            doc.SafeInsets = new Insets(-5, float.NaN, float.PositiveInfinity, 10);
            r.Put("clean", doc.SafeInsets.ToString());
            doc.ResetSafeInsets();
            safe = doc.SafeRect;
            r.Put("reset", $"{safe.x} {safe.y} {safe.width} {safe.height} {doc.SafeInsets == Insets.Zero}");
            doc.Destroy();
        });

        // a list that follows its ScrollView names it, its ScrollOffset moves the view; a self-scrolling list names none; an ItemCount over the extent limit is refused
        [UnmanagedCallersOnly]
        public static int UiListView(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(400, 600);
            var view = new ScrollView();
            view.Style.Height = 300; view.Style.Width = 300;
            var list = new ListView { FixedRowHeight = 20, ItemCount = 1000 };
            view.Add(list);
            var own = new ListView { FixedRowHeight = 20, ItemCount = 1000 };
            own.Style.Height = 200;
            doc.Root.Add(view);
            doc.Root.Add(own);
            for (int i = 0; i < 4; ++i) doc.Update();
            r.Put("views", (list.ScrollView == view) + " " + list.FollowsScrollView + " " + (own.ScrollView == null) + " " + own.FollowsScrollView);
            list.ScrollOffset = new Vec2(30, 5000);
            for (int i = 0; i < 4; ++i) doc.Update();
            r.Put("offset", list.ScrollOffset.x + " " + list.ScrollOffset.y + " " + view.ScrollOffset.y);
            list.ScrollOffset = new Vec2(0, 1e9f);
            for (int i = 0; i < 4; ++i) doc.Update();
            r.Put("clamped", list.ScrollOffset.y.ToString(System.Globalization.CultureInfo.InvariantCulture));
            list.ItemCount = 419431;
            r.Put("refused", list.ItemCount.ToString());
            doc.Destroy();
        });

        // Element.Schedule on the UI frame tick: Every, StartingIn, Until, Pause and Resume, ExecuteLater; nothing runs out of a document
        [UnmanagedCallersOnly]
        public static int UiScheduler(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(100, 100);
            var chip = new Label("x");
            int every = 0, later = 0, until = 0;
            var repeating = chip.Schedule.Execute(() => every++).Every(250);
            var delayed = chip.Schedule.Execute(() => later++).StartingIn(100);
            var stopping = chip.Schedule.Execute(() => until++).Every(10).Until(() => until >= 3);
            void Step(int frames) { for (int i = 0; i < frames; ++i) Services.EndFrame(0.0625f); }
            Services.EndFrame(0.125f);
            r.Put("detached", every + " " + later + " " + until);
            doc.Root.Add(chip);
            Step(5);
            r.Put("ran", every + " " + later + " " + until + " " + repeating.IsActive + " " + delayed.IsActive + " " + stopping.IsActive);
            repeating.Pause();
            Step(8);
            string paused = every.ToString();
            repeating.Resume();
            Step(1);
            r.Put("paused", paused + " " + every);
            delayed.ExecuteLater(100);
            Step(1);
            string early = later.ToString();
            Step(1);
            r.Put("later", early + " " + later + " " + delayed.IsActive);
            repeating.Pause();
            doc.Destroy();
        });

        // a press on a button stays with it: the row's pointer-down handler hears a press on the
        // row and on a disabled button only; the repeating button acts on the press, the plain one on the release
        [UnmanagedCallersOnly]
        public static int UiPress(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(300, 100);
            var row = new Element();
            row.Style.FlexDirection = FlexDirection.Row;
            row.Style.Height = 40;
            int picked = 0, clicked = 0, repeated = 0;
            row.OnPointerDown(_ => picked++);
            var plain = new Button { Text = "<<" };
            plain.Clicked += () => clicked++;
            var repeat = new Button { Text = "<" };
            repeat.Repeat = new ClickRepeat(() => repeated++, 400, 100);
            var off = new Button { Text = ">" };
            off.SetEnabled(false);
            foreach (var b in new[] { plain, repeat, off }) { b.Style.Width = 50; b.Style.Height = 40; row.Add(b); }
            doc.Root.Add(row);
            doc.Update();
            void Press(float x)
            {
                doc.Pointer(Abi.JAGE_UI_POINTER_DOWN, new Vec2(x, 20));
                doc.Pointer(Abi.JAGE_UI_POINTER_UP, new Vec2(x, 20));
            }
            Press(25);
            Press(75);
            Press(125);
            Press(250);
            r.Put("press", picked + " " + clicked + " " + repeated);
            doc.Destroy();
        });

        // resolved padding and margin, geometry changes with the old and new rect, and the cap on a handler that resizes every time
        [UnmanagedCallersOnly]
        public static int UiGeometry(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var doc = new Document(400, 300);
            var overlay = new Element();
            overlay.Style.PaddingLeft = 10;
            overlay.Style.PaddingRight = 20;
            overlay.Style.PaddingTop = 5;
            overlay.Style.PaddingBottom = 15;
            var window = new Element();
            window.Style.Width = 200;
            window.Style.Height = 100;
            window.Style.MarginLeft = Length.Percent(10);
            window.Style.MarginTop = 4;
            window.Style.MarginRight = Length.Auto;
            var seen = new System.Collections.Generic.List<string>();
            overlay.OnGeometryChanged(e => seen.Add($"overlay {e.OldRect.width}x{e.OldRect.height} {e.NewRect.width}x{e.NewRect.height}"));
            window.OnGeometryChanged(e => seen.Add($"window {e.OldRect.x},{e.OldRect.y} {e.NewRect.x},{e.NewRect.y}"));
            overlay.Add(window);
            doc.Root.Add(overlay);
            doc.Update();
            var s = overlay.ComputedStyle;
            r.Put("padding", s.PaddingTop + " " + s.PaddingRight + " " + s.PaddingBottom + " " + s.PaddingLeft);
            var w = window.ComputedStyle;
            r.Put("margin", w.MarginTop + " " + w.MarginRight + " " + w.MarginBottom + " " + w.MarginLeft);
            r.Put("geometry", string.Join(" | ", seen));
            seen.Clear();
            doc.Update();
            r.Put("quiet", seen.Count.ToString());
            int grown = 0;
            window.OnGeometryChanged(e => { ++grown; window.Style.Width = e.NewRect.width + 1; });
            window.Style.Width = 210;
            doc.Update();
            r.Put("capped", grown.ToString());
            doc.Destroy();
        });

        // TextureFormat.RG16 is RG8 (two raw bytes a texel, blue 0 and alpha 1 in the engine), a camera's fixed aspect, a sky set from code
        [UnmanagedCallersOnly]
        public static int LookBasics(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var t = new RuntimeTexture(2, 1, TextureFormat.RG8, false, true);
            t.SetPixelDataBottomUp(new byte[] { 10, 20, 30, 40 });
            var p = t.GetPixels32();
            r.Put("rg", $"{t.Format} {p[0].r} {p[0].g} {p[0].b} {p[0].a} {p[1].r} {p[1].g}");
            var raw = t.GetRawTextureData<byte>();
            r.Put("raw", $"{raw.Length} {raw[2]} {raw[3]}");
            t.Destroy();
            var cam = r.World.Create<Camera>();
            r.World.Get<Camera>(cam).aspect = 2.5f;
            r.Put("aspect", Cameras.Aspect(r.World, cam).ToString(CultureInfo.InvariantCulture));
            var lens = r.World.Create<Camera, Camera2D>();
            ref var grid = ref r.World.Get<Camera2D>(lens);
            grid.reference_width = 160;
            grid.reference_height = 80;
            grid.pixels_per_unit = 8;
            var center = Cameras.ViewportToWorldPoint(r.World, lens, new Vec3(1, 0, 0));
            r.Put("grid", $"{Cameras.Aspect(r.World, lens) == 2} {center.x == 10} {center.y == 5}");
            var sky = new Material("JAGE/PhysicalSky");
            Environments.SetSkybox(r.World, sky);
            r.Put("sky", (Environments.Skybox(r.World)?.Id == sky.Id).ToString());
        });

        [UnmanagedCallersOnly]
        public static int CameraRigCalls(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var camera = r.World.Create<VirtualCamera, CameraImpulse>();
            r.Put("state", Cameras.SetState(r.World, "combat").ToString());
            var shot = r.World.Create<Camera>();
            r.Put("cut", $"{Cameras.Cut(r.World, shot)} {Cameras.Cut(r.World, shot)} {r.World.Read<Camera>(shot).history_epoch} {Cameras.Cut(r.World, camera)}");
            r.Put("impulse", Cameras.Impulse(r.World, camera, new Vec3(1, 0, 0), new Vec3(0, 2, 0), 0.1, 19).ToString());
            r.Put("invalid", Cameras.Impulse(r.World, camera, new Vec3(1, 0, 0), new Vec3(0, 2, 0), -1, 19).ToString());
        });

        // A coast game's sea depth map: Unity's R8, one byte a texel, samples as (r, 0, 0, 1)
        [UnmanagedCallersOnly]
        public static int OneChannel(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var t = new RuntimeTexture(2, 1, TextureFormat.R8, false, true);
            t.SetPixelDataBottomUp(new byte[] { 10, 20 });
            var p = t.GetPixels32();
            r.Put("r8", $"{t.Format} {p[0].r} {p[0].g} {p[0].b} {p[0].a} {p[1].r}");
            var raw = t.GetRawTextureData<byte>();
            r.Put("raw", $"{raw.Length} {raw[0]} {raw[1]}");
            var height = new RuntimeTexture(2, 2, TextureFormat.R16, false);
            height.SetPixelDataBottomUp(new ushort[] { 1, 2, 3, 4 });
            var words = height.GetRawTextureData<ushort>();
            words[1] = 257;
            words[2] = 511;
            height.Apply(1, 1, 1, 1);
            bool exact = height.GetPixel(1, 1).r == 257f / 65535f && height.GetPixel(0, 0).r == 3f / 65535f;
            bool loaded = t.LoadImage(height.EncodeToTexture());
            r.Put("height", $"{exact} {loaded} {t.Format} {t.GetRawTextureData<ushort>()[1]}");
            var target = new RenderTexture(2, 1, TextureFormat.RG16Float);
            var pair = new RuntimeTexture(2, 1, TextureFormat.RG16Float, false);
            bool read = TextureDraw.Clear(target, new Color(-0.25f, 2f, 1f, 1f)) && pair.ReadPixels(target, 0, 0, 2, 1);
            var c = pair.GetPixel(1, 0);
            r.Put("pair", $"{target.Format} {read} {c.r == -0.25f && c.g == 2f && c.b == 0 && c.a == 1}");
            target.Destroy();
            pair.Destroy();
            height.Destroy();
            t.Destroy();
        });

        private static string F(float v) => (Math.Round(v, 4) + 0.0).ToString("F4", CultureInfo.InvariantCulture);
        private static string F(Vec3 v) => F(v.x) + " " + F(v.y) + " " + F(v.z);

        // A ship's heel: the damped follow free, speed capped, held at the target from either side, a zero step, the angle the shorter way round, and Approximately
        [UnmanagedCallersOnly]
        public static int SmoothDamp(byte* utf8, int length) => Call(utf8, length, r =>
        {
            float v = 0;
            float x = Maths.SmoothDamp(0, 10, ref v, 0.3f, float.PositiveInfinity, 0.02f);
            r.Put("free", F(x) + " " + F(v));
            v = 0;
            x = Maths.SmoothDamp(0, 10, ref v, 0.3f, 4f, 0.02f);
            r.Put("capped", F(x) + " " + F(v));
            v = 50;
            x = Maths.SmoothDamp(9.99f, 10, ref v, 0.3f, float.PositiveInfinity, 0.02f);
            r.Put("guard", F(x) + " " + F(v));
            v = 0;
            x = Maths.SmoothDampAngle(350, 10, ref v, 0.3f, float.PositiveInfinity, 0.02f);
            r.Put("angle", F(x) + " " + F(v));
            v = -50;
            x = Maths.SmoothDamp(10.01f, 10, ref v, 0.3f, float.PositiveInfinity, 0.02f);
            r.Put("guard_below", F(x) + " " + F(v));
            v = 2;
            x = Maths.SmoothDamp(3, 10, ref v, 0.3f, 4f, 0f);
            r.Put("still", F(x) + " " + F(v));
            r.Put("ranges", $"{Maths.Wrap(5, 3, 3)} {Maths.Wrap(5, 7, 3)} {Maths.Wrap(-1, 0, 3)} {Maths.Wrap(int.MaxValue, int.MinValue, int.MaxValue)} {F(Maths.Wrap(5f, 2f, 2f))} {F(Maths.Repeat(1.5f, 0f))} {F(Maths.PingPong(1.5f, 0f))} {F(Maths.Repeat(-0.5f, 2f))} {F(Maths.Repeat(-1e-9f, 2f))} {F(Maths.Repeat(0.9f, 0.1f))} {F(Maths.PingPong(3f, 2f))} {F(Maths.PingPong(-0.5f, 2f))} {F(Maths.PingPong(0.7f, 2f))}");
            r.Put("approximately", $"{Maths.Approximately(1f, 1.0000001f)} {Maths.Approximately(1f, 1.00001f)} {Maths.Approximately(0f, 5e-7f)} {Maths.Approximately(0f, 2e-6f)} {Maths.Approximately(1e6f, 1000000.25f)} {Maths.Approximately(1e6f, 1000000.5f)}");
        });

        // a vector through a turned, scaled transform and back
        [UnmanagedCallersOnly]
        public static int TransformVector(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var e = w.Create();
            float h = MathF.Sqrt(0.5f);
            w.Set(e, new Transform { position = new Vec3(5, 0, 0), rotation = new Quat(0, h, 0, h), scale = new Vec3(2, 2, 2) });
            var there = Transforms.Composed(w, e).MultiplyVector(new Vec3(1, 0, 0));
            r.Put("there", F(there));
            r.Put("back", F(Transforms.Composed(w, e).Inverse.MultiplyVector(there)));
        });

        // a renderer's mesh bounds in its own space
        [UnmanagedCallersOnly]
        public static int LocalBounds(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var mesh = new Mesh("hull");
            mesh.SetVertices(new[] { new Vec3(-1, 0, 2), new Vec3(3, 1, 0), new Vec3(0, -2, 1) });
            mesh.SetTriangles(new[] { 0, 1, 2 });
            mesh.RecalculateBounds();
            var e = w.Create();
            w.Set(e, new Transform { rotation = new Quat(0, 0, 0, 1), scale = new Vec3(3, 3, 3) });
            w.Set(e, new MeshRenderer { mesh = mesh });
            var b = Renderers.LocalBounds(w, e);
            r.Put("bounds", F(b.center) + " " + F(b.Size));
            r.Put("none", F(Renderers.LocalBounds(w, w.Create()).Size));
            mesh.Destroy();
        });

        // a packed vertex stream through the surface: the bytes as given, two submeshes, the release
        private struct PackedVertex { public Vec3 Position; public uint Normal; public uint Color; }
        [UnmanagedCallersOnly]
        public static int PackedMesh(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mesh = new Mesh("packed");
            mesh.SetVertexBufferParams(3, new VertexLayout(VertexAttribute.Position, VertexFormat.Float32, 3), new VertexLayout(VertexAttribute.Normal, VertexFormat.SNorm8, 4), new VertexLayout(VertexAttribute.Color, VertexFormat.UNorm8, 4));
            var vertices = new[]
            {
                new PackedVertex { Position = new Vec3(0, 0, 1), Normal = 0x7F7F0000u, Color = 0xFFFFFFFFu },
                new PackedVertex { Position = new Vec3(1, 0, 2), Normal = 0x7F7F0000u, Color = 0xFFFFFFFFu },
                new PackedVertex { Position = new Vec3(0, 1, 3), Normal = 0x7F7F0000u, Color = 0xFFFFFFFFu },
            };
            mesh.SetVertexBufferData(vertices, 0, 0, 3);
            mesh.SubMeshCount = 2;
            mesh.SetTriangles(new[] { 0, 1, 2 }, 0, false);
            mesh.SetTriangles(new[] { 0, 2, 1 }, 1, false);
            mesh.RecalculateBounds();
            var b = mesh.Bounds;
            r.Put("packed", mesh.IsPacked + " " + mesh.VertexCount + " " + mesh.SubMeshCount + " " + mesh.GetIndexCount(1) + " " + mesh.Vertices.Length);
            r.Put("bounds", $"{b.Min.z} {b.Max.z}");
            r.Put("ids", mesh.Id + " " + mesh.SubMeshId(0).id + " " + mesh.SubMeshId(1).id);
            bool kept = mesh.IsReadable;
            mesh.UploadMeshData(true);
            r.Put("readable", kept + " " + mesh.IsReadable);
            // a draw without a renderer is no call and no fault
            Graphics.DrawMesh(new DrawParams(null), mesh, 1, Mat4.Identity);
            using var buffer = new GraphicsBuffer(4, 16);
            // a count below 1 never reaches the engine as a huge unsigned one
            bool refused = false;
            try { using var negative = new GraphicsBuffer(-1, 16); } catch (ArgumentOutOfRangeException) { refused = true; }
            r.Put("buffer", buffer.IsValid + " " + buffer.SetData<uint>(new uint[4]) + " " + refused);
            mesh.Destroy();
        });

        // A coast game's terrain chunks: UploadMeshData(true) ends the code's reads of a runtime mesh, (false) keeps them
        [UnmanagedCallersOnly]
        public static int UploadMeshData(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var mesh = new Mesh("chunk");
            mesh.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(1, 0, 0), new Vec3(0, 1, 0) });
            mesh.SetTriangles(new[] { 0, 1, 2 });
            mesh.UploadMeshData(false);
            bool kept = mesh.IsReadable;
            mesh.UploadMeshData(true);
            r.Put("readable", kept + " " + mesh.IsReadable + " " + mesh.VertexCount);
            mesh.Destroy();
        });

        // GetRawTextureData: rows bottom-up, a live view that Apply uploads and pixel writes keep current
        [UnmanagedCallersOnly]
        public static int RawTexture(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var t = new RuntimeTexture(2, 2);
            var top = new Color32(10, 0, 0, 255);
            var bottom = new Color32(20, 0, 0, 255);
            t.SetPixels32(new[] { top, top, bottom, bottom });
            var raw = t.GetRawTextureData<Color32>();
            r.Put("order", raw.Length + " " + raw[0].r + " " + raw[2].r);
            raw[1] = new Color32(30, 0, 0, 255);
            t.Apply();
            r.Put("applied", t.GetPixels32()[3].r.ToString());
            t.SetPixel(0, 0, new Color(0, 1, 0, 1));
            r.Put("written", t.GetRawTextureData<Color32>()[2].g.ToString());
            // a block apply writes its rows of the view back and hands out a completion; a block clipped to nothing is done without an error
            t.GetRawTextureData<Color32>()[0] = new Color32(40, 0, 0, 255);
            TextureUpload block = t.ApplyAsync(0, 1, 2, 1);
            TextureUpload none = t.ApplyAsync(5, 5, 1, 1);
            r.Put("block", t.GetPixels32()[2].r + " " + block.HasError + " " + block.IsDone + " " + none.HasError + " " + none.IsDone);
            var view = raw.Reinterpret<byte>();
            bool resized = t.Resize(4, 4);
            var fresh = t.GetRawTextureData<byte>();
            bool live = fresh.IsCreated;
            t.Destroy();
            r.Put("lifetime", $"{resized} {view.IsCreated} {live} {fresh.IsCreated}");
        });

        [UnmanagedCallersOnly]
        public static int GraphFind(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var clay = Shader.Find("Surfaces/Clay");
            r.Put("name", clay?.Name ?? "");
            if (clay != null)
            {
                var m = new Material(clay);
                m.SetFloat("_Level", 0.75f);
                r.Put("graph", ReferenceEquals(m.Shader, clay) + " " + clay.HasError + " " + m.GetFloat("_Level").ToString(CultureInfo.InvariantCulture));
                m.Destroy();
            }
            r.Put("bare", (Shader.Find("Chalk")?.Name ?? "") + (Shader.Find("Chalk")?.Name ?? ""));
            r.Put("missing", (Shader.Find("Surfaces/Clai") == null && Shader.Find("Surfaces/Clai") == null).ToString());
        });

        // Shader.Find: a URP name, a material made of it names its shader, a miss is null
        [UnmanagedCallersOnly]
        public static int ShaderFind(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var lit = Shader.Find("Universal Render Pipeline/Lit");
            r.Put("lit", lit?.Name + " " + ReferenceEquals(lit, Shader.Find("Universal Render Pipeline/Lit")));
            r.Put("missing", (Shader.Find("No/Such Shader") == null).ToString());
            var m = new Material(lit!);
            r.Put("material", m.Shader?.Name + " " + ReferenceEquals(m.Shader, lit));
            r.Put("compiles", lit!.HasError + " " + (lit.Error ?? ""));
            m.Destroy();
        });

        // An asset material read without a renderer, and a mesh rebuilt every frame in place allocates nothing
        [UnmanagedCallersOnly]
        public static int MaterialAssets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var glass = Material.Of(global::Jage.Assets.FindPath("mats/Glass.material.json").id)!;
            r.Put("glass", glass.GetFloat("_Smoothness").ToString(CultureInfo.InvariantCulture));
            var mesh = new Mesh();
            var vertices = new System.Collections.Generic.List<Vec3> { new(0, 0, 1), new(1, 0, 1), new(0, 1, 1) };
            var triangles = new System.Collections.Generic.List<int> { 0, 1, 2 };
            for (int i = 0; i < 100; ++i) { mesh.SetVertices(vertices); mesh.SetTriangles(triangles, 0); }
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 300; ++i) { mesh.SetVertices(vertices); mesh.SetTriangles(triangles, 0); }
            long bytes = before.Bytes;
            r.Put("mesh", bytes + " " + mesh.Vertices[0].z.ToString(CultureInfo.InvariantCulture) + " " + string.Join(",", mesh.GetTriangles(0)));
            mesh.Destroy();
        });

        // A coast game's ground layers: a texture asset a data asset names, set as a global and on a runtime material
        [UnmanagedCallersOnly]
        public static int AssetTextureGlobal(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var sand = RuntimeTexture.FromAsset(global::Jage.Assets.FindPath("tex/Sand.png"))!;
            ShaderGlobals.SetTexture("_PtSandMap", sand);
            var m = new Material(Shader.Find("Universal Render Pipeline/Lit")!);
            m.SetTexture("_BaseMap", sand);
            r.Put("material", m.Id.ToString(CultureInfo.InvariantCulture));
        });

        // A coast game's look: RenderSettings and Light in gamma space onto linear components, a code-made grade profile
        [UnmanagedCallersOnly]
        public static int LookLighting(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var env = Environments.Of(w);
            bool giDefault = env.DynamicGi;
            env.DynamicGi = true;
            bool giTrueManaged = env.DynamicGi;
            bool giTrueNative = w.Read<Jage.Components.Environment>(Environments.Entity(w)).dynamic_gi;
            env.DynamicGi = false;
            bool giFalseManaged = env.DynamicGi;
            bool giFalseNative = w.Read<Jage.Components.Environment>(Environments.Entity(w)).dynamic_gi;
            env.DynamicGi = true;
            r.Put("dynamic_gi", $"{giDefault} {giTrueManaged} {giTrueNative} {giFalseManaged} {giFalseNative}");
            env.AmbientMode = Jage.Components.AmbientMode.Trilight;
            env.FogColor = new Color(0.5f, 0.5f, 0.5f, 1);
            env.FogStart = 40;
            var held = w.Read<Jage.Components.Environment>(Environments.Entity(w));
            r.Put("env", held.ambient_mode + " " + held.fog_color.r.ToString("F4", CultureInfo.InvariantCulture) + " " + env.FogColor.r.ToString("F4", CultureInfo.InvariantCulture) + " " + held.fog_start.ToString(CultureInfo.InvariantCulture));
            var sun = w.Create<Jage.Components.Light>();
            var light = Lights.Of(w, sun);
            light.ColorTemperature = 4000;
            r.Put("kelvin", light.UseColorTemperature + " " + w.Read<Jage.Components.Light>(sun).color_temperature.ToString(CultureInfo.InvariantCulture));
            light.UseColorTemperature = true;
            light.ShadowStrength = 0.55f;
            bool fillDefault = light.UseMainLightShadow;
            light.UseMainLightShadow = true;
            bool fillTrueManaged = light.UseMainLightShadow;
            bool fillTrueNative = w.Read<Jage.Components.Light>(sun).use_main_light_shadow;
            light.UseMainLightShadow = false;
            bool fillFalseManaged = light.UseMainLightShadow;
            bool fillFalseNative = w.Read<Jage.Components.Light>(sun).use_main_light_shadow;
            light.UseMainLightShadow = true;
            r.Put("fill_shadow", $"{fillDefault} {fillTrueManaged} {fillTrueNative} {fillFalseManaged} {fillFalseNative}");
            float angleDefault = light.SourceAngle;
            float radiusDefault = light.SourceRadius;
            light.SourceAngle = 2.5f;
            light.SourceRadius = 0.35f;
            var penLight = w.Read<Jage.Components.Light>(sun);
            r.Put("penumbra", $"{angleDefault.ToString("F2", CultureInfo.InvariantCulture)} {radiusDefault.ToString("F2", CultureInfo.InvariantCulture)} {light.SourceAngle.ToString("F2", CultureInfo.InvariantCulture)} {penLight.source_angle.ToString("F2", CultureInfo.InvariantCulture)} {light.SourceRadius.ToString("F2", CultureInfo.InvariantCulture)} {penLight.source_radius.ToString("F2", CultureInfo.InvariantCulture)}");
            var l = w.Read<Jage.Components.Light>(sun);
            r.Put("light", l.color_temperature.ToString(CultureInfo.InvariantCulture) + " " + l.shadow_strength.ToString("F2", CultureInfo.InvariantCulture));
            var profile = new VolumeProfile();
            var colour = profile.Add<ColorAdjustments>(true);
            colour.Saturation.Override(-20);
            var grade = w.Create<Jage.Components.Volume>();
            Volumes.SetPriority(w, grade, 10);
            Volumes.SetProfile(w, grade, profile);
            var v = w.Read<Jage.Components.Volume>(grade);
            r.Put("volume", v.global + " " + v.weight.ToString(CultureInfo.InvariantCulture) + " " + (v.profile.id == profile.Id) + " " + colour.Saturation.Value.ToString(CultureInfo.InvariantCulture) + " " + colour.Contrast.Overrides);
            var occlusion = profile.Add<AmbientOcclusion>(true);
            r.Put("occlusion", occlusion.Intensity.Value.ToString(CultureInfo.InvariantCulture) + " " + occlusion.Radius.Value.ToString(CultureInfo.InvariantCulture) + " " + occlusion.Intensity.Overrides);
            var metering = profile.Add<Jage.Rendering.Exposure>(true);
            var exposure = new StringBuilder();
            foreach (var param in new[] { metering.Compensation, metering.MinEv100, metering.MaxEv100, metering.AdaptBrighter, metering.AdaptDarker, metering.LowPercent, metering.HighPercent, metering.SkyWeight })
                exposure.Append(param.Value.ToString(CultureInfo.InvariantCulture)).Append(' ');
            r.Put("exposure", exposure.Append(metering.SkyWeight.Overrides).ToString());
        });

        // A coast game's sea capture: a two-channel field keeps red and green, a readback is RGBA8 bottom-up, its PNG reads back the same
        [UnmanagedCallersOnly]
        public static int CaptureTexels(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var field = new RuntimeTexture(2, 2, TextureFormat.RG8, false, true);
            field.SetPixelDataBottomUp(new byte[] { 10, 20, 30, 40, 50, 60, 70, 80 });
            r.Put("format", field.Format.ToString());
            r.Put("raw", string.Join(" ", field.GetRawTextureData<byte>().AsSpan().ToArray()));
            var read = Readback.Read(field);
            var bytes = read.GetData<byte>().AsSpan().ToArray();
            r.Put("readback", read.HasError + " " + string.Join(" ", bytes));
            var png = new RuntimeTexture(1, 1, TextureFormat.RGBA8, false, true);
            png.LoadImage(Images.EncodePngBottomUp(bytes, 2, 2));
            r.Put("png", string.Join(" ", MemoryMarshal.AsBytes(png.GetPixels32BottomUp().AsSpan()).ToArray()));
            field.Destroy();
            png.Destroy();
        });

        // a group stopped through the surface, the other group on its bus kept; then an engine reset with the objects kept
        [UnmanagedCallersOnly]
        public static int AudioStopGroup(byte* utf8, int length) => Call(utf8, length, r =>
        {
            AudioEngine.Reset();
            var bus = new Bus { id = "svc-stop", parent = new Bus { id = "master" } };
            var clip = AudioClip.Create("svc-stop", 4800, 1, 48000, false);
            var data = new float[4800];
            for (int i = 0; i < data.Length; i++) data[i] = MathF.Sin(i * 0.05f) * 0.2f;
            clip.SetData(data, 0);
            SoundGroup Make(string id) => new SoundGroup { id = id, bus = bus, loop = true, spatial = SpatialMode.TwoD, occludable = false, variations = new[] { new SoundGroup.Variation { clip = clip } } };
            var a = Make("svc/stop-a");
            var b = Make("svc/stop-b");
            var never = Make("svc/stop-never");
            var director = AudioDirector.EnsureExists();
            director.Play(a);
            director.Play(a);
            director.Play(b);
            director.Play(b);
            AudioEngine.Frame(0.02);
            r.Put("stopped", director.StopGroup(a));
            r.Put("a", director.ActiveVoiceCount(a));
            r.Put("b", director.ActiveVoiceCount(b));
            r.Put("none", director.StopGroup(null));
            r.Put("never", director.StopGroup(never));
            director.Play(a);
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 1000; i++) director.StopGroup(a);
            long bytes = before.Bytes;  // read before Put boxes the difference
            r.Put("alloc", bytes);
            // the reset: a new group object takes the engine index A held, A and the bus objects are kept
            AudioEngine.Reset();
            var c = Make("svc/stop-c");
            director.Play(c);
            r.Put("stale", director.StopGroup(a));
            r.Put("c_kept", director.ActiveVoiceCount(c));
            director.Play(a);
            r.Put("a_again", director.ActiveVoiceCount(a));
            r.Put("c_still", director.ActiveVoiceCount(c));
            var held = AudioClip.Create("svc-stop-clip", 96000, 1, 48000, false);
            held.SetData(new float[96000], 0);
            AudioSources.PlayClipAtPoint(held, default);
        });

        // Property blocks (value semantics, entity-owned), material render queue reads, render texture resize/release, bilinear blit, JPEG encode and screen capture
        [UnmanagedCallersOnly]
        public static int RenderOverridesAndCapture(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var e = r.World.Create<Transform, MeshRenderer>();
            var e2 = r.World.Create<Transform, MeshRenderer>();
            var block = new PropertyBlock();
            int colorId = ShaderGlobals.Id("_Color");
            block.SetColor(colorId, new Color(0.9f, 0.1f, 0.1f, 1f));
            block.SetFloat("_Smoothness", 0.6f);
            block.SetInt("_Mode", 2);
            block.SetVector("_BaseMap_ST", new Vec4(2, 2, 0, 0));
            Renderers.SetPropertyBlock(r.World, e, block);
            // changing the managed block after SetPropertyBlock must not affect e until set again
            block.SetColor(colorId, new Color(0.1f, 0.2f, 0.9f, 1f));
            var snapBefore = Renderers.GetPropertyBlock(r.World, e);
            bool copied = snapBefore != null && snapBefore.GetColor("_Color").r > 0.8f && snapBefore.GetColor("_Color").b < 0.2f && MathF.Abs(snapBefore.GetFloat("_Smoothness") - 0.6f) < 1e-5f;
            Renderers.SetPropertyBlock(r.World, e2, block);
            var snapSecond = Renderers.GetPropertyBlock(r.World, e2);
            bool updated = snapSecond != null && snapSecond.GetColor("_Color").b > 0.8f && snapSecond.GetColor("_Color").r < 0.2f;
            bool removed = block.Remove("_Smoothness") && !block.Remove("_Smoothness");
            r.Put("block", copied + " " + updated + " " + removed);
            Renderers.SetPropertyBlock(r.World, e, null);
            r.Put("block_cleared", (Renderers.GetPropertyBlock(r.World, e) == null).ToString());
            // destroying the entity frees its native block on the next frame prune without any script Destroy call
            r.World.Destroy(e2);
            r.World.Destroy(e);

            var mat = new Material(Shader.Find("Universal Render Pipeline/Lit")!);
            int q0 = mat.RenderQueue;
            mat.RenderQueue = 3000;
            int q1 = mat.RenderQueue;
            r.Put("queue", q0 + " " + q1);
            TemporalResponse t0 = mat.TemporalResponse;
            float k0 = mat.ReactiveScale;
            mat.TemporalResponse = TemporalResponse.SurfaceReactive;
            mat.ReactiveScale = 0.25f;
            r.Put("temporal", t0 + " " + k0.ToString(System.Globalization.CultureInfo.InvariantCulture) + " " + mat.TemporalResponse + " " + mat.ReactiveScale.ToString(System.Globalization.CultureInfo.InvariantCulture));
            mat.Destroy();

            var rt = new RenderTexture(8, 6);
            ulong rtId = rt.Id;
            RenderTexture.Active = rt;
            bool released = rt.Release();
            bool activeCleared = RenderTexture.Active == null;
            rt.Width = 16;
            rt.Height = 10;
            bool resized = rt.Resize(6, 6);
            r.Put("rt", released + " " + activeCleared + " " + (rt.Id == rtId) + " " + resized + " " + rt.Width + " " + rt.Height);

            // non-uniform 4x4 RGB gradient blitted to 6x6 so GPU and CPU bilinear sampling compare across all 36 pixels
            var src = new RuntimeTexture(4, 4, TextureFormat.RGBA8, false, false);
            var pixels = new Color32[16];
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x)
                    pixels[y * 4 + x] = new Color32((byte)(x * 80 + 10), (byte)(y * 75 + 15), (byte)((3 - x) * 50 + y * 25), 255);
            src.SetPixels32(pixels);
            src.Apply();
            bool blitted = Images.Blit(src, rt);
            var small = new RuntimeTexture(6, 6, TextureFormat.RGBA8, false, false);
            bool readOk = small.ReadPixels(rt, 0, 0, 6, 6, 0, 0);
            var px = small.GetPixels32();
            var sb = new System.Text.StringBuilder();
            for (int i = 0; i < px.Length; ++i)
            {
                if (i > 0) sb.Append(',');
                sb.Append(px[i].r).Append(',').Append(px[i].g).Append(',').Append(px[i].b);
            }
            r.Put("blit", blitted + " " + readOk + " " + px.Length);
            r.Put("grad", sb.ToString());

            byte[] jpg1 = small.EncodeToJpg(92);
            byte[] jpg2 = small.EncodeToJpg(92);
            bool jpgValid = jpg1.Length > 100 && jpg1[0] == 0xFF && jpg1[1] == 0xD8 && jpg1[^2] == 0xFF && jpg1[^1] == 0xD9 && jpg1.AsSpan().SequenceEqual(jpg2);
            var decoded = new RuntimeTexture(1, 1, TextureFormat.RGBA8, false, false);
            bool loaded = decoded.LoadImage(jpg1);
            var dpx = decoded.GetPixels32();
            int worstJpg = 0;
            if (decoded.Width == 6 && decoded.Height == 6 && dpx.Length == px.Length)
                for (int i = 0; i < px.Length; ++i)
                    worstJpg = Math.Max(worstJpg, Math.Max(Math.Abs(dpx[i].r - px[i].r), Math.Max(Math.Abs(dpx[i].g - px[i].g), Math.Abs(dpx[i].b - px[i].b))));
            else
                worstJpg = 999;
            r.Put("jpg", jpgValid + " " + loaded + " " + (worstJpg <= 24));

            var shot = Images.CaptureScreen();
            r.Put("screen", shot.IsDone + " " + shot.HasError + " " + (shot.Result == null));
            shot.Result?.Destroy();
            decoded.Destroy();
            small.Destroy();
            src.Destroy();
            rt.Destroy();
            block.Clear();
        });

        [UnmanagedCallersOnly]
        public static int ScreenCaptureBoundsAndLoss(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var pending = new ScreenCaptureRequest[8];
            bool allPending = true;
            for (int i = 0; i < 8; ++i)
            {
                pending[i] = Screen.Capture();
                if (pending[i].IsDone || pending[i].HasError) allPending = false;
            }
            var excessBytes = Screen.Capture();
            var excessTex = Images.CaptureScreen();
            bool cbFiredAtOnce = false, cbHadError = false;
            Screen.Capture(req => { cbFiredAtOnce = true; cbHadError = req.IsDone && req.HasError && req.Bytes == null; });
            r.Put("pending", allPending.ToString());
            r.Put("excess", (excessBytes.IsDone && excessBytes.HasError && excessBytes.Bytes == null) + " " +
                            (excessTex.IsDone && excessTex.HasError && excessTex.Result == null) + " " +
                            (cbFiredAtOnce && cbHadError));
        });

        // a pending Screen.Capture holds its callback, and the callback its object, until the last game's exit drops it (manual 22, "Runtime statics")
        [UnmanagedCallersOnly]
        public static int PendingCaptureCallbackDropped(byte* utf8, int length) => Call(utf8, length, r =>
        {
            WeakReference held = PendingCaptureOfOwnObject(out bool pending);
            GC.Collect();
            GC.WaitForPendingFinalizers();
            bool aliveWhilePending = held.IsAlive;
            Jage.Hosting.GameRunner.Exit();
            for (int i = 0; i < 4 && held.IsAlive; ++i)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            r.Put("pending", pending.ToString());
            r.Put("held_while_pending", aliveWhilePending.ToString());
            r.Put("released_at_exit", (!held.IsAlive).ToString());
        });

        private static bool _captureFired;

        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static WeakReference PendingCaptureOfOwnObject(out bool pending)
        {
            var owner = new StaticMarker();
            _captureFired = false;
            Screen.Capture(req => { _captureFired = true; owner.One(req); });
            pending = !_captureFired;
            return new WeakReference(owner);
        }

        [UnmanagedCallersOnly]
        public static int RuntimeTextureSamplers(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var tex = new RuntimeTexture(2, 1, TextureFormat.RGBA8, mipChain: false, linear: true, name: "script-2x1");
            tex.SetPixel(0, 0, new Color(1, 0, 0, 1));
            tex.SetPixel(1, 0, new Color(0, 0, 1, 1));
            tex.Apply();
            tex.WrapModeU = WrapMode.Clamp;
            tex.WrapModeV = WrapMode.Mirror;
            tex.FilterMode = FilterMode.Point;
            tex.Anisotropy = 4;
            ShaderGlobals.SetTexture("_ScriptGlobalTex", tex);
            var mat = new Material("Unlit");
            mat.SetTexture("_BaseMap", tex);
            var e = r.World.Create<MeshRenderer>();
            var pb = new PropertyBlock();
            pb.SetTexture("_BaseMap", tex);
            Renderers.SetPropertyBlock(r.World, e, pb);
            var rt = new RenderTexture(4, 4, "script-rt");
            rt.FilterMode = FilterMode.Point;
            rt.WrapMode = WrapMode.Repeat;
            ShaderGlobals.SetTexture("_ScriptRtTex", rt);
            var asset = global::Jage.Assets.FindPath("tex/Two.png");
            var imported = Texture.Of(asset.id)!;
            ShaderGlobals.SetTexture("_ScriptAssetTex", imported);
            var assetMat = new Material("Unlit");
            assetMat.SetTexture("_BaseMap", imported);
            var assetPb = new PropertyBlock();
            assetPb.SetTexture("_BaseMap", imported);
            var e2 = r.World.Create<MeshRenderer>();
            Renderers.SetPropertyBlock(r.World, e2, assetPb);
            // one rule for imported and runtime textures: script sampler writes apply in memory
            imported.WrapMode = WrapMode.Repeat;
            imported.FilterMode = FilterMode.Bilinear;
            r.Put("ids", $"{tex.Id} {mat.Id} {e.Id} {asset.id} {assetMat.Id} {e2.Id} {rt.Id}");
            r.Put("state", $"{(int)tex.FilterMode} {(int)tex.WrapModeU} {(int)tex.WrapModeV} {tex.Anisotropy} {(int)rt.FilterMode} {(int)rt.WrapMode} {(int)imported.FilterMode} {(int)imported.WrapMode}");
        });

        [UnmanagedCallersOnly]
        public static int AssetMaterialProperties(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var gId = global::Jage.Assets.FindPath("mats/Tint.material.json").id;
            var lId = global::Jage.Assets.FindPath("mats/Hull.material.json").id;
            var rId = global::Jage.Assets.FindPath("mats/Rock.material.json").id;
            var g = Material.Of(gId)!;
            var l = Material.Of(lId)!;
            var rock = Material.Of(rId)!;
            var gc = g.GetColor("_ShallowColor");
            var lc = l.GetColor("_BaseColor");
            r.Put("graph_read", $"{g.HasProperty("_ShallowColor")} {g.HasProperty("_NoSuchProp")} {gc.r:F2} {gc.g:F2} {gc.b:F2} {g.GetFloat("_Ambient"):F2}");
            r.Put("lit_read", $"{l.HasProperty("_BaseColor")} {l.HasProperty("_NoSuchProp")} {lc.r:F2} {lc.g:F2} {lc.b:F2} {l.GetFloat("_Smoothness"):F2}");
            bool rockHas = rock.HasProperty("fog_max");
            float rockFog0 = rock.FogMax;
            rock.FogMax = 0.85f;
            float rockFog1 = rock.FogMax;
            bool unlitHas = g.HasProperty("fog_max");
            float unlitFog = g.FogMax;
            r.Put("fog_max", $"{rockHas} {rockFog0:F2} {rockFog1:F2} {rock.GetFloat("fog_max"):F2} {unlitHas} {unlitFog:F2}");
            g.SetColor("_ShallowColor", new Color(1f, 0f, 0f, 1f));
            l.SetColor("_BaseColor", new Color(0f, 1f, 0f, 1f));
            g.SetFloat("_NoSuchProp", 1f);
            l.SetColor("_NoSuchProp", new Color(1f, 1f, 1f, 1f));
            var gc2 = g.GetColor("_ShallowColor");
            var lc2 = l.GetColor("_BaseColor");
            r.Put("after", $"{gc2.r:F2} {gc2.g:F2} {gc2.b:F2} {lc2.r:F2} {lc2.g:F2} {lc2.b:F2}");
            r.Put("programs", $"{g.Programs} {Graphics.ProgramsInMaking}");
            r.Put("ids", $"{gId} {lId}");
        });

        private static readonly System.Collections.Generic.List<string> DeviceLog = new();
        private static Action<InputDeviceClass, InputDeviceClass>? DeviceListener;
        private static Action<double>? ResumeListener;
        private static InputActionMap? OrderMap;

        [UnmanagedCallersOnly]
        public static int InputDevicesBasic(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var changes = new System.Collections.Generic.List<string>();
            void OnChanged(InputDeviceClass was, InputDeviceClass now) => changes.Add($"{was}->{now}");
            InputDevices.PinnedClass = InputDeviceClass.None;
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            var kb = Keyboard.AddVirtual();
            Jage.Input.Input.Inject(kb, new KeyboardState(Key.A));
            Jage.Input.Input.Update();
            Services.StartFrame();
            Jage.Input.Input.Inject(kb, new KeyboardState());
            Jage.Input.Input.Update();
            Services.StartFrame();

            InputDevices.ActiveClassChanged += OnChanged;
            try
            {
                var letters = Gamepad.AddVirtual(InputDeviceClass.GamepadLetters);
                var shapes = Gamepad.AddVirtual(InputDeviceClass.GamepadShapes);
                Jage.Input.Input.Update();
                Services.StartFrame();
                r.Put("pad_meta", $"{letters.DeviceClass} {letters.Name} {letters.VendorId} {letters.ProductId} {shapes.DeviceClass} {letters.RumbleSupported}");
                r.Put("names", $"{InputDevices.ClassName(InputDeviceClass.KeyboardMouse)} {InputDevices.ClassName(InputDeviceClass.GamepadLettersMirrored)} {InputDevices.ClassName(InputDeviceClass.PlatformOwn)}");
                r.Put("kinds", $"{InputDevices.KindOf(InputDeviceClass.KeyboardMouse)} {InputDevices.KindOf(InputDeviceClass.GamepadShapes)} {InputDevices.KindOf(InputDeviceClass.Touch)}");

                // press letter pad twice: one event
                Jage.Input.Input.Inject(letters, new GamepadState().WithButton(GamepadButton.South));
                Jage.Input.Input.Update();
                Services.StartFrame();
                Jage.Input.Input.Inject(letters, new GamepadState());
                Jage.Input.Input.Update();
                Services.StartFrame();
                Jage.Input.Input.Inject(letters, new GamepadState().WithButton(GamepadButton.East));
                Jage.Input.Input.Update();
                Services.StartFrame();
                r.Put("after_letters", $"{InputDevices.ActiveClass} {InputDevices.ActiveGamepad?.Slot == letters.Slot} {changes.Count}");

                // change to shapes pad: second event
                Jage.Input.Input.Inject(shapes, new GamepadState().WithButton(GamepadButton.South));
                Jage.Input.Input.Update();
                Services.StartFrame();
                r.Put("after_shapes", $"{InputDevices.ActiveClass} {InputDevices.ActiveGamepad?.Slot == shapes.Slot} {string.Join(";", changes)}");

                // pin to Touch: one event, detected still changes, no further events until unpin
                changes.Clear();
                InputDevices.PinnedClass = InputDeviceClass.Touch;
                Jage.Input.Input.Update();
                Services.StartFrame();
                Jage.Input.Input.Inject(kb, new KeyboardState(Key.Space));
                Jage.Input.Input.Update();
                Services.StartFrame();
                r.Put("pinned", $"{InputDevices.PinnedClass} {InputDevices.ActiveClass} {InputDevices.DetectedClass} {changes.Count}");

                InputDevices.PinnedClass = InputDeviceClass.None;
                Jage.Input.Input.Update();
                Services.StartFrame();
                r.Put("unpinned", $"{InputDevices.PinnedClass} {InputDevices.ActiveClass} {string.Join(";", changes)}");

                letters.RemoveVirtual();
                shapes.RemoveVirtual();
                kb.RemoveVirtual();
                Jage.Input.Input.ResetInjected();
                Jage.Input.Input.Update();
            }
            finally
            {
                InputDevices.ActiveClassChanged -= OnChanged;
            }
        });

        [UnmanagedCallersOnly]
        public static int InputDevicesHostSubscribe(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (DeviceListener != null) InputDevices.ActiveClassChanged -= DeviceListener;
            DeviceLog.Clear();
            DeviceListener = (was, now) => DeviceLog.Add($"{was}->{now}");
            InputDevices.ActiveClassChanged += DeviceListener;
            r.Put("active", InputDevices.ActiveClass.ToString());
        });

        [UnmanagedCallersOnly]
        public static int InputDevicesHostRead(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("count", DeviceLog.Count.ToString());
            r.Put("log", string.Join(";", DeviceLog));
            r.Put("active", InputDevices.ActiveClass.ToString());
            r.Put("pinned", InputDevices.PinnedClass.ToString());
        });

        // what a game reads of slot 2's motors, which the host set
        [UnmanagedCallersOnly]
        public static int GamepadRumbleRead(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("rumble", Gamepad.At(2)!.RumbleSupported ? "1" : "0");
        });

        [UnmanagedCallersOnly]
        public static int GamepadSlots(byte* utf8, int length) => Call(utf8, length, r =>
        {
            bool oobNull = Gamepad.At(8) == null && Gamepad.At(8u) == null && Gamepad.At(-1) == null && Gamepad.At(uint.MaxValue) == null;
            bool inRange = Gamepad.SlotCount == 8 && Gamepad.At(0)?.Slot == 0 && Gamepad.At(7)?.Slot == 7;
            var before = Gamepad.All;
            bool emptyBefore = before.Count == 0 && Gamepad.Current == null;

            var p1 = Gamepad.AddVirtual();
            var p2 = Gamepad.AddVirtual();
            Jage.Input.Input.Update();
            var both = Gamepad.All;
            var counted = ThreadAllocations.StartEmpty();
            var steady = Gamepad.All;
            long steadyBytes = counted.Bytes;
            bool snapshotImmutable = before.Count == 0 && both.Count == 2 && ReferenceEquals(both, steady) && steadyBytes == 0;
            string orderTwo = both.Count == 2 ? $"{both[0].Slot},{both[1].Slot}" : "bad";
            uint curTwo = Gamepad.Current?.Slot ?? 99u;

            p1.RemoveVirtual();
            Jage.Input.Input.Update();
            var one = Gamepad.All;
            string orderOne = one.Count == 1 ? $"{one[0].Slot}" : "bad";
            uint curOne = Gamepad.Current?.Slot ?? 99u;

            var p3 = Gamepad.AddVirtual();
            Jage.Input.Input.Update();
            uint reused = p3.Slot;
            p3.RemoveVirtual();
            p2.RemoveVirtual();
            Jage.Input.Input.Update();
            bool emptyAfter = Gamepad.All.Count == 0 && Gamepad.Current == null;

            r.Put("bounds", $"{oobNull} {inRange} {emptyBefore} {emptyAfter}");
            r.Put("slots", $"{p1.Slot} {p2.Slot} {orderTwo} {curTwo} {orderOne} {curOne} {reused} {snapshotImmutable}");
        });

        [UnmanagedCallersOnly]
        public static int InputDevicesHostClearLog(byte* utf8, int length) => Call(utf8, length, r =>
        {
            DeviceLog.Clear();
            r.Put("ok", "1");
        });

        [UnmanagedCallersOnly]
        public static int InputDevicesHostUnsubscribe(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (DeviceListener != null) { InputDevices.ActiveClassChanged -= DeviceListener; DeviceListener = null; }
            if (ResumeListener != null) { Application.Resumed -= ResumeListener; ResumeListener = null; }
            if (OrderMap != null) { OrderMap.Dispose(); OrderMap = null; }
            DeviceLog.Clear();
            r.Put("ok", "1");
        });

        [UnmanagedCallersOnly]
        public static int InputDevicesSetPin(byte* utf8, int length) => Call(utf8, length, r =>
        {
            InputDevices.PinnedClass = InputDeviceClass.GamepadLetters;
            r.Put("during_loading", $"{InputDevices.PinnedClass} {InputDevices.ActiveClass}");
        });

        [UnmanagedCallersOnly]
        public static int InputDevicesHostLogSimTick(byte* utf8, int length) => Call(utf8, length, r =>
        {
            DeviceLog.Add("SimTick");
            r.Put("ok", "1");
        });

        [UnmanagedCallersOnly]
        public static int InputDevicesOrderSetup(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (DeviceListener != null) InputDevices.ActiveClassChanged -= DeviceListener;
            if (ResumeListener != null) Application.Resumed -= ResumeListener;
            if (OrderMap != null) OrderMap.Dispose();
            DeviceLog.Clear();
            DeviceListener = (was, now) => DeviceLog.Add($"ActiveClassChanged:{was}->{now}");
            ResumeListener = _ => DeviceLog.Add("Resumed");
            Application.Resumed += ResumeListener;
            InputDevices.ActiveClassChanged += DeviceListener;

            OrderMap = new InputActionMap("OrderTest");
            var act = OrderMap.Add("Fire", InputActionKind.Button).Bind("<Keyboard>/f");
            OrderMap.Enable();
            var op = act.StartRebind(0, new RebindOptions { Devices = InputDeviceKinds.All });
            op.Completed += _ => DeviceLog.Add("RebindComplete");
            r.Put("waiting", (op.State == RebindState.Waiting).ToString());
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsActionsAndFallback(byte* utf8, int length) => Call(utf8, length, r =>
        {
            InputDevices.PinnedClass = InputDeviceClass.None;
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            var kb = Keyboard.AddVirtual();
            var pad = Gamepad.AddVirtual(InputDeviceClass.GamepadLetters);
            Jage.Input.Input.Update();

            using var map = new InputActionMap("GlyphBasic");
            var interact = map.Add("Interact", InputActionKind.Button).Bind("<Keyboard>/e").Bind("<Gamepad>/buttonSouth");
            var move = map.Add("Move", InputActionKind.Axis).BindAxis("<Keyboard>/s", "<Keyboard>/w").Bind("<Gamepad>/leftStick/y");
            var unbound = map.Add("Unbound", InputActionKind.Button).Bind("");
            map.Enable();

            Jage.Input.Input.Inject(kb, new KeyboardState(Key.E));
            Jage.Input.Input.Update();
            var kbGlyph = interact.Glyph();
            var kbText = interact.DisplayString();
            Span<InputGlyph> comp = stackalloc InputGlyph[2];
            int compCount = move.Glyphs(comp);

            Jage.Input.Input.Inject(pad, new GamepadState().WithButton(GamepadButton.South));
            Jage.Input.Input.Update();
            var padGlyph = interact.Glyph();
            var padText = interact.DisplayString();

            r.Put("kb", $"{kbGlyph.Name}|{kbGlyph.Text}|{kbText}|{compCount}:{comp[0].Name},{comp[1].Name}|{move.DisplayString(InputDeviceClass.KeyboardMouse)}");
            r.Put("pad", $"{padGlyph.Name}|{padGlyph.Text}|{padText}|{pad.South.DisplayName}|{pad.LeftTriggerButton.DisplayName}");
            r.Put("unbound", $"{unbound.Glyph().IsEmpty}|{unbound.DisplayString()}");

            // M2 fallback across every InputDeviceClass
            bool allFallbackOk = true;
            foreach (InputDeviceClass cls in new[]
            {
                InputDeviceClass.GamepadGeneric, InputDeviceClass.GamepadLetters, InputDeviceClass.GamepadShapes,
                InputDeviceClass.GamepadLettersMirrored, InputDeviceClass.Handheld, InputDeviceClass.PlatformOwn
            })
            {
                var g = interact.Glyph(cls);
                if (g.IsEmpty || g.Name != "pad/south" || g.Text != "A") allFallbackOk = false;
            }
            var touchGlyph = new InputGlyph((ushort)Abi.JAGE_GLYPH_TOUCH_TAP, InputDeviceClass.Touch);
            bool touchOk = interact.Glyph(InputDeviceClass.Touch).IsEmpty && interact.DisplayString(InputDeviceClass.Touch) == "" && touchGlyph.Text == "Tap";
            r.Put("fallback", $"{allFallbackOk}|{touchOk}");

            pad.RemoveVirtual();
            kb.RemoveVirtual();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsRebindAndPrompt(byte* utf8, int length) => Call(utf8, length, r =>
        {
            InputDevices.PinnedClass = InputDeviceClass.None;
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            var pad = Gamepad.AddVirtual(InputDeviceClass.GamepadLetters);
            Jage.Input.Input.Update();

            using var map = new InputActionMap("GlyphRebind") { GamepadSlot = (int)pad.Slot };
            var fire = map.Add("Fire", InputActionKind.Button).Bind("<Keyboard>/f").Bind("<Gamepad>/buttonSouth");
            map.Enable();

            var doc = new Document(400, 120);
            bool loaded = doc.Load(
                "<UI>" +
                "<InputPrompt name=\"p\" action=\"GlyphRebind/Fire\" text=\"Fire\"/>" +
                "<InputGlyph name=\"img\" class=\"hud-key\" glyph-keyboard=\"key/space\" glyph-gamepad=\"pad/south\"/>" +
                "</UI>");
            var prompt = doc.Root.Find<InputPrompt>("p")!;
            var img = doc.Root.Find<InputGlyphImage>("img")!;
            img.Class = InputDeviceClass.GamepadLetters;
            string attrPinned = img.GetAttribute("device-class") ?? "";
            bool keptClass = img.HasClass("hud-key");
            InputDeviceClass readPinned = img.Class;
            img.Class = InputDeviceClass.None;
            string attrActive = img.GetAttribute("device-class") ?? "";
            InputDeviceClass readActive = img.Class;

            bool paintedGlyph = false;
            img.Paint += c =>
            {
                c.Painter.DrawGlyph(InputDeviceClass.GamepadLetters, fire.Glyph(InputDeviceClass.GamepadLetters), 0, 0, 24, Color.White);
                paintedGlyph = true;
            };
            img.Repaint();
            doc.Update();
            var pixels = new byte[400 * 120 * 4];
            bool rendered = doc.Render(pixels, 400, 120);

            string beforeGp = prompt.Image.GetAttribute("glyph-gamepad") ?? "";
            // Rebind gamepad binding (index 1) from South to East
            Pump(r.Simulation, 1f / 60f, Array.Empty<Key>(), pad, new GamepadState());
            var op = fire.StartRebind(1, new RebindOptions { Devices = InputDeviceKinds.Gamepad });
            Services.Frame(r.Simulation, 1f / 60f);
            Pump(r.Simulation, 1f / 60f, null, pad, new GamepadState().WithButton(GamepadButton.East));
            Pump(r.Simulation, 1f / 60f, null, pad, new GamepadState());
            string afterGp = prompt.Image.GetAttribute("glyph-gamepad") ?? "";
            var afterGlyph = fire.Glyph(InputDeviceClass.GamepadLetters);

            r.Put("loaded", loaded.ToString());
            r.Put("device_class", $"{attrPinned}|{keptClass}|{readPinned}|{attrActive}|{readActive}");
            r.Put("paint", rendered ? paintedGlyph.ToString() : "no device");
            r.Put("rebind", $"{op.State}:{beforeGp}->{afterGp}|{afterGlyph.Name}|{afterGlyph.Text}");

            doc.Destroy();
            pad.RemoveVirtual();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsZeroAlloc(byte* utf8, int length) => Call(utf8, length, r =>
        {
            InputDevices.PinnedClass = InputDeviceClass.None;
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            var pad = Gamepad.AddVirtual(InputDeviceClass.GamepadLetters);
            Jage.Input.Input.Inject(pad, new GamepadState().WithButton(GamepadButton.South));
            Jage.Input.Input.Update();

            using var map = new InputActionMap("GlyphAlloc");
            var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
            map.Enable();

            Span<InputGlyph> buf = stackalloc InputGlyph[2];
            // warm up caches
            for (int i = 0; i < 16; ++i)
            {
                var g = jump.Glyph();
                _ = jump.Glyphs(buf);
                _ = g.Text;
                _ = InputDevices.ActiveClass;
            }
            int acc = 0;
            var before = ThreadAllocations.StartEmpty();
            long t0 = System.Diagnostics.Stopwatch.GetTimestamp();
            for (int i = 0; i < 100_000; ++i)
            {
                var g = jump.Glyph();
                int n = jump.Glyphs(buf);
                string t = g.Text;
                var cls = InputDevices.ActiveClass;
                acc += g.Id + n + t.Length + (int)cls;
            }
            long elapsedTicks = System.Diagnostics.Stopwatch.GetTimestamp() - t0;
            long allocated = before.Bytes;
            double nsPerCall = (elapsedTicks * 1e9 / System.Diagnostics.Stopwatch.Frequency) / 100_000.0;

            r.Put("allocated", allocated.ToString());
            r.Put("ns_per_iter", nsPerCall.ToString("F1", CultureInfo.InvariantCulture));
            r.Put("acc", (acc != 0).ToString());

            pad.RemoveVirtual();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsReadKeyY(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var map = new InputActionMap("GlyphLayout");
            var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/y");
            map.Enable();
            var g = act.Glyph(InputDeviceClass.KeyboardMouse);
            r.Put("text", g.Text);
            r.Put("display", act.DisplayString(InputDeviceClass.KeyboardMouse));
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsMustFixes(byte* utf8, int length) => Call(utf8, length, r =>
        {
            InputDevices.PinnedClass = InputDeviceClass.KeyboardMouse;
            Jage.Input.Input.Update();
            using var map = new InputActionMap("GlyphMust");
            var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
            map.Enable();

            // M3a: InputGlyphImage.Glyph sets Class and clears per-kind attributes
            var doc = new Document(400, 160);
            doc.Load(
                "<UI>" +
                "<InputGlyph name=\"img\" glyph-keyboard=\"key/e\" glyph-gamepad=\"pad/east\" glyph-touch=\"touch/tap\"/>" +
                "<InputPrompt name=\"p_inner\" action=\"GlyphMust/Jump\">Interact</InputPrompt>" +
                "<InputPrompt name=\"p_attr\" action=\"GlyphMust/Jump\" text=\"Open\"/>" +
                "<InputPrompt name=\"p_loc\" action=\"GlyphMust/Jump\" loc=\"fleet/sold\"/>" +
                "</UI>");
            var img = doc.Root.Find<InputGlyphImage>("img")!;
            img.Glyph = jump.Glyph(InputDeviceClass.GamepadLetters);
            string m3aSet = $"{img.Class}|{img.GetAttribute("glyph")}|{img.GetAttribute("glyph-keyboard")}|{img.GetAttribute("glyph-gamepad")}|{img.GetAttribute("glyph-touch")}";
            img.SetGlyphs("key/e", "pad/south", "touch/tap");
            img.Glyph = default;
            string m3aClear = $"{img.Class}|{img.GetAttribute("glyph")}|{img.GetAttribute("glyph-keyboard")}|{img.GetAttribute("glyph-gamepad")}|{img.GetAttribute("glyph-touch")}";

            // M3b: InputGlyphSets.Current(Touch/None) returns empty fallback set (not letters)
            var touchSet = InputGlyphSets.Current(InputDeviceClass.Touch);
            var noneSet = InputGlyphSets.Current(InputDeviceClass.None);
            string m3b = $"{touchSet.Name}|{noneSet.Name}";

            // M3c: InputGlyphSets override resets on InputActionMap.ReleaseAll()
            InputGlyphSets.Use(InputDeviceClass.GamepadLetters, InputGlyphSet.Builtin("keyboard-mouse"));
            string beforeReset = InputGlyphSets.Current(InputDeviceClass.GamepadLetters).Name;
            typeof(InputActionMap).GetMethod("ReleaseAll", System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.NonPublic)?.Invoke(null, null);
            string afterReset = InputGlyphSets.Current(InputDeviceClass.GamepadLetters).Name;

            // M5: InputPrompt.Text reads inner text, localized text, and writes through WriteText
            var pInner = doc.Root.Find<InputPrompt>("p_inner")!;
            var pAttr = doc.Root.Find<InputPrompt>("p_attr")!;
            var pLoc = doc.Root.Find<InputPrompt>("p_loc")!;
            doc.SetLanguage(System.IO.Path.Combine(System.IO.Path.GetDirectoryName(r.Out)!, "localization"), "en");
            doc.Update();
            string m5Before = $"{pInner.Text}|{pAttr.Text}|{pLoc.Text}";
            pInner.Text = "Talk";
            doc.SetLanguage(null, "de");
            doc.Update();
            string m5After = $"{pInner.Text}|{pLoc.Text}";

            // SHOULD 1: EitherKey.Glyph returns its primary key glyph
            var shiftG = Keyboard.Current.Shift.Glyph;
            var ctrlG = Keyboard.Current.Ctrl.Glyph;
            var altG = Keyboard.Current.Alt.Glyph;
            string s1 = $"{shiftG.Name}|{ctrlG.Name}|{altG.Name}";

            // M4: warm Painter.DrawGlyph allocates 0 managed bytes
            var paintGlyph = new InputGlyph((ushort)Abi.JAGE_GLYPH_PAD_SOUTH, InputDeviceClass.GamepadLetters);
            long paintManagedBytes = -1;
            int paintCount = 0;
            img.Paint += c =>
            {
                if (paintCount == 0)
                {
                    c.Painter.DrawGlyph(InputDeviceClass.GamepadLetters, paintGlyph, 0, 0, 24, Color.White);
                }
                else
                {
                    var b0 = ThreadAllocations.StartEmpty();
                    c.Painter.DrawGlyph(InputDeviceClass.GamepadLetters, paintGlyph, 0, 0, 24, Color.White);
                    paintManagedBytes = b0.Bytes;
                }
                ++paintCount;
            };
            var pixels = new byte[400 * 160 * 4];
            img.Repaint();
            doc.Update();
            bool r1 = doc.Render(pixels, 400, 160);
            img.Repaint();
            doc.Update();
            bool r2 = doc.Render(pixels, 400, 160);

            r.Put("m3a_set", m3aSet);
            r.Put("m3a_clear", m3aClear);
            r.Put("m3b", m3b);
            r.Put("m3c", $"{beforeReset}->{afterReset}");
            r.Put("m5", $"{m5Before}->{m5After}");
            r.Put("s1", s1);
            r.Put("m4_paint", r1 && r2 ? paintManagedBytes.ToString() : "no device");

            doc.Destroy();
            InputDevices.PinnedClass = InputDeviceClass.None;
            Jage.Input.Input.Update();
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsKeyboardSwitchZeroAlloc(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var map = new InputActionMap("GlyphSwitch");
            var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
            map.Enable();

            // Warm both KeyboardMouse and GamepadLetters text caches.
            InputDevices.PinnedClass = InputDeviceClass.KeyboardMouse;
            Jage.Input.Input.Update();
            _ = jump.Glyph(InputDeviceClass.KeyboardMouse).Text;
            _ = jump.Glyph(InputDeviceClass.GamepadLetters).Text;
            InputDevices.PinnedClass = InputDeviceClass.GamepadLetters;
            Jage.Input.Input.Update();
            _ = jump.Glyph(InputDeviceClass.GamepadLetters).Text;
            InputDevices.PinnedClass = InputDeviceClass.KeyboardMouse;
            Jage.Input.Input.Update();
            _ = jump.Glyph(InputDeviceClass.KeyboardMouse).Text;

            int acc = 0;
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 20; ++i)
            {
                InputDevices.PinnedClass = InputDeviceClass.GamepadLetters;
                Jage.Input.Input.Update();
                acc += jump.Glyph(InputDeviceClass.GamepadLetters).Text.Length;
                InputDevices.PinnedClass = InputDeviceClass.KeyboardMouse;
                Jage.Input.Input.Update();
                acc += jump.Glyph(InputDeviceClass.KeyboardMouse).Text.Length;
            }
            long allocated = before.Bytes;
            r.Put("allocated", allocated.ToString());
            r.Put("acc", (acc > 0).ToString());
            InputDevices.PinnedClass = InputDeviceClass.None;
            Jage.Input.Input.Update();
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsOverrideSync(byte* utf8, int length) => Call(utf8, length, r =>
        {
            InputGlyphSets.Use(InputDeviceClass.GamepadLetters, InputGlyphSet.Builtin("keyboard-mouse"));
            r.Put("set", InputGlyphSets.Current(InputDeviceClass.GamepadLetters).Name);
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsReadOverride(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("current", InputGlyphSets.Current(InputDeviceClass.GamepadLetters).Name);
        });

        [UnmanagedCallersOnly]
        public static int InputGlyphsFirstKbMissSettlesEpoch(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var g = Keyboard.Current[Key.Y].Glyph;
            string t1 = g.Text;
            var b0 = ThreadAllocations.StartEmpty();
            string t2 = g.Text;
            long alloc = b0.Bytes;
            r.Put("t1", t1);
            r.Put("t2", t2);
            r.Put("same_ref", ReferenceEquals(t1, t2).ToString());
            r.Put("alloc", alloc.ToString());
        });

        [UnmanagedCallersOnly]
        public static int InputControlsDisplayActiveGamepadAndMouse(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var map = new InputActionMap("DisplayNone");
            var act = map.Add("Act", InputActionKind.Button)
                .Bind("<Mouse>/leftButton")
                .Bind("<Mouse>/rightButton")
                .Bind("<Gamepad>/buttonSouth");
            r.Put("mouse_left", act.Bindings[0].DisplayName);
            r.Put("mouse_right", act.Bindings[1].DisplayName);
            InputGlyphSets.Use(InputDeviceClass.GamepadGeneric, null);
            InputGlyphSets.Use(InputDeviceClass.GamepadLetters, null);
            // Warm only GamepadLetters cache (GamepadGeneric remains cold) so DisplayName proves which class it queried.
            string warmLetters = act.Glyph(InputDeviceClass.GamepadLetters).Text;
            var b0 = ThreadAllocations.StartEmpty();
            string padDisp = act.Bindings[2].DisplayName;
            long padAlloc = b0.Bytes;
            r.Put("pad_active", padDisp);
            r.Put("pad_same_ref", ReferenceEquals(warmLetters, padDisp).ToString());
            r.Put("pad_alloc", padAlloc.ToString());
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawEndToEnd(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var tex = new RuntimeTexture(32, 32, TextureFormat.RGBA8, mipChain: false, linear: true, name: "cs-canvas");
            var mask = new RuntimeTexture(32, 32, TextureFormat.RGBA8, mipChain: false, linear: true, name: "cs-mask");
            var stamp = new RuntimeTexture(8, 8, TextureFormat.RGBA8, mipChain: false, linear: true, name: "cs-stamp");
            var rt = new RenderTexture(16, 16, "cs-rt");
            var mpx = new Color[32 * 32];
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x)
                    mpx[y * 32 + x] = new Color(x < 16 ? 1f : 0f, 1f, 1f, x < 16 ? 1f : 0f);
            mask.SetPixels(mpx);
            mask.Apply();
            var spx = new Color[8 * 8];
            for (int i = 0; i < spx.Length; ++i) spx[i] = new Color(0.2f, 0.9f, 0.3f, 1f);
            stamp.SetPixels(spx);
            stamp.Apply();

            var batch = new TextureDrawBatch();
            batch.Clear(new Color(0.1f, 0.1f, 0.1f, 1f))
                 .Stroke(new[] { new TextureStrokePoint(new Vec2(4, 8), 5f, 1f), new TextureStrokePoint(new Vec2(28, 8), 5f, 1f) },
                         new Color(0.9f, 0.1f, 0.1f, 1f), hardness: 1f, blend: TextureBlendMode.Alpha, mask: mask, maskChannel: TextureMaskChannel.Alpha)
                 .Stamp(new TextureStamp(stamp, new Vec2(24, 24), new Vec2(10, 10), clip: new TextureClipRect(20, 20, 8, 8)));
            bool okBatch = batch.Flush(tex);
            bool okRead = TextureDraw.ReadBack(tex);
            Color maskedIn = tex.GetPixel(8, 8);
            Color maskedOut = tex.GetPixel(24, 8);
            Color clipIn = tex.GetPixel(24, 24);
            Color clipOut = tex.GetPixel(18, 24);

            // Max blend into RenderTexture + ReadPixels
            bool okRt = TextureDraw.Clear(rt, new Color(0f, 0f, 0f, 0f))
                     && TextureDraw.Brush(rt, new TextureBrush(new Vec2(8, 8), new Vec2(8, 8), 6f, 6f, new Color(0.6f, 0.2f, 0f, 0.5f), blend: TextureBlendMode.Max))
                     && TextureDraw.Brush(rt, new TextureBrush(new Vec2(8, 8), new Vec2(8, 8), 6f, 6f, new Color(0.2f, 0.8f, 0f, 0.5f), blend: TextureBlendMode.Max));
            var readRt = new RuntimeTexture(16, 16, TextureFormat.RGBAFloat, mipChain: false, linear: true, name: "cs-rt-read");
            bool okRtRead = readRt.ReadPixels(rt, 0, 0, 16, 16, 0, 0);
            Color rtCenter = readRt.GetPixel(8, 8);
            // Min over it: red falls to what is painted, green is lower already, alpha stays
            okRt = okRt && TextureDraw.Brush(rt, new TextureBrush(new Vec2(8, 8), new Vec2(8, 8), 6f, 6f, new Color(0.2f, 0.9f, 0f, 1f), blend: TextureBlendMode.Min));
            okRtRead = okRtRead && readRt.ReadPixels(rt, 0, 0, 16, 16, 0, 0);
            Color rtLowered = readRt.GetPixel(8, 8);

            // Refusals: self-hazard and negative radius
            bool selfRefused = !TextureDraw.Stamp(tex, new TextureStamp(tex, new Vec2(8, 8), new Vec2(8, 8)));
            bool negRefused = !TextureDraw.Brush(tex, new TextureBrush(new Vec2(8, 8), new Vec2(8, 8), -2f, 2f, new Color(1, 1, 1, 1)));

            r.Put("ok", okBatch + " " + okRead + " " + okRt + " " + okRtRead);
            r.Put("mask", (maskedIn.r > 0.7f && maskedOut.r < 0.25f).ToString());
            r.Put("clip", (clipIn.g > 0.7f && clipOut.g < 0.25f).ToString());
            r.Put("max", (MathF.Abs(rtCenter.r - 0.3f) < 0.03f && MathF.Abs(rtCenter.g - 0.4f) < 0.03f && MathF.Abs(rtCenter.a - 0.5f) < 0.03f).ToString());
            r.Put("min", (MathF.Abs(rtLowered.r - 0.2f) < 0.01f && MathF.Abs(rtLowered.g - rtCenter.g) < 0.01f && MathF.Abs(rtLowered.a - rtCenter.a) < 0.01f).ToString());
            r.Put("refusals", (selfRefused && negRefused).ToString());
            r.Put("tex_id", tex.Id.ToString());

            readRt.Destroy();
            rt.Destroy();
            stamp.Destroy();
            mask.Destroy();
            tex.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int MaterialDrawEndToEnd(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var src = new RuntimeTexture(8, 8, TextureFormat.RGBAFloat, mipChain: false, linear: true, name: "cs-md-src");
            var px = new Color[64];
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x)
                    px[y * 8 + x] = new Color((x + 0.5f) / 8f, (y + 0.5f) / 8f, 0.25f, 1f);
            src.SetPixels(px);
            src.Apply();
            var a = new RenderTexture(8, 8, "cs-md-a");
            var b = new RenderTexture(8, 8, "cs-md-b");
            var copy = new Material(Shader.Find("Unlit")!);
            var fill = new Material(Shader.Find("Unlit")!);
            fill.SetColor("_BaseColor", new Color(0.2f, 0.6f, 0.9f, 1f));
            string headless = "False";
            bool okBlit = false, okPing = false, okFill = false, okMesh = false;
            try { okBlit = Images.Blit(src, a, copy); }
            catch (NotSupportedException) { headless = "True"; }
            r.Put("headless", headless);
            if (headless == "True") { b.Destroy(); a.Destroy(); src.Destroy(); return; }
            okPing = Images.Blit(a, b, copy) && Images.Blit(b, a, copy);
            var read = new RuntimeTexture(8, 8, TextureFormat.RGBAFloat, mipChain: false, linear: true, name: "cs-md-read");
            bool okRead = read.ReadPixels(a, 0, 0, 8, 8, 0, 0);
            Color c0 = read.GetPixel(1, 6);
            bool same = okRead && MathF.Abs(c0.r - 0.1875f) < 0.01f && MathF.Abs(c0.g - 0.8125f) < 0.01f && MathF.Abs(c0.b - 0.25f) < 0.01f;
            okFill = Images.Blit(null, b, fill);
            read.ReadPixels(b, 0, 0, 8, 8, 0, 0);
            Color f = read.GetPixel(4, 4);
            bool filled = MathF.Abs(f.r - 0.2f) < 0.01f && MathF.Abs(f.g - 0.6f) < 0.01f && MathF.Abs(f.b - 0.9f) < 0.01f;
            var tri = new Mesh("cs-md-tri");
            tri.SetVertices(new[] { new Vec3(-1, -1, 0.5f), new Vec3(1, -1, 0.5f), new Vec3(-1, 1, 0.5f) });
            tri.SetUVs(0, new[] { new Vec2(0, 1), new Vec2(1, 1), new Vec2(0, 0) });
            tri.SetTriangles(new[] { 0, 1, 2, 0, 2, 1 });
            okMesh = Images.DrawMesh(b, tri, fill, Mat4.Identity, Mat4.Identity, new Color(0, 0, 0, 0));
            bool readMesh = read.ReadPixels(b, 0, 0, 8, 8, 0, 0);
            Color inside = read.GetPixel(0, 0), outside = inside;
            foreach (Color c in new[] { read.GetPixel(7, 0), read.GetPixel(0, 7), read.GetPixel(7, 7) })
            {
                if (c.a > inside.a) inside = c;
                if (c.a < outside.a) outside = c;
            }
            bool meshShown = readMesh && MathF.Abs(inside.g - 0.6f) < 0.01f && MathF.Abs(inside.a - 1f) < 0.01f && outside.a < 0.01f;
            bool selfRefused = !Images.Blit(a, a, copy);
            bool passRefused = !Images.Blit(src, a, copy, 3);
            r.Put("ok", okBlit + " " + okPing + " " + okFill + " " + okMesh);
            r.Put("copy", same.ToString());
            r.Put("fill", filled.ToString());
            r.Put("mesh", meshShown + " " + inside.g.ToString("F3") + " " + outside.a.ToString("F3"));
            r.Put("refusals", (selfRefused && passRefused).ToString());
            tri.Destroy();
            read.Destroy();
            b.Destroy();
            a.Destroy();
            src.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int VideoStart(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var e = r.World.Create<VideoPlayer>();
            Jage.Video.Movies.Play(r.World, e, "intro.mp4");
            r.Put("id", e.Id.ToString());
        });

        [UnmanagedCallersOnly]
        public static int VideoMaterial(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var movies = r.World.Query<VideoPlayer>();
            foreach (var chunk in movies.Chunks)
            {
                if (chunk.Count == 0) continue;
                Texture? picture = Jage.Video.Movies.Picture(r.World, chunk.Entities[0]);
                var mat = new Material(Shader.Find("Unlit")!);
                mat.SetTexture("_BaseMap", picture);
                mat.SetVector("_BaseMap_ST", new Vec4(0.25f, 0.25f, 0f, 0.75f));
                r.Put("picture", (picture?.Id ?? 0).ToString());
                r.Put("material", mat.Id.ToString());
            }
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawBrushScene(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var canvas = new RuntimeTexture(128, 128, TextureFormat.RGBA8, mipChain: false, linear: false, name: "cs-brush-scene");
            var batch = new TextureDrawBatch();
            batch.Clear(new Color(0.94f, 0.92f, 0.86f, 1f))
                 .Brush(new TextureBrush(new Vec2(18, 26), new Vec2(108, 42), 5f, 14f, new Color(0.85f, 0.15f, 0.12f, 1f), 0.45f, 1f, 0.7f, TextureBlendMode.Alpha))
                 .Brush(new TextureBrush(new Vec2(24, 96), new Vec2(104, 72), 13f, 6f, new Color(0.10f, 0.35f, 0.85f, 0.85f), 0.9f, 0.55f, 0.5f, TextureBlendMode.Alpha))
                 .Brush(new TextureBrush(new Vec2(44, 24), new Vec2(84, 104), 8f, 8f, new Color(0.15f, 0.75f, 0.20f, 1f), 0.65f, 0.65f, 0.35f, TextureBlendMode.Additive))
                 .Brush(new TextureBrush(new Vec2(32, 64), new Vec2(96, 64), 6f, 6f, new Color(1f, 1f, 1f, 1f), 0.85f, 0.85f, 0.9f, TextureBlendMode.Erase));
            bool ok = batch.Flush(canvas);
            var mat = new Material(Shader.Find("Unlit")!);
            mat.SetTexture("_BaseMap", canvas);
            mat.SetVector("_BaseMap_ST", new Vec4(0.25f, 0.25f, 0f, 0.75f));
            r.Put("ok", ok.ToString());
            r.Put("canvas_id", canvas.Id.ToString());
            r.Put("mat_id", mat.Id.ToString());
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawUiTransition(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var tex = new RuntimeTexture(16, 16, TextureFormat.RGBA8, mipChain: false, linear: false, name: "ui-promo-canvas");
            var red = new Color32[16 * 16];
            for (int i = 0; i < red.Length; ++i) red[i] = new Color32(255, 0, 0, 255);
            tex.SetPixels32(red);
            tex.Apply();

            var doc = new Document(16, 16);
            var box = new Element();
            box.Style.Position = Position.Absolute;
            box.Style.Width = 16;
            box.Style.Height = 16;
            box.Style.BackgroundImage = tex;
            doc.Root.Add(box);

            var rgba = new byte[16 * 16 * 4];
            int mid = (8 * 16 + 8) * 4;

            // Frame 0: CPU red populates DeviceTextures and copied cache via Services.Frame.
            Services.Frame(r.Simulation, 0.016f);
            bool r0 = doc.Render(rgba, 16, 16);
            bool cpuRed = r0 && rgba[mid] > 200 && rgba[mid + 2] < 50;

            // Frame 1: GPU TextureDraw promotes tex to blue external image; must not stay shadowed by stale DeviceTextures.
            bool drawn = TextureDraw.Clear(tex, new Color(0f, 0f, 1f, 1f));
            Services.Frame(r.Simulation, 0.016f);
            bool r1 = doc.Render(rgba, 16, 16);
            bool gpuBlue = drawn && r1 && rgba[mid + 2] > 200 && rgba[mid] < 50;

            // Frame 2: Apply() without SetPixels reverts to CPU red; copied cache must have been dropped on promotion.
            tex.Apply();
            Services.Frame(r.Simulation, 0.016f);
            bool r2 = doc.Render(rgba, 16, 16);
            bool revertRed = r2 && rgba[mid] > 200 && rgba[mid + 2] < 50;

            r.Put("cpu_red", cpuRed.ToString());
            r.Put("gpu_blue", gpuBlue.ToString());
            r.Put("revert_red", revertRed.ToString());
            doc.Destroy();
            tex.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawImportedAssetStamp(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var stampAsset = RuntimeTexture.FromAsset(global::Jage.Assets.FindPath("tex/GreenStamp.png"))!;
            var rt = new RenderTexture(16, 16, "asset-stamp-rt");
            bool ok = TextureDraw.Clear(rt, new Color(0f, 0f, 0f, 1f))
                   && TextureDraw.Stamp(rt, new TextureStamp(stampAsset, new Vec2(8, 8), new Vec2(12, 12)));
            var read = new RuntimeTexture(16, 16, TextureFormat.RGBAFloat, mipChain: false, linear: true, name: "asset-stamp-read");
            bool okRead = ok && read.ReadPixels(rt, 0, 0, 16, 16, 0, 0);
            Color center = read.GetPixel(8, 8);
            r.Put("ok", (ok && okRead).ToString());
            r.Put("green", (center.g > 0.45f && center.r < 0.1f && center.b < 0.1f).ToString());
            read.Destroy();
            rt.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int TouchPressureAndRadius(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            Jage.Input.Input.InjectTouch(41, TouchPhase.Began, new Vec2(20, 30), 0.25f, 6f);
            Jage.Input.Input.InjectTouch(41, TouchPhase.Moved, new Vec2(30, 40), 0.65f, 9f);
            Jage.Input.Input.InjectTouch(41, TouchPhase.Moved, new Vec2(40, 50), 0.90f, 12f);
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 99,
                Phase = TouchPhase.Began,
                Position = new Vec2(100, 120),
                Pressure = 0.5f,
                Radius = 4f,
                Tilt = new Vec2(0.25f, -0.5f),
                InRange = true,
                IsEraser = true,
                IsBarrel = true,
            });
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(10, 10), Buttons = 1 });
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(16, 14), Buttons = 1 });
            Jage.Input.Input.Update();

            static string F(float v) => (v == 0f ? 0f : v).ToString("0.###", CultureInfo.InvariantCulture);
            r.Put("counts", $"{Jage.Input.Input.TouchCount} {Jage.Input.Input.TouchEventCount}");
            var evSb = new StringBuilder();
            for (uint i = 0; i < Jage.Input.Input.TouchEventCount; ++i)
            {
                if (i > 0) evSb.Append('|');
                Jage.Input.Input.GetTouchEvent(i, out var ev);
                evSb.Append(ev.Id).Append(',').Append(ev.Phase).Append(',').Append(ev.PointerType)
                    .Append(',').Append(F(ev.Position.x)).Append(',').Append(F(ev.Position.y))
                    .Append(',').Append(F(ev.Pressure)).Append(',').Append(F(ev.Radius))
                    .Append(',').Append(F(ev.Tilt.x)).Append(',').Append(F(ev.Tilt.y))
                    .Append(',').Append(ev.IsPen ? 1 : 0).Append(ev.IsEraser ? 1 : 0).Append(ev.IsBarrel ? 1 : 0).Append(ev.IsMouse ? 1 : 0);
            }
            r.Put("events", evSb.ToString());

            bool gotTouch = Jage.Input.Input.TryGetTouch(41, out var cTouch);
            bool gotPen = Jage.Input.Input.TryGetTouch(99, out var cPen);
            bool gotMouse = Jage.Input.Input.TryGetTouch(Jage.Input.Input.MousePointerId, out var cMouse);
            r.Put("coalesced",
                $"{gotTouch} {F(cTouch.Pressure)} {F(cTouch.Radius)} {cTouch.PointerType} " +
                $"{gotPen} {F(cPen.Pressure)} {F(cPen.Radius)} {F(cPen.Tilt.x)} {F(cPen.Tilt.y)} {cPen.PointerType} {cPen.IsPen} {cPen.IsEraser} {cPen.IsBarrel} " +
                $"{gotMouse} {F(cMouse.Pressure)} {F(cMouse.Radius)} {cMouse.PointerType} {cMouse.IsMouse}");

            // Warm then assert zero managed allocations across repeated reads.
            var pen = Pen.Current;
            bool reads = true;
            for (int i = 0; i < 4; ++i)
            {
                reads &= Jage.Input.Input.TouchEventCount == 6 && Jage.Input.Input.GetTouchEvent(0, out var _)
                    && Jage.Input.Input.TryGetTouch(41, out var _) && pen.InRange && pen.IsEraser && pen.Eraser.IsPressed && pen.Barrel.IsPressed;
            }
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 100; ++i)
            {
                reads &= Jage.Input.Input.TouchEventCount == 6
                    && Jage.Input.Input.GetTouchEvent(1, out var t1) && t1.Pressure > 0.6f && t1.Radius > 8f
                    && Jage.Input.Input.TryGetTouch(99, out var tp) && tp.IsPen && tp.IsEraser && tp.IsBarrel
                    && pen.Pressure > 0.4f && pen.Radius > 3f && pen.Tilt.x > 0.2f && pen.IsTouching && pen.Eraser.IsPressed && pen.Barrel.IsPressed;
            }
            long allocated = before.Bytes;
            r.Put("reads", $"{reads} {allocated}");

            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        [UnmanagedCallersOnly]
        public static int PointerPressureAndPen(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            Engine.Api->services_frame(1f / 60f);

            var doc = new Document(160, 120);
            doc.Panel = new PanelSettings { ScaleMode = PanelScaleMode.ConstantPixelSize, Scale = 2f };
            doc.Root.Style.FlexDirection = FlexDirection.Row;
            var sv = new ScrollView { Mode = ScrollMode.Vertical };
            sv.Style.Width = 80;
            sv.Style.Height = 120;
            var canvas = new Element();
            canvas.Style.Width = 80;
            canvas.Style.Height = 300;
            sv.Add(canvas);
            var pad = new Element();
            pad.Style.Width = 80;
            pad.Style.Height = 120;
            doc.Root.Add(sv);
            doc.Root.Add(pad);
            doc.Update();

            static string F(float v) => (v == 0f ? 0f : v).ToString("0.###", CultureInfo.InvariantCulture);
            var log = new StringBuilder();
            bool recording = true;
            int counted = 0;
            void Record(string tag, Jage.UI.PointerEvent e)
            {
                ++counted;
                if (!recording) return;
                if (log.Length > 0) log.Append('|');
                log.Append(tag).Append(':').Append(e.PointerType)
                    .Append(',').Append(F(e.Pressure)).Append(',').Append(F(e.Radius))
                    .Append(',').Append(F(e.Tilt.x)).Append(',').Append(F(e.Tilt.y))
                    .Append(',').Append(e.IsEraser ? 1 : 0);
            }
            Action<Jage.UI.PointerEvent> onDown = e =>
            {
                if (e.PointerType == PointerType.Pen) canvas.CapturePointer(e.PointerId);
                Record("D", e);
            };
            Action<Jage.UI.PointerEvent> onMove = e => Record("M", e);
            Action<Jage.UI.PointerEvent> onUp = e =>
            {
                Record("U", e);
                if (canvas.HasPointerCapture(e.PointerId)) canvas.ReleasePointer(e.PointerId);
            };
            Action<Jage.UI.PointerEvent> onCaptureOut = e => Record("C", e);
            canvas.OnPointerDown(onDown);
            canvas.OnPointerMove(onMove);
            canvas.OnPointerUp(onUp);
            canvas.OnPointerCaptureOut(onCaptureOut);
            pad.OnPointerDown(onDown);
            pad.OnPointerMove(onMove);
            pad.OnPointerUp(onUp);

            void Step()
            {
                Jage.Input.Input.Update();
                Engine.Api->services_frame(1f / 60f);
            }

            // 1. Pen hover (window scale 2, panel scale 2 => to_panel == 1, pixel radius 10 => panel radius 5).
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 5, Phase = TouchPhase.Stationary, Position = new Vec2(40, 120),
                Pressure = 0f, Radius = 0f, Tilt = new Vec2(0.3f, -0.2f), InRange = true,
            });
            Step();

            // 2. Pen tip stroke dragging vertically 50 panel units inside ScrollView: capture disarms scroll.
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 5, Phase = TouchPhase.Began, Position = new Vec2(40, 120),
                Pressure = 0.4f, Radius = 10f, Tilt = new Vec2(0.2f, 0.4f), InRange = true,
            });
            Step();
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 5, Phase = TouchPhase.Moved, Position = new Vec2(40, 20),
                Pressure = 0.85f, Radius = 14f, Tilt = new Vec2(-0.1f, 0.5f), InRange = true,
            });
            Step();
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 5, Phase = TouchPhase.Ended, Position = new Vec2(40, 20),
                Pressure = 0f, Radius = 0f, Tilt = new Vec2(-0.1f, 0.5f), InRange = true,
            });
            Step();
            r.Put("scroll_y", F(sv.ScrollOffset.y));

            // 3. Pen eraser stroke.
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 5, Phase = TouchPhase.Began, Position = new Vec2(50, 80),
                Pressure = 0.7f, Radius = 16f, Tilt = new Vec2(-0.4f, 0.1f), InRange = true, IsEraser = true,
            });
            Step();
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 5, Phase = TouchPhase.Ended, Position = new Vec2(50, 80),
                Pressure = 0f, Radius = 0f, Tilt = new Vec2(-0.4f, 0.1f), InRange = true, IsEraser = true,
            });
            Step();
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 5, Phase = TouchPhase.Stationary, Position = new Vec2(50, 80), InRange = false,
            });
            Step();

            // 4. Touch press + settling end on pad (settle move preserves active pressure/radius, up has 0).
            Jage.Input.Input.InjectTouch(7, TouchPhase.Began, new Vec2(200, 100), 0.6f, 16f);
            Step();
            Jage.Input.Input.InjectTouch(7, TouchPhase.Ended, new Vec2(220, 100), 0f, 0f);
            Step();

            // 5. Mouse down, drag move, up, wheel on canvas + resting-mouse initial placement on a newly opened panel.
            Action<Jage.UI.PointerEvent> onWheel = e => Record("W", e);
            canvas.OnWheel(onWheel);
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(40, 60), Buttons = 1 });
            Step();
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(60, 60), Buttons = 1 });
            Step();
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(60, 60), Buttons = 0 });
            Step();
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { PositionFromTop = new Vec2(60, 60), Scroll = new Vec2(0, 1) });
            Step();
            canvas.OffWheel(onWheel);

            var restDoc = new Document(160, 120);
            restDoc.Panel = new PanelSettings { ScaleMode = PanelScaleMode.ConstantPixelSize, Scale = 2f, SortingOrder = 10 };
            var restBox = new Element();
            restBox.Style.Width = 160;
            restBox.Style.Height = 120;
            restDoc.Root.Add(restBox);
            restDoc.Update();
            string restSeen = "none";
            Action<Jage.UI.PointerEvent> onRest = e => restSeen = $"{e.PointerType},{F(e.Pressure)}";
            restBox.OnPointerMove(onRest);
            Step();
            restBox.OffPointerMove(onRest);
            restDoc.Destroy();
            r.Put("rest", restSeen);

            r.Put("trace", log.ToString());

            // 6. Zero managed allocations on warmed pen/touch UI dispatch.
            recording = false;
            void Round(float x)
            {
                Jage.Input.Input.Inject(Pen.Current, new PenState
                {
                    Id = 6, Phase = TouchPhase.Began, Position = new Vec2(40, 60),
                    Pressure = 0.5f, Radius = 8f, Tilt = new Vec2(0.1f, 0.2f), InRange = true,
                });
                Step();
                Jage.Input.Input.Inject(Pen.Current, new PenState
                {
                    Id = 6, Phase = TouchPhase.Moved, Position = new Vec2(x, 60),
                    Pressure = 0.8f, Radius = 10f, Tilt = new Vec2(0.2f, 0.2f), InRange = true,
                });
                Step();
                Jage.Input.Input.Inject(Pen.Current, new PenState
                {
                    Id = 6, Phase = TouchPhase.Ended, Position = new Vec2(x, 60),
                    Pressure = 0f, Radius = 0f, InRange = true,
                });
                Step();
            }
            for (int i = 0; i < 4; ++i) Round(50 + i * 2);
            int beforeCount = counted;
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 16; ++i) Round(60 + i * 2);
            long allocated = before.Bytes;
            r.Put("alloc", $"{counted - beforeCount} {allocated}");

            pad.OffPointerDown(onDown);
            pad.OffPointerMove(onMove);
            pad.OffPointerUp(onUp);
            canvas.OffPointerDown(onDown);
            canvas.OffPointerMove(onMove);
            canvas.OffPointerUp(onUp);
            canvas.OffPointerCaptureOut(onCaptureOut);
            doc.Destroy();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        // A pen the test set down on a tablet of its own: turned, both side buttons held.
        [UnmanagedCallersOnly]
        public static int PenTurnUpperAndTablet(byte* utf8, int length) => Call(utf8, length, r =>
        {
            static string F(float v) => v.ToString("0.###", CultureInfo.InvariantCulture);
            using var map = new InputActionMap("second");
            var upper = map.Add("Upper", InputActionKind.Button).Bind("<Pen>/upper");
            map.Enable();
            Jage.Input.Input.Update();
            var pen = Pen.Current;
            Jage.Input.Input.TryGetTouch(8, out var touch);
            r.Put("pen", $"{F(pen.Turn)} {pen.Upper.IsPressed} {pen.Upper.WasPressed} {pen.Barrel.IsPressed} {upper.WasPressed} {upper.DisplayBinding(InputDevice.Pen)}");
            r.Put("tablet", $"{pen.Tablet.Key}|{pen.Tablet.Name}|{pen.Tablet.Id != 0}");
            r.Put("touch", $"{F(touch.Turn)} {touch.IsUpper} {touch.IsBarrel}");
            Services.EndFrame(0);

            // the state of a C# test takes the same way, here from a tablet nobody names
            Jage.Input.Input.Inject(pen, new PenState { Id = 8, Phase = TouchPhase.Moved, Position = new Vec2(60, 60), Pressure = 0.5f, InRange = true, Turn = 2f });
            Jage.Input.Input.Update();
            r.Put("own", $"{F(pen.Turn)} {pen.Upper.IsPressed} {upper.WasReleased} {pen.Tablet.Key}");
            bool parsed = InputActionMap.TryParse(map.ToJson(), out var copy, out _);
            r.Put("json", $"{parsed} {(parsed ? copy.ToJson() == map.ToJson() : false)}");
            if (parsed) copy.Dispose();

            var doc = new Document(100, 100);
            string told = "";
            doc.Root.OnPointerDown(e => told = $"{F(e.Turn)} {e.IsBarrel} {e.IsUpper} {e.IsEraser}");
            doc.Update();
            using (var sent = Jage.UI.PointerEvent.Down(new PointerInput { PointerId = 9, Position = new Vec2(50, 50), PointerType = PointerType.Pen, IsUpper = true, Turn = 1.5f })) doc.Root.Send(sent);
            r.Put("ui", told);
            doc.Destroy();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        [UnmanagedCallersOnly]
        public static int PenInputActions(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            Services.EndFrame(0);

            using var map = new InputActionMap("draw");
            var pressure = map.Add("Pressure", InputActionKind.Axis).Bind("<Pen>/pressure");
            var tiltX = map.Add("TiltX", InputActionKind.Axis).Bind("<Pen>/tilt/x");
            var tiltY = map.Add("TiltY", InputActionKind.Axis).Bind("<Pen>/tilt/y");
            var tiltUp = map.Add("TiltUp", InputActionKind.Axis).Bind("<Pen>/tilt/up");
            var tiltDown = map.Add("TiltDown", InputActionKind.Axis).Bind("<Pen>/tilt/down");
            var tiltLeft = map.Add("TiltLeft", InputActionKind.Axis).Bind("<Pen>/tilt/left");
            var tiltRight = map.Add("TiltRight", InputActionKind.Axis).Bind("<Pen>/tilt/right");
            var deltaX = map.Add("DeltaX", InputActionKind.Axis).Bind("<Pen>/delta/x", 0.5f);
            var deltaY = map.Add("DeltaY", InputActionKind.Axis).Bind("<Pen>/delta/y");
            var tip = map.Add("Tip", InputActionKind.Button).Bind("<Pen>/tip");
            var eraser = map.Add("Eraser", InputActionKind.Button).Bind("<Pen>/eraser");
            var barrel = map.Add("Barrel", InputActionKind.Button).Bind("<Pen>/barrel");
            var inRange = map.Add("InRange", InputActionKind.Button).Bind("<Pen>/inRange");
            map.Enable();

            static string F(float v) => (v == 0f ? 0f : v).ToString("0.###", CultureInfo.InvariantCulture);

            // Frame 1: hover with small tilt (-0.05, 0.05) below stick dead zone (0.15) to verify 0 default dead zone and +y down.
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 3, Phase = TouchPhase.Stationary, Position = new Vec2(50, 60),
                Pressure = 0f, Radius = 0f, Tilt = new Vec2(-0.05f, 0.05f), InRange = true,
            });
            Jage.Input.Input.Update();
            r.Put("f1",
                $"{inRange.IsPressed} {inRange.WasPressed} {tip.IsPressed} {eraser.IsPressed} {barrel.IsPressed} " +
                $"{F(tiltX.Value)} {F(tiltY.Value)} {F(tiltUp.Value)} {F(tiltDown.Value)} {F(tiltLeft.Value)} {F(tiltRight.Value)} " +
                $"{Pen.Current.InRange} {Pen.Current.IsTouching}");
            Services.EndFrame(0);

            // Frame 2: tip contact with small pressure 0.05, barrel pressed, moved (+20, -10), tilt (0.4, -0.6).
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 3, Phase = TouchPhase.Began, Position = new Vec2(70, 50),
                Pressure = 0.05f, Radius = 3f, Tilt = new Vec2(0.4f, -0.6f), InRange = true, IsBarrel = true,
            });
            Jage.Input.Input.Update();
            r.Put("f2",
                $"{F(pressure.Value)} {tip.IsPressed} {tip.WasPressed} {barrel.IsPressed} {barrel.WasPressed} {inRange.WasPressed} " +
                $"{F(tiltRight.Value)} {F(tiltUp.Value)} {F(tiltLeft.Value)} {F(tiltDown.Value)} {F(deltaX.Value)} {F(deltaY.Value)} " +
                $"{pressure.ActiveDevice} {Pen.Current.Tip.IsPressed} {Pen.Current.Barrel.WasPressed}");
            Services.EndFrame(0);
            r.Put("f2.last", map.LastDevice.ToString());

            // Frame 3: flip to eraser, release barrel, pressure 0.75.
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 3, Phase = TouchPhase.Ended, Position = new Vec2(70, 50),
                Pressure = 0f, Radius = 0f, Tilt = new Vec2(0.4f, -0.6f), InRange = true,
            });
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 3, Phase = TouchPhase.Began, Position = new Vec2(70, 50),
                Pressure = 0.75f, Radius = 5f, Tilt = new Vec2(0f, 0f), InRange = true, IsEraser = true,
            });
            Jage.Input.Input.Update();
            r.Put("f3",
                $"{F(pressure.Value)} {tip.IsPressed} {tip.WasReleased} {eraser.IsPressed} {eraser.WasPressed} {barrel.IsPressed} {barrel.WasReleased} " +
                $"{Pen.Current.IsEraser} {Pen.Current.Eraser.IsPressed} {Pen.Current.Eraser.WasPressed}");
            Services.EndFrame(0);

            // Frame 4: lift and leave range.
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 3, Phase = TouchPhase.Ended, Position = new Vec2(70, 50), InRange = true, IsEraser = true,
            });
            Jage.Input.Input.Inject(Pen.Current, new PenState
            {
                Id = 3, Phase = TouchPhase.Stationary, Position = new Vec2(70, 50), InRange = false,
            });
            Jage.Input.Input.Update();
            r.Put("f4", $"{inRange.IsPressed} {inRange.WasReleased} {eraser.IsPressed} {eraser.WasReleased} {F(pressure.Value)}");
            Services.EndFrame(0);

            // JSON round-trip, overrides round-trip, tilt overlap conflicts, and DisplayBinding.
            string json = map.ToJson();
            bool parsed = InputActionMap.TryParse(json, out var copy, out _);
            bool jsonOk = parsed && copy.ToJson() == json && copy.Actions.Count == map.Actions.Count;
            var buf = new RebindConflict[8];
            int conflictCount = map.FindConflicts("<Pen>/tilt/right", buf);
            bool conflictBoth = conflictCount == 2
                && ((buf[0].Action == tiltX && buf[1].Action == tiltRight) || (buf[0].Action == tiltRight && buf[1].Action == tiltX));
            tip.SetBinding(0, "<Pen>/barrel");
            string ovJson = map.OverridesToJson();
            bool ovOk = copy.ApplyOverrides(ovJson, out _) && copy["Tip"].Bindings[0].Path == "<Pen>/barrel";
            r.Put("meta", $"{jsonOk} {conflictBoth} {ovOk}");
            r.Put("display",
                $"{pressure.DisplayBinding(InputDevice.Pen)}|{eraser.DisplayBinding(InputDevice.Pen)}|{barrel.DisplayBinding(InputDevice.Pen)}|{tiltRight.DisplayBinding(InputDevice.Pen)}");
            copy.Dispose();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });

        private static RuntimeTexture? _asyncTex;
        private static RuntimeTexture? _asyncRef;
        private static TextureReadbackRequest? _asyncWhole;
        private static TextureReadbackRequest? _asyncRect;
        private static TextureReadbackRequest? _asyncAwait;
        private static bool _asyncWholeCb, _asyncRectCb, _asyncAwaitDone;
        private static byte[]? _asyncWholeBytes, _asyncRectBytes, _asyncAwaitBytes;

        [UnmanagedCallersOnly]
        public static int TextureDrawAsyncReadbackHeadless(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var tex = new RuntimeTexture(16, 12, TextureFormat.RGBA8, mipChain: false, linear: false, name: "headless-async");
            bool drawn = TextureDraw.Clear(tex, new Color(0.8f, 0.2f, 0.1f, 0.5f))
                      && TextureDraw.Brush(tex, new TextureBrush(new Vec2(10, 6), new Vec2(10, 6), 3f, 3f, new Color(0.1f, 0.3f, 0.9f, 1f), 1f, 1f, 1f, TextureBlendMode.Alpha));
            bool syncOk = TextureDraw.ReadBack(tex);
            var syncPx = tex.GetPixels32();
            bool wholeCb = false, rectCb = false, errCb = false;
            byte[]? wholeBytes = null;
            byte[]? rectBytes = null;
            var reqWhole = TextureDraw.RequestReadBack(tex, req => { wholeCb = !req.HasError; wholeBytes = req.Bytes; });
            var reqRect = TextureDraw.RequestReadBack(tex, 6, 3, 6, 5, req => { rectCb = !req.HasError; rectBytes = req.Bytes; });
            var reqBad = TextureDraw.RequestReadBack(tex, 12, 0, 8, 4, req => { errCb = req.HasError; });
            var reqNeg = TextureDraw.RequestReadBack(tex, -1, 0, 4, 4);
            var reqZero = TextureDraw.RequestReadBack(tex, 0, 0, 0, 0);
            errCb = errCb && reqNeg.IsDone && reqNeg.HasError && reqZero.IsDone && reqZero.HasError;
            // Overwrite after request to verify snapshot isolation even on CPU fallback.
            TextureDraw.Clear(tex, new Color(0f, 1f, 0f, 1f));
            bool wholeMatch = wholeBytes != null && wholeBytes.Length == 16 * 12 * 4;
            for (int i = 0; wholeMatch && i < syncPx.Length; ++i)
                wholeMatch = wholeBytes![i * 4] == syncPx[i].r && wholeBytes[i * 4 + 1] == syncPx[i].g && wholeBytes[i * 4 + 2] == syncPx[i].b && wholeBytes[i * 4 + 3] == syncPx[i].a;
            bool rectMatch = rectBytes != null && rectBytes.Length == 6 * 5 * 4;
            for (int y = 0; rectMatch && y < 5; ++y)
                for (int x = 0; rectMatch && x < 6; ++x)
                {
                    var sp = syncPx[(3 + y) * 16 + (6 + x)];
                    int off = (y * 6 + x) * 4;
                    rectMatch = rectBytes![off] == sp.r && rectBytes[off + 1] == sp.g && rectBytes[off + 2] == sp.b && rectBytes[off + 3] == sp.a;
                }
            r.Put("ok", $"{drawn} {syncOk} {reqWhole.IsDone} {reqRect.IsDone} {wholeCb} {rectCb}");
            r.Put("match", $"{wholeMatch} {rectMatch}");
            r.Put("bad", $"{reqBad.IsDone} {reqBad.HasError} {errCb}");
            tex.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawAsyncReadbackSetup(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _asyncWholeCb = false; _asyncRectCb = false; _asyncAwaitDone = false;
            _asyncWholeBytes = null; _asyncRectBytes = null; _asyncAwaitBytes = null;
            _asyncTex = new RuntimeTexture(32, 24, TextureFormat.RGBA8, mipChain: false, linear: false, name: "gpu-async");
            _asyncRef = new RuntimeTexture(32, 24, TextureFormat.RGBA8, mipChain: false, linear: false, name: "gpu-async-ref");
            r.Put("ready", (_asyncTex.Id != 0 && _asyncRef.Id != 0).ToString());
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawAsyncReadbackRequest(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var batch = new TextureDrawBatch();
            batch.Clear(new Color(0.8f, 0.2f, 0.1f, 0.5f))
                 .Brush(new TextureBrush(new Vec2(20, 12), new Vec2(20, 12), 5f, 5f, new Color(0.1f, 0.3f, 0.9f, 1f), 1f, 1f, 1f, TextureBlendMode.Alpha));
            bool d1 = batch.Flush(_asyncTex!);
            _asyncWhole = TextureDraw.RequestReadBack(_asyncTex!, req => { _asyncWholeCb = !req.HasError; _asyncWholeBytes = req.Bytes; });
            _asyncRect = TextureDraw.RequestReadBack(_asyncTex!, 16, 8, 10, 8, req => { _asyncRectCb = !req.HasError; _asyncRectBytes = req.Bytes; });
            _asyncAwait = TextureDraw.RequestReadBack(_asyncTex!, 16, 8, 10, 8);
            ReadbackAwaits.Then(_asyncAwait, req => { _asyncAwaitDone = !req.HasError; _asyncAwaitBytes = req.Bytes; });
            // Overwrite tex with green right after queuing the readbacks; bytes must reflect the pre-overwrite frame.
            bool d2 = TextureDraw.Clear(_asyncTex!, new Color(0f, 1f, 0f, 1f));
            var bad = TextureDraw.RequestReadBack(_asyncTex!, 28, 0, 10, 4);
            // Same initial ops on _asyncRef for sync control later (after async frames finish).
            batch.Clear(new Color(0.8f, 0.2f, 0.1f, 0.5f))
                 .Brush(new TextureBrush(new Vec2(20, 12), new Vec2(20, 12), 5f, 5f, new Color(0.1f, 0.3f, 0.9f, 1f), 1f, 1f, 1f, TextureBlendMode.Alpha));
            bool d3 = batch.Flush(_asyncRef!);
            r.Put("queued", $"{d1} {d2} {d3} {!_asyncWhole.HasError} {!_asyncRect.HasError} {bad.HasError}");
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawAsyncReadbackPump(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Capture.Pump();
            bool allDone = _asyncWholeCb && _asyncRectCb && _asyncAwaitDone
                && _asyncWhole != null && _asyncWhole.IsDone && _asyncRect != null && _asyncRect.IsDone && _asyncAwait != null && _asyncAwait.IsDone;
            r.Put("done", allDone.ToString());
        });

        [UnmanagedCallersOnly]
        public static int TextureDrawAsyncReadbackVerify(byte* utf8, int length) => Call(utf8, length, r =>
        {
            bool refOk = _asyncRef != null && TextureDraw.ReadBack(_asyncRef);
            var refPx = refOk ? _asyncRef!.GetPixels32() : Array.Empty<Color32>();
            bool wholeMatch = _asyncWholeBytes != null && _asyncWholeBytes.Length == 32 * 24 * 4 && refPx.Length == 32 * 24;
            for (int i = 0; wholeMatch && i < refPx.Length; ++i)
                wholeMatch = _asyncWholeBytes![i * 4] == refPx[i].r && _asyncWholeBytes[i * 4 + 1] == refPx[i].g && _asyncWholeBytes[i * 4 + 2] == refPx[i].b && _asyncWholeBytes[i * 4 + 3] == refPx[i].a;
            bool rectMatch = _asyncRectBytes != null && _asyncRectBytes.Length == 10 * 8 * 4 && _asyncAwaitBytes != null && _asyncAwaitBytes.Length == 10 * 8 * 4;
            for (int y = 0; rectMatch && y < 8; ++y)
                for (int x = 0; rectMatch && x < 10; ++x)
                {
                    var sp = refPx[(8 + y) * 32 + (16 + x)];
                    int off = (y * 10 + x) * 4;
                    rectMatch = _asyncRectBytes![off] == sp.r && _asyncRectBytes[off + 1] == sp.g && _asyncRectBytes[off + 2] == sp.b && _asyncRectBytes[off + 3] == sp.a
                             && _asyncAwaitBytes![off] == sp.r && _asyncAwaitBytes[off + 1] == sp.g && _asyncAwaitBytes[off + 2] == sp.b && _asyncAwaitBytes[off + 3] == sp.a;
                }
            r.Put("verify", $"{refOk} {wholeMatch} {rectMatch} {_asyncWhole?.Width}x{_asyncWhole?.Height} {_asyncRect?.Width}x{_asyncRect?.Height}");
            _asyncTex?.Destroy(); _asyncTex = null;
            _asyncRef?.Destroy(); _asyncRef = null;
            _asyncWhole = null; _asyncRect = null; _asyncAwait = null;
            _asyncWholeBytes = null; _asyncRectBytes = null; _asyncAwaitBytes = null;
        });

        [UnmanagedCallersOnly]
        public static int ControlNameInputActions(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            Services.EndFrame(0);

            using var map = new InputActionMap("fly");
            var roll = map.Add("Roll", InputActionKind.Axis).Bind("<Joystick>/stick/x");
            var pitch = map.Add("Pitch", InputActionKind.Axis).Bind("<Joystick>/stick/y");
            var throttle = map.Add("Throttle", InputActionKind.Axis).Bind("<Joystick>/z");
            var yaw = map.Add("Yaw", InputActionKind.Axis).Bind("<Joystick>/twist");
            var hatUp = map.Add("HatUp", InputActionKind.Button).Bind("<Joystick>/hat/up");
            var fire = map.Add("Fire", InputActionKind.Button).Bind("<Joystick>/trigger");
            var five = map.Add("Five", InputActionKind.Button).Bind("<Joystick>/button5");
            var alias = map.Add("Alias", InputActionKind.Button).Bind("<Joystick>/button0");
            var primX = map.Add("PrimX", InputActionKind.Axis).Bind("<Touchscreen>/primaryTouch/position/x");
            var primPress = map.Add("PrimPress", InputActionKind.Button).Bind("<Touchscreen>/primaryTouch/press");
            var tap = map.Add("Tap", InputActionKind.Button).Bind("<Touchscreen>/primaryTouch/tap");
            var oneX = map.Add("OneX", InputActionKind.Axis).Bind("<Touchscreen>/touch1/position/x");
            var anyPress = map.Add("AnyPress", InputActionKind.Button).Bind("<Touchscreen>/touch*/press");
            var anyPressure = map.Add("AnyPressure", InputActionKind.Axis).Bind("<Touchscreen>/touch*/pressure");
            var ptrX = map.Add("PtrX", InputActionKind.Axis).Bind("<Pointer>/position/x");
            var ptrPress = map.Add("PtrPress", InputActionKind.Button).Bind("<Pointer>/press");
            map.Enable();

            static string F(float v) => (v == 0f ? 0f : v).ToString("0.###", CultureInfo.InvariantCulture);
            void Frame() { Jage.Input.Input.Update(); }
            void End() { Services.EndFrame(0); }

            Jage.Input.Input.Inject(Mouse.Current, new MouseState { HasPosition = true, Position = new Vec2(12, 34), Buttons = 1 });
            Frame();
            r.Put("mouse", $"{Joystick.Current == null} {F(roll.Value)} {fire.IsPressed} {F(ptrX.Value)} {ptrPress.IsPressed} {ptrPress.ActiveDevice}");
            End();
            Jage.Input.Input.Inject(Mouse.Current, new MouseState { HasPosition = true, Position = new Vec2(12, 34) });

            var stick = Joystick.AddVirtual();
            bool injected = Jage.Input.Input.Inject(stick, new JoystickState { Stick = new Vec2(0.6f, -0.5f), Z = 1f, Twist = -1f, Hat = new Vec2(0f, 1f) }.WithButton(0).WithButton(5));
            Frame();
            r.Put("stick",
                $"{injected} {Joystick.Current?.Slot} {F(roll.Value)} {F(pitch.Value)} {F(throttle.Value)} {F(yaw.Value)} {hatUp.IsPressed} " +
                $"{fire.IsPressed} {fire.WasPressed} {five.IsPressed} {alias.IsPressed} {fire.ActiveDevice} {stick.Trigger.WasPressed} {stick.Button(5).Path}");
            End();
            r.Put("stick.last", map.LastDevice.ToString());
            Jage.Input.Input.Inject(stick, new JoystickState { Stick = new Vec2(0.1f, 0f) }.WithButton(5));
            Frame();
            r.Put("release", $"{F(roll.Value)} {fire.IsPressed} {fire.WasReleased} {five.IsPressed} {five.WasReleased}");
            End();
            map.JoystickSlot = 0;
            Frame();
            r.Put("slot", $"{map.JoystickSlot} {five.IsPressed} {Joystick.At(0).IsConnected}");
            End();
            map.JoystickSlot = -1;
            stick.RemoveVirtual();

            Jage.Input.Input.InjectTouch(5, TouchPhase.Began, new Vec2(40, 50), 0.3f);
            Jage.Input.Input.InjectTouch(6, TouchPhase.Began, new Vec2(100, 60), 0.4f);
            Frame();
            bool gotPrimary = Jage.Input.Input.TryGetPrimaryTouch(out Touch primary);
            bool gotOne = Jage.Input.Input.TryGetTouchInSlot(1, out Touch one);
            r.Put("touch",
                $"{gotPrimary} {primary.Id} {gotOne} {one.Id} {Jage.Input.Input.TryGetTouchInSlot(2, out _)} {F(primX.Value)} {primPress.IsPressed} {primPress.WasPressed} " +
                $"{F(oneX.Value)} {anyPress.IsPressed} {F(anyPressure.Value)} {F(ptrX.Value)} {ptrPress.IsPressed} {tap.IsPressed} {primPress.ActiveDevice}");
            End();
            Jage.Input.Input.InjectTouch(5, TouchPhase.Ended, new Vec2(40, 50));
            Frame();
            r.Put("lift", $"{F(primX.Value)} {primPress.IsPressed} {primPress.WasReleased} {anyPress.IsPressed} {F(oneX.Value)}");
            End();
            Frame();
            r.Put("after", $"{Jage.Input.Input.TryGetPrimaryTouch(out _)} {F(primX.Value)} {anyPress.IsPressed} {Jage.Input.Input.TryGetTouchInSlot(0, out _)} {F(oneX.Value)}");
            End();
            Jage.Input.Input.InjectTouch(6, TouchPhase.Ended, new Vec2(100, 60));
            Frame();
            End();
            Frame();
            End();
            Jage.Input.Input.InjectTouch(7, TouchPhase.Began, new Vec2(20, 20));
            Jage.Input.Input.InjectTouch(7, TouchPhase.Ended, new Vec2(22, 20));
            Frame();
            bool gotTap = Jage.Input.Input.TryGetPrimaryTouch(out Touch tapped);
            r.Put("tap", $"{gotTap} {tapped.IsTap} {tap.IsPressed} {tap.WasPressed} {primPress.IsPressed}");
            End();
            Frame();
            r.Put("tap.after", $"{tap.IsPressed} {tap.WasReleased}");
            End();

            Jage.Input.Input.Inject(Pen.Current, new PenState { Id = 3, Phase = TouchPhase.Stationary, Position = new Vec2(70, 80), InRange = true });
            Frame();
            string hover = $"{F(ptrX.Value)} {ptrPress.IsPressed}";
            End();
            Jage.Input.Input.Inject(Pen.Current, new PenState { Id = 3, Phase = TouchPhase.Began, Position = new Vec2(75, 80), Pressure = 0.5f, InRange = true });
            Frame();
            r.Put("pen", $"{hover} {F(ptrX.Value)} {ptrPress.IsPressed} {ptrPress.WasPressed} {ptrPress.ActiveDevice} {primPress.IsPressed}");
            End();

            string json = map.ToJson();
            bool parsed = InputActionMap.TryParse(json, out var copy, out _);
            bool jsonOk = parsed && copy.ToJson() == json && copy.Actions.Count == map.Actions.Count;
            var buf = new RebindConflict[8];
            int stickConflicts = map.FindConflicts("<Joystick>/stick/right", buf);
            int triggerConflicts = map.FindConflicts("<Joystick>/button0", buf);
            int hatConflicts = map.FindConflicts("<Joystick>/hat/right", buf);
            int unknown = 0;
            foreach (string path in new[] { "<Joystick>/button16", "<Joystick>/button05", "<Joystick>/stick/z", "<Touchscreen>/touch10/press", "<Touchscreen>/touch1/tap",
                                            "<Touchscreen>/touch*/tap", "<Touchscreen>/press", "<Pointer>/pressure", "<Pointer>/tap" })
            {
                try { map.FindConflicts(path, buf); }
                catch (ArgumentException) { ++unknown; }
            }
            five.SetBinding(0, "<Joystick>/button15");
            string ovJson = map.OverridesToJson();
            bool ovOk = parsed && copy.ApplyOverrides(ovJson, out _) && copy["Five"].Bindings[0].Path == "<Joystick>/button15";
            using var second = new InputActionMap("fly-second");
            second.Add("Fire", InputActionKind.Button).Bind("<Joystick>/trigger");
            map.JoystickSlot = 0;
            second.JoystickSlot = 1;
            int otherSlot = second.FindConflicts("<Joystick>/trigger", buf, fire);
            second.JoystickSlot = 0;
            int sameSlot = second.FindConflicts("<Joystick>/trigger", buf, fire);
            map.JoystickSlot = -1;
            r.Put("meta", $"{jsonOk} {stickConflicts} {triggerConflicts} {hatConflicts} {unknown} {ovOk} {otherSlot} {sameSlot}");
            r.Put("display",
                $"{fire.DisplayBinding(InputDevice.Joystick)}|{five.DisplayBinding(InputDevice.Joystick)}|{roll.DisplayBinding(InputDevice.Joystick)}|" +
                $"{tap.DisplayBinding(InputDevice.Touchscreen)}|{ptrPress.DisplayBinding(InputDevice.Pointer)}");
            if (parsed) copy.Dispose();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
        });
    }

    // await stays out of the fixture's unsafe context
    internal static class ReadbackAwaits
    {
        internal static async void Then(TextureReadbackRequest req, Action<TextureReadbackRequest> after) => after(await req);
    }

    internal static class SceneAwaits
    {
        internal static async void Then(SceneLoad load, Action<Scene> after) => after(await load);

        internal static async System.Threading.Tasks.Task Setup(SceneLoad load, System.Collections.Generic.List<string> seen)
        {
            await load.Ready;
            seen.Add("ready");
            Scene scene = await load;
            if (scene.IsLoaded) seen.Add("setup");
        }

        internal static async void Chain(SceneLoad load, int main, System.Collections.Generic.List<string> seen, bool[] finished)
        {
            void Seen(string what) => seen.Add(what + (System.Environment.CurrentManagedThreadId == main ? " main" : " off"));
            await load.Ready;
            Seen("ready");
            load.AllowActivation = true;
            Scene scene = await load;
            Seen(scene.IsValid ? "load" : "load-failed");
            await Jage.Scenes.UnloadAsync(scene);
            Seen("unload");
            finished[0] = true;
        }
    }
}
