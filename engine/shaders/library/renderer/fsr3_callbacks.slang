// source: own, manual 15 "Upscalers"
// Resource callbacks for the FidelityFX headers.
#define FFX_GPU 1
#define FFX_HLSL 1
#define FFX_HLSL_SM 62
#define FFX_HALF 0
#define FFX_SPD_NO_WAVE_OPERATIONS 1
#define FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT 1
#define FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1
#define FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS 0
#define FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH 0
#define FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE 0
#ifndef FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING
#define FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING 0
#endif
#include "ffx_core.h"

// The upscaler's constants in the field order of cbFSR3Upscaler, padded to 160 bytes.
struct Fsr3Constants {
    int2 iRenderSize;
    int2 iPreviousFrameRenderSize;
    int2 iUpscaleSize;
    int2 iPreviousFrameUpscaleSize;
    int2 iMaxRenderSize;
    int2 iMaxUpscaleSize;
    float4 fDeviceToViewDepth;
    float2 fJitter;
    float2 fPreviousFrameJitter;
    float2 fMotionVectorScale;
    float2 fDownscaleFactor;
    float2 fMotionVectorJitterCancellation;
    float fTanHalfFOV;
    float fJitterSequenceLength;
    float fDeltaTime;
    float fDeltaPreExposure;
    float fViewSpaceToMetersFactor;
    float fFrameIndex;
    float fVelocityFactor;
    float fReactivenessScale;
    float fShadingChangeScale;
    float fAccumulationAddedPerFrame;
    float fMinDisocclusionAccumulation;
    float pad0, pad1, pad2;
};
ConstantBuffer<Fsr3Constants> gFsr;

// Read indices, clamp sampler, pyramid and sharpening parameters occupy 112 bytes.
struct Fsr3Push {
    uint color, depth, motion, dilated_depth;
    uint dilated_motion, current_luma, previous_luma, farthest_depth;
    uint farthest_mip1, spd_mips, shading_change, accumulation;
    uint reactive_masks, luma_history, luma_instability, history;
    uint rcas_input, linear_sampler, spd_mip_count, spd_work_groups;
    uint spd_offset_x, spd_offset_y, mip5_width, mip5_height;
    uint4 rcas;
};
ConstantBuffer<Fsr3Push> gPush;

FfxInt32x2 RenderSize() { return gFsr.iRenderSize; }
FfxInt32x2 PreviousFrameRenderSize() { return gFsr.iPreviousFrameRenderSize; }
FfxInt32x2 MaxRenderSize() { return gFsr.iMaxRenderSize; }
FfxInt32x2 UpscaleSize() { return gFsr.iUpscaleSize; }
FfxInt32x2 PreviousFrameUpscaleSize() { return gFsr.iPreviousFrameUpscaleSize; }
FfxInt32x2 MaxUpscaleSize() { return gFsr.iMaxUpscaleSize; }
FfxFloat32x2 Jitter() { return gFsr.fJitter; }
FfxFloat32x2 PreviousFrameJitter() { return gFsr.fPreviousFrameJitter; }
FfxFloat32x4 DeviceToViewSpaceTransformFactors() { return gFsr.fDeviceToViewDepth; }
FfxFloat32x2 MotionVectorScale() { return gFsr.fMotionVectorScale; }
FfxFloat32x2 DownscaleFactor() { return gFsr.fDownscaleFactor; }
FfxFloat32x2 MotionVectorJitterCancellation() { return gFsr.fMotionVectorJitterCancellation; }
FfxFloat32 TanHalfFoV() { return gFsr.fTanHalfFOV; }
FfxFloat32 JitterSequenceLength() { return gFsr.fJitterSequenceLength; }
FfxFloat32 DeltaTime() { return gFsr.fDeltaTime; }
FfxFloat32 DeltaPreExposure() { return gFsr.fDeltaPreExposure; }
FfxFloat32 ViewSpaceToMetersFactor() { return gFsr.fViewSpaceToMetersFactor; }
FfxFloat32 FrameIndex() { return gFsr.fFrameIndex; }
FfxFloat32 VelocityFactor() { return gFsr.fVelocityFactor; }
FfxFloat32 AccumulationAddedPerFrame() { return gFsr.fAccumulationAddedPerFrame; }
FfxFloat32 MinDisocclusionAccumulation() { return gFsr.fMinDisocclusionAccumulation; }

// The colour is pre-exposed and no exposure texture is given: FSR's default exposure of 1.
FfxFloat32 Exposure() { return 1.0f; }

FfxUInt32x4 RCASConfig() { return gPush.rcas; }
FfxUInt32 MipCount() { return gPush.spd_mip_count; }
FfxUInt32 NumWorkGroups() { return gPush.spd_work_groups; }
FfxUInt32x2 WorkGroupOffset() { return FfxUInt32x2(gPush.spd_offset_x, gPush.spd_offset_y); }
FfxUInt32x2 SPD_RenderSize() { return FfxUInt32x2(gFsr.iRenderSize); }

// No Lanczos table: the reprojection takes the reference kernel.
FfxFloat32 SampleLanczos2Weight(FfxFloat32 x) { return 0.0f; }

// The half-resolution textures' size, as their allocation rounds it.
FfxInt32x2 fsr_half_size() { return max(FfxInt32x2(1, 1), gFsr.iRenderSize / 2); }

// A texel of a bindless texture, zero outside `size` as a D3D12 load past the edge reads.
float4 fsr_load(uint texture, FfxUInt32x2 p, FfxInt32x2 size) {
    float4 v = float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (all(p < FfxUInt32x2(size))) v = bindless_load(texture, int3(int2(p), 0));
    return v;
}
float4 fsr_sample(uint texture, FfxFloat32x2 uv) { return bindless_sample_level(texture, gPush.linear_sampler, uv, 0.0f); }
bool fsr_inside(FfxUInt32x2 p, FfxInt32x2 size) { return all(p < FfxUInt32x2(size)); }

#if defined(FSR3UPSCALER_BIND_SRV_INPUT_DEPTH)
// Invert GetViewSpaceDepth. Empty pixels map to the far plane.
FfxFloat32 LoadInputDepth(FfxUInt32x2 iPxPos) {
    if (!fsr_inside(iPxPos, RenderSize())) return 0.0f;
    const FfxFloat32 fViewDepth = bindless_load(gPush.depth, int3(int2(iPxPos), 0)).r;
    if (!(fViewDepth > 0.0f)) return 1.0f;
    return gFsr.fDeviceToViewDepth[0] + gFsr.fDeviceToViewDepth[1] / fViewDepth;
}
#endif

#if defined(FSR3UPSCALER_BIND_SRV_REACTIVE_MASK)
// above 1: a drop of the rain, 0.9
// source: own, manual 15 "The resolve"
float fsr_reactive(float stored) { return (stored > 1.0f ? 0.9f : stored) * gFsr.fReactivenessScale; }
FfxFloat32 LoadReactiveMask(FfxUInt32x2 iPxPos) { return fsr_reactive(fsr_load(gPush.motion, iPxPos, RenderSize()).a); }
FfxInt32x2 GetReactiveMaskResourceDimensions() { return RenderSize(); }
FfxFloat32 SampleReactiveMask(FfxFloat32x2 fUV) { return fsr_reactive(fsr_sample(gPush.motion, fUV).a); }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_TRANSPARENCY_AND_COMPOSITION_MASK)
// No transparency and composition mask: FSR's 1x1 default of zero.
FfxFloat32 LoadTransparencyAndCompositionMask(FfxUInt32x2 iPxPos) { return 0.0f; }
FfxInt32x2 GetTransparencyAndCompositionMaskResourceDimensions() { return FfxInt32x2(1, 1); }
FfxFloat32 SampleTransparencyAndCompositionMask(FfxFloat32x2 fUV) { return 0.0f; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_INPUT_COLOR)
FfxFloat32x3 LoadInputColor(FfxUInt32x2 iPxPos) { return fsr_load(gPush.color, iPxPos, RenderSize()).rgb; }
FfxFloat32x3 SampleInputColor(FfxFloat32x2 fUV) { return fsr_sample(gPush.color, fUV).rgb; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_INPUT_MOTION_VECTORS)
FfxFloat32x2 LoadInputMotionVector(FfxUInt32x2 iPxDilatedMotionVectorPos) { return fsr_load(gPush.motion, iPxDilatedMotionVectorPos, RenderSize()).xy * MotionVectorScale(); }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_INTERNAL_UPSCALED)
FfxFloat32x4 LoadHistory(FfxUInt32x2 iPxHistory) { return fsr_load(gPush.history, iPxHistory, MaxUpscaleSize()); }
FfxFloat32x4 SampleHistory(FfxFloat32x2 fUV) { return fsr_sample(gPush.history, fUV); }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_LUMA_HISTORY)
FfxFloat32x4 LoadLumaHistory(FfxInt32x2 iPxPos) { return fsr_load(gPush.luma_history, FfxUInt32x2(iPxPos), MaxRenderSize()); }
FfxFloat32x4 SampleLumaHistory(FfxFloat32x2 fUV) { return fsr_sample(gPush.luma_history, fUV); }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_RCAS_INPUT)
FfxFloat32x4 LoadRCAS_Input(FfxInt32x2 iPxPos) { return fsr_load(gPush.rcas_input, FfxUInt32x2(iPxPos), MaxUpscaleSize()); }
FfxFloat32x3 SampleRCAS_Input(FfxFloat32x2 fUV) { return fsr_sample(gPush.rcas_input, fUV).rgb; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_ACCUMULATION)
FfxFloat32 SampleAccumulation(FfxFloat32x2 fUV) { return fsr_sample(gPush.accumulation, fUV).r; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_SHADING_CHANGE)
FfxFloat32 LoadShadingChange(FfxUInt32x2 iPxPos) { return fsr_load(gPush.shading_change, iPxPos, fsr_half_size()).r * gFsr.fShadingChangeScale; }
FfxFloat32 SampleShadingChange(FfxFloat32x2 fUV) { return fsr_sample(gPush.shading_change, fUV).r * gFsr.fShadingChangeScale; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_FARTHEST_DEPTH)
FfxInt32x2 GetFarthestDepthResourceDimensions() { return MaxRenderSize(); }
FfxFloat32 LoadFarthestDepth(FfxUInt32x2 iPxPos) { return fsr_load(gPush.farthest_depth, iPxPos, MaxRenderSize()).r; }
FfxFloat32 SampleFarthestDepth(FfxFloat32x2 fUV) { return fsr_sample(gPush.farthest_depth, fUV).r; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_FARTHEST_DEPTH_MIP1)
FfxInt32x2 GetFarthestDepthMip1ResourceDimensions() { return fsr_half_size(); }
FfxFloat32 LoadFarthestDepthMip1(FfxUInt32x2 iPxPos) { return fsr_load(gPush.farthest_mip1, iPxPos, fsr_half_size()).r; }
FfxFloat32 SampleFarthestDepthMip1(FfxFloat32x2 fUV) { return fsr_sample(gPush.farthest_mip1, fUV).r; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_CURRENT_LUMA)
FfxFloat32 LoadCurrentLuma(FfxUInt32x2 iPxPos) { return fsr_load(gPush.current_luma, iPxPos, MaxRenderSize()).r; }
FfxFloat32 SampleCurrentLuma(FfxFloat32x2 uv) { return fsr_sample(gPush.current_luma, uv).r; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_LUMA_INSTABILITY)
FfxFloat32 SampleLumaInstability(FfxFloat32x2 uv) { return fsr_sample(gPush.luma_instability, uv).r; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_PREVIOUS_LUMA)
FfxFloat32 LoadPreviousLuma(FfxUInt32x2 iPxPos) { return fsr_load(gPush.previous_luma, iPxPos, MaxRenderSize()).r; }
FfxFloat32 SamplePreviousLuma(FfxFloat32x2 uv) { return fsr_sample(gPush.previous_luma, uv).r; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_DILATED_MOTION_VECTORS)
FfxFloat32x2 LoadDilatedMotionVector(FfxUInt32x2 iPxInput) { return fsr_load(gPush.dilated_motion, iPxInput, MaxRenderSize()).xy; }
FfxFloat32x2 SampleDilatedMotionVector(FfxFloat32x2 fUV) { return fsr_sample(gPush.dilated_motion, fUV).xy; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_DILATED_DEPTH)
FfxFloat32 LoadDilatedDepth(FfxUInt32x2 iPxInput) { return fsr_load(gPush.dilated_depth, iPxInput, MaxRenderSize()).r; }
FfxFloat32 SampleDilatedDepth(FfxFloat32x2 fUV) { return fsr_sample(gPush.dilated_depth, fUV).r; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_DILATED_REACTIVE_MASKS)
FfxFloat32x4 SampleDilatedReactiveMasks(FfxFloat32x2 fUV) { return fsr_sample(gPush.reactive_masks, fUV); }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_SPD_MIPS)
FfxInt32x2 GetSPDMipDimensions(FfxUInt32 uMipLevel) { return max(FfxInt32x2(1, 1), fsr_half_size() >> int(uMipLevel)); }
FfxFloat32x2 SampleSPDMipLevel(FfxFloat32x2 fUV, FfxUInt32 mipLevel) { return bindless_sample_level(gPush.spd_mips, gPush.linear_sampler, fUV, float(mipLevel)).xy; }
#endif

// The reconstructed previous depth as one word a pixel, its index clamped into the buffer.
uint fsr_depth_word(FfxUInt32x2 iPxPos) { return min(iPxPos.y * uint(MaxRenderSize().x) + iPxPos.x, uint(MaxRenderSize().x * MaxRenderSize().y) - 1u); }

#if defined(FSR3UPSCALER_BIND_SRV_RECONSTRUCTED_PREV_NEAREST_DEPTH)
StructuredBuffer<uint> gReconstructedDepth;
FfxFloat32 LoadReconstructedPrevDepth(FfxUInt32x2 iPxPos) {
    if (!fsr_inside(iPxPos, MaxRenderSize())) return 0.0f;
    return asfloat(gReconstructedDepth[fsr_depth_word(iPxPos)]);
}
#endif

#if defined(FSR3UPSCALER_BIND_UAV_RECONSTRUCTED_PREV_NEAREST_DEPTH)
RWStructuredBuffer<uint> gReconstructedDepthOut;
// Use Device scope for the depth minimum where supported.
void fsr_depth_min(uint word, uint value) {
    __target_switch {
    case spirv:
#if defined(FSR3_DEVICE_SCOPE_ATOMICS)
        spirv_asm { OpAtomicUMin $$uint result &gReconstructedDepthOut[word] Device None $value };
#else
        spirv_asm { OpAtomicUMin $$uint result &gReconstructedDepthOut[word] Workgroup None $value };
#endif
    default:
        uint previous;
        InterlockedMin(gReconstructedDepthOut[word], value, previous);
    }
}
void StoreReconstructedDepth(FfxUInt32x2 iPxSample, FfxFloat32 fDepth) {
    if (fsr_inside(iPxSample, MaxRenderSize())) fsr_depth_min(fsr_depth_word(iPxSample), asuint(fDepth));
}
void SetReconstructedDepth(FfxUInt32x2 iPxSample, const FfxUInt32 uValue) {
    if (fsr_inside(iPxSample, MaxRenderSize())) gReconstructedDepthOut[fsr_depth_word(iPxSample)] = uValue;
}
#endif

#if defined(FSR3UPSCALER_BIND_UAV_DILATED_MOTION_VECTORS)
[format("rg16f")] RWTexture2D<float2> gDilatedMotionOut;
void StoreDilatedMotionVector(FfxUInt32x2 iPxPos, FfxFloat32x2 fMotionVector) { if (fsr_inside(iPxPos, MaxRenderSize())) gDilatedMotionOut[iPxPos] = fMotionVector; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_DILATED_DEPTH)
[format("r32f")] RWTexture2D<float> gDilatedDepthOut;
void StoreDilatedDepth(FfxUInt32x2 iPxPos, FfxFloat32 fDepth) { if (fsr_inside(iPxPos, MaxRenderSize())) gDilatedDepthOut[iPxPos] = fDepth; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_FARTHEST_DEPTH)
[format("r16f")] RWTexture2D<float> gFarthestDepthOut;
void StoreFarthestDepth(FfxUInt32x2 iPxPos, FfxFloat32 fDepth) { if (fsr_inside(iPxPos, MaxRenderSize())) gFarthestDepthOut[iPxPos] = fDepth; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_CURRENT_LUMA)
[format("r16f")] RWTexture2D<float> gCurrentLumaOut;
void StoreCurrentLuma(FfxUInt32x2 iPxPos, FfxFloat32 fLuma) { if (fsr_inside(iPxPos, MaxRenderSize())) gCurrentLumaOut[iPxPos] = fLuma; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_FARTHEST_DEPTH_MIP1)
[format("r16f")] RWTexture2D<float> gFarthestMip1Out;
void StoreFarthestDepthMip1(FfxUInt32x2 iPxPos, FfxFloat32 fDepth) { if (fsr_inside(iPxPos, fsr_half_size())) gFarthestMip1Out[iPxPos] = fDepth; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_SHADING_CHANGE)
[format("r8")] RWTexture2D<float> gShadingChangeOut;
void StoreShadingChange(FfxUInt32x2 iPxPos, FfxFloat32 fShadingChange) { if (fsr_inside(iPxPos, fsr_half_size())) gShadingChangeOut[iPxPos] = fShadingChange; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_DILATED_REACTIVE_MASKS)
[format("rgba8")] RWTexture2D<float4> gReactiveMasksOut;
void StoreDilatedReactiveMasks(FfxUInt32x2 iPxPos, FfxFloat32x4 fDilatedReactiveMasks) { if (fsr_inside(iPxPos, MaxRenderSize())) gReactiveMasksOut[iPxPos] = fDilatedReactiveMasks; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_NEW_LOCKS)
[format("r8")] RWTexture2D<float> gNewLocks;
FfxFloat32 LoadRwNewLocks(FfxUInt32x2 iPxPos) {
    float v = 0.0f;
    if (fsr_inside(iPxPos, MaxUpscaleSize())) v = gNewLocks[iPxPos];
    return v;
}
void StoreNewLocks(FfxUInt32x2 iPxPos, FfxFloat32 newLock) { if (fsr_inside(iPxPos, MaxUpscaleSize())) gNewLocks[iPxPos] = newLock; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_ACCUMULATION)
[format("r8")] RWTexture2D<float> gAccumulationOut;
void StoreAccumulation(FfxUInt32x2 iPxPos, FfxFloat32 fAccumulation) { if (fsr_inside(iPxPos, MaxRenderSize())) gAccumulationOut[iPxPos] = fAccumulation; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_LUMA_HISTORY)
[format("rgba16f")] RWTexture2D<float4> gLumaHistoryOut;
void StoreLumaHistory(FfxUInt32x2 iPxPos, FfxFloat32x4 fLumaHistory) { if (fsr_inside(iPxPos, MaxRenderSize())) gLumaHistoryOut[iPxPos] = fLumaHistory; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_LUMA_INSTABILITY)
[format("r16f")] RWTexture2D<float> gLumaInstabilityOut;
void StoreLumaInstability(FfxUInt32x2 iPxPos, FfxFloat32 fLumaInstability) { if (fsr_inside(iPxPos, MaxRenderSize())) gLumaInstabilityOut[iPxPos] = fLumaInstability; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_INTERNAL_UPSCALED)
[format("rgba16f")] RWTexture2D<float4> gHistoryOut;
void StoreReprojectedHistory(FfxUInt32x2 iPxHistory, FfxFloat32x4 fHistory) { if (fsr_inside(iPxHistory, MaxUpscaleSize())) gHistoryOut[iPxHistory] = fHistory; }
void StoreInternalColorAndWeight(FfxUInt32x2 iPxPos, FfxFloat32x4 fColorAndWeight) { if (fsr_inside(iPxPos, MaxUpscaleSize())) gHistoryOut[iPxPos] = fColorAndWeight; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_UPSCALED_OUTPUT)
[format("rgba16f")] RWTexture2D<float4> gUpscaledOut;
void StoreUpscaledOutput(FfxUInt32x2 iPxPos, FfxFloat32x3 fColor) { if (fsr_inside(iPxPos, MaxUpscaleSize())) gUpscaledOut[iPxPos] = FfxFloat32x4(fColor, 1.0f); }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_FRAME_INFO)
RWStructuredBuffer<float4> gFrameInfo;
FfxFloat32x4 LoadFrameInfo() { return gFrameInfo[0]; }
void StoreFrameInfo(FfxFloat32x4 fInfo) { gFrameInfo[0] = fInfo; }
#endif

#if defined(FSR3UPSCALER_BIND_SRV_FRAME_INFO)
StructuredBuffer<float4> gFrameInfoIn;
FfxFloat32x4 FrameInfo() { return gFrameInfoIn[0]; }
#endif

#if defined(FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_5)
// The tail reads level 5 from a buffer with zeros outside the image.
RWStructuredBuffer<float2> gLumaMip5;
uint fsr_mip5_word(FfxInt32x2 p) { return min(uint(p.y) * gPush.mip5_width + uint(p.x), gPush.mip5_width * gPush.mip5_height - 1u); }
FfxFloat32x2 RWLoadPyramid(FfxInt32x2 iPxPos, FfxUInt32 index) {
    float2 v = float2(0.0f, 0.0f);
    if (index == 5u && all(FfxUInt32x2(iPxPos) < FfxUInt32x2(gPush.mip5_width, gPush.mip5_height))) v = gLumaMip5[fsr_mip5_word(iPxPos)];
    return v;
}
void StorePyramid(FfxInt32x2 iPxPos, FfxFloat32x2 outValue, FfxUInt32 index) {
    if (index == 5u && all(FfxUInt32x2(iPxPos) < FfxUInt32x2(gPush.mip5_width, gPush.mip5_height))) gLumaMip5[fsr_mip5_word(iPxPos)] = outValue;
}
#endif

#if defined(FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_0)
// Shading change reads just the first three levels.
[format("rg16f")] RWTexture2D<float2> gSpdMip0;
[format("rg16f")] RWTexture2D<float2> gSpdMip1;
[format("rg16f")] RWTexture2D<float2> gSpdMip2;
FfxFloat32x2 RWLoadPyramid(FfxInt32x2 iPxPos, FfxUInt32 index) { return FfxFloat32x2(0.0f, 0.0f); }
void StorePyramid(FfxInt32x2 iPxPos, FfxFloat32x2 outValue, FfxUInt32 index) {
    const FfxUInt32x2 p = FfxUInt32x2(iPxPos);
    if (index >= MipCount()) return;
    if (index == 0u && fsr_inside(p, fsr_half_size())) gSpdMip0[p] = outValue;
    if (index == 1u && fsr_inside(p, max(FfxInt32x2(1, 1), fsr_half_size() >> 1))) gSpdMip1[p] = outValue;
    if (index == 2u && fsr_inside(p, max(FfxInt32x2(1, 1), fsr_half_size() >> 2))) gSpdMip2[p] = outValue;
}
#endif

// A second dispatch computes the levels after level 5.
void SPD_IncreaseAtomicCounter(inout FfxUInt32 spdCounter) { spdCounter = 0xFFFFFFFFu; }
void SPD_ResetAtomicCounter() {}
