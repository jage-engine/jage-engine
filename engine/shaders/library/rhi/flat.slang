// Position offsets, constant colours and a linear alpha ramp. source: own, manual 07 "Shader arithmetic"
// Reference case: flat color through the push block, positions from a vertex buffer.
import bindless;

struct Push { float4 color; float4 offset; };
ConstantBuffer<Push> gPush;

struct VSOut { float4 position : SV_Position; };

[shader("vertex")]
VSOut vsMain(float3 position : POSITION) {
    VSOut o;
    o.position = float4(position, 1.0) + gPush.offset;
    return o;
}

[shader("fragment")]
float4 fsMain(VSOut i) : SV_Target { return gPush.color; }

// flat_vertex: each vertex's index as a flat value, written as red / 255
struct VertexIdOut { float4 position : SV_Position; nointerpolation uint vertex : TEXCOORD0; };

[shader("vertex")]
VertexIdOut vsVertexId(float3 position : POSITION, uint id : SV_VertexID) {
    VertexIdOut o;
    o.position = float4(position, 1.0);
    o.vertex = id;
    return o;
}

// alpha_coverage_image: white whose alpha rises from 0 to 1 over 16 pixels from x 24; the cutout discards alpha 0
[shader("fragment")]
float4 fsAlphaRamp(VSOut i) : SV_Target {
    float a = saturate((i.position.x - 24.0) / 16.0);
    if (a <= 0.0) discard;
    return float4(1.0, 1.0, 1.0, a);
}

[shader("fragment")]
float4 fsVertexId(VertexIdOut i) : SV_Target { return float4(float(i.vertex) / 255.0, 0.0, 0.0, 1.0); }
