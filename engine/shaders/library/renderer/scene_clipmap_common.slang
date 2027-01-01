// Shared by the scene clipmap's passes (manual 15, "Scene clipmap"); each pass file includes it and declares only its own textures.
// Every voxel and cell coordinate is window-relative; textures are addressed toroidally.

struct ClipmapLevelGpu {
    int4 origin;   // window origin in level voxels, w the level's first depth texel in the voxel textures
    int4 wrap;     // origin mod N, w the level's first depth texel in the cell textures
    float4 place;  // window origin in metres from the frame anchor, w the voxel size
};
struct ClipmapFrame {
    uint4 dims;    // N, C, levels, rays
    uint4 misc;    // boxes, sun on, mask words per cell, the trace's rounds
    uint4 light;   // lights in the list, lights a cell, bindless bounce direction texture, CellBoxes
    uint4 tex;     // the bindless reach, sky, direct light and bounce textures (0: none)
    int4 sun;      // xyz the integer direction towards the main light, w the box count for sky traces
    float4 sun_color;
    float4 sun_dir;
    float4 fog_layer;  // w: the hemisphere's share where no level holds a point yet (sky_past_levels)
    float4 snow;       // the lying snow (snow_law.slang) with its height in the world's metres; x 0 none
    float4 snow_wind;
    float4 sky_sh[7];
    float4 sky_radiance_sh[7];  // the sky's radiance along a direction, in the form of sky_sh
    int4 valid_lo[4];  // per level the cell box the lookup shows, window-relative, w one while cells in the open may wait for their trace
    int4 valid_hi[4];
    int4 lit_lo[4];    // per level the cell box whose light a reader takes: every brick in it was lit before this frame
    int4 lit_hi[4];
    int4 derived_lo[4];  // per level the voxel box whose distances stand, window-relative: past it a ray meets nothing of the level
    int4 derived_hi[4];
    ClipmapLevelGpu level[4];
    int4 dirs[64];
    float4 weights[64];
};
struct Push { uint level; uint ox; uint oy; uint oz; uint sx; uint sy; uint sz; uint count; };

ConstantBuffer<ClipmapFrame> gFrame;
ConstantBuffer<Push> gPush;

static const uint kCellEmitters = 1u;
static const uint kCellSolidBoxes = 2u;
// source: own, manual 15 "Scene clipmap"
uint shadow_boxes() { return gFrame.light.w == kCellSolidBoxes ? gFrame.misc.x : 0u; }

static const int kBrick = 16;
static const int kCellsPerBrick = 8;
static const uint kBrickWords = 4u + 256u + 2048u;

// source: own, manual 15 "Scene clipmap"
int n_voxels() { return int(gFrame.dims.x); }
// source: own, manual 15 "Scene clipmap"
int n_cells() { return int(gFrame.dims.y); }
// Nonnegative remainder (source: own, manual 15 "Scene clipmap")
int wrap_mod(int a, int n) { int r = a % n; return r < 0 ? r + n : r; }
// Signed floor division (source: own, manual 15 "Scene clipmap")
int floor_div(int a, int b) { return a >= 0 ? a / b : -((b - 1 - a) / b); }
// Signed floor division (source: own, manual 15 "Scene clipmap")
int3 floor_div3(int3 a, int b) { return int3(floor_div(a.x, b), floor_div(a.y, b), floor_div(a.z, b)); }
// Slang lowers dot(int3, int3) to a Vulkan feature outside the device baseline.
// Integer dot product (source: own, manual 15 "Scene clipmap")
int front_dot(int3 a, int3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
// source: own, manual 15 "Scene clipmap"
int3 origin_voxel(int3 cell, int k) { return cell * 2 + int3(k & 1, (k >> 1) & 1, k >> 2); }
// Four normalized bytes (source: own, manual 15 "Scene clipmap")
uint4 unpack_bytes(float4 v) { return uint4(round(saturate(v) * 255.0)); }
// whether a cell holds light a reader takes
// source: own, manual 15 "Scene clipmap"
bool cell_lit(uint level, int3 cell) { return all(cell >= gFrame.lit_lo[level].xyz) && all(cell < gFrame.lit_hi[level].xyz); }
// whether a cell's sky was traced since it entered its window
// source: own, manual 15 "Scene clipmap"
bool cell_traced(uint level, int3 cell) { return all(cell >= gFrame.valid_lo[level].xyz) && all(cell < gFrame.valid_hi[level].xyz); }
// a cell lights itself when its reach is valid, it has an origin and a surface lies within four voxels of it
// source: own, manual 15 "Scene clipmap"
bool reach_works(uint reach) { return (reach & (1u << 29u)) == 0u && (reach & (1u << 31u)) != 0u; }
// source: w3c2018
float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
// Four normalized bytes (source: own, manual 15 "Scene clipmap")
float4 pack_bytes(uint bits) { return float4(float(bits & 255u), float((bits >> 8u) & 255u), float((bits >> 16u) & 255u), float(bits >> 24u)) / 255.0; }

// the first of a cell's four words among the pairs the frame's bricks gathered
// source: own, manual 15 "Scene clipmap"
uint gathered_at(uint brick, uint3 local) { return (brick * 512u + local.z * 64u + local.y * 8u + local.x) * 4u; }
// the first of a cell's seven words among those of the bricks that fade
// source: own, manual 15 "Scene clipmap"
uint faded_at(uint brick, uint3 local) { return (brick * 512u + local.z * 64u + local.y * 8u + local.x) * 7u; }

// The shares of a cell's bounce that came from the sun and from the sky; the rest is that of lamps and of what glows, none below a ten-thousandth.
// source: own, manual 15 "Scene clipmap"
uint pack_parts(float2 share) {
    const uint sky = uint(saturate(share.y) * 65535.0 + 0.5), sun = uint(saturate(share.x) * 65535.0 + 0.5);
    return (1.0 - share.x - share.y < 1e-4 ? 65535u - sky : min(sun, 65535u - sky)) | (sky << 16u);
}
// source: own, manual 15 "Scene clipmap"
float2 parts_of(uint packed) { return float2(float(packed & 0xffffu), float(packed >> 16u)) / 65535.0; }

// a half that is neither negative nor infinite; GLSL ES 3.10 has no 16-bit conversion here. Below 2^-14 it counts steps of 2^-24, whose
// bits as a float a GPU reads as zero (source: khronos-data-format)
float from_half(uint h) { return h < 1024u ? float(h) / 16777216.0 : asfloat((h << 13u) + (112u << 23u)); }
// four of them
// source: own, manual 15 "Scene clipmap"
float4 from_halves(uint a, uint b) { return float4(from_half(a & 0xffffu), from_half(a >> 16u), from_half(b & 0xffffu), from_half(b >> 16u)); }

// whether a cell's reach bits hold the neighbour one step `d` away
// source: own, manual 15 "Scene clipmap"
bool reaches(uint bits, int3 d) {
    const int k = (d.z + 1) * 9 + (d.y + 1) * 3 + d.x + 1;
    return ((bits >> uint(k > 13 ? k - 1 : k)) & 1u) != 0u;
}

// one of the cube's 48 symmetries per absolute cell: rays stay integer and neighbouring cells sample apart
// source: teschner2003, amd2024, own, manual 15 "Scene clipmap"
uint cell_symmetry(int3 a) {
    uint h = (uint(a.x) * 73856093u) ^ (uint(a.y) * 19349663u) ^ (uint(a.z) * 83492791u);
    h ^= h >> 13u;
    h *= 0x5bd1e995u;
    h ^= h >> 15u;
    return h % 48u;
}
// Axis permutations (source: own, manual 15 "Scene clipmap")
int3 permute3(int3 v, uint p) {
    if (p == 0u) return v;
    if (p == 1u) return v.xzy;
    if (p == 2u) return v.yxz;
    if (p == 3u) return v.yzx;
    if (p == 4u) return v.zxy;
    return v.zyx;
}
// Axis permutations (source: own, manual 15 "Scene clipmap")
float3 permute3f(float3 v, uint p) {
    if (p == 0u) return v;
    if (p == 1u) return v.xzy;
    if (p == 2u) return v.yxz;
    if (p == 3u) return v.yzx;
    if (p == 4u) return v.zxy;
    return v.zyx;
}
// source: own, manual 15 "Scene clipmap"
int3 apply_symmetry(int3 v, uint s) {
    const int3 q = permute3(v, s % 6u);
    const uint f = s / 6u;
    return int3((f & 1u) != 0u ? -q.x : q.x, (f & 2u) != 0u ? -q.y : q.y, (f & 4u) != 0u ? -q.z : q.z);
}
// source: own, manual 15 "Scene clipmap"
float3 apply_symmetry_f(float3 v, uint s) {
    const float3 q = permute3f(v, s % 6u);
    const uint f = s / 6u;
    return float3((f & 1u) != 0u ? -q.x : q.x, (f & 2u) != 0u ? -q.y : q.y, (f & 4u) != 0u ? -q.z : q.z);
}
