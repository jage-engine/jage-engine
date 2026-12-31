// source: own, manual 15 "Debug views"
// The Scene view's wireframes over a material's own vertex stage, for a device whose fragments know their barycentric coordinates.
#include "view_mode_lines.slang"

[shader("fragment")]
float4 fsWireframeEdges(float4 position : SV_Position, float3 bary : SV_Barycentrics) : SV_Target {
    return float4(0.78, 0.84, 0.92, triangle_lines(bary, kWireLeast));
}

[shader("fragment")]
float4 fsWireframeOverlayEdges(float4 position : SV_Position, float3 bary : SV_Barycentrics) : SV_Target {
    return float4(0.02, 0.025, 0.035, 0.72 * triangle_lines(bary, kOverlayLeast));
}
