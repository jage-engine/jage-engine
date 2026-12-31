// source: own, manual 15 "Runtime meshes, textures and materials"
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text.Json.Serialization;
using Jage.Collections;
using Jage.Components;
using Jage.Native;

namespace Jage.Components
{
    public partial struct RendererAmbient
    {
        /// <summary>Replace all nine coefficients with the scene Trilight projection of three linear colours.</summary>
        public void SetTrilight(Color above, Color sides, Color below)
        {
            this.above = above;
            this.sides = sides;
            this.below = below;
            Vec3 s = new(above.r, above.g, above.b), e = new(sides.r, sides.g, sides.b), g = new(below.r, below.g, below.b);
            c0 = (s + 4f * e + g) / 6f;
            c1 = 0.272165477f * (s - g);
            c2 = c3 = c4 = c5 = c7 = default;
            c6 = (5f / 192f) * (2f * e - s - g);
            c8 = (5f / 64f) * (2f * e - s - g);
        }
    }

    public partial struct AmbientVolume
    {
        /// <summary>Replace all nine coefficients without changing the box, priority or axes.</summary>
        public void SetTrilight(Color above, Color sides, Color below)
        {
            RendererAmbient v = default;
            v.SetTrilight(above, sides, below);
            this.above = above;
            this.sides = sides;
            this.below = below;
            c0 = v.c0; c1 = v.c1; c2 = v.c2; c3 = v.c3; c4 = v.c4;
            c5 = v.c5; c6 = v.c6; c7 = v.c7; c8 = v.c8;
        }
    }
}

namespace Jage
{
    /// <summary>A capture is finished once the complete picture, including its mips, is ready for surfaces.</summary>
    public enum ReflectionProbeStatus : uint { Refused, Pending, Finished }

    /// <summary>Asynchronous captures of Realtime reflection probes (chapter 15).</summary>
    public static unsafe class ReflectionProbes
    {
        /// <summary>Returns a request id or zero on refusal. Calls during a capture share one further update.</summary>
        public static uint Render(World world, Entity probe)
        {
            if (!Engine.Attached) return 0;
            if (!world.IsValid || Application.IsServer || world.IsServer())
            {
                Log.Warning("renderer", $"reflection probe {probe.Id} needs a non-server world");
                return 0;
            }
            return Engine.Api->reflection_probe_render(world.Checked, probe.Id);
        }

        /// <summary>Poll once per frame. Unknown ids and ids older than the last 1024 answers give Refused.</summary>
        public static ReflectionProbeStatus Status(World world, uint request) =>
            !Engine.Attached || request == 0 || !world.IsValid ? ReflectionProbeStatus.Refused :
                (ReflectionProbeStatus)Engine.Api->reflection_probe_status(world.Checked, request);

        /// <summary>True only for a successful, completed capture.</summary>
        public static bool IsDone(World world, uint request) => Status(world, request) == ReflectionProbeStatus.Finished;
    }
}

namespace Jage.Rendering
{
    public enum IndexFormat : byte { UInt16 = 0, UInt32 = 1 }
    /// <summary>R and RG textures store only their named linear channels. Missing colours read as zero and alpha as one. R16 is normalized. Float channels use IEEE half precision in R16Float and RG16Float.</summary>
    public enum TextureFormat : byte { RGBA8 = 0, RGBAFloat = 1, RG8 = 2, R8 = 3, R16 = 4, R16Float = 5, RG16Float = 6 }
    public enum FilterMode : byte { Point = 0, Bilinear = 1, Trilinear = 2 }
    public enum WrapMode : byte { Repeat = 0, Clamp = 1, Mirror = 2, MirrorOnce = 3 }

    [Flags]
    public enum MeshUpdate : uint { None = 0, SkipValidation = 1, KeepBounds = 2, NoNotify = 4 }

    public enum VertexAttribute : byte { Position, Normal, Tangent, Color, TexCoord0, TexCoord1, TexCoord2, TexCoord3, TexCoord4, TexCoord5, TexCoord6, TexCoord7 }
    /// <summary>The vertex attribute formats; anything but Float32 makes the mesh a packed one (manual 15, "Packed vertex streams")</summary>
    public enum VertexFormat : byte { Float32 = 0, Float16 = 1, UNorm8 = 2, SNorm8 = 3, UNorm16 = 4, SNorm16 = 5 }

    /// <summary>An attribute's place in the vertex streams SetVertexBufferData writes.</summary>
    public readonly struct VertexLayout
    {
        public readonly VertexAttribute Attribute;
        public readonly VertexFormat Format;
        public readonly int Dimension, Stream;
        public VertexLayout(VertexAttribute attribute, VertexFormat format = VertexFormat.Float32, int dimension = 3, int stream = 0)
        { Attribute = attribute; Format = format; Dimension = dimension; Stream = stream; }
        /// <summary>the attribute's bytes in a vertex</summary>
        public int Size => Format == VertexFormat.Float32 ? Dimension * 4 : Format is VertexFormat.UNorm8 or VertexFormat.SNorm8 ? Dimension : Dimension * 2;
    }

    /// <summary>A submesh as an index range of the mesh's index buffer (SetSubMesh).</summary>
    public struct SubMesh
    {
        public int IndexStart, IndexCount, BaseVertex, FirstVertex, VertexCount;
        public Bounds Bounds;
        public bool HasBounds;
        public SubMesh(int indexStart, int indexCount) { IndexStart = indexStart; IndexCount = indexCount; BaseVertex = 0; FirstVertex = 0; VertexCount = 0; Bounds = default; HasBounds = false; }
        public Bounds BoundsValue { set { Bounds = value; HasBounds = true; } }
    }

    public struct LodRange
    {
        public uint IndexStart, IndexCount;
        public LodRange(uint start, uint count) { IndexStart = start; IndexCount = count; }
    }

    /// <summary>The Mesh LOD selection curve: level = log2(threshold / (height * fraction)) * Slope + Bias.</summary>
    public struct LodCurve
    {
        public float Slope, Bias;
        public LodCurve(float slope, float bias) { Slope = slope; Bias = bias; }
    }

    /// <summary>A mesh placed into a CombineMeshes result.</summary>
    public struct MeshPart
    {
        public Mesh Mesh;
        public int SubMesh;
        public Mat4 Transform;
    }

    /// <summary>A mesh: a runtime mesh made in code (vertices, submeshes, LODs) or an asset mesh by id (drawn, not readable).</summary>
    [JsonConverter(typeof(AssetJsonConverter<Mesh>))]
    public sealed unsafe class Mesh : IAssetBacked<Mesh>
    {
        private static readonly Dictionary<ulong, Mesh> _runKnown = new();
        private static Dictionary<ulong, Mesh> Known => RenderRun.Table(_runKnown);
        internal static void ForgetRun() => Known.Clear();
        public ulong Id { get; private set; }
        private readonly bool _runtime;
        private string _name;
        private VertexLayout[]? _layout;
        private int _layoutCount;
        private bool _packed;
        private uint[]? _indexBuffer;
        private int _indexCount;

        public Mesh() : this("mesh") { }
        public Mesh(string name)
        {
            _name = name;
            _runtime = true;
            using var n = new Utf8(name, stackalloc byte[128]);
            RenderRun.CheckThread();
            Id = Engine.Attached ? Engine.Api->mesh_create(n.Ptr, n.Length) : 0;
            if (Id != 0) Known[Id] = this;
        }
        private Mesh(ulong id) { Id = id; _name = ""; _runtime = false; }

        /// <summary>the mesh a component names: the runtime mesh made in code, or an asset mesh; null for 0</summary>
        public static Mesh? Of(ulong id) => id == 0 ? null : Known.TryGetValue(id, out var m) ? m : Known[id] = new Mesh(id);
        public static Mesh? FromAsset(AssetRef asset) => Of(asset.id);
        /// <summary>every mesh this code made or reached and has not destroyed</summary>
        public static Mesh[] All() { var a = new Mesh[Known.Count]; Known.Values.CopyTo(a, 0); return a; }
        public AssetRef AssetId => new() { id = Id };
        public static implicit operator AssetRef(Mesh? m) => new() { id = m?.Id ?? 0 };

        public string Name
        {
            get => _name;
            set
            {
                _name = value ?? "";
                if (_runtime && Id != 0 && Engine.Attached)
                {
                    using var n = new Utf8(_name, stackalloc byte[128]);
                    Engine.Api->render_set_object_name(Id, n.Ptr, n.Length);
                }
            }
        }
        public bool IsRuntime => _runtime;
        // the engine replaced the mesh's data whole: it is readable again
        internal void MarkRewritten() => _uploaded = false;

        private JageMeshInfo Info() { JageMeshInfo i = default; if (Engine.Attached) Engine.Api->mesh_info(Id, &i); return i; }
        /// <summary>An intact import is readable at once. A live frame starts a missing import or repair once. The mesh becomes readable when its geometry arrives.</summary>
        public bool IsReadable => !_uploaded && Info().readable != 0;
        private bool _uploaded;
        public int VertexCount => (int)Info().vertex_count;
        public int SubMeshCount { get => (int)Info().submesh_count; set { if (Engine.Attached) Engine.Api->mesh_configure(Id, (uint)IndexFormat, (uint)Math.Max(1, value), null); } }
        public IndexFormat IndexFormat
        {
            get => (IndexFormat)Info().index_format;
            set { if (Engine.Attached) Engine.Api->mesh_configure(Id, (uint)value, 0, null); }
        }
        public Bounds Bounds
        {
            get { var i = Info(); var lo = new Vec3(i.min_x, i.min_y, i.min_z); var hi = new Vec3(i.max_x, i.max_y, i.max_z); return new Bounds((lo + hi) * 0.5f, hi - lo); }
            set { float* b = stackalloc float[6] { value.Min.x, value.Min.y, value.Min.z, value.Max.x, value.Max.y, value.Max.z }; if (Engine.Attached) Engine.Api->mesh_configure(Id, (uint)IndexFormat, 0, b); }
        }
        public int LodCount { get => (int)Math.Max(1, Info().lod_count); set { if (Engine.Attached) Engine.Api->mesh_set_lod_count(Id, (uint)Math.Max(1, value)); } }
        public LodCurve LodSelectionCurve { get { var i = Info(); return new LodCurve(i.lod_slope, i.lod_bias); } set { if (Engine.Attached) Engine.Api->mesh_set_lod_curve(Id, value.Slope, value.Bias); } }

        // vertex attributes
        private bool Set<T>(uint attribute, ReadOnlySpan<T> data, uint submesh = 0, bool keepBounds = false) where T : unmanaged
        {
            if (!Engine.Attached) return false;
            _uploaded = false;
            fixed (T* p = data) return Engine.Api->mesh_set(Id, attribute, p, (uint)data.Length, submesh, keepBounds ? 1 : 0) != 0;
        }
        private T[] Get<T>(uint attribute, uint submesh = 0) where T : unmanaged
        {
            if (!Engine.Attached) return Array.Empty<T>();
            void* data = null;
            uint n = Engine.Api->mesh_get_snapshot(Id, attribute, submesh, &data);
            return NativeData.Take<T>(data, n);
        }

        public void SetVertices(ReadOnlySpan<Vec3> v) => Set(Abi.JAGE_MESH_POSITIONS, v);
        public void SetVertices(List<Vec3> v) => SetVertices(CollectionsMarshal.AsSpan(v));
        public void SetVertices(Vec3[] v) => SetVertices(v.AsSpan());
        public void SetNormals(ReadOnlySpan<Vec3> v) => Set(Abi.JAGE_MESH_NORMALS, v);
        public void SetNormals(List<Vec3> v) => SetNormals(CollectionsMarshal.AsSpan(v));
        public void SetNormals(Vec3[] v) => SetNormals(v.AsSpan());
        public void SetTangents(ReadOnlySpan<Vec4> v) => Set(Abi.JAGE_MESH_TANGENTS, v);
        public void SetTangents(List<Vec4> v) => SetTangents(CollectionsMarshal.AsSpan(v));
        public void SetColors(ReadOnlySpan<Color> v) => Set(Abi.JAGE_MESH_COLORS, v);
        public void SetColors(List<Color> v) => SetColors(CollectionsMarshal.AsSpan(v));
        public void SetColors(Color[] v) => SetColors(v.AsSpan());
        public void SetColors(List<Color32> v)
        {
            var c = System.Buffers.ArrayPool<Color>.Shared.Rent(v.Count);
            for (int i = 0; i < v.Count; ++i) c[i] = v[i];
            SetColors(c.AsSpan(0, v.Count));
            System.Buffers.ArrayPool<Color>.Shared.Return(c);
        }

        public void SetUVs(int channel, ReadOnlySpan<Vec2> v) => Set(Abi.JAGE_MESH_UV0 + (uint)channel, v);
        public void SetUVs(int channel, List<Vec2> v) => SetUVs(channel, CollectionsMarshal.AsSpan(v));
        public void SetUVs(int channel, Vec2[] v) => SetUVs(channel, v.AsSpan());
        /// <summary>four components: channel 3 carries Lit/GroundSplat's layer weights</summary>
        public void SetUVs(int channel, ReadOnlySpan<Vec4> v) => Set(Abi.JAGE_MESH_UV4_0 + (uint)channel, v);
        public void SetUVs(int channel, List<Vec4> v) => SetUVs(channel, CollectionsMarshal.AsSpan(v));
        public void SetUVs(int channel, Vec4[] v) => SetUVs(channel, v.AsSpan());
        public Vec4[] GetUVs4(int channel) => Get<Vec4>(Abi.JAGE_MESH_UV4_0 + (uint)channel);

        public Vec3[] Vertices { get => Get<Vec3>(Abi.JAGE_MESH_POSITIONS); set => SetVertices(value); }
        public Vec3[] Normals { get => Get<Vec3>(Abi.JAGE_MESH_NORMALS); set => SetNormals(value); }
        public Vec4[] Tangents { get => Get<Vec4>(Abi.JAGE_MESH_TANGENTS); set => SetTangents(value); }
        public Color[] Colors { get => Get<Color>(Abi.JAGE_MESH_COLORS); set => SetColors(value); }
        public Vec2[] Uv { get => Get<Vec2>(Abi.JAGE_MESH_UV0); set => SetUVs(0, value); }
        public Vec2[] GetUVs(int channel) => Get<Vec2>(Abi.JAGE_MESH_UV0 + (uint)channel);

        /// <summary>indices</summary>
        public void SetTriangles(ReadOnlySpan<int> triangles, int submesh = 0, bool calculateBounds = true)
        {
            if (submesh >= SubMeshCount) SubMeshCount = submesh + 1;
            Set(Abi.JAGE_MESH_INDICES, MemoryMarshal.Cast<int, uint>(triangles), (uint)submesh, !calculateBounds);
        }
        public void SetTriangles(List<int> triangles, int submesh = 0, bool calculateBounds = true) => SetTriangles(CollectionsMarshal.AsSpan(triangles), submesh, calculateBounds);
        public void SetTriangles(int[] triangles, int submesh = 0, bool calculateBounds = true) => SetTriangles(triangles.AsSpan(), submesh, calculateBounds);
        public void SetIndices(ReadOnlySpan<int> indices, int submesh = 0, bool calculateBounds = true) => SetTriangles(indices, submesh, calculateBounds);
        /// <summary>a submesh's triangles and index count are its Mesh LOD 0 (what CombineMeshes takes); lod -1 is every LOD</summary>
        public int[] GetTriangles(int submesh) => GetTriangles(submesh, 0);
        public int[] GetTriangles(int submesh, bool applyBaseVertex) => GetTriangles(submesh, 0);
        /// <summary>one Mesh LOD of a submesh (applyBaseVertex has no meaning here: runtime indices address the whole vertex list)</summary>
        public int[] GetTriangles(int submesh, int lod, bool applyBaseVertex = true)
        {
            int[] all = AllTriangles(submesh);
            var r = Lods(submesh);
            if (r.Length == 0 || lod < 0) return all;
            var range = r[Math.Min(lod, r.Length - 1)];
            return all.AsSpan((int)range.IndexStart, (int)range.IndexCount).ToArray();
        }
        private int[] AllTriangles(int submesh) => Array.ConvertAll(Get<uint>(Abi.JAGE_MESH_INDICES, (uint)submesh), i => (int)i);
        public int GetIndexCount(int submesh)
        {
            if (!Engine.Attached) return 0;
            var r = Lods(submesh);
            return r.Length > 0 ? (int)r[0].IndexCount : (int)Engine.Api->mesh_get(Id, Abi.JAGE_MESH_INDICES, null, 0, (uint)submesh);
        }
        /// <summary>every submesh's triangles one after the other</summary>
        public int[] Triangles
        {
            get
            {
                var all = new List<int>();
                for (int s = 0; s < SubMeshCount; ++s) all.AddRange(GetTriangles(s));
                return all.ToArray();
            }
            set { SubMeshCount = 1; SetTriangles(value); }
        }

        public void SetLods(ReadOnlySpan<LodRange> ranges, int submesh = 0)
        {
            if (!Engine.Attached) return;
            fixed (LodRange* p = ranges) Engine.Api->mesh_set_lods(Id, (uint)submesh, (uint*)p, (uint)ranges.Length);
        }
        public void SetLods(LodRange[] ranges, int submesh = 0) => SetLods(ranges.AsSpan(), submesh);
        public LodRange[] Lods(int submesh)
        {
            if (!Engine.Attached) return Array.Empty<LodRange>();
            void* data = null;
            uint n = Engine.Api->mesh_lods_snapshot(Id, (uint)submesh, &data);
            return NativeData.Take<LodRange>(data, n);
        }

        public void RecalculateBounds() { if (Engine.Attached) Engine.Api->mesh_recalculate(Id, Abi.JAGE_MESH_BOUNDS); }
        public void RecalculateNormals() { if (Engine.Attached) Engine.Api->mesh_recalculate(Id, Abi.JAGE_MESH_NORMALS_FROM_FACES); }
        public void RecalculateTangents() { if (Engine.Attached) Engine.Api->mesh_recalculate(Id, Abi.JAGE_MESH_TANGENTS_FROM_UV); }
        public void Clear() { _uploaded = false; if (Engine.Attached) Engine.Api->mesh_clear(Id); }
        /// <summary>the id a MeshRenderer names to draw one submesh of this runtime mesh (submesh 0 is the mesh itself)</summary>
        public AssetRef SubMeshId(int submesh) => new() { id = submesh <= 0 || !Engine.Attached ? Id : Engine.Api->mesh_submesh(Id, (uint)submesh) };

        /// <summary>the advanced path: a vertex layout of streams and an index buffer, then submeshes as ranges of it a layout with a format other than Float32 is a packed one: its one stream uploads as it is and the shaders decode it</summary>
        public void SetVertexBufferParams(int vertexCount, params VertexLayout[] layout)
        {
            _layout = layout;
            _layoutCount = vertexCount;
            _packed = false;
            foreach (var l in layout) if (l.Format != VertexFormat.Float32) _packed = true;
        }
        public bool IsPacked => _packed;
        /// <summary>the layout and vertex count SetVertexBufferParams set; empty before it</summary>
        public ReadOnlySpan<VertexLayout> VertexBufferLayout => _layout;
        public int VertexBufferVertexCount => _layoutCount;

        public void SetVertexBufferData<T>(NativeArray<T> data, int dataStart, int meshStart, int count, int stream = 0, MeshUpdate flags = MeshUpdate.None) where T : unmanaged =>
            VertexBufferData(MemoryMarshal.AsBytes(data.AsSpan().Slice(dataStart, count)), meshStart, count, stream);
        public void SetVertexBufferData<T>(ReadOnlySpan<T> data, int dataStart, int meshStart, int count, int stream = 0, MeshUpdate flags = MeshUpdate.None) where T : unmanaged =>
            VertexBufferData(MemoryMarshal.AsBytes(data.Slice(dataStart, count)), meshStart, count, stream);
        public void SetVertexBufferData<T>(List<T> data, int dataStart, int meshStart, int count, int stream = 0, MeshUpdate flags = MeshUpdate.None) where T : unmanaged =>
            VertexBufferData(MemoryMarshal.AsBytes(CollectionsMarshal.AsSpan(data).Slice(dataStart, count)), meshStart, count, stream);
        public void SetVertexBufferData<T>(T[] data, int dataStart, int meshStart, int count, int stream = 0, MeshUpdate flags = MeshUpdate.None) where T : unmanaged =>
            VertexBufferData(MemoryMarshal.AsBytes(data.AsSpan(dataStart, count)), meshStart, count, stream);

        // a packed layout: the vertices go to the engine as they are, no widening
        private void PackedVertexData(ReadOnlySpan<byte> bytes, int meshStart, int count, int stream)
        {
            var layout = _layout!;
            if (stream != 0) throw new NotSupportedException("a packed vertex layout is one interleaved stream (stream 0)");
            foreach (var l in layout) if (l.Stream != 0) throw new NotSupportedException("a packed vertex layout is one interleaved stream (stream 0)");
            if (meshStart != 0 || count != _layoutCount) throw new NotSupportedException("SetVertexBufferData writes whole streams: start 0 and the vertex count of SetVertexBufferParams");
            int stride = 0;
            foreach (var l in layout) stride += l.Size;
            if (bytes.Length != stride * count) throw new ArgumentException($"SetVertexBufferData: {bytes.Length} bytes for {count} vertices of {stride} bytes");
            if (!Engine.Attached) return;
            Span<byte> desc = stackalloc byte[layout.Length * 3];
            for (int i = 0; i < layout.Length; ++i) { desc[i * 3] = (byte)layout[i].Attribute; desc[i * 3 + 1] = (byte)layout[i].Format; desc[i * 3 + 2] = (byte)layout[i].Dimension; }
            fixed (byte* d = desc) fixed (byte* p = bytes) Engine.Api->mesh_set_vertex_stream(Id, d, (uint)layout.Length, p, (uint)count, (uint)bytes.Length);
        }

        private void VertexBufferData(ReadOnlySpan<byte> bytes, int meshStart, int count, int stream)
        {
            if (_layout == null) throw new InvalidOperationException("SetVertexBufferData before SetVertexBufferParams");
            _uploaded = false;
            if (_packed) { PackedVertexData(bytes, meshStart, count, stream); return; }
            int stride = 0;
            foreach (var l in _layout) if (l.Stream == stream) stride += l.Dimension * 4;
            if (stride == 0) return;
            int offset = 0;
            foreach (var l in _layout)
            {
                if (l.Stream != stream) continue;
                var values = new float[count * l.Dimension];
                for (int v = 0; v < count; ++v)
                    for (int c = 0; c < l.Dimension; ++c)
                        values[v * l.Dimension + c] = MemoryMarshal.Read<float>(bytes.Slice(v * stride + offset + c * 4, 4));
                Attribute(l, values, meshStart, count);
                offset += l.Dimension * 4;
            }
        }

        private void Attribute(VertexLayout l, float[] values, int start, int count)
        {
            if (start != 0 || count != _layoutCount) throw new NotSupportedException("SetVertexBufferData writes whole streams: start 0 and the vertex count of SetVertexBufferParams");
            int d = l.Dimension;
            switch (l.Attribute)
            {
                case VertexAttribute.Position: SetVertices(Expand3(values, d)); break;
                case VertexAttribute.Normal: SetNormals(Expand3(values, d)); break;
                case VertexAttribute.Tangent: { var t = new Vec4[count]; for (int i = 0; i < count; ++i) t[i] = new Vec4(values[i * d], d > 1 ? values[i * d + 1] : 0, d > 2 ? values[i * d + 2] : 0, d > 3 ? values[i * d + 3] : 1); SetTangents(t); break; }
                case VertexAttribute.Color: { var c = new Color[count]; for (int i = 0; i < count; ++i) c[i] = new Color(values[i * d], d > 1 ? values[i * d + 1] : 0, d > 2 ? values[i * d + 2] : 0, d > 3 ? values[i * d + 3] : 1); SetColors(c); break; }
                default:
                {
                    if (d > 2) { var uv4 = new Vec4[count]; for (int i = 0; i < count; ++i) uv4[i] = new Vec4(values[i * d], values[i * d + 1], values[i * d + 2], d > 3 ? values[i * d + 3] : 0); SetUVs(l.Attribute - VertexAttribute.TexCoord0, uv4); break; }
                    var uv = new Vec2[count]; for (int i = 0; i < count; ++i) uv[i] = new Vec2(values[i * d], d > 1 ? values[i * d + 1] : 0); SetUVs(l.Attribute - VertexAttribute.TexCoord0, uv); break;
                }
            }
        }

        private static Vec3[] Expand3(float[] values, int d)
        {
            var r = new Vec3[values.Length / d];
            for (int i = 0; i < r.Length; ++i) r[i] = new Vec3(values[i * d], d > 1 ? values[i * d + 1] : 0, d > 2 ? values[i * d + 2] : 0);
            return r;
        }

        public void SetIndexBufferParams(int count, IndexFormat format)
        {
            IndexFormat = format;
            // a pooled staging buffer: a mesh refilled every few frames allocates nothing, UploadMeshData(true) hands it back
            if (_indexBuffer == null || _indexBuffer.Length < count)
            {
                if (_indexBuffer != null) System.Buffers.ArrayPool<uint>.Shared.Return(_indexBuffer);
                _indexBuffer = System.Buffers.ArrayPool<uint>.Shared.Rent(Math.Max(count, 1));
            }
            _indexCount = count;
        }
        /// <summary>the index count SetIndexBufferParams set</summary>
        public int IndexBufferCount => _indexCount;

        public void SetIndexBufferData<T>(NativeArray<T> data, int dataStart, int meshStart, int count, MeshUpdate flags = MeshUpdate.None) where T : unmanaged =>
            SetIndexBufferData((ReadOnlySpan<T>)data.AsSpan(), dataStart, meshStart, count, flags);
        public void SetIndexBufferData<T>(ReadOnlySpan<T> data, int dataStart, int meshStart, int count, MeshUpdate flags = MeshUpdate.None) where T : unmanaged
        {
            if (Unsafe.SizeOf<T>() is not (2 or 4)) throw new ArgumentException($"SetIndexBufferData: an index is 16 or 32 bits, {typeof(T).Name} is {Unsafe.SizeOf<T>()} bytes");
            if (_indexBuffer == null) throw new InvalidOperationException("SetIndexBufferData before SetIndexBufferParams");
            var src = data.Slice(dataStart, count);
            for (int i = 0; i < count; ++i)
            {
                T v = src[i];
                _indexBuffer[meshStart + i] = Unsafe.SizeOf<T>() == 2 ? Unsafe.As<T, ushort>(ref v) : Unsafe.As<T, uint>(ref v);
            }
        }

        public void SetSubMesh(int index, SubMesh desc, MeshUpdate flags = MeshUpdate.None)
        {
            if (_indexBuffer == null) throw new InvalidOperationException("SetSubMesh before SetIndexBufferParams");
            if (index >= SubMeshCount) SubMeshCount = index + 1;
            bool keep = (flags & MeshUpdate.KeepBounds) != 0;
            if (desc.BaseVertex == 0) Set<uint>(Abi.JAGE_MESH_INDICES, _indexBuffer.AsSpan(desc.IndexStart, desc.IndexCount), (uint)index, keep);
            else
            {
                var range = System.Buffers.ArrayPool<uint>.Shared.Rent(desc.IndexCount);
                for (int i = 0; i < desc.IndexCount; ++i) range[i] = _indexBuffer[desc.IndexStart + i] + (uint)desc.BaseVertex;
                Set<uint>(Abi.JAGE_MESH_INDICES, range.AsSpan(0, desc.IndexCount), (uint)index, keep);
                System.Buffers.ArrayPool<uint>.Shared.Return(range);
            }
            if (keep && desc.HasBounds) Bounds = desc.Bounds;
        }

        /// <summary>one mesh from parts: each part's submesh transformed by its matrix, merged into one submesh or one submesh per part</summary>
        public void CombineMeshes(MeshPart[] parts, bool mergeSubMeshes = true, bool useMatrices = true)
        {
            var v = new List<Vec3>();
            var n = new List<Vec3>();
            var c = new List<Color>();
            var uv = new List<Vec2>();
            var subs = new List<List<int>>();
            bool normals = true, colors = true, uvs = true;
            // a part without vertices adds nothing, so it takes no attribute from the others
            foreach (var p in parts) { var i = p.Mesh.Info(); if (i.vertex_count == 0) continue; normals &=(i.attributes & 1) != 0; colors &= (i.attributes & 4) != 0; uvs &= (i.uv_channels & 1) != 0; }
            foreach (var p in parts)
            {
                if (p.Mesh == null || !p.Mesh.IsReadable) throw new InvalidOperationException($"CombineMeshes: {p.Mesh?.Name} is not a readable runtime mesh");
                int baseIndex = v.Count;
                Mat4 m = useMatrices ? p.Transform : Mat4.Identity;
                foreach (var x in p.Mesh.Vertices) v.Add(m.MultiplyPointAffine(x));
                if (normals) foreach (var x in p.Mesh.Normals) n.Add(m.MultiplyVector(x).Normalized);
                if (colors) c.AddRange(p.Mesh.Colors);
                if (uvs) uv.AddRange(p.Mesh.Uv);
                var tri = p.Mesh.GetTriangles(p.SubMesh);
                if (!mergeSubMeshes || subs.Count == 0) subs.Add(new List<int>());
                var target = subs[^1];
                foreach (int t in tri) target.Add(t + baseIndex);
            }
            Clear();
            if (v.Count > 65535) IndexFormat = IndexFormat.UInt32;
            SetVertices(v);
            if (normals) SetNormals(n);
            if (colors) SetColors(c);
            if (uvs) SetUVs(0, uv);
            SubMeshCount = Math.Max(1, subs.Count);
            for (int s = 0; s < subs.Count; ++s) SetTriangles(subs[s], s);
        }

        /// <summary>a runtime copy (Instantiate of a mesh): vertex streams, submeshes, LODs and bounds; an asset mesh copies what it lets read</summary>
        public Mesh Copy()
        {
            var m = new Mesh(_name);
            var v = Vertices;
            if (v.Length == 0) return m;
            m.IndexFormat = IndexFormat;
            m.SetVertices(v);
            if (Normals is { Length: > 0 } n) m.SetNormals(n);
            if (Tangents is { Length: > 0 } t) m.SetTangents(t);
            if (Colors is { Length: > 0 } c) m.SetColors(c);
            for (int ch = 0; ch < 8; ++ch) if (GetUVs(ch) is { Length: > 0 } uv) m.SetUVs(ch, uv);
            int subs = SubMeshCount, lods = LodCount;
            m.SubMeshCount = subs;
            if (lods > 1) m.LodCount = lods;
            for (int s = 0; s < subs; ++s)
            {
                m.SetTriangles(AllTriangles(s), s, false);
                if (lods > 1) m.SetLods(Lods(s), s);
            }
            if (lods > 1) m.LodSelectionCurve = LodSelectionCurve;
            m.Bounds = Bounds;
            return m;
        }

        /// <summary>the mesh changes every frame: runtime meshes upload what changed at the next frame anyway</summary>
        public void MarkDynamic() { }
        /// <summary>the upload happens at the next frame anyway. markNoLongerReadable drops the CPU copy with that upload, the engine's and the staged indices here; a write afterwards refills the mesh whole (manual 15, "Upload and release")</summary>
        public void UploadMeshData(bool markNoLongerReadable)
        {
            if (!markNoLongerReadable || !_runtime) return;
            _uploaded = true;
            if (_indexBuffer != null) { System.Buffers.ArrayPool<uint>.Shared.Return(_indexBuffer); _indexBuffer = null; _indexCount = 0; }
            if (Engine.Attached) Engine.Api->mesh_release(Id);
        }

        public void Destroy()
        {
            RenderRun.CheckThread();
            if (Id == 0) return;
            if (_runtime && Engine.Attached) Engine.Api->mesh_destroy(Id);
            if (_indexBuffer != null) { System.Buffers.ArrayPool<uint>.Shared.Return(_indexBuffer); _indexBuffer = null; _indexCount = 0; }
            Known.Remove(Id);
            Id = 0;
        }
    }

    /// <summary>What a draw without an entity draws with. Receiving shadows is the material's.</summary>
    public struct DrawParams
    {
        public Material? Material;
        public uint Layers;
        public ShadowCastingMode ShadowCastingMode;
        public Bounds WorldBounds;
        public bool HasWorldBounds;
        /// <summary>transparent materials: the sorting layer id and the order in it (manual 46, "The transparent order")</summary>
        public uint SortingLayer;
        public short OrderInLayer;
        public DrawParams(Material? material) { Material = material; Layers = 1; ShadowCastingMode = ShadowCastingMode.On; WorldBounds = default; HasWorldBounds = false; SortingLayer = 0; OrderInLayer = 0; }
        /// <summary>world bounds that cull the draw whole; without them every instance is culled by its mesh's bounds</summary>
        public Bounds Bounds { set { WorldBounds = value; HasWorldBounds = true; } }
    }

    /// <summary>One command of an indirect draw; IndexCount 0 draws the submesh's.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct IndirectCommand
    {
        public uint IndexCount, InstanceCount, FirstIndex, BaseVertex, FirstInstance;
    }

    /// <summary>Structured data the game fills and an indirect draw's shader graph reads: Count elements of Stride bytes, written whole or in parts.</summary>
    public sealed unsafe class GraphicsBuffer : IDisposable
    {
        public ulong Id { get; private set; }
        public int Count { get; }
        public int Stride { get; }
        private readonly string _name;
        private bool _released;
        public GraphicsBuffer(int count, int stride, string name = "buffer")
        {
            if (count <= 0) throw new ArgumentOutOfRangeException(nameof(count), "GraphicsBuffer: a count above 0");
            if (stride <= 0 || stride % 4 != 0) throw new ArgumentOutOfRangeException(nameof(stride), "GraphicsBuffer: a stride above 0 in a multiple of four bytes");
            Count = count; Stride = stride; _name = name;
            Create();
            if (Id == 0) NoRenderer.Lost("new GraphicsBuffer", "makes no buffer, IsValid is false until a SetData with a renderer");
        }
        // made with the renderer: a buffer constructed before one is bound is made at its first write
        private void Create()
        {
            if (Id != 0 || _released || !Engine.Attached) return;
            using var n = new Utf8(_name, stackalloc byte[128]);
            RenderRun.CheckThread();
            Id = Engine.Api->draw_buffer_create(n.Ptr, n.Length, (uint)Count, (uint)Stride);
        }
        public bool IsValid => Id != 0;
        /// <summary>`data` as whole elements from element `bufferStart` on</summary>
        public bool SetData<T>(ReadOnlySpan<T> data, int bufferStart = 0) where T : unmanaged
        {
            Create();
            if (Id == 0 || bufferStart < 0 || !Engine.Attached) return false;
            fixed (T* p = data) return Engine.Api->draw_buffer_set(Id, (uint)bufferStart, p, (uint)(data.Length * sizeof(T))) != 0;
        }
        public bool SetData<T>(NativeArray<T> data, int dataStart, int bufferStart, int count) where T : unmanaged => SetData<T>(data.AsSpan().Slice(dataStart, count), bufferStart);
        public bool SetData<T>(T[] data, int dataStart, int bufferStart, int count) where T : unmanaged => SetData<T>(data.AsSpan(dataStart, count), bufferStart);
        public bool SetData<T>(List<T> data, int dataStart, int bufferStart, int count) where T : unmanaged => SetData<T>(CollectionsMarshal.AsSpan(data).Slice(dataStart, count), bufferStart);
        public void Release() { if (Id != 0 && Engine.Attached) Engine.Api->draw_buffer_destroy(Id); Id = 0; _released = true; }
        public void Dispose() => Release();
    }

    /// <summary>The renderer's last frame and its debug switches (manual 15, "Instance store" and "Frozen culling").</summary>
    /// <remarks>Stats includes camera_triangles_asked, camera_triangles_drawn, shadow_triangles_asked, shadow_triangles_drawn, triangle_error and triangle_excess (manual 15).</remarks>
    public static unsafe class RendererDebug
    {
        /// <summary>the frame camera's culls and LOD picks stay where it stood when this turned on, while the image follows the camera</summary>
        public static bool FreezeCulling { get => Jage.Application.Get(Abi.JAGE_APP_FREEZE_CULLING) != 0; set => Jage.Application.Set(Abi.JAGE_APP_FREEZE_CULLING, value ? 1 : 0); }
        /// <summary>the last finished frame's counters as JSON, including store_records, store_bytes, store_waiting, culling_frozen, occlusion_tested, occlusion_culled, occlusion_tested_triangles and occlusion_culled_triangles (manual 15, "Leave out objects behind walls")</summary>
        public static string Stats()
        {
            if (!Engine.Attached) return "{}";
            Span<byte> buf = stackalloc byte[1024];
            for (;;)
            {
                uint n;
                fixed (byte* p = buf) n = Engine.Api->render_stats(p, (uint)buf.Length);
                if (n <= (uint)buf.Length) return System.Text.Encoding.UTF8.GetString(buf.Slice(0, (int)n));
                buf = new byte[n];
            }
        }
    }

    /// <summary>Draws without entities: queued in a frame's update, drawn by the frame that follows in every pass the material takes part in, then dropped; the order of the calls is the draw order within a material.</summary>
    public static unsafe class Graphics
    {
        /// <summary>How many shaders and pipelines were asked for up to the last frame and are not made yet; 0 when everything is drawn with its own programs, and without a graphics device. Presentation only.</summary>
        public static int ProgramsInMaking => Engine.Attached ? (int)Engine.Api->programs_in_making() : 0;

        private static JageDrawParams Native(in DrawParams p, Mesh mesh, int submesh)
        {
            JageDrawParams d = default;
            d.mesh = mesh.Id; d.material = p.Material?.Id ?? 0; d.submesh = (uint)Math.Max(0, submesh);
            d.layers = p.Layers; d.shadow_casting_mode = (uint)p.ShadowCastingMode;
            d.sorting_layer = p.SortingLayer; d.order_in_layer = p.OrderInLayer;
            if (p.HasWorldBounds)
            {
                Vec3 lo = p.WorldBounds.Min, hi = p.WorldBounds.Max;
                d.has_bounds = 1; d.min_x = lo.x; d.min_y = lo.y; d.min_z = lo.z; d.max_x = hi.x; d.max_y = hi.y; d.max_z = hi.z;
            }
            return d;
        }

        /// <summary>one mesh (or one submesh of it) with a material at a world matrix; userValue is what RendererUserValue gives an entity</summary>
        public static void DrawMesh(in DrawParams p, Mesh? mesh, int submesh, in Mat4 world, uint userValue = 0)
        {
            if (mesh == null || p.Material == null || !Engine.Attached) return;
            JageDrawParams d = Native(p, mesh, submesh);
            fixed (Mat4* w = &world) Engine.Api->draw_mesh(&d, (float*)w, 1, userValue != 0 ? &userValue : null);
        }

        /// <summary>one mesh at every matrix, a user value per instance (the per-instance property the shaders read) or none</summary>
        public static void DrawMeshInstanced(in DrawParams p, Mesh? mesh, int submesh, ReadOnlySpan<Mat4> worlds, ReadOnlySpan<uint> userValues = default)
        {
            if (mesh == null || p.Material == null || worlds.Length == 0 || !Engine.Attached) return;
            if (userValues.Length != 0 && userValues.Length != worlds.Length) throw new ArgumentException("DrawMeshInstanced: a user value per instance or none");
            JageDrawParams d = Native(p, mesh, submesh);
            fixed (Mat4* w = worlds) fixed (uint* u = userValues) Engine.Api->draw_mesh(&d, (float*)w, (uint)worlds.Length, userValues.Length != 0 ? u : null);
        }
        public static void DrawMeshInstanced(in DrawParams p, Mesh? mesh, int submesh, Mat4[] worlds, int count, int start = 0) => DrawMeshInstanced(p, mesh, submesh, worlds.AsSpan(start, count));

        /// <summary>one draw per command: the material's shader graph places each instance from its element of `instances` (sg_draw_*). The draw is culled by its WorldBounds; with commandBounds (one world box a command) each command also on its own.</summary>
        public static bool DrawMeshIndirect(in DrawParams p, Mesh? mesh, int submesh, GraphicsBuffer instances, ReadOnlySpan<IndirectCommand> commands, ReadOnlySpan<Bounds> commandBounds = default) => DrawMeshIndirect(p, mesh, submesh, instances, commands, Mat4.Identity, commandBounds);
        public static bool DrawMeshIndirect(in DrawParams p, Mesh? mesh, int submesh, GraphicsBuffer instances, ReadOnlySpan<IndirectCommand> commands, in Mat4 world, ReadOnlySpan<Bounds> commandBounds = default)
        {
            if (mesh == null || p.Material == null || commands.Length == 0 || !instances.IsValid || !Engine.Attached) return false;
            if (commandBounds.Length != 0 && commandBounds.Length != commands.Length) throw new ArgumentException("DrawMeshIndirect: bounds for every command or none");
            JageDrawParams d = Native(p, mesh, submesh);
            float[]? boxes = null;
            if (commandBounds.Length != 0)
            {
                boxes = System.Buffers.ArrayPool<float>.Shared.Rent(commandBounds.Length * 6);
                for (int i = 0; i < commandBounds.Length; ++i)
                {
                    Vec3 lo = commandBounds[i].Min, hi = commandBounds[i].Max;
                    boxes[i * 6] = lo.x; boxes[i * 6 + 1] = lo.y; boxes[i * 6 + 2] = lo.z; boxes[i * 6 + 3] = hi.x; boxes[i * 6 + 4] = hi.y; boxes[i * 6 + 5] = hi.z;
                }
            }
            bool ok;
            fixed (IndirectCommand* c = commands) fixed (Mat4* w = &world) fixed (float* b = boxes) ok = Engine.Api->draw_mesh_indirect(&d, instances.Id, (uint*)c, (uint)commands.Length, (float*)w, b) != 0;
            if (boxes != null) System.Buffers.ArrayPool<float>.Shared.Return(boxes);
            return ok;
        }
    }

    /// <summary>A texture by id: a runtime texture made in code, a render texture, or an asset texture.</summary>
    [JsonConverter(typeof(AssetJsonConverter<Texture>))]
    public unsafe class Texture : IAssetBacked<Texture>
    {
        private static readonly Dictionary<ulong, Texture> _runKnown = new();
        internal static Dictionary<ulong, Texture> Known => RenderRun.Table(_runKnown);
        internal static void ForgetRun()
        {
            foreach (var t in Known.Values) if (t is RuntimeTexture texture) texture.ReleaseRaw();
            Known.Clear();
            RenderTexture.Active = null;
        }
        public ulong Id { get; protected set; }
        private string _name = "";
        protected readonly bool _runtime;
        public string Name
        {
            get => _name;
            set
            {
                _name = value ?? "";
                if (_runtime && Id != 0 && Engine.Attached)
                {
                    using var n = new Utf8(_name, stackalloc byte[128]);
                    Engine.Api->render_set_object_name(Id, n.Ptr, n.Length);
                }
            }
        }
        protected Texture(bool runtime = false) { _runtime = runtime; }
        internal Texture(ulong id) { Id = id; }

        public static Texture? Of(ulong id) => id == 0 ? null : Known.TryGetValue(id, out var t) ? t : Known[id] = new Texture(id) { Name = Assets.Name(new AssetRef { id = id }) };
        public static Texture? FromAsset(AssetRef asset) => Of(asset.id);
        public AssetRef AssetId => new() { id = Id };

        internal JageTextureInfo Info() { JageTextureInfo i = default; if (Engine.Attached && Id != 0) Engine.Api->texture_info(Id, &i); return i; }
        /// <summary>The resident GPU format, including any device fallback. Empty without a backing texture.</summary>
        public string GpuFormat
        {
            get
            {
                if (!Engine.Attached || Id == 0) return string.Empty;
                byte* name = stackalloc byte[64];
                uint n = Engine.Api->texture_info_gpu_format(Id, name, 64);
                return n <= 64 ? System.Text.Encoding.UTF8.GetString(name, (int)n) : string.Empty;
            }
        }
        public int Width => (int)Info().width;
        public int Height => (int)Info().height;
        public FilterMode FilterMode { get => (FilterMode)Info().filter; set { var i = Info(); Sampler(value, (WrapMode)i.wrap_u, (WrapMode)i.wrap_v, i.anisotropy); } }
        public WrapMode WrapMode { get => (WrapMode)Info().wrap_u; set { var i = Info(); Sampler((FilterMode)i.filter, value, value, i.anisotropy); } }
        public WrapMode WrapModeU { get => (WrapMode)Info().wrap_u; set { var i = Info(); Sampler((FilterMode)i.filter, value, (WrapMode)i.wrap_v, i.anisotropy); } }
        public WrapMode WrapModeV { get => (WrapMode)Info().wrap_v; set { var i = Info(); Sampler((FilterMode)i.filter, (WrapMode)i.wrap_u, value, i.anisotropy); } }
        public int Anisotropy { get => (int)Info().anisotropy; set { var i = Info(); Sampler((FilterMode)i.filter, (WrapMode)i.wrap_u, (WrapMode)i.wrap_v, (uint)value); } }
        private void Sampler(FilterMode f, WrapMode u, WrapMode v, uint aniso) { if (Engine.Attached) Engine.Api->texture_set_sampler(Id, (uint)f, (uint)u, (uint)v, aniso); }

        public virtual void Destroy()
        {
            RenderRun.CheckThread();
            if (Id == 0) return;
            if (Engine.Attached) Engine.Api->texture_destroy(Id);
            Known.Remove(Id);
            Id = 0;
        }
    }

    /// <summary>A texture with CPU pixels (rows top-down, Apply uploads them), or an asset texture a data asset names, its pixels on the GPU only.</summary>
    [JsonConverter(typeof(AssetJsonConverter<RuntimeTexture>))]
    public sealed unsafe class RuntimeTexture : Texture, IAssetBacked<RuntimeTexture>
    {
        private RuntimeTexture(ulong asset) { Id = asset; Name = Assets.Name(new AssetRef { id = asset }); }

        public static new RuntimeTexture? FromAsset(AssetRef asset)
        {
            if (asset.id == 0) return null;
            if (Known.TryGetValue(asset.id, out var t) && t is RuntimeTexture known) return known;
            var made = new RuntimeTexture(asset.id);
            Known[asset.id] = made;
            return made;
        }

        public TextureFormat Format => (TextureFormat)Info().format;
        public bool Linear => Info().linear != 0;

        public RuntimeTexture(int width, int height, TextureFormat format = TextureFormat.RGBA8, bool mipChain = true, bool linear = false, string name = "texture") : base(true)
        {
            Name = name;
            using var n = new Utf8(name, stackalloc byte[64]);
            RenderRun.CheckThread();
            Id = Engine.Attached ? Engine.Api->texture_create(n.Ptr, n.Length, (uint)width, (uint)height, (uint)format, linear ? 1 : 0, mipChain ? 1 : 0) : 0;
            if (Id != 0) Known[Id] = this;
        }

        private bool Pixels(bool write, int x, int y, int w, int h, void* data, uint format)
        {
            bool done = Engine.Attached && Engine.Api->texture_pixels(Id, write ? 1 : 0, (uint)x, (uint)y, (uint)w, (uint)h, data, format) != 0;
            if (done && write && _rawOut) RawRows(false, y, h, x, w);
            return done;
        }

        // the raw texel data: the texels in bottom-up row order as a live view; Apply uploads what was written there.
        private byte* _raw;
        private long* _rawSlot;
        private long _rawVersion;
        private long _rawBytes;
        private bool _rawOut;
        private int TexelBytes => Format switch
        {
            TextureFormat.R8 => 1,
            TextureFormat.RG8 or TextureFormat.R16 or TextureFormat.R16Float => 2,
            TextureFormat.RGBAFloat => 16,
            _ => 4
        };

        public NativeArray<T> GetRawTextureData<T>() where T : unmanaged
        {
            RenderRun.CheckThread();
            long bytes = (long)Width * Height * TexelBytes;
            if (_raw == null || _rawBytes != bytes)
            {
                ReleaseRaw();
                if (bytes == 0) return default;
                _raw = (byte*)System.Runtime.InteropServices.NativeMemory.AllocZeroed((nuint)bytes);
                _rawSlot = ArraySafety.New();
                _rawVersion = System.Threading.Volatile.Read(ref *_rawSlot);
                _rawBytes = bytes;
                _rawOut = false;
            }
            if (!_rawOut) RawRows(false, 0, Height);
            _rawOut = _raw != null;
            return new NativeArray<T>((T*)_raw, (int)(bytes / sizeof(T)), _rawSlot, _rawVersion);
        }

        // rows y..y+h of the engine's texels (top-down) into the raw view's bottom-up rows, or back (write)
        private void RawRows(bool write, int y, int h, int x = 0, int w = -1)
        {
            if (_raw == null || !Engine.Attached) return;
            int width = Width, height = Height, bytes = TexelBytes;
            w = w < 0 ? width : Math.Min(w, width - x);
            if (x < 0 || y < 0 || w <= 0 || _rawBytes != (long)width * height * bytes) return;
            for (int row = y; row < y + h && row < height; ++row)
            {
                byte* from = _raw + ((long)(height - 1 - row) * width + x) * bytes;
                Engine.Api->texture_pixels(Id, write ? 1 : 0, (uint)x, (uint)row, (uint)w, 1, from, Abi.JAGE_PIXELS_RAW);
            }
        }

        internal void ReleaseRaw()
        {
            if (_rawSlot != null) ArraySafety.End(_rawSlot, _rawVersion);
            _rawSlot = null;
            if (_raw != null) System.Runtime.InteropServices.NativeMemory.Free(_raw);
            _raw = null;
            _rawBytes = 0;
            _rawOut = false;
        }

        public override void Destroy()
        {
            RenderRun.CheckThread();
            ReleaseRaw();
            base.Destroy();
        }

        ~RuntimeTexture() => ReleaseRaw();

        public Color GetPixel(int x, int y) { Color c; Pixels(false, x, y, 1, 1, &c, Abi.JAGE_PIXELS_COLOR); return c; }
        public void SetPixel(int x, int y, Color c) => Pixels(true, x, y, 1, 1, &c, Abi.JAGE_PIXELS_COLOR);
        public void GetPixels32(Span<Color32> into) { fixed (Color32* p = into) Pixels(false, 0, 0, Width, Height, p, Abi.JAGE_PIXELS_COLOR32); }
        public Color32[] GetPixels32() { var a = new Color32[Width * Height]; GetPixels32(a); return a; }
        public void SetPixels32(ReadOnlySpan<Color32> pixels) { fixed (Color32* p = pixels) Pixels(true, 0, 0, Width, Height, p, Abi.JAGE_PIXELS_COLOR32); }
        public void SetPixels32(Color32[] pixels) => SetPixels32(pixels.AsSpan());
        public Color[] GetPixels(int x, int y, int w, int h) { var a = new Color[w * h]; fixed (Color* p = a) Pixels(false, x, y, w, h, p, Abi.JAGE_PIXELS_COLOR); return a; }
        public Color[] GetPixels() => GetPixels(0, 0, Width, Height);
        public void SetPixels(int x, int y, int w, int h, ReadOnlySpan<Color> pixels) { fixed (Color* p = pixels) Pixels(true, x, y, w, h, p, Abi.JAGE_PIXELS_COLOR); }
        public void SetPixels(ReadOnlySpan<Color> pixels) => SetPixels(0, 0, Width, Height, pixels);

        /// <summary>The same with rows bottom-up, (0, 0) the bottom-left texel: what code written for bottom-up images reads.</summary>
        public Color GetPixelBottomUp(int x, int y) => GetPixel(x, Height - 1 - y);
        public void SetPixelBottomUp(int x, int y, Color c) => SetPixel(x, Height - 1 - y, c);
        public Color32[] GetPixels32BottomUp() { var a = GetPixels32(); FlipRows(a.AsSpan(), Width); return a; }
        public void SetPixels32BottomUp(ReadOnlySpan<Color32> pixels)
        {
            var a = pixels.ToArray();
            FlipRows(a.AsSpan(), Width);
            SetPixels32(a);
        }
        public Color[] GetPixelsBottomUp() { var a = GetPixels(); FlipRows(a.AsSpan(), Width); return a; }
        public void SetPixelsBottomUp(ReadOnlySpan<Color> pixels) { var a = pixels.ToArray(); FlipRows(a.AsSpan(), Width); SetPixels(a); }
        public void SetPixelsBottomUp(int x, int y, int w, int h, ReadOnlySpan<Color> pixels) { var a = pixels.ToArray(); FlipRows(a.AsSpan(), w); SetPixels(x, Height - y - h, w, h, a); }
        public void SetPixelDataBottomUp<T>(ReadOnlySpan<T> data) where T : unmanaged
        {
            int width = Width, height = Height, stride = checked(width * TexelBytes);
            var bytes = MemoryMarshal.AsBytes(data);
            if (bytes.Length < (long)stride * height) throw new ArgumentException("Missing packed texels", nameof(data));
            if (!Engine.Attached) return;
            fixed (byte* start = bytes)
                for (int y = 0; y < height; ++y)
                    Engine.Api->texture_pixels(Id, 1, 0, (uint)y, (uint)width, 1, start + (height - 1 - y) * stride, Abi.JAGE_PIXELS_RAW);
            if (_rawOut) RawRows(false, 0, height);
        }
        public void SetPixelDataBottomUp<T>(T[] data) where T : unmanaged => SetPixelDataBottomUp<T>(data.AsSpan());
        public void SetPixelDataBottomUp<T>(NativeArray<T> data) where T : unmanaged => SetPixelDataBottomUp<T>(data.AsSpan());

        private static void FlipRows<T>(Span<T> pixels, int width)
        {
            int rows = pixels.Length / Math.Max(1, width);
            for (int top = 0, bottom = rows - 1; top < bottom; ++top, --bottom)
                for (int x = 0; x < width; ++x) (pixels[top * width + x], pixels[bottom * width + x]) = (pixels[bottom * width + x], pixels[top * width + x]);
        }

        /// <summary>Uploads the texels written since the last Apply (a texture with a mip chain: every level); the copy runs on the GPU after the next frame start.</summary>
        public void Apply()
        {
            if (_rawOut) RawRows(true, 0, Height);
            if (Engine.Attached) Engine.Api->texture_apply(Id);
        }
        /// <summary>Uploads the block alone, rows top-down; what else was written stays for a later Apply.</summary>
        public void Apply(int x, int y, int width, int height) => ApplyBlock(x, y, width, height, out _);
        /// <summary>Apply with a completion: IsDone once the GPU holds the texels; a coroutine yields it.</summary>
        public TextureUpload ApplyAsync()
        {
            if (_rawOut) RawRows(true, 0, Height);
            return new TextureUpload(Engine.Attached ? Engine.Api->texture_apply_block(Id, 0, 0, 0, 0) : 0);
        }
        public TextureUpload ApplyAsync(int x, int y, int width, int height)
        {
            ulong upload = ApplyBlock(x, y, width, height, out bool empty);
            return new TextureUpload(upload, empty);
        }
        private ulong ApplyBlock(int x, int y, int width, int height, out bool empty)
        {
            if (x < 0) { width += x; x = 0; }
            if (y < 0) { height += y; y = 0; }
            width = Math.Min(width, Width - x);
            height = Math.Min(height, Height - y);
            empty = width <= 0 || height <= 0;
            if (empty || !Engine.Attached) return 0;
            if (_rawOut) RawRows(true, y, height, x, width);
            return Engine.Api->texture_apply_block(Id, (uint)x, (uint)y, (uint)width, (uint)height);
        }
        public bool Resize(int width, int height, TextureFormat format)
        {
            RenderRun.CheckThread();
            ReleaseRaw();
            return Engine.Attached && Engine.Api->texture_resize(Id, (uint)width, (uint)height, (uint)format) != 0;
        }
        public bool Resize(int width, int height) => Resize(width, height, Format);

        public bool LoadImage(ReadOnlySpan<byte> encoded)
        {
            if (!Engine.Attached) return false;
            RenderRun.CheckThread();
            ReleaseRaw();
            fixed (byte* p = encoded) return Engine.Api->texture_load_image(Id, p, (ulong)encoded.Length) != 0;
        }

        /// <summary>A 2D .texture file with the packed CPU texels and sampler settings.</summary>
        public byte[] EncodeToTexture()
        {
            if (!Engine.Attached) return Array.Empty<byte>();
            void* data = null;
            ulong n = Engine.Api->texture_encode_file_snapshot(Id, &data);
            return NativeData.Take<byte>(data, n);
        }

        public byte[] EncodeToPng()
        {
            if (!Engine.Attached) return Array.Empty<byte>();
            void* data = null;
            ulong n = Engine.Api->texture_encode_png_snapshot(Id, &data);
            return NativeData.Take<byte>(data, n);
        }

        /// <summary>a block of a render texture into this texture at (dstX, dstY), rows top-down</summary>
        public bool ReadPixels(RenderTexture source, int x, int y, int width, int height, int dstX = 0, int dstY = 0)
        {
            bool done = Engine.Attached && Engine.Api->texture_read_render(source.Id, (uint)x, (uint)y, (uint)width, (uint)height, Id, (uint)dstX, (uint)dstY) != 0;
            if (done && _rawOut) RawRows(false, dstY, height, dstX, width);
            return done;
        }

        /// <summary>a rect with a bottom-left origin of RenderTexture.Active, written with a bottom-left destination</summary>
        public bool ReadPixelsFromBottom(Rect rect, int dstX, int dstY)
        {
            var source = RenderTexture.Active ?? throw new InvalidOperationException("ReadPixels with no active render texture");
            int x = (int)rect.x, w = (int)rect.width, h = (int)rect.height, y = source.Height - (int)rect.y - h;
            return ReadPixels(source, x, y, w, h, dstX, Height - dstY - h);
        }

        private RuntimeTexture(ulong id, string name) : base(true) { Id = id; Name = name; }
#pragma warning disable JAGE0018  // once per new texture of a finished capture
        internal static RuntimeTexture Adopt(ulong id, string name) => Known.TryGetValue(id, out var t) && t is RuntimeTexture rt ? rt : (RuntimeTexture)(Known[id] = new RuntimeTexture(id, name));
#pragma warning restore JAGE0018

        public byte[] EncodeToJpg(int quality = 75)
        {
            if (!Engine.Attached) return Array.Empty<byte>();
            void* data = null;
            ulong n = Engine.Api->texture_encode_jpg_snapshot(Id, quality, &data);
            return NativeData.Take<byte>(data, n);
        }
    }

    /// <summary>A texture a camera or a UI panel draws into. The default uses four channels. Width and Height are in pixels.</summary>
    public sealed unsafe class RenderTexture : Texture
    {
        private static RenderTexture? _active;
        /// <summary>the render texture code reads from next (ReadPixels); null for none</summary>
        public static RenderTexture? Active
        {
            get { RenderRun.CheckThread(); return _active; }
            set { RenderRun.CheckThread(); _active = value; }
        }

        public TextureFormat Format => (TextureFormat)Info().format;

        public RenderTexture(int width, int height, string name = "render-texture") : this(width, height, TextureFormat.RGBAFloat, name) { }

        /// <summary>Make a render target with the given channels. Resize and Release preserve the format.</summary>
        public RenderTexture(int width, int height, TextureFormat format, string name = "render-texture") : base(true)
        {
            Name = name;
            using var n = new Utf8(name, stackalloc byte[64]);
            RenderRun.CheckThread();
            Id = Engine.Attached ? Engine.Api->render_texture_create_format(n.Ptr, n.Length, (uint)width, (uint)height, (uint)format) : 0;
            if (Id != 0) Known[Id] = this;
        }

        public static new RenderTexture? Of(ulong id) => Texture.Of(id) as RenderTexture;

        public override void Destroy()
        {
            RenderRun.CheckThread();
            if (Active == this) Active = null;
            base.Destroy();
        }

        public bool Resize(int width, int height) => Engine.Attached && Id != 0 && width > 0 && height > 0 && Engine.Api->render_texture_resize(Id, (uint)width, (uint)height) != 0;
        public bool Release()
        {
            if (Active == this) Active = null;
            return Engine.Attached && Id != 0 && Engine.Api->render_texture_release(Id) != 0;
        }
        public new int Width { get => base.Width; set { if (value > 0 && value != base.Width) Resize(value, Math.Max(1, base.Height)); } }
        public new int Height { get => base.Height; set { if (value > 0 && value != base.Height) Resize(Math.Max(1, base.Width), value); } }
    }

    /// <summary>A shader by its library name, Universal Render Pipeline alias or project graph menu name. Repeated finds return the same object.</summary>
    public sealed unsafe class Shader
    {
        private static readonly Dictionary<string, Shader> _runByName = new(StringComparer.Ordinal);
        private static Dictionary<string, Shader> ByName => RenderRun.Table(_runByName);
        public string Name { get; }
        private Shader(string name) { Name = name; }

        /// <summary>Find a library shader, a Universal Render Pipeline name or a project graph by its case-sensitive menu path and name, for example "Surfaces/Clay" or "Clay" for an empty path. A miss returns null and warns once per name per run. In a build with settings.build.include_shaders, list the graph file relative to assets/ if no material uses it.</summary>
        public static Shader? Find(string name)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(name)) return null;
            using var n = new Utf8(name, stackalloc byte[128]);
            int capacity = Math.Max(256, checked((int)n.Length + 1));
            Span<byte> bytes = capacity <= 256 ? stackalloc byte[256] : new byte[capacity];
            bytes.Clear();
            fixed (byte* o = bytes)
                if (Engine.Api->shader_find(n.Ptr, n.Length, o, (uint)capacity - 1) == 0) return null;
            string known = System.Text.Encoding.UTF8.GetString(bytes[..bytes.IndexOf((byte)0)]);
            if (!ByName.TryGetValue(known, out var s)) ByName[known] = s = new Shader(known);
            return s;
        }

        /// <summary>the shader compiles for this machine's graphics API</summary>
        public bool IsSupported => Error == null;
        public bool HasError => Error != null;
        public string? Error
        {
            get
            {
                using var n = new Utf8(Name, stackalloc byte[128]);
                byte* o = stackalloc byte[1024];
                new Span<byte>(o, 1024).Clear();
                return Engine.Attached && Engine.Api->shader_error(n.Ptr, n.Length, o, 1023) != 0 ? System.Text.Encoding.UTF8.GetString(o, StrLen(o)) : null;
            }
        }

        private static int StrLen(byte* p) { int i = 0; while (p[i] != 0) ++i; return i; }
        public override string ToString() => Name;
    }

    public enum StencilCompare : byte { Disabled = 0, Never = 1, Less = 2, Equal = 3, LessEqual = 4, Greater = 5, NotEqual = 6, GreaterEqual = 7, Always = 8 }
    public enum StencilOp : byte { Keep = 0, Zero = 1, Replace = 2, IncClamp = 3, DecClamp = 4, Invert = 5, IncWrap = 6, DecWrap = 7 }
    /// <summary>What a material gives the temporal anti-aliasing: Auto is Surface when opaque or cut out and Reactive when blended.</summary>
    public enum TemporalResponse : byte { Auto = 0, Surface = 1, Reactive = 2, None = 4, SurfaceReactive = 5 }

    /// <summary>What the rain leaves on a material (chapter 38, "Wet ground and puddles"): nothing, its film, or the film and puddles.</summary>
    public enum RainWetness : byte { None = 0, Film = 1, Full = 2 }

    /// <summary>What the last frame drew a material with: nothing of it was drawn, its own programs, one of them could not be made, or one is still being made and a plain surface or nothing stands for it.</summary>
    public enum MaterialPrograms : byte { NotDrawn = 0, Made = 1, Failed = 2, Making = 3 }

    /// <summary>A material: a runtime material of a library shader (or a copy), or an asset material by id.</summary>
    [JsonConverter(typeof(AssetJsonConverter<Material>))]
    public sealed unsafe class Material : IAssetBacked<Material>
    {
        private static readonly Dictionary<ulong, Material> _runKnown = new();
        private static Dictionary<ulong, Material> Known => RenderRun.Table(_runKnown);
        internal static void ForgetRun() => Known.Clear();
        public ulong Id { get; private set; }
        private string _name = "";
        public string Name
        {
            get => _name;
            set
            {
                _name = value ?? "";
                if (_runtime && Id != 0 && Engine.Attached)
                {
                    using var n = new Utf8(_name, stackalloc byte[128]);
                    Engine.Api->render_set_object_name(Id, n.Ptr, n.Length);
                }
            }
        }
        private readonly bool _runtime;

        /// <summary>a runtime material of a library shader; new Lit-family, particle and decal materials start matte (_Smoothness 0.15)</summary>
        public Material(string shader = "Lit")
        {
            using var s = new Utf8(shader, stackalloc byte[64]);
            RenderRun.CheckThread();
            Id = Engine.Attached ? Engine.Api->material_create(s.Ptr, s.Length, 0) : 0;
            _runtime = true;
            if (Id != 0) Known[Id] = this;
        }

        /// <summary>Create a material with the shader's defaults. For a graph use Shader.Find("Surfaces/Clay") with its menu path and name, or Shader.Find("Clay") when the path is empty. With settings.build.include_shaders, include a script-only graph by its file path relative to assets/.</summary>
        public Material(Shader shader) : this(shader.Name) { }

        /// <summary>The shader by its library or graph menu name, or null if unavailable.</summary>
        public Shader? Shader
        {
            get
            {
                if (!Engine.Attached || Id == 0) return null;
                byte* o = stackalloc byte[256];
                uint n = Engine.Api->material_shader(Id, o, 256);
                if (n == 0) return null;
                if (n <= 256) return Rendering.Shader.Find(System.Text.Encoding.UTF8.GetString(o, (int)n));
                byte[] bytes = new byte[n];
                fixed (byte* full = bytes)
                    if (Engine.Api->material_shader(Id, full, n) != n) return null;
                return Rendering.Shader.Find(System.Text.Encoding.UTF8.GetString(bytes));
            }
        }

        /// <summary>What the last frame drew this material with, over all that shows it the one furthest behind. A first start makes programs while the game runs: a game that covers a view until its sea is there asks this in each frame. Presentation only; NotDrawn without a graphics device.</summary>
        public MaterialPrograms Programs => Engine.Attached && Id != 0 ? (MaterialPrograms)Engine.Api->material_programs(Id) : MaterialPrograms.NotDrawn;

        /// <summary>a runtime copy of another material (a runtime one or an asset the renderer has loaded)</summary>
        public Material(Material source)
        {
            RenderRun.CheckThread();
            Id = Engine.Attached ? Engine.Api->material_create(null, 0, source.Id) : 0;
            Name = source.Name;
            _runtime = true;
            if (Id != 0) Known[Id] = this;
        }

        private Material(ulong id, bool runtime) { Id = id; _runtime = runtime; }

        /// <summary>an asset material is bound with the renderer on first reference, so renderers and copies draw it</summary>
        public static Material? Of(ulong id)
        {
            if (id == 0) return null;
            if (Known.TryGetValue(id, out var m)) return m;
            if (Engine.Attached) Engine.Api->material_asset_bind(id);
            return Known[id] = new Material(id, false) { Name = Assets.Name(new AssetRef { id = id }) };
        }
        public static Material? FromAsset(AssetRef asset) => Of(asset.id);
        public AssetRef AssetId => new() { id = Id };
        internal static Material Adopt(ulong id) => Known.TryGetValue(id, out var m) ? m : Known[id] = new Material(id, true);

        private bool Set(uint kind, string name, float* v)
        {
            if (!Engine.Attached) return false;
            using var n = new Utf8(name, stackalloc byte[64]);
            return Engine.Api->material_set(Id, kind, n.Ptr, n.Length, v) != 0;
        }
        private bool Get(uint kind, string name, float* v)
        {
            if (!Engine.Attached) return false;
            using var n = new Utf8(name, stackalloc byte[64]);
            return Engine.Api->material_get(Id, kind, n.Ptr, n.Length, v) != 0;
        }

        public void SetFloat(string name, float value) => Set(Abi.JAGE_MATERIAL_FLOAT, name, &value);
        public void SetInt(string name, int value) => SetFloat(name, value);
        public void SetColor(string name, Color c) => Set(Abi.JAGE_MATERIAL_COLOR, name, (float*)&c);
        public void SetVector(string name, Vec4 v) => Set(Abi.JAGE_MATERIAL_VECTOR, name, (float*)&v);
        public float GetFloat(string name) { float v = 0; Get(Abi.JAGE_MATERIAL_FLOAT, name, &v); return v; }
        public Color GetColor(string name) { Color c = default; Get(Abi.JAGE_MATERIAL_COLOR, name, (float*)&c); return c; }
        public Vec4 GetVector(string name) { Vec4 v = default; Get(Abi.JAGE_MATERIAL_VECTOR, name, (float*)&v); return v; }

        public bool HasProperty(string name)
        {
            Vec4 v;
            return Get(Abi.JAGE_MATERIAL_FLOAT, name, (float*)&v) || Get(Abi.JAGE_MATERIAL_COLOR, name, (float*)&v) || Get(Abi.JAGE_MATERIAL_VECTOR, name, (float*)&v);
        }

        public void SetTexture(string slot, Texture? texture)
        {
            if (!Engine.Attached) return;
            using var n = new Utf8(slot, stackalloc byte[64]);
            Engine.Api->material_set_texture(Id, n.Ptr, n.Length, texture?.Id ?? 0);
        }

        private int Keyword(string keyword, int on)
        {
            if (!Engine.Attached) return 0;
            using var n = new Utf8(keyword, stackalloc byte[64]);
            return Engine.Api->material_keyword(Id, n.Ptr, n.Length, on);
        }
        public void EnableKeyword(string keyword) => Keyword(keyword, 1);
        public void DisableKeyword(string keyword) => Keyword(keyword, 0);
        public bool IsKeywordEnabled(string keyword) => Keyword(keyword, -1) != 0;
        public int RenderQueue { get => Engine.Attached ? Engine.Api->material_get_queue(Id) : 2000; set { if (Engine.Attached) Engine.Api->material_set_queue(Id, value); } }
        public TemporalResponse TemporalResponse { get => (TemporalResponse)(int)GetFloat("temporal_response"); set => SetInt("temporal_response", (int)value); }
        /// <summary>0 to 1: scales the reactive value the material's fragments write under the temporal anti-aliasing; 1 when unknown.</summary>
        public float ReactiveScale { get { float v = 1.0f; return Get(Abi.JAGE_MATERIAL_FLOAT, "reactive_scale", &v) ? v : 1.0f; } set => SetFloat("reactive_scale", value); }
        /// <summary>Whether the world's Snow lies on the material (chapter 38, "Lying snow"); true when unknown.</summary>
        public bool LyingSnow { get { float v = 1.0f; return !Get(Abi.JAGE_MATERIAL_FLOAT, "lying_snow", &v) || v != 0.0f; } set => SetFloat("lying_snow", value ? 1.0f : 0.0f); }
        /// <summary>What the rain leaves on the material where the world has a Wetness; Full when unknown.</summary>
        public RainWetness RainWetness { get { float v = 2.0f; return Get(Abi.JAGE_MATERIAL_FLOAT, "rain_wetness", &v) ? (RainWetness)(int)v : RainWetness.Full; } set => SetInt("rain_wetness", (int)value); }
        public StencilCompare StencilCompare { get => (StencilCompare)(int)GetFloat("stencil_compare"); set => SetInt("stencil_compare", (int)value); }
        public byte StencilRef { get => (byte)(int)GetFloat("stencil_ref"); set => SetInt("stencil_ref", value); }
        public byte StencilReadMask { get => (byte)(int)GetFloat("stencil_read_mask"); set => SetInt("stencil_read_mask", value); }
        public byte StencilWriteMask { get => (byte)(int)GetFloat("stencil_write_mask"); set => SetInt("stencil_write_mask", value); }
        public StencilOp StencilPass { get => (StencilOp)(int)GetFloat("stencil_pass"); set => SetInt("stencil_pass", (int)value); }
        public StencilOp StencilFail { get => (StencilOp)(int)GetFloat("stencil_fail"); set => SetInt("stencil_fail", (int)value); }
        public StencilOp StencilDepthFail { get => (StencilOp)(int)GetFloat("stencil_depth_fail"); set => SetInt("stencil_depth_fail", (int)value); }
        public float FogMax { get { float v = 1.0f; return Get(Abi.JAGE_MATERIAL_FLOAT, "fog_max", &v) ? v : 1.0f; } set => SetFloat("fog_max", value); }
        public bool SetString(string name, string value)
        {
            if (!Engine.Attached) return false;
            using var n = new Utf8(name, stackalloc byte[64]);
            using var v = new Utf8(value ?? string.Empty, stackalloc byte[128]);
            return Engine.Api->material_set_string(Id, n.Ptr, n.Length, v.Ptr, v.Length) != 0;
        }
        public string GetString(string name)
        {
            if (!Engine.Attached) return string.Empty;
            using var n = new Utf8(name, stackalloc byte[64]);
            byte* buf = stackalloc byte[256];
            uint len = Engine.Api->material_get_string(Id, n.Ptr, n.Length, buf, 256);
            if (len == 0) return string.Empty;
            if (len <= 256) return System.Text.Encoding.UTF8.GetString(buf, (int)len);
            var wide = new byte[len];
            fixed (byte* p = wide) { Engine.Api->material_get_string(Id, n.Ptr, n.Length, p, len); }
            return System.Text.Encoding.UTF8.GetString(wide);
        }
        public bool Skin { get => GetFloat("skin") != 0.0f; set => SetFloat("skin", value ? 1.0f : 0.0f); }
        public string DiffusionProfile { get => GetString("diffusion_profile"); set => SetString("diffusion_profile", value); }
        public string ThicknessMap { get => GetString("thickness_map"); set => SetString("thickness_map", value); }
        public float SkinLobeSharp { get { float v = 0.75f; return Get(Abi.JAGE_MATERIAL_FLOAT, "skin_lobe_sharp", &v) ? v : 0.75f; } set => SetFloat("skin_lobe_sharp", value); }
        public float SkinLobeBroad { get { float v = 1.25f; return Get(Abi.JAGE_MATERIAL_FLOAT, "skin_lobe_broad", &v) ? v : 1.25f; } set => SetFloat("skin_lobe_broad", value); }
        public float SkinLobeMix { get { float v = 0.15f; return Get(Abi.JAGE_MATERIAL_FLOAT, "skin_lobe_mix", &v) ? v : 0.15f; } set => SetFloat("skin_lobe_mix", value); }
        public static bool BindDiffusionProfile(string key, string json)
        {
            if (!Engine.Attached) return false;
            using var k = new Utf8(key, stackalloc byte[128]);
            using var j = new Utf8(json, stackalloc byte[512]);
            return Engine.Api->diffusion_profile_bind(k.Ptr, k.Length, j.Ptr, j.Length) != 0;
        }

        public void Destroy()
        {
            RenderRun.CheckThread();
            if (Id == 0) return;
            if (_runtime && Engine.Attached) Engine.Api->material_destroy(Id);
            Known.Remove(Id);
            Id = 0;
        }
    }

    /// <summary>Global shader vectors every material reads (Shader.SetGlobalVector); names get stable ids.</summary>
    public static unsafe class ShaderGlobals
    {
        private static readonly Dictionary<string, int> _runIds = new(StringComparer.Ordinal);
        private static Dictionary<string, int> Ids => RenderRun.Table(_runIds);
        private static readonly List<string> _runNames = new();
        private static List<string> Names => RenderRun.Table(_runNames);
        // what this process set, read back
        private static readonly Dictionary<string, Vec4> _runVectors = new(StringComparer.Ordinal);
        private static Dictionary<string, Vec4> Vectors => RenderRun.Table(_runVectors);
        private static readonly Dictionary<string, Vec4[]> _runArrays = new(StringComparer.Ordinal);
        private static Dictionary<string, Vec4[]> Arrays => RenderRun.Table(_runArrays);
        private static readonly Dictionary<string, Texture?> _runTextures = new(StringComparer.Ordinal);
        private static Dictionary<string, Texture?> Textures => RenderRun.Table(_runTextures);
        internal static void ForgetRun() { Vectors.Clear(); Arrays.Clear(); Textures.Clear(); }

        public static Vec4 GetVector(string name) => Vectors.TryGetValue(name, out var v) ? v : default;
        public static Vec4 GetVector(int id) => GetVector(Names[id]);
        public static float GetFloat(string name) => GetVector(name).x;
        public static float GetFloat(int id) => GetVector(Names[id]).x;
        public static Vec4[] GetVectorArray(string name) => Arrays.TryGetValue(name, out var a) ? (Vec4[])a.Clone() : Array.Empty<Vec4>();
        public static Vec4[] GetVectorArray(int id) => GetVectorArray(Names[id]);
        public static Texture? GetTexture(string name) => Textures.TryGetValue(name, out var t) ? t : null;
        public static Texture? GetTexture(int id) => GetTexture(Names[id]);

        public static int Id(string name)
        {
            if (Ids.TryGetValue(name, out int id)) return id;
            Names.Add(name);
            return Ids[name] = Names.Count - 1;
        }

        public static void SetVector(string name, Vec4 v)
        {
            Vectors[name] = v;
            if (!Engine.Attached) return;
            using var n = new Utf8(name, stackalloc byte[64]);
            Engine.Api->render_set_global(n.Ptr, n.Length, (float*)&v);
        }

        public static void SetVector(int id, Vec4 v) => SetVector(Names[id], v);

        public static void SetVectorArray(string name, ReadOnlySpan<Vec4> values)
        {
            // the kept copy is written in place while its length stays: 0 bytes a call; GetVectorArray hands out a clone
            if (Arrays.TryGetValue(name, out var kept) && kept.Length == values.Length) values.CopyTo(kept);
            else Arrays[name] = values.ToArray();
            if (!Engine.Attached) return;
            using var n = new Utf8(name, stackalloc byte[64]);
            fixed (Vec4* p = values) Engine.Api->render_set_global_vectors(n.Ptr, n.Length, (float*)p, (uint)values.Length);
        }
        public static void SetVectorArray(int id, ReadOnlySpan<Vec4> values) => SetVectorArray(Names[id], values);
        public static void SetVectorArray(string name, Vec4[] values) => SetVectorArray(name, values.AsSpan());
        public static void SetVectorArray(int id, Vec4[] values) => SetVectorArray(Names[id], values.AsSpan());
        public static void SetVectorArray(string name, List<Vec4> values) => SetVectorArray(name, CollectionsMarshal.AsSpan(values));
        public static void SetVectorArray(int id, List<Vec4> values) => SetVectorArray(Names[id], CollectionsMarshal.AsSpan(values));

        public static void SetTexture(string name, Texture? texture)
        {
            Textures[name] = texture;
            if (!Engine.Attached) return;
            using var n = new Utf8(name, stackalloc byte[64]);
            Engine.Api->render_set_global_texture(n.Ptr, n.Length, texture?.Id ?? 0);
        }
        public static void SetTexture(int id, Texture? texture) => SetTexture(Names[id], texture);
        public static void SetFloat(string name, float f) => SetVector(name, new Vec4(f, 0, 0, 0));
        public static void SetFloat(int id, float f) => SetVector(Names[id], new Vec4(f, 0, 0, 0));
        internal static string Name(int id) => (uint)id < (uint)Names.Count ? Names[id] : "";
    }

    /// <summary>Passed to a camera event's handlers; the renderer records its frames itself.</summary>
    public readonly struct RenderContext { }

    /// <summary>The event raised after a camera rendered, through Cameras.Render at once and for the cameras a frame rendered by itself (the frame camera, the target cameras) at the start of the next frame's update.</summary>
    public static unsafe class CameraEvents
    {
        [CalledPerFrame] public static event Action<RenderContext, Entity>? EndCameraRendering;
        internal static void DropGameHandlers(AssemblyLoadContext? owner) => EndCameraRendering = GameHandlers.Drop(EndCameraRendering, owner);

        internal static void Raise(Entity camera) => GameHandlers.Invoke(EndCameraRendering, default, camera);

        // drains the engine's list once per frame; ids rendered before anyone listened are dropped
        internal static void Poll()
        {
            if (!Engine.Attached) return;
            ulong* ids = stackalloc ulong[64];
            uint n;
            do
            {
                n = Engine.Api->camera_rendered(ids, 64);
                for (uint i = 0; i < n; ++i) Raise(new Entity(ids[i]));
            } while (n == 64);
        }
    }

    /// <summary>The texels of one readback, rows bottom-up.</summary>
    public readonly unsafe struct ReadbackRequest
    {
        private readonly byte[]? _data;
        internal ReadbackRequest(byte[]? data, int width, int height) { _data = data; Width = width; Height = height; }
        public bool HasError => _data == null;
        public bool Done => true;
        public int Width { get; }
        public int Height { get; }
        public NativeArray<T> GetData<T>() where T : unmanaged
        {
            if (_data == null) throw new InvalidOperationException("the readback failed");
            var a = new NativeArray<T>(_data.Length / sizeof(T), Allocator.Temp, false);
            _data.AsSpan(0, a.Length * sizeof(T)).CopyTo(MemoryMarshal.AsBytes(a.AsSpan()));
            return a;
        }
    }

    /// <summary>The renderer reads a texture back when asked and calls back at once, so the requests complete in the order they were made; RGBA8 with sRGB encoded colours.</summary>
    public static class Readback
    {
        private static readonly Dictionary<(int, int), RuntimeTexture> _runStaging = new();
        private static Dictionary<(int, int), RuntimeTexture> Staging => RenderRun.Table(_runStaging);
        internal static void ForgetRun() => Staging.Clear();

        public static ReadbackRequest Read(Texture source)
        {
            byte[]? data = null;
            int w = 0, h = 0;
            if (source is RenderTexture rt)
            {
                w = rt.Width; h = rt.Height;
                if (!Staging.TryGetValue((w, h), out var staging)) Staging[(w, h)] = staging = new RuntimeTexture(w, h, TextureFormat.RGBA8, false, false, "readback");
                if (staging.ReadPixels(rt, 0, 0, w, h)) data = MemoryMarshal.AsBytes(staging.GetPixels32BottomUp().AsSpan()).ToArray();
            }
            else if (source is RuntimeTexture t)
            {
                w = t.Width; h = t.Height;
                data = MemoryMarshal.AsBytes(t.GetPixels32BottomUp().AsSpan()).ToArray();
            }
            return new ReadbackRequest(data, w, h);
        }

        public static void Request(Texture source, int mip, TextureFormat format, [CalledInline] Action<ReadbackRequest> done) => done(Read(source));
        public static void Request(Texture source, [CalledInline] Action<ReadbackRequest> done) => done(Read(source));
        public static void WaitAllRequests() { }
    }

    /// <summary>RGBA8 texels, rows bottom-up, into a PNG.</summary>
    public static class Images
    {
        public static byte[] EncodePngBottomUp(ReadOnlySpan<byte> rgba, int width, int height)
        {
            var t = new RuntimeTexture(width, height, TextureFormat.RGBA8, false, false, "png");
            try
            {
                t.SetPixels32BottomUp(MemoryMarshal.Cast<byte, Color32>(rgba[..(width * height * 4)]));
                return t.EncodeToPng();
            }
            finally { t.Destroy(); }
        }
        public static NativeArray<byte> EncodePngBottomUp(NativeArray<byte> rgba, int width, int height) => new(EncodePngBottomUp(rgba.AsSpan(), width, height), Allocator.Temp);
        public static byte[] EncodePngBottomUp(byte[] rgba, int width, int height) => EncodePngBottomUp(rgba.AsSpan(), width, height);

        /// <summary>Bilinearly copies a runtime or render texture into a render texture.</summary>
        public static unsafe bool Blit(Texture source, RenderTexture destination) =>
            Engine.Attached && source != null && destination != null && Engine.Api->texture_blit(source.Id, destination.Id) != 0;

        /// <summary>Graphics.Blit with a material: its colour pass on a full-screen triangle into the destination, the source (null: none) as the material's _BlitTexture, _MainTex or _BaseMap; pass 0 or -1. A run without a renderer throws NotSupportedException.</summary>
        public static unsafe bool Blit(Texture? source, RenderTexture destination, Material material, int pass = 0)
        {
            ArgumentNullException.ThrowIfNull(destination);
            ArgumentNullException.ThrowIfNull(material);
            if (!Engine.Attached) return false;
            int drawn = Engine.Api->texture_blit_material(source?.Id ?? 0, destination.Id, material.Id, pass);
            if (drawn < 0) throw new NotSupportedException("Images.Blit with a material needs a renderer: this run has none bound");
            return drawn != 0;
        }

        /// <summary>One mesh with a material into the destination under a view-projection (JAGE's clip depth 0 to 1); clear first when given. A run without a renderer throws NotSupportedException.</summary>
        public static unsafe bool DrawMesh(RenderTexture destination, Mesh mesh, Material material, Mat4 matrix, Mat4 viewProjection, Color? clear = null, int submesh = 0)
        {
            ArgumentNullException.ThrowIfNull(destination);
            ArgumentNullException.ThrowIfNull(mesh);
            ArgumentNullException.ThrowIfNull(material);
            if (!Engine.Attached) return false;
            Color c = clear ?? default;
            float* rgba = stackalloc float[4] { c.r, c.g, c.b, c.a };
            int drawn = Engine.Api->texture_draw_mesh(destination.Id, mesh.Id, (uint)Math.Max(0, submesh), material.Id, (float*)&matrix, (float*)&viewProjection, clear.HasValue ? rgba : null);
            if (drawn < 0) throw new NotSupportedException("Images.DrawMesh needs a renderer: this run has none bound");
            return drawn != 0;
        }

        /// <summary>Requests the host's next presented frame (including screen panels) as an sRGB RGBA8 runtime texture; records the GPU copy asynchronously and completes 1 to a few frames later without waiting on play frames.</summary>
        public static unsafe ScreenCaptureRequest CaptureScreen() =>
            new(Engine.Attached ? Engine.Api->screen_capture_request() : 0, bytesOnly: false);

        /// <summary>Callback form of CaptureScreen(); invokes onComplete on presentation update once the GPU readback completes.</summary>
        public static void CaptureScreen([CalledPerEvent] Action<RuntimeTexture?> onComplete)
        {
            if (onComplete == null) return;
            ScreenCaptureRequest.Watch(CaptureScreen(), req => onComplete(req.Result));
        }

        /// <summary>Requests the host's next presented frame as top-down RGBA8 bytes without creating a GPU texture (used by Screen.Capture).</summary>
        public static unsafe ScreenCaptureRequest CaptureScreenBytes() =>
            new(Engine.Attached ? Engine.Api->screen_capture_request() : 0, bytesOnly: true);
    }

    /// <summary>Blend modes for GPU texture drawing on the render graph (manual chapter 15, "Drawing into textures").</summary>
    public enum TextureBlendMode : uint
    {
        Alpha = Abi.JAGE_TEXTURE_BLEND_ALPHA,
        Additive = Abi.JAGE_TEXTURE_BLEND_ADDITIVE,
        Erase = Abi.JAGE_TEXTURE_BLEND_ERASE,
        Max = Abi.JAGE_TEXTURE_BLEND_MAX,
        Multiply = Abi.JAGE_TEXTURE_BLEND_MULTIPLY,
        Replace = Abi.JAGE_TEXTURE_BLEND_REPLACE,
        /// <summary>Per channel the smaller of what lies there and what is painted: a height only ever goes down, and the same draw again
        /// changes nothing. Outside the shape, the mask or the tip nothing changes, a soft edge or a lower pressure starts at 1, and alpha stays.</summary>
        Min = Abi.JAGE_TEXTURE_BLEND_MIN,
    }

    /// <summary>Channel of a mask texture read during texture drawing.</summary>
    public enum TextureMaskChannel : uint
    {
        Alpha = Abi.JAGE_TEXTURE_MASK_ALPHA,
        Red = Abi.JAGE_TEXTURE_MASK_RED,
        Luma = Abi.JAGE_TEXTURE_MASK_LUMA,
        InvertedAlpha = Abi.JAGE_TEXTURE_MASK_INVERTED_ALPHA,
        InvertedRed = Abi.JAGE_TEXTURE_MASK_INVERTED_RED,
    }

    /// <summary>Pixel scissor rectangle (top-left origin) clipping a texture draw operation.</summary>
    public struct TextureClipRect
    {
        public int X, Y, Width, Height;
        public TextureClipRect(int x, int y, int width, int height) { X = x; Y = y; Width = width; Height = height; }
    }

    /// <summary>One point of a pen stroke with per-point radius (pixels) and pressure (0..1).</summary>
    public struct TextureStrokePoint
    {
        public Vec2 Position;
        public float Radius;
        public float Pressure;
        public TextureStrokePoint(Vec2 position, float radius, float pressure = 1f) { Position = position; Radius = radius; Pressure = pressure; }
    }

    /// <summary>Brush dab or tapered capsule stroke into a runtime or render texture.</summary>
    public struct TextureBrush
    {
        public Vec2 Start;
        public Vec2 End;
        public float RadiusStart;
        public float RadiusEnd;
        public float PressureStart;
        public float PressureEnd;
        public float Hardness;
        public float RotationRadians;
        public Color Color;
        public Texture? Tip;
        public TextureBlendMode Blend;
        public Texture? Mask;
        public TextureMaskChannel MaskChannel;
        public TextureClipRect? Clip;

        public TextureBrush(Vec2 start, Vec2 end, float radiusStart, float radiusEnd, Color color,
                            float pressureStart = 1f, float pressureEnd = 1f, float hardness = 1f,
                            TextureBlendMode blend = TextureBlendMode.Alpha, Texture? tip = null,
                            float rotationRadians = 0f, Texture? mask = null,
                            TextureMaskChannel maskChannel = TextureMaskChannel.Alpha, TextureClipRect? clip = null)
        {
            Start = start; End = end; RadiusStart = radiusStart; RadiusEnd = radiusEnd;
            PressureStart = pressureStart; PressureEnd = pressureEnd; Hardness = hardness;
            RotationRadians = rotationRadians; Color = color; Tip = tip; Blend = blend;
            Mask = mask; MaskChannel = maskChannel; Clip = clip;
        }
    }

    /// <summary>Textured stamp draw into a runtime or render texture.</summary>
    public struct TextureStamp
    {
        public Texture? Source;
        public Vec2 Center;
        public Vec2 Size;
        public float RotationRadians;
        public Rect UvRect;
        public Color Tint;
        public TextureBlendMode Blend;
        public Texture? Mask;
        public TextureMaskChannel MaskChannel;
        public TextureClipRect? Clip;

        public TextureStamp(Texture source, Vec2 center, Vec2 size, float rotationRadians = 0f,
                            Rect? uvRect = null, Color? tint = null,
                            TextureBlendMode blend = TextureBlendMode.Alpha, Texture? mask = null,
                            TextureMaskChannel maskChannel = TextureMaskChannel.Alpha, TextureClipRect? clip = null)
        {
            Source = source; Center = center; Size = size; RotationRadians = rotationRadians;
            UvRect = uvRect ?? new Rect(0f, 0f, 1f, 1f);
            Tint = tint ?? new Color(1f, 1f, 1f, 1f);
            Blend = blend; Mask = mask; MaskChannel = maskChannel; Clip = clip;
        }
    }

    /// <summary>One encoded draw op in a single-pass TextureDraw batch.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct TextureDrawOp
    {
        internal JageTextureDrawOp Native;

        private static void ApplyClip(ref JageTextureDrawOp n, TextureClipRect? clip)
        {
            if (clip.HasValue)
            {
                n.has_clip = 1;
                n.clip_x = clip.Value.X;
                n.clip_y = clip.Value.Y;
                n.clip_w = clip.Value.Width > 0 ? (uint)clip.Value.Width : 0u;
                n.clip_h = clip.Value.Height > 0 ? (uint)clip.Value.Height : 0u;
            }
        }

        public static TextureDrawOp Clear(Color color, Texture? mask = null,
                                          TextureMaskChannel maskChannel = TextureMaskChannel.Alpha,
                                          TextureClipRect? clip = null,
                                          TextureBlendMode blend = TextureBlendMode.Replace)
        {
            var n = new JageTextureDrawOp
            {
                kind = Abi.JAGE_TEXTURE_DRAW_CLEAR,
                blend = (uint)blend,
                mask_channel = (uint)maskChannel,
                mask_texture = mask != null ? mask.Id : 0UL,
                r = color.r, g = color.g, b = color.b, a = color.a,
            };
            ApplyClip(ref n, clip);
            return new TextureDrawOp { Native = n };
        }

        public static TextureDrawOp Brush(TextureBrush b)
        {
            var n = new JageTextureDrawOp
            {
                kind = Abi.JAGE_TEXTURE_DRAW_BRUSH,
                blend = (uint)b.Blend,
                mask_channel = (uint)b.MaskChannel,
                source_texture = b.Tip != null ? b.Tip.Id : 0UL,
                mask_texture = b.Mask != null ? b.Mask.Id : 0UL,
                r = b.Color.r, g = b.Color.g, b = b.Color.b, a = b.Color.a,
                x0 = b.Start.x, y0 = b.Start.y, x1 = b.End.x, y1 = b.End.y,
                p0 = b.RadiusStart, p1 = b.RadiusEnd, p2 = b.PressureStart, p3 = b.PressureEnd,
                hardness = b.Hardness,
                rotation = b.RotationRadians,
            };
            ApplyClip(ref n, b.Clip);
            return new TextureDrawOp { Native = n };
        }

        public static TextureDrawOp Stamp(TextureStamp s)
        {
            bool defaultUv = s.UvRect.width == 0f && s.UvRect.height == 0f;
            var n = new JageTextureDrawOp
            {
                kind = Abi.JAGE_TEXTURE_DRAW_STAMP,
                blend = (uint)s.Blend,
                mask_channel = (uint)s.MaskChannel,
                source_texture = s.Source != null ? s.Source.Id : 0UL,
                mask_texture = s.Mask != null ? s.Mask.Id : 0UL,
                r = s.Tint.r, g = s.Tint.g, b = s.Tint.b, a = s.Tint.a,
                x0 = s.Center.x, y0 = s.Center.y, x1 = s.Size.x, y1 = s.Size.y,
                p0 = defaultUv ? 0f : s.UvRect.x,
                p1 = defaultUv ? 0f : s.UvRect.y,
                p2 = defaultUv ? 1f : s.UvRect.width,
                p3 = defaultUv ? 1f : s.UvRect.height,
                rotation = s.RotationRadians,
            };
            ApplyClip(ref n, s.Clip);
            return new TextureDrawOp { Native = n };
        }
    }

    /// <summary>Draw into a runtime or render texture on the render graph (brush strokes, stamps, clear, blend, mask, clip).</summary>
    public static unsafe class TextureDraw
    {
        public static bool Draw(Texture target, ReadOnlySpan<TextureDrawOp> ops)
        {
            if (!Engine.Attached || target == null || target.Id == 0) return false;
            if (ops.IsEmpty) return Engine.Api->texture_draw(target.Id, null, 0) != 0;
            fixed (TextureDrawOp* p = ops)
                return Engine.Api->texture_draw(target.Id, (JageTextureDrawOp*)p, (uint)ops.Length) != 0;
        }

        public static bool Clear(Texture target, Color color, Texture? mask = null,
                                 TextureMaskChannel maskChannel = TextureMaskChannel.Alpha,
                                 TextureClipRect? clip = null, TextureBlendMode blend = TextureBlendMode.Replace)
        {
            var op = TextureDrawOp.Clear(color, mask, maskChannel, clip, blend);
            return Draw(target, MemoryMarshal.CreateReadOnlySpan(ref op, 1));
        }

        public static bool Brush(Texture target, TextureBrush brush)
        {
            var op = TextureDrawOp.Brush(brush);
            return Draw(target, MemoryMarshal.CreateReadOnlySpan(ref op, 1));
        }

        public static bool Stroke(Texture target, ReadOnlySpan<TextureStrokePoint> points, Color color,
                                  float hardness = 1f, TextureBlendMode blend = TextureBlendMode.Alpha,
                                  Texture? tip = null, float rotationRadians = 0f, Texture? mask = null,
                                  TextureMaskChannel maskChannel = TextureMaskChannel.Alpha,
                                  TextureClipRect? clip = null)
        {
            if (target == null || target.Id == 0) return false;
            if (points.IsEmpty) return true;
            if (points.Length == 1)
            {
                var p = points[0];
                return Brush(target, new TextureBrush(p.Position, p.Position, p.Radius, p.Radius, color, p.Pressure, p.Pressure, hardness, blend, tip, rotationRadians, mask, maskChannel, clip));
            }
            int segs = points.Length - 1;
            var rented = System.Buffers.ArrayPool<TextureDrawOp>.Shared.Rent(segs);
            try
            {
                for (int i = 0; i < segs; ++i)
                {
                    var a = points[i];
                    var b = points[i + 1];
                    rented[i] = TextureDrawOp.Brush(new TextureBrush(a.Position, b.Position, a.Radius, b.Radius, color, a.Pressure, b.Pressure, hardness, blend, tip, rotationRadians, mask, maskChannel, clip));
                }
                return Draw(target, rented.AsSpan(0, segs));
            }
            finally { System.Buffers.ArrayPool<TextureDrawOp>.Shared.Return(rented); }
        }

        public static bool Stamp(Texture target, TextureStamp stamp)
        {
            var op = TextureDrawOp.Stamp(stamp);
            return Draw(target, MemoryMarshal.CreateReadOnlySpan(ref op, 1));
        }

        /// <summary>Copies GPU-drawn pixels of a RuntimeTexture back into its CPU pixel buffer (unpremultiplied).</summary>
        public static bool ReadBack(RuntimeTexture target) =>
            Engine.Attached && target != null && target.Id != 0 && Engine.Api->texture_readback(target.Id) != 0;

        /// <summary>Queues an asynchronous read-back of the whole RuntimeTexture as top-down unpremultiplied RGBA8 bytes without waiting on the GPU.</summary>
        public static TextureReadbackRequest RequestReadBack(RuntimeTexture target, [CalledPerEvent] Action<TextureReadbackRequest>? callback = null)
        {
            ulong id = Engine.Attached && target != null && target.Id != 0
                ? Engine.Api->texture_readback_request(target.Id, 0, 0, 0, 0)
                : 0;
            var req = new TextureReadbackRequest(id);
            TextureReadbackRequest.Watch(req, callback);
            return req;
        }

        /// <summary>Queues an asynchronous read-back of a top-down texel rect of a RuntimeTexture as unpremultiplied RGBA8 bytes without waiting on the GPU.</summary>
        public static TextureReadbackRequest RequestReadBack(RuntimeTexture target, int x, int y, int width, int height, [CalledPerEvent] Action<TextureReadbackRequest>? callback = null)
        {
            // Explicit rect overload with (0, 0, 0, 0) must be refused instead of selecting the whole-texture sentinel.
            int rw = (x == 0 && y == 0 && width == 0 && height == 0) ? -1 : width;
            int rh = (x == 0 && y == 0 && width == 0 && height == 0) ? -1 : height;
            ulong id = Engine.Attached && target != null && target.Id != 0
                ? Engine.Api->texture_readback_request(target.Id, x, y, rw, rh)
                : 0;
            var req = new TextureReadbackRequest(id);
            TextureReadbackRequest.Watch(req, callback);
            return req;
        }
    }

    public readonly struct TextureReadbackAwaiter : INotifyCompletion
    {
        private readonly TextureReadbackRequest _req;
        internal TextureReadbackAwaiter(TextureReadbackRequest req) { _req = req; }
        public bool IsCompleted => _req.IsDone;
        public void OnCompleted([CalledPerEvent] Action continuation) => TextureReadbackRequest.WatchContinuation(_req, continuation);
        public TextureReadbackRequest GetResult() => _req;
    }

    /// <summary>Asynchronous handle for a RuntimeTexture read-back queued through TextureDraw.RequestReadBack().</summary>
    public sealed unsafe class TextureReadbackRequest : IFrameWait
    {
        private static readonly List<(TextureReadbackRequest Request, Action<TextureReadbackRequest>? Callback, Action? Continuation)> _runPendingCallbacks = new();
        private static List<(TextureReadbackRequest Request, Action<TextureReadbackRequest>? Callback, Action? Continuation)> PendingCallbacks => RenderRun.Table(_runPendingCallbacks);
        private ulong request;
        private byte[]? bytes;
        private int width, height;
        private bool done;
        private bool failed;

        internal TextureReadbackRequest(ulong id)
        {
            request = id;
            if (id == 0) { done = true; failed = true; }
        }

        public bool IsDone
        {
            get
            {
                if (done) return true;
                if (!Engine.Attached || request == 0) { done = true; failed = true; return true; }
                uint w = 0, h = 0;
                void* data = null;
                ulong count = 0;
                int state = Engine.Api->texture_readback_poll(request, &w, &h, &data, &count);
                if (state == 0) return false;
                request = 0;
                done = true;
                if (state > 0 && data != null && count > 0)
                {
                    width = (int)w;
                    height = (int)h;
                    bytes = NativeData.Take<byte>(data, (uint)count);
                }
                else
                {
                    if (data != null) Engine.Api->memory_free(data);
                    failed = true;
                }
                return true;
            }
        }

        public bool HasError => IsDone && failed;
        public byte[]? Bytes => IsDone ? bytes : null;
        public int Width => IsDone ? width : 0;
        public int Height => IsDone ? height : 0;
        public TextureReadbackAwaiter GetAwaiter() => new(this);

        internal static void Watch(TextureReadbackRequest req, Action<TextureReadbackRequest>? callback)
        {
            if (callback == null) return;
            if (req.IsDone) { callback(req); return; }
            PendingCallbacks.Add((req, callback, null));
        }

        internal static void WatchContinuation(TextureReadbackRequest req, Action? continuation)
        {
            if (continuation == null) return;
            if (req.IsDone) { continuation(); return; }
            PendingCallbacks.Add((req, null, continuation));
        }

        internal static void ForgetCallbacks(AssemblyLoadContext? owner) =>
            PendingCallbacks.RemoveAll(p => owner == null || (p.Callback != null && GameHandlers.Owns(owner, p.Callback)) || (p.Continuation != null && GameHandlers.Owns(owner, p.Continuation)));

        internal static void PumpCallbacks()
        {
            if (PendingCallbacks.Count == 0) return;
            List<(TextureReadbackRequest Request, Action<TextureReadbackRequest>? Callback, Action? Continuation)>? ready = null;
            for (int i = 0; i < PendingCallbacks.Count;)
            {
                if (PendingCallbacks[i].Request.IsDone)
                {
#pragma warning disable JAGE0018  // Snapshot completed requests before invoking their callbacks.
                    ready ??= new List<(TextureReadbackRequest, Action<TextureReadbackRequest>?, Action?)>();
#pragma warning restore JAGE0018
                    ready.Add(PendingCallbacks[i]);
                    PendingCallbacks.RemoveAt(i);
                }
                else
                {
                    ++i;
                }
            }
            if (ready != null)
            {
                for (int i = 0; i < ready.Count; ++i)
                {
                    GameHandlers.Invoke(ready[i].Callback, ready[i].Request);
                    GameHandlers.Invoke(ready[i].Continuation);
                }
            }
        }
    }

    /// <summary>Queues multiple clear, brush, stroke and stamp ops and submits them in one render-graph pass.</summary>
    public sealed class TextureDrawBatch
    {
        private readonly List<TextureDrawOp> _ops = new();
        public int Count => _ops.Count;
        public void Reset() => _ops.Clear();
        public TextureDrawBatch Clear(Color color, Texture? mask = null, TextureMaskChannel maskChannel = TextureMaskChannel.Alpha, TextureClipRect? clip = null, TextureBlendMode blend = TextureBlendMode.Replace)
        {
            _ops.Add(TextureDrawOp.Clear(color, mask, maskChannel, clip, blend));
            return this;
        }
        public TextureDrawBatch Brush(TextureBrush brush) { _ops.Add(TextureDrawOp.Brush(brush)); return this; }
        public TextureDrawBatch Stroke(ReadOnlySpan<TextureStrokePoint> points, Color color, float hardness = 1f, TextureBlendMode blend = TextureBlendMode.Alpha, Texture? tip = null, float rotationRadians = 0f, Texture? mask = null, TextureMaskChannel maskChannel = TextureMaskChannel.Alpha, TextureClipRect? clip = null)
        {
            if (points.Length == 1)
            {
                var p = points[0];
                _ops.Add(TextureDrawOp.Brush(new TextureBrush(p.Position, p.Position, p.Radius, p.Radius, color, p.Pressure, p.Pressure, hardness, blend, tip, rotationRadians, mask, maskChannel, clip)));
            }
            else
            {
                for (int i = 0; i + 1 < points.Length; ++i)
                {
                    var a = points[i]; var b = points[i + 1];
                    _ops.Add(TextureDrawOp.Brush(new TextureBrush(a.Position, b.Position, a.Radius, b.Radius, color, a.Pressure, b.Pressure, hardness, blend, tip, rotationRadians, mask, maskChannel, clip)));
                }
            }
            return this;
        }
        public TextureDrawBatch Stamp(TextureStamp stamp) { _ops.Add(TextureDrawOp.Stamp(stamp)); return this; }
        public bool Flush(Texture target)
        {
            bool ok = TextureDraw.Draw(target, CollectionsMarshal.AsSpan(_ops));
            _ops.Clear();
            return ok;
        }
    }

    /// <summary>An upload RuntimeTexture.ApplyAsync staged: done once the GPU copy of its texels has completed, which a frame start reads.</summary>
    public sealed unsafe class TextureUpload : IFrameWait
    {
        private readonly ulong _upload;
        private bool _done, _failed;
        internal TextureUpload(ulong upload, bool empty = false) { _upload = upload; _done = upload == 0; _failed = upload == 0 && !empty; }
        /// <summary>The GPU did not take the texels: an unknown texture, no engine, a submit the graphics device refused or a device lost before the copy completed; read once IsDone. A block clipped to nothing is done without an error. After an error the texels are still on the CPU: Apply(x, y, width, height) stages them again.</summary>
        public bool HasError => IsDone && _failed;
        public bool IsDone
        {
            get
            {
                if (_done) return true;
                int state = Engine.Attached ? Engine.Api->texture_upload_done(_upload) : -1;
                _done = state != 0;
                _failed = state < 0;
                return _done;
            }
        }
    }

    /// <summary>Asynchronous handle for a presented-frame capture requested through Screen.Capture() or Images.CaptureScreen().</summary>
    public sealed unsafe class ScreenCaptureRequest : IFrameWait
    {
        private static readonly List<(ScreenCaptureRequest Request, Action<ScreenCaptureRequest> Callback)> _runPendingCallbacks = new();
        private static List<(ScreenCaptureRequest Request, Action<ScreenCaptureRequest> Callback)> PendingCallbacks => RenderRun.Table(_runPendingCallbacks);
        private readonly bool _bytesOnly;
        private ulong request;
        private RuntimeTexture? result;
        private byte[]? bytes;
        private int width, height;
        private bool done;
        private bool failed;

        internal ScreenCaptureRequest(ulong id, bool bytesOnly = false)
        {
            _bytesOnly = bytesOnly;
            request = id;
            if (id == 0) { done = true; failed = true; }
        }

        public bool IsDone
        {
            get
            {
                if (done) return true;
                if (!Engine.Attached || request == 0) { done = true; failed = true; return true; }
                if (_bytesOnly)
                {
                    uint w = 0, h = 0;
                    void* data = null;
                    ulong count = 0;
                    int state = Engine.Api->screen_capture_poll_bytes_snapshot(request, &w, &h, &data, &count);
                    if (state == 0) return false;
                    request = 0;
                    done = true;
                    if (state > 0 && data != null && count > 0)
                    {
                        width = (int)w;
                        height = (int)h;
                        bytes = NativeData.Take<byte>(data, (uint)count);
                    }
                    else
                    {
                        if (data != null) Engine.Api->memory_free(data);
                        failed = true;
                    }
                    return true;
                }
                ulong tex = 0;
                int tstate = Engine.Api->screen_capture_poll(request, &tex);
                if (tstate == 0) return false;
                request = 0;
                done = true;
                if (tstate > 0 && tex != 0)
                {
                    result = RuntimeTexture.Adopt(tex, "screen-capture");
                    width = result.Width;
                    height = result.Height;
                }
                else
                {
                    failed = true;
                }
                return true;
            }
        }

        public bool HasError => IsDone && failed;
        public RuntimeTexture? Result => IsDone ? result : null;
        public byte[]? Bytes => IsDone ? bytes : null;
        public int Width => IsDone ? width : 0;
        public int Height => IsDone ? height : 0;

        internal static void Watch(ScreenCaptureRequest req, Action<ScreenCaptureRequest>? callback)
        {
            if (callback == null) return;
            if (req.IsDone) { callback(req); return; }
            PendingCallbacks.Add((req, callback));
        }

        internal static void ForgetCallbacks(AssemblyLoadContext? owner) => PendingCallbacks.RemoveAll(p => owner == null || GameHandlers.Owns(owner, p.Callback));

        internal static void PumpCallbacks()
        {
            if (PendingCallbacks.Count == 0) return;
            List<(ScreenCaptureRequest Request, Action<ScreenCaptureRequest> Callback)>? ready = null;
            for (int i = 0; i < PendingCallbacks.Count;)
            {
                if (PendingCallbacks[i].Request.IsDone)
                {
#pragma warning disable JAGE0018  // only when a capture finished
                    ready ??= new List<(ScreenCaptureRequest, Action<ScreenCaptureRequest>)>();
#pragma warning restore JAGE0018
                    ready.Add(PendingCallbacks[i]);
                    PendingCallbacks.RemoveAt(i);
                }
                else
                {
                    ++i;
                }
            }
            if (ready != null)
            {
                for (int i = 0; i < ready.Count; ++i) ready[i].Callback(ready[i].Request);
            }
        }
    }

    /// <summary>The primary levels selected for a group or mesh. A value of -1 means no level.</summary>
    public readonly struct LodChoice
    {
        public readonly int Wanted, Drawn;
        internal LodChoice(ulong pair)
        {
            Wanted = (int)(uint)pair - 1;
            Drawn = (int)(pair >> 32) - 1;
        }
    }

    /// <summary>The mesh renderer of an entity: its mesh, material, bounds and visibility.</summary>
    public static unsafe class Renderers
    {
        /// <summary>Ask the last camera for the level it wanted and the level it drew for a group, member or mesh.</summary>
        public static LodChoice LodChoice(World world, Entity e) =>
            new(Engine.Attached ? Engine.Api->renderer_lod_choice(world.Checked, e.Id) : 0);

        public static Mesh? Mesh(World world, Entity e) => world.Has<MeshRenderer>(e) ? Rendering.Mesh.Of(world.Read<MeshRenderer>(e).mesh.id) : null;
        /// <summary>the sprite a SpriteRenderer draws; setting it adds the renderer (a flipbook sets one frame after another, Sprites.Preload binds them ahead)</summary>
        public static Sprite? Sprite(World world, Entity e) => world.Has<SpriteRenderer>(e) ? Rendering.Sprite.Of(world.Read<SpriteRenderer>(e).sprite.id) : null;
        public static void SetSprite(World world, Entity e, Sprite? sprite) => world.GetOrAdd<SpriteRenderer>(e).sprite.id = sprite?.Id ?? 0;
        public static void SetMesh(World world, Entity e, Mesh? mesh) => world.GetOrAdd<MeshRenderer>(e).mesh.id = mesh?.Id ?? 0;
        /// <summary>a particle system's renderer is its ParticleRenderer</summary>
        public static Material? Material(World world, Entity e) => world.Has<ParticleRenderer>(e) ? Rendering.Material.Of(world.Read<ParticleRenderer>(e).material.id) : world.Has<MeshRenderer>(e) ? Rendering.Material.Of(world.Read<MeshRenderer>(e).material.id) : world.Has<CsgBody>(e) ? Rendering.Material.Of(world.Read<CsgBody>(e).material.id) : null;
        public static void SetMaterial(World world, Entity e, Material? material)
        {
            if (world.Has<ParticleRenderer>(e) || world.Has<ParticleEmitter>(e)) world.GetOrAdd<ParticleRenderer>(e).material.id = material?.Id ?? 0;
            else if (world.Has<CsgBody>(e) && !world.Has<MeshRenderer>(e)) world.Get<CsgBody>(e).material.id = material?.Id ?? 0;
            else
            {
                ulong id = material?.Id ?? 0;
                world.GetOrAdd<MeshRenderer>(e).material.id = id;
                // entry 0 of the list is always material (manual 15, "Submeshes of an imported mesh")
                var slots = world.GetBuffer<AssetRef>(e, MeshRenderer.materialsField);
                if (slots.Length > 0) slots[0] = new AssetRef { id = id };
            }
        }

        /// <summary>an imported mesh: the renderer's materials list (entry 0 its material); a runtime mesh: the entity's material, then the submesh entities' (children drawing a submesh of the same mesh), in submesh order</summary>
        public static Material?[] Materials(World world, Entity e)
        {
            if (ImportedMesh(world, e))
            {
                var slots = world.GetBuffer<AssetRef>(e, MeshRenderer.materialsField);
                var all = new Material?[Math.Max(1, slots.Length)];
                all[0] = Rendering.Material.Of(world.Read<MeshRenderer>(e).material.id);
                for (int i = 1; i < slots.Length; ++i) all[i] = Rendering.Material.Of(slots[i].id);
                return all;
            }
            var list = new List<Material?> { Material(world, e) };
            foreach (var part in Parts(world, e)) list.Add(Material(world, part));
            return list.ToArray();
        }

        public static void SetMaterials(World world, Entity e, Material?[] materials)
        {
            // a CSG body takes its outside and the faces carving leaves as two slots
            if (world.Has<CsgBody>(e) && !world.Has<MeshRenderer>(e))
            {
                ref var body = ref world.Get<CsgBody>(e);
                if (materials.Length > 0) body.material.id = materials[0]?.Id ?? 0;
                if (materials.Length > 1) body.interior_material.id = materials[1]?.Id ?? 0;
                return;
            }
            if (materials.Length > 0) SetMaterial(world, e, materials[0]);
            // an imported mesh: primitive i draws entry i; one material leaves the list empty
            if (ImportedMesh(world, e))
            {
                var slots = world.ResizeBuffer<AssetRef>(e, MeshRenderer.materialsField, materials.Length > 1 ? materials.Length : 0);
                for (int i = 0; i < slots.Length; ++i) slots[i] = new AssetRef { id = materials[i]?.Id ?? 0 };
                return;
            }
            var parts = Parts(world, e);
            for (int i = 1; i < materials.Length && i - 1 < parts.Count; ++i) SetMaterial(world, parts[i - 1], materials[i]);
        }

        private static bool ImportedMesh(World world, Entity e) =>
            world.Has<MeshRenderer>(e) && !world.Has<ParticleRenderer>(e) && Rendering.Mesh.Of(world.Read<MeshRenderer>(e).mesh.id) is not { IsRuntime: true };

        private static List<Entity> Parts(World world, Entity e)
        {
            var parts = new List<Entity>();
            if (!world.Has<MeshRenderer>(e)) return parts;
            var info = Rendering.Mesh.Of(world.Read<MeshRenderer>(e).mesh.id);
            int submeshes = info?.SubMeshCount ?? 1;
            foreach (var child in world.GetChildren(e))
                if (world.Has<MeshRenderer>(child) && parts.Count + 1 < submeshes) parts.Add(child);
            return parts;
        }

        /// <summary>renderer.material: the entity's own copy, made on first use</summary>
        public static Material? InstanceMaterial(World world, Entity e)
        {
            ulong id = Engine.Attached ? Engine.Api->material_instance(world.Checked, e.Id) : 0;
            return id == 0 ? null : Rendering.Material.Adopt(id);
        }

        public static Bounds Bounds(World world, Entity e)
        {
            float* b = stackalloc float[6];
            if (!Engine.Attached || Engine.Api->renderer_bounds(world.Checked, e.Id, b) == 0) return default;
            var lo = new Vec3(b[0], b[1], b[2]);
            var hi = new Vec3(b[3], b[4], b[5]);
            return new Bounds((lo + hi) * 0.5f, hi - lo);
        }

        /// <summary>the renderer's mesh bounds in its own space; default without a mesh</summary>
        public static Bounds LocalBounds(World world, Entity e) =>
            world.Has<MeshRenderer>(e) && Rendering.Mesh.Of(world.Read<MeshRenderer>(e).mesh.id) is { } m ? m.Bounds : default;

        /// <summary>the value the renderer hands the instance's shaders</summary>
        public static uint UserValue(World world, Entity e) => world.Has<RendererUserValue>(e) ? world.Read<RendererUserValue>(e).value : 0u;
        public static void SetUserValue(World world, Entity e, uint value) => world.Set(e, new RendererUserValue { value = value });

        public static bool Visible(World world, Entity e) => world.IsEnabled(e);
        /// <summary>the enable bit: on a client it stands on an interpolated ghost until the server toggles it, a predicted ghost keeps the server's</summary>
        public static void SetVisible(World world, Entity e, bool on) => world.SetEnabled(e, on);

        /// <summary>Copies per-renderer material property overrides onto an entity (value semantics; null or empty clears the override and frees native storage).</summary>
        public static unsafe void SetPropertyBlock(World world, Entity e, PropertyBlock? block)
        {
            if (!Engine.Attached) return;
            if (block == null || block.IsEmpty)
            {
                Engine.Api->renderer_property_block_begin(world.Checked, e.Id, 1);
                return;
            }
            if (Engine.Api->renderer_property_block_begin(world.Checked, e.Id, 0) == 0) return;
            block.CopyToNative(world, e.Id);
        }

        /// <summary>Returns a managed copy of the entity's current property overrides, or null when none are set.</summary>
        public static unsafe PropertyBlock? GetPropertyBlock(World world, Entity e)
        {
            if (!Engine.Attached) return null;
            void* data = null;
            ulong n = Engine.Api->renderer_property_block_snapshot(world.Checked, e.Id, &data);
            byte[] bytes = NativeData.Take<byte>(data, n);
            return bytes.Length == 0 ? null : PropertyBlock.FromSnapshot(bytes);
        }
    }

    /// <summary>A sprite (manual 46): a sub-asset of a texture in sprite mode, a Single texture's own id, or one Create made over a texture. Rect is in texels from the texture's bottom-left corner, Pivot in shares of the rect, Border left, bottom, right, top in texels.</summary>
    [JsonConverter(typeof(AssetJsonConverter<Sprite>))]
    public sealed unsafe class Sprite : IAssetBacked<Sprite>, IDisposable
    {
        private static readonly Dictionary<ulong, Sprite> _runKnown = new();
        internal static Dictionary<ulong, Sprite> Known => RenderRun.Table(_runKnown);
        internal static void ForgetRun() => Known.Clear();
        private JageSpriteInfo _info;
        public ulong Id { get; private set; }
        public bool IsRuntime => _info.runtime != 0;
        private Sprite(ulong id, JageSpriteInfo info) { Id = id; _info = info; }

        /// <summary>null for 0 and for an id that names no sprite</summary>
        public static Sprite? Of(ulong id)
        {
            if (id == 0) return null;
            if (Known.TryGetValue(id, out var known)) return known;
            JageSpriteInfo info = default;
            if (!Engine.Attached || Engine.Api->sprite_info(id, &info) == 0) return null;
            return Known[id] = new Sprite(id, info);
        }
        public static Sprite? FromAsset(AssetRef asset) => Of(asset.id);
        public AssetRef AssetId => new() { id = Id };

        /// <summary>a sprite over a runtime, render or asset texture; null when the rect leaves the texture, the border is wider than the rect, pixelsPerUnit is not above 0 or no renderer is bound. A render texture's sprite shows what the texture last held.</summary>
        public static Sprite? Create(Texture texture, RectInt rect, Vec2 pivot, float pixelsPerUnit = 100, Vec4 border = default)
        {
            if (texture == null || texture.Id == 0 || rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || !(pixelsPerUnit > 0) || !Engine.Attached) return null;
            uint* b = stackalloc uint[4] { (uint)Math.Max(0f, border.x), (uint)Math.Max(0f, border.y), (uint)Math.Max(0f, border.z), (uint)Math.Max(0f, border.w) };
            RenderRun.CheckThread();
            ulong id = Engine.Api->sprite_create(texture.Id, (uint)rect.x, (uint)rect.y, (uint)rect.width, (uint)rect.height, pivot.x, pivot.y, pixelsPerUnit, b);
            return id == 0 ? null : Of(id);
        }

        public RectInt Rect => new((int)_info.x, (int)_info.y, (int)_info.width, (int)_info.height);
        public Vec2 Pivot => new(_info.pivot_x, _info.pivot_y);
        public float PixelsPerUnit => _info.pixels_per_unit;
        public Vec4 Border => new(_info.border_left, _info.border_bottom, _info.border_right, _info.border_top);
        /// <summary>in the sprite's own space, units from its pivot (z 0)</summary>
        public Bounds Bounds
        {
            get
            {
                float ppu = _info.pixels_per_unit > 0 ? _info.pixels_per_unit : 1;
                var size = new Vec3(_info.width / ppu, _info.height / ppu, 0);
                return new Bounds(new Vec3((0.5f - _info.pivot_x) * size.x, (0.5f - _info.pivot_y) * size.y, 0), size);
            }
        }
        public Texture? Texture => Rendering.Texture.Of(_info.texture);

        /// <summary>frees a sprite Create made; an asset sprite stays</summary>
        public void Dispose()
        {
            RenderRun.CheckThread();
            if (Id == 0 || !IsRuntime) return;
            if (Engine.Attached) Engine.Api->sprite_destroy(Id);
            Known.Remove(Id);
            Id = 0;
        }
    }

    /// <summary>The project's sorting layers (project.json settings.sprites, manual 46): ids never reused, the value a layer's rank in draw order.</summary>
    public readonly struct SortingLayer
    {
        public uint Id { get; }
        public string Name { get; }
        public int Value { get; }
        private SortingLayer(uint id, string name, int value) { Id = id; Name = name; Value = value; }

        public static unsafe SortingLayer[] Layers
        {
            get
            {
                if (!Engine.Attached) return new[] { new SortingLayer(0, "Default", 0) };
                uint n = Engine.Api->sorting_layer_count();
                var all = new SortingLayer[n];
                byte[] name = new byte[256];
                for (uint i = 0; i < n; ++i)
                {
                    uint id = 0, len;
                    fixed (byte* p = name) len = Engine.Api->sorting_layer_at(i, &id, p, (uint)name.Length);
                    // a longer name is copied only into a buffer that holds it whole
                    if (len > name.Length)
                    {
                        name = new byte[len];
                        fixed (byte* p = name) len = Engine.Api->sorting_layer_at(i, &id, p, (uint)name.Length);
                    }
                    all[i] = new SortingLayer(id, System.Text.Encoding.UTF8.GetString(name, 0, (int)Math.Min(len, (uint)name.Length)), (int)i);
                }
                return all;
            }
        }
        /// <summary>the id of a layer by name; 0 (Default) for a name the project does not list</summary>
        public static uint NameToID(string name)
        {
            foreach (var l in Layers) if (l.Name == name) return l.Id;
            return 0;
        }
        /// <summary>"" for an id the project does not list</summary>
        public static string IDToName(uint id)
        {
            foreach (var l in Layers) if (l.Id == id) return l.Name;
            return "";
        }
        /// <summary>the rank a renderer on this layer draws at; an id the project does not list draws as Default</summary>
        public static unsafe int GetLayerValueFromID(uint id)
        {
            if (!Engine.Attached) return 0;
            int rank = Engine.Api->sorting_layer_rank(id);
            return rank >= 0 ? rank : Engine.Api->sorting_layer_rank(0);
        }
    }

    public static unsafe class Sprites
    {
        /// <summary>Binds sprites (an atlas id: all its sprites) ahead of their first frame and keeps them bound until the handle is disposed, so a flipbook never shows a withheld frame. Its state is presentation-only (JAGE0009).</summary>
        public static SpritePreload Preload(ReadOnlySpan<Sprite> sprites)
        {
            ulong[] ids = new ulong[sprites.Length];
            for (int i = 0; i < sprites.Length; ++i) ids[i] = sprites[i]?.Id ?? 0;
            return Preload(ids);
        }
        public static SpritePreload Preload(ReadOnlySpan<AssetRef> assets)
        {
            ulong[] ids = new ulong[assets.Length];
            for (int i = 0; i < assets.Length; ++i) ids[i] = assets[i].id;
            return Preload(ids);
        }
        private static SpritePreload Preload(ulong[] ids)
        {
            if (!Engine.Attached) return new SpritePreload(0);
            if (ids.Length != 0) NoRenderer.Lost("Sprites.Preload", "binds nothing, now or later");
            fixed (ulong* p = ids) return new SpritePreload(Engine.Api->sprites_preload(p, (uint)ids.Length));
        }
    }

    /// <summary>A Sprites.Preload call: Pending counts its ids not bound yet; Dispose takes its pins off, a release then frees what nothing names.</summary>
    public sealed unsafe class SpritePreload : IDisposable
    {
        private ulong _handle;
        internal SpritePreload(ulong handle) { _handle = handle; }
        public int Pending => Engine.Attached && _handle != 0 ? (int)Engine.Api->sprites_preload_state(_handle) : 0;
        public bool IsDone => Pending == 0;
        public void Dispose()
        {
            if (_handle != 0 && Engine.Attached) Engine.Api->sprites_preload_release(_handle);
            _handle = 0;
        }
    }

    /// <summary>Camera math and rendering over an entity's Camera (chapter 15, "Camera math"); screen points in pixels of the camera's target.</summary>
    public static unsafe class Cameras
    {
        private static Vec3 Op(World world, Entity camera, uint op, Vec3 p)
        {
            float* i = stackalloc float[3] { p.x, p.y, p.z };
            float* o = stackalloc float[6];
            if (!Engine.Attached || Engine.Api->camera_math(world.Checked, camera.Id, op, i, o) == 0) return default;
            return new Vec3(o[0], o[1], o[2]);
        }

        private static Ray RayOp(World world, Entity camera, uint op, Vec3 p)
        {
            float* i = stackalloc float[3] { p.x, p.y, p.z };
            float* o = stackalloc float[6];
            if (!Engine.Attached || Engine.Api->camera_math(world.Checked, camera.Id, op, i, o) == 0) return default;
            return new Ray(new Vec3(o[0], o[1], o[2]), new Vec3(o[3], o[4], o[5]));
        }

        private static Vec2 TargetSize(World world, Entity camera)
        {
            float* o = stackalloc float[6];
            if (!Engine.Attached || Engine.Api->camera_math(world.Checked, camera.Id, Abi.JAGE_CAMERA_TARGET_SIZE, null, o) == 0) return default;
            return new Vec2(o[0], o[1]);
        }

        /// <summary>JAGE's points: origin top-left</summary>
        public static Vec3 WorldToViewportPoint(World w, Entity c, Vec3 p) => Op(w, c, Abi.JAGE_CAMERA_WORLD_TO_VIEWPORT, p);
        public static Vec3 ViewportToWorldPoint(World w, Entity c, Vec3 p) => Op(w, c, Abi.JAGE_CAMERA_VIEWPORT_TO_WORLD, p);
        public static Vec3 WorldToScreenPoint(World w, Entity c, Vec3 p) => Op(w, c, Abi.JAGE_CAMERA_WORLD_TO_SCREEN, p);
        public static Vec3 ScreenToWorldPoint(World w, Entity c, Vec3 p) => Op(w, c, Abi.JAGE_CAMERA_SCREEN_TO_WORLD, p);
        public static Ray ScreenPointToRay(World w, Entity c, Vec2 p) => RayOp(w, c, Abi.JAGE_CAMERA_SCREEN_TO_RAY, new Vec3(p.x, p.y, 0));
        public static Ray ViewportPointToRay(World w, Entity c, Vec2 p) => RayOp(w, c, Abi.JAGE_CAMERA_VIEWPORT_TO_RAY, new Vec3(p.x, p.y, 0));
        public static float Aspect(World w, Entity c) { float* o = stackalloc float[6]; return Engine.Attached && Engine.Api->camera_math(w.Checked, c.Id, Abi.JAGE_CAMERA_ASPECT, null, o) != 0 ? o[0] : 1f; }

        /// <summary>The same with points measured from the bottom-left (bottom-up screen and viewport points).</summary>
        public static Vec3 WorldToViewportPointFromBottom(World w, Entity c, Vec3 p) { var v = WorldToViewportPoint(w, c, p); return new Vec3(v.x, 1 - v.y, v.z); }
        public static Vec3 ViewportToWorldPointFromBottom(World w, Entity c, Vec3 p) => ViewportToWorldPoint(w, c, new Vec3(p.x, 1 - p.y, p.z));
        public static Vec3 WorldToScreenPointFromBottom(World w, Entity c, Vec3 p) { var s = WorldToScreenPoint(w, c, p); return new Vec3(s.x, TargetSize(w, c).y - s.y, s.z); }
        public static Vec3 ScreenToWorldPointFromBottom(World w, Entity c, Vec3 p) => ScreenToWorldPoint(w, c, new Vec3(p.x, TargetSize(w, c).y - p.y, p.z));
        public static Ray ScreenPointToRayFromBottom(World w, Entity c, Vec2 p) => ScreenPointToRay(w, c, new Vec2(p.x, TargetSize(w, c).y - p.y));
        public static Ray ViewportPointToRayFromBottom(World w, Entity c, Vec2 p) => ViewportPointToRay(w, c, new Vec2(p.x, 1 - p.y));
        /// <summary>a screen or viewport point with a depth: the ray ignores the depth</summary>
        public static Ray ScreenPointToRayFromBottom(World w, Entity c, Vec3 p) => ScreenPointToRayFromBottom(w, c, p.xy);
        public static Ray ViewportPointToRayFromBottom(World w, Entity c, Vec3 p) => ViewportPointToRayFromBottom(w, c, p.xy);

        public static Entity Main(World w) => new(Engine.Attached ? Engine.Api->camera_main(w.Checked) : 0);

        /// <summary>Camera.Render: one camera into its target texture now (a renderer must be bound)</summary>
        public static bool Render(World w, Entity c)
        {
            bool done = Engine.Attached && Engine.Api->camera_render(w.Checked, c.Id) != 0;
            if (done) CameraEvents.Raise(c);
            return done;
        }

        /// <summary>A camera cut: call it when the camera jumps (a teleport, another shot), so the next frame takes nothing from the picture before. False without a Camera.</summary>
        public static bool Cut(World w, Entity c)
        {
            if (!w.Has<Camera>(c)) return false;
            unchecked { ++w.Get<Camera>(c).history_epoch; }
            return true;
        }

        public static RenderTexture? Target(World w, Entity c) => w.Has<Camera>(c) ? RenderTexture.Of(w.Read<Camera>(c).target_texture.id) : null;
        public static void SetTarget(World w, Entity c, RenderTexture? texture) => w.Get<Camera>(c).target_texture.id = texture?.Id ?? 0;

        /// <summary>Selects virtual camera rigs with this state; an empty name selects fallback rigs.</summary>
        public static bool SetState(World world, string name)
        {
            if (!Engine.Attached || name == null) return false;
            using var text = new Utf8(name, stackalloc byte[128]);
            return Engine.Api->camera_state(world.Checked, text.Ptr, text.Length) != 0;
        }

        /// <summary>Starts a seeded presentation impact on a virtual camera carrying CameraImpulse.</summary>
        public static bool Impulse(World world, Entity camera, Vec3 translation, Vec3 rotation, double seconds, uint seed)
        {
            double ns = Math.Round(seconds * 1e9, MidpointRounding.AwayFromZero);
            if (!Engine.Attached || camera.IsNull || !(ns > 0 && ns <= 10_000_000_000)) return false;
            return Engine.Api->camera_impulse(world.Checked, camera.Id, translation.x, translation.y, translation.z,
                rotation.x, rotation.y, rotation.z, (long)ns, seed) != 0;
        }


        /// <summary>Picks an enabled UseTarget or ground surface from a viewport point (0..1) on a top-down camera.</summary>
        public static TopDownPick PickTopDown(World w, Entity camera, Vec2 viewport, float groundY, Entity actor = default, float maxDistance = 200f, uint layers = 0xFFFF)
        {
            if (!Engine.Attached || camera.IsNull || !(maxDistance > 0f) || !float.IsFinite(maxDistance)) return default;
            Ray ray = ViewportPointToRay(w, camera, viewport);
            if (Physics.Raycast(w, ray.origin, ray.direction, maxDistance, out Physics.Hit hit, layers, Physics.QueryFlags.Default, actor))
            {
                Entity[] cands = { hit.Collider, hit.Body };
                for (int i = 0; i < cands.Length; ++i)
                {
                    Entity cand = cands[i];
                    if (cand.IsNull || cand.Id == actor.Id || !w.Exists(cand) || !w.IsEnabled(cand)) continue;
                    if (w.Has<UseTarget>(cand) && w.Read<UseTarget>(cand).enabled)
                        return new TopDownPick(cand, hit.Point, true);
                }
                return new TopDownPick(default, hit.Point, true);
            }
            if (MathF.Abs(ray.direction.y) > 1e-5f)
            {
                float t = (groundY - ray.origin.y) / ray.direction.y;
                if (t >= 0f && t <= maxDistance)
                    return new TopDownPick(default, ray.GetPoint(t), true);
            }
            return default;
        }
    }

    /// <summary>Result of top-down overhead camera picking into a UseTarget or ground surface.</summary>
    public readonly record struct TopDownPick(Entity Target, Vec3 GroundPoint, bool HasGround);

    public enum PrimitiveShape : byte { Sphere, Capsule, Cylinder, Cube, Plane, Quad }

    // The primitive shapes as runtime meshes (one shared mesh per shape) on entities with a Transform and a MeshRenderer.
    // the engine's run boundary (JAGE_CONTROL_RENDER_RESET): the next run's ids name other objects
    internal static class RenderRun
    {
        private static int _thread;
        internal static void Bind() => System.Threading.Volatile.Write(ref _thread, System.Environment.CurrentManagedThreadId);

        internal static void CheckThread()
        {
            if (Engine.Attached && System.Environment.CurrentManagedThreadId != System.Threading.Volatile.Read(ref _thread))
                throw new InvalidOperationException("Render objects belong to the script thread. Await MainThread before accessing them.");
        }

        internal static T Table<T>(T table)
        {
            CheckThread();
            return table;
        }

        internal static void Reset()
        {
            Bind();
            Mesh.ForgetRun();
            Texture.ForgetRun();
            Material.ForgetRun();
            ShaderGlobals.ForgetRun();
            Readback.ForgetRun();
            TextureReadbackRequest.ForgetCallbacks(null);
            Primitives.ForgetRun();
            LightRef.ForgetRun();
            VolumeProfile.ForgetRun();
            Sprite.ForgetRun();
        }
    }

    public static class Primitives
    {
        private static readonly Dictionary<PrimitiveShape, Mesh> _runMeshes = new();
        private static Dictionary<PrimitiveShape, Mesh> Meshes => RenderRun.Table(_runMeshes);
        internal static void ForgetRun() => Meshes.Clear();

        public static Entity Create(World world, PrimitiveShape shape)
        {
            var e = world.Create<Transform, MeshRenderer>();
            ref var r = ref world.Get<MeshRenderer>(e);
            r.mesh.id = Of(shape).Id;
            r.layers = 1;
            r.shadow_casting_mode = ShadowCastingMode.On;
            r.receive_shadows = true;
            Names.Set(world, e, shape.ToString());
            return e;
        }

        public static Mesh Of(PrimitiveShape shape)
        {
            if (Meshes.TryGetValue(shape, out var m) && m.Id != 0) return m;
            m = new Mesh(shape.ToString());
            var v = new List<Vec3>();
            var n = new List<Vec3>();
            var uv = new List<Vec2>();
            var t = new List<int>();
            switch (shape)
            {
                case PrimitiveShape.Plane: Grid(10, 10, 10, v, n, uv, t); break;
                case PrimitiveShape.Quad: Quad(v, n, uv, t); break;
                case PrimitiveShape.Cube: Cube(v, n, uv, t); break;
                case PrimitiveShape.Sphere: Sphere(0.5f, 24, 16, Vec3.Zero, v, n, uv, t); break;
                case PrimitiveShape.Cylinder: Cylinder(0.5f, 1f, 24, v, n, uv, t, caps: true); break;
                case PrimitiveShape.Capsule: Capsule(0.5f, 2f, 24, 8, v, n, uv, t); break;
            }
            m.SetVertices(v);
            m.SetNormals(n);
            m.SetUVs(0, uv);
            m.SetTriangles(t);
            m.RecalculateTangents();
            return Meshes[shape] = m;
        }

        // a size x size plane in xz, facing up, with cx x cz quads
        private static void Grid(float size, int cx, int cz, List<Vec3> v, List<Vec3> n, List<Vec2> uv, List<int> t)
        {
            for (int z = 0; z <= cz; ++z)
                for (int x = 0; x <= cx; ++x)
                {
                    v.Add(new Vec3(size * (0.5f - x / (float)cx), 0, size * (0.5f - z / (float)cz)));
                    n.Add(Vec3.Up);
                    uv.Add(new Vec2(1 - x / (float)cx, 1 - z / (float)cz));
                }
            for (int z = 0; z < cz; ++z)
                for (int x = 0; x < cx; ++x)
                {
                    int i = z * (cx + 1) + x;
                    t.Add(i); t.Add(i + cx + 1); t.Add(i + 1);
                    t.Add(i + 1); t.Add(i + cx + 1); t.Add(i + cx + 2);
                }
        }

        private static void Quad(List<Vec3> v, List<Vec3> n, List<Vec2> uv, List<int> t)
        {
            v.Add(new Vec3(-0.5f, -0.5f, 0)); v.Add(new Vec3(0.5f, -0.5f, 0)); v.Add(new Vec3(-0.5f, 0.5f, 0)); v.Add(new Vec3(0.5f, 0.5f, 0));
            for (int i = 0; i < 4; ++i) n.Add(new Vec3(0, 0, -1));
            uv.Add(new Vec2(0, 0)); uv.Add(new Vec2(1, 0)); uv.Add(new Vec2(0, 1)); uv.Add(new Vec2(1, 1));
            t.Add(0); t.Add(3); t.Add(1); t.Add(3); t.Add(0); t.Add(2);
        }

        private static void Cube(List<Vec3> v, List<Vec3> n, List<Vec2> uv, List<int> t)
        {
            Span<Vec3> faces = stackalloc Vec3[] { Vec3.Right, new Vec3(-1, 0, 0), Vec3.Up, new Vec3(0, -1, 0), new Vec3(0, 0, 1), new Vec3(0, 0, -1) };
            foreach (var f in faces)
            {
                var u = MathF.Abs(f.y) > 0.5f ? Vec3.Right : Vec3.Up;
                var a = Vec3.Cross(f, u) * 0.5f;
                var b = Vec3.Cross(a, f).Normalized * 0.5f;
                int i = v.Count;
                var c = f * 0.5f;
                v.Add(c - a - b); v.Add(c + a - b); v.Add(c + a + b); v.Add(c - a + b);
                for (int k = 0; k < 4; ++k) n.Add(f);
                uv.Add(new Vec2(0, 0)); uv.Add(new Vec2(1, 0)); uv.Add(new Vec2(1, 1)); uv.Add(new Vec2(0, 1));
                t.Add(i); t.Add(i + 2); t.Add(i + 1); t.Add(i); t.Add(i + 3); t.Add(i + 2);
            }
        }

        private static void Sphere(float r, int segments, int rings, Vec3 offset, List<Vec3> v, List<Vec3> n, List<Vec2> uv, List<int> t)
        {
            int start = v.Count;
            for (int y = 0; y <= rings; ++y)
            {
                float phi = MathF.PI * y / rings;
                for (int x = 0; x <= segments; ++x)
                {
                    float th = MathF.Tau * x / segments;
                    var dir = new Vec3(MathF.Sin(phi) * MathF.Cos(th), MathF.Cos(phi), MathF.Sin(phi) * MathF.Sin(th));
                    v.Add(offset + dir * r);
                    n.Add(dir);
                    uv.Add(new Vec2(x / (float)segments, 1 - y / (float)rings));
                }
            }
            for (int y = 0; y < rings; ++y)
                for (int x = 0; x < segments; ++x)
                {
                    int i = start + y * (segments + 1) + x;
                    t.Add(i); t.Add(i + 1); t.Add(i + segments + 1);
                    t.Add(i + 1); t.Add(i + segments + 2); t.Add(i + segments + 1);
                }
        }

        private static void Cylinder(float r, float halfHeight, int segments, List<Vec3> v, List<Vec3> n, List<Vec2> uv, List<int> t, bool caps)
        {
            int start = v.Count;
            for (int y = 0; y <= 1; ++y)
                for (int x = 0; x <= segments; ++x)
                {
                    float th = MathF.Tau * x / segments;
                    var dir = new Vec3(MathF.Cos(th), 0, MathF.Sin(th));
                    v.Add(dir * r + new Vec3(0, y == 0 ? -halfHeight : halfHeight, 0));
                    n.Add(dir);
                    uv.Add(new Vec2(x / (float)segments, y));
                }
            for (int x = 0; x < segments; ++x)
            {
                int i = start + x;
                t.Add(i); t.Add(i + segments + 1); t.Add(i + 1);
                t.Add(i + 1); t.Add(i + segments + 1); t.Add(i + segments + 2);
            }
            if (!caps) return;
            for (int s = 0; s < 2; ++s)
            {
                float side = s == 0 ? -1 : 1;
                int centre = v.Count;
                v.Add(new Vec3(0, side * halfHeight, 0)); n.Add(new Vec3(0, side, 0)); uv.Add(new Vec2(0.5f, 0.5f));
                for (int x = 0; x <= segments; ++x)
                {
                    float th = MathF.Tau * x / segments;
                    v.Add(new Vec3(MathF.Cos(th) * r, side * halfHeight, MathF.Sin(th) * r));
                    n.Add(new Vec3(0, side, 0));
                    uv.Add(new Vec2(0.5f + MathF.Cos(th) * 0.5f, 0.5f + MathF.Sin(th) * 0.5f));
                }
                for (int x = 0; x < segments; ++x)
                {
                    if (side > 0) { t.Add(centre); t.Add(centre + 2 + x); t.Add(centre + 1 + x); }
                    else { t.Add(centre); t.Add(centre + 1 + x); t.Add(centre + 2 + x); }
                }
            }
        }

        private static void Capsule(float r, float height, int segments, int rings, List<Vec3> v, List<Vec3> n, List<Vec2> uv, List<int> t)
        {
            float half = height * 0.5f - r;
            Cylinder(r, half, segments, v, n, uv, t, caps: false);
            Sphere(r, segments, rings * 2, new Vec3(0, half, 0), v, n, uv, t);
            Sphere(r, segments, rings * 2, new Vec3(0, -half, 0), v, n, uv, t);
        }
    }

    /// <summary>The layer index on an entity: JAGE's renderers and cameras carry layer masks.</summary>
    public static class Layers
    {
        public static int Get(World world, Entity e)
        {
            uint mask = world.Has<MeshRenderer>(e) ? world.Read<MeshRenderer>(e).layers : world.Has<Camera>(e) ? world.Read<Camera>(e).layers : 1u;
            return mask == 0 ? 0 : System.Numerics.BitOperations.TrailingZeroCount(mask);
        }

        public static void Set(World world, Entity e, int layer)
        {
            uint mask = 1u << Math.Clamp(layer, 0, 31);
            if (world.Has<MeshRenderer>(e)) world.Get<MeshRenderer>(e).layers = mask;
        }
    }

    /// <summary>The scene's lighting environment (the Environment component).</summary>
    public static class Environments
    {
        public static Material? Skybox(World world)
        {
            using var q = world.Query().With<Jage.Components.Environment>().Build();
            foreach (var e in q.CollectEntities(Allocator.Temp))
                if (world.IsEnabled(e)) return Material.Of(world.Read<Jage.Components.Environment>(e).skybox.id);
            return null;
        }

        /// <summary>the environment that applies (the first enabled one); a world without one gets one</summary>
        public static Entity Entity(World world)
        {
            using var q = world.Query().With<Jage.Components.Environment>().Build();
            foreach (var e in q.CollectEntities(Allocator.Temp))
                if (world.IsEnabled(e)) return e;
            return world.Create<Jage.Components.Environment>();
        }

        /// <summary>The environment settings as code reads and writes them: colours in gamma space (the component holds linear ones)</summary>
        public static RenderEnvironment Of(World world) => new(world, Entity(world));
        public static void SetSkybox(World world, Material? material) => Of(world).Skybox = material;
    }

    public readonly struct RenderEnvironment
    {
        private readonly World _w;
        private readonly Entity _e;
        internal RenderEnvironment(World w, Entity e) { _w = w; _e = e; }
        internal ref Jage.Components.Environment Ref => ref _w.Get<Jage.Components.Environment>(_e);
        public Jage.Components.AmbientMode AmbientMode { get => Ref.ambient_mode; set => Ref.ambient_mode = value; }
        public Color AmbientSkyColor { get => Ref.ambient_sky_color.LinearToGamma(); set => Ref.ambient_sky_color = value.GammaToLinear(); }
        public Color AmbientEquatorColor { get => Ref.ambient_equator_color.LinearToGamma(); set => Ref.ambient_equator_color = value.GammaToLinear(); }
        public Color AmbientGroundColor { get => Ref.ambient_ground_color.LinearToGamma(); set => Ref.ambient_ground_color = value.GammaToLinear(); }
        public float AmbientIntensity { get => Ref.ambient_intensity; set => Ref.ambient_intensity = value; }
        public bool Fog { get => Ref.fog; set => Ref.fog = value; }
        public Jage.Components.FogMode FogMode { get => Ref.fog_mode; set => Ref.fog_mode = value; }
        public Color FogColor { get => Ref.fog_color.LinearToGamma(); set => Ref.fog_color = value.GammaToLinear(); }
        public float FogDensity { get => Ref.fog_density; set => Ref.fog_density = value; }
        public float FogStart { get => Ref.fog_start; set => Ref.fog_start = value; }
        public float FogEnd { get => Ref.fog_end; set => Ref.fog_end = value; }
        public float FogHeightScale { get => Ref.fog_height_scale; set => Ref.fog_height_scale = value; }
        public float FogSunInscatter { get => Ref.fog_sun_inscatter; set => Ref.fog_sun_inscatter = value; }
        public float FogSunAnisotropy { get => Ref.fog_sun_anisotropy; set => Ref.fog_sun_anisotropy = value; }
        public bool FogDisplayMix { get => Ref.fog_display_mix; set => Ref.fog_display_mix = value; }
        public bool DynamicGi { get => Ref.dynamic_gi; set => Ref.dynamic_gi = value; }
        public unsafe Material? Skybox
        {
            get => Material.Of(Ref.skybox.id);
            set
            {
                if (value != null && Engine.Attached && Engine.Api->material_is_skybox(value.Id) == 0) return;
                Ref.skybox.id = value?.Id ?? 0;
            }
        }
        /// <summary>the sun: the light entity RenderSettings.sun names, Entity.Null for none</summary>
        public Entity Sun { get => new(Ref.sun.id); set => Ref.sun.id = value.Id; }
    }

    /// <summary>A light as code reads and writes it: the colour in gamma space, its temperature and shadow strength</summary>
    public readonly struct LightRef
    {
        private readonly World _w;
        private readonly Entity _e;
        public LightRef(World w, Entity e) { _w = w; _e = e; }
        private ref Jage.Components.Light Ref => ref _w.Get<Jage.Components.Light>(_e);
        public Color Color { get => Ref.color.LinearToGamma(); set => Ref.color = value.GammaToLinear(); }
        /// <summary>lux for a directional light; candela or lumen for a point or spot light by Unit (manual 15, "Light units and exposure")</summary>
        public float Intensity { get => Ref.intensity; set => Ref.intensity = value; }
        public Jage.Components.LightUnit Unit { get => Ref.unit; set => Ref.unit = value; }
        /// <summary>the intensity in reference units: 1 renders as a white surface at EV100 15</summary>
        public float ReferenceIntensity
        {
            get => (float)((Ref.kind != Jage.Components.LightKind.Directional && Ref.unit == Jage.Components.LightUnit.Lumen ? PhysicalUnits.CandelaOfLumen(Ref.intensity) : Ref.intensity) / PhysicalUnits.ReferenceIlluminance);
            set { Ref.intensity = (float)(value * PhysicalUnits.ReferenceIlluminance); Ref.unit = Jage.Components.LightUnit.Candela; }
        }
        public float ShadowStrength { get => Ref.shadow_strength; set => Ref.shadow_strength = value; }
        /// <summary>angular diameter in degrees of a directional light for variable shadow penumbra (0 keeps the fixed shadow filter)</summary>
        public float SourceAngle { get => Ref.source_angle; set => Ref.source_angle = value; }
        /// <summary>emitting radius in metres of a point or spot light for variable shadow penumbra (0 keeps the fixed shadow filter)</summary>
        public float SourceRadius { get => Ref.source_radius; set => Ref.source_radius = value; }
        /// <summary>how much of a point or spot light the fog scatters: 1 the lamp's own light, 0 no beam and no halo</summary>
        public float FogScatter { get => Ref.fog_scatter; set => Ref.fog_scatter = value; }
        /// <summary>a spot light's cookie: the texture whose red channel masks the cone, null for the plain cone (manual 15)</summary>
        public Texture? Cookie { get => Texture.Of(Ref.cookie.id); set => Ref.cookie.id = value?.Id ?? 0; }
        /// <summary>the cookie's side over the cone's diameter: 1 fills the cone</summary>
        public float CookieSize { get => Ref.cookie_size; set => Ref.cookie_size = value; }
        /// <summary>a point or spot light's IES profile by its asset id, 0 for none: the file's shape scales the intensity by direction, its peak counts as 1 (manual 15)</summary>
        public ulong Profile { get => Ref.profile.id; set => Ref.profile.id = value; }
        public bool UseMainLightShadow { get => Ref.use_main_light_shadow; set => Ref.use_main_light_shadow = value; }
        public float Range { get => Ref.range; set => Ref.range = value; }
        public Jage.Components.LightKind Kind { get => Ref.kind; set => Ref.kind = value; }
        /// <summary>the temperature multiplies the colour while it is used; the kelvin is kept when it is off, 6570 by default</summary>
        public bool UseColorTemperature
        {
            get => Ref.color_temperature > 0;
            set => Ref.color_temperature = value ? (_kelvin.TryGetValue(_e.Id, out var k) ? k : 6570) : 0;
        }
        public float ColorTemperature
        {
            get => Ref.color_temperature > 0 ? Ref.color_temperature : _kelvin.TryGetValue(_e.Id, out var k) ? k : 6570;
            set { _kelvin[_e.Id] = value; if (Ref.color_temperature > 0) Ref.color_temperature = value; }
        }
        private static readonly Dictionary<ulong, float> _runKelvin = new();
        private static Dictionary<ulong, float> _kelvin => RenderRun.Table(_runKelvin);
        internal static void ForgetRun() => _kelvin.Clear();
    }

    public static class Lights
    {
        public static LightRef Of(World world, Entity light) => new(world, light);
        /// <summary>the first enabled directional light (the sun of a scene with one)</summary>
        public static Entity FindAny(World world)
        {
            using var q = world.Query().With<Jage.Components.Light>().Build();
            foreach (var e in q.CollectEntities(Allocator.Temp))
                if (world.IsEnabled(e)) return e;
            return Entity.Null;
        }
    }

    /// <summary>A volume profile made in code: its effects' overridden parameters, handed to the renderer under a runtime id when a volume takes it</summary>
    public sealed unsafe class VolumeProfile
    {
        private const ulong FirstId = 0x5f0c0000_00000000UL;
        private static ulong _next = FirstId;
        internal static void ForgetRun() => _next = FirstId;
        private readonly List<VolumeEffect> _effects = new();
        private static ulong NextId() { RenderRun.CheckThread(); return ++_next; }
        public ulong Id { get; } = NextId();
        public string Name { get; set; } = "profile";
        public T Add<T>(bool overrides = false) where T : VolumeEffect, new()
        {
            var e = new T { Profile = this };
            if (overrides) e.OverrideAll();
            _effects.Add(e);
            Publish();
            return e;
        }
        public bool TryGet<T>(out T? effect) where T : VolumeEffect { foreach (var e in _effects) if (e is T t) { effect = t; return true; } effect = null; return false; }

        // the profile as the renderer's jage-volume-profile JSON, bound under Id
        internal void Publish()
        {
            if (!Engine.Attached) return;
            var json = new System.Text.StringBuilder("{\"format\":\"jage-volume-profile\",\"version\":1,\"name\":");
            json.Append('"').Append(System.Text.Json.JsonEncodedText.Encode(Name).ToString()).Append("\",\"effects\":{");
            for (int i = 0; i < _effects.Count; ++i)
            {
                if (i > 0) json.Append(',');
                _effects[i].Write(json);
            }
            json.Append("}}");
            using var t = new Utf8(json.ToString(), stackalloc byte[512]);
            Engine.Api->volume_profile_bind(Id, t.Ptr, t.Length);
        }
    }

    /// <summary>A float parameter of an effect: its value counts when it overrides (URP's overrideState)</summary>
    public sealed class VolumeFloat
    {
        internal VolumeEffect? Owner;
        internal VolumeFloat(float value = 0) { Value = value; }
        public float Value { get; private set; }
        public bool Overrides { get; set; }
        public void Override(float value) { Value = value; Overrides = true; Owner?.Profile?.Publish(); }
    }

    public abstract class VolumeEffect
    {
        internal VolumeProfile? Profile;
        public bool Active { get; set; } = true;
        protected abstract string Effect { get; }
        protected abstract (string Name, VolumeFloat Param)[] Params { get; }
        internal void OverrideAll() { foreach (var (_, p) in Params) p.Overrides = true; }
        internal void Write(System.Text.StringBuilder json)
        {
            json.Append('"').Append(Effect).Append("\":{");
            var ps = Params;
            for (int i = 0; i < ps.Length; ++i)
            {
                if (i > 0) json.Append(',');
                json.Append('"').Append(ps[i].Name).Append("\":{\"value\":")
                    .Append(ps[i].Param.Value.ToString("R", System.Globalization.CultureInfo.InvariantCulture))
                    .Append(",\"override\":").Append(Active && ps[i].Param.Overrides ? "true" : "false").Append('}');
            }
            json.Append('}');
        }
        protected VolumeFloat P(float initial = 0) => new(initial) { Owner = this };  // the neutral value an override starts from
    }

    public sealed class ColorAdjustments : VolumeEffect
    {
        public ColorAdjustments() { PostExposure = P(); Contrast = P(); HueShift = P(); Saturation = P(); }
        public VolumeFloat PostExposure { get; }
        public VolumeFloat Contrast { get; }
        public VolumeFloat HueShift { get; }
        public VolumeFloat Saturation { get; }
        protected override string Effect => "ColorAdjustments";
        protected override (string, VolumeFloat)[] Params => new[] { ("postExposure", PostExposure), ("contrast", Contrast), ("hueShift", HueShift), ("saturation", Saturation) };
    }

    /// <summary>Auto exposure's metering (manual 15, "Auto exposure"): limits in EV100, adaptation time constants in seconds, the histogram's window in percent</summary>
    public sealed class Exposure : VolumeEffect
    {
        public Exposure() { Compensation = P(); MinEv100 = P(-2); MaxEv100 = P(17); AdaptBrighter = P(0.4f); AdaptDarker = P(1.5f); LowPercent = P(40); HighPercent = P(90); SkyWeight = P(1); }  // the native defaults
        public VolumeFloat Compensation { get; }
        public VolumeFloat MinEv100 { get; }
        public VolumeFloat MaxEv100 { get; }
        public VolumeFloat AdaptBrighter { get; }
        public VolumeFloat AdaptDarker { get; }
        public VolumeFloat LowPercent { get; }
        public VolumeFloat HighPercent { get; }
        public VolumeFloat SkyWeight { get; }
        protected override string Effect => "Exposure";
        protected override (string, VolumeFloat)[] Params => new[] { ("compensation", Compensation), ("minEv100", MinEv100), ("maxEv100", MaxEv100), ("adaptBrighter", AdaptBrighter), ("adaptDarker", AdaptDarker), ("lowPercent", LowPercent), ("highPercent", HighPercent), ("skyWeight", SkyWeight) };
    }

    /// <summary>The AmbientOcclusion renderer feature's factors in a volume (manual 15, "Ambient occlusion"): its intensity and radius times these</summary>
    public sealed class AmbientOcclusion : VolumeEffect
    {
        public AmbientOcclusion() { Intensity = P(1); Radius = P(1); }  // factors: 1 leaves the feature as set
        public VolumeFloat Intensity { get; }
        public VolumeFloat Radius { get; }
        protected override string Effect => "AmbientOcclusion";
        protected override (string, VolumeFloat)[] Params => new[] { ("intensity", Intensity), ("radius", Radius) };
    }

    /// <summary>The traced reflections' factors in a volume (manual 15, "Traced reflections"): their strength and roughness limit times these</summary>
    public sealed class Reflections : VolumeEffect
    {
        public Reflections() { Strength = P(1); Roughness = P(1); }  // factors: 1 leaves the settings as they are
        public VolumeFloat Strength { get; }
        public VolumeFloat Roughness { get; }
        protected override string Effect => "Reflections";
        protected override (string, VolumeFloat)[] Params => new[] { ("strength", Strength), ("roughness", Roughness) };
    }

    /// <summary>Photometric units and the physical camera (manual 15, "Light units and exposure")</summary>
    public static class PhysicalUnits
    {
        public const double ReferenceEv100 = 15;
        public const double ReferenceLuminance = 1.2 * 32768.0;
        public const double ReferenceIlluminance = Math.PI * ReferenceLuminance;
        /// <summary>EV100 of a lens and sensor: log2(N^2 / t) - log2(S / 100)</summary>
        public static double Ev100(double aperture, double shutterSeconds, double iso) => Math.Log2(aperture * aperture / shutterSeconds) - Math.Log2(iso / 100.0);
        /// <summary>the luminance in cd/m2 a camera at ev100 maps to white</summary>
        public static double MaxLuminance(double ev100) => 1.2 * Math.Pow(2.0, ev100);
        /// <summary>a luminance in cd/m2 as an emission or sky value of the shaders' scene-linear units</summary>
        public static float SceneValueOfLuminance(double candelaPerSquareMetre) => (float)(candelaPerSquareMetre / ReferenceLuminance);
        /// <summary>lumen to candela of a point or spot light</summary>
        public static double CandelaOfLumen(double lumen) => lumen / (4.0 * Math.PI);
    }

    public sealed class WhiteBalance : VolumeEffect
    {
        public WhiteBalance() { Temperature = P(); Tint = P(); }
        public VolumeFloat Temperature { get; }
        public VolumeFloat Tint { get; }
        protected override string Effect => "WhiteBalance";
        protected override (string, VolumeFloat)[] Params => new[] { ("temperature", Temperature), ("tint", Tint) };
    }

    public static class Volumes
    {
        /// <summary>a volume on an entity</summary>
        public static void SetGlobal(World world, Entity e, bool global) => world.Get<Jage.Components.Volume>(e).global = global;
        public static void SetPriority(World world, Entity e, float priority) => world.Get<Jage.Components.Volume>(e).priority = priority;
        public static void SetWeight(World world, Entity e, float weight) => world.Get<Jage.Components.Volume>(e).weight = weight;
        public static void SetProfile(World world, Entity e, VolumeProfile? profile)
        {
            profile?.Publish();
            world.Get<Jage.Components.Volume>(e).profile.id = profile?.Id ?? 0;
        }
    }

    /// <summary>Per-instance material property overrides held as managed values and copied onto an entity by Renderers.SetPropertyBlock (no native destroy needed).</summary>
    public sealed unsafe class PropertyBlock
    {
        private readonly Dictionary<string, float> floats = new(StringComparer.Ordinal);
        private readonly Dictionary<string, Color> colors = new(StringComparer.Ordinal);
        private readonly Dictionary<string, Vec4> vectors = new(StringComparer.Ordinal);
        private readonly Dictionary<string, ulong> textures = new(StringComparer.Ordinal);

        public bool IsEmpty => floats.Count == 0 && colors.Count == 0 && vectors.Count == 0 && textures.Count == 0;

        public void SetFloat(string name, float value) { if (!string.IsNullOrEmpty(name)) floats[name] = value; }
        public void SetFloat(int id, float value) => SetFloat(ShaderGlobals.Name(id), value);
        public void SetInt(string name, int value) => SetFloat(name, value);
        public void SetInt(int id, int value) => SetFloat(ShaderGlobals.Name(id), value);
        public void SetColor(string name, Color value) { if (!string.IsNullOrEmpty(name)) colors[name] = value; }
        public void SetColor(int id, Color value) => SetColor(ShaderGlobals.Name(id), value);
        public void SetVector(string name, Vec4 value) { if (!string.IsNullOrEmpty(name)) vectors[name] = value; }
        public void SetVector(int id, Vec4 value) => SetVector(ShaderGlobals.Name(id), value);
        public void SetTexture(string slot, Texture? texture) { if (!string.IsNullOrEmpty(slot)) textures[slot] = texture?.Id ?? 0; }
        public void SetTexture(int id, Texture? texture) => SetTexture(ShaderGlobals.Name(id), texture);

        public float GetFloat(string name) => !string.IsNullOrEmpty(name) && floats.TryGetValue(name, out float v) ? v : 0f;
        public float GetFloat(int id) => GetFloat(ShaderGlobals.Name(id));
        public Color GetColor(string name) => !string.IsNullOrEmpty(name) && colors.TryGetValue(name, out Color c) ? c : default;
        public Color GetColor(int id) => GetColor(ShaderGlobals.Name(id));
        public Vec4 GetVector(string name) => !string.IsNullOrEmpty(name) && vectors.TryGetValue(name, out Vec4 v) ? v : default;
        public Vec4 GetVector(int id) => GetVector(ShaderGlobals.Name(id));
        public ulong GetTextureId(string slot) => !string.IsNullOrEmpty(slot) && textures.TryGetValue(slot, out ulong id) ? id : 0;
        public ulong GetTextureId(int id) => GetTextureId(ShaderGlobals.Name(id));

        public bool Remove(string name)
        {
            if (string.IsNullOrEmpty(name)) return false;
            return floats.Remove(name) | colors.Remove(name) | vectors.Remove(name) | textures.Remove(name);
        }
        public bool Remove(int id) => Remove(ShaderGlobals.Name(id));

        public void Clear()
        {
            floats.Clear();
            colors.Clear();
            vectors.Clear();
            textures.Clear();
        }

        internal void CopyToNative(World world, ulong entity)
        {
            Span<byte> buf = stackalloc byte[64];
            foreach (var kv in floats)
            {
                float v = kv.Value;
                using var n = new Utf8(kv.Key, buf);
                Engine.Api->renderer_property_block_set(world.Checked, entity, Abi.JAGE_MATERIAL_FLOAT, n.Ptr, n.Length, &v, 0);
            }
            foreach (var kv in colors)
            {
                Color c = kv.Value;
                using var n = new Utf8(kv.Key, buf);
                Engine.Api->renderer_property_block_set(world.Checked, entity, Abi.JAGE_MATERIAL_COLOR, n.Ptr, n.Length, (float*)&c, 0);
            }
            foreach (var kv in vectors)
            {
                Vec4 v = kv.Value;
                using var n = new Utf8(kv.Key, buf);
                Engine.Api->renderer_property_block_set(world.Checked, entity, Abi.JAGE_MATERIAL_VECTOR, n.Ptr, n.Length, (float*)&v, 0);
            }
            foreach (var kv in textures)
            {
                using var n = new Utf8(kv.Key, buf);
                Engine.Api->renderer_property_block_set(world.Checked, entity, Abi.JAGE_MATERIAL_TEXTURE, n.Ptr, n.Length, null, kv.Value);
            }
        }

        internal static PropertyBlock FromSnapshot(byte[] bytes)
        {
            var block = new PropertyBlock();
            if (bytes.Length < 4) return block;
            int pos = 0;
            uint count = System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(bytes.AsSpan(pos, 4));
            pos += 4;
            for (uint i = 0; i < count && pos + 8 <= bytes.Length; ++i)
            {
                uint kind = System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(bytes.AsSpan(pos, 4));
                uint len = System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(bytes.AsSpan(pos + 4, 4));
                pos += 8;
                if (len > (uint)(bytes.Length - pos)) break;
                string name = System.Text.Encoding.UTF8.GetString(bytes, pos, (int)len);
                pos += (int)len;
                if (kind == Abi.JAGE_MATERIAL_FLOAT && pos + 4 <= bytes.Length)
                {
                    block.floats[name] = BitConverter.Int32BitsToSingle(System.Buffers.Binary.BinaryPrimitives.ReadInt32LittleEndian(bytes.AsSpan(pos, 4)));
                    pos += 4;
                }
                else if ((kind == Abi.JAGE_MATERIAL_COLOR || kind == Abi.JAGE_MATERIAL_VECTOR) && pos + 16 <= bytes.Length)
                {
                    float x = BitConverter.Int32BitsToSingle(System.Buffers.Binary.BinaryPrimitives.ReadInt32LittleEndian(bytes.AsSpan(pos, 4)));
                    float y = BitConverter.Int32BitsToSingle(System.Buffers.Binary.BinaryPrimitives.ReadInt32LittleEndian(bytes.AsSpan(pos + 4, 4)));
                    float z = BitConverter.Int32BitsToSingle(System.Buffers.Binary.BinaryPrimitives.ReadInt32LittleEndian(bytes.AsSpan(pos + 8, 4)));
                    float w = BitConverter.Int32BitsToSingle(System.Buffers.Binary.BinaryPrimitives.ReadInt32LittleEndian(bytes.AsSpan(pos + 12, 4)));
                    if (kind == Abi.JAGE_MATERIAL_COLOR) block.colors[name] = new Color(x, y, z, w);
                    else block.vectors[name] = new Vec4(x, y, z, w);
                    pos += 16;
                }
                else if (kind == 3u && pos + 8 <= bytes.Length)
                {
                    block.textures[name] = System.Buffers.Binary.BinaryPrimitives.ReadUInt64LittleEndian(bytes.AsSpan(pos, 8));
                    pos += 8;
                }
                else break;
            }
            return block;
        }
    }
    /// <summary>A vegetation cell (manual 48, "Cells"): the cover row Type (0 none), Density d / 255 of the cover's places holding a plant, Growth g / 255 on the drawn height (0 draws nothing), Bits with bit 0 Still (no wind); one cell word, byte 0 the type.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct VegetationCell : IEquatable<VegetationCell>
    {
        public byte Type, Density, Growth, Bits;
        public VegetationCell(byte type, byte density, byte growth, bool still = false) { Type = type; Density = density; Growth = growth; Bits = still ? (byte)1 : (byte)0; }
        public bool Still { readonly get => (Bits & 1) != 0; set => Bits = value ? (byte)(Bits | 1) : (byte)(Bits & ~1); }
        public readonly uint Word => Type | (uint)Density << 8 | (uint)Growth << 16 | (uint)Bits << 24;
        public static VegetationCell FromWord(uint word) => new() { Type = (byte)word, Density = (byte)(word >> 8), Growth = (byte)(word >> 16), Bits = (byte)(word >> 24) };
        public readonly bool Equals(VegetationCell o) => Word == o.Word;
        public override readonly bool Equals(object? o) => o is VegetationCell c && Equals(c);
        public override readonly int GetHashCode() => (int)Word;
        public static bool operator ==(VegetationCell a, VegetationCell b) => a.Equals(b);
        public static bool operator !=(VegetationCell a, VegetationCell b) => !a.Equals(b);
        public override readonly string ToString() => $"type {Type} density {Density} growth {Growth} bits {Bits}";
    }

    /// <summary>The vegetation source's last frame (manual 48, "GPU stage", statistics): chunk slots, blocks culled, draws handed to the renderer, instances, the stage and the uploads.</summary>
    public readonly struct VegetationStats
    {
        public ulong Slots { get; init; }
        public ulong GrownSlots { get; init; }
        public ulong Blocks { get; init; }
        public ulong CasterBlocks { get; init; }
        public ulong Draws { get; init; }
        public ulong CasterDraws { get; init; }
        public ulong Instances { get; init; }
        public ulong Casters { get; init; }
        public ulong GrownBlocks { get; init; }
        public ulong Frames { get; init; }
        public bool Gpu { get; init; }
        public bool Dispatched { get; init; }
        public ulong FrameGrown { get; init; }
        public ulong FramePages { get; init; }
        public ulong WaitingBlocks { get; init; }
        public ulong FrameBytes { get; init; }
        public ulong PagesUploaded { get; init; }
        public ulong BytesUploaded { get; init; }
        public ulong OcclusionTestedBlocks { get; init; }
        public ulong OccludedBlocks { get; init; }
        public ulong OccludedInstances { get; init; }
    }

    /// <summary>The linear mask means or constants of a world terrain layer, the material's blend depth the metres the layer's heights stand out of the ground by near the camera, and the height that lies where physics stands.</summary>
    public readonly struct TerrainLayer
    {
        public readonly bool HasMask;
        public readonly float Metallic, Occlusion, Height, Smoothness, HeightBlend, Depth, Level;

        private unsafe TerrainLayer(bool masked, float* rgba, float depth, float relief, float level)
        {
            HasMask = masked;
            Metallic = rgba[0];
            Occlusion = rgba[1];
            Height = rgba[2];
            Smoothness = rgba[3];
            HeightBlend = depth;
            Depth = relief;
            Level = level;
        }

        /// <summary>Reads the loaded terrain by palette index without a GPU readback. False if the terrain or layer is absent.</summary>
        public static unsafe bool TryGet(int index, out TerrainLayer layer)
        {
            layer = default;
            if (index < 0 || index >= 255 || !Engine.Attached) return false;
            float* rgba = stackalloc float[4];
            float depth, relief = 0, level = 0;
            uint kind = Engine.Api->terrain_layer_mask((uint)index, rgba, &depth);
            if (kind == 0) return false;
            _ = Engine.Api->terrain_layer_depth((uint)index, &relief, &level);
            layer = new TerrainLayer(kind == 2, rgba, depth, relief, level);
            return true;
        }
    }

    /// <summary>The terrain's relief around the main camera (manual 42): the ruts, stones and cracks of its layers and ground patches as they are drawn. Physics keeps the terrain's own heights; feet with foot placement stand on the relief by themselves.</summary>
    public static class TerrainRelief
    {
        /// <summary>The terrain's own height at absolute world XZ and the metres the drawn ground lies over it, negative in a rut. False where no relief is drawn, and in the frames before its heights are back from the GPU: after a teleport, or ahead of a fast camera.</summary>
        public static unsafe bool TryGet(double x, double z, out float ground, out float height)
        {
            float g = 0, h = 0;
            bool known = Engine.Attached && Engine.Api->terrain_relief(x, z, &g, &h) != 0;
            ground = known ? g : 0;
            height = known ? h : 0;
            return known;
        }
    }

    /// <summary>One level of a plant of the vegetation cells as the last frame drew it (manual 48, "C#").</summary>
    public readonly struct VegetationLevel
    {
        /// <summary>the triangles of one plant at this level</summary>
        public int Triangles { get; init; }
        /// <summary>metres from the camera at which it follows the level before, 0 for the first</summary>
        public float From { get; init; }
        /// <summary>one of N places draws the level, 8 for a clump that stands for eight</summary>
        public int Share { get; init; }
        /// <summary>the places the camera drew at this level in the last frame</summary>
        public long Places { get; init; }
    }

    /// <summary>The vegetation cells of the resident chunks (manual 48, "C#"): a chunk is a grid chunk of the world, a rect is in its terrain quads (x, y the quad's x and z). A change lives while its chunk streams; the world's files keep what the editor's vegetation.set wrote.</summary>
    public static unsafe class Vegetation
    {
        private const uint StatValues = 21;

        /// <summary>false when nothing draws cells, the chunk is not resident, the rect leaves it, cells is not width * height long, or a cell names no cover or sets a bit past Still (the reason logged)</summary>
        public static bool SetCells(Int2 chunk, RectInt rect, ReadOnlySpan<VegetationCell> cells)
        {
            if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || cells.Length != rect.width * rect.height || !Engine.Attached) return false;
            fixed (VegetationCell* p = cells) return Engine.Api->vegetation_set_cells(chunk.x, chunk.y, (uint)rect.x, (uint)rect.y, (uint)rect.width, (uint)rect.height, (uint*)p) != 0;
        }

        /// <summary>the rect's cells row by row, null when nothing draws cells, the chunk is not resident or the rect leaves it</summary>
        public static VegetationCell[]? GetCells(Int2 chunk, RectInt rect)
        {
            if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0) return null;
            var cells = new VegetationCell[rect.width * rect.height];
            return GetCells(chunk, rect, cells) ? cells : null;
        }

        /// <summary>the rect's cells into cells (width * height long); false as GetCells answers null</summary>
        public static bool GetCells(Int2 chunk, RectInt rect, Span<VegetationCell> cells)
        {
            if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || cells.Length != rect.width * rect.height || !Engine.Attached) return false;
            fixed (VegetationCell* p = cells) return Engine.Api->vegetation_get_cells(chunk.x, chunk.y, (uint)rect.x, (uint)rect.y, (uint)rect.width, (uint)rect.height, (uint*)p) != 0;
        }

        /// <summary>the levels of a plant row of the world's vegetation table, near to far; empty when nothing draws cells or the table has no such row</summary>
        public static VegetationLevel[] GetLevels(int plant)
        {
            const int Values = 4, Most = 4;
            if (plant < 0 || !Engine.Attached) return [];
            double* v = stackalloc double[Values * Most];
            var levels = new VegetationLevel[System.Math.Min((int)Engine.Api->vegetation_plant_levels((uint)plant, v, Values * Most), Most)];
            for (int i = 0; i < levels.Length; ++i)
                levels[i] = new VegetationLevel { Triangles = (int)v[i * Values], From = (float)v[i * Values + 1], Share = (int)v[i * Values + 2], Places = (long)v[i * Values + 3] };
            return levels;
        }

        /// <summary>whether cells draw in this run (the world names a vegetation table)</summary>
        public static bool Available => Engine.Attached && Engine.Api->vegetation_stats(null, 0) != 0;

        /// <summary>the source's last frame; all zero when nothing draws cells</summary>
        public static VegetationStats Stats
        {
            get
            {
                ulong* v = stackalloc ulong[(int)StatValues];
                for (int i = 0; i < StatValues; ++i) v[i] = 0;
                if (Engine.Attached) Engine.Api->vegetation_stats(v, StatValues);
                return new VegetationStats
                {
                    Slots = v[0], GrownSlots = v[1], Blocks = v[2], CasterBlocks = v[3], Draws = v[4], CasterDraws = v[5], Instances = v[6], Casters = v[7], GrownBlocks = v[8], Frames = v[9],
                    Gpu = v[10] != 0, Dispatched = v[11] != 0, FrameGrown = v[12], FramePages = v[13], WaitingBlocks = v[14], FrameBytes = v[15], PagesUploaded = v[16], BytesUploaded = v[17],
                    OcclusionTestedBlocks = v[18], OccludedBlocks = v[19], OccludedInstances = v[20],
                };
            }
        }
    }
}
