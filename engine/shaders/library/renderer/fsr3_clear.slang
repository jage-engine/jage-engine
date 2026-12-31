// source: own, manual 15 "Upscalers"
// Clear FSR storage textures.
[format("r8")] RWTexture2D<float> gClearR8;
[format("r16f")] RWTexture2D<float> gClearR16F;
[format("rgba16f")] RWTexture2D<float4> gClearRGBA16F;
RWStructuredBuffer<uint> gClearWords;

struct ClearPush {
    uint4 pattern;  // word i of the range takes pattern[i % 4]
    uint width, height, words, pad0;
};
ConstantBuffer<ClearPush> gPush;

[shader("compute")]
[numthreads(8, 8, 1)]
void csClearR8(uint2 id : SV_DispatchThreadID) { if (id.x < gPush.width && id.y < gPush.height) gClearR8[id] = 0.0f; }

[shader("compute")]
[numthreads(8, 8, 1)]
void csClearR16F(uint2 id : SV_DispatchThreadID) { if (id.x < gPush.width && id.y < gPush.height) gClearR16F[id] = 0.0f; }

[shader("compute")]
[numthreads(8, 8, 1)]
void csClearRGBA16F(uint2 id : SV_DispatchThreadID) { if (id.x < gPush.width && id.y < gPush.height) gClearRGBA16F[id] = float4(0.0f, 0.0f, 0.0f, 0.0f); }

// Rows of `width` words, so a buffer of millions of words stays within a dispatch's group limit.
[shader("compute")]
[numthreads(64, 1, 1)]
void csClearWords(uint2 id : SV_DispatchThreadID) {
    const uint i = id.y * gPush.width + id.x;
    if (id.x < gPush.width && i < gPush.words) gClearWords[i] = gPush.pattern[i & 3u];
}
