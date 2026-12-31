// source: own, manual 07 "Bindless table"
// The bindless texture table as 2D texture arrays (gTexturesArray): one handle per draw, the layer per pixel.
module bindless_array;
import bindless;

#if JAGE_VULKAN_BINDINGS
#define JAGE_VK_TABLE(b) [vk::binding(b, 1)]
#else
#define JAGE_VK_TABLE(b)
#endif

public struct TextureArrayRef { public Texture2DArray.Handle texture; };

#if JAGE_BINDLESS_SLOTS
// The slots profile: the 2D array units of the family's split, reached by the slot map like 2D textures (manual 07, "Texture slots").
#include "slot_ladder.slang"
#if JAGE_SLOT_SPLIT_ARRAY > 0
#if JAGE_SLOT_SEPARATE
public struct SlotUnitArray {
    public Texture2DArray t;
    public SamplerState s;
    public float4 Sample(float3 uvw) { return t.Sample(s, uvw); }
    public float4 SampleLevel(float3 uvw, float level) { return t.SampleLevel(s, uvw, level); }
    public float4 SampleGrad(float3 uvw, float2 dx, float2 dy) { return t.SampleGrad(s, uvw, dx, dy); }
    public float4 SampleBias(float3 uvw, float bias) { return t.SampleBias(s, uvw, bias); }
    public float4 Load(int4 at) { return t.Load(at); }
};
public SlotUnitArray slot_unit_array_make(Texture2DArray t, SamplerState s) { SlotUnitArray u; u.t = t; u.s = s; return u; }
#define gSlotsArray_unit(T, S) slot_unit_array_make(T, S)
#if JAGE_SLOT_SPLIT_ARRAY > 0
[vk::binding(80, 1)] public Texture2DArray gSlotsArray0;
[vk::binding(81, 1)] public SamplerState gSlotsArray0S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 1
[vk::binding(82, 1)] public Texture2DArray gSlotsArray1;
[vk::binding(83, 1)] public SamplerState gSlotsArray1S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 2
[vk::binding(84, 1)] public Texture2DArray gSlotsArray2;
[vk::binding(85, 1)] public SamplerState gSlotsArray2S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 3
[vk::binding(86, 1)] public Texture2DArray gSlotsArray3;
[vk::binding(87, 1)] public SamplerState gSlotsArray3S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 4
[vk::binding(88, 1)] public Texture2DArray gSlotsArray4;
[vk::binding(89, 1)] public SamplerState gSlotsArray4S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 5
[vk::binding(90, 1)] public Texture2DArray gSlotsArray5;
[vk::binding(91, 1)] public SamplerState gSlotsArray5S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 6
[vk::binding(92, 1)] public Texture2DArray gSlotsArray6;
[vk::binding(93, 1)] public SamplerState gSlotsArray6S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 7
[vk::binding(94, 1)] public Texture2DArray gSlotsArray7;
[vk::binding(95, 1)] public SamplerState gSlotsArray7S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 8
[vk::binding(96, 1)] public Texture2DArray gSlotsArray8;
[vk::binding(97, 1)] public SamplerState gSlotsArray8S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 9
[vk::binding(98, 1)] public Texture2DArray gSlotsArray9;
[vk::binding(99, 1)] public SamplerState gSlotsArray9S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 10
[vk::binding(100, 1)] public Texture2DArray gSlotsArray10;
[vk::binding(101, 1)] public SamplerState gSlotsArray10S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 11
[vk::binding(102, 1)] public Texture2DArray gSlotsArray11;
[vk::binding(103, 1)] public SamplerState gSlotsArray11S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 12
[vk::binding(104, 1)] public Texture2DArray gSlotsArray12;
[vk::binding(105, 1)] public SamplerState gSlotsArray12S;
#endif
#if JAGE_SLOT_SPLIT_ARRAY > 13
[vk::binding(106, 1)] public Texture2DArray gSlotsArray13;
[vk::binding(107, 1)] public SamplerState gSlotsArray13S;
#endif
#else
[vk::binding(4, 1)] public Sampler2DArray gSlotsArray[JAGE_SLOT_SPLIT_ARRAY];
#endif
public float4 sample_bindless_array(uint texture, uint sampler, float2 uv, float layer) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .Sample(float3(uv, layer)), kSlotWhite) }
public float4 sample_bindless_array_grad(uint texture, uint sampler, float2 uv, float layer, float2 dx, float2 dy) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .SampleGrad(float3(uv, layer), dx, dy), kSlotWhite) }
public float4 sample_bindless_array_level(uint texture, uint sampler, float2 uv, float layer, float level) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .SampleLevel(float3(uv, layer), level), kSlotWhite) }
public float4 sample_bindless_layer(uint texture, uint sampler, float3 uvw) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .Sample(uvw), kSlotWhite) }
public float4 sample_bindless_layer_level(uint texture, uint sampler, float3 uvw, float level) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .SampleLevel(uvw, level), kSlotWhite) }
public float4 sample_bindless_layer_bias(uint texture, uint sampler, float3 uvw, float bias) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .SampleBias(uvw, bias), kSlotWhite) }
public float4 sample_bindless_layer_grad(uint texture, uint sampler, float3 uvw, float2 dx, float2 dy) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .SampleGrad(uvw, dx, dy), kSlotWhite) }
public float4 load_bindless_array(uint texture, int4 at) { JAGE_SLOT_LADDER(gSlotsArray, JAGE_SLOT_SPLIT_ARRAY, slot_of(texture), , .Load(at), kSlotWhite) }
#endif
#elif JAGE_BINDLESS_CONSTANT_TABLE
#if JAGE_BINDLESS_NATIVE_HANDLES
public struct TextureArrayWindow { public TextureArrayRef entries[kBindlessWindowHandles]; };
public ParameterBlock<TextureArrayWindow> gTexturesArray;
public Texture2DArray bindless_texture_array(uint index) { return gTexturesArray.entries[index & (kBindlessWindowHandles - 1u)].texture; }
#else
public struct ArrayHandleWindow { public uint4 entries[kBindlessWindowHandles / 2u]; };
JAGE_VK_TABLE(2) public ConstantBuffer<ArrayHandleWindow> gTexturesArray;
uint2 array_window_entry(uint4 pair, uint index) { return (index & 1u) != 0u ? pair.zw : pair.xy; }
public Texture2DArray bindless_texture_array(uint index) { const uint i = index & (kBindlessWindowHandles - 1u); return Texture2DArray.Handle(array_window_entry(gTexturesArray.entries[i >> 1u], i)); }
#endif
#else
JAGE_VK_TABLE(2) public StructuredBuffer<TextureArrayRef> gTexturesArray;
public Texture2DArray bindless_texture_array(uint index) { return gTexturesArray[index & (kBindlessTableTextures - 1u)].texture; }
#endif

#if !JAGE_BINDLESS_SLOTS
public float4 sample_bindless_array(uint texture, uint sampler, float2 uv, float layer) {
    return bindless_texture_array(texture).Sample(bindless_sampler(sampler), float3(uv, layer));
}
// explicit gradients: usable where the path depends on the pixel (no implicit derivatives)
public float4 sample_bindless_array_grad(uint texture, uint sampler, float2 uv, float layer, float2 dx, float2 dy) {
    return bindless_texture_array(texture).SampleGrad(bindless_sampler(sampler), float3(uv, layer), dx, dy);
}
public float4 sample_bindless_array_level(uint texture, uint sampler, float2 uv, float layer, float level) {
    return bindless_texture_array(texture).SampleLevel(bindless_sampler(sampler), float3(uv, layer), level);
}
#endif
