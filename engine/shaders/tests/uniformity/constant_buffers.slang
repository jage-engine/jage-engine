// A profile's constant-buffer limit per stage: nine user buffers, MORE adds a tenth.
import bindless;

struct Push { uint index; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<Push> gPush;
struct Block { float4 value; };
ConstantBuffer<Block> gC0;
ConstantBuffer<Block> gC1;
ConstantBuffer<Block> gC2;
ConstantBuffer<Block> gC3;
ConstantBuffer<Block> gC4;
ConstantBuffer<Block> gC5;
ConstantBuffer<Block> gC6;
ConstantBuffer<Block> gC7;
ConstantBuffer<Block> gC8;
#if MORE
ConstantBuffer<Block> gC9;
#endif

[shader("fragment")]
float4 fsMain(float4 position : SV_Position) : SV_Target {
    float4 v = gC0.value + gC1.value + gC2.value + gC3.value + gC4.value + gC5.value + gC6.value + gC7.value + gC8.value;
#if MORE
    v += gC9.value;
#endif
    return v + bindless_texture(gPush.index).Load(int3(0, 0, 0));
}
