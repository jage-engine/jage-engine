// source: own, manual 07 "Binding checks"
// A vertex stage compiled from its own module that reads texel 0 of its parameter texture at register 0 (stage_split_fs.slang reads texel 1 there).
Texture2D<float4> gVertexInput;

struct SplitOut { float4 position : SV_Position; float4 value : COLOR0; };

[shader("vertex")]
SplitOut vsSplit(uint vertex : SV_VertexID) {
    SplitOut o;
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    o.position = float4(uv * 2.0 - 1.0, 0.5, 1.0);
    o.value = gVertexInput.Load(int3(0, 0, 0));
    return o;
}
