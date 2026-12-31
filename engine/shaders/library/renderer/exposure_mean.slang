// Mean auto exposure without compute (manual 15, "Auto exposure"): log-luminance fragment reduction to 1x1.
import bindless;
import post_common;
#include "bindless_ops.slang"

struct MeanExposurePush {
    uint source;
    uint depth;
    uint src_w;
    uint src_h;
    uint dst_w;
    uint dst_h;
    uint sky_weight;
    uint use_depth;
    float ev_offset;
    float far_depth;
    uint stride;
    uint pad1;
};
ConstantBuffer<MeanExposurePush> gPush;

static const float kMinEv = -10.0;
static const float kMaxEv = 22.0;

// source: own, manual 15 "Auto exposure"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: bolduc2023, own, manual 15 "Auto exposure"
[shader("fragment")]
float4 fsLogLuminance(FullscreenOut i) : SV_Target0 {
    uint2 dst = uint2(i.position.xy);
    uint st = max(gPush.stride, 1u);
    uint sw = (gPush.src_w + st - 1u) / st;
    uint sh = (gPush.src_h + st - 1u) / st;
    uint x0 = dst.x * 4u;
    uint x1 = min(x0 + 4u, sw);
    uint y0 = dst.y * 4u;
    uint y1 = min(y0 + 4u, sh);
    float sum_ev = 0.0;
    float sum_w = 0.0;
    float sky_w = float(gPush.sky_weight) / 16.0;
    for (uint y = y0; y < y1; ++y) {
        int py = int(min(y * st, gPush.src_h - 1u));
        for (uint x = x0; x < x1; ++x) {
            int px = int(min(x * st, gPush.src_w - 1u));
            float3 c = bindless_load(gPush.source, int3(px, py, 0)).rgb;
            float lum = dot(max(c, 0.0), float3(0.2126729, 0.7151522, 0.0721750));
            float w = 1.0;
            if (gPush.use_depth != 0u && bindless_load(gPush.depth, int3(px, py, 0)).r >= gPush.far_depth) w = sky_w;
            float ev = clamp(lum > 0.0 ? log2(lum) + gPush.ev_offset : kMinEv, kMinEv, kMaxEv);
            sum_ev += ev * w;
            sum_w += w;
        }
    }
    float mean_ev = sum_w > 0.0 ? sum_ev / sum_w : kMinEv;
    float mean_w = sum_w / 16.0;
    return float4(mean_ev, mean_w, 0.0, 1.0);
}

// source: own, manual 15 "Auto exposure"
[shader("fragment")]
float4 fsDownsampleMean(FullscreenOut i) : SV_Target0 {
    uint2 dst = uint2(i.position.xy);
    uint x0 = dst.x * 4u;
    uint x1 = min(x0 + 4u, gPush.src_w);
    uint y0 = dst.y * 4u;
    uint y1 = min(y0 + 4u, gPush.src_h);
    float sum_ev = 0.0;
    float sum_w = 0.0;
    for (uint y = y0; y < y1; ++y) {
        for (uint x = x0; x < x1; ++x) {
            float2 v = bindless_load(gPush.source, int3(int(x), int(y), 0)).rg;
            sum_ev += v.x * v.y;
            sum_w += v.y;
        }
    }
    float mean_ev = sum_w > 0.0 ? sum_ev / sum_w : kMinEv;
    float mean_w = sum_w / 16.0;
    return float4(mean_ev, mean_w, 0.0, 1.0);
}
