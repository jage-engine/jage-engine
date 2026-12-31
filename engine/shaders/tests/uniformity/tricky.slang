// The SPIR-V paths that are easy to get wrong: fsFlag* and csFlag* must be found in the low profile, fsClean* must not.
import bindless;

struct Push { uint base; uint sampler; uint pad0; uint pad1; };
ConstantBuffer<Push> gPush;
RWStructuredBuffer<uint> gCounter;
RWStructuredBuffer<float> gOut;

struct VSOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint index : TEXCOORD1;
};

float4 fetch(uint texture, float2 uv) { return sample_bindless_level(texture, gPush.sampler, uv, 0.0); }

// a per-pixel decision inside a callee, through an inout parameter
void pick(inout uint texture, float x) { if (x > 0.5) texture = texture + 1u; }
[shader("fragment")]
float4 fsFlagInout(VSOut i) : SV_Target {
    uint texture = gPush.base;
    pick(texture, i.uv.x);
    return fetch(texture, i.uv);
}

// a local array of uniform indices, read at a per-pixel position
[shader("fragment")]
float4 fsFlagLocalArray(VSOut i) : SV_Target {
    uint ids[4] = {gPush.base, gPush.base + 1u, gPush.base + 2u, gPush.base + 3u};
    return fetch(ids[uint(i.position.x) & 3u], i.uv);
}

// a loop-carried index that a per-pixel break leaves behind
[shader("fragment")]
float4 fsFlagLoopBreak(VSOut i) : SV_Target {
    uint texture = gPush.base;
    for (uint k = 0; k < 4u; ++k) {
        if (i.uv.x < 0.25 * float(k)) break;
        texture = gPush.base + k;
    }
    return fetch(texture, i.uv);
}

// a switch on a per-pixel selector assigns uniform values
[shader("fragment")]
float4 fsFlagSwitch(VSOut i) : SV_Target {
    uint texture;
    switch (uint(i.position.x) & 3u) {
        case 0: texture = gPush.base; break;
        case 1: texture = gPush.base + 1u; break;
        case 2: texture = gPush.base + 2u; break;
        default: texture = gPush.base + 3u; break;
    }
    return fetch(texture, i.uv);
}

// an atomic result as the index
[shader("compute")]
[numthreads(64, 1, 1)]
void csFlagAtomic(uint3 id : SV_DispatchThreadID) {
    uint slot;
    InterlockedAdd(gCounter[0], 1u, slot);
    gOut[id.x] = asfloat(bindless_buffer(gPush.base + slot).Load(0));
}

// a per-pixel choice between two uniform resources: Slang cannot emit SPIR-V for it (E56004), so it is rejected
[shader("fragment")]
float4 fsRejectSelect(VSOut i) : SV_Target {
    Texture2D a = bindless_texture(gPush.base);
    Texture2D b = bindless_texture(gPush.base + 1u);
    Texture2D t = i.uv.x > 0.5 ? a : b;
    return t.SampleLevel(bindless_sampler(gPush.sampler), i.uv, 0.0);
}

// a per-draw value forwarded through a flat varying is flagged by design
[shader("fragment")]
float4 fsFlagFlatVarying(VSOut i) : SV_Target { return fetch(i.index, i.uv); }

// the first lane of each warp picks another texture
[shader("fragment")]
float4 fsFlagFirstLane(VSOut i) : SV_Target {
    const uint texture = WaveIsFirstLane() ? gPush.base : gPush.base + 1u;
    return fetch(texture, i.uv);
}

// a prefix sum over the warp is per lane even of a uniform value
[shader("fragment")]
float4 fsFlagPrefix(VSOut i) : SV_Target { return fetch(gPush.base + WavePrefixSum(1u), i.uv); }

// a per-pixel early return before a uniform sample
[shader("fragment")]
float4 fsCleanEarlyReturn(VSOut i) : SV_Target {
    if (i.uv.x > 0.5) return float4(0.0, 0.0, 0.0, 1.0);
    return fetch(gPush.base, i.uv);
}

// a per-pixel discard before a uniform sample
[shader("fragment")]
float4 fsCleanDiscard(VSOut i) : SV_Target {
    if (i.uv.x > 0.5) discard;
    return fetch(gPush.base, i.uv);
}

// a uniform reduction over the warp
[shader("fragment")]
float4 fsCleanReduction(VSOut i) : SV_Target { return fetch(gPush.base + WaveActiveMax(i.index), i.uv); }
