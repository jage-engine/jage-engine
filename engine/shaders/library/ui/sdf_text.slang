// A letter's distance field made into an edge, for the canvas and for text in the world. The including file imports `derivatives`.

struct SdfCover {
    float face;   // the share of the pixel inside the letter
    float shape;  // the same for the outline's or the shadow's shape, the letter included
};

// params: text units per unit distance, bold offset, pass (0 face, 1 shadow, 2 outlined face), outline width; units: distance units per uv
// source: own, manual 13 "Canvas shaders"
SdfCover sdf_text_coverage(float field, float2 uv, float2 units, float4 params) {
    float dist = (field - 0.5) * 2.0 * params.x;  // signed distance in text units, positive inside
    // the ramp spans 1.5 target pixels at every scale, also on a stroke's centre line
    float2 du = fine_ddx(uv) * units, dv = fine_ddy(uv) * units;
    float width = max(sqrt((dot(du, du) + dot(dv, dv)) * 0.5) * params.x, 1e-5) * 0.75;
    float edge = dist + params.y;
    SdfCover cover;
    cover.face = smoothstep(-width, width, edge);
    cover.shape = cover.face;
    if (params.z > 0.5) {
        // Leave room for the ramp before the field saturates in the atlas padding.
        float rim = min(params.w, max(0.0, params.x - params.y - width));
        cover.shape = smoothstep(-width, width, edge + rim);
    }
    return cover;
}

// Premultiplied: the letter in its straight colour and the band around it in the premultiplied rim colour.
// source: own, manual 13 "Canvas shaders"
float4 sdf_text_ink(float4 color, float4 rim, SdfCover cover) {
    return float4(color.rgb, 1.0) * (color.a * cover.face) + rim * (cover.shape - cover.face);
}
