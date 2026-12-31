// Transform, sample and write test values. source: own, manual 07 "Target table"

// The smallest shader of the engine library: the test-scene probe compiles it to every target.
struct Camera { float4x4 view; float4x4 projection; };
ConstantBuffer<Camera> gCamera;
Texture2D gBaseMap;
SamplerState gSampler;

struct VSIn { float3 position : POSITION; float3 normal : NORMAL; float2 uv : TEXCOORD0; };
struct VSOut { float4 position : SV_Position; float3 normal : NORMAL; float2 uv : TEXCOORD0; };

[shader("vertex")]
VSOut vsMain(VSIn i) {
    VSOut o;
    o.position = mul(gCamera.projection, mul(gCamera.view, float4(i.position, 1.0)));
    o.normal = i.normal;
    o.uv = i.uv;
    return o;
}

[shader("fragment")]
float4 fsMain(VSOut i) : SV_Target {
    return gBaseMap.Sample(gSampler, i.uv) * float4(i.normal * 0.5 + 0.5, 1.0);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void csMain(uint3 id : SV_DispatchThreadID, RWStructuredBuffer<float> data) {
    data[id.x] = data[id.x] * 2.0;
}
