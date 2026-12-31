// The cull stage on the GPU (manual 15): cull_stage.hpp's decisions, then an ordered compaction of their bits.
#define JAGE_PRECISE_FLOAT 1

ByteAddressBuffer gCullFrame;
ByteAddressBuffer gCullTables;
ByteAddressBuffer gCullRecords;
RWByteAddressBuffer gCullWork;
RWByteAddressBuffer gCullLists;
RWByteAddressBuffer gCullArgs;
ByteAddressBuffer gCullDrawKeys;
RWByteAddressBuffer gCullDraws;
ByteAddressBuffer gCullPlaces;  // gCullTables from its first word, for a kernel that reads owners there

static const uint kNone = 0xFFFFFFFFu;
static const uint kPosSecond = 0x80000000u, kPosImpostor = 0x40000000u, kPosIndex = 0x3FFFFFFFu;
static const uint kMaxLevels = 16u, kMaxEdges = 8u;
static const uint kMostScanned = 1u << 22u;  // words or draws one group scans
static const uint kLive = 1u, kSphere = 2u, kCamera = 4u, kCpuList = 8u, kCaster = 16u, kProxy = 32u, kAnimate = 64u, kPickable = 128u, kImpostor = 256u, kClipStatic = 1024u, kDrawn = 2048u, kPartZero = 4096u, kMoving = 8192u, kNoCover = 16384u, kCoverOnly = 32768u, kKeepLevel = 65536u;
static const uint kFPlanes = 0u, kFEye = 24u, kFTan2 = 27u, kFOrtho2 = 28u, kFFlags = 29u, kFLayers = 30u, kFEntryBits = 31u;
static const uint kFRecordStep = 32u, kFFirstSlot = 33u, kFSlots = 34u, kFCells = 35u, kFGroups = 36u, kFAnimates = 37u, kFViews = 38u, kFCamWords = 39u;
static const uint kFShWords = 40u, kFCamListBase = 41u, kFShListBase = 42u, kFCamKeys = 43u, kFShKeys = 44u, kFTotalWords = 45u, kFBlocks = 46u, kFZero = 47u;
static const uint kFCellsAt = 48u, kFGroupsAt = 49u, kFAnimatesAt = 50u, kFViewsAt = 51u;
static const uint kFCamOwnerAt = 52u, kFShOwnerAt = 53u, kFCamStartAt = 54u, kFShStartAt = 55u, kFCamKeyAt = 56u, kFShKeyAt = 57u;
static const uint kFPrefixAt = 58u, kFBlockAt = 59u, kFCamFadeAt = 60u, kFShFadeAt = 61u, kFTableWords = 62u, kFDecideAt = 63u, kFCountedAt = 64u, kFTallyAt = 66u;
static const uint kFListEnd = 67u, kFCamEntries = 68u, kFShEntries = 69u, kFBufferWords = 70u, kFRooms = 65u, kFRoomsAt = 71u, kFLevelEye = 72u, kFImpostorScale = 75u, kFHeader = 80u;
static const uint kFGroupInfoAt = 76u, kFGroupBias2 = 77u, kFError2 = 78u;
// the portal walk's cells: state and four planes each; a box across a border, a box in no cell
static const uint kRoomWords = 17u, kRoomHidden = 0u, kRoomThrough = 2u, kRoomNone = 0xFFFFFFFFu, kRoomOutside = 0xFFFFFFFEu;
// the statistics a frame counts: cells and boxes that cull, impostors, renderers drawn, fading and Drawn, receivers that cull, the LOD histogram
static const uint kStatHlod = 0u, kStatBox = 1u, kStatImpostors = 2u, kStatVisible = 3u, kStatFading = 4u, kStatDrawn = 5u, kStatReceivers = 6u, kStatPortals = 7u, kStatHistogram = 8u;
// per slot its decision words: three camera positions, its counts, two shadow positions, the views they reach, receiver culls,
// then per shadow view four bits of what it draws (view_level), its shadow table with the top bit where its material clips by itself
static const uint kDecideWords = 12u, kDecideLevels = 8u, kDecideTable = 11u, kTableClips = 0x80000000u, kTallyWords = 28u, kTallyHlod = 1u, kTallyBox = 2u, kTallyPortal = 16u;
static const uint kOrtho = 1u, kFrustum = 2u, kCrossFade = 4u, kImpostorCrossFade = 8u, kGpuCamera = 16u, kGpuShadows = 32u, kShadowLevels = 64u, kShadowGroups = 128u;
static const uint kVPlanes = 0u, kVAnchor = 24u, kVMargin = 27u, kVRight = 28u, kVReceivers = 31u, kVUp = 32u, kVFar = 35u, kVDir = 36u, kVEdges = 39u, kVHull = 40u, kVEdge = 44u, kVLayer = 80u, kVImpostor = 81u, kVLines2 = 82u, kVPoint = 83u, kVLight = 84u, kViewWords = 88u;
static const uint kCellWords = 2u, kGroupWords = 4u, kAnimateWords = 4u, kKeyWords = 4u;
static const uint kCellFading = 1u, kCellProxy = 2u;
static const uint kGHalf = 0u, kGPoint = 1u, kGLevels = 4u, kGHeights = 5u, kGroupInfoWords = 12u, kGroupLevels = 8u, kGroupCasters = 8u;
static const uint kViewCamera = 0u, kViewNothing = kMaxLevels + 1u;
static const uint kVisibleIndex = 0x1FFFFFFFu, kVisibleNoMotion = 0x40000000u, kVisibleNoProbe = 0x20000000u;

// source: own, manual 15 "Cull stage"
uint F(uint i) { return gCullFrame.Load(i * 4u); }
// source: own, manual 15 "Cull stage"
float FF(uint i) { return asfloat(gCullFrame.Load(i * 4u)); }
// source: own, manual 15 "Cull stage"
uint T(uint i) { return gCullTables.Load(i * 4u); }
// source: own, manual 15 "Cull stage"
float TF(uint i) { return asfloat(gCullTables.Load(i * 4u)); }
// source: own, manual 15 "Cull stage"
uint W(uint i) { return gCullWork.Load(i * 4u); }
// an opaque copy: no multiply fuses into an add across it and no sum is reassociated, on every backend and math mode
// source: own, manual 15 "Cull stage"
float o(float v) { return asfloat(asuint(v) ^ F(kFZero)); }
// the shadow views the GPU stage culls: none past 16, where the CPU stage culls them all
// source: own, manual 15 "Cull stage"
uint gpu_views() { uint v = F(kFViews); return v <= 16u && (F(kFFlags) & kGpuShadows) != 0u ? v : 0u; }

struct Rec {
    float3 centre; float radius;
    float3 lo; uint flags;
    float3 hi; uint layers;
    float reach2; uint lod; float fade_width; float impostor_fraction;
    uint part0, group, group_level, cell;
    uint camera_table, shadow_table, animate, levels, room;
};
// source: own, manual 15 "Cull stage"
Rec record(uint slot) {
    uint b = slot * 96u;
    uint4 q0 = gCullRecords.Load4(b), q1 = gCullRecords.Load4(b + 16u), q2 = gCullRecords.Load4(b + 32u), q3 = gCullRecords.Load4(b + 48u), q4 = gCullRecords.Load4(b + 64u), q5 = gCullRecords.Load4(b + 80u);
    Rec r;
    r.centre = asfloat(q0.xyz); r.radius = asfloat(q0.w);
    r.lo = asfloat(q1.xyz); r.flags = q1.w;
    r.hi = asfloat(q2.xyz); r.layers = q2.w;
    r.reach2 = asfloat(q3.x); r.lod = q3.y; r.fade_width = asfloat(q3.z); r.impostor_fraction = asfloat(q3.w);
    r.part0 = q4.x; r.group = q4.y; r.group_level = q4.z & 0xFFFFu; r.levels = q4.z >> 16u; r.cell = q4.w;
    r.camera_table = q5.x; r.shadow_table = q5.y; r.animate = q5.z; r.room = q5.w;
    return r;
}

// Plane equation (source: own, manual 15 "Cull stage")
float plane_distance(uint p, float x, float y, float z) { return o(o(o(o(FF(p) * x) + o(FF(p + 1u) * y)) + o(FF(p + 2u) * z)) + FF(p + 3u)); }
// Plane test on the farthest point (source: own, manual 15 "Cull stage")
bool sphere_outside(uint planes, float x, float y, float z, float r) {
    for (uint k = 0u; k < 6u; ++k) if (plane_distance(planes + k * 4u, x, y, z) < -r) return true;
    return false;
}
// Plane test on the farthest point (source: own, manual 15 "Cull stage")
bool box_outside(uint planes, float3 lo, float3 hi) {
    for (uint k = 0u; k < 6u; ++k) {
        uint p = planes + k * 4u;
        float x = FF(p) >= 0.0 ? hi.x : lo.x, y = FF(p + 1u) >= 0.0 ? hi.y : lo.y, z = FF(p + 2u) >= 0.0 ? hi.z : lo.z;
        if (plane_distance(p, x, y, z) < 0.0) return true;
    }
    return false;
}
// a slot's portal cell: across a border always drawn, a hidden cell never, one seen through an aperture inside its four planes
// source: own, manual 15 "Cull stage"
bool room_shows(uint room, float3 lo, float3 hi) {
    uint rooms = F(kFRooms);
    if (room == kRoomNone || rooms == 0u) return true;
    uint node = room == kRoomOutside ? rooms - 1u : room;
    if (node >= rooms) return true;
    uint at = F(kFRoomsAt) + node * kRoomWords, state = F(at);
    if (state == kRoomHidden) return false;
    if (state != kRoomThrough) return true;
    for (uint k = 0u; k < 4u; ++k) {
        uint p = at + 1u + k * 4u;
        float x = FF(p) >= 0.0 ? hi.x : lo.x, y = FF(p + 1u) >= 0.0 ? hi.y : lo.y, z = FF(p + 2u) >= 0.0 ? hi.z : lo.z;
        if (plane_distance(p, x, y, z) < 0.0) return false;
    }
    return true;
}
// source: own, manual 15 "Cull stage"
bool reaches(float x, float a, float b) { return x <= 0.0 || a >= o(o(x * x) * b); }
float level_error2(uint flags) { return (flags & kKeepLevel) != 0u ? 1.0 : max(FF(kFError2), 1.0); }  // source: own, manual 15 "Triangle budget"
// source: own, manual 15 "Cull stage"
float2 size_of(Rec r) {
    float error2 = level_error2(r.flags);
    if ((F(kFFlags) & kOrtho) != 0u) return float2(r.reach2, o(FF(kFOrtho2) * error2));
    uint eye = (F(kFFlags) & kCrossFade) != 0u && r.fade_width > 0.0 ? kFEye : kFLevelEye;  // fades_over_distance
    float dx = o(r.centre.x - FF(eye)), dy = o(r.centre.y - FF(eye + 1u)), dz = o(r.centre.z - FF(eye + 2u));
    float d2 = max(o(o(o(dx * dx) + o(dy * dy)) + o(dz * dz)), asfloat(0x358637bdu));
    return float2(r.reach2, o(o(d2 * FF(kFTan2)) * error2));
}
// source: own, manual 15 "Cull stage"
uint select_lod(uint lods, bool impostor, float impostor_fraction, float2 s) {
    uint m = min(T(lods), kMaxLevels);
    if (m == 0u || (m <= 1u && !impostor)) return 0u;
    if (impostor && !reaches(impostor_fraction, s.x, s.y)) return m;
    for (uint i = 0u; i + 1u < m; ++i) if (reaches(TF(lods + 2u + i), s.x, s.y)) return i;
    return m - 1u;
}
// source: own, manual 15 "Cull stage"
bool hlod_shows(uint cell, bool proxy, out float fade) {
    fade = 0.0;
    if (cell >= F(kFCells)) return true;
    uint at = F(kFCellsAt) + cell * kCellWords, state = F(at);
    if (state == kCellProxy) return proxy;
    if (state == kCellFading) { fade = proxy ? -FF(at + 1u) : FF(at + 1u); return true; }
    return !proxy;
}
// a group whose range cell is out: no level of it draws
// source: own, manual 15 "Cull stage"
bool group_out(uint group) {
    if (group >= F(kFGroups)) return false;
    uint at = F(kFGroupsAt) + group * kGroupWords;
    return F(at + 3u) != 0u && F(at) == kNone;
}
// source: own, manual 15 "Cull stage"
bool group_member(uint group, uint level, out float fade) {
    fade = 0.0;
    if (group >= F(kFGroups)) return true;
    uint at = F(kFGroupsAt) + group * kGroupWords;
    if (F(at + 3u) == 0u) return true;
    if (level == F(at)) { fade = F(at + 1u) != kNone ? FF(at + 2u) : 0.0; return true; }
    if (level == F(at + 1u)) { fade = -FF(at + 2u); return true; }
    return false;
}

struct Pick { uint lod; uint other; float fade; uint levels; };
// source: own, manual 15 "Cull stage"
Pick default_pick() { Pick p; p.lod = 0u; p.other = kNone; p.fade = 1.0; p.levels = 0u; return p; }
// source: own, manual 15 "Cull stage"
float band_fade(float low, float zone, float2 s) {
    float d = o(zone - low);
    uint lo = 1u, hi = 511u;
    while (lo < hi) {
        uint mid = (lo + hi + 1u) / 2u;
        if (reaches(o(low + o(o(float(mid) * 0.001953125) * d)), s.x, s.y)) lo = mid; else hi = mid - 1u;
    }
    return float(lo) * 0.001953125;
}
// source: own, manual 15 "Cull stage"
Pick pick_of(Rec r0) {
    Pick p = default_pick();
    float hfade;
    if ((r0.flags & kPickable) == 0u || !hlod_shows(r0.cell, (r0.flags & kProxy) != 0u, hfade)) return p;
    if ((r0.flags & kAnimate) != 0u) {
        if (r0.animate >= F(kFAnimates)) return p;
        uint at = F(kFAnimatesAt) + r0.animate * kAnimateWords;
        if ((F(at + 3u) & 0x80000000u) == 0u) return p;
        p.lod = F(at); p.other = F(at + 1u); p.fade = FF(at + 2u); p.levels = F(at + 3u) & 0xFFFFu;
        return p;
    }
    if (r0.lod >= F(kFTableWords)) return p;
    uint lods = r0.lod;
    uint m = min(T(lods), kMaxLevels);
    bool impostor = (r0.flags & kImpostor) != 0u;
    float2 s = size_of(r0);
    p.levels = m;
    float impostor_at = o(r0.impostor_fraction * FF(kFImpostorScale));
    p.lod = select_lod(lods, impostor, impostor_at, s);
    uint total = m + (impostor ? 1u : 0u);
    if ((F(kFFlags) & kCrossFade) == 0u || total <= 1u) return p;
    if (r0.fade_width <= 0.0 || p.lod + 1u >= total) return p;
    float next = p.lod + 1u < m ? TF(lods + 1u + p.lod + 1u) : 0.0;
    bool to_impostor = impostor && impostor_at >= next;
    if (to_impostor && (F(kFFlags) & kImpostorCrossFade) == 0u) return p;
    float low = to_impostor ? impostor_at : next;
    float high = p.lod == 0u ? max(TF(lods + 1u), low * 2.0) : TF(lods + 1u + p.lod);
    float zone = o(low + o(clamp(r0.fade_width, 0.0, 1.0) * o(high - low)));
    if (!reaches(zone, s.x, s.y) && zone > low) { p.other = to_impostor ? m : p.lod + 1u; p.fade = band_fade(low, zone, s); }
    return p;
}
// source: own, manual 15 "Cull stage"
Pick shadow_pick(Rec r, Rec r0) {
    float hfade;
    if ((r0.flags & kPickable) != 0u && hlod_shows(r0.cell, (r0.flags & kProxy) != 0u, hfade)) return pick_of(r0);
    Pick p = default_pick();
    if (r.lod < F(kFTableWords)) p.lod = select_lod(r.lod, false, 0.0, size_of(r));
    return p;
}
// source: own, manual 15 "Cull stage"
bool part_shows(Rec r, Pick p, uint level) { return (r.flags & kPartZero) != 0u || p.levels == 0u || level < p.levels; }
// source: own, manual 15 "Cull stage"
uint table_word(uint table, uint levels, uint width, uint level, uint v) {
    if (level >= levels || table == kNone || table + levels * width > F(kFTableWords)) return kNone;
    return T(table + level * width + v);
}

// one camera entry: its fade by position (one writer per position) and its position in the decision
// source: own, manual 15 "Cull stage"
void entry(inout uint4 d, inout uint n, uint pos, float fade) {
    if (pos >= F(kFCamWords) * 32u) return;
    gCullWork.Store((F(kFCamFadeAt) + pos) * 4u, asuint(fade));
    if (n == 0u) d.x = pos; else if (n == 1u) d.y = pos; else d.z = pos;
    ++n;
}

// the pick of a renderer's primitive 0, made once per slot for the camera and the shadow views
struct Picked { bool made; Pick pick; };
// source: own, manual 15 "Cull stage"
Pick picked(inout Picked k, Rec r0) {
    if (!k.made) { k.pick = pick_of(r0); k.made = true; }
    return k.pick;
}

// source: own, manual 15 "Cull stage"
void camera_decide(uint slot, Rec r, Rec r0, uint p0, inout Picked k, inout uint4 d) {
    if ((F(kFFlags) & kGpuCamera) == 0u) return;
    if ((r.flags & kLive) == 0u || (r.flags & kCpuList) != 0u || group_out(r.group)) return;
    float hfade;
    if (!hlod_shows(r.cell, (r.flags & kProxy) != 0u, hfade)) { if ((r.flags & (kProxy | kPartZero)) == kPartZero) d.w |= kTallyHlod; return; }
    if ((r.flags & kCamera) == 0u || (r.layers & F(kFLayers)) == 0u) return;
    if ((F(kFFlags) & kFrustum) != 0u) {
        if ((r.flags & kSphere) != 0u && sphere_outside(kFPlanes, r.centre.x, r.centre.y, r.centre.z, r.radius)) return;
        if (box_outside(kFPlanes, r.lo, r.hi)) { d.w |= kTallyBox; return; }
    }
    if (!room_shows(r.room, r.lo, r.hi)) { d.w |= kTallyPortal; return; }
    float gfade;
    if (!group_member(r.group, r.group_level, gfade)) return;
    if (gfade == 0.0) gfade = hfade;
    Pick pick = picked(k, r0);
    if (gfade != 0.0) { pick.other = kNone; pick.fade = abs(gfade); }
    bool fading = pick.other != kNone || gfade != 0.0;
    // every visible part of a renderer stores the same word at its primitive 0: the renderer counts once
    gCullWork.Store((F(kFCountedAt) + p0) * 4u, 1u | (fading ? 2u : 0u) | ((r.flags & kDrawn) != 0u ? 4u : 0u) | (min(pick.lod, 16u) << 8u));
    uint n = 0u, impostors = 0u;
    if (part_shows(r, pick, pick.lod)) {
        uint w = table_word(r.camera_table, r.levels, 3u, pick.lod, fading ? 1u : 0u);
        if (w != kNone) { entry(d, n, w & kPosIndex, gfade != 0.0 ? gfade : fading ? pick.fade : 0.0); if ((w & kPosImpostor) != 0u) ++impostors; }
        uint ol = table_word(r.camera_table, r.levels, 3u, pick.lod, 2u);
        if (ol != kNone) entry(d, n, ol & kPosIndex, 0.0);
    }
    if (pick.other != kNone && part_shows(r, pick, pick.other)) {
        uint w = table_word(r.camera_table, r.levels, 3u, pick.other, 1u);
        if (w != kNone) { entry(d, n, (w & kPosIndex) + ((w & kPosSecond) != 0u ? 1u : 0u), -pick.fade); if ((w & kPosImpostor) != 0u) ++impostors; }
    }
    d.w |= impostors << 2u;
}

// source: own, manual 15 "Cull stage"
bool reaches_receivers(uint v, float3 lo, float3 hi, bool impostor) {
    float margin = impostor ? o(FF(v + kVMargin) + FF(v + kVImpostor)) : FF(v + kVMargin);
    float big = asfloat(0x7f7fc99eu);
    float x0 = big, x1 = -big, y0 = big, y1 = -big, nearest = big;
    for (uint k = 0u; k < 8u; ++k) {
        float cx = (k & 1u) != 0u ? hi.x : lo.x, cy = (k & 2u) != 0u ? hi.y : lo.y, cz = (k & 4u) != 0u ? hi.z : lo.z;
        float px = o(o(o(cx * FF(v + kVRight)) + o(cy * FF(v + kVRight + 1u))) + o(cz * FF(v + kVRight + 2u)));
        float py = o(o(o(cx * FF(v + kVUp)) + o(cy * FF(v + kVUp + 1u))) + o(cz * FF(v + kVUp + 2u)));
        float pz = o(o(o(cx * FF(v + kVDir)) + o(cy * FF(v + kVDir + 1u))) + o(cz * FF(v + kVDir + 2u)));
        x0 = min(x0, px); x1 = max(x1, px); y0 = min(y0, py); y1 = max(y1, py); nearest = min(nearest, pz);
    }
    if (o(nearest - margin) > FF(v + kVFar)) return false;
    uint edges = min(F(v + kVEdges), kMaxEdges);
    if (edges < 3u) return true;
    if (o(x0 - margin) > FF(v + kVHull + 1u) || o(x1 + margin) < FF(v + kVHull) || o(y0 - margin) > FF(v + kVHull + 3u) || o(y1 + margin) < FF(v + kVHull + 2u)) return false;
    for (uint e = 0u; e < edges; ++e) {
        uint at = v + kVEdge + e * 4u;
        float ux = FF(at), uy = FF(at + 1u), base = FF(at + 2u);
        float a = o(o(ux * x0) + o(uy * y0)), b = o(o(ux * x1) + o(uy * y0)), c = o(o(ux * x0) + o(uy * y1)), d = o(o(ux * x1) + o(uy * y1));
        if (o(min(min(a, b), min(c, d)) - margin) > base) return false;
    }
    return true;
}
// source: own, manual 15 "The level a shadow view draws"
bool view_hits(uint v, Rec r, bool impostor, inout bool receivers) {
    bool moving = (r.flags & (kMoving | kDrawn)) != 0u;
    if ((F(v + kVLayer) == 1u && moving) || (F(v + kVLayer) == 2u && !moving) || (r.flags & (F(v + kVLayer) == 3u ? kNoCover : kCoverOnly)) != 0u) return false;
    float3 anchor = float3(FF(v + kVAnchor), FF(v + kVAnchor + 1u), FF(v + kVAnchor + 2u));
    if ((r.flags & kSphere) != 0u && sphere_outside(v + kVPlanes, o(r.centre.x - anchor.x), o(r.centre.y - anchor.y), o(r.centre.z - anchor.z), r.radius)) return false;
    float3 lo = float3(o(r.lo.x - anchor.x), o(r.lo.y - anchor.y), o(r.lo.z - anchor.z)), hi = float3(o(r.hi.x - anchor.x), o(r.hi.y - anchor.y), o(r.hi.z - anchor.z));
    if (box_outside(v + kVPlanes, lo, hi)) return false;
    if (F(v + kVReceivers) != 0u && !reaches_receivers(v, lo, hi, impostor)) { receivers = true; return false; }
    return true;
}

// cull_stage.hpp's view_lines2, view_group_level and view_level: the mesh level a shadow view draws by its own texels
float view_lines2(uint v, float3 lo, float3 hi) {
    // source: own, manual 15 "The level a shadow view draws"
    float lines2 = FF(v + kVLines2);
    if (F(v + kVPoint) == 0u) return lines2;
    float ex = FF(v + kVLight), ey = FF(v + kVLight + 1u), ez = FF(v + kVLight + 2u);
    float dx = max(max(o(lo.x - ex), o(ex - hi.x)), 0.0), dy = max(max(o(lo.y - ey), o(ey - hi.y)), 0.0), dz = max(max(o(lo.z - ez), o(ez - hi.z)), 0.0);
    return o(o(o(o(dx * dx) + o(dy * dy)) + o(dz * dz)) * lines2);
}
uint view_group_level(uint v, uint group) {
    // source: own, manual 15 "The level a shadow view draws"
    if ((F(kFFlags) & kShadowGroups) == 0u || group >= F(kFGroups)) return kNone;
    uint w = F(kFGroupsAt) + group * kGroupWords, info = F(kFGroupInfoAt) + group * kGroupInfoWords;
    uint levels = min(T(info + kGLevels), kGroupLevels), drawn = F(w), casters = F(w + 3u);
    if (drawn >= levels || ((casters >> (kGroupCasters + drawn)) & 1u) == 0u) return kNone;
    float half_size = TF(info + kGHalf), x = TF(info + kGPoint), y = TF(info + kGPoint + 1u), z = TF(info + kGPoint + 2u);
    float3 lo = float3(o(x - half_size), o(y - half_size), o(z - half_size)), hi = float3(o(x + half_size), o(y + half_size), o(z + half_size));
    float a = o(o(half_size * half_size) * FF(kFGroupBias2)), b = o(view_lines2(v, lo, hi) * level_error2(casters));
    uint level = 0u;
    while (level + 1u < levels && !reaches(TF(info + kGHeights + level), a, b)) ++level;
    while (level > drawn && ((casters >> (kGroupCasters + level)) & 1u) == 0u) --level;
    return level > drawn ? level : kNone;
}
// The record a caster's mesh level comes from, the camera's level and how many there are; `own` where a view may draw another, `drawn` where the camera draws one.
struct Levels { uint flags; bool own; bool drawn; uint lod; uint levels; uint table; float reach2; float3 lo; float3 hi; };
uint view_level(uint v, Rec r, Levels c) {
    // source: own, manual 15 "The level a shadow view draws"
    if (!c.own || (F(v + kVLines2) & 0x7FFFFFFFu) == 0u) return c.drawn ? kViewCamera : kViewNothing;
    uint group = view_group_level(v, r.group);
    bool alone = group != kNone;
    if (alone ? r.group_level != group : !c.drawn) return kViewNothing;
    uint level = c.lod;
    if (level + 1u < c.levels) {
        uint own = level;
        float span2 = o(view_lines2(v, c.lo, c.hi) * level_error2(c.flags));
        while (own + 1u < c.levels && !reaches(TF(c.table + 2u + own), c.reach2, span2)) ++own;
        if (own > level) { level = own; alone = true; }
    }
    return alone ? 1u + min(level, c.levels - 1u) : kViewCamera;
}

// source: own, manual 15 "The level a shadow view draws"
void shadow_decide(uint slot, Rec r, Rec r0, inout Picked k, inout uint4 d, inout uint4 e) {
    if ((F(kFFlags) & kGpuShadows) == 0u) return;
    if ((r.flags & (kLive | kCaster)) != (kLive | kCaster) || (r.layers & F(kFLayers)) == 0u || group_out(r.group)) return;
    float hfade, gfade;
    if (!hlod_shows(r.cell, (r.flags & kProxy) != 0u, hfade)) return;
    bool member = group_member(r.group, r.group_level, gfade);
    Levels c;
    const uint kResidentOnly = 1u << 18u;
    c.own = (F(kFFlags) & kShadowLevels) != 0u && hfade == 0.0 && (r.flags & (kProxy | kResidentOnly)) == 0u;
    // a coarser level of its group than the camera draws: a shadow view may take it
    if (!member && (!c.own || (F(kFFlags) & kShadowGroups) == 0u || r.group_level <= F(F(kFGroupsAt) + r.group * kGroupWords))) return;
    if (gfade == 0.0) gfade = hfade;
    float h0;
    Pick pick = default_pick();
    bool first = (r0.flags & kPickable) != 0u && hlod_shows(r0.cell, (r0.flags & kProxy) != 0u, h0);
    if (first) pick = picked(k, r0);
    else if (r.lod < F(kFTableWords)) pick.lod = select_lod(r.lod, false, 0.0, size_of(r));
    c.lod = pick.lod;
    c.flags = first ? r0.flags : r.flags;
    c.table = first ? r0.lod : r.lod; c.reach2 = first ? r0.reach2 : r.reach2; c.lo = first ? r0.lo : r.lo; c.hi = first ? r0.hi : r.hi;
    c.levels = c.table < F(kFTableWords) ? clamp(T(c.table), 1u, kMaxLevels) : 1u;
    if (gfade != 0.0) { pick.other = kNone; pick.fade = abs(gfade); }
    bool fading = pick.other != kNone || gfade != 0.0;
    uint positions = F(kFShWords) * 32u, fades = F(kFShFadeAt);
    bool any = false, impostor = false;
    if (member && part_shows(r, pick, pick.lod)) {
        uint w0 = table_word(r.shadow_table, r.levels, 2u, pick.lod, 0u);
        bool clip = fading || ((r.flags & kClipStatic) != 0u && (w0 & kPosImpostor) == 0u);
        uint w = clip ? table_word(r.shadow_table, r.levels, 2u, pick.lod, 1u) : w0;
        any = w != kNone;
        impostor = any && (w & kPosImpostor) != 0u;
        if (any && (w & kPosIndex) < positions) { d.x = w & kPosIndex; gCullWork.Store((fades + d.x) * 4u, asuint(gfade != 0.0 ? gfade : fading ? pick.fade : 0.0)); }
    }
    if (member && pick.other != kNone && part_shows(r, pick, pick.other)) {
        uint w = table_word(r.shadow_table, r.levels, 2u, pick.other, 1u);
        uint pos = w != kNone ? (w & kPosIndex) + ((w & kPosSecond) != 0u ? 1u : 0u) : kNone;
        any = any || w != kNone;
        impostor = impostor || (w != kNone && (w & kPosImpostor) != 0u);
        if (pos < positions) { d.y = pos; gCullWork.Store((fades + pos) * 4u, asuint(-pick.fade)); }
    }
    if (!any && !c.own) return;
    c.drawn = any;
    e.w = r.shadow_table | ((r.flags & kClipStatic) != 0u ? kTableClips : 0u);
    uint views = gpu_views();
    for (uint v = 0u; v < views; ++v) {
        uint at = F(kFViewsAt) + v * kViewWords, level = kViewCamera;
        if (!any) { level = view_level(at, r, c); if (level == kViewNothing) continue; }
        bool receivers = false;
        if (!view_hits(at, r, impostor, receivers)) { if (receivers) ++d.w; continue; }
        if (any) level = view_level(at, r, c);
        if (level == kViewNothing || (level != kViewCamera && table_word(r.shadow_table, r.levels, 2u, level - 1u, 0u) == kNone)) continue;
        d.z |= 1u << v;
        e[v / 6u] |= level << ((v % 6u) * 5u);
    }
}
// What a shadow view draws of a slot; the position of a mesh level it draws alone.
uint decided_level(uint slot, uint view) { return (W(F(kFDecideAt) + slot * kDecideWords + kDecideLevels + view / 6u) >> ((view % 6u) * 5u)) & 31u; }  // source: own, manual 15 "The level a shadow view draws"
uint alone_position(uint slot, uint level) {
    // source: own, manual 15 "The level a shadow view draws"
    uint table = W(F(kFDecideAt) + slot * kDecideWords + kDecideTable), at = (table & ~kTableClips) + level * 2u, w = gCullPlaces.Load(at * 4u);
    if ((table & kTableClips) != 0u && (w & kPosImpostor) == 0u) w = gCullPlaces.Load(at * 4u + 4u);
    return w == kNone ? kNone : w & kPosIndex;
}

// Per slot its camera and shadow decisions: positions, views, counts, and its renderer's mark at its primitive 0.
// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(64, 1, 1)]
void csDecide(uint3 id : SV_DispatchThreadID) {
    uint slot = id.x, slots = F(kFSlots);
    if (slot >= slots) return;
    Rec r = record(slot);
    uint p0 = r.part0 < slots ? r.part0 : slot;
    Rec r0 = p0 == slot ? r : record(p0);
    Picked k;
    k.made = false; k.pick = default_pick();
    uint4 cam = uint4(kNone, kNone, kNone, 0u), sh = uint4(kNone, kNone, 0u, 0u), levels = uint4(0u, 0u, 0u, 0u);
    camera_decide(slot, r, r0, p0, k, cam);
    shadow_decide(slot, r, r0, k, sh, levels);
    uint at = (F(kFDecideAt) + slot * kDecideWords) * 4u;
    gCullWork.Store4(at, cam);
    gCullWork.Store4(at + 16u, sh);
    gCullWork.Store4(at + 32u, levels);
}

// The bits: one word per thread from its positions' owners' decisions (an owner's run of positions reads its decision once), and per group its popcount.
groupshared uint gSums[128];
// source: own, manual 15 "Cull stage"
uint word_bits(uint w) {
    uint cam_words = F(kFCamWords), sh_words = F(kFShWords), slots = F(kFSlots), decide = F(kFDecideAt);
    uint owners, local, view = 0u, at = 0u;
    if (w < cam_words) {
        if ((F(kFFlags) & kGpuCamera) == 0u) return 0u;
        owners = F(kFCamOwnerAt); local = w;
    } else {
        if (sh_words == 0u || (F(kFFlags) & kGpuShadows) == 0u) return 0u;
        view = (w - cam_words) / sh_words; local = w - cam_words - view * sh_words; owners = F(kFShOwnerAt); at = 4u;
    }
    if (owners + local * 32u + 32u > F(kFBufferWords)) return 0u;
    uint bits = 0u, last = kNone;
    uint4 d = uint4(kNone, kNone, kNone, 0u);
    for (uint j = 0u; j < 8u; ++j) {
        uint4 o4 = gCullTables.Load4((owners + local * 32u + j * 4u) * 4u);
        for (uint b = 0u; b < 4u; ++b) {
            uint s = o4[b] & kVisibleIndex, q = local * 32u + j * 4u + b;
            if (s >= slots) continue;
            if (s != last) {
                d = gCullWork.Load4((decide + s * kDecideWords + at) * 4u);
                uint level = at != 0u && ((d.z >> view) & 1u) != 0u ? decided_level(s, view) : kViewCamera;
                if (level != kViewCamera) { d.x = alone_position(s, level - 1u); d.y = kNone; }
                last = s;
            }
            bool hit = at == 0u ? d.x == q || d.y == q || d.z == q : ((d.z >> view) & 1u) != 0u && (d.x == q || d.y == q);
            if (hit) bits |= 1u << (j * 4u + b);
        }
    }
    return bits;
}

// Pairwise sum (source: own, manual 15 "Cull stage")
uint reduce_group(uint tid, uint value) {
    gSums[tid] = value;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 64u; step > 0u; step >>= 1u) {
        if (tid < step) gSums[tid] += gSums[tid + step];
        GroupMemoryBarrierWithGroupSync();
    }
    return gSums[0];
}

// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(128, 1, 1)]
void csGather(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint w = gid.x * 128u + tid.x, total = F(kFTotalWords), bits = 0u;
    if (w < total) { bits = word_bits(w); gCullWork.Store(w * 4u, bits); }
    uint sum = reduce_group(tid.x, countbits(bits));
    if (tid.x == 0u && gid.x < F(kFBlocks)) gCullWork.Store((F(kFBlockAt) + gid.x) * 4u, sum);
}

// The counts: per group of 1024 slots a column per thread in shared memory, summed per count into the group's row; the marks are cleared for the next frame.
static const uint kTallyStride = 65u;
groupshared uint gTally[kTallyWords * kTallyStride];

// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(64, 1, 1)]
void csTally(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint slots = F(kFSlots), decide = F(kFDecideAt), counted = F(kFCountedAt), t = tid.x;
    for (uint i = 0u; i < kTallyWords; ++i) gTally[i * kTallyStride + t] = 0u;
    for (uint k = 0u; k < 16u; ++k) {
        uint s = gid.x * 1024u + k * 64u + t;
        if (s >= slots) break;
        uint own = W(decide + s * kDecideWords + 3u), mark = W(counted + s);
        gTally[kStatHlod * kTallyStride + t] += own & kTallyHlod;
        gTally[kStatBox * kTallyStride + t] += (own & kTallyBox) >> 1u;
        gTally[kStatImpostors * kTallyStride + t] += (own >> 2u) & 3u;
        gTally[kStatPortals * kTallyStride + t] += (own & kTallyPortal) >> 4u;
        gTally[kStatReceivers * kTallyStride + t] += W(decide + s * kDecideWords + 7u);
        if (mark != 0u) {
            gTally[kStatVisible * kTallyStride + t] += 1u;
            gTally[kStatFading * kTallyStride + t] += (mark >> 1u) & 1u;
            gTally[kStatDrawn * kTallyStride + t] += (mark >> 2u) & 1u;
            gTally[(kStatHistogram + min(mark >> 8u, 16u)) * kTallyStride + t] += 1u;
            gCullWork.Store((counted + s) * 4u, 0u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (t >= kTallyWords) return;
    uint sum = 0u;
    for (uint c = 0u; c < 64u; ++c) sum += gTally[t * kTallyStride + c];
    gCullWork.Store((F(kFTallyAt) + gid.x * kTallyWords + t) * 4u, sum);
}

// gSums becomes the exclusive scan of its 128 values; returns their sum
// source: harris2007, own, manual 15 "Cull stage"
uint scan_group(uint tid, uint value) {
    gSums[tid] = value;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1u; step < 128u; step <<= 1u) {
        uint add = tid >= step ? gSums[tid - step] : 0u;
        GroupMemoryBarrierWithGroupSync();
        gSums[tid] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    uint total = gSums[127];
    uint inclusive = gSums[tid];
    GroupMemoryBarrierWithGroupSync();
    gSums[tid] = inclusive - value;
    GroupMemoryBarrierWithGroupSync();
    return total;
}

// The ordered compaction: the gather's popcount per block of 128 words, an exclusive scan of the blocks, then of the words.
// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(128, 1, 1)]
void csBlocks(uint3 tid : SV_GroupThreadID) {
    uint blocks = min(F(kFBlocks), kMostScanned), at = F(kFBlockAt), carry = 0u;
    for (uint first = 0u; first < blocks; first += 128u) {
        uint i = first + tid.x;
        uint value = i < blocks ? W(at + i) : 0u;
        uint sum = scan_group(tid.x, value);
        if (i < blocks) gCullWork.Store((at + i) * 4u, carry + gSums[tid.x]);
        carry += sum;
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u) gCullWork.Store((at + blocks) * 4u, carry);
}

// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(128, 1, 1)]
void csApply(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint total = F(kFTotalWords), w = gid.x * 128u + tid.x;
    uint count = w < total ? countbits(W(w)) : 0u;
    scan_group(tid.x, count);
    uint running = W(F(kFBlockAt) + min(gid.x, F(kFBlocks))) + gSums[tid.x];
    uint prefix = F(kFPrefixAt);
    if (w < total) gCullWork.Store((prefix + w) * 4u, running);
    if (w + 1u == total) gCullWork.Store((prefix + total) * 4u, running + count);
}

// a key's place: its info words, its segment's first word and its list's first entry
// source: own, manual 15 "Cull stage"
bool key_place(uint i, out uint info, out uint segment, out uint list) {
    uint cam_keys = F(kFCamKeys), sh_keys = F(kFShKeys), views = gpu_views();
    if (i < cam_keys) { info = F(kFCamKeyAt) + i * kKeyWords; segment = 0u; list = F(kFCamListBase); }
    else {
        uint v = (i - cam_keys) / max(sh_keys, 1u), k = (i - cam_keys) - v * sh_keys;
        if (v >= views) { info = 0u; segment = 0u; list = 0u; return false; }
        info = F(kFShKeyAt) + k * kKeyWords; segment = F(kFCamWords) + v * F(kFShWords); list = F(kFShListBase) + v * F(kFShEntries);
    }
    return info + kKeyWords <= F(kFBufferWords);
}

// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(64, 1, 1)]
void csScatter(uint3 id : SV_DispatchThreadID) {
    uint w = id.x, total = F(kFTotalWords);
    if (w >= total) return;
    uint bits = W(w);
    if (bits == 0u) return;
    uint cam_words = F(kFCamWords), sh_words = F(kFShWords), cam_keys = F(kFCamKeys);
    uint local, owners, starts, fades, view_bits, key, view = kNone;
    if (w < cam_words) { local = w; owners = F(kFCamOwnerAt); starts = F(kFCamStartAt); fades = F(kFCamFadeAt); view_bits = F(kFEntryBits); key = 0u; }
    else {
        uint v = sh_words != 0u ? (w - cam_words) / sh_words : 0u;
        local = w - cam_words - v * sh_words; owners = F(kFShOwnerAt); starts = F(kFShStartAt); fades = F(kFShFadeAt);
        view_bits = kVisibleNoMotion | kVisibleNoProbe; key = cam_keys + v * F(kFShKeys); view = v;
    }
    if (starts + local >= F(kFBufferWords)) return;
    uint own = T(starts + local);
    if (own == kNone) return;
    key += own;
    uint info, segment, list;
    if (!key_place(key, info, segment, list)) return;
    uint start = T(info);
    if (start > local) return;
    uint prefix = F(kFPrefixAt), rank = W(prefix + w) - W(prefix + segment + start);
    uint first = list + T(info + 3u) + rank, end = F(kFListEnd);
    uint record_step = F(kFRecordStep), first_slot = F(kFFirstSlot);
    // Windows start with records, with a list base per draw key after the frame header.
    if (record_step == 0u) {
        uint base = F(kFHeader + key);
        if (base == kNone) return;
        first = base + rank;
    }
    while (bits != 0u) {
        uint b = firstbitlow(bits);
        bits &= bits - 1u;
        uint p = local * 32u + b;
        if (first >= end || owners + p >= F(kFBufferWords)) return;
        uint entry = T(owners + p) | view_bits;
        uint slot = entry & kVisibleIndex;
        if (slot - first_slot >= F(kFSlots)) { ++first; continue; }
        uint step = record_step + (slot - first_slot) * 15u;
        // a level drawn alone does not fade, whatever the camera's entry of its position does
        bool alone = false;
        if (view != kNone) alone = decided_level(slot, view) != kViewCamera;
        gCullLists.Store2(first * 8u, uint2((entry & ~kVisibleIndex) | step, alone ? 0u : W(fades + p)));
        ++first;
    }
}

// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(64, 1, 1)]
void csArgs(uint3 id : SV_DispatchThreadID) {
    uint i = id.x, keys = F(kFCamKeys) + gpu_views() * F(kFShKeys);
    if (i >= keys) return;
    uint info, segment, list;
    uint4 args = uint4(0u, 0u, 0u, 0u);
    if (key_place(i, info, segment, list)) {
        uint start = T(info), words = T(info + 1u), prefix = F(kFPrefixAt);
        if (segment + start + words <= F(kFTotalWords)) args = uint4(T(info + 2u), W(prefix + segment + start + words) - W(prefix + segment + start), 0u, 0u);
    }
    gCullArgs.Store4(i * 20u, args);
    gCullArgs.Store(i * 20u + 16u, 0u);
}

// The draw runs (manual 15): per run one group writes its keys' draws that list instances in key order, zero records after them, then its count.
static const uint kRunHeaderWords = 4u, kRunWords = 2u, kRunEntryWords = 5u, kDrawRecordBytes = 32u;
// source: own, manual 15 "Cull stage"
uint DK(uint i) { return gCullDrawKeys.Load(i * 4u); }

// source: own, manual 15 "Cull stage"
[shader("compute")]
[numthreads(128, 1, 1)]
void csDraws(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint runs = DK(0u), entries = DK(1u), records = DK(2u), ranges = DK(3u);
    if (gid.x >= runs) return;
    uint first = DK(kRunHeaderWords + gid.x * kRunWords), count = min(DK(kRunHeaderWords + gid.x * kRunWords + 1u), kMostScanned);
    uint keys = F(kFCamKeys) + gpu_views() * F(kFShKeys);
    uint written = 0u;
    for (uint chunk = 0u; chunk < count; chunk += 128u) {
        uint k = chunk + tid.x, at = entries + (first + k) * kRunEntryWords;
        uint arg = k < count ? DK(at) : kNone;
        uint2 drawn = arg < keys ? gCullArgs.Load2(arg * 20u) : uint2(0u, 0u);
        uint visible = drawn.y != 0u && drawn.x != 0u ? 1u : 0u;
        uint sum = scan_group(tid.x, visible);
        if (visible != 0u) {
            uint base = DK(at + 3u);
            uint slot = (first + written + gSums[tid.x]) * kDrawRecordBytes;
            gCullDraws.Store4(slot, uint4(base, drawn.x, drawn.y, DK(at + 1u)));
            gCullDraws.Store4(slot + 16u, uint4(DK(at + 2u), base, DK(at + 4u), 0u));
        }
        written += sum;
        GroupMemoryBarrierWithGroupSync();
    }
    for (uint z = written + tid.x; z < count; z += 128u) {
        gCullDraws.Store4((first + z) * kDrawRecordBytes, uint4(0u, 0u, 0u, 0u));
        gCullDraws.Store4((first + z) * kDrawRecordBytes + 16u, uint4(0u, 0u, 0u, 0u));
    }
    if (tid.x == 0u && first + count <= records) gCullDraws.Store2(ranges + gid.x * 8u, uint2(first, written));
}
