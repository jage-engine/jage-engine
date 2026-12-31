// The VFX simulation's shared functions (manual 31; manual 49, "The GPU form"): vfx_particles.slang and every generated graph program import them.
module vfx_sim;

// ---- the random streams and noise of vfx/curves.hpp, value for value ----
// source: wellons2018
public uint hash32(uint x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }
// source: own, manual 31 "Simulation"
public uint hash2(uint a, uint b) { return hash32(a ^ hash32(b + 0x9e3779b9u)); }
// source: own, manual 31 "Simulation"
public float random01(uint seed, uint ch) { return float(hash2(seed, ch) >> 8) * (1.0 / 16777216.0); }
public static const float kPi = 3.14159265358979;

// source: own, manual 31 "Simulation"
public float lattice(int x, int y, int z, uint seed) { uint h = hash2(hash2(hash2(seed, uint(x)), uint(y)), uint(z)); return float(h >> 8) * (2.0 / 16777216.0) - 1.0; }
// Cubic interpolation. source: own, manual 49 "The GPU form"
public float smooth3(float t) { return t * t * (3.0 - 2.0 * t); }
// scrolled along z by whole cells (to the lattice, modulo 2^32) and a fraction (to the cell's), as the CPU path's noise3
// source: own, manual 31 "Simulation"
public float noise3(float3 p, uint cells_z, float scroll_z, uint seed) {
    float3 f = floor(p);
    float rz = (p.z - f.z) + scroll_z;
    uint carry = 0u;
    if (rz >= 1.0) { rz -= 1.0; carry = 1u; }
    int3 i = int3(int(f.x), int(f.y), int(uint(int(f.z)) + cells_z + carry));
    float3 t = float3(smooth3(p.x - f.x), smooth3(p.y - f.y), smooth3(rz));
    float c00 = lerp(lattice(i.x, i.y, i.z, seed), lattice(i.x + 1, i.y, i.z, seed), t.x);
    float c10 = lerp(lattice(i.x, i.y + 1, i.z, seed), lattice(i.x + 1, i.y + 1, i.z, seed), t.x);
    float c01 = lerp(lattice(i.x, i.y, i.z + 1, seed), lattice(i.x + 1, i.y, i.z + 1, seed), t.x);
    float c11 = lerp(lattice(i.x, i.y + 1, i.z + 1, seed), lattice(i.x + 1, i.y + 1, i.z + 1, seed), t.x);
    return lerp(lerp(c00, c10, t.y), lerp(c01, c11, t.y), t.z);
}
// source: own, manual 31 "Simulation"
public float noise3(float3 p, uint seed) { return noise3(p, 0u, 0.0, seed); }

// the CPU path's normalize: a zero vector stays zero (no NaN)
// source: own, manual 31 "Simulation"
public float3 nz(float3 v) { float l = length(v); return l > 0.0 ? v / l : v; }
// a unit axis across a and b, or the fallback when they are parallel
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 across(float3 a, float3 b, float3 fallback) { float3 c = cross(a, b); float l = length(c); return l > 1e-6 ? c / l : fallback; }
// source: eisele2021, own, manual 49 "The GPU form"
public float3 qrotate(float4 q, float3 v) { float3 t = 2.0 * cross(q.xyz, v); return v + q.w * t + cross(q.xyz, t); }
// source: own, manual 49 "The GPU form"
public uint pack_color(float4 c) { uint4 q = uint4(saturate(c) * 255.0 + 0.5); return q.x | (q.y << 8) | (q.z << 16) | (q.w << 24); }
// source: own, manual 49 "The GPU form"
public float4 unpack_color(uint p) { return float4(float(p & 255u), float((p >> 8) & 255u), float((p >> 16) & 255u), float(p >> 24)) / 255.0; }
// source: weisstein-sphere
public float3 random_unit(uint seed, uint c1, uint c2) {
    float z = random01(seed, c1) * 2.0 - 1.0, a = random01(seed, c2) * 2.0 * kPi;
    float r = sqrt(max(0.0, 1.0 - z * z));
    return float3(r * cos(a), r * sin(a), z);
}
// Turns about z, then x, then y (radians)
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 euler_rotate(float3 e, float3 v) {
    float cz = cos(e.z), sz = sin(e.z), cx = cos(e.x), sx = sin(e.x), cy = cos(e.y), sy = sin(e.y);
    v = float3(v.x * cz - v.y * sz, v.x * sz + v.y * cz, v.z);
    v = float3(v.x, v.y * cx - v.z * sx, v.y * sx + v.z * cx);
    return float3(v.x * cy + v.z * sy, v.y, -v.x * sy + v.z * cy);
}
// the inverse of euler_rotate
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 euler_unrotate(float3 e, float3 v) {
    float cz = cos(e.z), sz = sin(e.z), cx = cos(e.x), sx = sin(e.x), cy = cos(e.y), sy = sin(e.y);
    v = float3(v.x * cy - v.z * sy, v.y, v.x * sy + v.z * cy);
    v = float3(v.x, v.y * cx + v.z * sx, -v.y * sx + v.z * cx);
    return float3(v.x * cz + v.y * sz, -v.x * sz + v.y * cz, v.z);
}

// ---- buffers both simulations share ----
public StructuredBuffer<float> gTables;              // the module path's curves and gradients, or a graph program's tables
public RWStructuredBuffer<float4> gState;            // per slot the simulation's state
public RWStructuredBuffer<float4> gParticleRecordsOut;  // per slot the record csExpand reads, then one live word a slot
public StructuredBuffer<float> gDepth;               // the last frame's linear depth, rows of depth texels

// ---- tables ----
// the module path: 32 samples of a curve's min and max, then from kGradientTables the gradients' (rgba, min and max)
public static const uint kGradientTables = 20u * 32u * 2u;
// source: own, manual 31 "Simulation"
public float curve(uint c, float t, float r) {
    float x = saturate(t) * 31.0;
    uint k = min(uint(x), 30u);
    float f = x - float(k);
    uint b = (c * 32u + k) * 2u;
    float lo = lerp(gTables[b], gTables[b + 2u], f), hi = lerp(gTables[b + 1u], gTables[b + 3u], f);
    return lerp(lo, hi, r);
}
// source: own, manual 31 "Simulation"
float4 gradient_sample(uint i) { uint o = kGradientTables + i * 4u; return float4(gTables[o], gTables[o + 1u], gTables[o + 2u], gTables[o + 3u]); }
// source: own, manual 31 "Simulation"
public float4 gradient(uint g, float t, float r) {
    float x = saturate(t) * 31.0;
    uint k = min(uint(x), 30u);
    float f = x - float(k);
    uint b = (g * 32u + k) * 2u;
    float4 lo = lerp(gradient_sample(b), gradient_sample(b + 2u), f), hi = lerp(gradient_sample(b + 1u), gradient_sample(b + 3u), f);
    return lerp(lo, hi, r);
}
// a graph program's table at its first float: 32 samples at t = i / 31, linear between them
// source: own, manual 31 "Simulation"
public float table_curve(uint at, float t) {
    float x = saturate(t) * 31.0;
    uint k = min(uint(x), 30u);
    float f = x - float(k);
    float a = gTables[at + k], b = gTables[at + k + 1u];
    return a + (b - a) * f;
}
// source: own, manual 31 "Simulation"
public float4 table_gradient(uint at, float t) {
    float x = saturate(t) * 31.0;
    uint k = min(uint(x), 30u);
    float f = x - float(k);
    uint o = at + k * 4u;
    float4 a = float4(gTables[o], gTables[o + 1u], gTables[o + 2u], gTables[o + 3u]), b = float4(gTables[o + 4u], gTables[o + 5u], gTables[o + 6u], gTables[o + 7u]);
    return a + (b - a) * f;
}

// ---- emitter transforms and the floating origin ----
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 matrix_point(float4 m[4], float3 p) { return m[0].xyz * p.x + m[1].xyz * p.y + m[2].xyz * p.z + m[3].xyz; }
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 matrix_vector(float4 m[4], float3 v) { return m[0].xyz * v.x + m[1].xyz * v.y + m[2].xyz * v.z; }
// rows of a floating origin's move (xyz turn, w offset)
// source: own, manual 31 "Simulation"
public float3 shift_point(float4 s[3], float3 p) { float4 p4 = float4(p, 1.0); return float3(dot(s[0], p4), dot(s[1], p4), dot(s[2], p4)); }
// source: own, manual 31 "Simulation"
public float3 shift_vector(float4 s[3], float3 v) { return float3(dot(s[0].xyz, v), dot(s[1].xyz, v), dot(s[2].xyz, v)); }

// ---- depth collision against the last frame's linear depth ----
public struct DepthCamera {
    public float4 vp[4];     // the last frame's view-projection columns
    public float4 view[4];   // and view columns
    public float4 info;      // width, height, tan half fov, aspect
    public float4 info2;     // orthographic half height, orthographic flag, far plane, near plane
};
// true and the surface normal when a world point of `radius` went behind the depth within `thickness`; `row` texels a depth row
// source: own, manual 31 "Simulation"
public bool depth_hit(DepthCamera c, uint row, float thickness, float3 p, float radius, out float3 normal) {
    normal = float3(0, 1, 0);
    float4 clip = c.vp[0] * p.x + c.vp[1] * p.y + c.vp[2] * p.z + c.vp[3];
    if (clip.w <= 0.0) return false;
    float2 ndc = clip.xy / clip.w;
    if (any(abs(ndc) > 1.0)) return false;
    uint w = uint(c.info.x), h = uint(c.info.y);
    uint x = min(uint((ndc.x * 0.5 + 0.5) * float(w)), w - 1u), y = min(uint((0.5 - ndc.y * 0.5) * float(h)), h - 1u);
    float scene = gDepth[y * row + x];
    float3 view = (c.view[0] * p.x + c.view[1] * p.y + c.view[2] * p.z + c.view[3]).xyz;
    float eye = -view.z;
    if (eye + radius < scene || eye > scene + thickness) return false;
    // the surface normal from the neighbouring texels, in view space, back to world through the view's rotation
    uint x1 = min(x + 1u, w - 1u), y1 = min(y + 1u, h - 1u);
    float dx = gDepth[y * row + x1], dy = gDepth[y1 * row + x];
    float2 texel = float2(2.0 / float(w), 2.0 / float(h));
    float th = c.info.z, aspect = c.info.w;
    float2 n0 = ndc;
    float3 cc = c.info2.y > 0.5 ? float3(n0.x * aspect * c.info2.x, n0.y * c.info2.x, -scene) : float3(n0.x * th * aspect * scene, n0.y * th * scene, -scene);
    float3 cx = c.info2.y > 0.5 ? float3((n0.x + texel.x) * aspect * c.info2.x, n0.y * c.info2.x, -dx) : float3((n0.x + texel.x) * th * aspect * dx, n0.y * th * dx, -dx);
    float3 cy = c.info2.y > 0.5 ? float3(n0.x * aspect * c.info2.x, (n0.y - texel.y) * c.info2.x, -dy) : float3(n0.x * th * aspect * dy, (n0.y - texel.y) * th * dy, -dy);
    float3 vn = nz(cross(cy - cc, cx - cc));
    if (vn.z < 0.0) vn = -vn;
    // the view's rows are the world axes of the view: transpose of its rotation columns
    float3 r0 = float3(c.view[0].x, c.view[1].x, c.view[2].x);
    float3 r1 = float3(c.view[0].y, c.view[1].y, c.view[2].y);
    float3 r2 = float3(c.view[0].z, c.view[1].z, c.view[2].z);
    normal = nz(r0 * vn.x + r1 * vn.y + r2 * vn.z);
    return true;
}

// ---- the record and the live words ----
// record `slot` from float4 `base` of the records: position and roll, size and colour, velocity and frame, 3D rotation and flags
public void write_record(uint base, uint slot, float4 a, float4 b, float4 c, float4 d) {
    // source: own, manual 49 "The GPU form"
    uint at = base + slot * 4u;
    gParticleRecordsOut[at] = a; gParticleRecordsOut[at + 1u] = b; gParticleRecordsOut[at + 2u] = c; gParticleRecordsOut[at + 3u] = d;
}
// a graph record's pivot offset (the negated pivot, in sizes) in its last word: x and y in 11 bits of 1/256, z in 10 bits of 1/128
// source: own, manual 49 "The GPU form"
public uint pack_pivot(float3 offset) {
    int x = isfinite(offset.x) ? int(clamp(floor(offset.x * 256.0 + 0.5), -1024.0, 1023.0)) : 0;
    int y = isfinite(offset.y) ? int(clamp(floor(offset.y * 256.0 + 0.5), -1024.0, 1023.0)) : 0;
    int z = isfinite(offset.z) ? int(clamp(floor(offset.z * 128.0 + 0.5), -512.0, 511.0)) : 0;
    return (uint(x) & 0x7FFu) | ((uint(y) & 0x7FFu) << 11) | ((uint(z) & 0x3FFu) << 22);
}
// source: own, manual 49 "The GPU form"
public float3 unpack_pivot(uint w) {
    return float3(float(int(w << 21) >> 21) / 256.0, float(int(w << 10) >> 21) / 256.0, float(int(w) >> 22) / 128.0);
}
// one word per slot after `capacity` records that says whether it is alive: the compaction reads 4 bytes of it, not its record's 64
// source: own, manual 49 "The GPU form"
public void write_live_word(uint base, uint capacity, uint slot, bool live) {
    uint word = base + capacity * 4u + slot / 4u;
    float v = asfloat(live ? 1u : 0u);
    if ((slot & 3u) == 0u) gParticleRecordsOut[word].x = v;
    else if ((slot & 3u) == 1u) gParticleRecordsOut[word].y = v;
    else if ((slot & 3u) == 2u) gParticleRecordsOut[word].z = v;
    else gParticleRecordsOut[word].w = v;
}

// ==== the graph programs' operations (manual 49, "The GPU form"); the CPU form's interpreter computes the same ====

// a generated program's frame header (vfx/render.cpp, GraphFrame)
public struct GraphFrame {
    public uint4 counts;       // capacity, first serial, spawn, system seed
    public uint4 info;         // state rows, outputs, flags (1: shift, 2: depth, 4: colour), depth texels per row
    public float4 time;        // seconds of the frame, total seconds, 1 / the exposure on `color`, the exposure on the records' colour (programs that sample `color`)
    public uint4 more;         // sampler, phase, source base, rows to clear
    public uint4 offsets;      // state, events, properties and records in float4
    public float4 emitter[4];  // local to world columns
    public float4 shift[3];    // a floating origin's move
    public DepthCamera depth;
    public float4 local[4];    // world to local columns
    public uint4 color;        // the last frame's colour: width, height, words a row, flags (1: RGBA16F, 2: sRGB)
};
public static const uint kGraphShift = 1u, kGraphDepth = 2u, kGraphColor = 4u;
// the columns a world-space system passes where a local one passes its local-to-world matrix
public static const float4 kIdentityColumns[4] = { float4(1, 0, 0, 0), float4(0, 1, 0, 0), float4(0, 0, 1, 0), float4(0, 0, 0, 1) };

// Scalar arithmetic. source: own, manual 49 "The GPU form"
public float vg_mod(float a, float b) { return a - b * trunc(a / b); }
// source: own, manual 49 "The GPU form"
public float vg_round(float x) {
    if (abs(x) >= 8388608.0) return x;
    float r = floor(x + 0.5);
    if (r - x == 0.5 && r - 2.0 * floor(r * 0.5) != 0.0) r -= 1.0;
    return r;
}
// source: own, manual 49 "Inverse angles"
float vg_asin_core(float s) {
    float z = s * s;
    float p = 0.0457077873442662 + z * (0.0231422854222395 + z * 0.04376303954164151);
    return s * (z * (0.16666821529740225 + z * (0.07493077182878873 + z * p)));
}
// source: dlmf-trig, own, manual 49 "Inverse angles"
float vg_atan_quadrant(float a, bool mirror) {
    bool shallow = a <= 0.414213562373095;
    bool steep = a > 2.414213562373095;
    float quarter = 0.785398006439209;
    float base = shallow ? 0.0 : (steep ? 2.0 * quarter : quarter);
    float slope = shallow ? a : (steep ? -1.0 : a - 1.0) / (steep ? a : a + 1.0);
    float offset = mirror ? 4.0 * quarter - base : base;
    float t = mirror ? -slope : slope;
    float z = t * t;
    float p = -0.1382445382196481 + z * 0.07902598347118296;
    float correction = t * (z * (-0.3333275666942416 + z * (0.19971879314069352 + z * p)));
    return offset + (t + (correction + offset * 1.9984547708012716e-7));
}
// source: dlmf-trig, own, manual 49 "Inverse angles"
public float vg_asin(float x) {
    float a = abs(x);
    bool inner = a <= 0.5;
    float s = select(inner, x, sqrt(select(a < 1.0, 0.5 - 0.5 * a, 0.0)));
    float d = vg_asin_core(s);
    float outer = 0.5 * kPi - 2.0 * (s + (d + 2.1855694143368964e-8));
    return select(inner, s + d, select(x < 0.0, -outer, outer));
}
// source: dlmf-trig, own, manual 49 "Inverse angles"
public float vg_acos(float x) {
    float a = abs(x);
    bool inner = a <= 0.5;
    bool mirror = x < -0.5;
    float s = select(inner, x, sqrt(select(a < 1.0, 0.5 - 0.5 * a, 0.0)));
    float arc = s + (vg_asin_core(s) + select(mirror, 4.371138828673793e-8, 0.0));
    return select(inner, 0.5 * kPi - arc, select(mirror, kPi - 2.0 * arc, 2.0 * arc));
}
// source: own, manual 49 "Inverse angles"
public float vg_atan(float x) {
    float angle = vg_atan_quadrant(abs(x), false);
    return asfloat(asuint(angle) | (asuint(x) & 0x80000000u));
}
// source: own, manual 49 "Inverse angles"
public float vg_atan2(float y, float x) {
    if (x == 0.0) return y < 0.0 ? -0.5 * kPi : (y > 0.0 ? 0.5 * kPi : 0.0);
    float angle = vg_atan_quadrant(abs(y / x), x < 0.0);
    return asfloat(asuint(angle) | (asuint(y) & 0x80000000u));
}
// Scalar arithmetic. source: own, manual 49 "The GPU form"
public float vg_frac(float x) { return x - floor(x); }
// Scalar arithmetic. source: own, manual 49 "The GPU form"
public float vg_sign(float x) { return x > 0.0 ? 1.0 : (x < 0.0 ? -1.0 : 0.0); }
// Cubic interpolation. source: own, manual 49 "The GPU form"
public float vg_smoothstep(float e0, float e1, float x) { float t = saturate((x - e0) / (e1 - e0)); return t * t * (3.0 - 2.0 * t); }
// Clamp and truncate. source: own, manual 49 "The GPU form"
public uint vg_to_uint(float x) { return uint(clamp(x, 0.0, 4294967040.0)); }
// Clamp and truncate. source: own, manual 49 "The GPU form"
public int vg_to_int(float x) { return int(clamp(x, -2147483648.0, 2147483520.0)); }
// Bounded bit shift. source: own, manual 49 "The GPU form"
public uint vg_shl(uint a, uint b) { return b < 32u ? a << b : 0u; }
// Bounded bit shift. source: own, manual 49 "The GPU form"
public uint vg_shr(uint a, uint b) { return b < 32u ? a >> b : 0u; }
// source: own, manual 49 "The GPU form"
public float vg_random(uint seed, uint channel) { return random01(seed, channel); }
// source: weisstein-sphere
public float3 vg_random_direction(float u1, float u2) {
    float z = u1 * 2.0 - 1.0, a = u2 * 2.0 * kPi;
    float r = sqrt(max(0.0, 1.0 - z * z));
    return float3(r * cos(a), r * sin(a), z);
}
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float2 vg_rotate_2d(float2 uv, float2 center, float angle) {
    float2 d = uv - center;
    float c = cos(angle), s = sin(angle);
    return float2(d.x * c - d.y * s, d.x * s + d.y * c) + center;
}
// source: weisstein-rotation, own, manual 49 "The GPU form"
public float3 vg_rotate_3d(float3 p, float3 center, float3 axis, float angle) {
    float3 k = nz(axis), v = p - center;
    float c = cos(angle), s = sin(angle);
    return v * c + cross(k, v) * s + k * (dot(k, v) * (1.0 - c)) + center;
}
// column-major: x, y, z axes and the origin
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public void vg_look_at(float3 from, float3 to, float3 up, out float m[16]) {
    float3 z = nz(to - from);
    if (length(z) == 0.0) z = float3(0, 0, 1);
    float3 x = across(up, z, float3(1, 0, 0));
    float3 y = cross(z, x);
    m[0] = x.x; m[1] = x.y; m[2] = x.z; m[3] = 0.0;
    m[4] = y.x; m[5] = y.y; m[6] = y.z; m[7] = 0.0;
    m[8] = z.x; m[9] = z.y; m[10] = z.z; m[11] = 0.0;
    m[12] = from.x; m[13] = from.y; m[14] = from.z; m[15] = 1.0;
}
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 vg_transform_position(float m[16], float3 p) { return float3(m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12], m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13], m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14]); }
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 vg_transform_vector(float m[16], float3 v) { return float3(m[0] * v.x + m[4] * v.y + m[8] * v.z, m[1] * v.x + m[5] * v.y + m[9] * v.z, m[2] * v.x + m[6] * v.y + m[10] * v.z); }
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 vg_transform_direction(float m[16], float3 v) { return nz(vg_transform_vector(m, v)); }

// ---- noise: value (0), gradient (1) and cellular (2) in 1 to 3 dimensions, with derivatives ----
// source: own, manual 49 "The GPU form"
float lattice_value(int3 c) { return lattice(c.x, c.y, c.z, 0u); }
// source: own, manual 49 "The GPU form"
float3 lattice_gradient(int3 c, uint dims) {
    uint h = hash2(hash2(hash2(0x51ed27u, uint(c.x)), uint(c.y)), uint(c.z));
    float3 g = vg_random_direction(float(h >> 8) * (1.0 / 16777216.0), float(hash32(h) >> 8) * (1.0 / 16777216.0));
    if (dims == 1u) return float3(g.x >= 0.0 ? 1.0 : -1.0, 0, 0);
    if (dims == 2u) { float2 g2 = g.xy; float l = length(g2); return l > 0.0 ? float3(g2 / l, 0) : float3(1, 0, 0); }
    return g;
}
// source: own, manual 49 "The GPU form"
float3 lattice_point(int3 c, uint dims) {
    uint h = hash2(hash2(hash2(0x2c1b3u, uint(c.x)), uint(c.y)), uint(c.z));
    float3 o = float3(float(h >> 8), float(hash32(h) >> 8), float(hash32(h + 1u) >> 8)) * (1.0 / 16777216.0);
    if (dims < 3u) o.z = 0.0;
    if (dims < 2u) o.y = 0.0;
    return o;
}
// one octave in [-1, 1]: x the value, yzw its derivatives
// source: perlin2002, worley1996, own, manual 49 "The GPU form"
float4 noise_octave(float3 p, uint type, uint dims) {
    if (dims < 3u) p.z = 0.0;
    if (dims < 2u) p.y = 0.0;
    float3 f = floor(p);
    int3 i = int3(int(f.x), int(f.y), int(f.z));
    float3 r = p - f;
    if (type == 2u) {
        // cellular: the distance to the nearest feature point, 2 d - 1, and its gradient
        float best = 1e30;
        float3 toward = float3(0, 0, 0);
        int nz3 = dims == 3u ? 1 : 0, ny = dims >= 2u ? 1 : 0;
        for (int z = -nz3; z <= nz3; ++z)
            for (int y = -ny; y <= ny; ++y)
                for (int x = -1; x <= 1; ++x) {
                    int3 c = i + int3(x, y, z);
                    float3 d = (float3(float(x), float(y), float(z)) + lattice_point(c, dims)) - r;
                    float dd = dot(d, d);
                    if (dd < best) { best = dd; toward = d; }
                }
        float dist = sqrt(best);
        float3 grad = dist > 0.0 ? -toward / dist : float3(0, 0, 0);
        return float4(2.0 * dist - 1.0, 2.0 * grad);
    }
    float3 s = float3(smooth3(r.x), smooth3(r.y), smooth3(r.z));
    float3 ds = 6.0 * r * (1.0 - r);
    float v[8];
    float3 gr[8];
    for (uint k = 0u; k < 8u; ++k) {
        int3 o = int3(int(k & 1u), int((k >> 1u) & 1u), int((k >> 2u) & 1u));
        if (type == 1u) {
            float3 g = lattice_gradient(i + o, dims);
            v[k] = dot(g, r - float3(o));
            gr[k] = g;
        } else {
            v[k] = lattice_value(i + o);
            gr[k] = float3(0, 0, 0);
        }
    }
    // trilinear in the smoothed fractions; the derivative of each blend and of each corner's own value
    float a = v[0], b = v[1] - v[0], c = v[2] - v[0], d = v[4] - v[0], e = v[0] - v[1] - v[2] + v[3], ff = v[0] - v[2] - v[4] + v[6], g = v[0] - v[1] - v[4] + v[5],
          h = -v[0] + v[1] + v[2] - v[3] + v[4] - v[5] - v[6] + v[7];
    float value = a + b * s.x + c * s.y + d * s.z + e * s.x * s.y + ff * s.y * s.z + g * s.z * s.x + h * s.x * s.y * s.z;
    float3 deriv = ds * float3(b + e * s.y + g * s.z + h * s.y * s.z, c + e * s.x + ff * s.z + h * s.x * s.z, d + ff * s.y + g * s.x + h * s.x * s.y);
    float3 ga = gr[0], gb = gr[1] - gr[0], gc = gr[2] - gr[0], gd = gr[4] - gr[0], ge = gr[0] - gr[1] - gr[2] + gr[3], gf = gr[0] - gr[2] - gr[4] + gr[6], gg = gr[0] - gr[1] - gr[4] + gr[5],
           gh = -gr[0] + gr[1] + gr[2] - gr[3] + gr[4] - gr[5] - gr[6] + gr[7];
    deriv += ga + gb * s.x + gc * s.y + gd * s.z + ge * s.x * s.y + gf * s.y * s.z + gg * s.z * s.x + gh * s.x * s.y * s.z;
    if (dims < 3u) deriv.z = 0.0;
    if (dims < 2u) deriv.y = 0.0;
    return float4(value, deriv);
}
// fractal sum normalised by its amplitudes: value in [-1, 1] and the derivatives by the coordinate
// source: own, manual 49 "The GPU form"
public float4 vg_noise(float3 coord, float frequency, int octaves, float roughness, float lacunarity, uint mode) {
    uint type = mode & 15u, dims = clamp((mode >> 4u) & 15u, 1u, 3u);
    float4 sum = float4(0, 0, 0, 0);
    float amp = 1.0, freq = frequency, total = 0.0;
    int n = clamp(octaves, 1, 8);
    for (int o = 0; o < n; ++o) {
        float4 q = noise_octave(coord * freq, type, dims);
        sum += float4(q.x * amp, q.yzw * (amp * freq));
        total += amp;
        amp *= roughness;
        freq *= lacunarity;
    }
    return total > 0.0 ? sum / total : sum;
}
public static const float3 kCurlOffset1 = float3(31.416, 17.32, 4.71), kCurlOffset2 = float3(-11.34, 53.73, 27.11);
// the curl of three noise fields (two dimensions: of one, about z) times the amplitude
// source: bridson2007, own, manual 49 "The GPU form"
public float3 vg_curl_noise(float3 coord, float frequency, int octaves, float roughness, float lacunarity, float amplitude, uint mode) {
    uint dims = clamp((mode >> 4u) & 15u, 1u, 3u);
    float4 a = vg_noise(coord, frequency, octaves, roughness, lacunarity, mode);
    if (dims < 3u) return float3(a.z, -a.y, 0.0) * amplitude;
    float4 b = vg_noise(coord + kCurlOffset1, frequency, octaves, roughness, lacunarity, mode);
    float4 c = vg_noise(coord + kCurlOffset2, frequency, octaves, roughness, lacunarity, mode);
    return float3(c.z - b.w, a.w - c.y, b.y - a.z) * amplitude;
}
// Turbulence's field: three noise values of the position in the oriented box's unit space (center, angles in degrees, size)
// source: own, manual 49 "The GPU form"
public float3 vg_field_noise(float3 p, float box[9], float frequency, int octaves, float roughness, float lacunarity, uint type) {
    float3 center = float3(box[0], box[1], box[2]), angles = radians(float3(box[3], box[4], box[5])), size = float3(box[6], box[7], box[8]);
    float3 q = euler_unrotate(angles, p - center);
    q = float3(size.x != 0.0 ? q.x / size.x : 0.0, size.y != 0.0 ? q.y / size.y : 0.0, size.z != 0.0 ? q.z / size.z : 0.0);
    uint mode = type | (3u << 4u);
    return float3(vg_noise(q, frequency, octaves, roughness, lacunarity, mode).x, vg_noise(q + kCurlOffset1, frequency, octaves, roughness, lacunarity, mode).x,
                  vg_noise(q + kCurlOffset2, frequency, octaves, roughness, lacunarity, mode).x);
}

// ---- position shapes: six lanes, position then direction; every axis of a shape is +y ----
// the radius of a placement: surface 0, volume 1, thickness absolute 2, thickness relative 3; `power` 2 for areas, 3 for volumes
float placed_radius(float r, float thickness, uint placement, float u, float power) {
    // source: own, manual 31 "Simulation"
    if (placement == 0u) return r;
    float inner = placement == 1u ? 0.0 : (placement == 2u ? max(r - thickness, 0.0) : r * saturate(1.0 - thickness));
    float a = pow(inner, power), b = pow(r, power);
    return pow(a + (b - a) * u, 1.0 / power);
}
// source: weisstein-sphere, own, manual 49 "The GPU form"
public void vg_sample_shape(float s[10], float arc, float thickness, float3 u, uint mode, uint placement, out float o[6]) {
    uint shape = mode & 255u;
    bool volume_height = (mode & 256u) != 0u;
    float3 pos = float3(0, 0, 0), dir = float3(0, 1, 0);
    if (shape == 0u) {
        // sphere: center, radius
        float z = 1.0 - 2.0 * u.x, phi = arc * u.y;
        float rr = sqrt(max(0.0, 1.0 - z * z));
        dir = float3(rr * cos(phi), z, rr * sin(phi));
        pos = float3(s[0], s[1], s[2]) + dir * placed_radius(s[3], thickness, placement, u.z, 3.0);
    } else if (shape == 1u || shape == 6u) {
        // circle: center, angles, radius; torus: center, angles, major radius, minor radius
        float phi = arc * u.x;
        float3 ring = float3(cos(phi), 0.0, sin(phi));
        float3 e = radians(float3(s[3], s[4], s[5]));
        if (shape == 1u) {
            dir = euler_rotate(e, ring);
            pos = float3(s[0], s[1], s[2]) + euler_rotate(e, ring * placed_radius(s[6], thickness, placement, u.y, 2.0));
        } else {
            float psi = 2.0 * kPi * u.y;
            float3 tube = float3(cos(psi) * cos(phi), sin(psi), cos(psi) * sin(phi));
            dir = euler_rotate(e, tube);
            pos = float3(s[0], s[1], s[2]) + euler_rotate(e, ring * s[6] + tube * placed_radius(s[7], thickness, placement, u.z, 2.0));
        }
    } else if (shape == 2u) {
        // cone: center, angles, base radius, top radius, height; its base on the xz plane
        float phi = arc * u.x;
        float h = volume_height ? s[8] * u.y : 0.0;
        float t = s[8] != 0.0 ? h / s[8] : 0.0;
        float r = s[6] + (s[7] - s[6]) * t;
        float3 ring = float3(cos(phi), 0.0, sin(phi));
        float3 e = radians(float3(s[3], s[4], s[5]));
        dir = euler_rotate(e, nz(float3(ring.x * (s[7] - s[6]), s[8], ring.z * (s[7] - s[6]))));
        pos = float3(s[0], s[1], s[2]) + euler_rotate(e, ring * placed_radius(r, thickness, placement, u.z, 2.0) + float3(0.0, h, 0.0));
    } else if (shape == 3u || shape == 4u) {
        // box: center, size; oriented box: center, angles, size
        float3 center = float3(s[0], s[1], s[2]);
        float3 e = shape == 4u ? radians(float3(s[3], s[4], s[5])) : float3(0, 0, 0);
        float3 half = (shape == 4u ? float3(s[6], s[7], s[8]) : float3(s[3], s[4], s[5])) * 0.5;
        float3 local;
        if (placement == 1u) {
            local = (u - 0.5) * 2.0 * half;
            dir = nz(local);
        } else {
            float fs = u.x * 6.0;
            uint face = min(uint(fs), 5u);
            float f = fs - float(face);
            uint axis = face % 3u;
            float side = face < 3u ? -1.0 : 1.0;
            float h = axis == 0u ? half.x : (axis == 1u ? half.y : half.z);
            float depth = placement == 0u ? 0.0 : (placement == 2u ? min(thickness, h) * f : saturate(thickness) * h * f);
            float a = (u.y - 0.5) * 2.0, b = (u.z - 0.5) * 2.0;
            if (axis == 0u) { local = float3(side * (h - depth), a * half.y, b * half.z); dir = float3(side, 0, 0); }
            else if (axis == 1u) { local = float3(a * half.x, side * (h - depth), b * half.z); dir = float3(0, side, 0); }
            else { local = float3(a * half.x, b * half.y, side * (h - depth)); dir = float3(0, 0, side); }
        }
        dir = euler_rotate(e, dir);
        pos = center + euler_rotate(e, local);
    } else if (shape == 5u) {
        // line: start, end
        float3 a = float3(s[0], s[1], s[2]), b = float3(s[3], s[4], s[5]);
        pos = a + (b - a) * u.x;
        dir = nz(b - a);
    }
    o[0] = pos.x; o[1] = pos.y; o[2] = pos.z; o[3] = dir.x; o[4] = dir.y; o[5] = dir.z;
}
// an index into `count` places by wrap (0), clamp (1) or mirror (2)
// source: own, manual 31 "Simulation"
uint sequence_index(uint i, uint count, uint wrap) {
    uint n = max(count, 1u);
    if (wrap == 1u) return min(i, n - 1u);
    if (wrap == 2u && n > 1u) { uint period = 2u * n - 2u; uint m = i % period; return m < n ? m : period - m; }
    return i % n;
}
// line: start, end, count; circle: center, normal, up, radius, count; grid: origin, axis x, y, z, counts x, y, z
// source: own, manual 49 "The GPU form"
public void vg_sequential_line(uint index, float3 start, float3 end, uint count, uint wrap, out float o[6]) {
    uint i = sequence_index(index, count, wrap);
    float t = count > 1u ? float(i) / float(count - 1u) : 0.0;
    float3 p = start + (end - start) * t, d = nz(end - start);
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = d.x; o[4] = d.y; o[5] = d.z;
}
// source: own, manual 49 "The GPU form"
public void vg_sequential_circle(uint index, float3 center, float3 normal, float3 up, float radius, uint count, uint wrap, out float o[6]) {
    uint i = sequence_index(index, count, wrap);
    float a = 2.0 * kPi * float(i) / float(max(count, 1u));
    float3 n = nz(normal);
    if (length(n) == 0.0) n = float3(0, 1, 0);
    float3 x = nz(up - n * dot(up, n));
    if (length(x) == 0.0) x = across(n, float3(0, 0, 1), float3(1, 0, 0));
    float3 y = cross(n, x);
    float3 d = x * cos(a) + y * sin(a);
    float3 p = center + d * radius;
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = d.x; o[4] = d.y; o[5] = d.z;
}
// source: own, manual 49 "The GPU form"
public void vg_sequential_grid(uint index, float3 origin, float3 ax, float3 ay, float3 az, uint cx, uint cy, uint cz, uint wrap, out float o[6]) {
    uint nx = max(cx, 1u), ny = max(cy, 1u), nzc = max(cz, 1u);
    uint i = sequence_index(index, nx * ny * nzc, wrap);
    uint ix = i % nx, iy = (i / nx) % ny, iz = i / (nx * ny);
    float3 p = origin + ax * (nx > 1u ? float(ix) / float(nx - 1u) : 0.0) + ay * (ny > 1u ? float(iy) / float(ny - 1u) : 0.0) + az * (nzc > 1u ? float(iz) / float(nzc - 1u) : 0.0);
    float3 d = nz(p - origin);
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = d.x; o[4] = d.y; o[5] = d.z;
}

// ---- collision: ten lanes, position, velocity, normal, hit ----
// the penetration of a sphere of `r` at q into a shape (plane 0, sphere 1, box 2, cone 3) and the normal out of it; inverted keeps it inside
bool shape_penetration(float s[10], uint shape, bool inverted, float3 q, float r, out float3 n, out float depth) {
    // source: own, manual 31 "Simulation"
    n = float3(0, 1, 0);
    depth = 0.0;
    if (shape == 0u) {
        float3 at = float3(s[0], s[1], s[2]), normal = nz(float3(s[3], s[4], s[5]));
        float d = dot(q - at, normal);
        if (inverted) { normal = -normal; d = -d; }
        n = normal;
        depth = r - d;
        return depth > 0.0;
    }
    if (shape == 1u) {
        float3 c = float3(s[0], s[1], s[2]);
        float3 v = q - c;
        float l = length(v);
        float3 out_dir = l > 0.0 ? v / l : float3(0, 1, 0);
        if (!inverted) { n = out_dir; depth = s[3] + r - l; }
        else { n = -out_dir; depth = l - (s[3] - r); }
        return depth > 0.0;
    }
    if (shape == 2u) {
        float3 c = float3(s[0], s[1], s[2]), half = float3(s[3], s[4], s[5]) * 0.5;
        float3 d = q - c;
        if (!inverted) {
            float3 pen = half + r - abs(d);
            if (pen.x <= 0.0 || pen.y <= 0.0 || pen.z <= 0.0) return false;
            if (pen.x <= pen.y && pen.x <= pen.z) { n = float3(d.x >= 0.0 ? 1.0 : -1.0, 0, 0); depth = pen.x; }
            else if (pen.y <= pen.z) { n = float3(0, d.y >= 0.0 ? 1.0 : -1.0, 0); depth = pen.y; }
            else { n = float3(0, 0, d.z >= 0.0 ? 1.0 : -1.0); depth = pen.z; }
            return true;
        }
        float3 over = abs(d) - (half - r);
        if (over.x <= 0.0 && over.y <= 0.0 && over.z <= 0.0) return false;
        if (over.x >= over.y && over.x >= over.z) { n = float3(d.x >= 0.0 ? -1.0 : 1.0, 0, 0); depth = over.x; }
        else if (over.y >= over.z) { n = float3(0, d.y >= 0.0 ? -1.0 : 1.0, 0); depth = over.y; }
        else { n = float3(0, 0, d.z >= 0.0 ? -1.0 : 1.0); depth = over.z; }
        return true;
    }
    if (shape == 3u) {
        // cone: center, angles, base radius, top radius, height, along its +y
        float3 e = radians(float3(s[3], s[4], s[5]));
        float3 l = euler_unrotate(e, q - float3(s[0], s[1], s[2]));
        float h = s[8];
        float t = h != 0.0 ? saturate(l.y / h) : 0.0;
        float radius = s[6] + (s[7] - s[6]) * t;
        float rho = length(l.xz);
        float3 radial = rho > 0.0 ? float3(l.x / rho, 0.0, l.z / rho) : float3(1, 0, 0);
        float3 ln;
        if (!inverted) {
            if (l.y < -r || l.y > h + r || rho > radius + r) return false;
            float side = radius + r - rho, below = l.y + r, above = h + r - l.y;
            if (side <= below && side <= above) { ln = radial; depth = side; }
            else if (below <= above) { ln = float3(0, -1, 0); depth = below; }
            else { ln = float3(0, 1, 0); depth = above; }
        } else {
            float side = rho - (radius - r), below = r - l.y, above = l.y - (h - r);
            depth = max(side, max(below, above));
            if (depth <= 0.0) return false;
            ln = side >= below && side >= above ? -radial : (below >= above ? float3(0, 1, 0) : float3(0, -1, 0));
        }
        n = euler_rotate(e, ln);
        return true;
    }
    return false;
}
// p and v this step, `params` bounce, friction, radius, a random in [0, 1); the predicted point p + v dt is pushed out of the shape
// source: own, manual 49 "The GPU form"
public void vg_collide(float3 p, float3 v, float s[10], float4 params, float dt, uint shape, uint flags, GraphFrame frame, float4 to_world[4], out float o[10]) {
    float3 q = p + v * dt;
    float3 n;
    float depth;
    bool hit;
    if (shape == 5u) {
        // the depth buffer: `s[0]` the surface thickness; the test in world space (`to_world` identity for a world system)
        hit = false;
        n = float3(0, 1, 0);
        depth = 0.0;
        if ((frame.info.z & kGraphDepth) != 0u) {
            float3 wq = matrix_point(to_world, q);
            float3 wn;
            hit = depth_hit(frame.depth, frame.info.w, s[0], wq, params.z, wn);
            float3 c0 = to_world[0].xyz, c1 = to_world[1].xyz, c2 = to_world[2].xyz;
            n = nz(float3(dot(c0, wn), dot(c1, wn), dot(c2, wn)));
            depth = hit ? max(dot(v, -n) * dt, 0.0) : 0.0;
        }
    } else {
        hit = shape_penetration(s, shape, (flags & 1u) != 0u, q, params.z, n, depth);
    }
    vg_collide_response(p, v, n, depth, hit, params, flags, o);
}
// a hit's answer: p pushed out along n by its depth, the normal speed reflected by the bounce and the tangent kept by one minus the friction
// source: own, manual 49 "The GPU form"
public void vg_collide_response(float3 p, float3 v, float3 n, float depth, bool hit, float4 params, uint flags, out float o[10]) {
    float3 np = p, nv = v;
    if (hit) {
        if ((flags & 2u) != 0u) {
            float3 t = across(n, float3(0, 1, 0), float3(1, 0, 0));
            n = nz(n + t * ((params.w - 0.5) * 0.5));
        }
        np = p + n * depth;
        float vn = dot(v, n);
        if (vn < 0.0) nv = (v - n * vn) * (1.0 - saturate(params.y)) - n * (vn * params.x);
    }
    o[0] = np.x; o[1] = np.y; o[2] = np.z; o[3] = nv.x; o[4] = nv.y; o[5] = nv.z; o[6] = n.x; o[7] = n.y; o[8] = n.z; o[9] = hit ? 1.0 : 0.0;
}
// sphere 1 (center, radius), box 2 (center, size)
// source: own, manual 49 "The GPU form"
public bool vg_inside(float s[10], float3 p, uint shape) {
    if (shape == 1u) return length(p - float3(s[0], s[1], s[2])) <= s[3];
    float3 d = abs(p - float3(s[0], s[1], s[2]));
    float3 half = float3(s[3], s[4], s[5]) * 0.5;
    return d.x <= half.x && d.y <= half.y && d.z <= half.z;
}
// the velocity toward the sphere's surface: attraction speed and force far from it, stick force within the stick distance
// source: own, manual 49 "The GPU form"
public float3 vg_conform_sphere(float3 p, float3 v, float s[10], float4 params, float dt) {
    float3 to = float3(s[0], s[1], s[2]) - p;
    float l = length(to);
    float surface = l - s[3];
    float3 dir = to / max(l, 0.0001);
    float normal_speed = dot(dir, v);
    float ratio = vg_smoothstep(0.0, params.z * 2.0, abs(surface));
    float target = vg_sign(surface) * params.x * ratio;
    float delta = target - normal_speed;
    float force = params.w + (params.y - params.w) * ratio;
    return v + dir * (vg_sign(delta) * min(abs(delta), dt * force));
}
// x, y and z axes of a quad: fixed axis 0 (a the up axis), look at 1 (a the position), advanced 2 (a, b by `axes` zy yz zx xz xy yx)
// source: own, manual 49 "Orientation"
public void vg_orient(float3 p, float3 v, float3 a, float3 b, float3 camera, uint mode, uint axes, out float o[9]) {
    float3 x = float3(1, 0, 0), y = float3(0, 1, 0), z = float3(0, 0, 1);
    if (mode == 0u) {
        y = nz(a);
        if (length(y) == 0.0) y = float3(0, 1, 0);
        float3 f = camera - p;
        f = nz(f - y * dot(f, y));
        if (length(f) == 0.0) f = across(y, float3(1, 0, 0), float3(0, 0, 1));
        z = f;
        x = cross(y, z);
    } else if (mode == 1u) {
        z = nz(a - p);
        if (length(z) == 0.0) z = float3(0, 0, 1);
        x = across(float3(0, 1, 0), z, float3(1, 0, 0));
        y = cross(z, x);
    } else {
        float3 primary = nz(a);
        uint first = axes == 0u || axes == 2u ? 2u : (axes == 1u || axes == 5u ? 1u : 0u);
        if (length(primary) == 0.0) primary = first == 0u ? float3(1, 0, 0) : (first == 1u ? float3(0, 1, 0) : float3(0, 0, 1));
        float3 second = b - primary * dot(b, primary);
        float3 fallback = first == 1u ? float3(0, 0, 1) : float3(0, 1, 0);
        second = length(second) > 1e-6 ? normalize(second) : across(primary, across(fallback, primary, float3(1, 0, 0)), fallback);
        if (axes == 0u) { z = primary; y = second; x = cross(y, z); }
        else if (axes == 1u) { y = primary; z = second; x = cross(y, z); }
        else if (axes == 2u) { z = primary; x = second; y = cross(z, x); }
        else if (axes == 3u) { x = primary; z = second; y = cross(z, x); }
        else if (axes == 4u) { x = primary; y = second; z = cross(x, y); }
        else { y = primary; x = second; z = cross(x, y); }
    }
    o[0] = x.x; o[1] = x.y; o[2] = x.z; o[3] = y.x; o[4] = y.y; o[5] = y.z; o[6] = z.x; o[7] = z.y; o[8] = z.z;
}
// 1 beyond the fade-in distance from the camera, 0 at the fade-out distance and nearer
// source: own, manual 49 "The GPU form"
public float vg_camera_fade(float3 p, float3 camera, float2 fade) {
    float d = length(p - camera);
    float span = fade.x - fade.y;
    return span > 0.0 ? saturate((d - fade.y) / span) : (d > fade.y ? 1.0 : 0.0);
}
// euler_rotate's columns, the images of x, y and z, from one set of sines and cosines
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public void vg_euler_axes(float3 e, out float3 ex, out float3 ey, out float3 ez) {
    float cz = cos(e.z), sz = sin(e.z), cx = cos(e.x), sx = sin(e.x), cy = cos(e.y), sy = sin(e.y);
    float3 a = float3(cz, sz * cx, sz * sx), b = float3(-sz, cz * cx, cz * sx), c = float3(0.0, -sx, cx);
    ex = float3(a.x * cy + a.z * sy, a.y, -a.x * sy + a.z * cy);
    ey = float3(b.x * cy + b.z * sy, b.y, -b.x * sy + b.z * cy);
    ez = float3(c.x * cy + c.z * sy, c.y, -c.x * sy + c.z * cy);
}
// a record's 3D rotation (radians, euler_rotate's order) from orthonormal axes
// Vector and matrix algebra. source: own, manual 49 "The GPU form"
public float3 vg_axes_euler(float3 ax, float3 ay, float3 az) {
    float x = vg_asin(clamp(-az.y, -1.0, 1.0));
    return float3(x, vg_atan2(az.x, az.z), vg_atan2(ax.y, ay.y));
}
