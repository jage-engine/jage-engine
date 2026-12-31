// The vegetation stages' integer decisions (manual 48): jage/vegetation/stage.hpp bit for bit, no float.
module vegetation_core;

public static const uint kVegBlockSide = 16u, kVegBlockCells = 256u, kVegMaxPlaces = 16u, kVegCoverPlants = 7u, kVegMaxLevels = 4u;
public static const uint kVegTableHeadWords = 8u, kVegCoverWords = 16u, kVegPlantWords = 16u, kVegKeepSteps = 64u, kVegEyeUnits = 32768u, kVegSlots = 9u;
public static const uint kVegSaltLive = 0x2C1B3C6Du, kVegSaltPose = 0x297A2D39u, kVegSaltSize = 0x1D8E4E27u;
public static const uint kVegNoKey = 0xFFFFFFFFu;

// source: wellons2018
public uint veg_mix32(uint v) {
    v ^= v >> 16u;
    v *= 0x7FEB352Du;
    v ^= v >> 15u;
    v *= 0x846CA68Bu;
    v ^= v >> 16u;
    return v;
}
// source: xxhash-spec, own, manual 48 "Grow and cull"
public uint veg_hash(int x, int z, uint place, uint salt) { return veg_mix32(veg_mix32(veg_mix32(uint(x) ^ salt * 0x9E3779B1u) + uint(z)) + place); }

// Reads of the type table and the ground; every index clamped by the reader (manual 08, robust buffer access off)
public interface IVegTable { public uint word(uint i); }
public interface IVegGround {
    public uint code(int x, int z);
    public uint quad(int x, int z);
}

// source: own, manual 48 "Grow and cull"
public bool veg_lives(uint4 r) { return (r.w & 0xFFu) != 0u; }
// source: own, manual 48 "Grow and cull"
public uint veg_plant(uint4 r) { return r.z & 0x3FFu; }
// source: own, manual 48 "Grow and cull"
public uint veg_slot(uint4 r) { return (r.z >> 10u) & 0xFu; }
// source: own, manual 48 "Grow and cull"
public uint veg_rank(uint4 r) { return (r.z >> 14u) & 0xFFu; }

// source: own, manual 48 "Grow and cull"
int veg_slope(int d, uint shift) { return clamp(d >> int(shift + 1u), -127, 127) + 128; }

// One place of one cell: the candidate of grow_block, all zero when the place holds no plant.
// source: own, manual 48 "Grow and cull"
public uint4 veg_grow_place<T : IVegTable, G : IVegGround>(T table, G ground, uint cellword, uint quads, int chunk_x, int chunk_z, uint slot, uint block, uint cell, uint place) {
    uint covers = table.word(0u), shift = table.word(4u), covers_at = table.word(6u);
    uint per_axis = (quads + kVegBlockSide - 1u) / kVegBlockSide;
    uint qx = (block % per_axis) * kVegBlockSide + cell % kVegBlockSide, qz = (block / per_axis) * kVegBlockSide + cell / kVegBlockSide;
    uint ctype = cellword & 0xFFu, density = (cellword >> 8u) & 0xFFu, growth = (cellword >> 16u) & 0xFFu, bits = cellword >> 24u;
    bool inside = qx < quads && qz < quads;
    uint type = inside && covers != 0u ? min(ctype, covers) : 0u;
    uint cover = covers_at + (type == 0u ? 0u : type - 1u) * kVegCoverWords;
    uint head = table.word(cover);
    uint places = type == 0u ? 0u : head & 0xFFu, count = type == 0u ? 0u : (head >> 8u) & 0xFFu;
    uint total = count == 0u ? 0u : table.word(cover + min(count, kVegCoverPlants)) >> 16u;
    int gx = chunk_x * int(quads) + int(qx), gz = chunk_z * int(quads) + int(qz);
    uint layer = ground.quad(int(qx), int(qz));
    int c00 = int(ground.code(int(qx), int(qz))), c10 = int(ground.code(int(qx) + 1, int(qz)));
    int c01 = int(ground.code(int(qx), int(qz) + 1)), c11 = int(ground.code(int(qx) + 1, int(qz) + 1));
    uint sx = uint(veg_slope((c10 - c00) + (c11 - c01), shift)), sz = uint(veg_slope((c01 - c00) + (c11 - c10), shift));
    // the cover's mask over array layers, words 8 to 15 of its row
    bool grows = type != 0u && density != 0u && growth != 0u && layer != 255u && ((table.word(cover + 8u + (layer >> 5u)) >> (layer & 31u)) & 1u) != 0u;
    uint h1 = veg_hash(gx, gz, place, kVegSaltLive);
    bool lives = grows && place < places && (h1 & 0xFFFFu) < ((density * 257u * total) >> 16u);
    uint pick = ((h1 >> 16u) * total) >> 16u;
    uint plant = 0u;
    for (uint i = 0u; i < kVegCoverPlants; ++i) plant += (i + 1u < count && pick >= (table.word(cover + 1u + i) >> 16u)) ? 1u : 0u;
    uint row = table.word(cover + 1u + min(plant, kVegCoverPlants - 1u)) & 0x3FFu;
    uint h2 = veg_hash(gx, gz, place, kVegSaltPose), h3 = veg_hash(gx, gz, place, kVegSaltSize);
    int fx = int(h2 & 127u), fz = int((h2 >> 7u) & 127u);
    int rise = fx >= fz ? (c10 - c00) * fx + (c11 - c10) * fz : (c11 - c01) * fx + (c01 - c00) * fz;
    uint height = uint(clamp(c00 * 256 + rise * 2, 0, 0xFFFFFF));
    uint4 v;
    v.x = (qx * 128u + uint(fx)) | (qz * 128u + uint(fz)) << 16u;
    v.y = height | ((h2 >> 14u) & 0xFFu) << 24u;
    v.z = row | (slot & 0xFu) << 10u | ((h2 >> 22u) & 0xFFu) << 14u | (h3 & 0xFFu) << 22u | (bits & 1u) << 30u;
    v.w = growth | sx << 8u | sz << 16u | (layer & 0xFFu) << 24u;
    return lives ? v : uint4(0u, 0u, 0u, 0u);
}

// The frame's integers (CullFrame): word 0 eye x, 1 eye z, 2 reach_q, 3 quads, 4 keys, 5 plants, 6 + 2s slot dx and dz; then 31 words a plant: reach2, caster2, step2,
// three switches, first key, levels, 64 keep bytes, three band starts, ranks and own flag, least height and switches by height, shifts, pixel reach.
public static const uint kVegFrameHead = 28u, kVegReliefWord = 24u, kVegPlantFrameWords = 31u;
public interface IVegFrame { public uint word(uint i); }

// source: own, manual 48 "Plant levels in the triangle budget"
uint veg_held_distance2<F : IVegFrame>(F frame, int dx, int dz) {
    uint lx = min(uint(abs(dx + asint(frame.word(25u)))), 46340u);
    uint lz = min(uint(abs(dz + asint(frame.word(26u)))), 46340u);
    return lx * lx + lz * lz;
}

// source: own, manual 48 "A plant's own height"
public uint veg_height_share<F : IVegFrame>(F frame, uint p, uint4 r) {
    uint least = frame.word(p + 28u) & 0x1FFFFu, size = (r.z >> 22u) & 255u;
    return (least * (255u - size) + 65536u * size) * (r.w & 0xFFu) / 65025u;
}
// source: own, manual 48 "A plant's own height"
uint veg_at_height(uint d2, uint shift, uint height) {
    uint share = (height * (height >> 1u)) >> 15u, v = (d2 >> 16u) * share + (((d2 & 0xFFFFu) * share) >> 16u);
    return d2 == 0xFFFFFFFFu || v > (0xFFFFFFFFu >> shift) ? 0xFFFFFFFFu : v << shift;
}
// source: own, manual 48 "A plant's own height"
// first: 3 the ends of the switches' bands, 24 their starts
public uint veg_switch_at<F : IVegFrame>(F frame, uint p, uint first, uint l, uint height) {
    uint d2 = frame.word(p + first + l);
    return ((frame.word(p + 28u) >> (17u + l)) & 1u) == 0u ? d2 : veg_at_height(d2, (frame.word(p + 29u) >> (4u * l)) & 15u, height);
}
// source: own, manual 48 "Plant levels"
public uint veg_own_switch<F : IVegFrame>(F frame, uint p, uint4 r, uint l, uint height) {
    uint band = veg_switch_at(frame, p, 24u, l, height);
    uint span = veg_switch_at(frame, p, 3u, l, height) - band, size = (r.z >> 22u) & 255u;
    return band + (span >> 8u) * size + (((span & 255u) * size) >> 8u);
}
// source: own, manual 48 "Plant levels"
public uint2 veg_place_level<F : IVegFrame>(F frame, uint p, uint4 r, uint d2) {
    uint level = 0u, ranks = 255u, packedRanks = frame.word(p + 27u), rank = veg_rank(r), height = veg_height_share(frame, p, r), at = 0u;
    if ((packedRanks >> 24u) == 0u) {
        for (uint l = 0u; l < 3u; ++l) level += d2 > veg_switch_at(frame, p, 3u, l, height) ? 1u : 0u;
        return uint2(min(level, max(frame.word(p + 7u), 1u) - 1u), rank);
    }
    for (uint l = 0u; l < 3u; ++l) {
        at = max(at, veg_own_switch(frame, p, r, l, height));
        if (d2 > at) { ++level; ranks = (packedRanks >> (8u * l)) & 0xFFu; }
    }
    return rank > ranks ? uint2(kVegNoKey, 255u) : uint2(min(level, max(frame.word(p + 7u), 1u) - 1u), rank * 256u / (ranks + 1u));
}

public static const float kVegRankBand = 25.6;
// source: own, manual 48 "Grow and cull"
uint veg_keep<F : IVegFrame>(F frame, uint p, uint k) {
    return (frame.word(p + 8u + k / 4u) >> ((k % 4u) * 8u)) & 0xFFu;
}

// Interpolate heights, so even the highest rank has a step to shrink in.
// source: own, manual 48 "Grow and cull"
float veg_rank_fade<F : IVegFrame>(F frame, uint p, uint rank, uint d2, uint step2) {
    uint k = min(kVegKeepSteps - 1u, d2 / step2);
    float band = min(kVegRankBand, 256.0 - float(rank));
    float a = clamp(float(veg_keep(frame, p, k)) + 1.0 - float(rank), 0.0, band);
    float b = clamp(float(veg_keep(frame, p, min(k + 1u, kVegKeepSteps - 1u))) + 1.0 - float(rank), 0.0, band);
    float t = float(d2 - k * step2) / float(step2);
    return lerp(a, b, t) / band;
}

public float veg_camera_fade<F : IVegFrame>(F frame, uint4 r) {
    // source: own, manual 48 "Plant levels"
    uint quads = max(frame.word(3u), 1u), plants = max(frame.word(5u), 1u);
    uint slot = min(veg_slot(r), kVegSlots - 1u);
    int px = int((r.x & 0xFFFFu) * 256u / quads), pz = int((r.x >> 16u) * 256u / quads);
    int dx = asint(frame.word(6u + slot * 2u)) * int(kVegEyeUnits) + px - int(frame.word(0u));
    int dz = asint(frame.word(7u + slot * 2u)) * int(kVegEyeUnits) + pz - int(frame.word(1u));
    uint ax = min(uint(abs(dx)), 30720u), az = min(uint(abs(dz)), 30720u);
    uint p = kVegFrameHead + min(veg_plant(r), plants - 1u) * kVegPlantFrameWords;
    uint d2 = ax * ax + az * az;
    uint step2 = max(frame.word(p + 2u), 1u);
    if ((frame.word(p + 27u) >> 24u) == 0u) return veg_rank_fade(frame, p, veg_rank(r), d2, step2);
    uint live2 = d2;
    d2 = veg_held_distance2(frame, dx, dz);
    float fade = veg_rank_fade(frame, p, veg_place_level(frame, p, r, d2).y, live2, step2);
    uint height = veg_height_share(frame, p, r), at = 0u;
    for (uint l = 0u; l < 3u; ++l) {
        at = max(at, veg_own_switch(frame, p, r, l, height));
        uint band = veg_switch_at(frame, p, 24u, l, height), end = veg_switch_at(frame, p, 3u, l, height);
        if (band == end) continue;
        float window = (sqrt(float(end)) - sqrt(float(band))) / 6.0;
        if (window <= 0.0) continue;
        fade = min(fade, abs(sqrt(float(d2)) - sqrt(float(at))) / window);
    }
    return fade;
}
// What makes neighbours answer a gust each in its own time
public uint veg_gust_seed(uint4 r) { return veg_mix32(r.x ^ 0x5BD1E995u); }  // source: own, manual 48 "In the gust fronts"

// source: own, manual 48 "Grow and cull"
public uint veg_place_key<F : IVegFrame>(F frame, uint4 r) {
    uint quads = max(frame.word(3u), 1u), plants = frame.word(5u);
    uint slot = min(veg_slot(r), kVegSlots - 1u);
    int px = int((r.x & 0xFFFFu) * 256u / quads), pz = int((r.x >> 16u) * 256u / quads);
    int dx = asint(frame.word(6u + slot * 2u)) * int(kVegEyeUnits) + px - int(frame.word(0u));
    int dz = asint(frame.word(7u + slot * 2u)) * int(kVegEyeUnits) + pz - int(frame.word(1u));
    uint ax = uint(abs(dx)), az = uint(abs(dz)), reach_q = frame.word(2u);
    uint p = kVegFrameHead + min(veg_plant(r), max(plants, 1u) - 1u) * kVegPlantFrameWords;
    uint d2 = (ax > reach_q || az > reach_q) ? 0xFFFFFFFFu : ax * ax + az * az;
    uint step2 = max(frame.word(p + 2u), 1u);
    uint k = min(kVegKeepSteps - 1u, d2 / step2);
    uint keep = veg_keep(frame, p, k);
    uint2 at = veg_place_level(frame, p, r, veg_held_distance2(frame, dx, dz));
    bool pixels = d2 <= veg_at_height(frame.word(p + 30u), (frame.word(p + 29u) >> 12u) & 15u, veg_height_share(frame, p, r));
    bool kept = veg_lives(r) && plants != 0u && ax <= reach_q && az <= reach_q && d2 <= frame.word(p) && pixels && at.x != kVegNoKey && at.y <= keep;
    return kept ? frame.word(p + 6u) + at.x : kVegNoKey;
}
