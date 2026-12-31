// source: own, manual 15 "Renderer features"
// What a full-screen renderer feature shader imports.
module feature;
__exported import bindless;
__exported import post_common;

public struct FeaturePush { public uint color; public uint depth; public uint velocity; public uint sampler; public float4 size; };  // size: width, height, 1 / width, 1 / height
public ConstantBuffer<FeaturePush> gPush;
public struct FeatureParams { public float4 p[8]; };
public ConstantBuffer<FeatureParams> gFeatureParams;

public float4 feature_color(float2 uv) { return sample_level(gPush.color, gPush.sampler, uv, 0.0); }
public float feature_linear_depth(float2 uv) { return sample_level(gPush.depth, gPush.sampler, uv, 0.0).r; }
public float2 feature_velocity(float2 uv) { return sample_level(gPush.velocity, gPush.sampler, uv, 0.0).rg; }
public float4 feature_param(uint i) { return gFeatureParams.p[i]; }

