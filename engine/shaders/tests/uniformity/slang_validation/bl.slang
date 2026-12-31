// The prototype bindless module with dynamic_uniform index parameters (README.md).
module bl;
public struct TextureRef { public Texture2D.Handle texture; };
public struct SamplerRef { public SamplerState.Handle sampler; };
public StructuredBuffer<TextureRef> gTextures;
public StructuredBuffer<SamplerRef> gSamplers;
public Texture2D bindless_texture(dynamic_uniform uint index) { return gTextures[index].texture; }
public SamplerState bindless_sampler(dynamic_uniform uint index) { return gSamplers[index].sampler; }
public float4 sample_bindless(dynamic_uniform uint texture, dynamic_uniform uint sampler, float2 uv) {
    return gTextures[texture].texture.Sample(gSamplers[sampler].sampler, uv);
}
