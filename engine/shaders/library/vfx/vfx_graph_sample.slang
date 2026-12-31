// The VFX graph's samplers on the GPU form (manual 49): mesh and point cache sets, signed distance and vector fields,
// 3D and cube textures, the last frame's depth and colour. Generated programs that sample import it; the CPU form's twins are in graph_ops.cpp.
module vfx_graph_sample;
import vfx_sim;
import bindless;
import bindless_volume;

// sample sets: per set a header row (vertices, triangles), three rows a vertex (position and u, normal and v, colour), a row a triangle
// (its three indices and the running sum of the areas); a handle is the header's row plus one, 0 for none
public StructuredBuffer<float4> gSamples;
// the last frame's opaque colour: rows of texels, two words a texel (RGBA16F) or one (RGBA8, sRGB or linear)
public StructuredBuffer<uint> gColor;

// ---- mesh and point cache sets (mesh_point in graph_ops.cpp) ----
// source: own, manual 49 "Meshes and point caches"
void set_vertex(uint h, uint nv, uint v, out float3 p, out float3 n, out float4 c, out float2 uv) {
    uint at = h + (v % nv) * 3u;
    float4 a = gSamples[at], b = gSamples[at + 1u];
    p = a.xyz; n = b.xyz; c = gSamples[at + 2u]; uv = float2(a.w, b.w);
}
// position, normal, colour and uv of a set's vertex 0, edge 1 or surface 2 by `index`
// source: osada2002, own, manual 49 "Meshes and point caches"
public void vg_mesh_point(uint h, uint index, uint place, out float o[12]) {
    float3 p = float3(0, 0, 0), n = float3(0, 1, 0);
    float4 c = float4(1, 1, 1, 1);
    float2 uv = float2(0, 0);
    uint4 head = h != 0u ? asuint(gSamples[h - 1u]) : uint4(0, 0, 0, 0);
    uint nv = head.x, nt = head.y;
    if (nv > 0u) {
        uint tri = h + nv * 3u;
        if (place == 0u || nt == 0u) {
            set_vertex(h, nv, index % nv, p, n, c, uv);
        } else if (place == 1u) {
            uint t = index % nt, e = hash32(index) % 3u;
            float f = float(hash32(index ^ 0x9e3779b9u) >> 8) * (1.0 / 16777216.0);
            uint4 ix = asuint(gSamples[tri + t]);
            uint a = e == 0u ? ix.x : (e == 1u ? ix.y : ix.z), b = e == 0u ? ix.y : (e == 1u ? ix.z : ix.x);
            float3 pa, na, pb, nb;
            float4 ca, cb;
            float2 ua, ub;
            set_vertex(h, nv, a, pa, na, ca, ua);
            set_vertex(h, nv, b, pb, nb, cb, ub);
            p = pa + (pb - pa) * f; n = nz(na + (nb - na) * f); c = ca + (cb - ca) * f; uv = ua + (ub - ua) * f;
        } else {
            uint t = index % nt;
            float total = gSamples[tri + nt - 1u].w;
            if (total > 0.0) {
                float u = float(hash32(index) >> 8) * (1.0 / 16777216.0) * total;
                uint lo = 0u, hi = nt - 1u;
                while (lo < hi) { uint mid = (lo + hi) / 2u; if (gSamples[tri + mid].w > u) hi = mid; else lo = mid + 1u; }
                t = lo;
            }
            float r1 = float(hash32(index ^ 0x85ebca6bu) >> 8) * (1.0 / 16777216.0), r2 = float(hash32(index ^ 0xc2b2ae35u) >> 8) * (1.0 / 16777216.0);
            float s = sqrt(r1), b0 = 1.0 - s, b1 = s * (1.0 - r2), b2 = s * r2;
            uint4 ix = asuint(gSamples[tri + t]);
            float3 p0, n0, p1, n1, p2, n2;
            float4 c0, c1, c2;
            float2 u0, u1, u2;
            set_vertex(h, nv, ix.x, p0, n0, c0, u0);
            set_vertex(h, nv, ix.y, p1, n1, c1, u1);
            set_vertex(h, nv, ix.z, p2, n2, c2, u2);
            p = p0 * b0 + p1 * b1 + p2 * b2; n = nz(n0 * b0 + n1 * b1 + n2 * b2); c = c0 * b0 + c1 * b1 + c2 * b2; uv = u0 * b0 + u1 * b1 + u2 * b2;
        }
    }
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = n.x; o[4] = n.y; o[5] = n.z; o[6] = c.x; o[7] = c.y; o[8] = c.z; o[9] = c.w; o[10] = uv.x; o[11] = uv.y;
}
// a point cache's point `index` (wrapped): position, colour and the point count
// source: own, manual 49 "Meshes and point caches"
public void vg_point_cache(uint h, uint index, out float o[8]) {
    uint nv = h != 0u ? asuint(gSamples[h - 1u]).x : 0u;
    float3 p = float3(0, 0, 0), n;
    float4 c = float4(1, 1, 1, 1);
    float2 uv;
    if (nv > 0u) set_vertex(h, nv, index, p, n, c, uv);
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = c.x; o[4] = c.y; o[5] = c.z; o[6] = c.w; o[7] = float(nv);
}
// Position (Point Cache): the point and its normal
// source: own, manual 49 "Meshes and point caches"
public void vg_point_cache_position(uint h, uint index, out float o[6]) {
    uint nv = h != 0u ? asuint(gSamples[h - 1u]).x : 0u;
    float3 p = float3(0, 0, 0), n = float3(0, 1, 0);
    float4 c;
    float2 uv;
    if (nv > 0u) set_vertex(h, nv, index, p, n, c, uv);
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = n.x; o[4] = n.y; o[5] = n.z;
}

// ---- 3D and cube textures ----
// handle 0 (no texture of the kind: none given, unbound, another kind) reads zero; index 0 is the device's white 2D texture

// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
public float4 vg_texture_3d(uint t, uint sampler, float3 uvw, float level) { return t != 0u ? bindless_texture_3d(t).SampleLevel(bindless_sampler(sampler), uvw, level) : float4(0, 0, 0, 0); }
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
public float4 vg_cubemap(uint t, uint sampler, float3 direction, float level) { return t != 0u ? bindless_texture_cube(t).SampleLevel(bindless_sampler(sampler), direction, level) : float4(0, 0, 0, 0); }
// the distance a missing field reads: far outside, no direction
public static const float kNoField = 1.0e9;

// ---- signed distance and vector fields in an oriented box (center, angles in degrees, size) ----
// the box's local point of p

// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
float3 box_local(float box[9], float3 p) { return euler_unrotate(radians(float3(box[3], box[4], box[5])), p - float3(box[0], box[1], box[2])); }
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
float3 box_size(float box[9]) { return float3(box[6], box[7], box[8]); }
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
float3 box_point(float box[9], float3 local) { return euler_rotate(radians(float3(box[3], box[4], box[5])), local) + float3(box[0], box[1], box[2]); }
// one texel's distance: the red and green bytes a 16-bit value over [-1, 1] of the box's largest side
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
float sdf_texel(Texture3D t, int3 at, int3 dims) {
    float4 v = t.Load(int4(clamp(at, int3(0, 0, 0), dims - 1), 0));
    float hi = floor(v.x * 255.0 + 0.5), lo = floor(v.y * 255.0 + 0.5);
    return (hi * 256.0 + lo) * (2.0 / 65535.0) - 1.0;
}
// the field's distance at box-local point l in the box's largest sides: eight texels blended, a point outside the box adds its distance to it
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
float sdf_field(Texture3D t, int3 dims, float3 size, float3 l) {
    float3 half_size = abs(size) * 0.5;
    float3 inside = clamp(l, -half_size, half_size);
    float3 uvw = float3(half_size.x > 0.0 ? inside.x / (2.0 * half_size.x) : 0.0, half_size.y > 0.0 ? inside.y / (2.0 * half_size.y) : 0.0, half_size.z > 0.0 ? inside.z / (2.0 * half_size.z) : 0.0) + 0.5;
    float3 x = uvw * float3(dims) - 0.5;
    float3 f0 = floor(x);
    float3 f = x - f0;
    int3 i = int3(f0);
    float d000 = sdf_texel(t, i, dims), d100 = sdf_texel(t, i + int3(1, 0, 0), dims), d010 = sdf_texel(t, i + int3(0, 1, 0), dims), d110 = sdf_texel(t, i + int3(1, 1, 0), dims);
    float d001 = sdf_texel(t, i + int3(0, 0, 1), dims), d101 = sdf_texel(t, i + int3(1, 0, 1), dims), d011 = sdf_texel(t, i + int3(0, 1, 1), dims), d111 = sdf_texel(t, i + int3(1, 1, 1), dims);
    float a = lerp(lerp(d000, d100, f.x), lerp(d010, d110, f.x), f.y), b = lerp(lerp(d001, d101, f.x), lerp(d011, d111, f.x), f.y);
    float largest = max(max(abs(size.x), abs(size.y)), abs(size.z));
    return lerp(a, b, f.z) * largest + length(l - inside);
}
// the signed distance (negative inside) and the outward direction at p in the system's space
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
public float vg_sdf(uint h, float box[9], float3 p, out float3 direction) {
    direction = float3(0, 0, 0);
    if (h == 0u) return kNoField;
    Texture3D t = bindless_texture_3d(h);
    uint w, ht, d;
    t.GetDimensions(w, ht, d);
    int3 dims = int3(int(max(w, 1u)), int(max(ht, 1u)), int(max(d, 1u)));
    float3 size = box_size(box), l = box_local(box, p);
    float3 step = abs(size) / float3(dims);
    float dist = sdf_field(t, dims, size, l);
    float3 g = float3(sdf_field(t, dims, size, l + float3(step.x, 0, 0)) - sdf_field(t, dims, size, l - float3(step.x, 0, 0)),
                      sdf_field(t, dims, size, l + float3(0, step.y, 0)) - sdf_field(t, dims, size, l - float3(0, step.y, 0)),
                      sdf_field(t, dims, size, l + float3(0, 0, step.z)) - sdf_field(t, dims, size, l - float3(0, 0, step.z))) / (2.0 * max(step, float3(1e-9, 1e-9, 1e-9)));
    direction = nz(euler_rotate(radians(float3(box[3], box[4], box[5])), g));
    return dist;
}
// Sample Signed Distance Field: distance, direction
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
public void vg_sample_sdf(uint h, float box[9], float3 p, out float o[4]) {
    float3 dir;
    float d = vg_sdf(h, box, p, dir);
    o[0] = d; o[1] = dir.x; o[2] = dir.y; o[3] = dir.z;
}
// Position (Signed Distance Field): a point of the box by three randoms moved onto the surface along the field (surface 0), kept when
// inside (volume 1), or the surface point moved inwards by a random share of the thickness (absolute 2, of the largest side 3)
public void vg_position_sdf(uint h, float box[9], float thickness, float3 u, uint placement, out float o[6]) {
    // source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
    float3 p = box_point(box, (u - 0.5) * box_size(box));
    float3 dir;
    float d = vg_sdf(h, box, p, dir);
    if (h != 0u && (placement != 1u || d > 0.0)) {
        for (uint k = 0u; k < 8u; ++k) { p -= dir * d; d = vg_sdf(h, box, p, dir); }
        p -= dir * d;
    }
    if (h != 0u && placement >= 2u) {
        float largest = max(max(abs(box[6]), abs(box[7])), abs(box[8]));
        float depth = thickness * float(hash2(asuint(u.x) ^ asuint(u.y), asuint(u.z)) >> 8) * (1.0 / 16777216.0) * (placement == 3u ? largest : 1.0);
        p -= dir * depth;
    }
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = dir.x; o[4] = dir.y; o[5] = dir.z;
}
// Conform to Signed Distance Field: vg_conform_sphere's law with the field's distance and direction
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
public float3 vg_conform_sdf(float3 p, float3 v, uint h, float box[9], float4 params, float dt) {
    float3 g;
    float surface = vg_sdf(h, box, p, g);
    if (h == 0u) return v;
    float3 dir = -g;
    float normal_speed = dot(dir, v);
    float ratio = vg_smoothstep(0.0, params.z * 2.0, abs(surface));
    float target = vg_sign(surface) * params.x * ratio;
    float delta = target - normal_speed;
    float force = params.w + (params.y - params.w) * ratio;
    return v + dir * (vg_sign(delta) * min(abs(delta), dt * force));
}
// Collide with Signed Distance Field: the path p to p + v dt in four steps, the first point inside the field (inverted: outside it) pushed
// out with the direction read there, vg_collide's response; no field, no hit
public void vg_collide_sdf(float3 p, float3 v, uint h, float box[9], float4 params, float dt, uint flags, out float o[10]) {
    // source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
    bool inverted = (flags & 1u) != 0u;
    float3 n = float3(0, 1, 0);
    float depth = 0.0;
    bool hit = false;
    for (uint k = 1u; h != 0u && k <= 4u && !hit; ++k) {
        float3 g;
        float d = vg_sdf(h, box, p + v * (dt * float(k) * 0.25), g);
        n = inverted ? -g : g;
        depth = inverted ? d + params.z : params.z - d;
        hit = depth > 0.0;
    }
    vg_collide_response(p, v, n, depth, hit, params, flags, o);
}
// Vector Field Force's field: the texture's vector at p's place in the box, turned with the box; unsigned normalized maps [0, 1] to [-1, 1]
// source: own, manual 49 "Signed distance and vector fields, 3D and cube textures"
public float3 vg_vector_field(uint h, uint sampler, float box[9], float3 p, uint is_signed) {
    if (h == 0u) return float3(0, 0, 0);
    float3 size = box_size(box), l = box_local(box, p);
    float3 uvw = float3(size.x != 0.0 ? l.x / size.x : 0.0, size.y != 0.0 ? l.y / size.y : 0.0, size.z != 0.0 ? l.z / size.z : 0.0) + 0.5;
    float3 f = bindless_texture_3d(h).SampleLevel(bindless_sampler(sampler), uvw, 0.0).xyz;
    if (is_signed == 0u) f = f * 2.0 - 1.0;
    return euler_rotate(radians(float3(box[3], box[4], box[5])), f);
}

// ---- the last frame's depth and colour (uv: 0 at the top left) ----
// the view-space point of depth `d` under uv
float3 depth_view_point(DepthCamera c, float2 uv, float d) {
    // source: own, manual 49 "The scene's depth and colour"
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return c.info2.y > 0.5 ? float3(ndc.x * c.info.w * c.info2.x, ndc.y * c.info2.x, -d) : float3(ndc.x * c.info.z * c.info.w * d, ndc.y * c.info.z * d, -d);
}
// a view-space point or vector into world space: the view's rotation transposed
// source: own, manual 49 "The scene's depth and colour"
float3 view_to_world(DepthCamera c, float3 v, bool point) {
    float3 t = point ? v - c.view[3].xyz : v;
    return float3(dot(float3(c.view[0].x, c.view[0].y, c.view[0].z), t), dot(float3(c.view[1].x, c.view[1].y, c.view[1].z), t), dot(float3(c.view[2].x, c.view[2].y, c.view[2].z), t));
}
// source: own, manual 49 "The scene's depth and colour"
float3 world_to_system(GraphFrame f, float3 p, bool point, bool world) {
    if (world) return p;
    return point ? matrix_point(f.local, p) : matrix_vector(f.local, p);
}
// source: own, manual 49 "The scene's depth and colour"
uint2 depth_texel(GraphFrame f, float2 uv) {
    uint w = uint(f.depth.info.x), h = uint(f.depth.info.y);
    return uint2(min(uint(saturate(uv.x) * float(w)), max(w, 1u) - 1u), min(uint(saturate(uv.y) * float(h)), max(h, 1u) - 1u));
}
// Sample Scene Depth: the linear depth under uv and its point in the system's space; 0 and the origin before a depth exists
// source: own, manual 49 "The scene's depth and colour"
public void vg_scene_depth(GraphFrame f, float2 uv, bool world, out float o[4]) {
    float d = 0.0;
    float3 p = float3(0, 0, 0);
    if ((f.info.z & kGraphDepth) != 0u) {
        uint2 x = depth_texel(f, uv);
        d = gDepth[x.y * f.info.w + x.x];
        p = world_to_system(f, view_to_world(f.depth, depth_view_point(f.depth, uv, d), true), true, world);
    }
    o[0] = d; o[1] = p.x; o[2] = p.y; o[3] = p.z;
}
// Position (Depth Buffer): the point under uv (sequential: texel `id` of the depth, row by row) moved `offset` towards the camera, the
// direction to the camera, and 1 when culled (no depth; the far plane, and the near plane with cull 2)
public void vg_position_depth(GraphFrame f, float2 uv, float offset, uint id, uint mode, uint cull, bool world, out float o[7]) {
    // source: own, manual 49 "The scene's depth and colour"
    float3 p = float3(0, 0, 0), dir = float3(0, 1, 0);
    float culled = cull != 0u ? 1.0 : 0.0;
    if ((f.info.z & kGraphDepth) != 0u) {
        uint w = uint(f.depth.info.x), h = uint(f.depth.info.y);
        if (mode == 1u) { uint k = id % max(w * h, 1u); uv = float2((float(k % max(w, 1u)) + 0.5) / float(max(w, 1u)), (float(k / max(w, 1u)) + 0.5) / float(max(h, 1u))); }
        uint2 x = depth_texel(f, uv);
        float d = gDepth[x.y * f.info.w + x.x];
        float far = f.depth.info2.z, near = f.depth.info2.w;
        culled = (cull >= 1u && d >= far * 0.999) || (cull == 2u && d <= near * 1.001) ? 1.0 : 0.0;
        float3 vp = depth_view_point(f.depth, uv, d);
        float3 towards = nz(f.depth.info2.y > 0.5 ? float3(0, 0, 1) : -vp);
        vp += towards * offset;
        p = world_to_system(f, view_to_world(f.depth, vp, true), true, world);
        dir = nz(world_to_system(f, view_to_world(f.depth, towards, false), false, world));
    }
    o[0] = p.x; o[1] = p.y; o[2] = p.z; o[3] = dir.x; o[4] = dir.y; o[5] = dir.z; o[6] = culled;
}
// source: w3c2026
float srgb_linear(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
// source: own, manual 49 "The scene's depth and colour"
float4 scene_color_shown(GraphFrame f, float2 uv) {
    uint w = f.color.x, h = f.color.y;
    uint x = min(uint(saturate(uv.x) * float(w)), max(w, 1u) - 1u), y = min(uint(saturate(uv.y) * float(h)), max(h, 1u) - 1u);
    if ((f.color.w & 1u) != 0u) {
        uint at = y * f.color.z + x * 2u;
        uint a = gColor[at], b = gColor[at + 1u];
        return float4(f16tof32(a & 0xFFFFu), f16tof32(a >> 16), f16tof32(b & 0xFFFFu), f16tof32(b >> 16));
    }
    float4 c = unpack_color(gColor[y * f.color.z + x]);
    if ((f.color.w & 2u) == 0u) return c;
    return float4(srgb_linear(c.x), srgb_linear(c.y), srgb_linear(c.z), c.w);
}
// Sample Scene Colour: the opaque colour under uv in linear scene units, the copy's exposure taken off; black before a colour exists
// source: own, manual 49 "The scene's depth and colour"
public float4 vg_scene_color(GraphFrame f, float2 uv) {
    if ((f.info.z & kGraphColor) == 0u) return float4(0, 0, 0, 0);
    float4 c = scene_color_shown(f, uv);
    float unexposed = f.time.z;
    return float4(c.rgb * unexposed, c.a);
}
