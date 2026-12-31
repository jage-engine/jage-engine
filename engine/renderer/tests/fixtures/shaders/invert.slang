// Test feature: param 0 x = 1 inverts the camera colour; with param 0 y set, fills the screen with param 1.
import feature;

[shader("fragment")]
float4 fsInvert(FullscreenOut i) : SV_Target0 {
    if (feature_param(0).y > 0.5) return float4(feature_param(1).rgb, 1.0);
    float3 c = feature_color(i.uv).rgb;
    return float4(feature_param(0).x > 0.5 ? max(1.0 - c, 0.0) : c, 1.0);
}
