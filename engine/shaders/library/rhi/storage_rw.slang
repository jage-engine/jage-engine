// Add a constant to each texel. source: own, manual 07 "Shader arithmetic"
// Read-write storage, its format declared: each pass adds the push value to every texel of a 2D texture it reads and writes.
[format("r32f")] RWTexture2D<float> gAcc;
struct Push { uint size; float add; uint pad0; uint pad1; };
ConstantBuffer<Push> gPush;

[shader("compute")]
[numthreads(8, 8, 1)]
void csAdd(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.size || id.y >= gPush.size) return;
    gAcc[id.xy] = gAcc[id.xy] + gPush.add;
}
