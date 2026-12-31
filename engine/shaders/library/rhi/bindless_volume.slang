// source: own, manual 07 "Bindless table"
// The bindless texture table as 3D textures (gTextures3D): one handle per draw, never per pixel.
module bindless_volume;
import bindless;

#if JAGE_VULKAN_BINDINGS
#define JAGE_VK_TABLE(b) [vk::binding(b, 1)]
#else
#define JAGE_VK_TABLE(b)
#endif

public struct TextureVolumeRef { public Texture3D.Handle texture; };

#if JAGE_BINDLESS_SLOTS
// The slots profile: the 3D units of the family's split, reached by the slot map like 2D textures (manual 07, "Texture slots").
#include "slot_ladder.slang"
#if JAGE_SLOT_SPLIT_3D > 0
#if JAGE_SLOT_SEPARATE
public struct SlotUnit3D {
    public Texture3D t;
    public SamplerState s;
    public float4 Sample(float3 uvw) { return t.Sample(s, uvw); }
    public float4 SampleLevel(float3 uvw, float level) { return t.SampleLevel(s, uvw, level); }
    public float4 SampleGrad(float3 uvw, float3 dx, float3 dy) { return t.SampleGrad(s, uvw, dx, dy); }
    public float4 Load(int4 at) { return t.Load(at); }
};
public SlotUnit3D slot_unit_3d_make(Texture3D t, SamplerState s) { SlotUnit3D u; u.t = t; u.s = s; return u; }
#define gSlots3D_unit(T, S) slot_unit_3d_make(T, S)
#if JAGE_SLOT_SPLIT_3D > 0
[vk::binding(112, 1)] public Texture3D gSlots3D0;
[vk::binding(113, 1)] public SamplerState gSlots3D0S;
#endif
#if JAGE_SLOT_SPLIT_3D > 1
[vk::binding(114, 1)] public Texture3D gSlots3D1;
[vk::binding(115, 1)] public SamplerState gSlots3D1S;
#endif
#if JAGE_SLOT_SPLIT_3D > 2
[vk::binding(116, 1)] public Texture3D gSlots3D2;
[vk::binding(117, 1)] public SamplerState gSlots3D2S;
#endif
#if JAGE_SLOT_SPLIT_3D > 3
[vk::binding(118, 1)] public Texture3D gSlots3D3;
[vk::binding(119, 1)] public SamplerState gSlots3D3S;
#endif
#if JAGE_SLOT_SPLIT_3D > 4
[vk::binding(120, 1)] public Texture3D gSlots3D4;
[vk::binding(121, 1)] public SamplerState gSlots3D4S;
#endif
#if JAGE_SLOT_SPLIT_3D > 5
[vk::binding(122, 1)] public Texture3D gSlots3D5;
[vk::binding(123, 1)] public SamplerState gSlots3D5S;
#endif
#if JAGE_SLOT_SPLIT_3D > 6
[vk::binding(124, 1)] public Texture3D gSlots3D6;
[vk::binding(125, 1)] public SamplerState gSlots3D6S;
#endif
#if JAGE_SLOT_SPLIT_3D > 7
[vk::binding(126, 1)] public Texture3D gSlots3D7;
[vk::binding(127, 1)] public SamplerState gSlots3D7S;
#endif
#if JAGE_SLOT_SPLIT_3D > 8
[vk::binding(128, 1)] public Texture3D gSlots3D8;
[vk::binding(129, 1)] public SamplerState gSlots3D8S;
#endif
#if JAGE_SLOT_SPLIT_3D > 9
[vk::binding(130, 1)] public Texture3D gSlots3D9;
[vk::binding(131, 1)] public SamplerState gSlots3D9S;
#endif
#if JAGE_SLOT_SPLIT_3D > 10
[vk::binding(132, 1)] public Texture3D gSlots3D10;
[vk::binding(133, 1)] public SamplerState gSlots3D10S;
#endif
#if JAGE_SLOT_SPLIT_3D > 11
[vk::binding(134, 1)] public Texture3D gSlots3D11;
[vk::binding(135, 1)] public SamplerState gSlots3D11S;
#endif
#if JAGE_SLOT_SPLIT_3D > 12
[vk::binding(136, 1)] public Texture3D gSlots3D12;
[vk::binding(137, 1)] public SamplerState gSlots3D12S;
#endif
#if JAGE_SLOT_SPLIT_3D > 13
[vk::binding(138, 1)] public Texture3D gSlots3D13;
[vk::binding(139, 1)] public SamplerState gSlots3D13S;
#endif
#else
[vk::binding(5, 1)] public Sampler3D gSlots3D[JAGE_SLOT_SPLIT_3D];
#endif
public float4 sample_bindless_3d(uint texture, uint sampler, float3 uvw) { JAGE_SLOT_LADDER(gSlots3D, JAGE_SLOT_SPLIT_3D, slot_of(texture), , .Sample(uvw), kSlotWhite) }
public float4 sample_bindless_3d_level(uint texture, uint sampler, float3 uvw, float level) { JAGE_SLOT_LADDER(gSlots3D, JAGE_SLOT_SPLIT_3D, slot_of(texture), , .SampleLevel(uvw, level), kSlotWhite) }
public float4 sample_bindless_3d_grad(uint texture, uint sampler, float3 uvw, float3 dx, float3 dy) { JAGE_SLOT_LADDER(gSlots3D, JAGE_SLOT_SPLIT_3D, slot_of(texture), , .SampleGrad(uvw, dx, dy), kSlotWhite) }
public float4 load_bindless_3d(uint texture, int4 at) { JAGE_SLOT_LADDER(gSlots3D, JAGE_SLOT_SPLIT_3D, slot_of(texture), , .Load(at), kSlotWhite) }
#endif
#elif JAGE_BINDLESS_CONSTANT_TABLE
#if JAGE_BINDLESS_NATIVE_HANDLES
public struct TextureVolumeWindow { public TextureVolumeRef entries[kBindlessWindowHandles]; };
public ParameterBlock<TextureVolumeWindow> gTextures3D;
public Texture3D bindless_texture_3d(uint index) { return gTextures3D.entries[index & (kBindlessWindowHandles - 1u)].texture; }
#else
public struct VolumeHandleWindow { public uint4 entries[kBindlessWindowHandles / 2u]; };
JAGE_VK_TABLE(3) public ConstantBuffer<VolumeHandleWindow> gTextures3D;
uint2 volume_window_entry(uint4 pair, uint index) { return (index & 1u) != 0u ? pair.zw : pair.xy; }
public Texture3D bindless_texture_3d(uint index) { const uint i = index & (kBindlessWindowHandles - 1u); return Texture3D.Handle(volume_window_entry(gTextures3D.entries[i >> 1u], i)); }
#endif
#else
JAGE_VK_TABLE(3) public StructuredBuffer<TextureVolumeRef> gTextures3D;
public Texture3D bindless_texture_3d(uint index) { return gTextures3D[index & (kBindlessTableTextures - 1u)].texture; }
#endif

#if !JAGE_BINDLESS_SLOTS
public float4 sample_bindless_3d(uint texture, uint sampler, float3 uvw) {
    return bindless_texture_3d(texture).Sample(bindless_sampler(sampler), uvw);
}
public float4 sample_bindless_3d_level(uint texture, uint sampler, float3 uvw, float level) {
    return bindless_texture_3d(texture).SampleLevel(bindless_sampler(sampler), uvw, level);
}
public float4 sample_bindless_3d_grad(uint texture, uint sampler, float3 uvw, float3 dx, float3 dy) {
    return bindless_texture_3d(texture).SampleGrad(bindless_sampler(sampler), uvw, dx, dy);
}
#endif
