// Every entry reads a resource at an index that is not dynamically uniform per draw.
import bindless;

struct Push { uint base; uint sampler; uint pad0; uint pad1; };
ConstantBuffer<Push> gPush;

struct VSOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint material : TEXCOORD1;
};

// the texture chosen from the pixel position
[shader("fragment")]
float4 fsPerPixel(VSOut i) : SV_Target {
    const uint texture = gPush.base + (uint(i.position.x) & 3u);
    return sample_bindless(texture, gPush.sampler, i.uv);
}

// the texture index from a per-vertex varying (a per-instance material, as instancing would pass it)
[shader("fragment")]
float4 fsPerVertex(VSOut i) : SV_Target {
    return sample_bindless(i.material, gPush.sampler, i.uv);
}

float4 shade(uint texture, float2 uv) { return sample_bindless_level(texture, gPush.sampler, uv, 0.0); }

// a uniform index picked by a per-pixel condition: control dependence, through a helper function
[shader("fragment")]
float4 fsPerPixelBranch(VSOut i) : SV_Target {
    uint texture = gPush.base;
    if (i.uv.x > 0.5) texture = gPush.base + 1u;
    return shade(texture, i.uv);
}

// a buffer chosen per thread in a compute shader; the slots profile has no buffer table
#if !JAGE_BINDLESS_SLOTS
RWStructuredBuffer<float> gOut;
[shader("compute")]
[numthreads(64, 1, 1)]
void csPerThread(uint3 id : SV_DispatchThreadID) {
    gOut[id.x] = asfloat(bindless_buffer(gPush.base + id.x).Load(0));
}
#endif
