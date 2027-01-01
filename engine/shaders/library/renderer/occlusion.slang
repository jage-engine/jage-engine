// Two-phase occlusion of the camera's lists (manual 15): phase A picks the occluders, phase B tests every entry against the depth pyramid;
// the same test over the receivers' atlas serves the shadow views, and the froxels the camera reaches build it.
#define JAGE_PRECISE_FLOAT 1

#include "camera_depth.slang"
ByteAddressBuffer gOccFrame;
ByteAddressBuffer gOccBuckets;
ByteAddressBuffer gOccSourceArgs;
RWByteAddressBuffer gOccStore;
RWByteAddressBuffer gOccArgs;
ByteAddressBuffer gOccHistory;
RWByteAddressBuffer gOccHistoryOut;
ByteAddressBuffer gOccPyramid;
ByteAddressBuffer gOccRunKeys;
RWByteAddressBuffer gOccDraws;
RWByteAddressBuffer gOccFroxels;
// csSelect, csTest, csPlace: the dispatch's first pair in gOccBuckets, its groups, the walk's slots, the phase; csSums: its groups, the slots, the level
struct OcclusionWalk { uint first, groups, slots, which; };
ConstantBuffer<OcclusionWalk> gPush;

// frame words (occlusion.cpp FrameWord)
static const uint kFMatrix = 0u, kFWidth = 16u, kFHeight = 17u, kFFlags = 18u, kFWork = 19u, kFRecordStep = 20u, kFStamp = 21u, kFLastStamp = 22u;
static const uint kFMargin = 23u, kFHistory = 24u, kFListA = 25u, kFListB = 26u, kFListC = 27u, kFArgsB = 28u, kFCounts = 29u, kFNear = 30u, kFFar = 31u, kFPyramid = 32u, kFOccluderPixels = 100u;
static const uint kFOrigin = 105u, kFTileX = 108u, kFTileY = 109u, kFMaxLevel = 110u, kFSliceZ = 112u;
static const uint kFroxelsX = 32u, kFroxelsY = 18u, kFroxelsZ = 24u;
static const uint kFlagCut = 1u, kFlagCulledList = 2u, kFlagOrtho = 4u, kFlagReversed = 8u;
// bucket words: first entry, count (or the GPU argument | kFromArgs), its place in the lists, flags, index count, first index, base vertex, first slot
static const uint kBucketWords = 8u, kFromArgs = 0x80000000u, kBucketOccluder = 1u, kBucketTested = 2u;
static const uint kVisibleIndex = 0x1FFFFFFFu;
// GpuInstance: flags at byte 200, the world bounds at 208 and 224; the renderer's switches in its flags' low byte
static const uint kRecordFlags = 200u, kRecordLo = 208u, kRecordHi = 224u, kInstanceNoOccluder = 0x10u, kInstanceNoOccludee = 0x20u;
static const uint kCountWords = 4u;

// source: own, manual 15 "The walk of the lists"
uint F(uint i) { return gOccFrame.Load(i * 4u); }
// source: own, manual 15 "The walk of the lists"
float FF(uint i) { return asfloat(gOccFrame.Load(i * 4u)); }
// source: own, manual 15 "The walk of the lists"
uint B(uint bucket, uint w) { return gOccBuckets.Load((bucket * kBucketWords + w) * 4u); }

// the matrix and the pyramid's levels, read once per group
groupshared float sMatrix[16];
groupshared uint4 sLevel[16];
groupshared uint sLevels;
groupshared float sOrigin[3];
// source: own, manual 15 "Occlusion culling"
void load_view(uint tid) {
    if (tid < 16u) {
        sMatrix[tid] = FF(kFMatrix + tid);
        sLevel[tid] = gOccFrame.Load4((kFPyramid + tid * 4u) * 4u);
    }
    if (tid < 3u) sOrigin[tid] = FF(kFOrigin + tid);
    if (tid == 0u) sLevels = min(gOccFrame.Load((kFPyramid + 64u) * 4u), F(kFMaxLevel) + 1u);
    GroupMemoryBarrierWithGroupSync();
}
bool occ_reversed() { return kCameraReversed && (F(kFFlags) & kFlagReversed) != 0u; }  // source: own, manual 15 "Depth"
// source: own, manual 15 "Occlusion culling"
uint pyramid_far_at(uint level, uint2 p) {
    uint tiles_x = sLevel[level].w;
    return camera_far_plane(sLevel[level].xy, occ_reversed()) + ((p.y >> 3u) * tiles_x + (p.x >> 3u)) * 64u + (p.y & 7u) * 8u + (p.x & 7u);
}

groupshared uint gFlags[128];
groupshared uint gBits[8];
// The group's flags as bits: words 0 to 3 take bit 0 of every thread's value, words 4 to 7 bit 1.
// source: own, manual 15 "The walk of the lists"
void gather(uint tid, uint value) {
    gFlags[tid] = value;
    GroupMemoryBarrierWithGroupSync();
    if (tid < 8u) {
        uint bits = 0u;
        for (uint i = 0u; i < 32u; ++i) bits |= ((gFlags[(tid & 3u) * 32u + i] >> (tid >> 2u)) & 1u) << i;
        gBits[tid] = bits;
    }
    GroupMemoryBarrierWithGroupSync();
}
uint4 gathered(uint bit) { return uint4(gBits[bit * 4u], gBits[bit * 4u + 1u], gBits[bit * 4u + 2u], gBits[bit * 4u + 3u]); }  // source: own, manual 15 "The walk of the lists"
uint set_in(uint4 bits) { return countbits(bits.x) + countbits(bits.y) + countbits(bits.z) + countbits(bits.w); }  // source: own, manual 15 "The walk of the lists"
bool has_bit(uint4 bits, uint i) { return (((i < 32u ? bits.x : i < 64u ? bits.y : i < 96u ? bits.z : bits.w) >> (i & 31u)) & 1u) != 0u; }  // source: own, manual 15 "The walk of the lists"
// source: own, manual 15 "The walk of the lists"
uint rank_in(uint4 bits, uint i) {  // the bits set before bit i
    uint word = i >> 5u, below = (1u << (i & 31u)) - 1u;
    return set_in(bits & uint4(word > 0u ? 0xFFFFFFFFu : below, word > 1u ? 0xFFFFFFFFu : word == 1u ? below : 0u,
                               word > 2u ? 0xFFFFFFFFu : word == 2u ? below : 0u, word == 3u ? below : 0u));
}

static const uint kMostScanned = 1u << 22u;  // draws one group scans
// source: own, manual 15 "The walk of the lists"
uint bucket_count(uint bucket) {
    uint c = B(bucket, 1u);
    return (c & kFromArgs) != 0u ? gOccSourceArgs.Load((c & ~kFromArgs) * 20u + 4u) : c;
}
// an entry's record in the store, or kVisibleIndex for the empty record before the records
// source: own, manual 15 "The walk of the lists"
uint record_of(uint word) {
    uint step = word & kVisibleIndex, first = F(kFRecordStep);
    return step >= first ? step * 16u : kVisibleIndex;
}
// source: own, manual 15 "The walk of the lists"
uint slot_of(uint word) { return ((word & kVisibleIndex) - F(kFRecordStep)) / 15u; }
// source: own, manual 15 "Occlusion culling"
bool seen_last_frame(uint slot) { return (F(kFFlags) & kFlagCut) != 0u || (slot < F(kFHistory) && gOccHistory.Load(slot * 4u) == F(kFLastStamp)); }

// The box spans the occluder size on screen or reaches the camera: small ones hide little and are left to phase B.
// source: own, manual 15 "Occlusion culling"
bool large_on_screen(float3 lo, float3 hi) {
    float2 smin = float2(3.0e38, 3.0e38), smax = float2(-3.0e38, -3.0e38);
    for (uint c = 0u; c < 8u; ++c) {
        float3 p = float3((c & 1u) != 0u ? hi.x : lo.x, (c & 2u) != 0u ? hi.y : lo.y, (c & 4u) != 0u ? hi.z : lo.z);
        float4 clip = float4(((sMatrix[0] * p.x + sMatrix[4] * p.y) + sMatrix[8] * p.z) + sMatrix[12], ((sMatrix[1] * p.x + sMatrix[5] * p.y) + sMatrix[9] * p.z) + sMatrix[13],
                             ((sMatrix[2] * p.x + sMatrix[6] * p.y) + sMatrix[10] * p.z) + sMatrix[14], ((sMatrix[3] * p.x + sMatrix[7] * p.y) + sMatrix[11] * p.z) + sMatrix[15]);
        if (!(clip.w > 0.0)) return true;
        float2 ndc = clip.xy / clip.w;
        smin = min(smin, ndc);
        smax = max(smax, ndc);
    }
    float2 span = (smax - smin) * (0.5 * float2(float(F(kFWidth)), float(F(kFHeight))));
    return max(span.x, span.y) >= FF(kFOccluderPixels);
}

// Phase A holds an occluder bucket's entry seen last frame that occludes and spans the occluder size.
// source: own, manual 15 "Occlusion culling"
bool in_phase_a(bool occluder, uint rec, uint2 entry) {
    if (!occluder || rec == kVisibleIndex || entry.y != 0u || !seen_last_frame(slot_of(entry.x))) return false;
    if ((gOccStore.Load(rec + kRecordFlags) & kInstanceNoOccluder) != 0u) return false;
    return large_on_screen(asfloat(gOccStore.Load3(rec + kRecordLo)), asfloat(gOccStore.Load3(rec + kRecordHi)));
}
// source: own, manual 15 "The walk of the lists"
void write_args(uint at, uint bucket, uint count) {
    gOccArgs.Store4(at * 20u, uint4(B(bucket, 4u), count, B(bucket, 5u), B(bucket, 6u)));
    gOccArgs.Store(at * 20u + 16u, 0u);
}

// A list is walked in steps of 128 entries, a group each. A list of one step is written by that group. A longer one has a slot a step behind the counts
// in gOccArgs: four words of bits, one per entry kept, and behind all slots' bits the counts {kept, newcomers}, then their sums' levels (csSums).
static const uint kStepEntries = 128u, kNoSlot = 0xFFFFFFFFu;
static const uint kGroupRow = 16384u;  // groups of a dispatch's row, under every device's limit
uint group_of(uint3 gid) { return gid.y * kGroupRow + gid.x; }  // source: own, manual 15 "The walk of the lists"
// the group's list and the step of it
uint2 step_at(uint group) { return gOccBuckets.Load2((gPush.first + group) * 8u); }  // source: own, manual 15 "The walk of the lists"
// a slot's bits, and where the counts and the levels of their sums begin
uint bits_at(uint slot) { return (F(kFWork) + slot * 4u) * 4u; }  // source: own, manual 15 "The walk of the lists"
uint sums_at() { return F(kFWork) + gPush.slots * 4u; }  // source: own, manual 15 "The walk of the lists"

// An entry kept goes behind those its list kept before it, one left out by the test the same way into the culled list.
// source: own, manual 15 "The walk of the lists"
void place_entry(uint list, uint step, uint i, uint2 entry, uint4 bits, uint before, bool test) {
    uint place = B(list, 2u), rank = rank_in(bits, i);
    if (has_bit(bits, i)) gOccStore.Store2((F(test ? kFListB : kFListA) + place + before + rank) * 8u, entry);
    else if (test && (F(kFFlags) & kFlagCulledList) != 0u) gOccStore.Store2((F(kFListC) + place + (step * kStepEntries - before) + (i - rank)) * 8u, entry);
}
// source: own, manual 15 "The walk of the lists"
void write_list(uint list, uint count, uint2 kept, bool test) {
    if (!test) { write_args(list, list, kept.x); return; }
    write_args(F(kFArgsB) + list, list, kept.x);
    write_args(2u * F(kFArgsB) + list, list, (F(kFFlags) & kFlagCulledList) != 0u ? count - kept.x : 0u);
    gOccArgs.Store4((F(kFCounts) + list * kCountWords) * 4u, uint4(count, kept.x, count - kept.x, kept.y));
}
// The gathered step: the whole list when it has one, else its slot for csSums and csPlace.
// source: own, manual 15 "The walk of the lists"
void end_step(uint tid, uint2 at, uint count, uint2 entry, bool test) {
    uint list = at.x, slot = B(list, 7u);
    uint4 bits = gathered(0u);
    uint2 kept = uint2(set_in(bits), set_in(gathered(1u)));
    if (slot == kNoSlot) {
        if (tid < count) place_entry(list, 0u, tid, entry, bits, 0u, test);
        if (tid == 0u) write_list(list, count, kept, test);
    } else if (tid == 0u) {
        gOccArgs.Store4(bits_at(slot + at.y), bits);
        gOccArgs.Store2((sums_at() + (slot + at.y) * 2u) * 4u, kept);
    }
}

// Phase A: per bucket the entries of occluders the camera drew last frame (every occluder after a cut), in list order.
// source: own, manual 15 "Occlusion culling"
[shader("compute")]
[numthreads(128, 1, 1)]
void csSelect(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    if (group_of(gid) >= gPush.groups) return;
    uint2 at = step_at(group_of(gid));
    load_view(tid.x);
    uint k = at.y * kStepEntries + tid.x, count = bucket_count(at.x);
    bool occluder = (B(at.x, 3u) & kBucketOccluder) != 0u;
    uint2 entry = k < count && occluder ? gOccStore.Load2((B(at.x, 0u) + k) * 8u) : uint2(0u, 0u);
    uint rec = k < count && occluder ? record_of(entry.x) : kVisibleIndex;
    gather(tid.x, in_phase_a(occluder, rec, entry) ? 1u : 0u);
    end_step(tid.x, at, count, entry, false);
}

// The farthest depth over a window rectangle of the view's tile, at the level where it spans at most two texels.
// source: rakos2010-hiz, own, manual 15 "Occlusion culling"
float farthest_over(int2 a, int2 b) {
    uint span = uint(max(b.x - a.x, b.y - a.y));
    uint level = span <= 1u ? 0u : firstbithigh(span - 1u) + 1u;
    if (level >= sLevels) level = sLevels - 1u;
    uint2 tile = uint2(F(kFTileX), F(kFTileY));
    uint2 ta = (uint2(a) + tile) >> level, tb = (uint2(b) + tile) >> level;
    float farthest = camera_far_seed(occ_reversed());
    for (uint y = ta.y; y <= tb.y; ++y)
        for (uint x = ta.x; x <= tb.x; ++x) farthest = camera_farther(farthest, asfloat(gOccPyramid.Load(pyramid_far_at(level, uint2(x, y)) * 4u)), occ_reversed());
    return farthest;
}

// The box's nearest depth lies past the farthest occluder depth over its footprint: every sample it could cover shows something nearer.
// source: rakos2010-hiz, own, manual 15 "Occlusion culling"
bool occluded(float3 lo, float3 hi) {
    float2 smin = float2(3.0e38, 3.0e38), smax = float2(-3.0e38, -3.0e38);
    float zmin = camera_near_seed(occ_reversed());
    lo -= float3(sOrigin[0], sOrigin[1], sOrigin[2]);
    hi -= float3(sOrigin[0], sOrigin[1], sOrigin[2]);
    for (uint c = 0u; c < 8u; ++c) {
        float3 p = float3((c & 1u) != 0u ? hi.x : lo.x, (c & 2u) != 0u ? hi.y : lo.y, (c & 4u) != 0u ? hi.z : lo.z);
        float4 clip = float4(((sMatrix[0] * p.x + sMatrix[4] * p.y) + sMatrix[8] * p.z) + sMatrix[12], ((sMatrix[1] * p.x + sMatrix[5] * p.y) + sMatrix[9] * p.z) + sMatrix[13],
                             ((sMatrix[2] * p.x + sMatrix[6] * p.y) + sMatrix[10] * p.z) + sMatrix[14], ((sMatrix[3] * p.x + sMatrix[7] * p.y) + sMatrix[11] * p.z) + sMatrix[15]);
        // a corner at or before the near plane: the box reaches the camera
        if (!(clip.w > 0.0) || !camera_inside_near(clip, occ_reversed())) return false;
        float3 ndc = clip.xyz / clip.w;
        smin = min(smin, ndc.xy);
        smax = max(smax, ndc.xy);
        zmin = camera_nearer(zmin, ndc.z, occ_reversed());
    }
    float width = float(F(kFWidth)), height = float(F(kFHeight));
    // window rows run down from the top: y = (1 - ndc.y) / 2 * height
    float x0 = floor((smin.x * 0.5 + 0.5) * width) - 1.0, x1 = floor((smax.x * 0.5 + 0.5) * width) + 1.0;
    float y0 = floor((0.5 - smax.y * 0.5) * height) - 1.0, y1 = floor((0.5 - smin.y * 0.5) * height) + 1.0;
    if (!(x1 >= 0.0) || !(y1 >= 0.0) || !(x0 <= width - 1.0) || !(y0 <= height - 1.0)) return false;
    int2 a = int2(int(max(x0, 0.0)), int(max(y0, 0.0))), b = int2(int(min(x1, width - 1.0)), int(min(y1, height - 1.0)));
    return camera_behind(zmin, farthest_over(a, b), FF(kFMargin), occ_reversed());
}

// The vegetation pass header supplies block count, work size, word count, boxes and mask (manual 48).
[shader("compute")]
[numthreads(128, 1, 1)]
void csVegVisibility(uint3 id : SV_DispatchThreadID, uint3 tid : SV_GroupThreadID) {
    // source: own, manual 48 "Camera occlusion"
    load_view(tid.x);
    uint block = id.x;
    if (block >= gOccBuckets.Load(0u)) return;
    uint at = gOccBuckets.Load(20u * 4u) + block * 6u;
    uint mask = gOccBuckets.Load(21u * 4u) + block;
    if (mask >= gOccBuckets.Load(10u * 4u)) return;
    bool hidden = false;
    if (at + 6u <= gOccBuckets.Load(17u * 4u)) {
        float3 lo = asfloat(gOccBuckets.Load3(at * 4u));
        float3 hi = asfloat(gOccBuckets.Load3((at + 3u) * 4u));
        if (all(lo <= hi) && all(abs(lo) < 1e15) && all(abs(hi) < 1e15)) hidden = occluded(lo, hi);
    }
    gOccArgs.Store(mask * 4u, hidden ? 1u : 0u);
}

// Phase B: per bucket every entry against the pyramid; the drawn ones in list order, their slots marked for the next frame's phase A.
// source: own, manual 15 "Occlusion culling"
[shader("compute")]
[numthreads(128, 1, 1)]
void csTest(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    if (group_of(gid) >= gPush.groups) return;
    uint2 at = step_at(group_of(gid));
    load_view(tid.x);
    uint k = at.y * kStepEntries + tid.x, count = bucket_count(at.x), flags = B(at.x, 3u);
    uint2 entry = k < count ? gOccStore.Load2((B(at.x, 0u) + k) * 8u) : uint2(0u, 0u);
    uint rec = k < count ? record_of(entry.x) : kVisibleIndex;
    bool draw = k < count;
    if (draw && (flags & kBucketTested) != 0u && rec != kVisibleIndex) {
        uint rflags = gOccStore.Load(rec + kRecordFlags);
        if ((rflags & kInstanceNoOccludee) == 0u) draw = !occluded(asfloat(gOccStore.Load3(rec + kRecordLo)), asfloat(gOccStore.Load3(rec + kRecordHi)));
    }
    if (draw && rec != kVisibleIndex) {
        uint slot = slot_of(entry.x);
        if (slot < F(kFHistory)) gOccHistoryOut.Store(slot * 4u, F(kFStamp));
    }
    // a newcomer is drawn here and was left out of phase A
    bool newcomer = draw && !in_phase_a((flags & kBucketOccluder) != 0u, rec, entry);
    gather(tid.x, (draw ? 1u : 0u) | (newcomer ? 2u : 0u));
    end_step(tid.x, at, count, entry, true);
}

groupshared uint2 gSums[128];
// gSums becomes the exclusive scan of its 128 values; returns their sum
// source: harris2007, own, manual 15 "The walk of the lists"
uint2 scan_group(uint tid, uint2 value) {
    gSums[tid] = value;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1u; step < 128u; step <<= 1u) {
        uint2 add = tid >= step ? gSums[tid - step] : uint2(0u, 0u);
        GroupMemoryBarrierWithGroupSync();
        gSums[tid] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    uint2 total = gSums[127];
    uint2 inclusive = gSums[tid];
    GroupMemoryBarrierWithGroupSync();
    gSums[tid] = inclusive - value;
    GroupMemoryBarrierWithGroupSync();
    return total;
}

// A dispatch a level: each count becomes the sum of those before it in its block of 128, a block's sum is a count of the next level.
// Level 0 has one count more than slots: the sums before it are the whole walk's.
[shader("compute")]
[numthreads(128, 1, 1)]
void csSums(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    // source: own, manual 15 "The walk of the lists"
    uint group = group_of(gid);
    if (group >= gPush.groups) return;
    uint at = sums_at(), count = gPush.slots + 1u, i = group * 128u + tid.x;
    for (uint level = 0u; level < gPush.which; ++level) { at += count * 2u; count = (count + 127u) / 128u; }
    uint2 value = i < (gPush.which == 0u ? gPush.slots : count) ? gOccArgs.Load2((at + i * 2u) * 4u) : uint2(0u, 0u);
    uint2 total = scan_group(tid.x, value);
    if (i < count) gOccArgs.Store2((at + i * 2u) * 4u, gSums[tid.x]);
    if (tid.x == 0u && count > 128u) gOccArgs.Store2((at + (count + group) * 2u) * 4u, total);
}
// what the slots before this one kept: one word pair a level
// source: own, manual 15 "The walk of the lists"
uint2 kept_before(uint slot) {
    uint2 sum = uint2(0u, 0u);
    uint at = sums_at();
    for (uint count = gPush.slots + 1u; count > 1u; count = (count + 127u) / 128u) {
        sum += gOccArgs.Load2((at + slot * 2u) * 4u);
        at += count * 2u;
        slot >>= 7u;
    }
    return sum;
}

// The entries of the lists of several steps, each step from its bits and the sums before it; the first step writes the list's arguments and counts.
[shader("compute")]
[numthreads(128, 1, 1)]
void csPlace(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    // source: own, manual 15 "The walk of the lists"
    if (group_of(gid) >= gPush.groups) return;
    uint2 at = step_at(group_of(gid));
    uint list = at.x, slot = B(list, 7u), k = at.y * kStepEntries + tid.x, count = bucket_count(list);
    bool test = gPush.which != 0u;
    uint2 first = kept_before(slot);
    if (k < count) place_entry(list, at.y, tid.x, gOccStore.Load2((B(list, 0u) + k) * 8u), gOccArgs.Load4(bits_at(slot + at.y)), kept_before(slot + at.y).x - first.x, test);
    if (at.y == 0u && tid.x == 0u) write_list(list, count, kept_before(slot + (count + kStepEntries - 1u) / kStepEntries) - first, test);
}

// Draw runs on the occlusion lists: per run one group writes its keys' draws that list instances in key order, zero records after them, then its count.
static const uint kRunHeaderWords = 4u, kRunWords = 2u, kRunEntryWords = 5u, kDrawRecordBytes = 32u;
// source: own, manual 15 "The walk of the lists"
uint DK(uint i) { return gOccRunKeys.Load(i * 4u); }

// source: own, manual 15 "Occlusion culling"
[shader("compute")]
[numthreads(128, 1, 1)]
void csRuns(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint runs = DK(0u), entries = DK(1u), records = DK(2u), ranges = DK(3u);
    if (gid.x >= runs) return;
    uint first = DK(kRunHeaderWords + gid.x * kRunWords), count = min(DK(kRunHeaderWords + gid.x * kRunWords + 1u), kMostScanned);
    uint args = 3u * F(kFArgsB);
    uint written = 0u;
    for (uint chunk = 0u; chunk < count; chunk += 128u) {
        uint k = chunk + tid.x, at = entries + (first + k) * kRunEntryWords;
        uint arg = k < count ? DK(at) : 0xFFFFFFFFu;
        uint2 drawn = arg < args ? gOccArgs.Load2(arg * 20u) : uint2(0u, 0u);
        uint visible = drawn.y != 0u && drawn.x != 0u ? 1u : 0u;
        gather(tid.x, visible);
        uint4 bits = gathered(0u);
        if (visible != 0u) {
            uint base = DK(at + 3u);
            uint slot = (first + written + rank_in(bits, tid.x)) * kDrawRecordBytes;
            gOccDraws.Store4(slot, uint4(base, drawn.x, drawn.y, DK(at + 1u)));
            gOccDraws.Store4(slot + 16u, uint4(DK(at + 2u), base, DK(at + 4u), 0u));
        }
        written += set_in(bits);
    }
    for (uint z = written + tid.x; z < count; z += 128u) {
        gOccDraws.Store4((first + z) * kDrawRecordBytes, uint4(0u, 0u, 0u, 0u));
        gOccDraws.Store4((first + z) * kDrawRecordBytes + 16u, uint4(0u, 0u, 0u, 0u));
    }
    if (tid.x == 0u && first + count <= records) gOccDraws.Store2(ranges + gid.x * 8u, uint2(first, written));
}

// The froxels the camera reaches: a froxel's near depth at most the farthest occluder depth over its rectangle grown by a pixel, kept as that depth.
// source: own, manual 15 "Shadow views"
[shader("compute")]
[numthreads(128, 1, 1)]
void csFroxels(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    load_view(tid.x);
    uint f = gid.x * 128u + tid.x;
    if (f >= kFroxelsX * kFroxelsY * kFroxelsZ) return;
    uint i = f % kFroxelsX, j = (f / kFroxelsX) % kFroxelsY, k = f / (kFroxelsX * kFroxelsY);
    int width = int(F(kFWidth)), height = int(F(kFHeight));
    int2 a = int2(int(i) * width / int(kFroxelsX) - 1, int(j) * height / int(kFroxelsY) - 1);
    int2 b = int2((int(i + 1u) * width + int(kFroxelsX) - 1) / int(kFroxelsX), (int(j + 1u) * height + int(kFroxelsY) - 1) / int(kFroxelsY));
    a = max(a, int2(0, 0));
    b = min(b, int2(width - 1, height - 1));
    float farthest = farthest_over(a, b);
    bool reached = camera_reached(FF(kFSliceZ + k), farthest, FF(kFMargin), occ_reversed());
    gOccFroxels.Store(f * 4u, reached ? camera_reach_word(farthest, occ_reversed()) : 0u);
}
