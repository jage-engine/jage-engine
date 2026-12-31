// source: own, manual 15 "Upscalers"
// Prepare the FSR reactivity masks.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_RECONSTRUCTED_PREV_NEAREST_DEPTH
#define FSR3UPSCALER_BIND_SRV_DILATED_MOTION_VECTORS
#define FSR3UPSCALER_BIND_SRV_DILATED_DEPTH
#define FSR3UPSCALER_BIND_SRV_REACTIVE_MASK
#define FSR3UPSCALER_BIND_SRV_TRANSPARENCY_AND_COMPOSITION_MASK
#define FSR3UPSCALER_BIND_SRV_ACCUMULATION
#define FSR3UPSCALER_BIND_SRV_SHADING_CHANGE
#define FSR3UPSCALER_BIND_SRV_CURRENT_LUMA
#define FSR3UPSCALER_BIND_SRV_INPUT_EXPOSURE
#define FSR3UPSCALER_BIND_UAV_DILATED_REACTIVE_MASKS
#define FSR3UPSCALER_BIND_UAV_NEW_LOCKS
#define FSR3UPSCALER_BIND_UAV_ACCUMULATION
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_prepare_reactivity.h"

[shader("compute")]
[numthreads(8, 8, 1)]
void csPrepareReactivity(int2 id : SV_DispatchThreadID) { PrepareReactivity(id); }
