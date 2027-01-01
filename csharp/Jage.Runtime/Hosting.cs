// source: own, manual 22 "CoreCLR hosting"
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

[assembly: InternalsVisibleTo("Jage.Editor")]

namespace Jage.Hosting
{
    internal sealed class AssertionFailed : Exception
    {
        public AssertionFailed(string message) : base(message) { }
    }

    /// <summary>A failed Debug.Assert of a game's Debug code is a fault of the game, as its exceptions are: .NET's own listener would end the process, the editor with it.</summary>
    internal sealed class GameAsserts : DefaultTraceListener
    {
        private static readonly object Gate = new();

        public static void ListenFor(Assembly code)
        {
            if (code.GetCustomAttribute<DebuggableAttribute>() is not { IsJITOptimizerDisabled: true }) return;
            lock (Gate)
            {
                if (Trace.Listeners["Default"] is GameAsserts) return;
                Trace.Listeners.Remove("Default");
                Trace.Listeners.Insert(0, new GameAsserts());
            }
        }

        public override void Fail(string? message) => Fail(message, null);

        public override void Fail(string? message, string? detailMessage)
        {
            if (Debugger.IsAttached) { Debugger.Break(); return; }
            throw new AssertionFailed("Assertion failed: " + message + (string.IsNullOrEmpty(detailMessage) ? "" : ", " + detailMessage));
        }
    }

    /// <summary>CoreCLR hosting: the editor's entry points; every game assembly loads into a collectible context.</summary>
    public static unsafe class Host
    {
        private sealed class GameContext : AssemblyLoadContext
        {
            private readonly string _dir;
            public GameContext(string name, string dir) : base(name, isCollectible: true) { _dir = dir; }
            /// <summary>the game's own assemblies this context loaded from its directory: the host watches them for hot reload</summary>
            public readonly List<string> Dependencies = new();
            private readonly Dictionary<string, DateTime> _written = new(StringComparer.Ordinal);

            /// <summary>every assembly file this context read is still the one on the disk</summary>
            public bool Unchanged()
            {
                lock (_written)
                {
                    foreach ((string path, DateTime at) in _written)
                        if (File.GetLastWriteTimeUtc(path) != at) return false;
                }
                return true;
            }

            [UnconditionalSuppressMessage("Trimming", "IL2026", Justification = "CoreCLR hosting only; NativeAOT links games statically")]
            protected override Assembly? Load(AssemblyName name)
            {
                if (name.Name is "Jage.Runtime" or "Jage.Editor") return null;  // shared from the default context, so types match
                string path = Path.Combine(_dir, name.Name + ".dll");
                if (!File.Exists(path)) return null;
                lock (Dependencies) Dependencies.Add(path);
                return LoadBytes(path);
            }

            [RequiresUnreferencedCode("loads game code")]
            public Assembly LoadBytes(string path)
            {
                lock (_written) _written[path] = File.GetLastWriteTimeUtc(path);
                using var asm = new MemoryStream(File.ReadAllBytes(path));
                string pdb = Path.ChangeExtension(path, ".pdb");
                using MemoryStream? sym = File.Exists(pdb) ? new MemoryStream(File.ReadAllBytes(pdb)) : null;
                Assembly code = LoadFromStream(asm, sym);
                GameAsserts.ListenFor(code);
                return code;
            }
        }

        private sealed class Loaded
        {
            public required Unit Unit;
            /// <summary>held until Unload: the engine calls the game through pointers no collector sees, so nothing else may decide its end</summary>
            public AssemblyLoadContext? Context;
            public required WeakReference Collected;  // the same context, which tells Unload whether it went
            public required List<string> Dependencies;  // the context's list: it does not keep the context alive
            public Func<nint, nint, uint, int>? Enter;  // the generated entry, called again when a reload is refused
            public PlayJitProfile? Profile;
            public bool Left;
        }

        private sealed class SchemaLoaded
        {
            public MethodInfo? Editor;
            public AssemblyLoadContext? Context;
            public required WeakReference Collected;
        }

        private static readonly Dictionary<int, Loaded> Units = new();
        private static readonly Dictionary<int, SchemaLoaded> Schemas = new();
        private static volatile (AssemblyLoadContext Context, Unit Unit)[] _activeContexts = Array.Empty<(AssemblyLoadContext, Unit)>();
        private static int _nextSchema;

        // a game's code may run from its module initialisers on: from there to its leave its delegates are found here
        private static void Activate(AssemblyLoadContext context, Unit unit)
        {
            var next = _activeContexts;
            int at = 0;
            while (at < next.Length && next[at].Context != context) ++at;
            next = next.AsSpan().ToArray();  // readers on other threads keep the array they hold
            if (at == next.Length) Array.Resize(ref next, at + 1);
            next[at] = (context, unit);
            _activeContexts = next;
        }

        private static void Deactivate(AssemblyLoadContext context)
        {
            var entries = _activeContexts;
            int at = 0;
            while (at < entries.Length && entries[at].Context != context) ++at;
            if (at == entries.Length) return;
            var next = new (AssemblyLoadContext Context, Unit Unit)[entries.Length - 1];
            for (int i = 0; i < next.Length; ++i) next[i] = entries[i < at ? i : i + 1];
            _activeContexts = next;
        }

        // the unit whose context the delegate's code is of; under NativeAOT ILC folds this to the static game
        internal static Unit? OwnerOf(Delegate handler)
        {
            if (!RuntimeFeature.IsDynamicCodeSupported) return GameRunner.StaticEntered;
            return OwnerOfHosted(handler);
        }

        private static Unit? OwnerOfHosted(Delegate handler)
        {
            var entries = _activeContexts;
            if (entries.Length == 1) return entries[0].Unit;
            for (int i = 0; i < entries.Length; ++i)
                if (GameHandlers.Owns(entries[i].Context, handler)) return entries[i].Unit;
            return entries.Length == 0 ? Unit.Creating : null;  // no game came through the host: the code that runs is the only one
        }

        // the one game entered, null with none or several (a statically linked game when it runs)
        internal static Unit? Sole
        {
            get
            {
                Unit? one = null;
                foreach (var loaded in Units.Values)
                {
                    if (loaded.Left) continue;
                    if (one != null) return null;
                    one = loaded.Unit;
                }
                return one ?? GameRunner.StaticEntered;
            }
        }
        private static int _next;

        [UnmanagedCallersOnly]
        public static int Attach(JageApi* api)
        {
            if (!Engine.Attach(api, tell: false)) return 0;
            NativeImports.Install();
            Gc.Attach();
            return 1;
        }

        /// <summary>Writes the reason of a refused Attach as UTF-8 and returns its length; 0 when the engine's table is another.</summary>
        [UnmanagedCallersOnly]
        public static int Refusal(byte* text, int capacity)
        {
            byte[] why = Encoding.UTF8.GetBytes(Engine.Refusal ?? "");
            int length = Math.Min(why.Length, capacity);
            why.AsSpan(0, length).CopyTo(new Span<byte>(text, capacity));
            return length;
        }

        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int Load(byte* path, int length, JageSim* sim, uint flags)
        {
            try
            {
                const uint prepareJit = 1u << 31;
                return LoadCore(Encoding.UTF8.GetString(path, length), sim, flags & ~prepareJit, (flags & prepareJit) != 0);
            }
            catch (Exception e)
            {
                Log.Error("managed", $"loading a game assembly failed: {e}");
                return 0;
            }
        }

        /// <summary>Runs Jage.Generated.StartGateEntry.BeforeWindow before any window opens, keeping the prepared game so Load goes on with its static state; 2 when the assembly has no gate, 1 when it ran, 0 on failure.</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int RunStartGate(byte* path, int length)
        {
            try { return RunStartGateCore(Encoding.UTF8.GetString(path, length)); }
            catch (Exception e)
            {
                Log.Error("managed", $"running start gate failed: {e}");
                return 0;
            }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        [RequiresUnreferencedCode("loads game code")]
        private static int RunStartGateCore(string path)
        {
            string full = Path.GetFullPath(path);
            PreparedGame made = TakePrepared(full) ?? ReadGame(full);
            if (made.Game.GetType("Jage.Generated.StartGateEntry")?.GetMethod("BeforeWindow", BindingFlags.Public | BindingFlags.Static) is not { } gate)
            {
                KeepPrepared(full, made);
                return 2;
            }
            Unit? before = GameRunner.Current;
            try
            {
                EnterModules(made);
                GameRunner.Current = made.Unit;
                using var runs = new RunsAs(made.Unit);
                bool ok = gate.CreateDelegate<Func<nint, int>>()((nint)Engine.Api) != 0;
                KeepPrepared(full, made);
                return ok ? 1 : 0;
            }
            catch (Exception e)
            {
                Log.Error("managed", $"start gate of {made.Context.Name} threw: {e}");
                DropPrepared(made);
                return 0;
            }
            finally { GameRunner.Current = before; }
        }

        [UnmanagedCallersOnly]
        public static void DiscardStartGate(byte* path, int length)
        {
            try
            {
                PreparedGame? made;
                lock (PreparedGames) PreparedGames.Remove(Path.GetFullPath(Encoding.UTF8.GetString(path, length)), out made);
                if (made != null) DropPrepared(made);
            }
            catch (Exception e) { Log.Error("managed", $"discarding start gate failed: {e}"); }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        [RequiresUnreferencedCode("loads game code")]
        private static int LoadCore(string path, JageSim* sim, uint flags, bool prepareJit)
        {
            PreparedGame made = TakePrepared(Path.GetFullPath(path)) ?? ReadGame(Path.GetFullPath(path));
            GameContext context = made.Context;
            Unit unit = made.Unit;
            Assembly asm = made.Game;
            Type? entry = asm.GetType("Jage.Generated.GameEntry");
            if (entry == null)
            {
                Log.Error("managed", $"{path} names no game to start: add [assembly: Jage.Game(typeof(MyGame))] to its code, with the name of its class that implements IGame (manual 22)");
                Log.Info("managed", $"{context.Name}: its context unloads, the assembly has no game entry");
                DropPrepared(made);
                return 0;
            }
            int handle = ++_next;
            var loaded = new Loaded { Unit = unit, Context = context, Collected = new WeakReference(context), Dependencies = context.Dependencies, Left = true };
            Units[handle] = loaded;
            Activate(context, unit);
            GameRunner.Current = unit;
            long began = Stopwatch.GetTimestamp(), methods = JitInfo.GetCompiledMethodCount(currentThread: true);
            TimeSpan compiled = JitInfo.GetCompilationTime(currentThread: true);
            int ok;
            try
            {
                using var runs = new RunsAs(unit);
                EnterModules(made);
                // a delegate of a method enters the game's module, so it is made once the modules it references entered
                loaded.Enter = entry.GetMethod("Enter", BindingFlags.Public | BindingFlags.Static)!.CreateDelegate<Func<nint, nint, uint, int>>();
                ok = loaded.Enter((nint)Engine.Api, (nint)sim, flags);
            }
            catch (Exception e)
            {
                Log.Error("managed", $"entering {context.Name} threw: {e}");
                ok = 0;
            }
            finally { GameRunner.Current = null; }
            if (Stopwatch.GetElapsedTime(began) is var took && took.TotalSeconds >= 0.05)
            {
                compiled = JitInfo.GetCompilationTime(currentThread: true) - compiled;
                methods = JitInfo.GetCompiledMethodCount(currentThread: true) - methods;
                Log.Info("managed", string.Create(CultureInfo.InvariantCulture, $"{context.Name}: its setup took {took.TotalSeconds:F3} s, {compiled.TotalSeconds:F3} s of it the compile of {methods} methods"));
            }
            if (ok == 0)
            {
                unit.Release();
                GameRunner.DropGameHandlers(context);
                Deactivate(context);
                Jage.Input.InputGlyphSets.RaiseAfterLeave();
                Log.Info("managed", $"{context.Name}: the game's entry refused the engine; its context awaits host unload");
                return -handle;
            }
            loaded.Left = false;
            if (prepareJit) loaded.Profile = PlayJitProfile.Begin(context, path);
            return handle;
        }

        // a game read into its context: its own assemblies, each after those it references, and the unit its module initialisers belong to
        private sealed class PreparedGame
        {
            public required GameContext Context;
            public required Unit Unit;
            public required List<Assembly> Own;
            public bool Entered;
            public Assembly Game => Own[^1];
        }

        private enum PrepareStep { Read, EnterModules, Compile, Forget, Types, CompileBeside }

        private static readonly Dictionary<string, PreparedGame> PreparedGames = new(StringComparer.Ordinal);
        private static readonly List<PreparedGame> StaleGames = new();  // replaced ones: the thread that plays lets go of them

        [MethodImpl(MethodImplOptions.NoInlining)]
        [RequiresUnreferencedCode("loads game code")]
        private static PreparedGame ReadGame(string full)
        {
            string name = Path.GetFileNameWithoutExtension(full), dir = Path.GetDirectoryName(full) ?? ".";
            var context = new GameContext(name, dir);
            var seen = new HashSet<string>(StringComparer.Ordinal) { "Jage.Runtime", name };
            var own = new List<Assembly>();
            void Add(Assembly assembly)
            {
                foreach (AssemblyName r in assembly.GetReferencedAssemblies())
                {
                    if (r.Name == null || !seen.Add(r.Name) || !File.Exists(Path.Combine(dir, r.Name + ".dll"))) continue;
                    // one that does not load says so where the game needs it
                    try { Add(context.LoadFromAssemblyName(r)); }
                    catch (Exception e) when (e is IOException or BadImageFormatException) { }
                }
                own.Add(assembly);
            }
            Add(context.LoadBytes(full));
            return new PreparedGame { Context = context, Unit = new Unit(name), Own = own };
        }

        // The module initialisers of the game's assemblies, references first: the order an ahead-of-time build runs them in, on the thread that plays.
        private static void EnterModules(PreparedGame game)
        {
            if (game.Entered) return;
            game.Entered = true;
            Unit? before = GameRunner.Current;
            GameRunner.Current = game.Unit;
            Activate(game.Context, game.Unit);
            try
            {
                using var runs = new RunsAs(game.Unit);
                foreach (Assembly a in game.Own)
                {
                    try { RuntimeHelpers.RunModuleConstructor(a.ManifestModule.ModuleHandle); }
                    catch (Exception e) when (a != game.Game)
                    {
                        // the runtime throws it again at each use of that assembly; a game that never uses it plays
                        Log.Error("managed", $"{game.Context.Name}: the module initialiser of {a.GetName().Name} threw: {e.InnerException ?? e}");
                    }
                }
            }
            finally { GameRunner.Current = before; }
        }

        private static void DropPrepared(PreparedGame game)
        {
            if (game.Entered)
            {
                game.Unit.Release();
                GameRunner.DropGameHandlers(game.Context);
                Deactivate(game.Context);
                Jage.Input.InputGlyphSets.RaiseAfterLeave();
            }
            LetGo(game.Context);
        }

        // for the next Load of the same file
        private static void KeepPrepared(string full, PreparedGame game)
        {
            lock (PreparedGames)
            {
                if (PreparedGames.Remove(full, out PreparedGame? old)) StaleGames.Add(old);
                PreparedGames[full] = game;
            }
        }

        // the prepared game of this file, unless it or one of its references was written since
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static PreparedGame? TakePrepared(string full)
        {
            PreparedGame? made;
            lock (PreparedGames) PreparedGames.Remove(full, out made);
            if (made == null || made.Context.Unchanged()) return made;
            DropPrepared(made);
            return null;
        }

        /// <summary>What Load does besides the game's own entry, in steps, for the next Load of the same file: Read and Compile on any thread, EnterModules
        /// and Forget (what no Load took, a compile that runs) on the one that plays. CompileBeside, on any thread, returns at once and goes on beside the
        /// Load; a game with module initialisers has it after EnterModules alone. 1 when done, 0 when Load is left to say why not.</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int PrepareGame(byte* path, int length, int step)
        {
            try { return RunPrepareStep(length == 0 ? "" : Path.GetFullPath(Encoding.UTF8.GetString(path, length)), (PrepareStep)step) ? 1 : 0; }
            catch (Exception) { return 0; }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        [RequiresUnreferencedCode("loads game code")]
        private static bool RunPrepareStep(string full, PrepareStep step)
        {
            PreparedGame? made;
            if (step == PrepareStep.Forget)
            {
                GameCompiler.Stop();
                GameCompiler.End();
                List<PreparedGame> left;
                lock (PreparedGames)
                {
                    left = new List<PreparedGame>(PreparedGames.Values);
                    left.AddRange(StaleGames);
                    PreparedGames.Clear();
                    StaleGames.Clear();
                    foreach (ReadTypes t in PreparedTypes.Values) LetGo(t.Context);
                    PreparedTypes.Clear();
                }
                foreach (PreparedGame p in left) DropPrepared(p);
                return true;
            }
            if (step == PrepareStep.Types)
            {
                if (!File.Exists(full)) return false;
                ReadTypes types = ReadTypeAssemblies(full);
                lock (PreparedGames)
                {
                    if (PreparedTypes.Remove(full, out ReadTypes? old)) LetGo(old.Context);
                    PreparedTypes[full] = types;
                }
                return true;
            }
            lock (PreparedGames) PreparedGames.TryGetValue(full, out made);
            if (step == PrepareStep.Read)
            {
                if (!File.Exists(full)) return false;
                if (made != null && made.Context.Unchanged()) return true;
                KeepPrepared(full, ReadGame(full));
                return true;
            }
            if (made == null) return false;
            if (step == PrepareStep.Compile)
            {
                if (made.Entered) GameCompiler.Compile(made.Own);
                return made.Entered;
            }
            if (step == PrepareStep.CompileBeside)
            {
                if (!made.Entered && made.Own.Exists(GameCompiler.HasInitialiser)) return false;
                GameCompiler.Start(made.Own);
                return true;
            }
            try { EnterModules(made); }
            catch (Exception)
            {
                // the next Load reads it anew and says what it threw
                lock (PreparedGames) PreparedGames.Remove(full);
                DropPrepared(made);
                return false;
            }
            return true;
        }

        /// <summary>The paths of the assemblies the context loaded besides the game, one per line in UTF-8; the byte count, -1 for an unknown handle.</summary>
        [UnmanagedCallersOnly]
        public static int Dependencies(int handle, byte* output, int capacity)
        {
            if (!Units.TryGetValue(handle, out var loaded)) return -1;
            string text;
            lock (loaded.Dependencies) text = string.Join("\n", loaded.Dependencies);
            byte[] bytes = Encoding.UTF8.GetBytes(text);
            if (output != null && capacity > 0) new ReadOnlySpan<byte>(bytes, 0, Math.Min(bytes.Length, capacity)).CopyTo(new Span<byte>(output, capacity));
            return bytes.Length;
        }

        /// <summary>A reload's first half: the unit's systems and game state go, its context stays loaded until the new code entered.</summary>
        [UnmanagedCallersOnly]
        public static int Leave(int handle)
        {
            if (!Units.TryGetValue(handle, out var loaded)) return -1;
            Fault.Guard(loaded, static l => l.Unit.Release());
            if (loaded.Context != null)
            {
                GameRunner.DropGameHandlers(loaded.Context);
                Deactivate(loaded.Context);
            }
            loaded.Left = true;
            Fault.Guard(loaded, static _ => Jage.Input.InputGlyphSets.RaiseAfterLeave());
            int entered = 0;
            foreach (var other in Units.Values) if (!other.Left) ++entered;
            // the last game left: what its code made outside its load goes, as at an unload
            if (entered == 0) Fault.Guard(false, GameRunner.Exit);
            return 1;
        }

        /// <summary>A refused reload: the kept context's generated entry runs again; 1 when it entered, 0 when it refused.</summary>
        [UnmanagedCallersOnly]
        public static int Reenter(int handle, JageSim* sim, uint flags)
        {
            if (!Units.TryGetValue(handle, out var loaded) || loaded.Context == null || loaded.Enter == null) return -1;
            var unit = new Unit(loaded.Context.Name ?? "game");
            Activate(loaded.Context, unit);
            GameRunner.Current = unit;
            int ok;
            try
            {
                using var runs = new RunsAs(unit);
                ok = loaded.Enter((nint)Engine.Api, (nint)sim, flags);
            }
            catch (Exception e)
            {
                Log.Error("managed", $"entering {loaded.Context.Name} again failed: {e}");
                ok = 0;
            }
            finally { GameRunner.Current = null; }
            if (ok == 0)
            {
                // what the refused entry made goes now: its handle's unload no longer releases a unit that left
                unit.Release();
                GameRunner.DropGameHandlers(loaded.Context);
                Deactivate(loaded.Context);
                Jage.Input.InputGlyphSets.RaiseAfterLeave();
                return 0;
            }
            loaded.Unit = unit;
            loaded.Left = false;
            return 1;
        }

        private const int UnloadWaitMs = 2000;  // manual 22, "Reload and unload"

        /// <summary>1 when the context was collected, 0 when something still holds it, -1 for an unknown handle</summary>
        [UnmanagedCallersOnly]
        public static int Unload(int handle)
        {
            if (!BeginUnload(handle, false)) return -1;
            CollectUnloaded(handle, false);
            return EndUnload(handle, false);
        }

        private enum UnloadStep { Begin = 0, Collect = 1, End = 2, Keep = 3, LetGo = 4 }
        private sealed class Leaving { public required WeakReference Collected; public AssemblyLoadContext? Kept; public bool WasKept; }
        private static readonly Dictionary<(bool Schemas, int Handle), Leaving> Unloading = new();

        private static readonly List<AssemblyLoadContext> KeptUnused = new();
        // code no handle names, kept too while a debugger is attached: it goes with the next one that leaves without (manual 22, "Debug code: engine reference")
        [MethodImpl(MethodImplOptions.NoInlining)]
        internal static void LetGo(AssemblyLoadContext? context)
        {
            lock (KeptUnused)
            {
                if (context != null) KeptUnused.Add(context);
                if (Debugger.IsAttached) return;
                foreach (AssemblyLoadContext c in KeptUnused) c.Unload();
                KeptUnused.Clear();
            }
        }

        /// <summary>Unload and UnloadSchemas in parts, so that no window waits for a collection: Begin and End on the thread that plays, Collect between
        /// them on any other. 1 when done, Collect and End 0 while something still holds the context, 2 while a scene tool's run does, -1 for an unknown handle.
        /// Keep is a Begin that leaves the code loaded; LetGo, on the thread that plays, comes before its Collect.</summary>
        [UnmanagedCallersOnly]
        public static int UnloadInSteps(int handle, int schemas, int step) => (UnloadStep)step switch
        {
            UnloadStep.Begin => BeginUnload(handle, schemas != 0) ? 1 : -1,
            UnloadStep.Keep => BeginUnload(handle, schemas != 0, true) ? 1 : -1,
            UnloadStep.LetGo => LetKeptGo(handle, schemas != 0) ? 1 : -1,
            UnloadStep.Collect => CollectUnloaded(handle, schemas != 0),
            _ => EndUnload(handle, schemas != 0),
        };

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static bool BeginUnload(int handle, bool schemas, bool keep = false)
        {
            Leaving leaving;
            if (schemas)
            {
                if (!Schemas.Remove(handle, out var loaded)) return false;
                leaving = new Leaving { Collected = loaded.Collected, Kept = ReleaseSchema(loaded, keep), WasKept = keep };
            }
            else
            {
                if (!Units.Remove(handle, out var loaded)) return false;
                GameCompiler.End();
                leaving = new Leaving { Collected = loaded.Collected, Kept = Release(loaded, keep), WasKept = keep };
                // the last game gone: what its code made outside its load (networked worlds among them) goes too
                if (Units.Count == 0) Fault.Guard(false, GameRunner.Exit);
            }
            lock (Unloading) Unloading[(schemas, handle)] = leaving;
            return true;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static bool LetKeptGo(int handle, bool schemas)
        {
            Leaving? leaving;
            lock (Unloading) if (!Unloading.TryGetValue((schemas, handle), out leaving)) return false;
            if (leaving.Kept is not AssemblyLoadContext kept) return false;
            leaving.Kept = null;
            if (schemas) kept.Unload();
            else UnloadContext(kept);
            return true;
        }

        private static void UnloadContext(AssemblyLoadContext context)
        {
            Log.Info("managed", $"{context.Name}: its context unloads, the host unloads the game");
            context.Unload();
        }

        private static int CollectUnloaded(int handle, bool schemas)
        {
            LetGo(null);
            Leaving? leaving;
            lock (Unloading) if (!Unloading.TryGetValue((schemas, handle), out leaving)) return -1;
            WeakReference context = leaving.Collected;
            if (schemas)
            {
                for (long until = Environment.TickCount64 + UnloadWaitMs; SceneToolHost.Runs(handle) && Environment.TickCount64 < until;) System.Threading.Thread.Sleep(5);
                if (SceneToolHost.Runs(handle)) return 2;  // no wait ends a run that never returns
            }
            for (int i = 0; i < 16 && context.IsAlive; ++i)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            // game code still queued or running on the thread pool holds the context: it gets UnloadWaitMs to end
            for (long until = Environment.TickCount64 + UnloadWaitMs; context.IsAlive && Environment.TickCount64 < until;)
            {
                System.Threading.Thread.Sleep(5);
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            return context.IsAlive ? 0 : 1;
        }

        private static int EndUnload(int handle, bool schemas)
        {
            Leaving? leaving;
            lock (Unloading) if (!Unloading.Remove((schemas, handle), out leaving)) return -1;
            WeakReference context = leaving.Collected;
            // a context still alive may finalize later and a scene tool from before the play may still compute: their slots stay, and Edit Mode's code
            // loaded while a kept game was still here holds some of its own
            if (!schemas && Units.Count == 0 && !leaving.WasKept)
            {
                if (context.IsAlive || SceneToolHost.AnyRuns) Jage.Collections.TempArena.ReleaseBlocks();
                else Fault.Guard(handle, static _ => GameRunner.ReleaseEngineMemory());
            }
            return !context.IsAlive ? 1 : schemas && SceneToolHost.Runs(handle) ? 2 : 0;
        }

        /// <summary>1 while the context of a loaded game is alive, 0 when it is gone, -1 for an unknown handle</summary>
        [UnmanagedCallersOnly]
        public static int Alive(int handle) => Units.TryGetValue(handle, out var loaded) ? (loaded.Collected.IsAlive ? 1 : 0) : -1;

        [MethodImpl(MethodImplOptions.NoInlining)]
        [UnconditionalSuppressMessage("Trimming", "IL2026", Justification = "Only CoreCLR can load game assemblies.")]
        [UnconditionalSuppressMessage("AOT", "IL3050", Justification = "Only CoreCLR loads game assemblies and learns a play JIT profile.")]
        private static AssemblyLoadContext? Release(Loaded loaded, bool keep)
        {
            Fault.Guard(loaded, static l => l.Profile?.Finish());
            loaded.Profile = null;
            // a unit that left (a reload's old code, a refused entry) released at its leave; again would take the new code's UI and maps
            if (!loaded.Left) Fault.Guard(loaded, static l => l.Unit.Release());
            if (loaded.Context != null)
            {
                GameRunner.DropGameHandlers(loaded.Context);
                Deactivate(loaded.Context);
            }
            Fault.Guard(loaded, static _ => Jage.Input.InputGlyphSets.RaiseAfterLeave());
            var context = loaded.Context;
            loaded.Context = null;
            loaded.Enter = null;  // the delegate holds the context's code
            if (keep || context == null) return context;
            UnloadContext(context);
            return null;
        }

        /// <summary>Loads an assembly and its Jage.Runtime-referencing siblings into a collectible context and runs their generated Types.Register() without entering IGame. Returns >0 handle to keep resident, 0 when nothing needed the context, -handle on failure after loading, or int.MinValue on early failure.</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int RegisterSchemas(byte* path, int length, byte* text, int capacity, int* written)
        {
            string reason = "";
            int result = int.MinValue;
            try { result = RegisterSchemasCore(Encoding.UTF8.GetString(path, length), out reason); }
            catch (Exception e) { reason = SchemaReason(e); }
            *written = EditModeHost.Write(reason, text, capacity);
            return result;
        }

        /// <summary>The slow half of RegisterSchemas on any thread: the assemblies read and loaded, their registration compiled. RegisterSchemas takes
        /// it while the file is the same. 1, or 0 with the reason; an empty path lets go of what nobody took.</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int PrepareSchemas(byte* path, int length, byte* text, int capacity, int* written)
        {
            string reason = "";
            try
            {
                if (length == 0) ForgetPrepared();
                else
                {
                    string full = Path.GetFullPath(Encoding.UTF8.GetString(path, length));
                    PreparedSchemas made = Prepare(full);
                    PreparedSchemas? old;
                    lock (Prepared) { Prepared.Remove(full, out old); Prepared[full] = made; }
                    LetGo(old?.Context);
                }
            }
            catch (Exception e) { reason = SchemaReason(e); }
            *written = EditModeHost.Write(reason, text, capacity);
            return reason.Length == 0 ? 1 : 0;
        }

        private sealed class PreparedSchemas
        {
            public required GameContext Context;
            public readonly List<MethodInfo> Register = new();
            public MethodInfo? Editor;
        }

        private static readonly Dictionary<string, PreparedSchemas> Prepared = new(StringComparer.Ordinal);

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void ForgetPrepared()
        {
            lock (Prepared)
            {
                foreach (PreparedSchemas p in Prepared.Values) LetGo(p.Context);
                Prepared.Clear();
            }
        }

        private static string SchemaReason(Exception e)
        {
            while (e is TargetInvocationException or TypeInitializationException && e.InnerException != null) e = e.InnerException;
            return e.Message;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        [RequiresUnreferencedCode("loads game code")]
        private static PreparedSchemas Prepare(string full)
        {
            if (!File.Exists(full)) throw new FileNotFoundException("no game assembly at " + full);
            RuntimeHelpers.PrepareMethod(((Func<bool>)Jage.Generated.Types.Register).Method.MethodHandle);
            ReadTypes types = TakeTypes(full) ?? ReadTypeAssemblies(full);
            var made = new PreparedSchemas { Context = types.Context };
            try
            {
                made.Editor = types.Assemblies[0].GetType("Jage.Generated.EditorEntries")?.GetMethod("Register", BindingFlags.Public | BindingFlags.Static);
                foreach (Assembly asm in types.Assemblies)
                {
                    MethodInfo? register = asm.GetType("Jage.Generated.Types")?.GetMethod("Register", BindingFlags.Public | BindingFlags.Static);
                    if (register == null) continue;
                    RuntimeHelpers.PrepareMethod(register.MethodHandle);
                    made.Register.Add(register);
                }
            }
            catch
            {
                LetGo(types.Context);
                throw;
            }
            return made;
        }

        // a project's assemblies in a context of their own, read for their types; nothing of them has run
        private sealed class ReadTypes
        {
            public required GameContext Context;
            public required List<Assembly> Assemblies;
        }

        private static readonly Dictionary<string, ReadTypes> PreparedTypes = new(StringComparer.Ordinal);  // under PreparedGames' lock

        // what PrepareStep.Types read of this file, unless it or one of its references was written since
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static ReadTypes? TakeTypes(string full)
        {
            ReadTypes? made;
            lock (PreparedGames) PreparedTypes.Remove(full, out made);
            if (made == null || made.Context.Unchanged()) return made;
            LetGo(made.Context);
            return null;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        [RequiresUnreferencedCode("loads game code")]
        private static int RegisterSchemasCore(string path, out string reason)
        {
            reason = "";
            string full = Path.GetFullPath(path);
            PreparedSchemas? made;
            lock (Prepared) Prepared.Remove(full, out made);
            if (made != null && !made.Context.Unchanged())
            {
                LetGo(made.Context);
                made = null;
            }
            made ??= Prepare(full);
            if (!Jage.Generated.Types.Register())
            {
                LetGo(made.Context);
                reason = "the engine refused Jage.Runtime's own types";
                return int.MinValue;
            }
            if (made.Register.Count == 0 && made.Editor == null)
            {
                LetGo(made.Context);
                return 0;
            }
            foreach (MethodInfo register in made.Register)
            {
                string name = register.DeclaringType?.Assembly.GetName().Name ?? "";
                try { if (!register.CreateDelegate<Func<bool>>()()) reason = "the engine refused the types of " + name; }
                catch (Exception e) { reason = "registering the types of " + name + " threw: " + SchemaReason(e); }
                if (reason.Length != 0) break;
            }
            int handle = ++_nextSchema;
            Schemas[handle] = new SchemaLoaded { Editor = made.Editor, Context = made.Context, Collected = new WeakReference(made.Context) };
            return reason.Length != 0 ? -handle : handle;
        }

        // the project's assembly and those beside it that are built on this surface
        [MethodImpl(MethodImplOptions.NoInlining)]
        [RequiresUnreferencedCode("loads game code")]
        private static ReadTypes ReadTypeAssemblies(string full)
        {
            string dir = Path.GetDirectoryName(full) ?? ".";
            var context = new GameContext(Path.GetFileNameWithoutExtension(full) + ".schemas", dir);
            Assembly primary = context.LoadBytes(full);
            var candidates = new List<Assembly> { primary };
            string own = primary.GetName().Name ?? "";
            string[] files = Directory.GetFiles(dir, "*.dll");
            Array.Sort(files, StringComparer.Ordinal);
            foreach (string dll in files)
            {
                string name = Path.GetFileNameWithoutExtension(dll);
                if (name == own || name is "Jage.Runtime" or "Jage.Testing" or "Jage.Editor" || name.StartsWith("System.", StringComparison.Ordinal) || name.StartsWith("Microsoft.", StringComparison.Ordinal)) continue;
                Assembly candidate;
                try { candidate = context.LoadFromAssemblyName(new AssemblyName(name)); }
                catch (Exception e) when (e is IOException or BadImageFormatException or FileLoadException) { continue; }
                foreach (AssemblyName reference in candidate.GetReferencedAssemblies())
                {
                    if (reference.Name != "Jage.Runtime") continue;
                    candidates.Add(candidate);
                    break;
                }
            }
            return new ReadTypes { Context = context, Assemblies = candidates };
        }

        internal static void RegisterEditor(int handle, object entries)
            => Schemas[handle].Editor?.CreateDelegate<Action<object>>()(entries);

        // the assemblies of a schema context, the project's own first
        internal static IEnumerable<Assembly> SchemaAssemblies(int handle)
            => Schemas.TryGetValue(handle, out var loaded) && loaded.Context != null ? loaded.Context.Assemblies : Array.Empty<Assembly>();

        /// <summary>Unloads a schema-only collectible context: 1 when collected, 0 when still held, 2 when a scene tool's run holds it until it ends, -1 for an unknown handle.</summary>
        [UnmanagedCallersOnly]
        public static int UnloadSchemas(int handle)
        {
            if (!BeginUnload(handle, true)) return -1;
            if (!SceneToolHost.Runs(handle)) CollectUnloaded(handle, true);  // the editor waited for the run already
            return EndUnload(handle, true);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static AssemblyLoadContext? ReleaseSchema(SchemaLoaded loaded, bool keep)
        {
            loaded.Editor = null;
            var context = loaded.Context;
            loaded.Context = null;
            if (keep) return context;
            context?.Unload();
            return null;
        }
    }
}
