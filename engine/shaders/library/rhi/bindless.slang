// source: own, manual 07 "Bindless table"
// The bindless tables of the RHI: indices from Device::bindless_index, always read through the functions below.
module bindless;

#if JAGE_BINDLESS_PLATFORM_FETCH
// An external platform's descriptor fetch: its module platform_bindless exports getDescriptorFromHandle.
import platform_bindless;
#endif

public struct TextureRef { public Texture2D.Handle texture; };
public struct TextureCubeRef { public TextureCube.Handle texture; };
public struct SamplerRef { public SamplerState.Handle sampler; };
public struct BufferRef { public ByteAddressBuffer.Handle buffer; };

public static const uint kBindlessWindowHandles = 8192;  // 64 KiB of 8-byte entries
// Every index is masked into its table: a load the GPU's compiler hoists above a caller's sentinel test stays inside the buffer (manual 08).
public static const uint kBindlessTableTextures = 65536, kBindlessTableBuffers = 65536, kBindlessTableSamplers = 8192;

#if JAGE_VULKAN_BINDINGS
// Vulkan: the handle tables sit at fixed bindings of set 1, the descriptor heap in set 2 (manual 07)
#define JAGE_VK_TABLE(b) [vk::binding(b, 1)]
#if !JAGE_BINDLESS_PLATFORM_FETCH
// one heap binding per descriptor type: no mutable descriptor types needed
export T getDescriptorFromHandle<T>(DescriptorHandle<T> handle) where T : IOpaqueDescriptor { return defaultGetDescriptorFromHandle(handle, BindlessDescriptorOptions.None); }
#endif
#else
#define JAGE_VK_TABLE(b)
#endif

#if JAGE_BINDLESS_SLOTS
// The slots profile (manual 07, "Texture slots"): no table, texture units by sampler type; the slot map gives a global handle's and the
// selected window's texture's ordinal within its type plus one, and 0 reads white without a unit.
#include "slot_ladder.slang"
public static const uint kSlotGlobalHandles = 256, kSlotWindowTextures = 16;
public static const float4 kSlotWhite = float4(1.0, 1.0, 1.0, 1.0);
public struct SlotMapData { public uint4 entries[(kSlotGlobalHandles + kSlotWindowTextures) / 4u]; };
[vk::binding(0, 1)] public ConstantBuffer<SlotMapData> JageSlotMap;
#if JAGE_SLOT_SPLIT_2D > 0
#if JAGE_SLOT_SEPARATE
public struct SlotUnit2D {
    public Texture2D t;
    public SamplerState s;
    public float4 Sample(float2 uv) { return t.Sample(s, uv); }
    public float4 SampleLevel(float2 uv, float level) { return t.SampleLevel(s, uv, level); }
    public float4 SampleGrad(float2 uv, float2 dx, float2 dy) { return t.SampleGrad(s, uv, dx, dy); }
    public float4 SampleBias(float2 uv, float bias) { return t.SampleBias(s, uv, bias); }
    public float4 Load(int3 at) { return t.Load(at); }
    public void GetDimensions(out uint w, out uint h) { t.GetDimensions(w, h); }
    public float4 GatherRed(float2 uv) { return t.GatherRed(s, uv); }
    public float4 GatherGreen(float2 uv) { return t.GatherGreen(s, uv); }
    public float4 GatherBlue(float2 uv) { return t.GatherBlue(s, uv); }
    public float4 GatherAlpha(float2 uv) { return t.GatherAlpha(s, uv); }
};
public SlotUnit2D slot_unit_2d_make(Texture2D t, SamplerState s) { SlotUnit2D u; u.t = t; u.s = s; return u; }
#define gSlots2D_unit(T, S) slot_unit_2d_make(T, S)
#if JAGE_SLOT_SPLIT_2D > 0
[vk::binding(16, 1)] public Texture2D gSlots2D0;
[vk::binding(17, 1)] public SamplerState gSlots2D0S;
#endif
#if JAGE_SLOT_SPLIT_2D > 1
[vk::binding(18, 1)] public Texture2D gSlots2D1;
[vk::binding(19, 1)] public SamplerState gSlots2D1S;
#endif
#if JAGE_SLOT_SPLIT_2D > 2
[vk::binding(20, 1)] public Texture2D gSlots2D2;
[vk::binding(21, 1)] public SamplerState gSlots2D2S;
#endif
#if JAGE_SLOT_SPLIT_2D > 3
[vk::binding(22, 1)] public Texture2D gSlots2D3;
[vk::binding(23, 1)] public SamplerState gSlots2D3S;
#endif
#if JAGE_SLOT_SPLIT_2D > 4
[vk::binding(24, 1)] public Texture2D gSlots2D4;
[vk::binding(25, 1)] public SamplerState gSlots2D4S;
#endif
#if JAGE_SLOT_SPLIT_2D > 5
[vk::binding(26, 1)] public Texture2D gSlots2D5;
[vk::binding(27, 1)] public SamplerState gSlots2D5S;
#endif
#if JAGE_SLOT_SPLIT_2D > 6
[vk::binding(28, 1)] public Texture2D gSlots2D6;
[vk::binding(29, 1)] public SamplerState gSlots2D6S;
#endif
#if JAGE_SLOT_SPLIT_2D > 7
[vk::binding(30, 1)] public Texture2D gSlots2D7;
[vk::binding(31, 1)] public SamplerState gSlots2D7S;
#endif
#if JAGE_SLOT_SPLIT_2D > 8
[vk::binding(32, 1)] public Texture2D gSlots2D8;
[vk::binding(33, 1)] public SamplerState gSlots2D8S;
#endif
#if JAGE_SLOT_SPLIT_2D > 9
[vk::binding(34, 1)] public Texture2D gSlots2D9;
[vk::binding(35, 1)] public SamplerState gSlots2D9S;
#endif
#if JAGE_SLOT_SPLIT_2D > 10
[vk::binding(36, 1)] public Texture2D gSlots2D10;
[vk::binding(37, 1)] public SamplerState gSlots2D10S;
#endif
#if JAGE_SLOT_SPLIT_2D > 11
[vk::binding(38, 1)] public Texture2D gSlots2D11;
[vk::binding(39, 1)] public SamplerState gSlots2D11S;
#endif
#if JAGE_SLOT_SPLIT_2D > 12
[vk::binding(40, 1)] public Texture2D gSlots2D12;
[vk::binding(41, 1)] public SamplerState gSlots2D12S;
#endif
#if JAGE_SLOT_SPLIT_2D > 13
[vk::binding(42, 1)] public Texture2D gSlots2D13;
[vk::binding(43, 1)] public SamplerState gSlots2D13S;
#endif
#else
[vk::binding(2, 1)] public Sampler2D gSlots2D[JAGE_SLOT_SPLIT_2D];
#endif
#endif
#if JAGE_SLOT_SPLIT_CUBE > 0
#if JAGE_SLOT_SEPARATE
public struct SlotUnitCube {
    public TextureCube t;
    public SamplerState s;
    public float4 Sample(float3 d) { return t.Sample(s, d); }
    public float4 SampleLevel(float3 d, float level) { return t.SampleLevel(s, d, level); }
    public float4 SampleGrad(float3 d, float3 dx, float3 dy) { return t.SampleGrad(s, d, dx, dy); }
    public float4 SampleBias(float3 d, float bias) { return t.SampleBias(s, d, bias); }
};
public SlotUnitCube slot_unit_cube_make(TextureCube t, SamplerState s) { SlotUnitCube u; u.t = t; u.s = s; return u; }
#define gSlotsCube_unit(T, S) slot_unit_cube_make(T, S)
#if JAGE_SLOT_SPLIT_CUBE > 0
[vk::binding(48, 1)] public TextureCube gSlotsCube0;
[vk::binding(49, 1)] public SamplerState gSlotsCube0S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 1
[vk::binding(50, 1)] public TextureCube gSlotsCube1;
[vk::binding(51, 1)] public SamplerState gSlotsCube1S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 2
[vk::binding(52, 1)] public TextureCube gSlotsCube2;
[vk::binding(53, 1)] public SamplerState gSlotsCube2S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 3
[vk::binding(54, 1)] public TextureCube gSlotsCube3;
[vk::binding(55, 1)] public SamplerState gSlotsCube3S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 4
[vk::binding(56, 1)] public TextureCube gSlotsCube4;
[vk::binding(57, 1)] public SamplerState gSlotsCube4S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 5
[vk::binding(58, 1)] public TextureCube gSlotsCube5;
[vk::binding(59, 1)] public SamplerState gSlotsCube5S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 6
[vk::binding(60, 1)] public TextureCube gSlotsCube6;
[vk::binding(61, 1)] public SamplerState gSlotsCube6S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 7
[vk::binding(62, 1)] public TextureCube gSlotsCube7;
[vk::binding(63, 1)] public SamplerState gSlotsCube7S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 8
[vk::binding(64, 1)] public TextureCube gSlotsCube8;
[vk::binding(65, 1)] public SamplerState gSlotsCube8S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 9
[vk::binding(66, 1)] public TextureCube gSlotsCube9;
[vk::binding(67, 1)] public SamplerState gSlotsCube9S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 10
[vk::binding(68, 1)] public TextureCube gSlotsCube10;
[vk::binding(69, 1)] public SamplerState gSlotsCube10S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 11
[vk::binding(70, 1)] public TextureCube gSlotsCube11;
[vk::binding(71, 1)] public SamplerState gSlotsCube11S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 12
[vk::binding(72, 1)] public TextureCube gSlotsCube12;
[vk::binding(73, 1)] public SamplerState gSlotsCube12S;
#endif
#if JAGE_SLOT_SPLIT_CUBE > 13
[vk::binding(74, 1)] public TextureCube gSlotsCube13;
[vk::binding(75, 1)] public SamplerState gSlotsCube13S;
#endif
#else
[vk::binding(3, 1)] public SamplerCube gSlotsCube[JAGE_SLOT_SPLIT_CUBE];
#endif
#endif
// A texture's ordinal plus one within its type: entry h for a global handle h, 256 + (h & 15) for a window's, 0 past the table.
public uint slot_of(uint index) {
    const uint e = index < kSlotGlobalHandles ? index : (index < kBindlessTableTextures ? kSlotGlobalHandles + (index & (kSlotWindowTextures - 1u)) : kSlotGlobalHandles + kSlotWindowTextures);
    return e < kSlotGlobalHandles + kSlotWindowTextures ? JageSlotMap.entries[e >> 2u][e & 3u] : 0u;
}
// a type without units declares no ladder, so a read of it fails the compile instead of reading white
#if JAGE_SLOT_SPLIT_2D > 0
public float4 sample_bindless(uint texture, uint sampler, float2 uv) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .Sample(uv), kSlotWhite) }
public float4 sample_bindless_level(uint texture, uint sampler, float2 uv, float level) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .SampleLevel(uv, level), kSlotWhite) }
public float4 sample_bindless_grad(uint texture, uint sampler, float2 uv, float2 dx, float2 dy) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .SampleGrad(uv, dx, dy), kSlotWhite) }
public float4 sample_bindless_bias(uint texture, uint sampler, float2 uv, float bias) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .SampleBias(uv, bias), kSlotWhite) }
public float4 load_bindless(uint texture, int3 at) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .Load(at), kSlotWhite) }
int2 slot_size_2d(uint v) { uint w = 1u, h = 1u; JAGE_SLOT_CALL(gSlots2D, JAGE_SLOT_SPLIT_2D, v, .GetDimensions(w, h)) return int2(int(w), int(h)); }
public void size_bindless(uint texture, out uint width, out uint height) { const int2 e = slot_size_2d(slot_of(texture)); width = uint(e.x); height = uint(e.y); }
public void size_bindless(uint texture, out float width, out float height) { const int2 e = slot_size_2d(slot_of(texture)); width = float(e.x); height = float(e.y); }
// A gather as four fetches of the bilinear footprint, clamped to the edge (GLSL ES 3.00 has no textureGather): x (0, 1), y (1, 1), z (1, 0), w (0, 0).
float4 gather_slot(uint texture, float2 uv, uint channel) {
    const uint v = slot_of(texture);
    const int2 e = slot_size_2d(v);
    const int2 b = int2(floor(uv * float2(e) - 0.5));
    const int2 last = e - 1;
    const float4 t01 = load_bindless(texture, int3(clamp(b + int2(0, 1), int2(0, 0), last), 0)), t11 = load_bindless(texture, int3(clamp(b + int2(1, 1), int2(0, 0), last), 0));
    const float4 t10 = load_bindless(texture, int3(clamp(b + int2(1, 0), int2(0, 0), last), 0)), t00 = load_bindless(texture, int3(clamp(b, int2(0, 0), last), 0));
    return float4(t01[channel], t11[channel], t10[channel], t00[channel]);
}
#if JAGE_SLOT_SEPARATE
// WGSL gathers with the unit's sampler, one read a unit instead of four fetches and a size, as the table targets gather
public float4 gather_bindless(uint texture, uint sampler, float2 uv) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .GatherRed(uv), kSlotWhite) }
public float4 gather_bindless_red(uint texture, uint sampler, float2 uv) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .GatherRed(uv), kSlotWhite) }
public float4 gather_bindless_green(uint texture, uint sampler, float2 uv) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .GatherGreen(uv), kSlotWhite) }
public float4 gather_bindless_blue(uint texture, uint sampler, float2 uv) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .GatherBlue(uv), kSlotWhite) }
public float4 gather_bindless_alpha(uint texture, uint sampler, float2 uv) { JAGE_SLOT_LADDER(gSlots2D, JAGE_SLOT_SPLIT_2D, slot_of(texture), , .GatherAlpha(uv), kSlotWhite) }
#else
public float4 gather_bindless(uint texture, uint sampler, float2 uv) { return gather_slot(texture, uv, 0u); }
public float4 gather_bindless_red(uint texture, uint sampler, float2 uv) { return gather_slot(texture, uv, 0u); }
public float4 gather_bindless_green(uint texture, uint sampler, float2 uv) { return gather_slot(texture, uv, 1u); }
public float4 gather_bindless_blue(uint texture, uint sampler, float2 uv) { return gather_slot(texture, uv, 2u); }
public float4 gather_bindless_alpha(uint texture, uint sampler, float2 uv) { return gather_slot(texture, uv, 3u); }
#endif
// The mip level from the footprint's derivatives (GLSL ES 3.00 has no textureQueryLod), unclamped like CalculateLevelOfDetail's.
public float lod_bindless(uint texture, uint sampler, float2 uv) {
    const float2 t = uv * float2(slot_size_2d(slot_of(texture)));
    return log2(max(max(length(ddx(t)), length(ddy(t))), 1e-8));
}
// A 2D texture or a sampler a function keeps in a local or takes as a parameter: its index here, read through the methods of the object.
public struct BindlessSampler { public uint index; };
public struct BindlessTexture2D {
    public uint index;
    public float4 Load(int3 at) { return load_bindless(index, at); }
    public float4 Sample(BindlessSampler s, float2 uv) { return sample_bindless(index, s.index, uv); }
    public float4 SampleLevel(BindlessSampler s, float2 uv, float level) { return sample_bindless_level(index, s.index, uv, level); }
    public float4 GatherRed(BindlessSampler s, float2 uv) { return gather_bindless_red(index, s.index, uv); }
    public void GetDimensions(out uint width, out uint height) { size_bindless(index, width, height); }
    public void GetDimensions(out float width, out float height) { size_bindless(index, width, height); }
};
public BindlessTexture2D bindless_texture_ref(uint texture) { BindlessTexture2D t; t.index = texture; return t; }
public BindlessSampler bindless_sampler_ref(uint sampler) { BindlessSampler s; s.index = sampler; return s; }
#endif
#if JAGE_SLOT_SPLIT_CUBE > 0
public float4 sample_bindless_cube(uint texture, uint sampler, float3 d) { JAGE_SLOT_LADDER(gSlotsCube, JAGE_SLOT_SPLIT_CUBE, slot_of(texture), , .Sample(d), kSlotWhite) }
public float4 sample_bindless_cube_level(uint texture, uint sampler, float3 d, float level) { JAGE_SLOT_LADDER(gSlotsCube, JAGE_SLOT_SPLIT_CUBE, slot_of(texture), , .SampleLevel(d, level), kSlotWhite) }
public float4 sample_bindless_cube_bias(uint texture, uint sampler, float3 d, float bias) { JAGE_SLOT_LADDER(gSlotsCube, JAGE_SLOT_SPLIT_CUBE, slot_of(texture), , .SampleBias(d, bias), kSlotWhite) }
public float4 sample_bindless_cube_grad(uint texture, uint sampler, float3 d, float3 dx, float3 dy) { JAGE_SLOT_LADDER(gSlotsCube, JAGE_SLOT_SPLIT_CUBE, slot_of(texture), , .SampleGrad(d, dx, dy), kSlotWhite) }
#endif
#elif JAGE_BINDLESS_CONSTANT_TABLE
#if JAGE_BINDLESS_NATIVE_HANDLES
// Metal: a parameter block, not a ConstantBuffer (Slang would give every handle its own buffer index).
public struct TextureWindow { public TextureRef entries[kBindlessWindowHandles]; };
public struct TextureCubeWindow { public TextureCubeRef entries[kBindlessWindowHandles]; };
public struct SamplerWindow { public SamplerRef entries[kBindlessWindowHandles]; };
public struct BufferWindow { public BufferRef entries[kBindlessWindowHandles]; };
public ParameterBlock<TextureWindow> gTextures;
public ParameterBlock<TextureCubeWindow> gTexturesCube;  // the same table read as cube textures
public ParameterBlock<SamplerWindow> gSamplers;
public ParameterBlock<BufferWindow> gBuffers;
public Texture2D bindless_texture(uint index) { return gTextures.entries[index & (kBindlessWindowHandles - 1u)].texture; }
public TextureCube bindless_texture_cube(uint index) { return gTexturesCube.entries[index & (kBindlessWindowHandles - 1u)].texture; }
public SamplerState bindless_sampler(uint index) { return gSamplers.entries[index & (kBindlessWindowHandles - 1u)].sampler; }
public ByteAddressBuffer bindless_buffer(uint index) { return gBuffers.entries[index & (kBindlessWindowHandles - 1u)].buffer; }
#else
// Heap targets: two 8-byte handles per 16-byte element, the array stride of HLSL and std140 constant buffers.
public struct HandleWindow { public uint4 entries[kBindlessWindowHandles / 2u]; };
JAGE_VK_TABLE(0) public ConstantBuffer<HandleWindow> gTextures;
JAGE_VK_TABLE(1) public ConstantBuffer<HandleWindow> gTexturesCube;  // the same table read as cube textures
JAGE_VK_TABLE(4) public ConstantBuffer<HandleWindow> gSamplers;
JAGE_VK_TABLE(5) public ConstantBuffer<HandleWindow> gBuffers;
uint2 window_entry(uint4 pair, uint index) { return (index & 1u) != 0u ? pair.zw : pair.xy; }
public Texture2D bindless_texture(uint index) { const uint i = index & (kBindlessWindowHandles - 1u); return Texture2D.Handle(window_entry(gTextures.entries[i >> 1u], i)); }
public TextureCube bindless_texture_cube(uint index) { const uint i = index & (kBindlessWindowHandles - 1u); return TextureCube.Handle(window_entry(gTexturesCube.entries[i >> 1u], i)); }
public SamplerState bindless_sampler(uint index) { const uint i = index & (kBindlessWindowHandles - 1u); return SamplerState.Handle(window_entry(gSamplers.entries[i >> 1u], i)); }
public ByteAddressBuffer bindless_buffer(uint index) { const uint i = index & (kBindlessWindowHandles - 1u); return ByteAddressBuffer.Handle(window_entry(gBuffers.entries[i >> 1u], i)); }
#endif
#else
JAGE_VK_TABLE(0) public StructuredBuffer<TextureRef> gTextures;
JAGE_VK_TABLE(1) public StructuredBuffer<TextureCubeRef> gTexturesCube;  // the same table read as cube textures (an index of a TextureCube texture)
JAGE_VK_TABLE(4) public StructuredBuffer<SamplerRef> gSamplers;
JAGE_VK_TABLE(5) public StructuredBuffer<BufferRef> gBuffers;
public Texture2D bindless_texture(uint index) { return gTextures[index & (kBindlessTableTextures - 1u)].texture; }
public TextureCube bindless_texture_cube(uint index) { return gTexturesCube[index & (kBindlessTableTextures - 1u)].texture; }
public SamplerState bindless_sampler(uint index) { return gSamplers[index & (kBindlessTableSamplers - 1u)].sampler; }
public ByteAddressBuffer bindless_buffer(uint index) { return gBuffers[index & (kBindlessTableBuffers - 1u)].buffer; }
#endif

#if !JAGE_BINDLESS_SLOTS
public float4 sample_bindless(uint texture, uint sampler, float2 uv) {
    return bindless_texture(texture).Sample(bindless_sampler(sampler), uv);
}
// explicit mip level: usable inside branches and loops (no implicit derivatives)
public float4 sample_bindless_level(uint texture, uint sampler, float2 uv, float level) {
    return bindless_texture(texture).SampleLevel(bindless_sampler(sampler), uv, level);
}
// explicit gradients: the mip level and the anisotropy of a footprint the caller computes (no implicit derivatives)
public float4 sample_bindless_grad(uint texture, uint sampler, float2 uv, float2 dx, float2 dy) {
    return bindless_texture(texture).SampleGrad(bindless_sampler(sampler), uv, dx, dy);
}
// implicit derivatives, `bias` levels added; source: own, manual 15 "Mip bias"
public float4 sample_bindless_bias(uint texture, uint sampler, float2 uv, float bias) {
    return bindless_texture(texture).SampleBias(bindless_sampler(sampler), uv, bias);
}
#endif
