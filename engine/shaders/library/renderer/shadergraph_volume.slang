// source: own, manual 21 "Textures"
// Shader graph runtime, 3D textures (manual 21).
module shadergraph_volume;
__exported import shadergraph;
__exported import bindless_volume;

public float4 sg_sample_texture3d(uint texture, uint s, float3 uvw) {
    return sample_bindless_3d(sg_paired(texture, s), s, uvw);
}
public float4 sg_sample_texture3d_lod(uint texture, uint s, float3 uvw, float lod) {
    return sample_bindless_3d_level(sg_paired(texture, s), s, uvw, lod);
}

public struct SGTexture3D {
    public uint handle;
    public uint sampler;
    public float4 hdr_decode;
    public float4 sample(SGSamplerState s, float3 uvw) {
        return sample_bindless_3d(sg_paired(handle, s.sampler), s.sampler, uvw);
    }
    public float4 sample_level(SGSamplerState s, float3 uvw, float lod) {
        return sample_bindless_3d_level(sg_paired(handle, s.sampler), s.sampler, uvw, lod);
    }
};
public SGTexture3D sg_texture3d(uint handle, uint sampler) {
    SGTexture3D t = { handle, sampler, float4(0, 0, 0, 0) };
    return t;
}
