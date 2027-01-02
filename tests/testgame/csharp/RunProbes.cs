#if JAGE_ENGINE_SERVICES
using System.Globalization;
using System.IO;
using System.Text;
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.Rendering;

namespace TestGame
{
#pragma warning disable JAGE0001, JAGE0018  // test probes: their traces allocate
    // engine/player/tests: the steps a simulation ran, raised by StepTrace each step (the input script's frame contract)
    [Component("TgStepCount")] public partial struct TgStepCount { public uint steps; }

    // engine/player/tests world_default.py (hook "world-default"): what World.Default and Simulation.Default answer in a played game
    internal sealed class WorldDefaultProbe : ISystem
    {
        private readonly string _path;
        private int _frame;
        public WorldDefaultProbe(string path) { _path = path; }

        public void Declare(SystemBuilder b) => b.Name("tg-world-default").Group(SystemGroup.Presentation);

        public void OnUpdate(ref SystemContext ctx)
        {
            ++_frame;
            if (_frame == 3)
            {
                string text = "count " + World.Default.EntityCount.ToString(CultureInfo.InvariantCulture) + "\nsame " + (World.Default == ctx.World ? "true" : "false") +
                              "\nsimulation " + (Simulation.Default.IsValid ? "true" : "false") + "\n";
                File.WriteAllText(_path, text, new UTF8Encoding(false));
            }
            if (_frame == 4) Application.Quit(7);
        }
    }

    // engine/player/tests fail_on.py (hooks "missing-clip", "missing-clip-quit"): a source that plays a clip id no asset has, from step 2;
    // the second quits with the game's own code 7 at step 20
    internal sealed class MissingClip : ISystem
    {
        private readonly bool _quit;
        public MissingClip(bool quit) { _quit = quit; }

        public void Declare(SystemBuilder b) => b.Name("tg-missing-clip").Order(8);

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_quit && ctx.Step == 20) Application.Quit(7);
            if (ctx.Step != 2) return;
            World w = ctx.World;
            Entity e = w.Create<Jage.Components.AudioSource>();
            ref var s = ref w.Get<Jage.Components.AudioSource>(e);
            s.clip = new AssetRef { id = 0x5EED000000000001UL };
            s.volume = 1;
            s.pitch = 1;
            s.playing = true;
        }
    }

    // engine/player/tests input_devices.py, trace kind "steps": every fixed step's frame, Step, Cycle and Z, and the step counter
    internal sealed class StepTrace : ISystem
    {
        private readonly Simulation _simulation;
        private Entity _counter;
        internal readonly StringBuilder Lines = new();
        public StepTrace(Simulation simulation) { _simulation = simulation; }

        public void Declare(SystemBuilder b) => b.Name("tg-step-trace").Order(9);

        public void OnUpdate(ref SystemContext ctx)
        {
            World w = ctx.World;
            if (_counter == Entity.Null) _counter = w.Create<TgStepCount>();
            ++w.Get<TgStepCount>(_counter).steps;
            ulong frame = _simulation.FrameCount;  // counted as the frame starts, before its steps
            Lines.Append("step ").Append(frame.ToString(CultureInfo.InvariantCulture)).Append('|').Append(ctx.Step.ToString(CultureInfo.InvariantCulture)).Append('|')
                 .Append(ctx.Cycle.ToString(CultureInfo.InvariantCulture)).Append('|').Append(Keyboard.Current[Key.Z].IsPressed ? '1' : '0').Append('\n');
        }
    }

    // engine/player/tests script_render_objects.py (hook "script-render-objects"): script-created mesh, material, texture, render texture and property block
    internal sealed class ScriptRenderObjectsProbe : ISystem
    {
        private int _frame;
        private Mesh? _emptyMesh, _clearedMesh;
        private Material? _mat;
        private RuntimeTexture? _tex;
        private RenderTexture? _rt;
        private Entity _emptyEntity, _clearedEntity, _goneEntity, _restoredEntity;
        private Mesh? _reassignedMesh;
        private ulong _goneMatId;

        public void Declare(SystemBuilder b) => b.Name("tg-script-render-objects").Group(SystemGroup.Presentation);

        public void OnUpdate(ref SystemContext ctx)
        {
            ++_frame;
            World w = ctx.World;
            string? recordPath = System.Environment.GetEnvironmentVariable("JAGE_SCRIPT_RENDER_RECORD_PATH");
            string? recordMode = System.Environment.GetEnvironmentVariable("JAGE_SCRIPT_RENDER_RECORD_MODE");
            if (_frame == 1)
            {
                _emptyMesh = new Mesh { Name = "placeholder_hull" };
                _clearedMesh = new Mesh { Name = "chunk_mesh" };
                _clearedMesh.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(1, 0, 0), new Vec3(0, 1, 0) });
                _clearedMesh.SetTriangles(new[] { 0, 1, 2 });
                _mat = new Material("Lit") { Name = "deck_mat" };
                _tex = new RuntimeTexture(4, 4) { Name = "sail_tex" };
                _mat.SetTexture("_BaseMap", _tex);
                _rt = new RenderTexture(8, 8) { Name = "mirror_rt" };
                _rt.Release();
                _mat.SetTexture("_DetailMap", _rt);

                _emptyEntity = w.Create<Transform, MeshRenderer>();
                w.Get<Transform>(_emptyEntity) = new Transform { position = new Vec3(0, 0, -3), rotation = Quat.Identity, scale = Vec3.One };
                Renderers.SetMesh(w, _emptyEntity, _emptyMesh);
                Renderers.SetMaterial(w, _emptyEntity, _mat);

                _clearedEntity = w.Create<Transform, MeshRenderer>();
                w.Get<Transform>(_clearedEntity) = new Transform { position = new Vec3(1, 0, -3), rotation = Quat.Identity, scale = Vec3.One };
                Renderers.SetMesh(w, _clearedEntity, _clearedMesh);
                Renderers.SetMaterial(w, _clearedEntity, _mat);

                var pb = new PropertyBlock();
                pb.SetFloat("_Metallic", 0.5f);
                pb.SetTexture("_BaseMap", _tex);
                Renderers.SetPropertyBlock(w, _clearedEntity, pb);

                var gone = new Material("Lit") { Name = "gone_mat" };
                _goneMatId = gone.Id;
                _goneEntity = w.Create<Transform, MeshRenderer>();
                w.Get<Transform>(_goneEntity) = new Transform { position = new Vec3(-1, 0, -3), rotation = Quat.Identity, scale = Vec3.One };
                Renderers.SetMesh(w, _goneEntity, _clearedMesh);
                Renderers.SetMaterial(w, _goneEntity, gone);
                gone.Destroy();

                if (!string.IsNullOrEmpty(recordPath) && recordMode == "save")
                {
                    File.WriteAllText(recordPath, SaveRecords.Capture(w, _clearedEntity), Encoding.UTF8);
                }
                else if (!string.IsNullOrEmpty(recordPath) && recordMode == "restore")
                {
                    _restoredEntity = w.Create<Transform, MeshRenderer>();
                    string json = File.ReadAllText(recordPath, Encoding.UTF8);
                    bool applied = SaveRecords.Apply(w, _restoredEntity, json);
                    MeshRenderer mr = w.Get<MeshRenderer>(_restoredEntity);
                    if (!applied || mr.mesh.id != 0 || mr.material.id != 0)
                        Log.Error("script-render-probe", $"restored record kept script-local ids: applied={applied} mesh={mr.mesh.id:x} mat={mr.material.id:x}");

                    Entity foreign = w.Create<Transform, MeshRenderer>();
                    w.Get<Transform>(foreign) = new Transform { position = new Vec3(2, 0, -3), rotation = Quat.Identity, scale = Vec3.One };
                    ref MeshRenderer fmr = ref w.Get<MeshRenderer>(foreign);
                    fmr.mesh = new AssetRef { id = 0x53464C000000CAFEUL };
                    fmr.material = new AssetRef { id = 0x53464C000000CAFFUL };
                }
            }
            else if (_frame == 3)
            {
                _clearedMesh?.Clear();
                _ = Renderers.Bounds(w, _emptyEntity);
                _ = Material.Of(_goneMatId);
            }
            else if (_frame == 5 && !string.IsNullOrEmpty(recordPath) && recordMode == "restore" && _restoredEntity.Id != 0 && w.Has<MeshRenderer>(_restoredEntity))
            {
                _reassignedMesh = new Mesh { Name = "rebuilt_ship" };
                _reassignedMesh.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(0.5f, 0, 0), new Vec3(0, 0.5f, 0) });
                _reassignedMesh.SetTriangles(new[] { 0, 1, 2 });
                Renderers.SetMesh(w, _restoredEntity, _reassignedMesh);
                if (_mat is not null) Renderers.SetMaterial(w, _restoredEntity, _mat);
            }
        }
    }

    // services.units_events: the n-th game's documents, made by its code inside another game's call, "probe-<what>-doc-<n>"
    internal sealed class UnitsProbe : ISystem
    {
        private const string Subsystem = "units-probe";
        private readonly int _number;
        private bool _done;
        private UnitsProbe(int number) { _number = number; }
        private static void Make(string what, int number) => new Jage.UI.Document().Root.Name = "probe-" + what + "-doc-" + number.ToString(CultureInfo.InvariantCulture);
        private static int ProbeNumber()
        {
            int n = (System.AppContext.GetData("jage.testgame.units-probes") as int? ?? 0) + 1;
            System.AppContext.SetData("jage.testgame.units-probes", n);
            return n;
        }

        // hook "units-event-and-tween": every game handles the event and the change of streamed world the first one raises, and has a tween with a callback
        internal static void EventAndTween(GameSetup game)
        {
            int n = ProbeNumber();
            Log.Emitted += (_, sub, _) => { if (sub == Subsystem) Make("event", n); };
            Scenes.StreamedWorldChanged += (_, _) => Make("streamed", n);
            game.Add(new UnitsProbe(n));
        }
        public void Declare(SystemBuilder b) => b.Name("tg-units-probe").Group(SystemGroup.Simulation);
        public void OnUpdate(ref SystemContext ctx)
        {
            if (_done) return;
            _done = true;
            if (_number == 1) Log.Info(Subsystem, "raised");
            Jage.Tweens.Tweens.Delay(ctx.World, 0.01f, this, static probe => Make("tween", probe._number));
        }

        // hook "units-nested": code of the first game after its await raises the event; the second one's handler binds the first one's map and awaits a tween
        internal static void Nested(GameSetup game)
        {
            World w = game.World;
            if (ProbeNumber() != 1)
            {
                Log.Emitted += (_, sub, _) =>
                {
                    if (sub != Subsystem) return;
                    Make("event", 2);
                    if (InputActionMap.Find("probe-map-1") is { } first && first.TryGet("jump", out var jump)) jump!.AddBinding("<Keyboard>/g");
                    _ = Later(w);
                };
                return;
            }
            var map = new InputActionMap("probe-map-1");
            map.Add("jump", InputActionKind.Button);
            map.BindingsChanged += _ => Make("bound", 1);
            Behaviours.Install(game);
            Behaviours.RunAsync(Behaviours.Attach(w, w.Create(), new EndOfFrameMover()), Raise);
        }
        private static async System.Threading.Tasks.Task Raise(FrameAwaitables wait)
        {
            await wait.FixedStep();
            Log.Info(Subsystem, "raised");
            Make("await", 1);
        }
        private static async System.Threading.Tasks.Task Later(World w)
        {
            await Jage.Tweens.Tweens.Delay(w, 0.01f).WithCancellation(w, default);
            Make("late", 2);
        }

        // hook "units-tween-across-reload": the first load's tween ends after the reload
        internal static void TweenAcrossReload(GameSetup game)
        {
            if (!game.IsReload) Jage.Tweens.Tweens.Delay(game.World, 0.01f, new UnitsProbe(1), static probe => Make("tween", probe._number));
        }
    }

    // engine/scripting/tests scripting.clr_statics (hook "every-static-handler"): the game holds a handler in every static event and game-set callback of the runtime
    internal sealed class StaticHandlersProbe
    {
        private void IgnoreEvent() { }
        private void One<T>(T a) { _ = a; }
        private void Two<T1, T2>(T1 a, T2 b) { _ = a; _ = b; }
        private void Three<T1, T2, T3>(T1 a, T2 b, T3 c) { _ = a; _ = b; _ = c; }
        private bool AllowClose() => true;
        private byte[]? Key(string pack) { _ = pack; return null; }
        private string? Detect() => null;
        private float Roll() => 0.5f;
        private bool Ticket(string endpoint, out string? ticket, out string? why) { _ = endpoint; ticket = null; why = "the probe has no ticket"; return false; }
        private sealed class ProbeOptions : ServerOptions
        {
            public override System.Collections.Generic.IReadOnlyCollection<string> Names { get; } = new[] { "--tg-parsed" };
            public override ServerSettings? Read(string[] args) => null;
        }
        private const string SettersKey = "jage.testgame.static-setters";

        private sealed class ProbeSettings : ServerSettings { }

        // whether this game's code is the one that set the setters, and the next server's settings from outside any game (services.statics_units)
        internal static bool First;
        internal static void SetNext() => ServerSettings.Next = new ProbeSettings { Name = "static-setters" };

        // sets NetWorlds' installer at its first update, where no game is entering, so no unit's release clears it
        internal sealed class InstallerAtUpdate : ISystem
        {
            private readonly NetWorlds.Installer _install;
            private bool _set;
            internal InstallerAtUpdate(StaticHandlersProbe p) { _install = p.Two; }
            public void Declare(SystemBuilder b) => b.Name("tg-installer-at-update").Group(SystemGroup.Simulation);
            public void OnUpdate(ref SystemContext ctx)
            {
                if (_set) return;
                _set = true;
                NetWorlds.SetInstaller(_install);
            }
        }

        internal static void SubscribeAll(StaticHandlersProbe p, GameSetup game)
        {
            Application.LogReceived += p.Three;
            Application.FocusChanged += p.One;
            Application.CloseRequested += p.AllowClose;
            Application.Ending += p.IgnoreEvent;
            Application.Suspending += p.IgnoreEvent;
            Application.Resumed += p.One;
            Application.PipelinesReplayed += p.IgnoreEvent;
            Quality.Changed += p.IgnoreEvent;
            Ar.StationEntered += p.One;
            Ar.StationLeft += p.One;
            Ar.StationSkipped += p.One;
            Jage.Audio.AudioSettings.Changed += p.IgnoreEvent;
            Jage.Audio.MusicPlayer.Cued += p.One;
            Jage.Audio.VoiceOver.SubtitleChanged += p.Two;
            Jage.Audio.VoiceOver.Started += p.Two;
            Jage.Audio.VoiceOver.Ended += p.Two;
            Capture.PhotoWritten += p.One;
            Capture.PhotoFailed += p.Two;
            Capture.RecordingStarted += p.One;
            Capture.RecordingFinished += p.One;
            Capture.RecordingFailed += p.Two;
            Annotations.Saved += p.One;
            Annotations.Failed += p.Two;
            InputDevices.ActiveClassChanged += p.Two;
            InputDevices.KeyboardLayoutChanged += p.IgnoreEvent;
            InputGlyphSets.Changed += p.IgnoreEvent;
            CameraEvents.EndCameraRendering += p.Two;
            Scenes.SceneLoaded += p.Two;
            Scenes.SceneUnloaded += p.One;
            Scenes.ActiveSceneChanged += p.Two;
            Scenes.StreamedWorldChanged += p.Two;
            Sequences.Signal += p.Three;
            Sequences.Finished += p.Two;
            Sequences.SubtitleChanged += p.Two;
            Log.Emitted += p.Three;
            Speech.Started += p.One;
            Speech.Paused += p.One;
            Speech.Resumed += p.One;
            Speech.Finished += p.One;
            Speech.Stopped += p.One;
            Speech.WordBoundary += p.Three;
            Speech.Failed += p.Three;
            Share.Completed += p.Three;
            Keyboard.Current.TextInput += p.One;
            LocalizationManager.Current.LanguageChanged += p.One;
            // a later game's call replaces these, so only the process's first game sets them: its leave must drop its own
            if (System.AppContext.GetData(SettersKey) == null)
            {
                System.AppContext.SetData(SettersKey, true);
                LocalizationManager.Current.DeviceLanguageDetector = SteamLanguages.Detector(p.Detect, p.Detect);
                PackKeys.SetProvider(p.Key);
                Sessions.TicketSource = p.Ticket;
                ServerSettings.Parsers.Add(new ProbeOptions());
                ServerSettings.GameOptions.Add("--tg-option");
                ServerSettings.Next = new ServerSettings { Name = "static-setters" };
                First = true;
                Jage.Audio.AudioDirector.EnsureExists().SetRollSource(p.Roll);
                game.Add(new InstallerAtUpdate(p));
            }
            Behaviours.AfterSceneLoad(p.IgnoreEvent);
            // a host that presents frames: two captures stay pending, one through the runtime's own wrapper
            if (System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_CAPTURE_PENDING") == "1")
            {
                Screen.Capture(p.One);
                Images.CaptureScreen(p.One);
            }
        }
    }

    // engine/player/tests play_waits.py (hook "async-capture-in-play"): requests Screen.Capture and Capture.TakePhoto every 30 play frames
    internal sealed class AsyncCaptureInPlayProbe : ISystem
    {
        private readonly string _dir;
        private int _shown;
        private int _requested;
        private int _screenOk, _screenErr, _photoOk, _photoErr;
        private int _lastWidth, _lastHeight, _lastBytes;

        public AsyncCaptureInPlayProbe(string dir)
        {
            _dir = dir;
            Capture.PhotoWritten += OnPhotoWritten;
            Capture.PhotoFailed += OnPhotoFailed;
        }

        public void Declare(SystemBuilder b) => b.Name("tg-async-capture-in-play").Group(SystemGroup.Presentation);

        private void WriteSummary()
        {
            if (string.IsNullOrEmpty(_dir)) return;
            string text = "requested=" + _requested.ToString(CultureInfo.InvariantCulture) +
                          "\nscreen_ok=" + _screenOk.ToString(CultureInfo.InvariantCulture) +
                          "\nscreen_err=" + _screenErr.ToString(CultureInfo.InvariantCulture) +
                          "\nphoto_ok=" + _photoOk.ToString(CultureInfo.InvariantCulture) +
                          "\nphoto_err=" + _photoErr.ToString(CultureInfo.InvariantCulture) +
                          "\nlast_w=" + _lastWidth.ToString(CultureInfo.InvariantCulture) +
                          "\nlast_h=" + _lastHeight.ToString(CultureInfo.InvariantCulture) +
                          "\nlast_bytes=" + _lastBytes.ToString(CultureInfo.InvariantCulture) + "\n";
            File.WriteAllText(Path.Combine(_dir, "summary.txt"), text, new UTF8Encoding(false));
        }

        private void OnPhotoWritten(string path) { ++_photoOk; WriteSummary(); }
        private void OnPhotoFailed(string path, string reason) { ++_photoErr; WriteSummary(); }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (Application.IsHidden) return;
            ++_shown;
            if (_shown % 30 != 1) return;
            int idx = ++_requested;
            Screen.Capture(req =>
            {
                if (!req.HasError && req.Width > 0 && req.Height > 0 && req.Bytes != null && req.Bytes.Length == req.Width * req.Height * 4)
                {
                    ++_screenOk;
                    _lastWidth = req.Width;
                    _lastHeight = req.Height;
                    _lastBytes = req.Bytes.Length;
                }
                else
                {
                    ++_screenErr;
                }
                WriteSummary();
            });
            if (!string.IsNullOrEmpty(_dir))
            {
                string file = Path.Combine(_dir, "photo-" + idx.ToString(CultureInfo.InvariantCulture) + ".png");
                if (Capture.TakePhoto(file, hud: (idx % 2) == 1) != CaptureStatus.Ok) ++_photoErr;
            }
            WriteSummary();
        }
    }
    // engine/player/tests/tier.cmake: C# Quality.SetTier and live variant/resource Quality.Set checks
    internal sealed class QualityTierProbe : ISystem
    {
        private readonly string _mode;
        private readonly string? _outFile;
        private int _frame;
        private int _changes;
        private string _initialTier = "";
        private string _tiers = "";
        private bool _badRefused;
        private bool _pendingAtAsk;
        private bool _restartAtAsk;
        private bool _reasonAtAsk;
        private bool _subscribed;

        public QualityTierProbe(string mode)
        {
            _mode = mode;
            _outFile = global::System.Environment.GetEnvironmentVariable("JAGE_QUALITY_PROBE_OUT");
        }

        public void Declare(SystemBuilder b) => b.Name("tg-quality-tier").Order(9);
        private void OnQualityChanged() { ++_changes; WriteState(); }

        private void WriteState()
        {
            if (string.IsNullOrEmpty(_outFile)) return;
            string scaleActive = "", msaaActive = "";
            string levelsActive = "", levelsSource = "", filterActive = "", filterSource = "", lodActive = "", lodSource = "";
            foreach (var f in Quality.Features)
            {
                if (f.Key == "render.scale") scaleActive = f.ActiveState;
                if (f.Key == "aa.msaa") msaaActive = f.ActiveState;
                if (f.Key == "shadows.levels") { levelsActive = f.ActiveState; levelsSource = f.Source; }
                if (f.Key == "shadows.filter") { filterActive = f.ActiveState; filterSource = f.Source; }
                if (f.Key == "lod.bias") { lodActive = f.ActiveState; lodSource = f.Source; }
            }
            string summary = $"mode={_mode}\n"
                + $"initial_tier={_initialTier}\n"
                + $"tiers={_tiers}\n"
                + $"bad_refused={_badRefused}\n"
                + $"pending_at_ask={_pendingAtAsk}\n"
                + $"restart_at_ask={_restartAtAsk}\n"
                + $"reason_at_ask={_reasonAtAsk}\n"
                + $"tier={Quality.Tier}\n"
                + $"pending={Quality.ChangePending}\n"
                + $"changes={_changes}\n"
                + $"scale_active={scaleActive}\n"
                + $"msaa_active={msaaActive}\n"
                + $"shadows_levels={Quality.Get("shadows.levels") ?? ""}\n"
                + $"shadows_levels_active={levelsActive}\n"
                + $"shadows_levels_source={levelsSource}\n"
                + $"shadows_filter={Quality.Get("shadows.filter") ?? ""}\n"
                + $"shadows_filter_active={filterActive}\n"
                + $"shadows_filter_source={filterSource}\n"
                + $"ao_thickness={Quality.AoThickness == 0.125f}\n"
                + $"shadow_half_texel={Quality.ShadowLodThreshold == 0.5f}\n"
                + $"lod_bias_active={lodActive}\n"
                + $"lod_bias_source={lodSource}\n";
            File.WriteAllText(_outFile, summary);
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (!_subscribed)
            {
                _subscribed = true;
                Quality.Changed += OnQualityChanged;
                _initialTier = Quality.Tier;
                _tiers = string.Join(",", Quality.Tiers);
                _badRefused = !Quality.SetTier("nonexistent");
            }
            if (_mode == "quality-layers" && _frame == 2)
            {
                Quality.AoThickness = 0.125f;
                Quality.ShadowLodThreshold = 0.5f;
                Quality.TriangleBudget = 2000000000;
                if (Quality.TriangleBudget != 2000000000) throw new global::System.InvalidOperationException("Triangle budget did not reach the requested settings");
                if (!Quality.Set("lod.bias", 0.5f)) throw new global::System.InvalidOperationException("Quality.Set lod.bias failed");
                if (!Quality.Set("shadows.filter", 3)) throw new global::System.InvalidOperationException("Quality.Set game shadows.filter failed");
                if (!Quality.Set("shadows.filter", 1, playerChoice: true)) throw new global::System.InvalidOperationException("Quality.Set player shadows.filter failed");
                if (!Quality.Set("shadows.levels", 4, playerChoice: true)) throw new global::System.InvalidOperationException("Quality.Set player shadows.levels failed");
            }
            if (_frame == 5)
            {
                if (_mode is "quality-tier-high" or "quality-tier-round" or "quality-layers")
                {
                    if (!Quality.SetTier("high")) throw new global::System.InvalidOperationException("Quality.SetTier(high) failed");
                    _pendingAtAsk = Quality.ChangePending;
                }
                else if (_mode == "quality-keys")
                {
                    if (!Quality.Set("render.scale", 0.5f)) throw new global::System.InvalidOperationException("Quality.Set render.scale failed");
                    if (!Quality.Set("aa.msaa", 1)) throw new global::System.InvalidOperationException("Quality.Set aa.msaa failed");
                    _pendingAtAsk = Quality.ChangePending;
                    bool anyRestart = false;
                    int liveReasons = 0;
                    foreach (var f in Quality.Features)
                    {
                        if (f.Key is "render.scale" or "aa.msaa")
                        {
                            if (f.RestartRequired) anyRestart = true;
                            if (f.Reason.Contains("pending live change", global::System.StringComparison.Ordinal)) ++liveReasons;
                        }
                    }
                    _restartAtAsk = anyRestart;
                    _reasonAtAsk = liveReasons == 2;
                }
            }
            if (_mode == "quality-tier-round" && _frame == 40)
            {
                if (!Quality.SetTier("low")) throw new global::System.InvalidOperationException("Quality.SetTier(low) failed");
            }
            ++_frame;
            if (_frame == 115) WriteState();
        }
    }
    // engine/player/tests/hardware_report.cmake: SystemInfo device/driver identity, FrameTimes.CollectGpu, CpuBusyMs and Application.Startup
    internal sealed class HardwareReportProbe : ISystem
    {
        private readonly bool _paced;
        private readonly string? _outFile;
        private readonly FrameTime[] _buf = new FrameTime[1];
        private int _frame;
        private global::System.IDisposable? _gpuHandle;
        private int _beforeFrames, _duringFrames, _afterFrames;
        private int _beforeGpuPositive, _duringGpuPositive, _afterGpuPositive;
        private int _busyPositive;
        private double _maxDuringGpuMs, _sumMainMs, _sumBusyMs;
        private int _pacedSamples;
        private bool _pipelinesReadyStart, _replayInPlayStart, _replayDoneStart;
        private int _pipelinesEvents;
        private global::System.Action? _onPipelinesReplayed;

        public HardwareReportProbe(bool paced)
        {
            _paced = paced;
            _outFile = global::System.Environment.GetEnvironmentVariable("JAGE_HW_PROBE_OUT");
            if (_paced) Application.TargetFrameRate = 30;
        }

        public void Declare(SystemBuilder b) => b.Name("tg-hardware-report").Group(SystemGroup.Presentation);

        public void OnCreate(World world)
        {
            var st = Application.Startup;
            _pipelinesReadyStart = Application.PipelinesReady;
            _replayInPlayStart = st.ReplayInPlay;
            _replayDoneStart = st.ReplayDone;
            _onPipelinesReplayed = () => ++_pipelinesEvents;
            Application.PipelinesReplayed += _onPipelinesReplayed;
        }

        public void OnDestroy()
        {
            if (_onPipelinesReplayed != null) Application.PipelinesReplayed -= _onPipelinesReplayed;
        }

        private void WriteSummary()
        {
            if (string.IsNullOrEmpty(_outFile)) return;
            var st = Application.Startup;
            double meanMain = _pacedSamples > 0 ? _sumMainMs / _pacedSamples : 0;
            double meanBusy = _pacedSamples > 0 ? _sumBusyMs / _pacedSamples : 0;
            string text = $"api={SystemInfo.GraphicsApi}\n"
                + $"name={SystemInfo.GraphicsDeviceName}\n"
                + $"vendor={SystemInfo.GraphicsDeviceVendorId}\n"
                + $"device={SystemInfo.GraphicsDeviceId}\n"
                + $"driver={SystemInfo.GraphicsDriverVersion}\n"
                + $"before_frames={_beforeFrames}\n"
                + $"before_gpu_pos={_beforeGpuPositive}\n"
                + $"during_frames={_duringFrames}\n"
                + $"during_gpu_pos={_duringGpuPositive}\n"
                + $"during_gpu_max={_maxDuringGpuMs.ToString("F4", CultureInfo.InvariantCulture)}\n"
                + $"after_frames={_afterFrames}\n"
                + $"after_gpu_pos={_afterGpuPositive}\n"
                + $"busy_pos={_busyPositive}\n"
                + $"paced_samples={_pacedSamples}\n"
                + $"mean_main_ms={meanMain.ToString("F3", CultureInfo.InvariantCulture)}\n"
                + $"mean_busy_ms={meanBusy.ToString("F3", CultureInfo.InvariantCulture)}\n"
                + $"startup_ready={st.Ready}\n"
                + $"first_frame_ms={st.FirstFrameMs.ToString("F3", CultureInfo.InvariantCulture)}\n"
                + $"first_pixel_ms={st.FirstPixelMs.ToString("F3", CultureInfo.InvariantCulture)}\n"
                + $"shaders_from_source={st.ShadersFromSource}\n"
                + $"shaders_from_library={st.ShadersFromLibrary}\n"
                + $"shaders={st.Shaders}\n"
                + $"pipelines={st.Pipelines}\n"
                + $"shader_ms={st.ShaderMs.ToString("F3", CultureInfo.InvariantCulture)}\n"
                + $"pipeline_ms={st.PipelineMs.ToString("F3", CultureInfo.InvariantCulture)}\n"
                + $"pipelines_ready_start={_pipelinesReadyStart}\n"
                + $"replay_in_play_start={_replayInPlayStart}\n"
                + $"replay_done_start={_replayDoneStart}\n"
                + $"pipelines_ready={Application.PipelinesReady}\n"
                + $"replay_in_play={st.ReplayInPlay}\n"
                + $"replay_done={st.ReplayDone}\n"
                + $"pipelines_events={_pipelinesEvents}\n";
            File.WriteAllText(_outFile, text);
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            uint n = FrameTimes.Latest(1, _buf);
            if (n > 0)
            {
                var t = _buf[0];
                if (t.CpuBusyMs > 0) ++_busyPositive;
                if (_paced)
                {
                    if (_frame >= 4)
                    {
                        _sumMainMs += t.MainThreadMs;
                        _sumBusyMs += t.CpuBusyMs;
                        ++_pacedSamples;
                    }
                }
                else
                {
                    if (_frame >= 2 && _frame < 10)
                    {
                        ++_beforeFrames;
                        if (t.GpuMs > 0) ++_beforeGpuPositive;
                    }
                    else if (_frame >= 14 && _frame < 28)
                    {
                        ++_duringFrames;
                        if (t.GpuMs > 0) { ++_duringGpuPositive; if (t.GpuMs > _maxDuringGpuMs) _maxDuringGpuMs = t.GpuMs; }
                    }
                    else if (_frame >= 31)
                    {
                        ++_afterFrames;
                        if (t.GpuMs > 0) ++_afterGpuPositive;
                    }
                }
            }
            if (!_paced)
            {
                if (_frame == 10) _gpuHandle = FrameTimes.CollectGpu();
                if (_frame == 28 && _gpuHandle != null) { _gpuHandle.Dispose(); _gpuHandle = null; }
            }
            ++_frame;
            if (_frame >= 10) WriteSummary();
        }
    }
#pragma warning restore JAGE0001, JAGE0018
}
#endif
