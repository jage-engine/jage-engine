// The GPU stage's bend of every listed plant, once a frame (manual 48): a word a record behind the list, which every pass reads.
// source: own, manual 48 "In the gust fronts"
#define JAGE_SLOTS_2D 8
#define JAGE_SLOTS_CUBE 0
#define JAGE_SLOTS_ARRAY 6
import vegetation_core;
import vegetation_gusts;
import common;

ByteAddressBuffer gVegPass;
RWByteAddressBuffer gVegClass;

static const uint kLeanWords = 0u;  // the class buffer's words
uint CW(uint i) { return gVegClass.Load(min(i, max(gVegPass.Load(kLeanWords * 4u), 1u) - 1u) * 4u); }
float CF(uint i) { return asfloat(CW(i)); }
struct ClassFrame : IVegFrame {
    uint at;
    uint word(uint i) { return CW(at + i); }
};

[shader("compute")]
[numthreads(64, 1, 1)]
void csVegLean(uint3 id : SV_DispatchThreadID) {
    uint leans = CW(16u), most = CW(17u), at = CW(14u) + id.x * 4u;
    if (leans == 0u || id.x >= most) return;
    uint4 r = uint4(CW(at), CW(at + 1u), CW(at + 2u), CW(at + 3u));
    uint word = 0u;
    if (veg_lives(r)) {
        uint table = CW(0u), row = table + CW(table + 7u) + min(veg_plant(r), max(CW(table + 1u), 1u) - 1u) * kVegPlantWords;
        uint slots = CW(3u) + min(veg_slot(r), kVegSlots - 1u) * 2u;
        ClassFrame frame;
        frame.at = CW(1u);
        float still = float((r.z >> 30u) & 1u), size = float((r.z >> 22u) & 0xFFu) / 255.0, growth = float(r.w & 0xFFu) / 255.0, unit = CF(8u) / 128.0;
        VegSway v;
        v.place = float3(CF(slots) + float(r.x & 0xFFFFu) * unit, 0.0, CF(slots + 1u) + float(r.x >> 16u) * unit);
        v.world = v.place.xz + gCamera.world_origin.xz;
        v.height = lerp(CF(row + 4u), CF(row + 5u), size) * growth * veg_fade(frame, r);
        v.strength = CF(row + 8u) * (1.0 - still);
        v.period = CF(row + 15u);
        v.wavelength = CF(4u);
        v.own = 1.0 - CF(5u);
        v.seed = veg_gust_seed(r);
        if (v.strength > 0.0) word = veg_pack_angles(veg_angles(v));
    }
    gVegClass.Store(min(leans + id.x, max(gVegPass.Load(kLeanWords * 4u), 1u) - 1u) * 4u, word);
}
