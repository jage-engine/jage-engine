// source: own, manual 10 "Voxel models"
using System;
using Jage.Native;

namespace Jage.Rendering
{
    /// <summary>A grid of voxels built in code: the engine's mesher (the importer of .vox files, manual chapter 10) turns it into a runtime mesh in JAGE's right-handed Y-up frame. Grid axes follow MagicaVoxel's Z-up convention: grid +x maps to world +x (centred on 0), grid +y maps to world -z (centred on 0, so y = 0 is the front facing +z), and grid +z maps to world +y up (starting at 0, bottom-centre pivot). Cell (x, y, z) spans ((x - SizeX/2)*s, z*s, -((y + 1 - SizeY/2)*s)) to ((x + 1 - SizeX/2)*s, (z + 1)*s, -((y - SizeY/2)*s)).</summary>
    public sealed class VoxelGrid
    {
        public const int MaxSize = 256;
        private readonly byte[] _cells;

        /// <summary>Grid width along world +x (centred on 0 in the meshed result).</summary>
        public int SizeX { get; }
        /// <summary>Grid depth along world -z (centred on 0 in the meshed result; grid y = 0 faces world +z).</summary>
        public int SizeY { get; }
        /// <summary>Grid height along world +y up (starts at world y = 0 in the meshed result).</summary>
        public int SizeZ { get; }
        /// <summary>256 colours as 0xAABBGGRR, entry 0 unused; a new grid holds the palette of a .vox file without one</summary>
        public uint[] Palette { get; } = DefaultPalette();
        /// <summary>colour indices that glow however the palette's alpha reads (MagicaVoxel's emissive materials)</summary>
        public bool[] Emissive { get; } = new bool[256];

        /// <summary>Allocates an empty voxel grid: sizeX maps to world +x (centred), sizeY to world -z (centred), and sizeZ to world +y up (from 0).</summary>
        public VoxelGrid(int sizeX, int sizeY, int sizeZ)
        {
            if (sizeX < 1 || sizeX > MaxSize) throw new ArgumentOutOfRangeException(nameof(sizeX), sizeX, "a voxel grid is 1 to 256 voxels along each axis");
            if (sizeY < 1 || sizeY > MaxSize) throw new ArgumentOutOfRangeException(nameof(sizeY), sizeY, "a voxel grid is 1 to 256 voxels along each axis");
            if (sizeZ < 1 || sizeZ > MaxSize) throw new ArgumentOutOfRangeException(nameof(sizeZ), sizeZ, "a voxel grid is 1 to 256 voxels along each axis");
            SizeX = sizeX;
            SizeY = sizeY;
            SizeZ = sizeZ;
            _cells = new byte[sizeX * sizeY * sizeZ];
        }

        /// <summary>the cells in the order x + SizeX * (y + SizeY * z); 0 is empty, 1 to 255 a palette index</summary>
        public ReadOnlySpan<byte> Cells => _cells;
        /// <summary>the filled cells</summary>
        public int Count { get; private set; }

        /// <summary>Cell at MagicaVoxel coordinates (x, y, z): x maps to world +x (centred), y to world -z (centred), z to world +y up (from 0).</summary>
        public byte this[int x, int y, int z]
        {
            get => Inside(x, y, z) ? _cells[x + SizeX * (y + SizeY * z)] : (byte)0;
            set
            {
                if (!Inside(x, y, z)) throw new ArgumentOutOfRangeException(nameof(x), $"({x}, {y}, {z}) is outside the {SizeX}x{SizeY}x{SizeZ} grid");
                ref byte cell = ref _cells[x + SizeX * (y + SizeY * z)];
                Count += (value != 0 ? 1 : 0) - (cell != 0 ? 1 : 0);
                cell = value;
            }
        }

        public void Clear() { Array.Clear(_cells); Count = 0; }
        private bool Inside(int x, int y, int z) => (uint)x < (uint)SizeX && (uint)y < (uint)SizeY && (uint)z < (uint)SizeZ;

        /// <summary>the format's default palette: the 215 websafe steps, then the ramps of red, green, blue and grey</summary>
        public static uint[] DefaultPalette()
        {
            var p = new uint[256];
            for (uint n = 0; n < 215; n++)
            {
                uint r = 0xff - 0x33 * (n / 36), g = 0xff - 0x33 * ((n / 6) % 6), b = 0xff - 0x33 * (n % 6);
                p[n + 1] = 0xff000000u | (b << 16) | (g << 8) | r;
            }
            ReadOnlySpan<uint> ramp = stackalloc uint[10] { 0xee, 0xdd, 0xbb, 0xaa, 0x88, 0x77, 0x55, 0x44, 0x22, 0x11 };
            for (int k = 0; k < 10; k++)
            {
                p[216 + k] = 0xff000000u | ramp[k];
                p[226 + k] = 0xff000000u | (ramp[k] << 8);
                p[236 + k] = 0xff000000u | (ramp[k] << 16);
                p[246 + k] = 0xff000000u | (ramp[k] << 16) | (ramp[k] << 8) | ramp[k];
            }
            return p;
        }
    }

    /// <summary>The importer's settings for a voxel mesh (manual chapter 10, "Voxel models"): the same keys, ranges and defaults as `vox.settings.json`.</summary>
    public sealed class VoxelMeshSettings
    {
        public float VoxelSize = 0.1f;            // metres per voxel, 0.000001 to 10000
        public bool AmbientOcclusion = true;      // per-vertex occlusion in the vertex colour
        public float AoStrength = 1f;             // 0 to 1: how much of the occlusion reaches the colour
        public bool Greedy;                       // equal faces of one occlusion level merge into rectangles
        public int Lod;                           // 0 the voxels, 1 blocks of 2x2x2, 2 blocks of 4x4x4
        public float BoundsPadding;               // voxels added on every side of the mesh's bounds, 0 to 256
        public bool EmissiveFromAlpha;            // a palette alpha below 255 marks a glowing colour
    }

    /// <summary>Meshes grids into runtime meshes. One mesher keeps its buffers between calls, so a Fill of a grid no larger than an earlier one allocates nothing on the managed side; a mesher belongs to one thread at a time.</summary>
    public sealed unsafe class VoxelMesher
    {
        private static readonly VoxelMeshSettings Defaults = new();
        private byte[] _voxels = new byte[4];
        private readonly byte[] _glow = new byte[256];
        private readonly byte[] _found = new byte[256];
        private int _glowing;

        /// <summary>The glowing colours of the last Fill, ascending: the submeshes after the surface, in this order. Empty after a refusal.</summary>
        public ReadOnlySpan<byte> Glowing => _found.AsSpan(0, _glowing);

        /// <summary>Meshes a grid into a runtime mesh made in code, replacing what it holds: Y up, the origin at the bottom centre of the footprint of the full grid at every LOD, the palette colour as linear vertex colour (occlusion in it), flat normals, no uv. Submesh 0 is the surface; each glowing colour that is on a face has a submesh of its own after it, in colour order. False when the engine refuses: a setting out of range, a mesh that is no runtime mesh (an imported asset's mesh is shared by every reader and is never written), more faces than a file may hold.</summary>
        public bool Fill(Mesh mesh, VoxelGrid grid, VoxelMeshSettings? settings = null)
        {
            settings ??= Defaults;
            _glowing = 0;
            if (!Engine.Attached || !mesh.IsRuntime || mesh.Id == 0) return false;
            int count = grid.Count;
            if (_voxels.Length < count * 4) _voxels = new byte[count * 4];
            ReadOnlySpan<byte> cells = grid.Cells;
            int at = 0;
            for (int z = 0, i = 0; z < grid.SizeZ; z++)
                for (int y = 0; y < grid.SizeY; y++)
                    for (int x = 0; x < grid.SizeX; x++, i++)
                        if (cells[i] != 0) { _voxels[at] = (byte)x; _voxels[at + 1] = (byte)y; _voxels[at + 2] = (byte)z; _voxels[at + 3] = cells[i]; at += 4; }
            for (int c = 1; c < 256; c++) _glow[c] = grid.Emissive[c] || (settings.EmissiveFromAlpha && (grid.Palette[c] >> 24) < 255) ? (byte)1 : (byte)0;
            uint* size = stackalloc uint[3] { (uint)grid.SizeX, (uint)grid.SizeY, (uint)grid.SizeZ };
            float* options = stackalloc float[3] { settings.VoxelSize, settings.AoStrength, settings.BoundsPadding };
            uint flags = (settings.AmbientOcclusion ? 1u : 0u) | (settings.Greedy ? 2u : 0u);
            int submeshes;
            fixed (byte* v = _voxels)
            fixed (uint* palette = grid.Palette)
            fixed (byte* g = _glow)
            fixed (byte* f = _found)
                submeshes = Engine.Api->voxel_mesh(mesh.Id, size, v, (uint)count, palette, g, options, flags, (uint)Math.Clamp(settings.Lod, -1, 3), f);
            if (submeshes <= 0) return false;
            _glowing = submeshes - 1;
            mesh.MarkRewritten();
            return true;
        }

        /// <summary>A new runtime mesh of the grid; throws InvalidOperationException when the engine refuses.</summary>
        public static Mesh Build(VoxelGrid grid, VoxelMeshSettings? settings = null) => Build(grid, settings, out _);

        public static Mesh Build(VoxelGrid grid, VoxelMeshSettings? settings, out byte[] glowing)
        {
            var mesh = new Mesh("voxels");
            if (!Fill(mesh, grid, settings, out glowing)) { mesh.Destroy(); throw new InvalidOperationException("the engine refused the voxel mesh: " + Reason(settings)); }
            return mesh;
        }

        /// <summary>Fill with a mesher of its own: allocates its buffers every call; the glowing colours as an array.</summary>
        public static bool Fill(Mesh mesh, VoxelGrid grid, VoxelMeshSettings? settings, out byte[] glowing)
        {
            var mesher = new VoxelMesher();
            bool ok = mesher.Fill(mesh, grid, settings);
            glowing = mesher.Glowing.ToArray();
            return ok;
        }

        private static string Reason(VoxelMeshSettings? s) => s == null ? "defaults" : $"voxel size {s.VoxelSize}, occlusion strength {s.AoStrength}, bounds padding {s.BoundsPadding}, lod {s.Lod}";
    }
}
