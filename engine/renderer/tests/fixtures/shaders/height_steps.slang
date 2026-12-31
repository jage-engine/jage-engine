Texture2D<float4> gHeight;

struct Step {
    float4 position : SV_Position;
    float light : TEXCOORD0;
};

[shader("vertex")]
Step vsSteps(uint vertex : SV_VertexID) {
    uint x = vertex / 6u;
    uint corner = vertex % 6u;
    float right = (corner == 1u || corner == 3u || corner == 5u) ? 1.0 : 0.0;
    float top = (corner == 2u || corner >= 4u) ? 1.0 : 0.0;
    Step result;
    result.position = float4((float(x) + right) / 8.0 - 1.0, top * 2.0 - 1.0, 0.0, 1.0);
    result.light = (gHeight.Load(int3(int(x), 0, 0)).r * 65535.0 - 256.0) * (16.0 / 255.0);
    return result;
}

[shader("fragment")]
float4 fsSteps(Step input) : SV_Target0 {
    return float4(input.light, 0.0, 0.0, 1.0);
}
