// Shader graph runtime, texture arrays (manual 21).
module shadergraph_array;
__exported import shadergraph;
__exported import bindless_array;
#include "bindless_ops.slang"

// the layer index rides in the third coordinate
// source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_array(uint texture, uint s, float2 uv, float index) {
    return bindless_array_sample_bias(sg_paired(texture, s), s, float3(uv, index), sg_lod_bias());
}
// the reads of a node that leaves the camera's bias out
public float4 sg_sample_texture2d_array_plain(uint texture, uint s, float2 uv, float index) { return sample_bindless_array(sg_paired(texture, s), s, uv, index); }  // source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_array_plain_bias(uint texture, uint s, float2 uv, float index, float bias) { return bindless_array_sample_bias(sg_paired(texture, s), s, float3(uv, index), bias); }  // source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_array_plain_grad(uint texture, uint s, float2 uv, float index, float2 dpdx, float2 dpdy) { return sample_bindless_array_grad(sg_paired(texture, s), s, uv, index, dpdx, dpdy); }  // source: own, manual 15 "Mip bias"
// source: own, manual 21 "Textures"
public float4 sg_sample_texture2d_array_lod(uint texture, uint s, float2 uv, float index, float lod) {
    return sample_bindless_array_level(sg_paired(texture, s), s, uv, index, lod);
}
// source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_array_bias(uint texture, uint s, float2 uv, float index, float bias) {
    return bindless_array_sample_bias(sg_paired(texture, s), s, float3(uv, index), bias + sg_lod_bias());
}
// source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_array_grad(uint texture, uint s, float2 uv, float index, float2 dpdx, float2 dpdy) {
    return sample_bindless_array_grad(sg_paired(texture, s), s, uv, index, sg_gradient(dpdx), sg_gradient(dpdy));
}

public struct SGTexture2DArray {
    public uint handle;
    public uint sampler;
    public float4 hdr_decode;
    public float4 texel_size;
    // uv.xy the coordinates, uv.z the layer
    // source: own, manual 21 "Textures"
    public float4 sample(SGSamplerState s, float3 uv) {
        return bindless_array_sample_bias(sg_paired(handle, s.sampler), s.sampler, uv, sg_lod_bias());
    }
    // source: own, manual 21 "Textures"
    public float4 sample_level(SGSamplerState s, float3 uv, float lod) {
        return sample_bindless_array_level(sg_paired(handle, s.sampler), s.sampler, uv.xy, uv.z, lod);
    }
    // source: own, manual 21 "Textures"
    public float4 sample_bias(SGSamplerState s, float3 uv, float bias) {
        return bindless_array_sample_bias(sg_paired(handle, s.sampler), s.sampler, uv, bias + sg_lod_bias());
    }
    // source: own, manual 21 "Textures"
    public float4 sample_grad(SGSamplerState s, float3 uv, float2 dpdx, float2 dpdy) {
        return sample_bindless_array_grad(sg_paired(handle, s.sampler), s.sampler, uv.xy, uv.z, sg_gradient(dpdx), sg_gradient(dpdy));
    }
};
// source: own, manual 21 "Textures"
public SGTexture2DArray sg_texture2d_array(uint handle, uint sampler, float4 texel_size = float4(1, 1, 1, 1)) {
    SGTexture2DArray t = { handle, sampler, float4(0, 0, 0, 0), texel_size };
    return t;
}
