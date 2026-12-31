// Test feature: param 1 as the colour, covering the left half of the frame with param 0 x as its alpha and nothing of the right half; the lowest fifth is discarded.
import feature;

// The frame's linear depth over 16 as grey.
[shader("fragment")]
float4 fsDepth(FullscreenOut i) : SV_Target0 { float d = feature_linear_depth(i.uv) / 16.0; return float4(d, d, d, 1.0); }

[shader("fragment")]
float4 fsBand(FullscreenOut i) : SV_Target0 {
    if (i.uv.y > 0.8) discard;
    return float4(feature_param(1).rgb, i.uv.x < 0.5 ? feature_param(0).x : 0.0);
}
