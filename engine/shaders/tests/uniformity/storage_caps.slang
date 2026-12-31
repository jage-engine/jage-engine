// Parameter textures at the caps: TEXTURES read views and STORAGE storage views (shaders.compile, the parameter texture caps).
#ifndef TEXTURES
#define TEXTURES 4
#endif
#ifndef STORAGE
#define STORAGE 4
#endif
Texture2D<float4> gRead0;
Texture2D<float4> gRead1;
Texture2D<float4> gRead2;
Texture2D<float4> gRead3;
#if TEXTURES > 4
Texture2D<float4> gRead4;
#endif
WTexture2D<float4> gWrite0;
WTexture2D<float4> gWrite1;
WTexture2D<float4> gWrite2;
WTexture2D<float4> gWrite3;
#if STORAGE > 4
WTexture2D<float4> gWrite4;
#endif
#if RW_UNFORMATTED
RWTexture2D<float> gReadWrite;
#endif

[shader("compute")]
[numthreads(8, 8, 1)]
void csMain(uint3 id : SV_DispatchThreadID) {
    float4 v = gRead0.Load(int3(id.xy, 0)) + gRead1.Load(int3(id.xy, 0)) + gRead2.Load(int3(id.xy, 0)) + gRead3.Load(int3(id.xy, 0));
#if TEXTURES > 4
    v += gRead4.Load(int3(id.xy, 0));
#endif
    gWrite0.Store(id.xy, v);
    gWrite1.Store(id.xy, v * 2.0);
    gWrite2.Store(id.xy, v * 3.0);
    gWrite3.Store(id.xy, v * 4.0);
#if STORAGE > 4
    gWrite4.Store(id.xy, v * 5.0);
#endif
#if RW_UNFORMATTED
    gReadWrite[id.xy] = gReadWrite[id.xy] + v.x;
#endif
}

// a vertex stage writes no storage texture; the fragment stage of the same module may (VERTEX_WRITE: the vertex stage does)
[shader("vertex")]
float4 vsMain(uint vid : SV_VertexID) : SV_Position {
#if VERTEX_WRITE
    gWrite0.Store(uint2(vid, 0u), float4(1.0, 1.0, 1.0, 1.0));
#endif
    return float4(float(vid & 1u), float(vid >> 1u), 0.0, 1.0);
}
