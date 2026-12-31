// source: own, manual 15 "Upscalers"
// Build three levels for shading change.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_CURRENT_LUMA
#define FSR3UPSCALER_BIND_SRV_PREVIOUS_LUMA
#define FSR3UPSCALER_BIND_SRV_DILATED_MOTION_VECTORS
#define FSR3UPSCALER_BIND_SRV_INPUT_EXPOSURE
#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_0
#define FSR3_SHADING_CHANGE_MIPS 3u
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3_shading_change_pyramid_body.slang"

[shader("compute")]
[numthreads(256, 1, 1)]
void csShadingChangePyramid(uint3 group : SV_GroupID, uint index : SV_GroupIndex) { ComputeShadingChangePyramid(group, index); }
