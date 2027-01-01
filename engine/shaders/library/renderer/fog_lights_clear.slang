// A clear colour behind the lamps' light in the fog (manual 15): a triangle at the far plane for a camera without a sky.
import bindless;
import common;

#include "camera_depth.slang"
struct ClearPush { float4 colour; };  // the forward pass' clear value
ConstantBuffer<ClearPush> gPush;

struct ClearOut {
    float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;
    float depth : SV_Target2;
#endif
};
// Clip triangle from vertex index (source: own, manual 15 "Lights in the fog")
[shader("vertex")]
float4 vsClear(uint id : SV_VertexID) : SV_Position {
    return float4(float2((id << 1) & 2, id & 2) * 2.0 - 1.0, camera_sky(kCameraReversed), 1.0);
}
// source: own, manual 15 "Lights in the fog"
[shader("fragment")]
ClearOut fsClear(float4 position : SV_Position) {
    ClearOut o;
    o.color = float4(gPush.colour.rgb + ldr_display_transform(camera_fog_lights_behind(position.xy)), gPush.colour.a);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = float4(0.0, 0.0, 0.0, 0.0);
    o.depth = gCamera.viewport.w;
#endif
    return o;
}
