// The test game in the player window (chapter 26): ships as cubes, a ground plane, a HUD; added only where a screen is bound.
using System;
using System.Collections.Generic;
using Jage;
using Jage.Components;
using Jage.Rendering;
using Jage.UI;

namespace TestGame
{
    public sealed class Presentation : ISystem
    {
        private readonly Dictionary<Entity, Entity> _shown = new();
        private readonly List<(Entity ship, Vec3 at, TgTeam team)> _ships = new();
        private readonly List<Entity> _gone = new();
        internal static ulong LateBuildFirst = ulong.MaxValue, LateBuildSecond = ulong.MaxValue;  // the hook "late-build"
        internal static int StreamMeshes;
        private Entity _streamed;
        internal static bool BuildWhenShown;                                                       // the hook "shown-build"
        internal static int SwitchAtPlayUpdate;  // switch the selected test hook on this update in play
        internal static bool SwitchAlpha;
        internal static bool SwitchOutline;
        internal static bool SwitchClip;  // the hook "clip-late": a clip longer than the streaming threshold loaded there instead
        internal static bool SwitchGraph;  // the hook "graph-late": a copy of a graph material no frame drew, a mesh and a texture made at boot, first drawn there
        private Jage.Rendering.ScreenCaptureRequest? _playShot;  // kept until it is done: the hook's picture of its frame
        internal static bool SwitchUploads;  // the hook "upload-in-play": a HUD image from the boot on, then a mesh, a texture, particles and a new HUD image made there
        internal static bool SwitchSmallTextures;  // the hook "small-textures-in-play": 500 small material textures bound in one frame of play
        private static bool s_playStarted;  // set on the main thread when begin_play emits play_started
        private bool _playStarted;  // LogReceived runs on the emitting main thread in begin_play
        private static int s_pipelinesInPlay;  // "built in play" pipeline lines, raised on the main thread when the next frame accounts its builds
        private System.Diagnostics.Stopwatch? _pipelineWaitClock;  // the alpha-clip hook's hang deadline for that line
        internal static bool AwaitReplay;  // JAGE_TESTGAME_AWAIT_REPLAY=1: the switch hooks end once the list replayed beside play marked pipelines_replayed
        private static volatile bool s_pipelinesReplayed;  // raised on the replay's own thread
        private bool _replayStartReady, _replayStartInPlay, _replayStartDone;
        private bool _replayAtPlayStartReady, _replayEventReady, _replayEventInPlay, _replayEventDone;
        private volatile bool _replayAtMarkReady, _replayAtMarkDone;
        private int _pipelinesReplayedEvents;
        private Action? _onPipelinesReplayed;
        private System.Diagnostics.Stopwatch? _replayWaitClock;  // the hang deadline for that mark
        private System.Diagnostics.Stopwatch? _playWaitClock;  // guards a late-created Presentation against hanging until the frame limit
        private Action<int, string, string>? _onPlayLog;
        private Material? _lateGraph, _lateLit;
        private Mesh? _lateMesh;
        private Query _query;
        private Material? _red, _blue, _floor;
        private int _playUpdates;
        private Document? _hud, _menu;
        private bool _textOnShow;
        private int _lateFaceUpdates = -1;  // the hook "ui-late-hangul": updates since its text's face arrived
        private System.Diagnostics.Stopwatch? _lateFaceClock;
        private Label? _status;
        private bool _entered, _focusTest, _heldBefore, _stale, _cursorTest;
        private int _updates;
        private bool _switchEnded;
        private Vec2 _motion;
        private int _lost, _gained;
        private Action<bool>? _onFocus;

        // the face's arrival is its text measured wider than 0, then 60 updates draw it; a hang deadline of 120 s ends a face that never comes
        private void LateFaceText(Label status)
        {
            const string text = "\uD55C\uAD6D\uC5B4";
            status.Text = text;
            _lateFaceClock ??= System.Diagnostics.Stopwatch.StartNew();
            if (_lateFaceUpdates < 0 && status.MeasureText(text).x > 0) _lateFaceUpdates = 0;
            if (_lateFaceUpdates >= 0 && ++_lateFaceUpdates == 60) Application.Quit(0);
            if (_lateFaceUpdates < 0 && _lateFaceClock.Elapsed.TotalSeconds > 120.0)
            {
                Log.Error("testgame", "the face of the text set in the update did not arrive within 120 s");
                Application.Quit(1);
            }
        }

        private static void ClipWithoutReflections(Material m)
        {
            m.EnableKeyword("_ALPHATEST_ON");
            m.EnableKeyword("_ENVIRONMENTREFLECTIONS_OFF");
        }

        // engine/build/tests: made while the game boots, drawn first at the switch: their pipelines and uploads exist before play
        private void MakeLateObjects()
        {
            Material? tint = Material.FromAsset(Assets.FindPath("materials/tint.material.json"));
            _lateGraph = tint == null ? null : new Material(tint) { Name = "graph-late" };
            var texture = new RuntimeTexture(16, 16, name: "late-texture");
            var pixels = new Color32[16 * 16];
            for (int i = 0; i < pixels.Length; ++i) pixels[i] = (i / 16 + i % 16) % 2 == 0 ? new Color32(250, 200, 40, 255) : new Color32(30, 30, 30, 255);
            texture.SetPixels32(pixels);
            texture.Apply();
            _lateLit = Lit(Color.White);
            _lateLit.SetTexture("_BaseMap", texture);
            _lateMesh = new Mesh("late-quad");
            _lateMesh.SetVertices(new[] { new Vec3(-1, -1, 0), new Vec3(1, -1, 0), new Vec3(1, 1, 0), new Vec3(-1, 1, 0) });
            _lateMesh.SetNormals(new[] { new Vec3(0, 0, -1), new Vec3(0, 0, -1), new Vec3(0, 0, -1), new Vec3(0, 0, -1) });
            _lateMesh.SetUVs(0, new[] { new Vec2(0, 0), new Vec2(1, 0), new Vec2(1, 1), new Vec2(0, 1) });
            _lateMesh.SetTriangles(new[] { 0, 2, 1, 0, 3, 2 });
        }

#pragma warning disable JAGE0001, JAGE0018  // the hooks' late uploads: made once, at the switch a test asks for
        private static RuntimeTexture Checker(int size, Color32 a, string name)
        {
            var texture = new RuntimeTexture(size, size, name: name);
            var pixels = new Color32[size * size];
            for (int i = 0; i < pixels.Length; ++i) pixels[i] = (i / size / 4 + i % size / 4) % 2 == 0 ? a : new Color32(30, 30, 30, 255);
            texture.SetPixels32(pixels);
            texture.Apply();
            return texture;
        }

        private static Image HudImage(Texture texture)
        {
            var image = new Image { Texture = texture };
            image.Style.Width = 32;
            image.Style.Height = 32;
            return image;
        }

        // engine/player/tests: on a frame of play a mesh and a texture drawn, and a new image on the HUD; none of it waits for the GPU
        private void ShowPlayUploads(World w)
        {
            RuntimeTexture texture = Checker(64, new Color32(40, 200, 250, 255), "play-texture");
            Material lit = Lit(Color.White);
            lit.SetTexture("_BaseMap", texture);
            var mesh = new Mesh("play-quad");
            mesh.SetVertices(new[] { new Vec3(-1, -1, 0), new Vec3(1, -1, 0), new Vec3(1, 1, 0), new Vec3(-1, 1, 0) });
            mesh.SetNormals(new[] { new Vec3(0, 0, -1), new Vec3(0, 0, -1), new Vec3(0, 0, -1), new Vec3(0, 0, -1) });
            mesh.SetUVs(0, new[] { new Vec2(0, 0), new Vec2(1, 0), new Vec2(1, 1), new Vec2(0, 1) });
            mesh.SetTriangles(new[] { 0, 2, 1, 0, 3, 2 });
            Entity quad = Primitives.Create(w, PrimitiveShape.Cube);
            Renderers.SetMesh(w, quad, mesh);
            Renderers.SetMaterial(w, quad, lit);
            ref Transform q = ref w.Get<Transform>(quad);
            q.position = new Vec3(0, 8, 0);
            q.rotation = Quat.Identity;
            q.scale = new Vec3(6, 6, 6);
            _hud?.Root.Add(HudImage(texture));
            // a text whose glyphs no page set holds (JAGE_TESTGAME_PLAY_TEXT, a test's choice): rasterised on jobs on the wall clock
            string played = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PLAY_TEXT") ?? "\u822A\u6D77\u56FE\u5FD7";
            _hud?.Root.Add(new Label(played) { Name = "play-text" });
            // engine/player/tests: this frame's picture (JAGE_TESTGAME_PLAY_SHOT=1) settles its missed glyphs for the picture
            if (System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PLAY_SHOT") == "1") _playShot = Jage.Rendering.Images.CaptureScreen();
            // particles: their vertex buffer is a Device buffer created with data on this frame
            Entity sparks = w.Create<Transform, ParticleEmitter>();
            ref Transform st = ref w.Get<Transform>(sparks);
            st.position = new Vec3(0, 8, 0);
            st.rotation = Quat.Identity;
            st.scale = new Vec3(1, 1, 1);
            var main = Jage.Particles.Particles.Main(w, sparks);
            main.StartSize = 0.5f;
            main.MaxParticles = 64;
            Jage.Particles.Particles.Emission(w, sparks).RateOverTime = 60;
            Renderers.SetMaterial(w, sparks, Lit(new Color(1f, 0.8f, 0.2f)));
            Jage.Particles.Particles.Play(w, sparks);
        }

        // engine/player/tests: 500 small asset textures bound through TextureStore in one frame of play, zero GPU waits
        private int ShowSmallTextures(World w)
        {
            int bound = 0;
            Material? last = null;
            for (int i = 0; i < 500; ++i)
            {
                string path = "materials/small-" + i.ToString("D3", System.Globalization.CultureInfo.InvariantCulture) + ".material.json";
                Material? m = Material.FromAsset(Assets.FindPath(path));
                if (m != null) { ++bound; last = m; }
            }
            if (last != null)
            {
                Entity cube = Primitives.Create(w, PrimitiveShape.Cube);
                Renderers.SetMaterial(w, cube, last);
                ref Transform t = ref w.Get<Transform>(cube);
                t.position = new Vec3(0, 8, 0);
                t.rotation = Quat.Identity;
                t.scale = new Vec3(4, 4, 4);
            }
            return bound;
        }
#pragma warning restore JAGE0001, JAGE0018

        private void ShowLateObjects(World w)
        {
            Entity cube = Primitives.Create(w, PrimitiveShape.Cube);
            Renderers.SetMaterial(w, cube, _lateGraph);
            ref Transform c = ref w.Get<Transform>(cube);
            c.position = new Vec3(-8, 0, 0);
            c.rotation = Quat.Identity;
            c.scale = new Vec3(6, 6, 6);
            Entity quad = Primitives.Create(w, PrimitiveShape.Cube);
            Renderers.SetMesh(w, quad, _lateMesh);
            Renderers.SetMaterial(w, quad, _lateLit);
            ref Transform q = ref w.Get<Transform>(quad);
            q.position = new Vec3(8, 0, 0);
            q.rotation = Quat.Identity;
            q.scale = new Vec3(6, 6, 6);
        }

        public void Declare(SystemBuilder b) => b.Name("tg-presentation").Order(6).Doc("shows the ships in the player window");

        private Mesh? _drawQuad;
        private Material? _drawInk;
        private int _drawFrames;
        private Material? _loaderMaterial;
        public void OnCreate(World world)
        {
            _query = world.Query<TgPosition, TgTag>();
            string? hook = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK");
            _red = new Material(hook == "outline-late" ? "Toon" : "Lit");
            if (hook == "draw-annotation")
            {
                _drawInk = new Material("Unlit");
                _drawInk.SetColor("_BaseColor", new Color(1, 0, 1));
                _drawQuad = new Mesh("draw-quad");
                _drawQuad.SetVertices(new[] { new Vec3(-1, -1, 0), new Vec3(1, -1, 0), new Vec3(1, 1, 0), new Vec3(-1, 1, 0) });
                _drawQuad.SetTriangles(new[] { 0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2 });
            }
            if (hook == "render-handover") _loaderMaterial = _red;
            _red.SetColor("_BaseColor", new Color(0.85f, 0.18f, 0.12f));
            _red.SetFloat("_Smoothness", 0.5f);
            _blue = Lit(new Color(0.12f, 0.35f, 0.9f));
            Entity ground = Primitives.Create(world, PrimitiveShape.Plane);
            ref Transform g = ref world.Get<Transform>(ground);
            g.position = new Vec3(0, -52, 0);
            g.rotation = Quat.Identity;
            g.scale = new Vec3(14, 1, 14);
            Material floor = Lit(new Color(0.42f, 0.44f, 0.4f));
            // engine/build/tests: a Lit variant no census of the test game draws (alpha clip without environment reflections: the world stage's
            // leaf cards clip with them), so a built player asks for a shader its pack lacks; "alpha-test-shipping" switches it on in a shipping
            // player only, which the build's own check plays and its census does not
            if (hook == "alpha-test" || (hook == "alpha-test-shipping" && !Application.IsDebugBuild)) ClipWithoutReflections(floor);
            if (hook == "blend-red" || hook == "blend-blue")
            {
                ClipWithoutReflections(floor);
                floor.EnableKeyword("_SURFACE_TYPE_TRANSPARENT");
                floor.SetColor("_BaseColor", hook == "blend-red" ? new Color(1f, 0f, 0f, 0.8f) : new Color(0f, 0f, 1f, 0.8f));
            }
            if (hook == "graph-late") MakeLateObjects();
            bool bootImage = hook == "upload-in-play";  // Game.Setup sets SwitchUploads after this runs
            Renderers.SetMaterial(world, ground, floor);
            _floor = floor;
            _hud = new Document();
            _hud.Panel = new PanelSettings { ScaleMode = PanelScaleMode.ConstantPhysicalSize };  // points: a 44 point pad key is about 7 mm on a phone
            var bar = new Element { Name = "hud" };
            bar.Style.Position = Position.Absolute;
            bar.Style.Left = 12;
            bar.Style.Top = 12;
            bar.Style.PaddingLeft = 10;
            bar.Style.PaddingRight = 10;
            bar.Style.PaddingTop = 6;
            bar.Style.PaddingBottom = 6;
            bar.Style.BackgroundColor = new Color(0.05f, 0.06f, 0.08f, 0.75f);
            _status = new Label("JAGE test game");
            _status.Style.Color = Color.White;
            _status.Style.FontSize = 18;
            bar.Add(_status);
            bar.Add(new Label("Marker width"));
            var width = new NumberField { Name = "marker-width", LowValue = 1, HighValue = 1000, DecimalPlaces = 1, Unit = "mm" };
            width.SetValueWithoutNotify(100);
            width.Style.Width = 180;
            width.OnConfirmed(value => Log.Info("testgame", "marker width confirmed: " + value.ToString("F1", System.Globalization.CultureInfo.InvariantCulture) + " mm"));
            bar.Add(width);
            // engine/player/tests: a second default face beside the Latin one, read at load with it
            if (hook == "ui-kana")
            {
                var kana = new Label("\u3042\u3044\u3046\u3048\u304A") { Name = "kana" };
                kana.SetAttribute("lang", "ja");
                bar.Add(kana);
            }
            // engine/player/tests: the only text is one in a project font, which the test adds to a copy of the project
            if (hook == "ui-project-font")
            {
                _hud.AddStyle(new StyleSheet("project-font", ".project-font { font-family: \"ProjectThai\"; font-size: 24px; color: #ffffff; }"));
                var shown = new Label("\u0E01\u0E02\u0E04\u0E07") { Name = "project-font-text" };
                shown.AddClass("project-font");
                _hud.Root.Add(shown);
            }
            else _hud.Root.Add(bar);
            if (bootImage) _hud.Root.Add(HudImage(Checker(32, new Color32(250, 120, 40, 255), "boot-image")));
            // engine/player/tests: images whose pixels come from a decode, which the splash waits for
            if (hook == "ui-asset-image" || hook == "ui-asset-image-pair" || hook == "ui-image-rehold" || hook == "ui-cover-key") _hud.Root.Add(HeldImage("held-icon"));
            if (hook == "ui-asset-image-pair") _hud.Root.Add(HeldImage("held-flag"));
            _focusTest = Array.IndexOf(Application.CommandLineArgs, "--focus-quit") >= 0;
            _cursorTest = Array.IndexOf(Application.CommandLineArgs, "--cursor-quit") >= 0;
            if (_focusTest || Array.IndexOf(Application.CommandLineArgs, "--click-quit") >= 0) AddQuitButton();
            if (hook == "emission-late" || hook == "outline-late" || hook == "lit-width-late" || hook == "alpha-late" || hook == "clip-late" || hook == "graph-late" || hook == "upload-in-play" || hook == "small-textures-in-play")
            {
                _playStarted = s_playStarted;
                AwaitReplay = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_AWAIT_REPLAY") == "1";
                if (AwaitReplay)
                {
                    var st0 = Application.Startup;
                    _replayStartReady = Application.PipelinesReady;
                    _replayStartInPlay = st0.ReplayInPlay;
                    _replayStartDone = st0.ReplayDone;
                    _onPipelinesReplayed = () =>
                    {
                        ++_pipelinesReplayedEvents;
                        _replayEventReady = Application.PipelinesReady;
                        var stEv = Application.Startup;
                        _replayEventInPlay = stEv.ReplayInPlay;
                        _replayEventDone = stEv.ReplayDone;
                    };
                    Application.PipelinesReplayed += _onPipelinesReplayed;
                }
                _onPlayLog = (severity, subsystem, message) =>
                {
                    if (subsystem == "startup" && message.StartsWith("play_started ", StringComparison.Ordinal))
                    {
                        if (AwaitReplay) _replayAtPlayStartReady = Application.PipelinesReady;
                        s_playStarted = true;
                        _playStarted = true;
                    }
                    else if (subsystem == "startup" && message.StartsWith("pipelines_replayed ", StringComparison.Ordinal))
                    {
                        if (AwaitReplay)
                        {
                            _replayAtMarkReady = Application.PipelinesReady;
                            _replayAtMarkDone = Application.Startup.ReplayDone;
                        }
                        s_pipelinesReplayed = true;
                    }
                    else if (subsystem == "player" && message.StartsWith("built in play, ", StringComparison.Ordinal) && message.Contains(": pipeline ", StringComparison.Ordinal))
                        ++s_pipelinesInPlay;
                };
                Application.LogReceived += _onPlayLog;
            }
            if (!_focusTest) return;
            _onFocus = focused => { if (focused) ++_gained; else ++_lost; };
            Application.FocusChanged += _onFocus;
        }

        // The pointer tests' button (chapter 26, "Tests"): a panel that scales with the screen, as a game's menu, a button over its centre.
        // A click ends the run with 7 when the mouse entered the button and stands on it, or a touch contact stands on it, in pixels; else 8.
        private void AddQuitButton()
        {
            _menu = new Document();
            _menu.Panel = new PanelSettings { ScaleWithScreen = true, ReferenceSize = new Vec2(640, 360), Match = 1f };
            var quit = new Button(() =>
            {
                float sx = Screen.Width / 640f, sy = Screen.Height / 360f;
                bool Inside(Vec2 p) => p.x >= 220 * sx && p.x <= 420 * sx && p.y >= 150 * sy && p.y <= 210 * sy;
                bool on = _entered && Inside(Jage.Input.Mouse.Current.Position);
                for (uint i = 0; i < Jage.Input.Input.TouchCount; ++i)
                    if (Jage.Input.Input.GetTouch(i, out var touch) && !touch.IsMouse && Inside(touch.Position)) on = true;
                // the focus test (--focus-quit): W was held, the focus went and came back once each, and W was never down after it went
                bool focus = !_focusTest || (_heldBefore && !_stale && _lost == 1 && _gained == 1);
                Application.Quit(!on ? 8 : focus ? 7 : 9);
            }) { Name = "quit", Text = "quit" };
            quit.Style.Position = Position.Absolute;
            quit.Style.Left = 220;
            quit.Style.Top = 150;
            quit.Style.Width = 200;
            quit.Style.Height = 60;
            quit.OnPointerEnter(e => _entered |= e.Entered);
            _menu.Root.Add(quit);
        }

        public void OnDestroy()
        {
            _query.Dispose();
            _hud?.Destroy();
            _menu?.Destroy();
            if (_onFocus != null) Application.FocusChanged -= _onFocus;
            if (_onPipelinesReplayed != null) Application.PipelinesReplayed -= _onPipelinesReplayed;
            if (_onPlayLog != null) Application.LogReceived -= _onPlayLog;
        }

        private static Image HeldImage(string name)
        {
            var image = new Image { Name = name };
            image.SetAttribute("src", "asset:ui/" + name + ".png");
            image.Style.Width = 16;
            image.Style.Height = 16;
            return image;
        }

#pragma warning disable JAGE0001, JAGE0018  // a hook's material and its late switch: made once, at the update a test names
        private static Material Lit(Color c)
        {
            var m = new Material("Lit");
            m.SetColor("_BaseColor", c);
            m.SetFloat("_Smoothness", 0.5f);
            return m;
        }

        // engine/build/tests: switch a material or load content in play, then end the run 60 updates later
        private void SwitchLate(World w)
        {
            if (++_playUpdates == SwitchAtPlayUpdate)
            {
                string what = SwitchAlpha ? "alpha clip" : "emission";
                if (SwitchUploads)
                {
                    ShowPlayUploads(w);
                    what = "a mesh, a texture, particles and a HUD image";
                }
                else if (SwitchSmallTextures)
                {
                    int bound = ShowSmallTextures(w);
                    what = "500 small textures (" + bound.ToString(System.Globalization.CultureInfo.InvariantCulture) + " bound)";
                }
                else if (SwitchGraph)
                {
                    ShowLateObjects(w);
                    what = "a graph material " + (_lateGraph == null ? "none" : _lateGraph.Name) + ", a mesh and a texture";
                }
                else if (SwitchClip)
                {
                    Jage.Audio.AudioClip? clip = Jage.Audio.AudioClip.Load(Assets.FindPath("sounds/long.wav"));
                    what = "a clip of " + (clip == null ? "none" : clip.length.ToString("F1", System.Globalization.CultureInfo.InvariantCulture) + " s");
                }
                else if (SwitchAlpha)
                {
                    s_pipelinesInPlay = 0;
                    ClipWithoutReflections(_floor!);
                }
                else if (SwitchOutline)
                {
                    what = "outline";
                    _red!.SetFloat("_OutlineWidth", 0.04f);
                }
                else _red!.SetColor("_EmissionColor", new Color(1f, 0.35f, 0.1f));
                Console.WriteLine("testgame: " + what + " switched on at play update " + _playUpdates.ToString(System.Globalization.CultureInfo.InvariantCulture));
            }
            // alpha clip ends once a pipeline built in play is logged; the others keep 60 quiet updates
            if (_playUpdates >= SwitchAtPlayUpdate + 60 && !_switchEnded && SwitchAlpha && s_pipelinesInPlay == 0)
            {
                _pipelineWaitClock ??= System.Diagnostics.Stopwatch.StartNew();
                if (_pipelineWaitClock.Elapsed.TotalSeconds > 120.0)
                {
                    _switchEnded = true;
                    Log.Error("testgame", "no \"built in play, frame N: pipeline\" line within 120 s of the alpha clip switch's 60th update");
                    Application.Quit(1);
                }
                return;
            }
            // a stop at the run's end marks nothing, so the run waits for the replay beside play and its managed event
            if (_playUpdates >= SwitchAtPlayUpdate + 60 && !_switchEnded && AwaitReplay && (!s_pipelinesReplayed || !Application.PipelinesReady || _pipelinesReplayedEvents == 0))
            {
                _replayWaitClock ??= System.Diagnostics.Stopwatch.StartNew();
                if (_replayWaitClock.Elapsed.TotalSeconds > 600.0)
                {
                    _switchEnded = true;
                    Log.Error("testgame", "no pipelines_replayed within 600 s of the switch's 60th update");
                    Application.Quit(1);
                }
                return;
            }
            if (_playUpdates >= SwitchAtPlayUpdate + 60 && !_switchEnded)
            {
                if (SwitchOutline)
                {
                    using var stats = System.Text.Json.JsonDocument.Parse(RendererDebug.Stats());
                    Console.WriteLine("testgame: outline draws " + stats.RootElement.GetProperty("outline_draws").GetUInt32());
                }
                _switchEnded = true;
                if (AwaitReplay)
                {
                    var stEnd = Application.Startup;
                    Console.WriteLine("testgame: pipelines replay"
                        + " start_ready=" + _replayStartReady
                        + " start_in_play=" + _replayStartInPlay
                        + " start_done=" + _replayStartDone
                        + " play_start_ready=" + _replayAtPlayStartReady
                        + " mark_ready=" + _replayAtMarkReady
                        + " mark_done=" + _replayAtMarkDone
                        + " end_ready=" + Application.PipelinesReady
                        + " end_in_play=" + stEnd.ReplayInPlay
                        + " end_done=" + stEnd.ReplayDone
                        + " events=" + _pipelinesReplayedEvents
                        + " event_ready=" + _replayEventReady
                        + " event_in_play=" + _replayEventInPlay
                        + " event_done=" + _replayEventDone
                        + " replayed=" + stEnd.ReplayedPipelines.ToString(System.Globalization.CultureInfo.InvariantCulture)
                        + " replay_ms=" + stEnd.ReplayMs.ToString("F3", System.Globalization.CultureInfo.InvariantCulture));
                }
                if (_playShot != null) Console.WriteLine("testgame: the picture of the play text " + (_playShot.IsDone ? "done" : "pending"));
                Application.Quit(0);
            }
        }

#pragma warning restore JAGE0001, JAGE0018
#pragma warning disable JAGE0001, JAGE0018  // the HUD's text and the first sight of a ship allocate
        // The cursor test (--cursor-quit, chapter 26 "Tests"): locks the cursor at the third update and ends at the 45th with 7 when the
        // mouse's motion summed to 7, 8 window points and its position is 100, 100, both in the target's pixels; 9 when not.
        private void CursorTest()
        {
            if (++_updates == 3) Jage.Input.Cursor.LockState = Jage.Input.CursorLockMode.Locked;
            _motion += Jage.Input.Mouse.Current.Delta;
            if (_updates != 45) return;
            float sx = Screen.Width / 640f, sy = Screen.Height / 360f;
            Vec2 at = Jage.Input.Mouse.Current.Position;
            bool ok = _motion.x == 7 * sx && _motion.y == 8 * sy && at.x == 100 * sx && at.y == 100 * sy && Jage.Input.Cursor.LockState == Jage.Input.CursorLockMode.Locked;
            Log.Info("testgame", "cursor test: motion " + _motion.x + " " + _motion.y + " at " + at.x + " " + at.y);
            Application.Quit(ok ? 7 : 9);
        }

        private static readonly string[] VariantKeywords = { "_ALPHATEST_ON", "_RECEIVE_SHADOWS_OFF", "_ENVIRONMENTREFLECTIONS_OFF", "_SURFACE_TYPE_TRANSPARENT" };

        // engine/player/tests: a cube of Lit variant `combo` (1 to 15, a bit per keyword), so its frame builds shaders and a pipeline
        internal static void BuildVariant(World w, int combo)
        {
            Material m = Lit(new Color(0.9f, 0.8f, 0.2f));
            for (int k = 0; k < VariantKeywords.Length; ++k) if ((combo & (1 << k)) != 0) m.EnableKeyword(VariantKeywords[k]);
            Entity cube = Primitives.Create(w, PrimitiveShape.Cube);
            Renderers.SetMaterial(w, cube, m);
            ref Transform t = ref w.Get<Transform>(cube);
            t.position = new Vec3(0, 0, 0);
            t.rotation = Quat.Identity;
            t.scale = new Vec3(6, 6, 6);
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_drawQuad != null && ++_drawFrames <= 20)
            {
                static Mat4 At(float x) => Mat4.TRS(new Vec3(x, 14, 50), Quat.Identity, new Vec3(14, 14, 1));
                var draw = new DrawParams(_drawInk);
                Graphics.DrawMeshInstanced(draw, _drawQuad, 0, stackalloc Mat4[] { At(-40), At(40) }, stackalloc uint[] { 17, 19 });
                Graphics.DrawMesh(draw, _drawQuad, 0, At(0), 23);
                if (_drawFrames == 20)
                {
                    Annotations.Capture("look", "instance picture");
                    Annotations.OpenOverlay();
                }
            }
            if (ctx.Step == 10 && System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") == "occlusion-stats")
            {
                using var stats = System.Text.Json.JsonDocument.Parse(RendererDebug.Stats());
                var frame = stats.RootElement;
                uint tested = frame.GetProperty("occlusion_tested").GetUInt32();
                uint hidden = frame.GetProperty("occlusion_culled").GetUInt32();
                ulong triangles = frame.GetProperty("occlusion_tested_triangles").GetUInt64();
                ulong hiddenTriangles = frame.GetProperty("occlusion_culled_triangles").GetUInt64();
                if (hidden <= tested && hiddenTriangles <= triangles) Console.WriteLine("read four occlusion counts");
            }
            if (_loaderMaterial is Material loaded)
            {
                _loaderMaterial = null;
                var mesh = new Mesh("handover");
                var material = new Material("Lit");
                if (ReferenceEquals(loaded, Material.Of(loaded.Id)) && ReferenceEquals(mesh, Mesh.Of(mesh.Id)) &&
                    ReferenceEquals(material, Material.Of(material.Id)))
                    Console.WriteLine("render objects reached the first update");
                mesh.Destroy();
                material.Destroy();
            }
            if (ctx.Step == LateBuildFirst) BuildVariant(ctx.World, 1);
            if (ctx.Step == LateBuildSecond) BuildVariant(ctx.World, 2);
            if (StreamMeshes > 0 && !Application.IsHidden)
            {
                if (StreamMeshes == 200) _streamed = Primitives.Create(ctx.World, PrimitiveShape.Cube);
                var mesh = new Mesh("stream-" + StreamMeshes.ToString(System.Globalization.CultureInfo.InvariantCulture));
                mesh.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(0, 1, 0), new Vec3(1, 0, 0) });
                mesh.SetTriangles(new[] { 0, 1, 2 });
                Renderers.SetMesh(ctx.World, _streamed, mesh);
                if (--StreamMeshes == 0) Console.WriteLine("streamed 200 meshes");
            }
            if (BuildWhenShown && !Application.IsHidden)
            {
                BuildWhenShown = false;
                BuildVariant(ctx.World, 1);
            }
            if (SwitchAtPlayUpdate > 0)
            {
                if (_playStarted) SwitchLate(ctx.World);
                else if (!Application.IsHidden)
                {
                    _playWaitClock ??= System.Diagnostics.Stopwatch.StartNew();
                    if (_playWaitClock.Elapsed.TotalSeconds > 30.0)
                    {
                        Log.Error("testgame", "play_started was not seen within 30 s after becoming visible");
                        Application.Quit(1);
                    }
                }
            }
            if (_cursorTest) CursorTest();
            if (_focusTest)
            {
                bool held = Jage.Input.Keyboard.Current[Jage.Input.Key.W].IsPressed;
                if (_lost == 0) _heldBefore |= held; else _stale |= held;
            }
            World w = ctx.World;
            _ships.Clear();
            foreach (var chunk in _query.Chunks)
            {
                var e = chunk.Entities;
                var p = chunk.Read<TgPosition>();
                var t = chunk.Read<TgTag>();
                for (int i = 0, rows = chunk.Count; i < rows; ++i) if (chunk.IsEnabled(i)) _ships.Add((e[i], p[i].value, t[i].team));
            }
            foreach (var (ship, at, team) in _ships)
            {
                if (!_shown.TryGetValue(ship, out Entity cube))
                {
                    cube = Primitives.Create(w, PrimitiveShape.Cube);
                    Renderers.SetMaterial(w, cube, team == TgTeam.Red ? _red : _blue);
                    _shown[ship] = cube;
                }
                ref Transform tr = ref w.Get<Transform>(cube);
                tr.position = at;
                tr.rotation = Quat.Identity;
                tr.scale = new Vec3(2.5f, 2.5f, 2.5f);
            }
            _gone.Clear();
            foreach (var (ship, cube) in _shown) if (!w.Exists(ship)) { w.Destroy(cube); _gone.Add(ship); }
            foreach (var ship in _gone) _shown.Remove(ship);
            if (_status != null) _status.Text = $"JAGE test game   step {ctx.Step}   ships {_shown.Count}";
            // engine/player/tests: a text first set by the game's update, in a face nothing read at load; the run ends 60 updates after it arrived
            if (_status != null && System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") == "ui-late-hangul") LateFaceText(_status);
            // engine/player/tests: a text in a face nothing read before, first set by the update of the first frame that is not hidden
            if (_status != null && !Application.IsHidden && System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") == "ui-text-on-show")
            {
                if (!_textOnShow) Console.WriteLine("testgame text set on the first update not hidden, step " + ctx.Step.ToString(System.Globalization.CultureInfo.InvariantCulture));
                _textOnShow = true;
                _status.Text = "\uD55C\uAD6D\uC5B4";
            }
        }
#pragma warning restore JAGE0001, JAGE0018
    }

    // A probe's wait for readiness ends at its limit of updates outside the splash and a loading screen, and no sooner than its wall time.
    internal sealed class NotReadyLimit
    {
        private readonly int _updates;
        private readonly long _ticks;
        private long _since;

        public NotReadyLimit()
        {
            _updates = int.TryParse(System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_NOT_READY_FRAMES"), out int limit) && limit > 0 ? limit : 300;
            long ms = long.TryParse(System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_NOT_READY_MS"), out long given) && given >= 0 ? given : 30000;
            _ticks = ms * System.Diagnostics.Stopwatch.Frequency / 1000;
        }

        public bool Reached(int counted)
        {
            long now = System.Diagnostics.Stopwatch.GetTimestamp();
            if (_since == 0) _since = now;
            return counted >= _updates && now - _since >= _ticks;
        }
    }

    // engine/player/tests: spawns a prefab in play (optionally behind a loading screen) and polls World.IsVisualReady from Presentation.
    public sealed class PrefabInPlayProbe : ISystem
    {
        private readonly bool _withScreen;
        private readonly string _prefabPath;
        private readonly string _summaryPath;
        private int _shownUpdates;
        private long _shownStartTicks;
        private bool _spawned;
        private Entity _instance = Entity.Null;
        private bool _spawnReady;
        private bool _becameReady;
        private int _notReadyFrames;
        private readonly NotReadyLimit _notReadyLimit = new();
        private readonly bool _atStart;
        private int _readyUpdate;
        private long _spawnTicks;
        private long _readyMs = -1;
        private int _settle;
        private bool _done;

        public PrefabInPlayProbe(bool withScreen, string prefabPath, string summaryPath)
        {
            _withScreen = withScreen;
            _prefabPath = prefabPath;
            _summaryPath = summaryPath;
            _atStart = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_AT_START") == "1";
        }

        public void Declare(SystemBuilder b) => b.Name("tg-prefab-in-play").Group(SystemGroup.Presentation).Order(7);

#pragma warning disable JAGE0001, JAGE0018
        private void Finish()
        {
            if (_done) return;
            _done = true;
            if (!string.IsNullOrEmpty(_summaryPath))
            {
                string text =
                    "inst_valid=" + (_instance.IsNull ? "0" : "1") + "\n" +
                    "spawn_ready=" + (_spawnReady ? "1" : "0") + "\n" +
                    "became_ready=" + (_becameReady ? "1" : "0") + "\n" +
                    "not_ready_frames=" + _notReadyFrames.ToString(System.Globalization.CultureInfo.InvariantCulture) + "\n" +
                    "ready_update=" + _readyUpdate.ToString(System.Globalization.CultureInfo.InvariantCulture) + "\n" +
                    "ready_ms=" + _readyMs.ToString(System.Globalization.CultureInfo.InvariantCulture) + "\n";
                System.IO.File.WriteAllText(_summaryPath, text);
            }
            Application.Quit(0);
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_atStart && !_spawned && !_done)
            {
                // the game's first update, behind the splash: the start's release holds for the prefab
                _spawned = true;
                _spawnTicks = System.Diagnostics.Stopwatch.GetTimestamp();
                _instance = ctx.World.Instantiate(Entity.Prefab(_prefabPath));
                _spawnReady = !_instance.IsNull && ctx.World.IsVisualReady(_instance);
                _becameReady = _spawnReady;
                Console.WriteLine("testgame: prefab spawned at the start ready=" + (_spawnReady ? "1" : "0"));
            }
            if (_done || Application.IsHidden) return;
            if (_shownUpdates == 0) _shownStartTicks = System.Diagnostics.Stopwatch.GetTimestamp();
            ++_shownUpdates;
            World w = ctx.World;
            double shownSeconds = (double)(System.Diagnostics.Stopwatch.GetTimestamp() - _shownStartTicks) / System.Diagnostics.Stopwatch.Frequency;
            bool fixedMode = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_FIXED") == "1";
            bool pastFadeWindow = fixedMode ? _shownUpdates >= 150 : (_shownUpdates >= 150 && shownSeconds >= 1.8);
            if (!_spawned && pastFadeWindow)
            {
                _spawned = true;
                if (_withScreen)
                    _ = Scenes.LoadAsync(w, "Arena", SceneMode.Additive, loadingScreen: true);
                Entity prefab = Entity.Prefab(_prefabPath);
                _spawnTicks = System.Diagnostics.Stopwatch.GetTimestamp();
                _instance = w.Instantiate(prefab);
                _spawnReady = !_instance.IsNull && w.IsVisualReady(_instance);
                if (_spawnReady)
                {
                    _becameReady = true;
                    _readyUpdate = _shownUpdates;
                    _readyMs = 0;
                }
                else
                {
                    ++_notReadyFrames;
                }
                Console.WriteLine("testgame: prefab spawned at update " + _shownUpdates.ToString(System.Globalization.CultureInfo.InvariantCulture) + " ready=" + (_spawnReady ? "1" : "0"));
                return;
            }
            if (!_spawned) return;
            if (!_becameReady)
            {
                if (!_instance.IsNull && w.IsVisualReady(_instance))
                {
                    _becameReady = true;
                    _readyUpdate = _shownUpdates;
                    _readyMs = (System.Diagnostics.Stopwatch.GetTimestamp() - _spawnTicks) * 1000 / System.Diagnostics.Stopwatch.Frequency;
                    Console.WriteLine("testgame: prefab visual ready at update " + _shownUpdates.ToString(System.Globalization.CultureInfo.InvariantCulture));
                }
                else if (!Application.LoadingScreenShown && _notReadyLimit.Reached(++_notReadyFrames))
                {
                    // a held prefab ends the run its limit of frames after the screen's release
                    Finish();
                }
            }
            else if (++_settle >= 20)
            {
                Finish();
            }
        }
#pragma warning restore JAGE0001, JAGE0018
    }

    // engine/player/tests: a system assigns meshes and materials of assets nothing bound on a frame of play, raw and through
    // Material.FromAsset (hook "mesh-in-play"), and polls World.IsVisualReady until every entity it made is ready. With
    // JAGE_TESTGAME_BIND_AHEAD=1 it binds them first with Assets.Bind and assigns once the handle is done; "mesh-in-play-screen"
    // does that behind a loading screen.
    public sealed class MeshInPlayProbe : ISystem
    {
        private readonly ulong[] _meshes, _rawMaterials, _assetMaterials;
        private readonly string _summaryPath;
        private readonly bool _atStart, _ahead, _withScreen, _directScreen;
        private AssetBind? _bind;
        private bool _bindStarted;
        private int _bindFrames;
        private readonly NotReadyLimit _bindLimit = new(), _notReadyLimit = new();
        private readonly List<Entity> _made = new();
        private int _shownUpdates, _notReadyFrames, _readyUpdate, _settle;
        private long _shownStartTicks;
        private bool _spawned, _spawnReady, _becameReady, _done;

        public MeshInPlayProbe(string summaryPath, bool withScreen)
        {
            _withScreen = withScreen;
            _ahead = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_BIND_AHEAD") == "1";
            _directScreen = _ahead && withScreen && System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_DIRECT_SCREEN") == "1";
            _meshes = Ids("JAGE_TESTGAME_MESH_IDS");
            _rawMaterials = Ids("JAGE_TESTGAME_RAW_MATERIAL_IDS");
            _assetMaterials = Ids("JAGE_TESTGAME_ASSET_MATERIAL_IDS");
            _summaryPath = summaryPath;
            _atStart = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_AT_START") == "1";
        }

        private static ulong[] Ids(string variable)
        {
            string text = System.Environment.GetEnvironmentVariable(variable) ?? "";
            var list = new List<ulong>();
            foreach (string part in text.Split(',', StringSplitOptions.RemoveEmptyEntries))
                list.Add(ulong.Parse(part, System.Globalization.NumberStyles.HexNumber, System.Globalization.CultureInfo.InvariantCulture));
            return list.ToArray();
        }

        public void Declare(SystemBuilder b) => b.Name("tg-mesh-in-play").Group(SystemGroup.Presentation).Order(7);

#pragma warning disable JAGE0001
        // one entity per mesh: the first ones take a raw material id, the rest a Material.FromAsset of the asset materials
        [PerEvent("spawns the probe's mesh entities once")]
        private void Spawn(World w)
        {
            _spawned = true;
            for (int i = 0; i < _meshes.Length; ++i)
            {
                Entity e = w.Create<Transform, MeshRenderer>();
                w.Get<Transform>(e) = new Transform { position = new Vec3((i % 6) * 1.2f - 3f, (i / 6) * 1.2f - 2f, -8f), rotation = Quat.Identity, scale = Vec3.One };
                w.Get<MeshRenderer>(e).mesh = new AssetRef { id = _meshes[i] };
                if (i < _rawMaterials.Length) w.Get<MeshRenderer>(e).material = new AssetRef { id = _rawMaterials[i] };
                else if (_assetMaterials.Length != 0) Renderers.SetMaterial(w, e, Material.FromAsset(new AssetRef { id = _assetMaterials[(i - _rawMaterials.Length) % _assetMaterials.Length] }));
                _made.Add(e);
            }
            _spawnReady = AllReady(w);
            _becameReady = _spawnReady;
            Console.WriteLine("testgame: meshes assigned at update " + _shownUpdates.ToString(System.Globalization.CultureInfo.InvariantCulture) + " ready=" + (_spawnReady ? "1" : "0"));
        }

        private bool AllReady(World w)
        {
            foreach (Entity e in _made) if (!w.IsVisualReady(e)) return false;
            return true;
        }

        [PerEvent("writes the probe summary once and quits")]
        private void Finish()
        {
            if (_done) return;
            _done = true;
            _bind?.Dispose();
            if (!string.IsNullOrEmpty(_summaryPath))
            {
                string text =
                    "entities=" + _made.Count.ToString(System.Globalization.CultureInfo.InvariantCulture) + "\n" +
                    "bind_frames=" + _bindFrames.ToString(System.Globalization.CultureInfo.InvariantCulture) + "\n" +
                    "spawn_ready=" + (_spawnReady ? "1" : "0") + "\n" +
                    "became_ready=" + (_becameReady ? "1" : "0") + "\n" +
                    "not_ready_frames=" + _notReadyFrames.ToString(System.Globalization.CultureInfo.InvariantCulture) + "\n" +
                    "ready_update=" + _readyUpdate.ToString(System.Globalization.CultureInfo.InvariantCulture) + "\n";
                System.IO.File.WriteAllText(_summaryPath, text);
            }
            Application.Quit(0);
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            World w = ctx.World;
            if (_atStart && !_spawned) Spawn(w);
            if (_done || (Application.IsHidden && !(_directScreen && _bindStarted))) return;
            if (_shownUpdates == 0) _shownStartTicks = System.Diagnostics.Stopwatch.GetTimestamp();
            ++_shownUpdates;
            double shownSeconds = (double)(System.Diagnostics.Stopwatch.GetTimestamp() - _shownStartTicks) / System.Diagnostics.Stopwatch.Frequency;
            bool fixedMode = System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_FIXED") == "1";
            if (!_spawned && !_bindStarted && _shownUpdates >= 150 && (fixedMode || shownSeconds >= 1.8))
            {
                if (_directScreen) Application.ShowLoadingScreen();
                else if (_withScreen) _ = Scenes.LoadAsync(w, "Arena", SceneMode.Additive, loadingScreen: true);
                if (!_ahead)
                {
                    Spawn(w);
                    return;
                }
                _bindStarted = true;
                var all = new List<AssetRef>();
                foreach (ulong id in _meshes) all.Add(new AssetRef { id = id });
                foreach (ulong id in _rawMaterials) all.Add(new AssetRef { id = id });
                foreach (ulong id in _assetMaterials) all.Add(new AssetRef { id = id });
                _bind = Assets.Bind(all.ToArray());
                Console.WriteLine("testgame: Assets.Bind of " + all.Count.ToString(System.Globalization.CultureInfo.InvariantCulture) + " assets, pending " + _bind.Pending.ToString(System.Globalization.CultureInfo.InvariantCulture));
            }
            if (_bindStarted && !_spawned)
            {
                if (_bind != null && _bind.IsDone)
                {
                    if (_directScreen)
                    {
                        if (!Application.LoadingScreenShown) return;
                        Console.WriteLine("bound under screen " + Application.IsHidden + " failed " + _bind.Failed);
                        Application.HideLoadingScreen();
                    }
                    Spawn(w);
                }
                else if (!Application.LoadingScreenShown && _bindLimit.Reached(++_bindFrames)) Finish();
                return;
            }
            if (!_spawned) return;
            if (!_becameReady)
            {
                if (AllReady(w))
                {
                    _becameReady = true;
                    _readyUpdate = _shownUpdates;
                    Console.WriteLine("testgame: meshes visual ready at update " + _shownUpdates.ToString(System.Globalization.CultureInfo.InvariantCulture));
                }
                else if (!Application.LoadingScreenShown && _notReadyLimit.Reached(++_notReadyFrames)) Finish();
            }
            else if (++_settle >= 20)
            {
                Finish();
            }
        }
#pragma warning restore JAGE0001
    }
}
