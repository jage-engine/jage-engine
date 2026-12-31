// source: own, manual 07 "Bindless table"
// The bindless texture table as multisampled textures (gTexturesMS): a single-channel target read sample by sample.
module bindless_ms;
import bindless;

#if JAGE_VULKAN_BINDINGS
#define JAGE_VK_TABLE(b) [vk::binding(b, 1)]
#else
#define JAGE_VK_TABLE(b)
#endif

public struct TextureMSRef { public Texture2DMS<float>.Handle texture; };

#if JAGE_BINDLESS_SLOTS
// OpenGL ES 3.0 samples no multisampled texture: the slots profile has no such view (manual 07, "Texture slots")
#elif JAGE_BINDLESS_CONSTANT_TABLE
#if JAGE_BINDLESS_NATIVE_HANDLES
public struct TextureMSWindow { public TextureMSRef entries[kBindlessWindowHandles]; };
public ParameterBlock<TextureMSWindow> gTexturesMS;
public Texture2DMS<float> bindless_texture_ms(uint index) { return gTexturesMS.entries[index & (kBindlessWindowHandles - 1u)].texture; }
#else
public struct MSHandleWindow { public uint4 entries[kBindlessWindowHandles / 2u]; };
JAGE_VK_TABLE(6) public ConstantBuffer<MSHandleWindow> gTexturesMS;
uint2 ms_window_entry(uint4 pair, uint index) { return (index & 1u) != 0u ? pair.zw : pair.xy; }
public Texture2DMS<float> bindless_texture_ms(uint index) { const uint i = index & (kBindlessWindowHandles - 1u); return Texture2DMS<float>.Handle(ms_window_entry(gTexturesMS.entries[i >> 1u], i)); }
#endif
#else
JAGE_VK_TABLE(6) public StructuredBuffer<TextureMSRef> gTexturesMS;
public Texture2DMS<float> bindless_texture_ms(uint index) { return gTexturesMS[index & (kBindlessTableTextures - 1u)].texture; }
#endif

// One sample of texel p: Slang hands Metal's texture2d_ms::read an int2, which it has no overload for.
public float load_ms(Texture2DMS<float> texture, uint2 p, uint sample) {
    __target_switch {
    case metal: __intrinsic_asm "$0.read(uint2($1), uint($2)).x";
    default: return texture.Load(int2(p), int(sample));
    }
}
