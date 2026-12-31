// Mean of a two by two by two block. source: own, manual 07 "Shader arithmetic"
// A 2x2x2 box filter from one level of a 3D texture into the next, written as a whole level.
Texture3D<float> gSrc;
WTexture3D<float> gDst;
struct Push { uint size; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<Push> gPush;

[shader("compute")]
[numthreads(4, 4, 4)]
void csDown(uint3 id : SV_DispatchThreadID) {
    if (any(id >= gPush.size)) return;
    const int3 p = int3(id) * 2;
    float sum = 0.0;
    for (int k = 0; k < 8; ++k) sum += gSrc.Load(int4(p + int3(k & 1, (k >> 1) & 1, k >> 2), 0));
    gDst.Store(id, sum * 0.125);
}
