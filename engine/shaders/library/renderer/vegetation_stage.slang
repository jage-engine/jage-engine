// The vegetation GPU stage (manual 48, "GPU stage"): blocks of cells grown once into candidates, then per frame the kept places
// counted, scanned and scattered into the class buffer's lists, byte for byte the CPU stage's (jage/vegetation/stage.hpp).

// the slots profile's units by type: the terrain surface's arrays the cells read (manual 07, "Texture slots")
#define JAGE_SLOTS_2D 8
#define JAGE_SLOTS_CUBE 0
#define JAGE_SLOTS_ARRAY 6
import vegetation_core;
import terrain_surface_core;

ByteAddressBuffer gVegGrow;
ByteAddressBuffer gVegCells;
RWByteAddressBuffer gVegArena;
ByteAddressBuffer gVegPass;
RWByteAddressBuffer gVegClass;
RWByteAddressBuffer gVegWork;
RWByteAddressBuffer gVegRecords;

// The grow words (gpu_stage.hpp): a head of 16 words, then the type table and 8 words a block
static const uint kGrowBlocks = 0u, kGrowQuads = 1u, kGrowPlaces = 2u, kGrowCodes = 3u, kGrowSurface = 4u, kGrowTable = 5u, kGrowBlockAt = 6u;
static const uint kGrowWords = 7u, kGrowArena = 8u, kGrowCells = 9u, kGrowPages = 10u, kGrowOut = 11u;
// The list's words: a head of 32 words, then a block's arena slot, 4 words a key, 4 words a draw, the draws' keys
static const uint kPassBlocks = 0u, kPassPlaces = 1u, kPassKeys = 2u, kPassFrame = 4u, kPassList = 5u, kPassClassWords = 6u;
static const uint kPassPlacesAt = 7u, kPassCountsAt = 8u, kPassTotalsAt = 9u, kPassWorkWords = 10u, kPassRecordWords = 11u, kPassDraws = 12u;
static const uint kPassArena = 13u, kPassBlockAt = 14u, kPassKeyAt = 15u, kPassDrawAt = 16u, kPassWords = 17u, kPassArgs = 18u, kPassLeans = 19u, kPassMask = 21u;
static const uint kVegMaxKeys = 128u;

// source: own, manual 48 "GPU stage"
uint GW(uint i) { return gVegGrow.Load(min(i, max(gVegGrow.Load(kGrowWords * 4u), 16u) - 1u) * 4u); }
// source: own, manual 48 "GPU stage"
uint PW(uint i) { return gVegPass.Load(min(i, max(gVegPass.Load(kPassWords * 4u), 32u) - 1u) * 4u); }
// source: own, manual 48 "GPU stage"
uint CW(uint i) { return gVegClass.Load(min(i, max(PW(kPassClassWords), 1u) - 1u) * 4u); }
// source: own, manual 48 "GPU stage"
uint work_at(uint i) { return min(i, max(PW(kPassWorkWords), 1u) - 1u) * 4u; }
bool hidden_group(uint g) {
    // source: own, manual 48 "Camera occlusion"
    uint mask = PW(kPassMask);
    if (mask == 0u) return false;
    return gVegWork.Load(work_at(mask + g / 2u)) != 0u;
}
// source: own, manual 48 "GPU stage"
uint record_at(uint i) { return min(i, max(PW(kPassRecordWords), 1u) - 1u) * 4u; }
// source: own, manual 48 "GPU stage"
uint4 candidate(uint arena, uint cell, uint place, uint places) { return gVegArena.Load4(min((arena * kVegBlockCells + cell) * places + place, max(PW(kPassArena), 1u) - 1u) * 16u); }

struct GrowTable : IVegTable {
    uint at;
    // source: own, manual 48 "GPU stage"
    uint word(uint i) { return GW(at + i); }
};
// The near terrain's slot arrays, whose surface maps hold array layers (vegetation::Ground's remap applied); reads stay in the apron
struct GrowGround : IVegGround {
    TerrainArrayTexels texels;
    uint slot, quads;
    // source: own, manual 48 "GPU stage"
    uint code(int x, int z) { return texels.code(slot, int2(clamp(x, -1, int(quads) + 1), clamp(z, -1, int(quads) + 1))); }
    // source: own, manual 48 "GPU stage"
    uint quad(int x, int z) { return min(texels.quad(slot, int2(clamp(x, -1, int(quads)), clamp(z, -1, int(quads)))), 255u); }
};
struct ClassFrame : IVegFrame {
    uint at;
    // source: own, manual 48 "GPU stage"
    uint word(uint i) { return CW(at + i); }
};

// One thread a cell: the block's candidates at cell * max_places + place of its arena slot
// source: own, manual 48 "GPU stage"
[shader("compute")]
[numthreads(64, 1, 1)]
void csVegGrow(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint b = min(gid.x / 4u, max(GW(kGrowBlocks), 1u) - 1u);
    uint cell = (gid.x % 4u) * 64u + tid.x;
    uint at = GW(kGrowBlockAt) + b * 8u;
    uint arena = GW(at), slot = GW(at + 1u), block = GW(at + 2u);
    uint quads = GW(kGrowQuads), places = min(GW(kGrowPlaces), kVegMaxPlaces);
    uint cellword = gVegCells.Load(min((slot * GW(kGrowPages) + block) * kVegBlockCells + cell, max(GW(kGrowCells), 1u) - 1u) * 4u);
    GrowTable table;
    table.at = GW(kGrowTable);
    GrowGround ground;
    ground.texels.heights = GW(kGrowCodes);
    ground.texels.surface = GW(kGrowSurface);
    ground.slot = GW(at + 5u);
    ground.quads = quads;
    uint records = max(GW(kGrowArena), 1u);
    for (uint p = 0u; p < kVegMaxPlaces; ++p) {
        if (p >= places) break;
        uint4 r = veg_grow_place(table, ground, cellword, quads, asint(GW(at + 3u)), asint(GW(at + 4u)), slot, block, cell, p);
        gVegArena.Store4(min((arena * kVegBlockCells + cell) * places + p, records - 1u) * 16u, r);
    }
}

// A group of 128 cells: every place's key byte, then per key thread the ordinals of its places in cell and place order
groupshared uint gKeys[512];
// source: own, manual 48 "GPU stage"
[shader("compute")]
[numthreads(128, 1, 1)]
void csVegCount(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint t = tid.x, g = gid.x;
    uint places = min(PW(kPassPlaces), kVegMaxPlaces), keys = min(PW(kPassKeys), kVegMaxKeys);
    uint arena = PW(PW(kPassBlockAt) + min(g / 2u, max(PW(kPassBlocks), 1u) - 1u));
    uint cell = (g % 2u) * 128u + t;
    ClassFrame frame;
    frame.at = PW(kPassFrame);
    uint4 own = uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    for (uint p = 0u; p < kVegMaxPlaces; ++p) {
        if (p >= places) break;
        uint key = veg_place_key(frame, candidate(arena, cell, p, places));
        uint shift = (p % 4u) * 8u;
        own[p / 4u] = (own[p / 4u] & ~(0xFFu << shift)) | ((key == kVegNoKey ? 0xFFu : min(key, 0xFEu)) << shift);
    }
    gKeys[t * 4u] = own.x;
    gKeys[t * 4u + 1u] = own.y;
    gKeys[t * 4u + 2u] = own.z;
    gKeys[t * 4u + 3u] = own.w;
    GroupMemoryBarrierWithGroupSync();
    bool hidden = hidden_group(g);
    uint base = PW(kPassPlacesAt) + g * 128u * places;
    if (!hidden) for (uint p = 0u; p < kVegMaxPlaces; ++p) {
        if (p >= places) break;
        if (((own[p / 4u] >> ((p % 4u) * 8u)) & 0xFFu) == 0xFFu) gVegWork.Store(work_at(base + t * places + p), 0u);
    }
    if (t < keys) {
        uint ordinal = 0u;
        for (uint c = 0u; c < 128u; ++c) {
            for (uint p = 0u; p < kVegMaxPlaces; ++p) {
                if (p >= places) break;
                if (((gKeys[c * 4u + p / 4u] >> ((p % 4u) * 8u)) & 0xFFu) == t) {
                    if (!hidden) gVegWork.Store(work_at(base + c * places + p), 1u | (t << 1u) | (ordinal << 11u));
                    ordinal += 1u;
                }
            }
        }
        gVegWork.Store(work_at(PW(kPassCountsAt) + g * keys + t), ordinal | (hidden ? 0x80000000u : 0u));
    }
}

// One group: per key the prefix over the groups and its total and base, then per draw its records (keys with instances first) and range
groupshared uint gTotals[128];
groupshared uint gBases[128];
// source: own, manual 48 "GPU stage"
[shader("compute")]
[numthreads(128, 1, 1)]
void csVegScan(uint3 tid : SV_GroupThreadID) {
    uint t = tid.x;
    uint keys = min(PW(kPassKeys), kVegMaxKeys), groups = min(PW(kPassBlocks) * 2u, 1u << 20u);
    uint total = 0u, skipped = 0u, blocks = 0u;
    if (t < keys) {
        for (uint g = 0u; g < groups; ++g) {
            uint at = work_at(PW(kPassCountsAt) + g * keys + t);
            uint c = gVegWork.Load(at);
            gVegWork.Store(at, total);
            if ((c & 0x80000000u) != 0u) {
                skipped += c & 0x7FFFFFFFu;
                blocks += 1u;
            } else total += c;
        }
        // Keep the existing count/base pairs last for list readers.
        uint first = PW(kPassTotalsAt) - keys - 2u;
        if (t == 0u) {
            gVegWork.Store(work_at(first), PW(kPassMask) == 0u ? 0u : groups / 2u);
            gVegWork.Store(work_at(first + 1u), blocks / 2u);
        }
        gVegWork.Store(work_at(first + 2u + t), skipped);
    }
    gTotals[t] = total;
    GroupMemoryBarrierWithGroupSync();
    uint base = 0u;
    for (uint k = 0u; k < 128u; ++k) base += k < t ? gTotals[k] : 0u;
    gBases[t] = base;
    // the groups of 64 that bend the list's records, an indirect dispatch's three words
    if (t < 3u) {
        uint all = 0u;
        for (uint k = 0u; k < 128u; ++k) all += gTotals[k];
        gVegRecords.Store(record_at(PW(kPassArgs) + t), t == 0u ? min((min(all, PW(kPassLeans)) + 63u) / 64u, 65535u) : 1u);
    }
    if (t < keys) {
        gVegWork.Store(work_at(PW(kPassTotalsAt) + t * 2u), total);
        gVegWork.Store(work_at(PW(kPassTotalsAt) + t * 2u + 1u), base);
    }
    GroupMemoryBarrierWithGroupSync();
    uint draws = min(PW(kPassDraws), kVegMaxKeys);
    if (t < draws) {
        uint d = PW(kPassDrawAt) + t * 4u;
        uint first = PW(d), count = min(PW(d + 1u), kVegMaxKeys), keys_at = PW(d + 2u), range = PW(d + 3u);
        uint written = 0u, kept = 0u;
        for (uint phase = 0u; phase < 2u; ++phase) {
            for (uint i = 0u; i < count; ++i) {
                uint k = min(PW(keys_at + i), kVegMaxKeys - 1u);
                uint n = gTotals[k];
                if ((n != 0u) != (phase == 0u)) continue;
                uint m = PW(kPassKeyAt) + k * 4u, at = (first + written) * 8u;
                gVegRecords.Store(record_at(at), gBases[k]);
                gVegRecords.Store(record_at(at + 1u), PW(m));
                gVegRecords.Store(record_at(at + 2u), n);
                gVegRecords.Store(record_at(at + 3u), PW(m + 1u));
                gVegRecords.Store(record_at(at + 4u), PW(m + 2u));
                gVegRecords.Store(record_at(at + 5u), gBases[k]);
                gVegRecords.Store(record_at(at + 6u), PW(m + 3u));
                gVegRecords.Store(record_at(at + 7u), 0u);
                written += 1u;
                kept += phase == 0u ? 1u : 0u;
            }
        }
        gVegRecords.Store(record_at(range), first);
        gVegRecords.Store(record_at(range + 1u), kept);
    }
}

// One thread a cell: each kept place's candidate to its key's base, its group's offset and its ordinal, nothing decided again
// source: own, manual 48 "GPU stage"
[shader("compute")]
[numthreads(128, 1, 1)]
void csVegScatter(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    if (hidden_group(gid.x)) return;
    uint t = tid.x, g = gid.x;
    uint places = min(PW(kPassPlaces), kVegMaxPlaces), keys = max(min(PW(kPassKeys), kVegMaxKeys), 1u);
    uint arena = PW(PW(kPassBlockAt) + min(g / 2u, max(PW(kPassBlocks), 1u) - 1u));
    uint cell = (g % 2u) * 128u + t;
    uint base = PW(kPassPlacesAt) + g * 128u * places, words = max(PW(kPassClassWords), 4u);
    for (uint p = 0u; p < kVegMaxPlaces; ++p) {
        if (p >= places) break;
        uint w = gVegWork.Load(work_at(base + t * places + p));
        if ((w & 1u) == 0u) continue;
        uint key = min((w >> 1u) & 0x3FFu, keys - 1u);
        uint at = gVegWork.Load(work_at(PW(kPassTotalsAt) + key * 2u + 1u)) + gVegWork.Load(work_at(PW(kPassCountsAt) + g * keys + key)) + (w >> 11u);
        gVegClass.Store4(min(PW(kPassList) + at * 4u, words - 4u) * 4u, candidate(arena, cell, p, places));
    }
}

// Test vectors from word 16: hashes, or camera fades when the grow table holds a frame.
struct ProbeFrame : IVegFrame {
    uint at;
    uint word(uint i) { return GW(at + i); }  // source: own, manual 48 "Grow and cull"
};
// source: own, manual 48 "GPU stage"
[shader("compute")]
[numthreads(64, 1, 1)]
void csVegHash(uint3 id : SV_DispatchThreadID) {
    uint i = min(id.x, max(GW(0u), 1u) - 1u), at = 16u + i * 4u;
    uint4 v = uint4(GW(at), GW(at + 1u), GW(at + 2u), GW(at + 3u));
    ProbeFrame frame;
    frame.at = GW(kGrowTable);
    uint result = frame.at == 0u ? veg_hash(asint(v.x), asint(v.y), v.z, v.w) : asuint(veg_camera_fade(frame, v));
    gVegWork.Store(min(i, max(GW(kGrowOut), 1u) - 1u) * 4u, result);
}
