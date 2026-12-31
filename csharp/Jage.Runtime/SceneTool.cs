// source: own, manual 14 "How scene tools run"
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using Jage.Components;
using Jage.Native;

namespace Jage
{
    /// <summary>Makes a class a tool of the Scene view's toolbar: strokes over the scene's surfaces that grow meshes (manual 14, "Scene tools").</summary>
    [AttributeUsage(AttributeTargets.Class, AllowMultiple = false, Inherited = false)]
    public sealed class SceneToolAttribute : Attribute
    {
        public SceneToolAttribute(string title) { Title = title; }
        /// <summary>what the toolbar and the made object are called</summary>
        public string Title { get; }
        /// <summary>raised when the same points give another result; what an older version made stays until somebody changes it</summary>
        public int Version { get; init; } = 1;
        /// <summary>how many metres past the brush the surface is given to Compute: 0 to 64</summary>
        public float Reach { get; init; } = 1;
    }

    /// <summary>A triangle of what the Scene view draws, in the made object's space, counter-clockwise from its drawn side.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public readonly struct SceneToolTriangle
    {
        public readonly Vec3 A, B, C;
        /// <summary>which object draws it: equal for its triangles, 0 for terrain</summary>
        public readonly ulong Entity;
        private readonly byte _flags;
        public bool TwoSided => (_flags & 1) != 0;
        public bool SeeThrough => (_flags & 2) != 0;
        /// <summary>false for an object physics moves</summary>
        public bool Static => (_flags & 4) != 0;
        public bool Terrain => (_flags & 8) != 0;
    }

    /// <summary>A mesh a tool makes: one distance stage of one patch, with a part for each material.</summary>
    public sealed class SceneToolMesh
    {
        internal readonly List<(string Material, int[] Indices)> Parts = new();
        internal int Patch, Level;
        internal SceneToolMesh() { }
        public Vec3[] Positions { get; set; } = Array.Empty<Vec3>();
        /// <summary>one for each position</summary>
        public Vec3[] Normals { get; set; } = Array.Empty<Vec3>();
        /// <summary>empty or one for each position, as UV2 and Colors</summary>
        public Vec2[] UV { get; set; } = Array.Empty<Vec2>();
        public Vec2[] UV2 { get; set; } = Array.Empty<Vec2>();
        public Color[] Colors { get; set; } = Array.Empty<Color>();
        /// <summary>a triangle list drawn with a material of the project, by its path below assets/</summary>
        public void Part(string material, int[] indices) => Parts.Add((material, indices));
    }

    /// <summary>One run of a tool: what the strokes and the surface are, and the meshes it makes of them.</summary>
    public sealed unsafe class SceneToolWork
    {
        internal readonly SortedDictionary<(int Patch, int Level), SceneToolMesh> Meshes = new();
        internal float[] Heights = Array.Empty<float>();
        private readonly SceneToolInput* _in;
        internal SceneToolWork(SceneToolInput* input) { _in = input; }

        /// <summary>every stroke's points in the made object's space, eraser strokes among them; the points of a stroke follow each other</summary>
        public ReadOnlySpan<SceneToolPoint> Points => new(_in->Points, _in->PointCount);
        /// <summary>the drawn triangles within the brush and the attribute's Reach and some beyond, in an order that depends on nothing but the scene</summary>
        public ReadOnlySpan<SceneToolTriangle> Surface => new(_in->Surface, _in->SurfaceCount);
        public uint Seed => _in->Seed;
        /// <summary>from the made object's space to the world</summary>
        public Mat4 ToWorld { get { Mat4 m = default; for (int i = 0; i < 16; ++i) m[i] = _in->ToWorld[i]; return m; } }
        /// <summary>where gravity pulls, in the made object's space</summary>
        public Vec3 Down => new Vec3(-_in->ToWorld[1], -_in->ToWorld[5], -_in->ToWorld[9]).Normalized;

        /// <summary>the full path of a file of the project, to read with System.IO: ProjectFile("assets/ivy/leaves.glb")</summary>
        public string ProjectFile(string path) => System.IO.Path.Combine(Encoding.UTF8.GetString(_in->Project, _in->ProjectLength), path);

        /// <summary>true once nobody waits for this result: ask it in every round of a long run and return</summary>
        public bool Cancelled => System.Threading.Volatile.Read(ref *_in->Cancel) != 0;

        /// <summary>the points along a stroke's line every `spacing` metres, the stroke's own among them</summary>
        public List<SceneToolPoint> Line(uint stroke, float spacing)
        {
            if (!(spacing > 0)) throw new ArgumentOutOfRangeException(nameof(spacing), spacing, "the spacing is above 0");
            var line = new List<SceneToolPoint>();
            foreach (ref readonly var to in Points)
            {
                if (to.stroke != stroke) continue;
                if (line.Count != 0)
                {
                    var from = line[^1];
                    int steps = (int)MathF.Ceiling((to.position - from.position).Length / spacing);
                    for (int i = 1; i < steps; ++i)
                    {
                        float t = (float)i / steps;
                        var p = from;
                        p.position = from.position + (to.position - from.position) * t;
                        p.normal = (from.normal + (to.normal - from.normal) * t).Normalized;
                        p.radius = from.radius + (to.radius - from.radius) * t;
                        p.density = from.density + (to.density - from.density) * t;
                        line.Add(p);
                    }
                }
                line.Add(to);
            }
            return line;
        }

        /// <summary>the mesh of a patch at a distance stage, 0 the nearest; made at its first call</summary>
        public SceneToolMesh Mesh(int patch = 0, int level = 0)
        {
            if (patch < 0) throw new ArgumentOutOfRangeException(nameof(patch), patch, "a patch is 0 or above");
            if (level is < 0 or > 7) throw new ArgumentOutOfRangeException(nameof(level), level, "a distance stage is 0 to 7");
            if (!Meshes.TryGetValue((patch, level), out var mesh)) Meshes[(patch, level)] = mesh = new SceneToolMesh { Patch = patch, Level = level };
            return mesh;
        }

        /// <summary>down to which share of the screen's height each distance stage draws, nearest first; the last one's is where the patch goes</summary>
        public void LevelHeights(params float[] heights) => Heights = heights;
    }

    /// <summary>The base of SceneTool&lt;TSettings&gt;.</summary>
    public abstract unsafe class SceneTool
    {
        internal SceneTool() { }
        internal abstract ulong SettingsType { get; }
        internal abstract void Run(SceneToolWork work, void* settings);
    }

    /// <summary>
    /// A tool whose strokes grow meshes. Compute runs beside the editor's frame, one run at a time, on a new instance, and has the .NET library but
    /// not the engine: files are read with System.IO, the project's at SceneToolWork.ProjectFile. The same work has to give the same meshes. TSettings is a component of the project: it stands
    /// on the made object, the Inspector shows it, and a change of it runs Compute again.
    /// </summary>
    public abstract unsafe class SceneTool<TSettings> : SceneTool where TSettings : unmanaged, IComponent
    {
        internal sealed override ulong SettingsType => TSettings.TypeHash;
        internal sealed override void Run(SceneToolWork work, void* settings) => Compute(work, in Unsafe.AsRef<TSettings>(settings));
        public abstract void Compute(SceneToolWork work, in TSettings settings);
    }

    // scripting/scene_tool.hpp's ToolCall
    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct SceneToolInput
    {
        internal void* Settings;
        internal SceneToolPoint* Points;
        internal SceneToolTriangle* Surface;
        internal float* ToWorld;
        internal int* Cancel;
        internal void* User;
        internal delegate* unmanaged<void*, int, int, int, void*, int, void> Emit;
        internal int PointCount, SurfaceCount;
        internal uint Seed;
        internal uint TriangleSize;
        internal byte* Project;
        internal int ProjectLength;
    }
}

namespace Jage.Hosting
{
    /// <summary>What the editor calls to list a project's scene tools and to run one beside the frame.</summary>
    public static unsafe class SceneToolHost
    {
        private static readonly ConcurrentDictionary<int, System.Type[]> Opened = new();
        private static readonly ConcurrentDictionary<int, int> Running = new();  // runs by context, one the editor left behind among them

        internal static bool Runs(int schemas) => Running.TryGetValue(schemas, out int runs) && runs > 0;

        internal static bool AnyRuns
        {
            get
            {
                foreach (var run in Running) if (run.Value > 0) return true;
                return false;
            }
        }

        /// <summary>Any thread: 1 with the scene tools of the assembly that may not run in the text, a line each: type, reason; 0 without a tool, -1 when it cannot be checked.</summary>
        [UnmanagedCallersOnly]
        public static int Check(byte* path, int length, byte* text, int capacity, int* written)
        {
            try
            {
                *written = EditModeHost.Write(EditModeCheck.RunTools(Encoding.UTF8.GetString(path, length), out bool marked), text, capacity);
                return marked ? 1 : 0;
            }
            catch (Exception e)
            {
                *written = EditModeHost.Write("its code cannot be checked: " + e.Message, text, capacity);
                return -1;
            }
        }

        /// <summary>The scene tools of a schema context, a line each: type, title, version, reach, the settings' type hash, or what keeps it from running.</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int Open(int schemas, byte* text, int capacity, int* written)
        {
            try
            {
                var types = new List<System.Type>();
                foreach (Assembly assembly in Host.SchemaAssemblies(schemas))
                    foreach (var type in assembly.GetTypes())
                        if (type.IsDefined(typeof(SceneToolAttribute), false)) types.Add(type);
                types.Sort((a, b) => string.CompareOrdinal(a.FullName, b.FullName));
                var list = new StringBuilder();
                foreach (var type in types)
                {
                    var a = type.GetCustomAttribute<SceneToolAttribute>()!;
                    string problem = !typeof(SceneTool).IsAssignableFrom(type) ? "it does not derive from SceneTool<TSettings>"
                        : type.IsAbstract || type.ContainsGenericParameters || type.GetConstructor(System.Type.EmptyTypes) == null ? "it has no public constructor without parameters"
                        : a.Reach is >= 0 and <= 64 ? "" : "its Reach is not 0 to 64";
                    list.Append(type.FullName).Append('\t').Append(Plain(a.Title)).Append('\t').Append(a.Version).Append('\t').Append(a.Reach.ToString(CultureInfo.InvariantCulture)).Append('\t')
                        .Append(problem.Length == 0 ? SettingsOf(type) : 0).Append('\t').Append(problem).Append('\n');
                }
                Opened[schemas] = types.ToArray();
                *written = EditModeHost.Write(list.ToString(), text, capacity);
                return types.Count;
            }
            catch (Exception e)
            {
                *written = EditModeHost.Write(EditModeHost.Reason(e), text, capacity);
                return -1;
            }
        }

        /// <summary>Forgets a context's tools, before it unloads.</summary>
        [UnmanagedCallersOnly]
        public static void Close(int schemas) => Opened.TryRemove(schemas, out _);

        /// <summary>One run of a context's tool on the calling thread: 1, 0 when it was cancelled, -1 with the reason in the text.</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("runs game code")]
        public static int Compute(int schemas, int index, void* input, byte* text, int capacity, int* written)
        {
            var call = (SceneToolInput*)input;
            Running.AddOrUpdate(schemas, 1, static (_, runs) => runs + 1);
            try
            {
                if (!Opened.TryGetValue(schemas, out var types) || (uint)index >= (uint)types.Length) return 0;
                if (call->TriangleSize != (uint)sizeof(SceneToolTriangle)) throw new InvalidOperationException("the editor and Jage.Runtime are of different builds");
                var tool = (SceneTool)Activator.CreateInstance(types[index])!;
                var work = new SceneToolWork(call);
                tool.Run(work, call->Settings);
                if (work.Cancelled) return 0;
                fixed (float* heights = work.Heights) call->Emit(call->User, 0, 0, 0, heights, work.Heights.Length);
                foreach (var mesh in work.Meshes.Values) Give(call, mesh);
                return 1;
            }
            catch (Exception e)
            {
                *written = EditModeHost.Write(EditModeHost.Reason(e), text, capacity);
                return -1;
            }
            finally { Running.AddOrUpdate(schemas, 0, static (_, runs) => runs - 1); }
        }

        private static ulong SettingsOf([DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicConstructors | DynamicallyAccessedMemberTypes.NonPublicConstructors)] System.Type type)
            => ((SceneTool)RuntimeHelpers.GetUninitializedObject(type)).SettingsType;

        private static string Plain(string s) => s.Replace('\t', ' ').Replace('\n', ' ');

        private static void Give(SceneToolInput* call, SceneToolMesh mesh)
        {
            string name = $"the mesh of patch {mesh.Patch}, stage {mesh.Level}";
            int n = mesh.Positions.Length;
            if (n == 0) return;
            if (mesh.Normals.Length != n) throw new InvalidOperationException($"{name} has {n} positions and {mesh.Normals.Length} normals");
            foreach (var (what, count) in new[] { ("UV", mesh.UV.Length), ("UV2", mesh.UV2.Length), ("Colors", mesh.Colors.Length) })
                if (count != 0 && count != n) throw new InvalidOperationException($"{name} has {n} positions and {count} values in {what}");
            foreach (var p in mesh.Positions) if (!float.IsFinite(p.x + p.y + p.z)) throw new InvalidOperationException($"{name} has a position that is no number");
            foreach (var v in mesh.Normals) if (!float.IsFinite(v.x + v.y + v.z)) throw new InvalidOperationException($"{name} has a normal that is no number");
            foreach (var uv in new[] { mesh.UV, mesh.UV2 }) foreach (var v in uv) if (!float.IsFinite(v.x + v.y)) throw new InvalidOperationException($"{name} has a UV that is no number");
            foreach (var c in mesh.Colors) if (!float.IsFinite(c.r + c.g + c.b + c.a)) throw new InvalidOperationException($"{name} has a colour that is no number");
            call->Emit(call->User, 1, mesh.Patch, mesh.Level, null, n);
            fixed (Vec3* p = mesh.Positions) call->Emit(call->User, 2, 0, 0, p, n);
            fixed (Vec3* p = mesh.Normals) call->Emit(call->User, 3, 0, 0, p, n);
            fixed (Vec2* p = mesh.UV) call->Emit(call->User, 4, 0, 0, p, mesh.UV.Length);
            fixed (Vec2* p = mesh.UV2) call->Emit(call->User, 5, 0, 0, p, mesh.UV2.Length);
            fixed (Color* p = mesh.Colors) call->Emit(call->User, 6, 0, 0, p, mesh.Colors.Length);
            foreach (var (material, indices) in mesh.Parts)
            {
                if (indices.Length % 3 != 0) throw new InvalidOperationException($"{name} has {indices.Length} indices for {material}, which are no whole triangles");
                foreach (int i in indices) if ((uint)i >= (uint)n) throw new InvalidOperationException($"{name} has the index {i} and {n} positions");
                byte[] path = Encoding.UTF8.GetBytes(material);
                fixed (byte* p = path) call->Emit(call->User, 7, 0, 0, p, path.Length);
                fixed (int* p = indices) call->Emit(call->User, 8, 0, 0, p, indices.Length);
            }
        }
    }
}
