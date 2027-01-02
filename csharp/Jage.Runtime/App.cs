// source: own, manual 22 "Application and time"
using System;
using System.Globalization;
using System.Runtime.Loader;
using Jage.Native;

namespace Jage
{
    /// <summary>What asked the game to end (chapter 22): only the window's close button and the system's quit may be refused.</summary>
    public enum QuitReason : byte { None, Code, WindowClosed, SystemQuit, SessionEnd, Signal, PlayModeEnded }

    /// <summary>Why the game was suspended (chapter 22, "Application"): the system's sleep, the app leaving the screen (Android, iOS), a test's fake.</summary>
    public enum SuspendCause : byte { SystemSleep, Background, Injected }

    /// <summary>The adapter's platform (chapter 04): branch on capabilities where one exists, on the platform only for platform facts. External: the build's external platform, a console port; Application.PlatformName names it.</summary>
    public enum PlatformKind : byte { Unknown, MacOS, Windows, Linux, IOS, Android, External, Web = 9 }

    /// <summary>A place to look from: the position and rotation in the world and the vertical field of view in degrees; the view runs along the rotation's -z.</summary>
    public readonly record struct ViewPose(Vec3 Position, Quat Rotation, float FieldOfView)
    {
        internal static unsafe ViewPose OfMainCamera(World world)
        {
#if JAGE_ENGINE_SERVICES
            var camera = new Entity(Engine.Api->camera_main(world.Checked));
            if (camera.Id != 0 && world.TryGet(camera, out Jage.Components.LocalToWorld at))
            {
                float fov = world.TryGet(camera, out Jage.Components.Camera lens) ? lens.fov : 60;
                return new ViewPose(new Vec3(at.value.m12, at.value.m13, at.value.m14), at.value.ExtractRotation(), fov);
            }
#endif
            return new ViewPose(default, new Quat(0, 0, 0, 1), 60);
        }
    }

    /// <summary>Where a play from the Scene view begins.</summary>
    /// <param name="Position">Where the player's feet stand, metres: the ground below the view, or the clicked point; the view's own position when no ground lies below it.</param>
    /// <param name="Yaw">The direction, radians, as <c>view.camera</c> counts it: 0 looks along -z and it grows towards +x.</param>
    /// <param name="OnGround">False before the first update and where no collider lies below: the position is in the air.</param>
    /// <param name="View">The pose for the camera of a game without a character: the Scene view's own, or eye height above the clicked point.</param>
    public readonly record struct PlayStart(Vec3 Position, float Yaw, bool OnGround, ViewPose View);

    /// <summary>The application as the engine runs it: paths, the host, pacing, the version.</summary>
    public static unsafe class Application
    {
        private static string? _engineVersion;

        /// <summary>real seconds, except in a fixed-rate run, which replays the same (jage play --fixed-hz)</summary>
        public static double RealtimeSinceStartup => Engine.Attached ? Engine.Api->realtime_ns() * 1e-9 : System.Diagnostics.Stopwatch.GetTimestamp() / (double)System.Diagnostics.Stopwatch.Frequency;
        public static string DataPath => Text(Abi.JAGE_APP_DATA_PATH);
        /// <summary>Root of the build.loose files at their project-relative paths: the project folder in development, the layout root in a build; on Android an APK path System.IO does not open.</summary>
        public static string LooseDataPath => Engine.Attached ? NativeText.Read(Engine.Api->app_loose_data_path_snapshot) : "";
        /// <summary>the project's assets folder, so tools and tests find their data files there and the project and repository folders above it</summary>
        public static string AssetsPath => System.IO.Path.Combine(DataPath, "assets");
        /// <summary>the folder of the engine's runtime (the installation tools read from)</summary>
        public static string EngineContentsPath => System.AppContext.BaseDirectory;
        public static string PersistentDataPath => Text(Abi.JAGE_APP_PERSISTENT_PATH);
        public static string TemporaryCachePath => Text(Abi.JAGE_APP_CACHE_PATH);
        public static string Name => Text(Abi.JAGE_APP_NAME);
        public static string Version => Text(Abi.JAGE_APP_VERSION);
        public static string EngineVersion => _engineVersion ??= Text(Abi.JAGE_APP_ENGINE_VERSION);
        /// <summary>the built game's identity from its signed manifest (manual 28, "The game's identity"); empty in the editor and an unbuilt jage play this build's own id: the hash of its manifest, another for every role, platform and change</summary>
        public static string BuildId => Engine.Attached ? NativeText.Read(Engine.Api->app_build_id_snapshot) : "";
        /// <summary>this build's content id: the hash of its content files' list</summary>
        public static string ContentId => Engine.Attached ? NativeText.Read(Engine.Api->app_content_id_snapshot) : "";
        /// <summary>the game's code id (player.code, what the protocol version compares), one for every role and platform of a tree; empty when untrusted, and empty equals no id</summary>
        public static string CodeId => Engine.Attached ? NativeText.Read(Engine.Api->app_code_id_snapshot) : "";
        public static bool IsEditor => Get(Abi.JAGE_APP_EDITOR) != 0;
        public static bool IsPlaying => Get(Abi.JAGE_APP_PLAYING) != 0;
        /// <summary>Where the editor asks the play to begin (Play From Scene View, Play From Here), null in every other start. A game that spawns its
        /// player itself starts it there; read it from the first update on, when the ground around the start is loaded. A server decides by its own rules.</summary>
        /// <example><code>
        /// Vec3 feet = spawnPoint;
        /// Quat facing = Quat.Identity;
        /// if (Application.StartPose is { } start)
        /// {
        ///     feet = start.Position;
        ///     facing = Quat.AxisAngle(Vec3.Up, -start.Yaw);
        /// }
        /// </code></example>
        public static PlayStart? StartPose
        {
            get
            {
                if (Get(Abi.JAGE_APP_START_POSE) == 0) return null;
                static float Part(uint what) => (float)BitConverter.Int64BitsToDouble(Get(what));
                var view = new ViewPose(new Vec3(Part(Abi.JAGE_APP_START_X), Part(Abi.JAGE_APP_START_Y), Part(Abi.JAGE_APP_START_Z)),
                    new Quat(Part(Abi.JAGE_APP_START_ROTATION_X), Part(Abi.JAGE_APP_START_ROTATION_Y), Part(Abi.JAGE_APP_START_ROTATION_Z), Part(Abi.JAGE_APP_START_ROTATION_W)), Part(Abi.JAGE_APP_START_FOV));
                bool ground = Get(Abi.JAGE_APP_START_GROUND) != 0;
                Vec3 feet = ground ? new Vec3(Part(Abi.JAGE_APP_START_GROUND_X), Part(Abi.JAGE_APP_START_GROUND_Y), Part(Abi.JAGE_APP_START_GROUND_Z)) : view.Position;
                return new PlayStart(feet, Part(Abi.JAGE_APP_START_YAW), ground, view);
            }
        }
        /// <summary>A run without a window or user: started with --batch-mode or JAGE_BATCH=1, in every build, a server profile's included; a built player's --server alone does not turn it on</summary>
        public static bool IsBatchMode => Get(Abi.JAGE_APP_BATCH_MODE) != 0;
        /// <summary>A development run: the editor's, jage play, a player exported as a development build, or a debug build of the engine</summary>
        public static bool IsDebugBuild => Get(Abi.JAGE_APP_DEBUG_BUILD) != 0;
        /// <summary>True when the run has no graphics device: --headless, a server.</summary>
        public static bool IsHeadless => Get(Abi.JAGE_APP_HEADLESS) != 0;
        /// <summary>True when rendering offscreen without opening a window (--offscreen).</summary>
        public static bool IsOffscreen => Get(Abi.JAGE_APP_OFFSCREEN) != 0;
        /// <summary>True in a dedicated server's process: jage serve, a built player's --server, a server build.</summary>
        public static bool IsServer => Get(Abi.JAGE_APP_SERVER) != 0;
        /// <summary>True while a [assembly: Jage.StartGate] BeforeWindow() method runs before the window opens.</summary>
        public static bool IsInStartGate => Get(Abi.JAGE_APP_IN_START_GATE) != 0;
        /// <summary>Request input close to the next refresh in the player's own window. The player skips the wait without a steady rate or spare time.</summary>
        public static bool LateInput { get => Get(Abi.JAGE_APP_LATE_INPUT) != 0; set => Set(Abi.JAGE_APP_LATE_INPUT, value ? 1 : 0); }
        public static int TargetFrameRate { get => (int)Get(Abi.JAGE_APP_TARGET_FRAME_RATE); set => Set(Abi.JAGE_APP_TARGET_FRAME_RATE, value); }
        /// <summary>Android's Back arrives as Escape and the UI's cancel; while true one no consumer took runs the platform's default, the task moving to the back (player.back_default gives the start value; false keeps every Back in the game; chapter 04, "Back")</summary>
        public static bool BackDefault { get => Get(Abi.JAGE_APP_BACK_DEFAULT) != 0; set => Set(Abi.JAGE_APP_BACK_DEFAULT, value ? 1 : 0); }

        public static PlatformKind Platform => PlatformName switch
        {
            "macos" => PlatformKind.MacOS, "windows" => PlatformKind.Windows, "linux" => PlatformKind.Linux, "ios" => PlatformKind.IOS,
            "android" => PlatformKind.Android, "web" => PlatformKind.Web, "" or "unknown" => PlatformKind.Unknown, _ => PlatformKind.External,
        };
        /// <summary>the platform descriptor's name of the running build ("macos", ..., an external platform's own)</summary>
        public static string PlatformName => Text(Abi.JAGE_APP_PLATFORM);
        public static string Storefront => Text(Abi.JAGE_APP_STOREFRONT);
        public static string StoreSettings => Text(Abi.JAGE_APP_STORE_SETTINGS);

        public static bool IsFocused => Get(Abi.JAGE_APP_FOCUSED) != 0;
        /// <summary>The window lives in a view another program handed over: a screensaver's preview, or the macOS screensaver host, which ends the run on any input (manual 26, "Screensavers").</summary>
        public static bool IsHosted => Get(Abi.JAGE_APP_HOSTED) != 0;
        /// <summary>The machine runs on its battery; false on mains and where the system does not say (manual 04).</summary>
        public static bool OnBattery => Get(Abi.JAGE_APP_ON_BATTERY) != 0;

        /// <summary>The host's log file (a player's player.log, manual 26) and the previous run's kept beside it; empty when there is none.</summary>
        public static string LogPath => LogPathOf(0);
        public static string PreviousLogPath => LogPathOf(1);

        /// <summary>A dedicated server build's record of its previous run's native crash as one JSON object (manual 26, "Native crash records"), read once at start; empty without one and in every client.</summary>
        public static string PreviousCrash => FatalExit.Call("crash");

        private static string LogPathOf(int previous)
        {
            if (!Engine.Attached) return "";
            byte* data = null;
            uint n = Engine.Api->app_log_path_snapshot(previous, &data);
            return NativeText.Take(data, n);
        }

        /// <summary>Every diagnostic the engine receives from now on (severity 0 trace to 4 fatal, subsystem, message), raised on the thread that emitted it, after the host's log; a diagnostic a handler emits does not reach the handlers again.</summary>
        [CalledPerEvent] public static event Action<int, string, string>? LogReceived
        {
            add { lock (_logGate) _logReceived += value; Listen(); }
            remove { lock (_logGate) _logReceived -= value; Listen(); }
        }
        private static Action<int, string, string>? _logReceived;
        private static readonly object _logGate = new();
        private static bool _listening, _installing;

        // the engine keeps the listener beside the host's sink, so a sink change never drops it; a subscription made before the attach starts at it.
        // diag_listen waits for the listener's calls on other threads, whose handlers may take the gate: it runs outside it, one thread at a time,
        // and that thread installs again until the engine's state is what the handlers ask for.
        private static void Listen()
        {
            while (true)
            {
                bool want;
                lock (_logGate)
                {
                    want = _logReceived != null && Engine.Attached;
                    if (_installing || want == _listening || !Engine.Attached) return;
                    _listening = want;
                    _installing = true;
                }
                Engine.Api->diag_listen(want ? (void*)(delegate* unmanaged<void*, int, byte*, uint, byte*, uint, void>)&Received : null, null);
                lock (_logGate) _installing = false;
            }
        }
        internal static void ListenAtAttach()
        {
            lock (_logGate) _listening = false;
            Listen();
        }

        [System.Runtime.InteropServices.UnmanagedCallersOnly]
        private static void Received(void* user, int severity, byte* subsystem, uint subsystemLength, byte* text, uint length)
        {
            Action<int, string, string>? handlers = _logReceived;
            if (handlers == null) return;
            string sub = System.Text.Encoding.UTF8.GetString(subsystem, (int)subsystemLength), message = System.Text.Encoding.UTF8.GetString(text, (int)length);
            ++_receiving;
            try
            {
                foreach (Delegate handler in handlers.GetInvocationList())
                {
                    try
                    {
                        using var _ = GameHandlers.Scope(handler);
                        ((Action<int, string, string>)handler)(severity, sub, message);
                    }
                    catch (Exception e) { Log.Error("managed", $"a LogReceived handler threw: {e}"); }
                }
            }
            finally { --_receiving; }
        }

        // true on a thread inside a LogReceived dispatch, where a Log call does not reach the engine's listener again
        [ThreadStatic] private static int _receiving;
        internal static bool Receiving => _receiving != 0;

        /// <summary>The process's command line, the program first (a hosted runtime's Environment.GetCommandLineArgs does not have it). Read anew each time: on Android a later start of the activity in the same process brings its own intent's words.</summary>
        public static string[] CommandLineArgs
        {
            get
            {
                if (!Engine.Attached) return Environment.GetCommandLineArgs();
                string all = NativeText.Read(Engine.Api->app_arguments_snapshot);
                return all.Length == 0 ? Array.Empty<string>() : all.TrimEnd('\0').Split('\0');
            }
        }

        /// <summary>Raised at a frame's end when the host window gained (true) or lost (false) the keyboard focus.</summary>
        [CalledPerEvent] public static event Action<bool>? FocusChanged
        {
            add { WatchFocus(); _focusChanged += value; }
            remove => _focusChanged -= value;
        }
        private static event Action<bool>? _focusChanged;
        private static bool _watching, _focused;

        private static void WatchFocus()
        {
            if (_watching) return;
            _watching = true;
            _focused = IsFocused;
            Services.FrameEnded += _ =>
            {
                bool now = IsFocused;
                if (now == _focused) return;
                _focused = now;
                GameHandlers.Invoke(_focusChanged, now);
            };
        }

        /// <summary>The host ends with this exit code after the frame (a player, `jage script run`, the editor's play mode).</summary>
        public static void Quit(int code = 0) { if (Engine.Attached) Engine.Api->app_quit(code); }

        /// <summary>Ends startup from a [assembly: Jage.StartGate] BeforeWindow() method before any window opens, logging text to the player log and stderr, showing the engine's fatal box unless batch, offscreen, headless, server or CI, and exiting with exitCode. Empty text ends quietly without a box.</summary>
        public static void RefuseStart(string? title, string? text, int exitCode) => RefuseStart(title, text, exitCode, !string.IsNullOrEmpty(text));

        /// <summary>Ends startup quietly from a [assembly: Jage.StartGate] BeforeWindow() method with no message box and the given exit code (for example 0 after SteamAPI_RestartAppIfNecessary).</summary>
        public static void RefuseStart(int exitCode) => RefuseStart(null, null, exitCode, false);

        /// <summary>Ends startup from a [assembly: Jage.StartGate] BeforeWindow() method before any window opens with explicit control over whether the fatal message box is shown.</summary>
        public static void RefuseStart(string? title, string? text, int exitCode, bool showMessageBox)
        {
            if (!Engine.Attached) return;
            int accepted;
            using (var t = new Utf8(title ?? "", stackalloc byte[128]))
            using (var m = new Utf8(text ?? "", stackalloc byte[512]))
                accepted = Engine.Api->app_refuse_start(t.Ptr, t.Length, m.Ptr, m.Length, exitCode, showMessageBox ? 1 : 0);
            if (accepted != 0 && Jage.Hosting.GameRunner.InStartGate) throw new Jage.Hosting.GameRunner.StartRefusedException();
        }

        /// <summary>Raised at a frame's end when the window's close button or the system's quit asks to end; a handler that returns false refuses.</summary>
        [CalledPerEvent] public static event Func<bool>? CloseRequested
        {
            add { _closeRequested += value; WatchQuit(); }
            remove { _closeRequested -= value; WatchQuit(); }
        }
        private static event Func<bool>? _closeRequested;

        /// <summary>Raised once before the game ends however it ends, on the main thread: the place to save (bounded by QuitGraceSeconds).</summary>
        [CalledPerEvent] public static event Action? Ending
        {
            add { _ending += value; WatchQuit(); }
            remove { _ending -= value; WatchQuit(); }
        }
        private static event Action? _ending;

        /// <summary>What asked the game to end, read in a CloseRequested or Ending handler.</summary>
        public static QuitReason QuitReason => (QuitReason)Get(Abi.JAGE_APP_QUIT_REASON);

        /// <summary>The seconds Ending's handlers have in a standalone player (player.quit_grace_seconds, 5 by default, 0 is unbounded).</summary>
        public static float QuitGraceSeconds
        {
            get => Get(Abi.JAGE_APP_QUIT_GRACE_MS) / 1000f;
            set => Set(Abi.JAGE_APP_QUIT_GRACE_MS, (long)(Math.Clamp(value, 0f, 600f) * 1000f));
        }

        private static bool _watchingQuit, _endingRaised;

        // a game's handlers go (owner null: every game's), and the engine's log listener, quit and suspend watches follow what is left
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            lock (_logGate) _logReceived = GameHandlers.Drop(_logReceived, owner);
            Listen();
            _focusChanged = GameHandlers.Drop(_focusChanged, owner);
            _pipelinesReplayed = GameHandlers.Drop(_pipelinesReplayed, owner);
            _closeRequested = GameHandlers.Drop(_closeRequested, owner);
            _ending = GameHandlers.Drop(_ending, owner);
            if (_watchingQuit) PublishQuitWatch();
            if (_suspending == null && _resumed == null) return;
            _suspending = GameHandlers.Drop(_suspending, owner);
            _resumed = GameHandlers.Drop(_resumed, owner);
            WatchSuspend();
        }

        private static void WatchQuit()
        {
            if (!_watchingQuit)
            {
                _watchingQuit = true;
                Services.FrameEnded += _ => QuitFrame();
            }
            PublishQuitWatch();
        }

        private static void PublishQuitWatch() => Set(Abi.JAGE_APP_QUIT_WATCH, (_closeRequested != null ? 1 : 0) | (_ending != null ? 2 : 0));

        // Answers a close the game may refuse, then raises Ending once; the frame end and the host's session end both call it.
        internal static void QuitFrame()
        {
            long watch = (_closeRequested != null ? 1 : 0) | (_ending != null ? 2 : 0);
            if (Get(Abi.JAGE_APP_QUIT_WATCH) != watch) PublishQuitWatch();
            long state = Get(Abi.JAGE_APP_QUIT_STATE);
            if (state == 0) { _endingRaised = false; return; }
            if (state == 1)
            {
                bool allowed = true;
                if (_closeRequested != null)
                {
                    foreach (Delegate handler in _closeRequested.GetInvocationList())
                    {
                        try
                        {
                            using var _ = GameHandlers.Scope(handler);
                            allowed &= ((Func<bool>)handler)();
                        }
                        catch (Exception e) { Fault.Report("managed", "a CloseRequested handler threw", e); }
                    }
                }
                Set(Abi.JAGE_APP_QUIT_STATE, allowed ? 2 : 0);
                state = Get(Abi.JAGE_APP_QUIT_STATE);
            }
            if (state != 2 || _endingRaised) return;
            _endingRaised = true;
            try { GameHandlers.Invoke(_ending); }
            catch (Exception e) { Fault.Report("managed", "an Ending handler threw", e); }
            Set(Abi.JAGE_APP_QUIT_STATE, 3);
        }

        /// <summary>Raised once on the main thread before the system suspends the game (sleep, the Deck's power button, an Android or iOS app leaving the screen): the place to save, bounded by SuspendSaveSeconds. A system that stops the process without telling raises only Resumed.</summary>
        [CalledPerEvent] public static event Action? Suspending
        {
            add { if (_suspending == null) _suspendsSeen = (long)SuspendState().suspends; _suspending += value; WatchSuspend(); }
            remove { _suspending -= value; WatchSuspend(); }
        }
        private static event Action? _suspending;

        /// <summary>Raised at the start of the first frame after the game runs again, before any system: the seconds slept.</summary>
        [CalledPerEvent] public static event Action<double>? Resumed
        {
            add { if (_resumed == null) _resumesSeen = (long)SuspendState().resumes; _resumed += value; WatchSuspend(); }
            remove { _resumed -= value; WatchSuspend(); }
        }
        private static event Action<double>? _resumed;

        // One copy of the engine's suspension state (app_suspend_state); zeros outside an engine.
        private static JageSuspendState SuspendState()
        {
            JageSuspendState state = default;
            state.size = (uint)sizeof(JageSuspendState);
            if (Engine.Attached) Engine.Api->app_suspend_state(&state);
            return state;
        }

        /// <summary>Between Suspending and its Resumed (a handler of Suspending reads true).</summary>
        public static bool IsSuspended => SuspendState().suspended != 0;
        /// <summary>The seconds the last Resumed reported; 0 before the first.</summary>
        public static double LastSleepSeconds => SuspendState().last_slept_ns / 1e9;
        public static SuspendCause SuspendCause => (SuspendCause)SuspendState().cause;

        /// <summary>The seconds Suspending's handlers have: the project's player.suspend_save_seconds (2 by default, 0.1 to 30), lowered to the system's own bound where that is smaller.</summary>
        public static float SuspendSaveSeconds => (float)(SuspendState().save_bound_ns / 1e9);

        /// <summary>True in a run that follows one the system ended while it was suspended (Android or iOS ended the stopped app, the battery ran out).</summary>
        public static bool PreviousRunEndedSuspended => SuspendState().previous_run_suspended != 0;
        /// <summary>When that suspension began, in UTC; DateTime.MinValue without one.</summary>
        public static DateTime PreviousSuspendUtc
        {
            get
            {
                long unix = SuspendState().previous_suspend_unix;
                return unix > 0 ? DateTime.UnixEpoch.AddSeconds(unix) : DateTime.MinValue;
            }
        }

        // each kind's count is taken when its first handler comes: what happened before it is not raised to it
        private static long _suspendsSeen, _resumesSeen;

        private static void WatchSuspend()
        {
            uint watch = (_suspending != null ? 1u : 0u) | (_resumed != null ? 2u : 0u);
            if (Engine.Attached) Engine.Api->app_suspend_watch(watch);
        }

        // The host's suspend step: raises Suspending for a suspension not yet raised, Resumed for a resume not yet raised, each handler on its own.
        internal static void SuspendFrame()
        {
            JageSuspendState state = SuspendState();
            long suspends = (long)state.suspends, resumes = (long)state.resumes;
            if (suspends != _suspendsSeen)
            {
                _suspendsSeen = suspends;
                Jage.Input.InputActionMap.CancelForHost();
                if (_suspending != null)
                {
                    foreach (Delegate handler in _suspending.GetInvocationList())
                    {
                        try
                        {
                            using var _ = GameHandlers.Scope(handler);
                            ((Action)handler)();
                        }
                        catch (Exception e) { Fault.Report("managed", "a Suspending handler threw", e); }
                    }
                }
            }
            if (resumes != _resumesSeen)
            {
                _resumesSeen = resumes;
                Jage.Input.InputActionMap.CancelForHost();
                double slept = state.last_slept_ns / 1e9;
                if (_resumed != null)
                {
                    foreach (Delegate handler in _resumed.GetInvocationList())
                    {
                        try
                        {
                            using var _ = GameHandlers.Scope(handler);
                            ((Action<double>)handler)(slept);
                        }
                        catch (Exception e) { Fault.Report("managed", "a Resumed handler threw", e); }
                    }
                }
            }
        }

        /// <summary>Keeps the splash over the game's frames until ReleaseSplash or after timeoutSeconds of them (at most 600), whichever comes first: a game that streams or generates its world over its first frames shows the splash until that world stands. Called while the game boots or in its first frame. Without a splash the hold's frames are loading frames all the same: IsHidden reads true, the window shows the clear colour and the game's screen panels (its own loading document), and play begins at the release; at the timeout a warning names the missing ReleaseSplash.</summary>
        public static void HoldSplash(float timeoutSeconds = 30f) { if (Engine.Attached) Engine.Api->app_hold_splash(timeoutSeconds); }

        /// <summary>Ends HoldSplash: the splash fades into the game's frames from the next frame on.</summary>
        public static void ReleaseSplash() { if (Engine.Attached) Engine.Api->app_release_splash(); }

        private static long CoverMilliseconds(float seconds) =>
            float.IsFinite(seconds) ? (long)(Math.Clamp(seconds, 0f, 600f) * 1000f + 0.5f) : 30000;

        /// <summary>Shows the project's loading screen in play without changing scene. Set LoadingProgress and LoadingStatus while assets bind. After timeoutSeconds (at most 600) the player warns once and releases it.</summary>
        public static void ShowLoadingScreen(float timeoutSeconds = 30f) => Set(Abi.JAGE_APP_LOADING_SCREEN_MS, CoverMilliseconds(timeoutSeconds));

        /// <summary>Releases ShowLoadingScreen. A scene load can still keep the screen up.</summary>
        public static void HideLoadingScreen() => Set(Abi.JAGE_APP_LOADING_SCREEN_MS, -1);

        /// <summary>The game covers the picture itself. Lift upload limits without drawing the player screen or pausing audio. After timeoutSeconds (at most 600) the player warns once and ends the cover.</summary>
        public static void BeginCover(float timeoutSeconds = 30f) => Set(Abi.JAGE_APP_COVER_MS, CoverMilliseconds(timeoutSeconds));

        /// <summary>Ends BeginCover when the game opens its picture.</summary>
        public static void EndCover() => Set(Abi.JAGE_APP_COVER_MS, -1);

        /// <summary>Whether the light around the last camera drawn has settled. True without dynamic GI or with the scene clipmap off. After moving the camera, let a frame draw before polling.</summary>
        public static bool LightingSettled => !Engine.Attached || Get(Abi.JAGE_APP_LIGHTING_SETTLED) != 0;

        /// <summary>Call under a loading screen, splash hold or game cover before releasing it. Keep the cover through the first draw after release and until the light settles, for at most maxFrames draws (0 cancels, 900 maximum). Check IsHidden before opening your own picture. Never blocks the calling thread.</summary>
        public static void WaitForLighting(int maxFrames = 120) => Set(Abi.JAGE_APP_WAIT_FOR_LIGHTING, Math.Clamp(maxFrames, 0, 900));

        /// <summary>Say that the light changed at once, and that the light which walls, floors and ceilings pass on has to be made anew now, in the whole scene. The engine sees by itself when a lamp, the sun, the sky or a material changes; call this when your game changes many things together, once at the change and not in every frame. Does nothing without dynamic GI.</summary>
        public static void RefreshLighting() { if (Engine.Attached) Engine.Api->render_refresh_lighting(null); }

        /// <summary>The same for an area, which goes first while the rest of the scene keeps its light: a room round the corner of a lamp that went out, where only light that walls passed on had arrived.</summary>
        public static void RefreshLighting(Bounds area) => RefreshLighting((Vec3d)area.Min, (Vec3d)area.Max);

        /// <summary>The same between two corners in double precision, for places far from the world's origin.</summary>
        public static void RefreshLighting(Vec3d from, Vec3d to)
        {
            if (!Engine.Attached) return;
            double* box = stackalloc double[6] { Math.Min(from.x, to.x), Math.Min(from.y, to.y), Math.Min(from.z, to.z), Math.Max(from.x, to.x), Math.Max(from.y, to.y), Math.Max(from.z, to.z) };
            Engine.Api->render_refresh_lighting(box);
        }

        /// <summary>The loading screen's bar, 0 to 1, while the game builds its world behind it; a negative value takes the bar away again. At the start it fills what the engine's own steps left of the bar. Reads -1 while the game has not set it.</summary>
        public static float LoadingProgress
        {
            get => Engine.Attached ? Engine.Api->app_loading_progress() : -1f;
            set { if (Engine.Attached) Engine.Api->app_set_loading_progress(value); }
        }

        /// <summary>The loading screen's status line; empty: the engine names its own step at the start and shows none in play.</summary>
        public static string LoadingStatus
        {
            get
            {
                if (!Engine.Attached) return "";
                return NativeText.Read(Engine.Api->app_loading_status_snapshot);
            }
            set
            {
                if (!Engine.Attached) return;
                using var t = new Utf8(value ?? "", stackalloc byte[256]);
                Engine.Api->app_set_loading_status(t.Ptr, t.Length);
            }
        }

        /// <summary>Whether the player's loading screen is on screen now: after the logos at the start, or in play for ShowLoadingScreen or a scene load.</summary>
        public static bool LoadingScreenShown => Engine.Attached && Engine.Api->app_loading_screen_shown() != 0;

        /// <summary>Whether the presented world (Player.Presented) is not in yet around the player: at a start, after a change of the presented world and after a far jump, from the frame in which it happens, or while the ground under a source that needs it is late (StreamingSource.ground). Frames are drawn and input is read meanwhile; false without a streamed world (manual 26). Main thread; another thread reads what the last frame said.</summary>
        public static bool WorldLoading => Engine.Attached && Get(Abi.JAGE_APP_WORLD_LOADING) != 0;

        /// <summary>Whether the game stands still for ground: the simulation, or in a joined world the prediction of the own body, takes no step until the colliders under it are in. True at the start of a streamed world until the first step, from the first frame after a teleport or a drop into ground that is not in, and while a body walks up to such ground; false again in the frame of the next step. Simulation systems do not run meanwhile, so read it in a Presentation system. WorldLoading lasts longer: until the chunks are drawn too (manual 26).</summary>
        public static bool WaitsForGround => Engine.Attached && Get(Abi.JAGE_APP_WAITS_FOR_GROUND) != 0;

        /// <summary>The share of those first chunks that is in, from 0 to 1; 1 without a streamed world or once they are in.</summary>
        public static float WorldLoadProgress => Engine.Attached ? Get(Abi.JAGE_APP_WORLD_LOAD_PERMILLE) / 1000f : 1f;

        /// <summary>True under the startup splash, a ShowLoadingScreen request or a game cover. The game may lift its per-frame budgets.</summary>
        public static bool IsHidden => Engine.Attached && Engine.Api->app_hidden() != 0;

        public static bool OpenUrl(string url)
        {
            if (!Engine.Attached) return false;
            using var u = new Utf8(url, stackalloc byte[256]);
            return Engine.Api->app_open_url(u.Ptr, u.Length) != 0;
        }

        /// <summary>True once the shipped player's background pipeline replay thread (jage-pipelines) has finished, with the first game frame on a computer that draws in software, which makes nothing ahead, or at once when no replay runs beside play (chapters 22 and 26).</summary>
        public static bool PipelinesReady => !Engine.Attached || Get(Abi.JAGE_APP_STARTUP_REPLAY_DONE) != 0;

        /// <summary>Raised once on the main thread when background pipeline replay finishes (PipelinesReady turns true, matching pipelines_replayed), on a computer that draws in software after the first game frame; never where PipelinesReady is true from the start, so ask that first.</summary>
        [CalledPerEvent] public static event Action? PipelinesReplayed
        {
            add { _pipelinesReplayed += value; WatchPipelines(); }
            remove { _pipelinesReplayed -= value; }
        }
        private static event Action? _pipelinesReplayed;
        private static bool _watchingPipelines, _pipelinesReady = true;

        private static void WatchPipelines()
        {
            if (!PipelinesReady) _pipelinesReady = false;
            if (_watchingPipelines) return;
            _watchingPipelines = true;
            _pipelinesReady = PipelinesReady;
            Services.FrameEnded += _ => CheckPipelines();
        }

        private static void CheckPipelines()
        {
            bool now = PipelinesReady;
            if (!now) { _pipelinesReady = false; return; }
            if (_pipelinesReady) return;
            _pipelinesReady = true;
            Action? handlers = _pipelinesReplayed;
            if (handlers == null) return;
            foreach (Delegate handler in handlers.GetInvocationList())
            {
                try
                {
                    using var _ = GameHandlers.Scope(handler);
                    ((Action)handler)();
                }
                catch (Exception e) { Fault.Report("managed", "a PipelinesReplayed handler threw", e); }
            }
        }

        /// <summary>Startup timings and shader/pipeline compile figures matching --startup-report (chapters 22 and 26).</summary>
        public static StartupReport Startup
        {
            get
            {
                bool replayDone = PipelinesReady;
                return new(
                    Get(Abi.JAGE_APP_STARTUP_READY) != 0,
                    Get(Abi.JAGE_APP_STARTUP_FIRST_FRAME_NS) / 1e6,
                    Get(Abi.JAGE_APP_STARTUP_FIRST_PIXEL_NS) / 1e6,
                    (ulong)Math.Max(0, Get(Abi.JAGE_APP_STARTUP_SHADERS_SOURCE)),
                    (ulong)Math.Max(0, Get(Abi.JAGE_APP_STARTUP_SHADERS_LIBRARY)),
                    (ulong)Math.Max(0, Get(Abi.JAGE_APP_STARTUP_PIPELINES)),
                    Get(Abi.JAGE_APP_STARTUP_SHADER_NS) / 1e6,
                    Get(Abi.JAGE_APP_STARTUP_PIPELINE_NS) / 1e6,
                    Get(Abi.JAGE_APP_STARTUP_REPLAY_NS) / 1e6,
                    (ulong)Math.Max(0, Get(Abi.JAGE_APP_STARTUP_REPLAYED_PIPELINES)),
                    (ulong)Math.Max(0, Get(Abi.JAGE_APP_STARTUP_PIPELINE_HITS)),
                    (ulong)Math.Max(0, Get(Abi.JAGE_APP_STARTUP_PIPELINE_MISSES)),
                    Get(Abi.JAGE_APP_STARTUP_REPLAY_IN_PLAY) != 0,
                    replayDone);
            }
        }

        internal static string Text(uint which) => Engine.Attached ? NativeText.Read(which, Engine.Api->app_text_snapshot) : "";
        internal static long Get(uint setting) => Engine.Attached ? Engine.Api->app_get(setting) : 0;
        internal static void Set(uint setting, long value) { if (Engine.Attached) Engine.Api->app_set(setting, value); }
    }

    public readonly record struct QualityFeature(string Key, string State, string Source, string Reason,
        string ApplyClass, string CostClass, string ActiveState, bool RestartRequired)
    {
        /// <summary>The Project Settings group, or empty for a key outside Rendering.</summary>
        public string Group { get; init; } = "";
        public string Label { get; init; } = "";
        public string Description { get; init; } = "";
        /// <summary>The allowed values or range from the render feature registry.</summary>
        public string States { get; init; } = "";
    }

    /// <summary>The temporal upscaler of the quality key render.upscaler (chapter 15, "Upscalers").</summary>
    public enum UpscalerBackend { None, Fsr, Xess }
    /// <summary>The render scale an upscaler runs at, render.upscaler_mode: NativeAa 1, Quality 1/1.5 (FSR) or 1/1.7 (XeSS) down to UltraPerformance 1/3.</summary>
    public enum UpscalerMode { NativeAa, Quality, Balanced, Performance, UltraPerformance }

    /// <summary>Increasing inner sun shadow radii in metres, or fractions of the shadow distance when Shares is true.</summary>
    public readonly record struct ShadowLevelEnds(double First, double? Second = null, double? Third = null, bool Shares = false);

    /// <summary>The first start check in this run. Width and height are display pixels. GpuMs is zero without a measurement.</summary>
    public readonly record struct FirstStartResult(bool Ended, string Tier, int Width, int Height, double RenderScale, double GpuMs);

    /// <summary>Graphics settings resolved by the player (chapters 15, 22 and 26).</summary>
    public static unsafe class Quality
    {
        public static string? Get(string key)
        {
            if (!Engine.Attached) return null;
            using var k = new Utf8(key, stackalloc byte[128]);
            byte* buffer = stackalloc byte[512];
            uint n = Engine.Api->quality_get(k.Ptr, k.Length, buffer, 512);
            if (n == uint.MaxValue) return null;
            if (n <= 512) return System.Text.Encoding.UTF8.GetString(buffer, (int)n);
            byte[] bytes = new byte[n];
            fixed (byte* p = bytes) n = Engine.Api->quality_get(k.Ptr, k.Length, p, (uint)bytes.Length);
            return n <= bytes.Length ? System.Text.Encoding.UTF8.GetString(bytes, 0, (int)n) : null;
        }

        /// <summary>False for a refused state, or for a player choice whose graphics.json write failed (the choice holds for the run).</summary>
        public static bool Set(string key, string state, bool playerChoice = false)
        {
            if (!Engine.Attached) return false;
            using var k = new Utf8(key, stackalloc byte[128]);
            using var v = new Utf8(state, stackalloc byte[128]);
            return Engine.Api->quality_set(k.Ptr, k.Length, v.Ptr, v.Length, playerChoice ? 1u : 0u) != 0;
        }
        public static bool Set(string key, bool state, bool playerChoice = false) => Set(key, state ? "true" : "false", playerChoice);
        public static bool Set(string key, int state, bool playerChoice = false) => Set(key, state.ToString(CultureInfo.InvariantCulture), playerChoice);
        public static bool Set(string key, float state, bool playerChoice = false) => Set(key, state.ToString("R", CultureInfo.InvariantCulture), playerChoice);
        /// <summary>Remove the game's override for this key, leaving locks and saved player choices in place.</summary>
        public static bool Unset(string key)
        {
            if (!Engine.Attached) return false;
            using var k = new Utf8(key, stackalloc byte[128]);
            return Engine.Api->quality_set(k.Ptr, k.Length, null, 0, 2u) != 0;
        }
        public static bool Lock(string key, bool locked = true)
        {
            if (!Engine.Attached) return false;
            using var k = new Utf8(key, stackalloc byte[128]);
            return Engine.Api->quality_lock(k.Ptr, k.Length, locked ? 1 : 0) != 0;
        }
        public static bool Save() => Engine.Attached && Engine.Api->quality_save() != 0;
        /// <summary>The latest first start check in this run, or null if none started. Read the measured choice once Ended and GpuMs is positive.</summary>
        public static FirstStartResult? FirstStart
        {
            get
            {
                string text = Application.Text(Abi.JAGE_APP_FIRST_START);
                if (text.Length == 0) return null;
                using var result = System.Text.Json.JsonDocument.Parse(text);
                var value = result.RootElement;
                bool ended = value.GetProperty("ended").GetBoolean();
                if (!value.TryGetProperty("tier", out var tier)) return new(ended, "", 0, 0, 0, 0);
                return new(ended, tier.GetString() ?? "", value.GetProperty("width").GetInt32(), value.GetProperty("height").GetInt32(),
                           value.GetProperty("render_scale").GetDouble(), value.GetProperty("gpu_ms").GetDouble());
            }
        }

        /// <summary>The running quality tier name.</summary>
        public static string Tier
        {
            get
            {
                if (!Engine.Attached) return "";
                byte* buffer = stackalloc byte[128];
                uint n = Engine.Api->quality_tier(buffer, 128);
                if (n == 0) return "";
                if (n <= 128) return System.Text.Encoding.UTF8.GetString(buffer, (int)n);
                byte[] bytes = new byte[n];
                fixed (byte* p = bytes) n = Engine.Api->quality_tier(p, (uint)bytes.Length);
                return n <= bytes.Length ? System.Text.Encoding.UTF8.GetString(bytes, 0, (int)n) : "";
            }
        }
        /// <summary>The quality tier names this profile offers.</summary>
        public static string[] Tiers
        {
            get
            {
                if (!Engine.Attached) return Array.Empty<string>();
                byte* buffer = stackalloc byte[256];
                uint n = Engine.Api->quality_tiers(buffer, 256);
                if (n == 0) return Array.Empty<string>();
                string text;
                if (n <= 256) text = System.Text.Encoding.UTF8.GetString(buffer, (int)n);
                else
                {
                    byte[] bytes = new byte[n];
                    fixed (byte* p = bytes) n = Engine.Api->quality_tiers(p, (uint)bytes.Length);
                    if (n == 0 || n > bytes.Length) return Array.Empty<string>();
                    text = System.Text.Encoding.UTF8.GetString(bytes, 0, (int)n);
                }
                return text.Split('\n');
            }
        }
        /// <summary>Queues a live tier change through QualityChange, keeping the game, player and command-line layers.</summary>
        public static bool SetTier(string tier)
        {
            if (!Engine.Attached) return false;
            using var t = new Utf8(tier ?? "", stackalloc byte[128]);
            return Engine.Api->quality_set_tier(t.Ptr, t.Length) != 0;
        }
        /// <summary>True while a live tier or variant/resource key change is queued or warming up and has not yet committed.</summary>
        public static bool ChangePending => Engine.Attached && Engine.Api->quality_change_pending() != 0;
        /// <summary>The upscaler the settings ask for; the render.upscaler feature's Source and Reason say which one the device runs and why.</summary>
        public static UpscalerBackend Upscaler
        {
            get => Get("render.upscaler") switch { "fsr" => UpscalerBackend.Fsr, "xess" => UpscalerBackend.Xess, _ => UpscalerBackend.None };
            set => Set("render.upscaler", value switch { UpscalerBackend.Fsr => "fsr", UpscalerBackend.Xess => "xess", _ => "none" });
        }
        /// <summary>The upscaler's mode, render.upscaler_mode.</summary>
        public static UpscalerMode UpscalerQuality
        {
            get => Get("render.upscaler_mode") switch
            {
                "native_aa" => UpscalerMode.NativeAa, "balanced" => UpscalerMode.Balanced, "performance" => UpscalerMode.Performance,
                "ultra_performance" => UpscalerMode.UltraPerformance, _ => UpscalerMode.Quality,
            };
            set => Set("render.upscaler_mode", value switch
            {
                UpscalerMode.NativeAa => "native_aa", UpscalerMode.Balanced => "balanced", UpscalerMode.Performance => "performance",
                UpscalerMode.UltraPerformance => "ultra_performance", _ => "quality",
            });
        }
        public static QualityFeature[] Features
        {
            get
            {
                if (!Engine.Attached) return Array.Empty<QualityFeature>();
                uint count = Engine.Api->quality_count();
                var features = new QualityFeature[count];
                for (uint i = 0; i < count; ++i)
                    features[i] = new QualityFeature(Field(i, 0), Field(i, 1), Field(i, 2), Field(i, 3),
                        Field(i, 4), Field(i, 5), Field(i, 6), Field(i, 7) == "true")
                    {
                        Group = Field(i, 8), Label = Field(i, 9), Description = Field(i, 10), States = Field(i, 11)
                    };
                return features;
            }
        }
        private static string Field(uint index, uint field)
        {
            byte* buffer = stackalloc byte[512];
            uint n = Engine.Api->quality_feature(index, field, buffer, 512);
            if (n == uint.MaxValue) return "";
            if (n <= 512) return System.Text.Encoding.UTF8.GetString(buffer, (int)n);
            byte[] bytes = new byte[n];
            fixed (byte* p = bytes) n = Engine.Api->quality_feature(index, field, p, (uint)bytes.Length);
            return n <= bytes.Length ? System.Text.Encoding.UTF8.GetString(bytes, 0, (int)n) : "";
        }
        [CalledPerEvent] public static event Action? Changed
        {
            add
            {
                if (value == null) return;
                if (_changed == null)
                {
                    _generation = Engine.Attached ? Engine.Api->quality_generation() : 0;
                    Services.FrameEnded += Observe;
                }
                _changed += value;
            }
            remove
            {
                if (value == null) return;
                _changed -= value;
                if (_changed == null) Services.FrameEnded -= Observe;
            }
        }
        private static event Action? _changed;
        private static ulong _generation;

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            if (_changed == null) return;
            _changed = GameHandlers.Drop(_changed, owner);
            if (_changed == null) Services.FrameEnded -= Observe;
        }
        private static void Observe(float dt)
        {
            _ = dt;
            ulong generation = Engine.Attached ? Engine.Api->quality_generation() : 0;
            if (generation == _generation) return;
            _generation = generation;
            GameHandlers.Invoke(_changed);
        }

        /// <summary>Requested display encoding, sdr, hdr10 or scrgb. On macOS use scrgb for EDR. An hdr10 request there presents SDR.</summary>
        public static string OutputMode { get => Get("display.output") ?? "sdr"; set => Set("display.output", value); }
        /// <summary>SDR white luminance in nits on absolute luminance displays, from 80 to 500.</summary>
        public static float PaperWhite
        {
            get => float.TryParse(Get("display.paper_white"), NumberStyles.Float, CultureInfo.InvariantCulture, out float nits) ? nits : 203f;
            set => Set("display.paper_white", value);
        }

        public static int VSyncCount { get => (int)Application.Get(Abi.JAGE_APP_VSYNC_COUNT); set => Application.Set(Abi.JAGE_APP_VSYNC_COUNT, value); }
        /// <summary>1 is the renderer's own choice; above 1 keeps the detailed levels of LOD groups further, below 1 drops them sooner. Mesh levels follow <see cref="MeshLodThreshold"/>.</summary>
        public static float LodBias { get => Application.Get(Abi.JAGE_APP_LOD_BIAS_PERCENT) / 100f; set => Application.Set(Abi.JAGE_APP_LOD_BIAS_PERCENT, (long)MathF.Round(value * 100f)); }
        /// <summary>Triangles shared by the cameras and shadow views of a frame. Zero disables the budget.</summary>
        public static int TriangleBudget
        {
            get => int.TryParse(Get("lod.triangle_budget"), NumberStyles.Integer, CultureInfo.InvariantCulture, out int triangles) ? triangles : 0;
            set => Set("lod.triangle_budget", value);
        }
        /// <summary>The error in pixels of the view a mesh level may show: 1 is one pixel, 2 draws each coarser level from half the distance.</summary>
        public static float MeshLodThreshold
        {
            get => float.TryParse(Get("lod.mesh_threshold"), NumberStyles.Float, CultureInfo.InvariantCulture, out float pixels) ? pixels : 1f;
            set => Set("lod.mesh_threshold", value);
        }
        /// <summary>One to three inner ends, or null for automatic placement. The last level reaches the fitted distance (chapter 15, "Shadow levels").</summary>
        public static ShadowLevelEnds? ShadowLevelEnds
        {
            get
            {
                string? state = Get("shadows.level_ends");
                if (state is null or "auto") return null;
                using var doc = System.Text.Json.JsonDocument.Parse(state);
                bool shares = doc.RootElement.TryGetProperty("shares", out var ends);
                if (!shares) ends = doc.RootElement.GetProperty("metres");
                int count = ends.GetArrayLength();
                return new ShadowLevelEnds(ends[0].GetDouble(), count > 1 ? ends[1].GetDouble() : null, count > 2 ? ends[2].GetDouble() : null, shares);
            }
            set
            {
                if (value is not { } ends) { Set("shadows.level_ends", "auto"); return; }
                string unit = ends.Shares ? "shares" : "metres";
                string list = ends.First.ToString("R", CultureInfo.InvariantCulture);
                if (ends.Second is double second) list += "," + second.ToString("R", CultureInfo.InvariantCulture);
                if (ends.Third is double third) list += (ends.Second.HasValue ? "," : ",null,") + third.ToString("R", CultureInfo.InvariantCulture);
                Set("shadows.level_ends", "{\"" + unit + "\":[" + list + "]}");
            }
        }
        /// <summary>Estimated occluder thickness in metres at a view depth of 3 m. Smaller values let more light through narrow gaps.</summary>
        public static float AoThickness
        {
            get => float.TryParse(Get("ao.thickness"), NumberStyles.Float, CultureInfo.InvariantCulture, out float metres) ? metres : 0.15f;
            set => Set("ao.thickness", value);
        }
        /// <summary>The allowed error in shadow texels, 1 by default. Zero follows the camera. Cell plants always use the camera's mesh in the nearest sun ring.</summary>
        public static float ShadowLodThreshold
        {
            get => float.TryParse(Get("shadows.lod_threshold"), NumberStyles.Float, CultureInfo.InvariantCulture, out float texels) ? texels : 1f;
            set => Set("shadows.lod_threshold", value);
        }
        /// <summary>the water and weather tier the renderer draws with (manual 37, "Quality tiers and the sampled sea"); Auto: the host's settings, the platform profile's</summary>
        public static Components.WaterWeatherTier WaterWeatherTier { get => (Components.WaterWeatherTier)Application.Get(Abi.JAGE_APP_WATER_WEATHER_TIER); set => Application.Set(Abi.JAGE_APP_WATER_WEATHER_TIER, (long)value); }
    }

    /// <summary>The interface's orientation (chapter 04, "iOS"): LandscapeLeft is the device turned a quarter clockwise from portrait, its home side on the left.</summary>
    public enum ScreenOrientation
    {
        Unknown = 0,
        Portrait = 1,
        PortraitUpsideDown = 2,
        LandscapeLeft = 3,
        LandscapeRight = 4,
    }

    /// <summary>How the host window covers its display (chapter 04, "Window modes").</summary>
    public enum FullScreenMode
    {
        ExclusiveFullScreen = 0,
        FullScreenWindow = 1,
        MaximizedWindow = 2,
        Windowed = 3,
    }

    /// <summary>A display mode of the host window's display.</summary>
    public readonly struct Resolution : IEquatable<Resolution>
    {
        public readonly int Width, Height;
        public readonly double RefreshRate;
        public Resolution(int width, int height, double refreshRate) { Width = width; Height = height; RefreshRate = refreshRate; }
        public bool Equals(Resolution o) => Width == o.Width && Height == o.Height && RefreshRate == o.RefreshRate;
        public override bool Equals(object? o) => o is Resolution r && Equals(r);
        public override int GetHashCode() => HashCode.Combine(Width, Height, RefreshRate);
        public override string ToString() => Width + " x " + Height + " @ " + RefreshRate.ToString("0.##", CultureInfo.InvariantCulture) + "Hz";
    }

    /// <summary>The host's window in pixels; 0 in a headless run.</summary>
    public static unsafe class Screen
    {
        public static int Width => (int)Application.Get(Abi.JAGE_APP_SCREEN_WIDTH);
        public static int Height => (int)Application.Get(Abi.JAGE_APP_SCREEN_HEIGHT);

        /// <summary>The display stays lit while true (Unity's Screen.sleepTimeout NeverSleep); player.keep_screen_on gives the start value (chapter 04, "Screen on").</summary>
        public static bool KeepScreenOn { get => Application.Get(Abi.JAGE_APP_KEEP_SCREEN_ON) == 1; set => Application.Set(Abi.JAGE_APP_KEEP_SCREEN_ON, value ? 1 : 0); }
        /// <summary>false where the platform has no such switch (Linux, the headless profiles, Windows in session 0): KeepScreenOn then stays false</summary>
        public static bool KeepScreenOnSupported => Application.Get(Abi.JAGE_APP_KEEP_SCREEN_ON) >= 0;

        /// <summary>The part of the window no system bar, rounded corner or camera housing covers, in pixels from the top left (chapter 04, "iOS"); the whole window elsewhere</summary>
        public static Rect SafeArea
        {
            get
            {
                float left = Application.Get(Abi.JAGE_APP_SAFE_AREA_LEFT), top = Application.Get(Abi.JAGE_APP_SAFE_AREA_TOP);
                float right = Application.Get(Abi.JAGE_APP_SAFE_AREA_RIGHT), bottom = Application.Get(Abi.JAGE_APP_SAFE_AREA_BOTTOM);
                return new Rect(left, top, MathF.Max(0, Width - left - right), MathF.Max(0, Height - top - bottom));
            }
        }

        /// <summary>The interface's orientation in UIKit's names; Unknown on the desktop</summary>
        public static ScreenOrientation Orientation => (ScreenOrientation)Application.Get(Abi.JAGE_APP_SCREEN_ORIENTATION);

        public static FullScreenMode FullScreenMode
        {
            get => FromEngine(Application.Get(Abi.JAGE_APP_WINDOW_MODE));
            set => Application.Set(Abi.JAGE_APP_WINDOW_MODE, ToHost(value));
        }

        public static bool FullScreen
        {
            get => FullScreenMode is FullScreenMode.FullScreenWindow or FullScreenMode.ExclusiveFullScreen;
            set => FullScreenMode = value ? FullScreenMode.FullScreenWindow : FullScreenMode.Windowed;
        }

#if JAGE_ENGINE_SERVICES
        /// <summary>Asynchronous capture of the next presented frame (including screen panels) as top-down RGBA8 bytes: records the GPU copy with the frame and resolves 1 to a few frames later without waiting on any play frame (manual 26).</summary>
        public static Rendering.ScreenCaptureRequest Capture() => Rendering.Images.CaptureScreenBytes();
        public static void Capture([CalledPerEvent] Action<Rendering.ScreenCaptureRequest> onComplete) => Rendering.ScreenCaptureRequest.Watch(Capture(), onComplete);
#endif

        /// <summary>the display modes of the window's display, smallest first; empty without a window</summary>
        public static Resolution[] Resolutions
        {
            get
            {
                if (!Engine.Attached) return Array.Empty<Resolution>();
                void* data = null;
                uint n = Engine.Api->app_resolutions_snapshot(&data);
                uint[] raw = NativeData.Take<uint>(data, (ulong)n * 3);
                var all = new Resolution[n];
                for (int i = 0; i < n; ++i) all[i] = new Resolution((int)raw[i * 3], (int)raw[i * 3 + 1], raw[i * 3 + 2] / 1000.0);
                return all;
            }
        }

        /// <summary>the window's size in pixels and its mode (an exclusive mode switches the display to that size)</summary>
        public static void SetResolution(int width, int height, FullScreenMode mode)
        {
            if (Engine.Attached && width > 0 && height > 0) Engine.Api->app_set_resolution((uint)width, (uint)height, (uint)ToHost(mode));
        }

        public static void SetResolution(int width, int height, bool fullScreen) => SetResolution(width, height, fullScreen ? FullScreenMode.FullScreenWindow : FullScreenMode.Windowed);

        private static long ToHost(FullScreenMode m) => m switch
        {
            FullScreenMode.MaximizedWindow => 1, FullScreenMode.FullScreenWindow => 2, FullScreenMode.ExclusiveFullScreen => 3, _ => 0,
        };

        private static FullScreenMode FromEngine(long m) => m switch
        {
            1 => FullScreenMode.MaximizedWindow, 2 => FullScreenMode.FullScreenWindow, 3 => FullScreenMode.ExclusiveFullScreen, _ => FullScreenMode.Windowed,
        };
    }

    /// <summary>Startup timings and shader/pipeline compile figures recorded at the first game frame and refreshed when background pipeline replay finishes (chapters 22 and 26).</summary>
    public readonly record struct StartupReport(
        bool Ready,
        double FirstFrameMs,
        double FirstPixelMs,
        ulong ShadersFromSource,
        ulong ShadersFromLibrary,
        ulong Pipelines,
        double ShaderMs,
        double PipelineMs,
        double ReplayMs,
        ulong ReplayedPipelines,
        ulong PipelineHits,
        ulong PipelineMisses,
        bool ReplayInPlay = false,
        bool ReplayDone = true)
    {
        public ulong Shaders => ShadersFromSource + ShadersFromLibrary;
    }

    /// <summary>The machine (chapter 04): what a support bundle or a performance report prints.</summary>
    public static class SystemInfo
    {
        public static string ProcessorName => Application.Text(Abi.JAGE_APP_PROCESSOR);
        public static int ProcessorCount => (int)Application.Get(Abi.JAGE_APP_PROCESSOR_COUNT);
        public static int MemoryMegabytes => (int)Application.Get(Abi.JAGE_APP_MEMORY_MB);
        public static string DeviceModel => Application.Text(Abi.JAGE_APP_DEVICE_MODEL);
        public static string GraphicsDeviceName => Application.Text(Abi.JAGE_APP_GRAPHICS_DEVICE);
        /// <summary>True when the graphics device has a separate queue for copies.</summary>
        public static bool AsyncCopy => Application.Get(Abi.JAGE_APP_ASYNC_COPY) != 0;
        public static string GraphicsApi => Application.Text(Abi.JAGE_APP_GRAPHICS_API);
        public static int GraphicsMemoryMegabytes => (int)Application.Get(Abi.JAGE_APP_GRAPHICS_MEMORY_MB);
        /// <summary>PCI/adapter vendor id (D3D12 VendorId, Vulkan vendorID; 0 on Metal, OpenGL ES and Null).</summary>
        public static uint GraphicsDeviceVendorId => (uint)Application.Get(Abi.JAGE_APP_GRAPHICS_VENDOR_ID);
        /// <summary>PCI/adapter device id (D3D12 DeviceId, Vulkan deviceID; 0 on Metal, OpenGL ES and Null).</summary>
        public static uint GraphicsDeviceId => (uint)Application.Get(Abi.JAGE_APP_GRAPHICS_DEVICE_ID);
        /// <summary>Graphics driver/system version (D3D12 UMD version, Vulkan driverInfo and driverVersion, Metal OS build, OpenGL ES GL_VERSION; empty on Null).</summary>
        public static string GraphicsDriverVersion => Application.Text(Abi.JAGE_APP_GRAPHICS_DRIVER_VERSION);
        /// <summary>the system's name and version ("macOS 27.2.0", "Windows 10.0.26100"; Linux its distribution's description)</summary>
        public static string OperatingSystem => _operatingSystem ??= DescribeSystem();
        /// <summary>the computer's network name, which its owner gave it: the engine's platform::host_name(), one value with C++</summary>
        public static string DeviceName => Application.Text(Abi.JAGE_APP_DEVICE_NAME);
        private static string? _operatingSystem;

        private static string DescribeSystem()
        {
            string version = Environment.OSVersion.Version.ToString();
            if (global::System.OperatingSystem.IsMacOS()) return "macOS " + version;
            if (global::System.OperatingSystem.IsWindows()) return "Windows " + version;
            if (global::System.OperatingSystem.IsIOS()) return "iOS " + version;
            if (global::System.OperatingSystem.IsAndroid()) return "Android " + version;
            return System.Runtime.InteropServices.RuntimeInformation.OSDescription;
        }
    }

    /// <summary>Small player settings by key in the persistent data folder (preferences.json); Save writes them.</summary>
    public static unsafe class Preferences
    {
        public static string? Get(string key)
        {
            if (!Engine.Attached) return null;
            return NativeText.ReadKeyed(key, Engine.Api->prefs_get_snapshot);
        }

        public static string GetString(string key, string fallback = "") => Get(key) ?? fallback;
        public static int GetInt(string key, int fallback = 0) => int.TryParse(Get(key), NumberStyles.Integer, CultureInfo.InvariantCulture, out int v) ? v : fallback;
        public static float GetFloat(string key, float fallback = 0) => float.TryParse(Get(key), NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : fallback;
        public static bool Has(string key) => Get(key) != null;

        public static void Set(string key, string value)
        {
            if (!Engine.Attached) return;
            using var k = new Utf8(key, stackalloc byte[128]);
            using var v = new Utf8(value, stackalloc byte[256]);
            Engine.Api->prefs_set(k.Ptr, k.Length, v.Ptr, v.Length);
        }

        public static void SetString(string key, string value) => Set(key, value);
        public static void SetInt(string key, int value) => Set(key, value.ToString(CultureInfo.InvariantCulture));
        public static void SetFloat(string key, float value) => Set(key, value.ToString("R", CultureInfo.InvariantCulture));

        public static void Delete(string key)
        {
            if (!Engine.Attached || key.Length == 0) return;
            using var k = new Utf8(key, stackalloc byte[128]);
            Engine.Api->prefs_delete(k.Ptr, k.Length);
        }

        public static void DeleteAll() { if (Engine.Attached) Engine.Api->prefs_delete(null, 0); }
        public static bool Save() => Engine.Attached && Engine.Api->prefs_save() != 0;
    }
}
