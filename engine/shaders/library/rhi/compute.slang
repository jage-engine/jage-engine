// Double each value and add one buffer word to the first. source: own, manual 07 "Shader arithmetic"
// Reference case: a compute pass doubles a buffer in place and writes a bindless buffer's word.
import bindless;

RWStructuredBuffer<float> gData;
#if JAGE_BINDLESS_SLOTS
StructuredBuffer<uint> gSource;  // texture slots have no buffer table: the source is a parameter buffer
#define source_word(i) gSource[0]
#else
#define source_word(i) bindless_buffer(i).Load(0)
#endif
struct Push { uint count; uint source; uint pad0; uint pad1; };
ConstantBuffer<Push> gPush;

[shader("compute")]
[numthreads(64, 1, 1)]
void csMain(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.count) return;
    float v = gData[id.x] * 2.0;
    // kInvalidBindless means no source: the table has no such entry, and D3D12 does not bound the read
    if (id.x == 0 && gPush.source != 0xFFFFFFFFu) v += asfloat(source_word(gPush.source));
    gData[id.x] = v;
}
