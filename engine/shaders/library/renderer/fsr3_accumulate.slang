// source: own, manual 15 "Upscalers"
// FSR accumulates at display resolution.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_INPUT_EXPOSURE
#define FSR3UPSCALER_BIND_SRV_DILATED_REACTIVE_MASKS
#define FSR3UPSCALER_BIND_SRV_DILATED_MOTION_VECTORS
#define FSR3UPSCALER_BIND_SRV_INTERNAL_UPSCALED
#define FSR3UPSCALER_BIND_SRV_FARTHEST_DEPTH_MIP1
#define FSR3UPSCALER_BIND_SRV_CURRENT_LUMA
#define FSR3UPSCALER_BIND_SRV_LUMA_INSTABILITY
#define FSR3UPSCALER_BIND_SRV_INPUT_COLOR
#define FSR3UPSCALER_BIND_UAV_INTERNAL_UPSCALED
#if !defined(FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING) || FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING == 0
#define FSR3UPSCALER_BIND_UAV_UPSCALED_OUTPUT
#endif
#define FSR3UPSCALER_BIND_UAV_NEW_LOCKS
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_sample.h"
#include "fsr3upscaler/ffx_fsr3upscaler_upsample.h"
#include "fsr3upscaler/ffx_fsr3upscaler_reproject.h"
#include "fsr3upscaler/ffx_fsr3upscaler_accumulate.h"

[shader("compute")]
[numthreads(8, 8, 1)]
void csAccumulate(int2 id : SV_DispatchThreadID) { Accumulate(id); }
