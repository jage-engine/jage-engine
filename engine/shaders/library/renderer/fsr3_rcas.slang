// source: own, manual 15 "Upscalers"
// Sharpen the reconstructed image with RCAS.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_INPUT_EXPOSURE
#define FSR3UPSCALER_BIND_SRV_RCAS_INPUT
#define FSR3UPSCALER_BIND_UAV_UPSCALED_OUTPUT
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_rcas.h"

[shader("compute")]
[numthreads(64, 1, 1)]
void csRcas(uint3 local : SV_GroupThreadID, uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID) { RCAS(local, group, id); }
