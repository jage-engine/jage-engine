// Mean of each two by two texel block. source: own, manual 37 "Rendering"

// The box downsample of the cascades and the wake field where compute writes no texture (manual 37): one level a fragment pass.

[shader("vertex")]
float4 vsBox(uint v : SV_VertexID) : SV_Position {
    float2 p = float2(float((v << 1u) & 2u), float(v & 2u));
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

// one level from the one above, each texel the 2x2 box average; the input views hold that level alone
Texture2D<float4> gBoxIn0;
Texture2D<float4> gBoxIn1;

float4 box(Texture2D<float4> t, int2 p) {
    return (t.Load(int3(p, 0)) + t.Load(int3(p + int2(1, 0), 0)) + t.Load(int3(p + int2(0, 1), 0)) + t.Load(int3(p + int2(1, 1), 0))) * 0.25;
}

[shader("fragment")]
float4 fsBox(float4 position : SV_Position) : SV_Target0 {
    return box(gBoxIn0, int2(position.xy) * 2);
}

struct BoxTargets { float4 a : SV_Target0; float4 b : SV_Target1; };

[shader("fragment")]
BoxTargets fsBox2(float4 position : SV_Position) {
    int2 p = int2(position.xy) * 2;
    BoxTargets o;
    o.a = box(gBoxIn0, p);
    o.b = box(gBoxIn1, p);
    return o;
}
