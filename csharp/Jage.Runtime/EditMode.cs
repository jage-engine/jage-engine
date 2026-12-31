// source: own, manual 14 "C# components in Edit Mode"
using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

namespace Jage
{
    /// <summary>Names the class that says which of the game's systems run in the Scene view while editing (manual 14, "Systems in Edit Mode").</summary>
    [AttributeUsage(AttributeTargets.Assembly)]
    public sealed class EditModeSetupAttribute : Attribute
    {
        public EditModeSetupAttribute([DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)] Type setup) { SetupType = setup; }
        [DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)]
        public Type SetupType { get; }
    }

    /// <summary>Makes the systems the Scene view runs on the edited world; a new instance and a new set for every world and after every script build.</summary>
    public interface IEditModeSetup
    {
        void Setup(EditModeSystems systems);
    }

    /// <summary>The systems of Edit Mode: groups Presentation and LateSimulation, once per drawn frame of the Scene view, in group and order.</summary>
    public sealed class EditModeSystems
    {
        internal readonly List<EditModeBox> Boxes = new();
        internal World World;
        internal EditModeSystems(World world) { World = world; }
        private int _settleFrames = 2;
        /// <summary>How many frames the still view draws on after an edit or a chunk change, for a system that looks at the world again only every so many frames: 0 to 600, 2 by default.</summary>
        public int SettleFrames
        {
            get => _settleFrames;
            set => _settleFrames = value is >= 0 and <= 600 ? value : throw new ArgumentOutOfRangeException(nameof(value), value, "SettleFrames is 0 to 600");
        }

        public void Add(ISystem system) => Add(new EditModeBox { Main = system }, system.Declare);
        /// <summary>A chunk system runs its chunks one after the other on the editor's main thread.</summary>
        public void Add(IChunkSystem system) => Add(new EditModeBox { Chunk = system }, system.Declare);

        private void Add(EditModeBox box, Action<SystemBuilder> declare)
        {
            declare(box.Builder);
            var group = box.Builder.SystemGroupValue;
            if (group != SystemGroup.Presentation && group != SystemGroup.LateSimulation)
                throw new InvalidOperationException($"{box.Builder.SystemName} is in the group {group}: Edit Mode runs Presentation and LateSimulation");
            Boxes.Add(box);
        }
    }

    internal sealed class EditModeBox
    {
        internal ISystem? Main;
        internal IChunkSystem? Chunk;
        internal readonly SystemBuilder Builder = new();
        internal Query Query;
        internal bool Created, Started, Queried;
        internal string TypeName => (Main as object ?? Chunk)!.GetType().Name;
    }

    internal static class EditModeFrame
    {
        internal static bool Running;
        internal static ViewPose View;
        internal static ulong CollidersRevision;
    }
}

namespace Jage.Hosting
{
    /// <summary>What the editor calls to run a game's Edit Mode systems; every call runs over the engine table that refuses writes.</summary>
    public static unsafe class EditModeHost
    {
        private sealed class Open
        {
            internal required EditModeSystems Systems;
        }

        private static readonly Dictionary<int, Open> Opened = new();
        private static int _next;

        /// <summary>Any thread: 0 when the assembly names no setup, 1 when its reachable code may run, -1 with the reason in the text.</summary>
        [UnmanagedCallersOnly]
        public static int Check(byte* path, int length, byte* text, int capacity, int* written)
        {
            try
            {
                string? reason = EditModeCheck.Run(Encoding.UTF8.GetString(path, length), out bool marked);
                if (!marked) return 0;
                if (reason == null) return 1;
                *written = Write(reason, text, capacity);
                return -1;
            }
            catch (Exception e)
            {
                *written = Write("its code cannot be checked: " + e.Message, text, capacity);
                return -1;
            }
        }

        /// <summary>Runs the setup of a schema context's assembly for a world: a handle, 0 without a setup, -1 with the reason; the text lists the systems.</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int Setup(int schemas, JageApi* table, JageWorld* world, byte* text, int capacity, int* written)
        {
            using var guard = new Table(table);
            try
            {
                EditModeSetupAttribute? attribute = null;
                foreach (Assembly assembly in Host.SchemaAssemblies(schemas))
                    if ((attribute = assembly.GetCustomAttribute<EditModeSetupAttribute>()) != null) break;
                if (attribute == null) return 0;
                if (Activator.CreateInstance(attribute.SetupType) is not IEditModeSetup setup)
                    throw new InvalidOperationException($"{attribute.SetupType.FullName} does not implement IEditModeSetup");
                var systems = new EditModeSystems(new World(world));
                setup.Setup(systems);
                var list = new StringBuilder().Append(systems.SettleFrames).Append('\n');
                foreach (var box in systems.Boxes)
                {
                    var b = box.Builder;
                    list.Append(b.SystemName.Replace('\t', ' ').Replace('\n', ' ')).Append('\t').Append((uint)b.SystemGroupValue).Append('\t').Append(b.OrderValue).Append('\t').Append(string.Join(',', b.Writes)).Append('\n');
                }
                *written = Write(list.ToString(), text, capacity);
                Opened[++_next] = new Open { Systems = systems };
                return _next;
            }
            catch (Exception e)
            {
                *written = Write(Reason(e), text, capacity);
                return -1;
            }
        }

        /// <summary>One system's update in a frame of the view, or its OnCreate when counts[2] is not 0; -1 with the reason when it threw.</summary>
        [UnmanagedCallersOnly]
        public static int Update(int handle, int index, JageApi* table, JageWorld* world, double* frame, ulong* counts, byte* text, int capacity, int* written)
        {
            if (!Opened.TryGetValue(handle, out var open) || (uint)index >= (uint)open.Systems.Boxes.Count) return 0;
            var box = open.Systems.Boxes[index];
            using var guard = new Table(table);
            EditModeFrame.View = new ViewPose(new Vec3((float)frame[0], (float)frame[1], (float)frame[2]), new Quat((float)frame[3], (float)frame[4], (float)frame[5], (float)frame[6]), (float)frame[7]);
            EditModeFrame.CollidersRevision = counts[1];
            try
            {
                if (counts[2] != 0)
                {
                    box.Created = true;
                    box.Main?.OnCreate(new World(world));
                    return 1;
                }
                var tick = new JageTick { dt = frame[9], dt_ns = (long)(frame[9] * 1e9), step = counts[0], elapsed = frame[8], utc_ns = (long)(frame[8] * 1e9) };
                var ctx = new SystemContext(new World(world), &tick);
                if (box.Main != null)
                {
                    if (!box.Started) { box.Started = true; box.Main.OnStart(ctx.World); }
                    box.Main.OnUpdate(ref ctx);
                }
                else
                {
                    if (!box.Queried) { box.Query = QueryOf(world, box.Builder); box.Queried = true; }
                    foreach (var chunk in box.Query.Chunks) box.Chunk!.Execute(ref ctx, chunk);
                }
                return 1;
            }
            catch (Exception e)
            {
                *written = Write(Reason(e), text, capacity);
                return -1;
            }
        }

        /// <summary>One system's OnDestroy, or every one's when the index is negative, which also forgets the handle.</summary>
        [UnmanagedCallersOnly]
        public static int Stop(int handle, int index, JageApi* table, byte* text, int capacity, int* written)
        {
            if (!Opened.TryGetValue(handle, out var open)) return 0;
            using var guard = new Table(table);
            string? reason = null;
            for (int i = 0; i < open.Systems.Boxes.Count; ++i)
                if (index < 0 || index == i) reason = Destroy(open.Systems.Boxes[i]) ?? reason;
            if (index < 0) Opened.Remove(handle);
            if (reason == null) return 1;
            *written = Write(reason, text, capacity);
            return -1;
        }

        private static string? Destroy(EditModeBox box)
        {
            string? reason = null;
            try { if (box.Created) box.Main?.OnDestroy(); }
            catch (Exception e) { reason = Reason(e); }
            if (box.Queried) box.Query.Dispose();
            box.Queried = false;
            box.Main = null;
            box.Chunk = null;
            return reason;
        }

        private static Query QueryOf(JageWorld* world, SystemBuilder b)
        {
            ulong[] all = b.All.ToArray(), none = b.None.ToArray(), present = b.Present.ToArray(), disabled = b.Disabled.ToArray();
            ulong[] types = b.SharedTypes.ToArray(), values = b.SharedValues.ToArray();
            fixed (ulong* pa = all) fixed (ulong* pn = none) fixed (ulong* pp = present) fixed (ulong* pd = disabled) fixed (ulong* pt = types) fixed (ulong* pv = values)
            {
                var q = new JageQueryDesc { all = pa, none = pn, all_count = (uint)all.Length, none_count = (uint)none.Length };
                var f = new JageQueryFilter
                {
                    disabled = pd, present = pp, shared_types = pt, shared_values = pv,
                    disabled_count = (uint)disabled.Length, present_count = (uint)present.Length, shared_count = (uint)types.Length,
                };
                var w = new World(world);
                return new Query(Engine.Api->query_create_filtered(w.Checked, &q, &f), w);
            }
        }

        // the message, and where in the game's code it came from
        [UnconditionalSuppressMessage("Trimming", "IL2026", Justification = "the editor runs untrimmed game code; a frame without its method is left out")]
        internal static string Reason(Exception e)
        {
            while (e is TargetInvocationException or TypeInitializationException && e.InnerException != null) e = e.InnerException;
            var trace = new System.Diagnostics.StackTrace(e, true);
            foreach (var frame in trace.GetFrames())
            {
                var method = frame.GetMethod();
                if (method?.DeclaringType == null || method.DeclaringType.Assembly == typeof(EditModeHost).Assembly || AssemblyLoadContext.GetLoadContext(method.DeclaringType.Assembly) == AssemblyLoadContext.Default) continue;
                string file = frame.GetFileName() is { } name ? $" ({name}:{frame.GetFileLineNumber()})" : "";
                return $"{e.GetType().Name}: {e.Message} in {method.DeclaringType.Name}.{method.Name}{file}";
            }
            return $"{e.GetType().Name}: {e.Message}";
        }

        internal static int Write(string s, byte* text, int capacity)
        {
            byte[] bytes = Encoding.UTF8.GetBytes(s);
            int n = Math.Min(bytes.Length, capacity);
            new ReadOnlySpan<byte>(bytes, 0, n).CopyTo(new Span<byte>(text, capacity));
            return n;
        }

        // the engine's functions as Edit Mode gives them, for the time of one call
        private readonly ref struct Table
        {
            private readonly JageApi* _real;
            internal Table(JageApi* table) { _real = Engine.Api; Engine.Api = table; EditModeFrame.Running = true; }
            public void Dispose() { Engine.Api = _real; EditModeFrame.Running = false; }
        }
    }
}
