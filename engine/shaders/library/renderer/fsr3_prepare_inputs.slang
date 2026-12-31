// source: own, manual 15 "Upscalers"
// Dilate motion and depth and reconstruct previous depth.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_INPUT_MOTION_VECTORS
#define FSR3UPSCALER_BIND_SRV_INPUT_DEPTH
#define FSR3UPSCALER_BIND_SRV_INPUT_COLOR
#define FSR3UPSCALER_BIND_UAV_DILATED_MOTION_VECTORS
#define FSR3UPSCALER_BIND_UAV_DILATED_DEPTH
#define FSR3UPSCALER_BIND_UAV_RECONSTRUCTED_PREV_NEAREST_DEPTH
#define FSR3UPSCALER_BIND_UAV_FARTHEST_DEPTH
#define FSR3UPSCALER_BIND_UAV_CURRENT_LUMA
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_prepare_inputs.h"

[shader("compute")]
[numthreads(8, 8, 1)]
void csPrepareInputs(int2 id : SV_DispatchThreadID) { PrepareInputs(id); }
