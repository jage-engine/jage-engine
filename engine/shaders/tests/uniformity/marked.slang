// A per-pixel resource index once marked with NonUniformResourceIndex, once not; heap targets only.
Texture2D gLayers[4];
SamplerState gSampler;

struct VSOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint layer : TEXCOORD1;
};

[shader("fragment")]
float4 fsMarked(VSOut i) : SV_Target {
    return gLayers[NonUniformResourceIndex(i.layer)].Sample(gSampler, i.uv);
}

[shader("fragment")]
float4 fsUnmarked(VSOut i) : SV_Target {
    return gLayers[i.layer].Sample(gSampler, i.uv);
}
