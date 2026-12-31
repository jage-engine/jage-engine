// source: own, manual 15 "Debug views"
// The Scene view's wireframe and overdraw over a material's own vertex stage: fragments that read nothing, and import nothing whose resources would count.

// Hardware wireframe over a dark slate clear.
[shader("fragment")]
float4 fsWireframe(float4 position : SV_Position) : SV_Target {
    return float4(0.78, 0.84, 0.92, 1.0);
}

// Hardware wireframe overlaid on a shaded frame.
[shader("fragment")]
float4 fsWireframeOverlay(float4 position : SV_Position) : SV_Target {
    return float4(0.02, 0.025, 0.035, 0.72);
}

// Additive overdraw accumulation: each rasterised fragment adds one step of warm heat.
[shader("fragment")]
float4 fsOverdraw(float4 position : SV_Position) : SV_Target {
    return float4(0.08, 0.025, 0.008, 1.0);
}
