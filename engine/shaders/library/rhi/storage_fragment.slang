// Screen triangle and integer pixel coordinates. source: own, manual 07 "Shader arithmetic"
// A full-screen triangle whose fragment stage writes its pixel's coordinates into a storage texture.
WTexture2D<float4> gWritten;

struct VsOut { float4 position : SV_Position; };

[shader("vertex")]
VsOut vsFull(uint vertex : SV_VertexID) {
    VsOut o;
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    o.position = float4(uv * 2.0 - 1.0, 0.5, 1.0);
    return o;
}

[shader("fragment")]
float4 fsWrite(VsOut i) : SV_Target {
    const uint2 p = uint2(i.position.xy);
    gWritten.Store(p, float4(float(p.x), float(p.y), 1.0, 1.0));
    return float4(0.0, 0.0, 0.0, 1.0);
}
