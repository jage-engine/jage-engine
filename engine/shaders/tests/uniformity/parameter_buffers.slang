// Twelve parameter-block buffers are the engine maximum; MORE adds a thirteenth.
import bindless;

struct Push { uint index; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<Push> gPush;
StructuredBuffer<float> gB0;
StructuredBuffer<float> gB1;
StructuredBuffer<float> gB2;
StructuredBuffer<float> gB3;
StructuredBuffer<float> gB4;
StructuredBuffer<float> gB5;
StructuredBuffer<float> gB6;
StructuredBuffer<float> gB7;
StructuredBuffer<float> gB8;
StructuredBuffer<float> gB9;
StructuredBuffer<float> gB10;
struct Block { float4 value; };
ConstantBuffer<Block> gBlock;
#if MORE
StructuredBuffer<float> gB11;
#endif

[shader("fragment")]
float4 fsMain(float4 position : SV_Position) : SV_Target {
    const uint i = gPush.index;
    float v = gB0[i] + gB1[i] + gB2[i] + gB3[i] + gB4[i] + gB5[i] + gB6[i] + gB7[i] + gB8[i] + gB9[i] + gB10[i];
#if MORE
    v += gB11[i];
#endif
    return gBlock.value * v + bindless_texture(gPush.index).Load(int3(0, 0, 0));
}
