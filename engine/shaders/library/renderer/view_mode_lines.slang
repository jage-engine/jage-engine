// source: flick2026, own, manual 15 "Debug views"
// The lines of the triangle a pixel lies in, at `least` strength where the triangle is lower than about two pixels: dense ones are no patch.
float triangle_lines(float3 bary, float least) {
    float3 per_pixel = max(fwidth(bary), float3(1e-5, 1e-5, 1e-5));  // one over the height above each edge
    float3 d = bary / (per_pixel * 1.15);
    float height = 1.0 / max(per_pixel.x, max(per_pixel.y, per_pixel.z));
    return (1.0 - smoothstep(0.0, 1.0, min(d.x, min(d.y, d.z)))) * lerp(least, 1.0, smoothstep(1.0, 3.0, height));
}

static const float kWireLeast = 0.12;    // what stays of a dense mesh over the wireframe's empty background
static const float kOverlayLeast = 0.0;  // a shaded surface shows without its lines
