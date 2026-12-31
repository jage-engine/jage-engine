// source: own, manual 15 "Upscalers"
// Build the FSR luma pyramid.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_CURRENT_LUMA
#define FSR3UPSCALER_BIND_SRV_FARTHEST_DEPTH
#define FSR3UPSCALER_BIND_UAV_FRAME_INFO
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_5
#define FSR3UPSCALER_BIND_UAV_FARTHEST_DEPTH_MIP1
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_luma_pyramid.h"

[shader("compute")]
[numthreads(256, 1, 1)]
void csLumaPyramid(uint3 group : SV_GroupID, uint index : SV_GroupIndex) { ComputeAutoExposure(group, index); }

// The levels after 5 in one group, as SPD's last group makes them from level 5.
[shader("compute")]
[numthreads(256, 1, 1)]
void csLumaPyramidTail(uint index : SV_GroupIndex) {
    const FfxUInt32x2 sub = ffxRemapForWaveReduction(index % 64u);
    const FfxUInt32 x = sub.x + 8u * ((index >> 6u) % 2u), y = sub.y + 8u * (index >> 7u);
    SpdDownsampleMips_6_7(x, y, MipCount(), 0u);
    SpdDownsampleNextFour(x, y, FfxUInt32x2(0u, 0u), index, 8u, MipCount(), 0u);
}
