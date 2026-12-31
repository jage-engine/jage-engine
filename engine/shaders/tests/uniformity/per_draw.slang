// Every resource index is dynamically uniform per draw, though the shading around it varies per pixel.
import bindless;

struct Push { uint base; uint sampler; uint material; uint pad0; };
ConstantBuffer<Push> gPush;
struct Material { uint texture; uint sampler; float2 pad; };
StructuredBuffer<Material> gMaterials;
struct Instance { float4 offset; };
StructuredBuffer<Instance> gInstances;

struct VSOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint count : TEXCOORD1;
};

// per-instance data (not a resource index) in the vertex stage
[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float2 uv : TEXCOORD0, uint instance : SV_InstanceID) {
    VSOut o;
    o.position = float4(position, 1.0) + gInstances[instance].offset;
    o.uv = uv;
    o.count = instance;
    return o;
}

float4 shade(uint texture, uint sampler, float2 uv) { return sample_bindless(texture, sampler, uv); }

// the material of the draw (push constant), read from a buffer at a uniform address, through a helper
[shader("fragment")]
float4 fsPerDraw(VSOut i) : SV_Target {
    const Material m = gMaterials[gPush.material];
    return shade(m.texture, m.sampler, i.uv * float2(i.position.x, 1.0));
}

// a per-pixel choice between draw-uniform indices: each branch samples with its own index
[shader("fragment")]
float4 fsPerPixelBranches(VSOut i) : SV_Target {
    float4 c;
    if (i.uv.x > 0.5) c = sample_bindless_level(gPush.base, gPush.sampler, i.uv, 0.0);
    else c = sample_bindless_level(gPush.base + 1u, gPush.sampler, i.uv, 0.0);
    return c;
}

// a loop with a per-pixel trip count around a uniform index
[shader("fragment")]
float4 fsPerPixelLoop(VSOut i) : SV_Target {
    float4 c = float4(0.0, 0.0, 0.0, 0.0);
    for (uint k = 0; k < i.count; ++k) c += sample_bindless_level(gPush.base, gPush.sampler, i.uv + float2(float(k), 0.0), 0.0);
    return c;
}

// scalarised: the first lane's index is uniform per warp
[shader("fragment")]
float4 fsScalarised(VSOut i) : SV_Target {
    return sample_bindless_level(WaveReadLaneFirst(i.count), gPush.sampler, i.uv, 0.0);
}
