// Linear index of a texel in an array. source: own, manual 07 "Shader arithmetic"
// Writes a range of a 2D array's layers: texel value = layer of the view * 16 + y * 4 + x (on a 4 x 4 layer).
WTexture2DArray<uint4> gLayers;
struct Push { uint size; uint layers; uint first; uint pad0; };
ConstantBuffer<Push> gPush;

[shader("compute")]
[numthreads(4, 4, 1)]
void csLayers(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.size || id.y >= gPush.size || id.z >= gPush.layers) return;
    const uint v = (gPush.first + id.z) * 16u + id.y * 4u + id.x;
    gLayers.Store(id, uint4(v, v + 1u, v + 2u, 255u));
}
