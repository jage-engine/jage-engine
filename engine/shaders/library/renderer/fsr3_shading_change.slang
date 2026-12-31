// source: own, manual 15 "Upscalers"
// Measure shading change at half resolution.
import bindless;
#include "bindless_ops.slang"
#define FSR3UPSCALER_BIND_SRV_SPD_MIPS
#define FSR3UPSCALER_BIND_UAV_SHADING_CHANGE
#include "fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_shading_change.h"

[shader("compute")]
[numthreads(8, 8, 1)]
void csShadingChange(int2 id : SV_DispatchThreadID) { ShadingChange(id); }
