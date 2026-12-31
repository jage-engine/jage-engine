// The editor viewport's display pass: the scene in sRGB, the ground grid behind the drawn depth, the selection outline.
import bindless;
import post_common;

struct DisplayPush { uint scene; uint mask; uint depth; uint ground; uint sampler; };
ConstantBuffer<DisplayPush> gPush;

struct DisplayParams {
    float4x4 inverse_view_projection;
    float4 camera;
    float4 forward;
    float4 outline;
    float4 grid;
    float4 size;
    float4 cells;   // x, y: fine and coarse cell in metres; z: plane (0=XZ, 1=XY, 2=YZ); w: ortho_size (0 in perspective)
    float4 ground;  // the frame's linear depth: x, y its scale of the view's pixels, z 1 when the display reads it
    float4 right;   // xyz: camera right axis
    float4 up;      // xyz: camera up axis
    float4 grid_color;
};
ConstantBuffer<DisplayParams> gParams;

// source: own, manual 14 "Viewport"
float grid_lines(float2 p, float cell, float scale) {
    float2 c = p / cell;
    float2 w = max(fwidth(c), 1e-4) * scale;
    float2 d = abs(frac(c - 0.5) - 0.5) / w;
    return 1.0 - saturate(min(d.x, d.y));
}

// source: own, manual 14 "Viewport"
float axis_line(float v, float scale) {
    float w = max(fwidth(v), 1e-4) * scale;
    return 1.0 - saturate(abs(v) / (w * 1.5));
}

// source: w3c2026, own, manual 14 "Viewport"
[shader("fragment")]
float4 fsDisplay(FullscreenOut i) : SV_Target0 {
    int2 px = int2(i.position.xy);
    float3 c = saturate(bindless_texture(gPush.scene).Load(int3(px, 0)).rgb);
    bool ids = gParams.forward.w > 0.5;
    float drawn = ids ? bindless_texture(gPush.depth).Load(int3(px, 0)).r : 0.0;
    // a streamed world's terrain is in the frame's linear depth alone
    if (gParams.ground.z > 0.5) {
        float ground = bindless_texture(gPush.ground).Load(int3(int2(float2(px) * gParams.ground.xy), 0)).r;
        drawn = drawn > 0.0 ? min(drawn, ground) : ground;
    }
    if (gParams.grid.z > 0.5) {
        float2 ndc = float2(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0);
        bool ortho = gParams.cells.w > 0.0;
        float3 origin = gParams.camera.xyz;
        float3 dir;
        if (ortho) {
            float aspect = gParams.size.x * gParams.size.w;
            origin += gParams.right.xyz * (ndc.x * gParams.cells.w * aspect) + gParams.up.xyz * (ndc.y * gParams.cells.w);
            dir = gParams.forward.xyz;
        } else {
            float4 p = mul(gParams.inverse_view_projection, float4(ndc, 0.5, 1.0));
            dir = normalize(p.xyz / p.w);
        }
        int plane = int(gParams.cells.z + 0.5);
        float orig_n = plane == 1 ? origin.z : (plane == 2 ? origin.x : origin.y);
        float dir_n = plane == 1 ? dir.z : (plane == 2 ? dir.x : dir.y);
        float safe_dn = abs(dir_n) > 1e-5 ? dir_n : (dir_n < 0.0 ? -1e-5 : 1e-5);
        float t = -orig_n / safe_dn;
        float3 hit = origin + dir * t;
        float2 guv = plane == 1 ? hit.xy : (plane == 2 ? hit.zy : hit.xz);
        // every lane of a quad reaches fwidth: a lane that branched away leaves its neighbours' derivatives undefined
        float minor = grid_lines(guv, gParams.cells.x, gParams.grid.w) * gParams.grid.x;
        float major = grid_lines(guv, gParams.cells.y, gParams.grid.w) * gParams.grid.y;
        float line_u = axis_line(guv.y, gParams.grid.w);
        float line_v = axis_line(guv.x, gParams.grid.w);
        float depth = t * dot(dir, gParams.forward.xyz);
        // a surface on the grid's plane hides it: equal depths would leave single pixels of grid through it
        bool hidden = drawn > 0.0 && drawn < depth * 1.001 + 0.001;
        bool shown = abs(dir_n) > 1e-5 && t > 0.0 && !hidden;
        float fade = shown ? (ortho ? 1.0 : saturate(1.0 - t / gParams.camera.w)) : 0.0;
        float a = max(minor, major) * fade;
        float3 ink = gParams.grid_color.rgb;
        float3 col_u = plane == 2 ? float3(0.25, 0.45, 0.9) : float3(0.86, 0.25, 0.22);
        float3 col_v = plane == 0 ? float3(0.25, 0.45, 0.9) : float3(0.26, 0.78, 0.34);
        c = lerp(c, ink, a);
        c = lerp(c, col_u, line_u * fade * 0.85);
        c = lerp(c, col_v, line_v * fade * 0.85);
    }
    float3 o = linear_to_srgb(c);
    if (ids) {
        float inside = bindless_texture(gPush.mask).Load(int3(px, 0)).r;
        int r = min(int(gParams.outline.w), 32);
        float edge = 0.0;
        for (int y = -r; y <= r; ++y)
            for (int x = -r; x <= r; ++x) {
                int2 q = clamp(px + int2(x, y), int2(0, 0), int2(gParams.size.xy) - 1);
                float m = bindless_texture(gPush.mask).Load(int3(q, 0)).r;
                edge = max(edge, abs(m - inside));
            }
        o = lerp(o, gParams.outline.rgb, edge);
    }
    return float4(o, 1.0);
}
