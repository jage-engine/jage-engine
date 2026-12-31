// Mean of a two by two block. source: own, manual 07 "Shader arithmetic"
// A 2x2 box filter from one mip of a 2D texture (a parameter texture view) into the next (a storage view): the mip chain cases.
Texture2D<float4> gSrc;
WTexture2D<float4> gDst;
struct Push { uint width; uint height; uint pad0; uint pad1; };
ConstantBuffer<Push> gPush;

[shader("compute")]
[numthreads(8, 8, 1)]
void csDown(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    const int2 p = int2(id.xy) * 2;
    const float4 sum = gSrc.Load(int3(p, 0)) + gSrc.Load(int3(p + int2(1, 0), 0)) + gSrc.Load(int3(p + int2(0, 1), 0)) + gSrc.Load(int3(p + int2(1, 1), 0));
    gDst.Store(id.xy, sum * 0.25);
}
