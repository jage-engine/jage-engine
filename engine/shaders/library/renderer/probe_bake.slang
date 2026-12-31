// Reflection probe processing (manual 15): cube faces to octahedral, the atlas update.
import bindless;
import octahedral;
#include "bindless_ops.slang"

struct ProbePush {
    uint source;      // bindless index: the faces strip (fsProbeFaces) or the probe's chain (fsProbeBlit)
    uint face_size;   // fsProbeFaces: texels per face side; fsProbeBlit: the chain region's x offset
    uint target_size; // fsProbeFaces: the raster's side
    uint clamp_ldr;   // fsProbeFaces: 1 clamps to 0..1 (a probe without HDR)
    uint origin_x, origin_y;  // the written region's corner in the target (viewport origin)
    float intensity;  // fsProbeBlit multiplies the chain by this value
    uint pad;
};
ConstantBuffer<ProbePush> gPush;

struct FullOut { float4 position : SV_Position; };
// Screen triangle from vertex index. source: own, manual 07 "Shader arithmetic"
[shader("vertex")]
FullOut vsMain(uint id : SV_VertexID) {
    FullOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

// Capture faces in strip order +X -X +Y -Y +Z -Z, forward and up per camera (as reflection_probe_pass.cpp)
static const float3 kFaceForward[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };
static const float3 kFaceUp[6] = { float3(0, 1, 0), float3(0, 1, 0), float3(0, 0, -1), float3(0, 0, 1), float3(0, 1, 0), float3(0, 1, 0) };

// source: vulkan-spec, own, manual 15 "Reflection probes"
uint face_of(float3 d) {
    float3 a = abs(d);
    if (a.x >= a.y && a.x >= a.z) return d.x >= 0.0 ? 0u : 1u;
    if (a.y >= a.z) return d.y >= 0.0 ? 2u : 3u;
    return d.z >= 0.0 ? 4u : 5u;
}

// Clamped address in a horizontal strip. source: own, manual 07 "Shader arithmetic"
float3 face_texel(BindlessTexture2D faces, uint face, int2 p, int size) {
    int2 q = clamp(p, int2(0, 0), int2(size - 1, size - 1));
    return faces.Load(int3(int(face) * size + q.x, q.y, 0)).rgb;
}

// one raster texel: the face of its direction's major axis (90 degrees, top row at +up), bilinear fetch clamped to it
// source: own, manual 15 "Reflection probes"
[shader("fragment")]
float4 fsProbeFaces(FullOut i) : SV_Target0 {
    int2 texel = int2(i.position.xy) - int2(gPush.origin_x, gPush.origin_y);
    float3 d = octahedral_decode((float2(texel) + 0.5) / float(gPush.target_size));
    uint f = face_of(d);
    float3 forward = kFaceForward[f], up = kFaceUp[f], right = cross(forward, up);
    float depth = dot(d, forward);
    float2 ndc = float2(dot(d, right), dot(d, up)) / depth;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    int size = int(gPush.face_size);
    float2 p = uv * float(size) - 0.5;
    int2 b = int2(floor(p));
    float2 t = p - float2(b);
    BindlessTexture2D faces = bindless_texture_ref(gPush.source);
    float3 c = lerp(lerp(face_texel(faces, f, b, size), face_texel(faces, f, b + int2(1, 0), size), t.x),
                    lerp(face_texel(faces, f, b + int2(0, 1), size), face_texel(faces, f, b + int2(1, 1), size), t.x), t.y);
    if (gPush.clamp_ldr != 0u) c = saturate(c);
    return float4(c, 1.0);
}

// Copy a padded square texel for texel, applying the probe intensity.
// source: own, manual 15 "Reflection probes"
[shader("fragment")]
float4 fsProbeBlit(FullOut i) : SV_Target0 {
    int2 texel = int2(i.position.xy) - int2(gPush.origin_x, gPush.origin_y);
    float3 c = bindless_load(gPush.source, int3(int(gPush.face_size) + texel.x, texel.y, 0)).rgb;
    return float4(c * gPush.intensity, 1.0);
}
