// source: own, manual 07 "Binding checks"
// Reference case: a quad sampling a bindless texture through a material in a parameter buffer.
import bindless;
import records;

struct Material { uint texture; uint sampler; float2 pad; float4 tint; };
#if JAGE_RECORD_TEXTURES
[vk::binding(1, 2)] StructuredBuffer<Material> gMaterials;
#define material_at(i) record_at<Material, 2>(1u, i)
#else
StructuredBuffer<Material> gMaterials;
#define material_at(i) gMaterials[i]
#endif
struct Push { uint material; uint pad0; uint pad1; uint pad2; };  // scalars only: Metal aligns uint3 to 16 bytes
ConstantBuffer<Push> gPush;

struct VSOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };

[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float2 uv : TEXCOORD0) {
    VSOut o;
    o.position = float4(position, 1.0);
    o.uv = uv;
    return o;
}

[shader("fragment")]
float4 fsMain(VSOut i) : SV_Target {
    Material m = material_at(gPush.material);
    return sample_bindless(m.texture, m.sampler, i.uv) * m.tint;
}
