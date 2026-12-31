// source: own, manual 08 "Ordering of command buffers"

// Ordering test: a fragment shader that burns gPush.loops iterations before it writes gPush.marker as the red byte, and a compute shader that copies the red channel of a bindless texture.
// fsSlowPixel and csSlow burn the loops per pixel and per thread, where fsSlow's loop is the same for every pixel of a draw.
import bindless;
#include "bindless_ops.slang"

RWStructuredBuffer<uint> gData;
struct Push { uint loops; uint marker; uint source; float limit; float decay; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<Push> gPush;

struct VSOut { float4 position : SV_Position; };

[shader("vertex")]
VSOut vsSlow(float3 position : POSITION) {
    VSOut o;
    o.position = float4(position, 1.0);
    return o;
}

[shader("fragment")]
float4 fsSlow(VSOut i) : SV_Target {
    float x = 1.0;
    for (uint n = 0; n < gPush.loops; ++n) x = x * gPush.decay + 0.0000001;
    // decay and limit are push values (1 - 1e-7 and 1e30), so the compiler cannot fold the loop away
    return float4(float(gPush.marker) / 255.0 + (x > gPush.limit ? 1.0 : 0.0), 0.0, 0.0, 1.0);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void csConsume(uint3 id : SV_DispatchThreadID) {
    gData[0] = asuint(bindless_load(gPush.source, int3(0, 0, 0)).x);
}

[shader("fragment")]
float4 fsSlowPixel(VSOut i) : SV_Target {
    float x = 1.0 + frac(i.position.x * 0.37 + i.position.y * 0.11);
    for (uint n = 0; n < gPush.loops; ++n) x = x * gPush.decay + 0.0000001 * frac(x);
    return float4(float(gPush.marker) / 255.0 + (x > gPush.limit ? 1.0 : 0.0), frac(x), 0.0, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csSlow(uint3 id : SV_DispatchThreadID) {
    float x = 1.0 + frac(float(id.x) * 0.37 + float(id.y) * 0.11);
    for (uint n = 0; n < gPush.loops; ++n) x = x * gPush.decay + 0.0000001 * frac(x);
    gData[(id.x + id.y * 31) & 1023] = asuint(x);
}
