// source: own, manual 16 "Drawing"

// One pass per axis at texel centres with clamped edges.
import bindless;

struct BlurPush { uint source; uint sampler; float2 inv_size; float2 direction; float falloff; int radius; };  // 32 bytes
ConstantBuffer<BlurPush> gPush;

struct VSOut { float4 position : SV_Position; };

[shader("vertex")]
VSOut vsMain(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.position.y = -o.position.y;
    return o;
}

[shader("fragment")]
float4 fsBlur(VSOut i) : SV_Target {
    float2 centre = i.position.xy;  // pixel centre in texels of the source (the target has the source size)
    float4 acc = float4(0.0, 0.0, 0.0, 0.0);
    float total = 0.0;
    for (int k = -gPush.radius; k <= gPush.radius; ++k) {
        float w = exp(gPush.falloff * float(k * k));
        float2 uv = (centre + gPush.direction * float(k)) * gPush.inv_size;
        acc += w * sample_bindless_level(gPush.source, gPush.sampler, uv, 0.0);
        total += w;
    }
    return acc / total;
}
