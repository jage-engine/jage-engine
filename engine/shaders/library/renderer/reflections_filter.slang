// The reflections' filters (manual 15, "Traced reflections"): neighbouring rays reused through the pixel's own lobe, then a clamped history.
import common;
import bindless;
import depth_pyramid;
#include "bindless_ops.slang"
#include "screen_frame.slang"
#include "reflections_common.slang"

Texture2D<float> gDepth;
Texture2D<float4> gNormals;
Texture2D<float4> gLight;  // csReuse: the trace's light; csHistory: the reused light
Texture2D<float4> gRay;
JAGE_RGBA16F WTexture2D<float4> gOut;

static const int2 kTaps[8] = {int2(1, 0), int2(-1, 1), int2(0, -1), int2(-1, -1), int2(2, 1), int2(-2, 0), int2(1, 2), int2(1, -2)};

// source: stachowiak2015, yang2020, own, manual 15 "Traced reflections"
void reuse_texel<let SHARED : bool>(uint3 id) {
    if (any(id.xy >= gScreen.size.zw)) return;
    int2 at = int2(id.xy), px = source_pixel(at);
    float4 ray = gRay.Load(int3(at, 0));
    if (!SHARED && ray.w == 0.0) { gOut.Store(id.xy, float4(0.0, 0.0, 0.0, 0.0)); return; }
    float4 light = gLight.Load(int3(at, 0));
    if ((SHARED && ray.w == 0.0) || gReflect.steps.w == 47u) { gOut.Store(id.xy, light); return; }
    float z = gDepth.Load(int3(px, 0));
    Reflector s = reflector(px, z, gNormals.Load(int3(px, 0)));
    const int side = SHARED ? int(ray_side(s.roughness)) : 1;
    if (SHARED && ray.w < 0.0) light = float4(0.0, 0.0, 0.0, -1.0);
    if (s.roughness >= kMirror) {
        float alpha = ggx_alpha(s.roughness), nov = max(dot(s.normal, s.view), 1e-3);
        float scale = gCamera.position.w;
        float4 sum = float4(0.0, 0.0, 0.0, 0.0);
        float total = 0.0;
        // the ring turns with the frame and the texel, so the history sees every neighbour
        uint turn = (gScreen.grid.y + uint(at.x) * 3u + uint(at.y) * 5u) & 7u;
        int spread = 1 + int(3.0 * saturate(2.0 * s.roughness));
        const int2 origin = SHARED ? at / side : px / 2;
        for (uint k = 0u; k <= gReflect.steps.z; ++k) {
            int2 aside = k == 0u ? int2(0, 0) : (kTaps[(k - 1u + turn) & 7u] * spread + 1) / 2;
            int2 q = (origin + aside) * side;
            if (any(q != pass_texel(q))) continue;
            if (side != 1) q = ray_texel(q / side, uint(side));
            float4 other = gRay.Load(int3(q, 0));
            if (other.w <= 0.0) continue;
            int2 qx = source_pixel(q);
            float3 from = screen_point(qx, gDepth.Load(int3(qx, 0)));
            if ((k != 0u || side != 1) && abs(dot(from - s.position, s.normal)) > 0.02 * z) continue;
            float3 l = normalize(from + other.xyz - s.position);
            float3 h = normalize(l + s.view);
            float4 taken = gLight.Load(int3(q, 0));
            // a bright ray weighs less, so one lamp hit does not boil (Karis 2014)
            float w = ggx_lobe(alpha, saturate(dot(s.normal, l)), nov, saturate(dot(s.normal, h))) / other.w / (1.0 + screen_luma(taken.rgb) * scale);
            sum += taken * w;
            total += w;
        }
        light = total > 1e-6 ? sum / total : light;
    }
    gOut.Store(id.xy, SHARED && light.a < 0.0 ? light : light * (lobe_share(s.roughness) * gReflect.lobe.y));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csReuse(uint3 id : SV_DispatchThreadID) { reuse_texel<true>(id); }  // source: own, manual 15 "Traced reflections"

[shader("compute")]
[numthreads(8, 8, 1)]
void csReuseHalf(uint3 id : SV_DispatchThreadID) { reuse_texel<false>(id); }  // source: own, manual 15 "Traced reflections"

struct HistoryPush { uint light, shape, pad0, pad1; uint4 pad2; };
ConstantBuffer<HistoryPush> gPush;
JAGE_RG16F WTexture2D<float2> gShape;  // the eye depth over the far plane, the frames gathered

// source: yang2020, own, manual 15 "Traced reflections"
void history_texel<let SHARED : bool>(uint3 id) {
    if (any(id.xy >= gScreen.size.zw)) return;
    int2 at = int2(id.xy), px = source_pixel(at);
    float z = gDepth.Load(int3(px, 0));
    float4 ray = gRay.Load(int3(at, 0));
    if (ray.w == 0.0 || gReflect.steps.w == 47u) {
        if (!SHARED && ray.w == 0.0) gOut.Store(id.xy, float4(0.0, 0.0, 0.0, 0.0));
        else gOut.Store(id.xy, gLight.Load(int3(at, 0)));
        gShape.Store(id.xy, float2(screen_sky(z) ? 1.0 : z / gScreen.eye.w, 0.0));
        return;
    }
    Reflector s = reflector(px, z, gNormals.Load(int3(px, 0)));
    float4 now = gLight.Load(int3(at, 0));
    // no ray around the texel met its surface this frame: what it gathered stays
    const bool fresh = !SHARED || now.a >= 0.0;
    // the texels of a square show the same rays, so a shared lobe's range comes from the squares around it
    const int side = SHARED ? int(ray_side(s.roughness)) : 1;
    if (SHARED && ray.w < 0.0) ray = gRay.Load(int3(ray_texel(at / side, uint(side)), 0));
    float4 mean = float4(0.0, 0.0, 0.0, 0.0), square = mean, lowest = now, highest = now;
    float taken = 0.0;
    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
        float4 c = gLight.Load(int3(pass_texel(at + int2(i, j) * side), 0));
        if (SHARED && c.a < 0.0) continue;
        taken += 1.0;
        mean += c; square += c * c;
        lowest = min(lowest, c); highest = max(highest, c);
    }
    const float count = SHARED ? max(taken, 1.0) : 9.0;
    mean /= count;
    const float4 variance = SHARED ? square / count - mean * mean : mad(-mean, mean, square / count);
    float4 spread = sqrt(max(variance, 0.0));
    float4 old = float4(0.0, 0.0, 0.0, 0.0);
    float length = 0.0, weight = 0.0, still = 0.0;
    if ((gScreen.grid.w & kScreenHistory) != 0u) {
        // a mirror's image moves with the point behind it, a wide lobe's with the surface
        float behind = dot(ray.xyz, ray.xyz) > 0.0 ? sqrt(dot(ray.xyz, ray.xyz)) * (1.0 - smoothstep(0.1, 0.5, s.roughness)) : 0.0;
        float4 clip = mul(gScreen.previous, float4(s.position - s.view * behind, 1.0));
        float2 uv = clip_uv(clip);
        if (clip.w > 0.0 && all(uv >= 0.0) && all(uv < 1.0)) {
            float2 q = (uv * float2(gScreen.size.xy) - 0.5) / float(gScreen.grid.x);
            q = abs(q - round(q)) < 1.0 / 256.0 ? round(q) : q;
            still = 1.0 - smoothstep(0.05, 0.5, distance(q, float2(at)));
            for (int k = 0; k < 4; ++k) {
                int2 tap = int2(floor(q)) + int2(k & 1, k >> 1);
                float2 f = saturate(1.0 - abs(q - float2(tap)));
                if (f.x * f.y <= 0.0 || any(tap != pass_texel(tap))) continue;
                float2 shape = bindless_load(gPush.shape, int3(tap, 0)).rg;
                float2 there = (float2(tap * int(gScreen.grid.x)) + 0.5) / float2(gScreen.size.xy);
                // the texel showed the same plane
                if (shape.y <= 0.0 || abs(dot(previous_point(there, shape.x * gScreen.previous_eye.w) - s.position, s.normal)) > 0.02 * z) continue;
                old += bindless_load(gPush.light, int3(tap, 0)) * (f.x * f.y);
                length += shape.y * f.x * f.y;
                weight += f.x * f.y;
            }
        }
    }
    float4 result = fresh ? now : float4(0.0, 0.0, 0.0, 0.0);
    float gathered = fresh ? 1.0 : 0.0;
    if (weight > 0.01 && !fresh) {
        result = old / weight;
        gathered = length / weight;
    } else if (weight > 0.01) {
        old = old / weight;
        gathered = min(length / weight + 1.0, lerp(4.0, 32.0, max(still, smoothstep(kMirror, 0.3, s.roughness))));
        float4 held = clamp(old, max(lowest, mean - 1.5 * spread), min(highest, mean + 1.5 * spread));
        // a history the new rays contradict starts again
        gathered = lerp(gathered, min(gathered, 4.0), saturate(screen_luma(abs(held.rgb - old.rgb)) / max(screen_luma(old.rgb), 1e-4)));
        float scale = gCamera.position.w;
        float a = 1.0 / (gathered * (1.0 + screen_luma(now.rgb) * scale)), b = (1.0 - 1.0 / gathered) / (1.0 + screen_luma(held.rgb) * scale);
        result = (now * a + held * b) / (a + b);
    }
    gOut.Store(id.xy, result);
    gShape.Store(id.xy, float2(z / gScreen.eye.w, gathered));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csHistory(uint3 id : SV_DispatchThreadID) { history_texel<true>(id); }  // source: own, manual 15 "Traced reflections"

[shader("compute")]
[numthreads(8, 8, 1)]
void csHistoryHalf(uint3 id : SV_DispatchThreadID) { history_texel<false>(id); }  // source: own, manual 15 "Traced reflections"
