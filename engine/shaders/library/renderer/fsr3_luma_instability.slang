// source: own, manual 15 "Upscalers"
// Estimate luma instability from history.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_INPUT_EXPOSURE
#define FSR3UPSCALER_BIND_SRV_DILATED_REACTIVE_MASKS
#define FSR3UPSCALER_BIND_SRV_DILATED_MOTION_VECTORS
#define FSR3UPSCALER_BIND_SRV_FRAME_INFO
#define FSR3UPSCALER_BIND_SRV_LUMA_HISTORY
#define FSR3UPSCALER_BIND_SRV_FARTHEST_DEPTH_MIP1
#define FSR3UPSCALER_BIND_SRV_CURRENT_LUMA
#define FSR3UPSCALER_BIND_UAV_LUMA_HISTORY
#define FSR3UPSCALER_BIND_UAV_LUMA_INSTABILITY
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_luma_instability.h"

[shader("compute")]
[numthreads(8, 8, 1)]
void csLumaInstability(int2 id : SV_DispatchThreadID) { LumaInstability(id); }
