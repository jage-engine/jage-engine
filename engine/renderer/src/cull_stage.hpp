// source: boost2013, eastlake2026, own, manual 15 "Cull stage"
#pragma once
// The cull stage's records and expressions: the CPU stage runs these, cull_stage.slang the same operations in the same order.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/renderer/renderer.hpp"
#include "slot_marks.hpp"
#include "local_shadows.hpp"

namespace jage::renderer::cull {

inline constexpr std::uint32_t kNone = 0xFFFFFFFFu;
// a position table word: the candidate's bit in its view's segment, a second bit after it, an impostor level
inline constexpr std::uint32_t kPosSecond = 0x80000000u, kPosImpostor = 0x40000000u, kPosIndex = 0x3FFFFFFFu;
inline constexpr std::uint32_t kMaxLevels = 16;
inline constexpr std::uint32_t kMaxViews = 16;
constexpr std::uint64_t store_slot_bytes(std::uint32_t shadow_views) noexcept {
    return sizeof(GpuInstance) + (1ull + 2ull * shadow_views) * 2 * 8;
}
inline constexpr std::uint32_t kMaxEdges = 8;

enum RecordFlag : std::uint32_t {
    kLive = 1u << 0, kSphere = 1u << 1, kCamera = 1u << 2, kCpuList = 1u << 3, kCaster = 1u << 4, kProxy = 1u << 5,
    kAnimate = 1u << 6, kPickable = 1u << 7, kImpostor = 1u << 8, kBox = 1u << 9, kClipStatic = 1u << 10, kDrawn = 1u << 11, kPartZero = 1u << 12,
    kMoving = 1u << 13,  // a caster that changed lately: a spot or point light draws it in its moving layer
    kKeepLevel = 1u << 16,
    kNoCover = 1u << 14, kCoverOnly = 1u << 15,  // a caster the map from above leaves out; one no light's view takes
    kSunUnknown = 1u << 17, kResidentOnly = 1u << 18,
};

// One per store slot, 96 bytes, std430 and HLSL alike (only 32-bit members, 16-byte rows).
struct Record {
    float centre[3]; float radius;            // the mesh's bounding sphere in the world (kSphere)
    float lo[3]; std::uint32_t flags;         // the world box
    float hi[3]; std::uint32_t layers;
    float reach2; std::uint32_t lod;          // the squared radius of the mesh's sphere over the renderer's bias; the word of its own mesh's LOD table
    float fade_width; float impostor_fraction;
    std::uint32_t part0, group;               // its renderer's primitive 0 slot, dense LOD group
    std::uint16_t group_level, levels;        // its level in the group, the levels of its position tables (one word)
    std::uint32_t cell;                       // far-field cell
    std::uint32_t camera_table, shadow_table, animate, room;  // position tables (levels x 3, levels x 2 words), CPU pick index, its cell of the portal walk
};
static_assert(sizeof(Record) == 96, "cull record layout");

// The frame words (a header, then cells, groups, CPU picks and shadow views); offsets of the tables and the work buffer.
enum FrameWord : std::uint32_t {
    kFPlanes = 0, kFEye = 24, kFTan2 = 27, kFOrtho2 = 28, kFFlags = 29, kFLayers = 30, kFEntryBits = 31,
    kFRecordStep = 32, kFFirstSlot = 33, kFSlots = 34, kFCells = 35, kFGroups = 36, kFAnimates = 37, kFViews = 38, kFCamWords = 39,
    kFShWords = 40, kFCamListBase = 41, kFShListBase = 42, kFCamKeys = 43, kFShKeys = 44, kFTotalWords = 45, kFBlocks = 46, kFZero = 47,
    kFCellsAt = 48, kFGroupsAt = 49, kFAnimatesAt = 50, kFViewsAt = 51,
    kFCamOwnerAt = 52, kFShOwnerAt = 53, kFCamStartAt = 54, kFShStartAt = 55, kFCamKeyAt = 56, kFShKeyAt = 57,
    kFPrefixAt = 58, kFBlockAt = 59, kFCamFadeAt = 60, kFShFadeAt = 61, kFTableWords = 62, kFDecideAt = 63, kFCountedAt = 64, kFTallyAt = 66,
    kFListEnd = 67, kFCamEntries = 68, kFShEntries = 69, kFBufferWords = 70, kFRooms = 65, kFRoomsAt = 71,
    kFLevelEye = 72,  // the eye the levels are measured from (Renderer::level_eye)
    kFImpostorScale = 75,  // impostor_lod_scale
    kFGroupInfoAt = 76,  // the groups' own words in the device's tables
    kFGroupBias2 = 77,   // 4 to the LOD groups' bias
    kFError2 = 78, kFHeader = 80,
};
enum FrameFlag : std::uint32_t { kOrtho = 1, kFrustum = 2, kCrossFade = 4, kImpostorCrossFade = 8, kGpuCamera = 16, kGpuShadows = 32, kShadowLevels = 64, kShadowGroups = 128 };
// a shadow view: planes, anchor, filter reach, the receivers' frame and outline (unit edge normals)
enum ViewWord : std::uint32_t { kVPlanes = 0, kVAnchor = 24, kVMargin = 27, kVRight = 28, kVReceivers = 31, kVUp = 32, kVFar = 35, kVDir = 36, kVEdges = 39, kVHull = 40, kVEdge = 44, kVLayer = 80, kVImpostor = 81, kVLines2 = 82, kVPoint = 83, kVLight = 84, kViewWords = 88 };
// kVLayer: 0 every caster, 1 the casters at rest, 2 the moving and drawn ones (a spot or point light's two layers), 3 the map from above
// kVLines2: the squared half height 1080 of the view's texels span (0: the camera's levels), with kVPoint per metre from kVLight
inline constexpr std::uint32_t kOverheadLayer = 3;
inline constexpr std::uint32_t kCellWords = 2, kGroupWords = 4, kAnimateWords = 4;
// a group's own words: half its world size, its point, its level count and the screen heights of all but its last level
enum GroupInfo : std::uint32_t { kGHalf = 0, kGPoint = 1, kGLevels = 4, kGHeights = 5, kGroupInfoWords = 12 };
inline constexpr std::uint32_t kGroupLevels = 8, kGroupCasters = 8;  // the levels a shadow view picks among; the bit of level 0's casters in a group's fourth frame word
// the portal walk's cells (manual 15, "Cells and portals"): per cell its state and four planes through the eye and its aperture rectangle
inline constexpr std::uint32_t kRoomWords = 17, kRoomHidden = 0, kRoomWhole = 1, kRoomThrough = 2;
inline constexpr std::uint32_t kRoomNone = 0xFFFFFFFFu, kRoomOutside = 0xFFFFFFFEu;  // a box across a cell's border; a box in no cell
inline constexpr std::uint32_t kCellSources = 0, kCellFading = 1, kCellProxy = 2;
inline constexpr std::uint32_t kKeyWords = 4;  // per key: start word, words, index count, 0
// the GPU stage's counts (cull_stage.slang): culled cells and boxes, impostors, renderers drawn, fading and Drawn, receivers that cull, LODs
enum Stat : std::uint32_t { kStatHlod = 0, kStatBox = 1, kStatImpostors = 2, kStatVisible = 3, kStatFading = 4, kStatDrawn = 5, kStatReceivers = 6, kStatPortals = 7, kStatHistogram = 8 };
// the GPU stage's words per slot decision, per group of 1024 slots' counts, words per block of the scan
inline constexpr std::uint32_t kDecideWords = 12, kTallyWords = 28, kBlockWords = 128;
// a key's draw kinds for the counts the GPU stage reads back: impostor, far-field proxy, depth-only shadow, a shadow view whose tile the atlas keeps
inline constexpr std::uint32_t kKeyImpostor = 1, kKeyHlod = 2, kKeyDepth = 4;
// the late counts: the decisions', the LOD histogram, then the arguments' sums
enum LateCount : std::uint32_t { kLateTriangles = 24, kLateVertices = 25, kLateCasters = 26, kLateShadowTriangles = 27, kLateImpostorDraws = 28, kLateHlodDraws = 29,
                                 kLateHlodTriangles = 30, kLateImpostorShadowDraws = 31, kLateHlodShadowDraws = 32, kLateDepthDraws = 33, kLateRunDraws = 34, kLatePortals = 35, kLateCounts = 36 };
// the draw runs' table (cull_stage.slang csDraws): a header of four words, then per run its first entry and entries, then the entries
inline constexpr std::uint32_t kRunHeaderWords = 4, kRunWords = 2, kRunEntryWords = 5;
inline constexpr std::uint32_t kMinRunKeys = 2, kMaxRunKeys = 16384;  // a run's keys; one group compacts the most in 128 steps

[[nodiscard]] inline float fw(const std::uint32_t* w, std::uint32_t i) noexcept { return std::bit_cast<float>(w[i]); }

[[nodiscard]] inline bool sphere_outside(const std::uint32_t* planes, float x, float y, float z, float r) noexcept {
    for (std::uint32_t k = 0; k < 6; ++k) {
        const float p0 = fw(planes, k * 4), p1 = fw(planes, k * 4 + 1), p2 = fw(planes, k * 4 + 2), p3 = fw(planes, k * 4 + 3);
        if (((p0 * x + p1 * y) + p2 * z) + p3 < -r) return true;
    }
    return false;
}
[[nodiscard]] inline bool box_outside(const std::uint32_t* planes, const float lo[3], const float hi[3]) noexcept {
    for (std::uint32_t k = 0; k < 6; ++k) {
        const float p0 = fw(planes, k * 4), p1 = fw(planes, k * 4 + 1), p2 = fw(planes, k * 4 + 2), p3 = fw(planes, k * 4 + 3);
        const float x = p0 >= 0 ? hi[0] : lo[0], y = p1 >= 0 ? hi[1] : lo[1], z = p2 >= 0 ? hi[2] : lo[2];
        if (((p0 * x + p1 * y) + p2 * z) + p3 < 0) return true;
    }
    return false;
}
// A slot's portal cell (manual 15, "Cells and portals"): across a border always drawn, a hidden cell never, one seen through an aperture inside its four planes.
[[nodiscard]] inline bool room_shows(const std::uint32_t* frame, std::uint32_t room, const float lo[3], const float hi[3]) noexcept {
    if (room == kRoomNone || frame[kFRooms] == 0) return true;
    const std::uint32_t node = room == kRoomOutside ? frame[kFRooms] - 1 : room;
    if (node >= frame[kFRooms]) return true;
    const std::uint32_t at = frame[kFRoomsAt] + node * kRoomWords, state = frame[at];
    if (state == kRoomHidden) return false;
    if (state != kRoomThrough) return true;
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::uint32_t p = at + 1 + k * 4;
        const float p0 = fw(frame, p), p1 = fw(frame, p + 1), p2 = fw(frame, p + 2), p3 = fw(frame, p + 3);
        const float x = p0 >= 0 ? hi[0] : lo[0], y = p1 >= 0 ? hi[1] : lo[1], z = p2 >= 0 ? hi[2] : lo[2];
        if (((p0 * x + p1 * y) + p2 * z) + p3 < 0) return false;
    }
    return true;
}
// the projected size reaches screen fraction x: reach^2 >= x^2 * distance^2 * tan^2 (orthographic: reach^2 >= x^2 * size^2); the frame's tan^2 and size^2 hold mesh_lod_scale
[[nodiscard]] inline bool reaches(float x, float a, float b) noexcept { return x <= 0 || a >= (x * x) * b; }

struct Size { float a = 0, b = 0; };
// Levels that switch at once are measured from the held eye, a fade band from the camera's own.
[[nodiscard]] inline bool fades_over_distance(const std::uint32_t* frame, const Record& r) noexcept { return (frame[kFFlags] & kCrossFade) != 0 && r.fade_width > 0; }
[[nodiscard]] inline float level_error2(const std::uint32_t* frame, std::uint32_t flags) noexcept {
    return (flags & kKeepLevel) != 0 ? 1.0f : std::max(fw(frame, kFError2), 1.0f);
}
[[nodiscard]] inline Size size_of(const std::uint32_t* frame, const Record& r) noexcept {
    const float error2 = level_error2(frame, r.flags);
    if ((frame[kFFlags] & kOrtho) != 0) return {r.reach2, fw(frame, kFOrtho2) * error2};
    const std::uint32_t eye = fades_over_distance(frame, r) ? kFEye : kFLevelEye;
    const float dx = r.centre[0] - fw(frame, eye), dy = r.centre[1] - fw(frame, eye + 1), dz = r.centre[2] - fw(frame, eye + 2);
    const float d2 = std::max((dx * dx + dy * dy) + dz * dz, 0.000001f);
    return {r.reach2, (d2 * fw(frame, kFTan2)) * error2};
}

// a mesh's LOD table: its level count, then each level's screen fraction; an impostor takes over below its own, whatever level draws there
[[nodiscard]] inline std::uint32_t select_lod(const std::uint32_t* lods, bool impostor, float impostor_fraction, Size s) noexcept {
    const std::uint32_t m = std::min(lods[0], kMaxLevels);
    if (m == 0 || (m <= 1 && !impostor)) return 0;
    if (impostor && !reaches(impostor_fraction, s.a, s.b)) return m;
    for (std::uint32_t i = 0; i + 1 < m; ++i) if (reaches(fw(lods, 2 + i), s.a, s.b)) return i;
    return m - 1;
}

// The denominator of size_of for a mesh picked before the cull records exist.
struct MeshProjection {
    schema::Vec3 eye;
    float scale2;
    bool ortho;
    MeshProjection(const Camera& camera, schema::Vec3 from, float scale) noexcept : eye(from), ortho(camera.orthographic) {
        const float span = ortho ? camera.ortho_size : static_cast<float>(core::detmath::tan(static_cast<double>(camera.fov * 3.14159265f / 180 / 2)));
        const float unit = span * (1.0f / scale);
        scale2 = unit * unit;
    }
    [[nodiscard]] float span2(schema::Vec3 c) const noexcept {
        if (ortho) return scale2;
        const float dx = c.x - eye.x, dy = c.y - eye.y, dz = c.z - eye.z;
        return std::max((dx * dx + dy * dy) + dz * dz, 0.000001f) * scale2;
    }
};

[[nodiscard]] inline std::uint32_t mesh_level(const GpuMesh& mesh, const Mat4& world, float bias, float span2, unsigned step, float impostor = 0) noexcept {
    std::uint32_t table[1 + kMaxLevels] = {static_cast<std::uint32_t>(std::min<std::size_t>(mesh.lods.size(), kMaxLevels))};
    for (std::uint32_t i = 0; i < table[0]; ++i) table[1 + i] = std::bit_cast<std::uint32_t>(mesh.lods[i].screen_fraction);
    const float reach = mesh.bounds_radius * max_scale(world) * static_cast<float>(core::detmath::pow(2.0, static_cast<double>(bias)));
    if (step != 0 && bias <= 0) {
        const float error = level_error(step);
        span2 *= error * error;
    }
    return select_lod(table, impostor > 0, impostor, {reach * reach, span2});
}

[[nodiscard]] inline bool hlod_shows(const std::uint32_t* frame, std::uint32_t cell, bool proxy, float& fade) noexcept {
    fade = 0;
    if (cell >= frame[kFCells]) return true;
    const std::uint32_t at = frame[kFCellsAt] + cell * kCellWords, state = frame[at];
    if (state == kCellProxy) return proxy;
    if (state == kCellFading) { fade = proxy ? -fw(frame, at + 1) : fw(frame, at + 1); return true; }
    return !proxy;
}
// a group whose range cell is out: no level of it draws (manual 15, "Range cells")
[[nodiscard]] inline bool group_out(const std::uint32_t* frame, std::uint32_t group) noexcept {
    if (group >= frame[kFGroups]) return false;
    const std::uint32_t at = frame[kFGroupsAt] + group * kGroupWords;
    return frame[at + 3] != 0 && frame[at] == kNone;
}
[[nodiscard]] inline bool group_member(const std::uint32_t* frame, std::uint32_t group, std::uint32_t level, float& fade) noexcept {
    fade = 0;
    if (group >= frame[kFGroups]) return true;
    const std::uint32_t at = frame[kFGroupsAt] + group * kGroupWords;
    if (frame[at + 3] == 0) return true;
    if (level == frame[at]) { fade = frame[at + 1] != kNone ? fw(frame, at + 2) : 0.0f; return true; }
    if (level == frame[at + 1]) { fade = -fw(frame, at + 2); return true; }
    return false;
}

struct Pick { std::uint32_t lod = 0, other = kNone; float fade = 1; std::uint32_t levels = 0; };
// A binary fraction with steps smaller than half an 8-bit coverage interval.
inline constexpr std::uint32_t kFadeSteps = 1u << 9;
[[nodiscard]] inline float band_fade(float low, float zone, Size s) noexcept {
    const float d = zone - low;
    constexpr float step = 1.0f / static_cast<float>(kFadeSteps);
    std::uint32_t lo = 1, hi = kFadeSteps - 1;
    while (lo < hi) {
        const std::uint32_t mid = (lo + hi + 1) / 2;
        if (reaches(low + (static_cast<float>(mid) * step) * d, s.a, s.b)) lo = mid; else hi = mid - 1;
    }
    return static_cast<float>(lo) * step;
}
// The LOD pick of a renderer from its primitive 0's record; a CPU pick (Animate Cross-fading) comes from the frame.
[[nodiscard]] inline Pick pick_of(const std::uint32_t* frame, const std::uint32_t* tables, const Record& r0) noexcept {
    Pick p;
    float hfade = 0;
    if ((r0.flags & kPickable) == 0 || !hlod_shows(frame, r0.cell, (r0.flags & kProxy) != 0, hfade)) return p;
    if ((r0.flags & kAnimate) != 0) {
        if (r0.animate >= frame[kFAnimates]) return p;
        const std::uint32_t at = frame[kFAnimatesAt] + r0.animate * kAnimateWords;
        if ((frame[at + 3] & 0x80000000u) == 0) return p;
        p.lod = frame[at]; p.other = frame[at + 1]; p.fade = fw(frame, at + 2); p.levels = frame[at + 3] & 0xFFFFu;
        return p;
    }
    if (r0.lod >= frame[kFTableWords]) return p;
    const std::uint32_t* lods = tables + r0.lod;
    const std::uint32_t m = std::min(lods[0], kMaxLevels);
    const bool impostor = (r0.flags & kImpostor) != 0;
    const Size s = size_of(frame, r0);
    p.levels = m;
    const float impostor_at = r0.impostor_fraction * fw(frame, kFImpostorScale);
    p.lod = select_lod(lods, impostor, impostor_at, s);
    const std::uint32_t total = m + (impostor ? 1u : 0u);
    if ((frame[kFFlags] & kCrossFade) == 0 || total <= 1) return p;
    if (r0.fade_width <= 0 || p.lod + 1 >= total) return p;
    const float next = p.lod + 1 < m ? fw(lods, 1 + p.lod + 1) : 0.0f;
    const bool to_impostor = impostor && impostor_at >= next;
    if (to_impostor && (frame[kFFlags] & kImpostorCrossFade) == 0) return p;
    const float low = to_impostor ? impostor_at : next;
    const float high = p.lod == 0 ? std::max(fw(lods, 1), low * 2) : fw(lods, 1 + p.lod);
    const float zone = low + std::clamp(r0.fade_width, 0.0f, 1.0f) * (high - low);
    if (!reaches(zone, s.a, s.b) && zone > low) { p.other = to_impostor ? m : p.lod + 1; p.fade = band_fade(low, zone, s); }
    return p;
}
// A shadow caster whose primitive 0 has no pick takes its own mesh's level, without an impostor.
[[nodiscard]] inline Pick shadow_pick(const std::uint32_t* frame, const std::uint32_t* tables, const Record& r, const Record& r0) noexcept {
    float hfade = 0;
    if ((r0.flags & kPickable) != 0 && hlod_shows(frame, r0.cell, (r0.flags & kProxy) != 0, hfade)) return pick_of(frame, tables, r0);
    Pick p;
    if (r.lod < frame[kFTableWords]) p.lod = select_lod(tables + r.lod, false, 0.0f, size_of(frame, r));
    return p;
}
[[nodiscard]] inline bool part_shows(const Record& r, const Pick& p, std::uint32_t level) noexcept { return (r.flags & kPartZero) != 0 || p.levels == 0 || level < p.levels; }
[[nodiscard]] inline std::uint32_t table_word(const std::uint32_t* frame, const std::uint32_t* tables, std::uint32_t table, std::uint32_t levels, std::uint32_t width, std::uint32_t level, std::uint32_t v) noexcept {
    if (level >= levels || table == kNone || table + levels * width > frame[kFTableWords]) return kNone;
    return tables[table + level * width + v];
}

struct Entry { std::uint32_t pos; float fade; };
struct CameraOut {
    std::uint32_t count = 0;
    Entry entries[3];
    bool visible = false, box_culled = false, hlod_culled = false, fading = false, portal_culled = false;
    std::uint32_t lod = 0, impostors = 0;
};
// The camera's decision for one slot: its frustum, layers, cell and group, then the entries of its pick.
inline void decide_camera(const std::uint32_t* frame, const std::uint32_t* tables, const Record* records, std::uint32_t slot, CameraOut& out) noexcept {
    out = CameraOut{};
    const Record& r = records[slot];
    if ((r.flags & kLive) == 0 || group_out(frame, r.group)) return;
    float hfade = 0;
    if (!hlod_shows(frame, r.cell, (r.flags & kProxy) != 0, hfade)) { out.hlod_culled = (r.flags & (kProxy | kPartZero)) == kPartZero; return; }
    if ((r.flags & kCamera) == 0 || (r.layers & frame[kFLayers]) == 0) return;
    if ((frame[kFFlags] & kFrustum) != 0) {
        if ((r.flags & kSphere) != 0 && sphere_outside(frame + kFPlanes, r.centre[0], r.centre[1], r.centre[2], r.radius)) return;
        if (box_outside(frame + kFPlanes, r.lo, r.hi)) { out.box_culled = true; return; }
    }
    if (!room_shows(frame, r.room, r.lo, r.hi)) { out.portal_culled = true; return; }
    float gfade = 0;
    if (!group_member(frame, r.group, r.group_level, gfade)) return;
    if (gfade == 0) gfade = hfade;
    const std::uint32_t p0 = r.part0 < frame[kFSlots] ? r.part0 : slot;
    Pick pick = pick_of(frame, tables, records[p0]);
    if (gfade != 0) { pick.other = kNone; pick.fade = gfade < 0 ? -gfade : gfade; }
    const bool fading = pick.other != kNone || gfade != 0;
    out.visible = true; out.lod = pick.lod; out.fading = fading;
    if (part_shows(r, pick, pick.lod)) {
        const std::uint32_t w = table_word(frame, tables, r.camera_table, r.levels, 3, pick.lod, fading ? 1u : 0u);
        if (w != kNone) { out.entries[out.count++] = {w & kPosIndex, gfade != 0 ? gfade : fading ? pick.fade : 0.0f}; if ((w & kPosImpostor) != 0) ++out.impostors; }
        const std::uint32_t o = table_word(frame, tables, r.camera_table, r.levels, 3, pick.lod, 2);
        if (o != kNone) out.entries[out.count++] = {o & kPosIndex, 0.0f};
    }
    if (pick.other != kNone && part_shows(r, pick, pick.other)) {
        const std::uint32_t w = table_word(frame, tables, r.camera_table, r.levels, 3, pick.other, 1);
        if (w != kNone) { out.entries[out.count++] = {(w & kPosIndex) + ((w & kPosSecond) != 0 ? 1u : 0u), -pick.fade}; if ((w & kPosImpostor) != 0) ++out.impostors; }
    }
}

// Whether the camera draws a slot at this position of a key: the key's level is one its pick takes.
[[nodiscard]] inline bool drawn_at(const std::uint32_t* frame, const std::uint32_t* tables, const Record* records, std::uint32_t slot, std::uint32_t pos) noexcept {
    CameraOut out;
    decide_camera(frame, tables, records, slot, out);
    return std::any_of(out.entries, out.entries + out.count, [&](const Entry& e) { return e.pos == pos; });
}

// Half the diagonal of a box over its distance from the eye, squared: 1 from inside, the size alone in an orthographic view.
[[nodiscard]] inline float view_size(const std::uint32_t* frame, const float* lo, const float* hi) noexcept {
    float half = 0, away = 0;
    for (std::uint32_t a = 0; a < 3; ++a) {
        const float h = (hi[a] - lo[a]) / 2, d = lo[a] + h - fw(frame, kFEye + a);
        half += h * h;
        away += d * d;
    }
    return (frame[kFFlags] & kOrtho) != 0 ? half : half / std::max({half, away, 1e-12f});
}

// How large the draws that wait for a program stand in the view: a frame looks at few instances, the draws take turns and keep their last size.
struct ViewSizes {
    static constexpr std::uint32_t kLooks = 2048;    // instances a frame looks at
    static constexpr std::uint32_t kMost = 2048;     // of one draw: beyond that its box, or every n-th when `thin`
    static constexpr std::uint32_t kFirst = 32;      // of a draw at its first turn, so that each has one soon
    static constexpr std::uint32_t kPicks = 512;     // of one draw whose level is asked, each as dear as kPickLooks looks
    static constexpr std::uint32_t kPickLooks = 4;
    struct Draw {
        std::uint32_t key = 0, count = 0;            // its key and how many instances it may draw
        const float* box = nullptr;                  // around all of them, low then high
        bool thin = false;                           // beyond kMost every n-th of them, not the box
        bool impostor = false;                       // the box says nothing: what stands near draws its mesh
    };
    struct Found { float size = 0, box = 0; std::uint32_t round = 0, frame = 0; };  // round 0: new, its first turn is to come
    std::vector<Found> found;                        // per key
    std::uint32_t tables = kNone, frames = 0, round = 0, looks = 0, picks = 0;
    bool left = false;                               // a draw of this round waits for the next frame

    // A frame's first question; `rebuilds` changes with what the keys mean.
    void begin(std::uint32_t rebuilds, std::size_t keys) {
        if (tables != rebuilds) { found.clear(); tables = rebuilds; }
        if (!left) ++round;
        ++frames;
        found.resize(keys);
        looks = picks = 0;
        left = false;
    }
    // `slot_at(i)` is the i-th instance's record, kNone for none; `drawn(i, slot)` whether this draw shows it, asked only of one that would count.
    template <class SlotAt, class Drawn>
    [[nodiscard]] float of(const Draw& d, const std::uint32_t* frame, const std::vector<Record>& records, const SlotAt& slot_at, const Drawn& drawn) {
        if (d.key >= found.size()) return 0;
        const float box = view_size(frame, d.box, d.box + 3);
        if (d.count > kMost && !d.thin) return box;
        Found& f = found[d.key];
        // what came into view, and what stands much nearer than at its turn, is new
        if (frames - f.frame > 1 || box > 2 * f.box) { f.round = 0; f.box = box; }
        if (f.round == 0 && !d.impostor) f.size = box;
        f.frame = frames;
        if (f.round == round) return std::min(f.size, box);
        const std::uint32_t most = f.round == 0 ? kFirst : kMost, step = std::max(1u, (d.count + most - 1) / most);
        if (looks != 0 && looks + d.count / step > kLooks) {
            left = true;
            return std::min(f.size, box);
        }
        f = {0, box, round, frames};
        const bool frustum = (frame[kFFlags] & kFrustum) != 0;
        std::uint32_t asked = 0;
        for (std::uint32_t i = step / 2; i < d.count; i += step) {
            ++looks;
            const std::uint32_t slot = slot_at(i);
            if (slot >= records.size()) continue;
            const Record& r = records[slot];
            const float size = view_size(frame, r.lo, r.hi);
            if (size <= f.size || (frustum && box_outside(frame + kFPlanes, r.lo, r.hi))) continue;
            if (asked < kPicks) {
                ++asked;
                if (!drawn(i, slot)) continue;
            }
            f.size = size;
        }
        picks += asked;
        looks += asked * kPickLooks;
        return f.size;
    }
};

// Whether the camera draws a record past its layers and frustum (its cell, group and pick aside).
[[nodiscard]] inline bool camera_sees(const std::uint32_t* frame, const Record& r) noexcept {
    if ((r.flags & (kLive | kCamera)) != (kLive | kCamera) || (r.layers & frame[kFLayers]) == 0) return false;
    if ((frame[kFFlags] & kFrustum) == 0) return true;
    if ((r.flags & kSphere) != 0 && sphere_outside(frame + kFPlanes, r.centre[0], r.centre[1], r.centre[2], r.radius)) return false;
    return !box_outside(frame + kFPlanes, r.lo, r.hi);
}

// A caster's box against a sun level's receivers: across the light against the outline's unit edge normals, along it against the far depth.
[[nodiscard]] inline bool reaches_receivers(const std::uint32_t* view, const float lo[3], const float hi[3], bool impostor) noexcept {
    const float margin = impostor ? fw(view, kVMargin) + fw(view, kVImpostor) : fw(view, kVMargin);  // only an impostor draws past its box
    float x0 = 3.4e38f, x1 = -3.4e38f, y0 = 3.4e38f, y1 = -3.4e38f, nearest = 3.4e38f;
    for (std::uint32_t k = 0; k < 8; ++k) {
        const float cx = (k & 1) != 0 ? hi[0] : lo[0], cy = (k & 2) != 0 ? hi[1] : lo[1], cz = (k & 4) != 0 ? hi[2] : lo[2];
        const float px = (cx * fw(view, kVRight) + cy * fw(view, kVRight + 1)) + cz * fw(view, kVRight + 2);
        const float py = (cx * fw(view, kVUp) + cy * fw(view, kVUp + 1)) + cz * fw(view, kVUp + 2);
        const float pz = (cx * fw(view, kVDir) + cy * fw(view, kVDir + 1)) + cz * fw(view, kVDir + 2);
        x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py); nearest = std::min(nearest, pz);
    }
    if (nearest - margin > fw(view, kVFar)) return false;
    const std::uint32_t edges = std::min(view[kVEdges], kMaxEdges);
    if (edges < 3) return true;
    if (x0 - margin > fw(view, kVHull + 1) || x1 + margin < fw(view, kVHull) || y0 - margin > fw(view, kVHull + 3) || y1 + margin < fw(view, kVHull + 2)) return false;
    for (std::uint32_t e = 0; e < edges; ++e) {
        const float ux = fw(view, kVEdge + e * 4), uy = fw(view, kVEdge + e * 4 + 1), base = fw(view, kVEdge + e * 4 + 2);
        const float lowest = std::min(std::min(ux * x0 + uy * y0, ux * x1 + uy * y0), std::min(ux * x0 + uy * y1, ux * x1 + uy * y1));
        if (lowest - margin > base) return false;
    }
    return true;
}
// Whether a caster record meets a shadow view, `impostor` when an entry of it draws one; `receiver_culled` when only the receivers turned it away.
[[nodiscard]] inline bool view_hits(const std::uint32_t* view, const Record& r, bool impostor, bool& receiver_culled) noexcept {
    const bool moving = (r.flags & (kMoving | kDrawn)) != 0;
    if ((view[kVLayer] == 1 && moving) || (view[kVLayer] == 2 && !moving) || (r.flags & (view[kVLayer] == kOverheadLayer ? kNoCover : kCoverOnly)) != 0) return false;
    const float ax = fw(view, kVAnchor), ay = fw(view, kVAnchor + 1), az = fw(view, kVAnchor + 2);
    if ((r.flags & kSphere) != 0 && sphere_outside(view + kVPlanes, r.centre[0] - ax, r.centre[1] - ay, r.centre[2] - az, r.radius)) return false;
    const float lo[3] = {r.lo[0] - ax, r.lo[1] - ay, r.lo[2] - az}, hi[3] = {r.hi[0] - ax, r.hi[1] - ay, r.hi[2] - az};
    if (box_outside(view + kVPlanes, lo, hi)) return false;
    if (view[kVReceivers] != 0 && !reaches_receivers(view, lo, hi, impostor)) { receiver_culled = true; return false; }
    return true;
}
// `own`: a shadow view may draw another level than the camera's; then `picked` is the record the mesh level comes from, `lod` the camera's.
struct ShadowOut {
    std::uint32_t count = 0;
    bool impostor = false, own = false;
    Entry entries[2];
    std::uint32_t lod = 0, levels = 1;
    const Record* picked = nullptr;
};
// A caster's entries at the camera's levels (its layers, LOD, group and cell as the camera's).
inline void decide_shadow_entries(const std::uint32_t* frame, const std::uint32_t* tables, const Record* records, std::uint32_t slot, ShadowOut& out) noexcept {
    out = ShadowOut{};
    const Record& r = records[slot];
    if (group_out(frame, r.group) || (r.layers & frame[kFLayers]) == 0) return;
    float hfade = 0, gfade = 0;
    if (!hlod_shows(frame, r.cell, (r.flags & kProxy) != 0, hfade)) return;
    const bool member = group_member(frame, r.group, r.group_level, gfade);
    out.own = (frame[kFFlags] & kShadowLevels) != 0 && hfade == 0 && (r.flags & (kProxy | kResidentOnly)) == 0;
    // a coarser level of its group than the camera draws: a shadow view may take it
    if (!member && (!out.own || (frame[kFFlags] & kShadowGroups) == 0 || r.group_level <= frame[frame[kFGroupsAt] + r.group * kGroupWords])) { out.own = false; return; }
    if (gfade == 0) gfade = hfade;
    const std::uint32_t p0 = r.part0 < frame[kFSlots] ? r.part0 : slot;
    Pick pick = shadow_pick(frame, tables, r, records[p0]);
    if (out.own) {
        float cell = 0;
        out.picked = (records[p0].flags & kPickable) != 0 && hlod_shows(frame, records[p0].cell, (records[p0].flags & kProxy) != 0, cell) ? &records[p0] : &r;
        out.lod = pick.lod;
        if (out.picked->lod < frame[kFTableWords]) out.levels = std::clamp(tables[out.picked->lod], 1u, kMaxLevels);
    }
    if (!member) return;
    if (gfade != 0) { pick.other = kNone; pick.fade = gfade < 0 ? -gfade : gfade; }
    const bool fading = pick.other != kNone || gfade != 0;
    if (part_shows(r, pick, pick.lod)) {
        const std::uint32_t w0 = table_word(frame, tables, r.shadow_table, r.levels, 2, pick.lod, 0);
        const bool clip = fading || ((r.flags & kClipStatic) != 0 && (w0 & kPosImpostor) == 0);
        const std::uint32_t w = clip ? table_word(frame, tables, r.shadow_table, r.levels, 2, pick.lod, 1) : w0;
        if (w != kNone) { out.entries[out.count++] = {w & kPosIndex, gfade != 0 ? gfade : fading ? pick.fade : 0.0f}; out.impostor = (w & kPosImpostor) != 0; }
    }
    if (pick.other != kNone && part_shows(r, pick, pick.other)) {
        const std::uint32_t w = table_word(frame, tables, r.shadow_table, r.levels, 2, pick.other, 1);
        if (w != kNone) { out.entries[out.count++] = {(w & kPosIndex) + ((w & kPosSecond) != 0 ? 1u : 0u), -pick.fade}; out.impostor = out.impostor || (w & kPosImpostor) != 0; }
    }
}

// What a shadow view draws of a caster: the camera's entries, 1 + L its mesh level L alone, or nothing.
inline constexpr std::uint32_t kViewCamera = 0, kViewNothing = kMaxLevels + 1;
// The squared half height 1080 of a view's texels span at a box; a light inside the box asks for the finest level.
[[nodiscard]] inline float view_lines2(const std::uint32_t* view, const float lo[3], const float hi[3]) noexcept {
    const float lines2 = fw(view, kVLines2);
    if (view[kVPoint] == 0) return lines2;
    const float ex = fw(view, kVLight), ey = fw(view, kVLight + 1), ez = fw(view, kVLight + 2);
    const float dx = std::max(std::max(lo[0] - ex, ex - hi[0]), 0.0f), dy = std::max(std::max(lo[1] - ey, ey - hi[1]), 0.0f), dz = std::max(std::max(lo[2] - ez, ez - hi[2]), 0.0f);
    return ((dx * dx + dy * dy) + dz * dz) * lines2;
}
// The level of a group a view draws alone: the coarsest one the camera's layers hold a caster of and whose height the group stays under in the view's texels; kNone where that is the camera's or finer, or the camera's casts nothing.
[[nodiscard]] inline std::uint32_t view_group_level(const std::uint32_t* frame, const std::uint32_t* infos, const std::uint32_t* view, std::uint32_t group, std::uint32_t candidate = kNone) noexcept {
    if ((frame[kFFlags] & kShadowGroups) == 0 || group >= frame[kFGroups]) return kNone;
    const std::uint32_t* w = frame + frame[kFGroupsAt] + group * kGroupWords;
    const std::uint32_t* info = infos + static_cast<std::size_t>(group) * kGroupInfoWords;
    const std::uint32_t levels = std::min(info[kGLevels], kGroupLevels), camera = candidate == kNone ? w[0] : candidate;
    if (camera >= levels || ((w[3] >> (kGroupCasters + camera)) & 1u) == 0) return kNone;
    const float half = fw(info, kGHalf), x = fw(info, kGPoint), y = fw(info, kGPoint + 1), z = fw(info, kGPoint + 2);
    const float lo[3] = {x - half, y - half, z - half}, hi[3] = {x + half, y + half, z + half};
    const Size s{(half * half) * fw(frame, kFGroupBias2), view_lines2(view, lo, hi) * level_error2(frame, w[3])};
    std::uint32_t level = 0;
    while (level + 1 < levels && !reaches(fw(info, kGHeights + level), s.a, s.b)) ++level;
    while (level > camera && ((w[3] >> (kGroupCasters + level)) & 1u) == 0) --level;
    return level > camera ? level : kNone;
}
// The level a view draws of a caster (manual 15, "The level a shadow view draws"): never finer than the camera's, never an impostor of its own.
[[nodiscard]] inline std::uint32_t view_level(const std::uint32_t* frame, const std::uint32_t* tables, const std::uint32_t* infos, const std::uint32_t* view, const Record& r, const ShadowOut& out) noexcept {
    if (!out.own || (view[kVLines2] & 0x7FFFFFFFu) == 0) return out.count != 0 ? kViewCamera : kViewNothing;
    const std::uint32_t group = view_group_level(frame, infos, view, r.group);
    bool alone = group != kNone;
    if (alone ? r.group_level != group : out.count == 0) return kViewNothing;
    std::uint32_t level = out.lod;
    if (level + 1 < out.levels) {
        const Record& q = *out.picked;
        const std::uint32_t own = shadow_mesh_level(level, out.levels, q.reach2, view_lines2(view, q.lo, q.hi) * level_error2(frame, q.flags), [&](std::uint32_t l) { return fw(tables, q.lod + 1 + l); });
        if (own > level) { level = own; alone = true; }
    }
    return alone ? 1 + std::min(level, out.levels - 1) : kViewCamera;
}
// The position of a mesh level drawn alone, its clip variant where the material clips by itself; kNone without one.
[[nodiscard]] inline std::uint32_t view_position(const std::uint32_t* frame, const std::uint32_t* tables, const Record& r, std::uint32_t level) noexcept {
    const std::uint32_t w0 = table_word(frame, tables, r.shadow_table, r.levels, 2, level, 0);
    const std::uint32_t w = (r.flags & kClipStatic) != 0 && (w0 & kPosImpostor) == 0 ? table_word(frame, tables, r.shadow_table, r.levels, 2, level, 1) : w0;
    return w == kNone ? kNone : w & kPosIndex;
}

}  // namespace jage::renderer::cull

namespace jage::renderer {

// The view words of a shadow view's own mesh levels: 1080 lines of its texels at `threshold` texels of error. A spot's and a point face's grow with the
// distance to the light, taken where they are finest, at the edge of the cone or the corner of the face.
inline void shadow_level_words(const ShadowView& v, float threshold, std::uint32_t* w) noexcept {
    if (v.camera_levels || !(threshold > 0)) return;
    const float edge = 0.5f * v.texel_world * static_cast<float>(v.size);
    const float across2 = v.kind == 0 ? 0.0f : v.kind == 1 ? 2.0f : edge * edge;
    w[cull::kVLines2] = std::bit_cast<std::uint32_t>(shadow_lod_span2(v.texel_world, threshold) / (1.0f + across2));
    w[cull::kVPoint] = v.kind != 0 ? 1u : 0u;
    w[cull::kVLight] = std::bit_cast<std::uint32_t>(v.sphere_centre.x);
    w[cull::kVLight + 1] = std::bit_cast<std::uint32_t>(v.sphere_centre.y);
    w[cull::kVLight + 2] = std::bit_cast<std::uint32_t>(v.sphere_centre.z);
}

// What a slot's record and keys are made from, compared every frame: a changed key part places the slot again.
struct CullSource {
    std::uint32_t mesh = 0, material = 0, impostor = cull::kNone, part0 = cull::kNone, kind = 0;
    std::uint32_t cell = cull::kNone, group = cull::kNone, group_level = 0, layers = 0, user = 0;
    float lod_bias = 0, fade_width = 0, impostor_fraction = 0;
    float sway = 0;  // wind_sway_reach of the material: the box and sphere grow by it
    std::uint32_t sort_layer = 0;   // a transparent material's sorting layer id and order (manual 46, "The transparent order")
    std::int16_t sort_order = 0;
    std::uint64_t sort_group = 0;   // and its sorting group's entity (0: none)
    std::uint64_t entity = 0, lod_group = 0, override_block = 0;  // who casts from the slot, its LOD group's entity, the block of its graph overrides
    std::uint32_t part = 0, primitive = 0;
    bool operator==(const CullSource&) const = default;
    [[nodiscard]] bool same_keys(const CullSource& o) const noexcept {
        return mesh == o.mesh && material == o.material && impostor == o.impostor && part0 == o.part0 && kind == o.kind && (impostor_fraction > 0) == (o.impostor_fraction > 0) &&
               sort_layer == o.sort_layer && sort_order == o.sort_order && sort_group == o.sort_group;
    }
};
enum CullSourceKind : std::uint32_t { kSrcLive = 1, kSrcCamera = 2, kSrcCasts = 4, kSrcBounds = 8, kSrcDrawn = 16, kSrcProxy = 32, kSrcAnimate = 64, kSrcPartZero = 128, kSrcFlipped = 256, kSrcNoCover = 512, kSrcCoverOnly = 1024, kSrcSkinned = 2048, kSrcMissingMaterial = 4096, kSrcNoPart = 8192 };

struct CullCameraKey {
    std::uint32_t material = 0, mesh = 0, lod = 0;
    std::uint8_t outline = 0, fading = 0, flipped = 0;
    std::uint32_t sort_group = 0;   // transparent materials: the interned (sorting layer id, order, group entity); 0 the default
    std::uint32_t store_first = 0;
    bool operator==(const CullCameraKey&) const = default;
};
// What a transparent key sorts by besides its depth: a sorting layer id, the order in it and the sorting group's entity.
struct CullSortGroup {
    std::uint32_t layer = 0;
    std::int16_t order = 0;
    std::uint64_t group = 0;
    bool operator==(const CullSortGroup&) const = default;
};
struct CullShadowKey {
    std::uint32_t program = 0, cull = 0, mesh = 0, lod = 0, material = 0;
    bool clip = false, flipped = false, shared = false;
    std::uint32_t level = lod;  // original level for cached depths, lod selects the resident buffers
    std::uint32_t store_first = 0;
    bool operator<(const CullShadowKey& o) const noexcept;
    bool operator==(const CullShadowKey&) const = default;
};

[[nodiscard]] inline std::uint64_t cull_mix(std::uint64_t h, std::uint64_t v) noexcept { return (h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2))) * 0x100000001B3ull; }
struct CullCameraKeyHash { std::size_t operator()(const CullCameraKey& k) const noexcept { return static_cast<std::size_t>(cull_mix(cull_mix(cull_mix(cull_mix(k.material, k.mesh), k.lod), (static_cast<std::uint64_t>(k.flipped) << 2) | (static_cast<std::uint64_t>(k.outline) << 1) | k.fading), k.sort_group)) ^ k.store_first; } };
struct CullSortGroupHash { std::size_t operator()(const CullSortGroup& g) const noexcept { return static_cast<std::size_t>(cull_mix(cull_mix(g.layer, static_cast<std::uint16_t>(g.order)), g.group)); } };
struct CullShadowKeyHash { std::size_t operator()(const CullShadowKey& k) const noexcept { return static_cast<std::size_t>(cull_mix(cull_mix(cull_mix(cull_mix(k.program, k.mesh), k.level), k.material), static_cast<std::uint64_t>(k.clip) | (static_cast<std::uint64_t>(k.flipped) << 1) | (static_cast<std::uint64_t>(k.cull) << 2) | (static_cast<std::uint64_t>(k.shared) << 34))) ^ k.store_first; } };
struct CullKindKey {
    std::uint32_t mesh = 0, material = 0, impostor = 0, levels = 0, kind = 0;
    std::uint32_t sort_group = 0;   // as CullCameraKey's: 0 for an opaque material
    std::uint32_t store_first = 0;
    std::uint32_t level_source = 0;
    bool operator==(const CullKindKey&) const = default;
};
struct CullKindKeyHash { std::size_t operator()(const CullKindKey& k) const noexcept { return static_cast<std::size_t>(cull_mix(cull_mix(cull_mix(cull_mix(cull_mix(k.mesh, k.material), k.impostor), k.levels), k.kind), k.sort_group)) ^ k.store_first ^ k.level_source; } };

// A renderer kind: what a slot's position tables are made of, the same for every slot of one mesh, material and pick depth.
struct CullKind {
    CullKindKey key;
    std::uint32_t levels = 0;
    std::vector<std::uint32_t> camera, shadow;          // key ids per level and variant
    std::vector<std::uint8_t> impostor;                 // per level: the impostor
    std::vector<std::pair<std::uint32_t, std::uint32_t>> camera_mult, shadow_mult;  // distinct keys with their entries a frame
    std::vector<std::uint8_t> camera_outline;           // per camera_mult entry: an outline key
    bool cpu = false;                                   // its camera keys stay on the CPU on the GPU path
    std::vector<std::uint32_t> members;                 // its slots
    std::uint64_t idle = 0;                             // without members: its turn among the empty ones
};
// A key's bit region in its segment: positions relative to its first word, a high-water mark, freed positions, its members' box.
struct CullRegion {
    std::uint32_t start = 0, words = 0, high = 0, list = 0, members = 0;
    std::uint32_t incoming = 0;                       // positions this batch adds
    bool queued = false;
    std::uint32_t ungrouped = 0;                       // positions whose owner has no LOD group
    std::uint32_t layers = 0;                          // of its members; grows with them as the box does
    std::vector<std::uint32_t> free1, free2;            // freed single positions and pairs
    std::array<float, 6> box{3.4e38f, 3.4e38f, 3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f};  // grows with its members until a rebuild
    bool loose = false;                                 // a member moved: the box is made again from the members
    std::uint64_t banks = 0;                            // the wet banks its members were tested against, 0 since one came or moved
    std::vector<std::uint32_t> at_bank;                 // the slots of the members whose box meets one
    bool regrouped = false;                             // a member of a LOD group came or left: its range is made again
};
// One segment of positions (the camera's, or one shadow view's layout): owners and key per word, freed words.
struct CullSegment {
    std::uint32_t words = 0, holes = 0, entries = 0;
    std::map<std::uint32_t, std::uint32_t> gaps;        // the holes: a run's first word and its length, no two side by side
    std::set<std::pair<std::uint32_t, std::uint32_t>> sizes;  // length, first word
    std::vector<std::uint32_t> changed;
    void check(std::uint32_t key) {
        auto& g = regions[key];
        if (!g.queued) { changed.push_back(key); g.queued = true; }
    }
    [[nodiscard]] std::uint32_t take(std::uint32_t n);  // n free words: the smallest gap that holds them, else the segment's end
    void give(std::uint32_t first, std::uint32_t n);    // n words back; the segment ends behind its last used word
    std::vector<std::uint32_t> owners;                  // per position its slot (kVisibleOutline for an outline), kVisibleIndex when free
    std::vector<std::uint32_t> word_key;                // per word its key, kNone in a hole
    std::vector<CullRegion> regions;                    // per key
};
// Device table regions: words of a region the device does not hold yet, by pages of 256.
struct CullDirty {
    std::vector<std::uint8_t> pages;
    bool all = true;
    void mark(std::size_t first, std::size_t count) {
        if (count == 0) return;
        const std::size_t last = (first + count - 1) / 256;
        if (pages.size() <= last) pages.resize(last + 1, 0);
        for (std::size_t p = first / 256; p <= last; ++p) pages[p] = 1;
    }
};

// A slot's shadow pick: at rest its box and the hash of its keys and fades; an impostor's quad and how far it reaches past the box.
struct ShadowPick {
    std::uint64_t hash = 0;
    std::array<std::uint32_t, 3> levels{};  // six five-bit choices a word, as in csDecide
    local_shadows::Box box{}, quad{};
    float reach = 0;
    std::uint8_t alone = 0;             // the camera draws that mesh level whole
    [[nodiscard]] std::uint32_t level(std::uint32_t i) const noexcept { return (levels[i / 6] >> (5 * (i % 6))) & 31u; }
    bool valid = false, impostor = false, out = false;  // at rest; it draws an impostor; its range cell is out, the pick the empty one
};
struct ShadowPickChange { ShadowPick was, now; std::uint32_t slot; };

// The CPU camera keeps its last decisions apart from the shadow views' scratch words.
struct CameraDecisions {
    struct Counts {
        std::uint32_t hlod_culled = 0, box_culled = 0, portal_culled = 0, impostors = 0, visible = 0, fading = 0, drawn = 0;
    };
    struct Chunk {
        Counts counts;
        std::vector<std::uint32_t> histogram, positions;
        std::uint32_t group = 0;
        bool dirty = false;
    };
    std::vector<Chunk> chunks;
    std::vector<std::uint32_t> previous, chunk_of, work, bits;
    bool remap = true;
    std::uint32_t decided = 0;

    void map_chunks(std::span<const std::uint32_t> slots, std::span<const std::uint32_t> owners);
    void touch(std::uint32_t slot) noexcept {
        if (!remap && slot < chunk_of.size() && chunk_of[slot] != cull::kNone) chunks[chunks[chunk_of[slot]].group].dirty = true;
    }
};

struct ShadowObserver {
    // this camera's shadow picks (cull_update_picks), what its last pass changed, and the slots whose pick reads the camera, a group or a cell
    std::vector<ShadowPick> picks;
    std::vector<ShadowPickChange> pick_changes;
    SlotMarks pick_framed;
    std::array<std::vector<std::uint32_t>, 4> pick_words;  // the frame words the picks were made with: the camera's, the cells', the groups', the CPU picks'
    std::uint64_t pick_pass = 0, pick_range_builds = 0;
    std::uint32_t pick_layers = 0, picks_resting = 0;  // picks_resting: valid picks in range
    float pick_reach = 0;                           // the farthest an impostor at rest reaches past its box
    struct LightDigest {
        schema::Vec3 centre{};
        float radius = 0;
        local_shadows::PickDigest sum;
        std::uint64_t pass = 0;
        std::uint32_t span = 0;
        std::unordered_map<std::uint32_t, std::uint64_t> own;  // only slots whose hash differs from the camera's
    };
    std::unordered_map<std::uint64_t, LightDigest> light_digests;  // per spot or point light the sum of the picks in its range
    SlotMarks caster_marks, pick_marks;
    std::unordered_set<std::uint64_t> observed_impostors;
    bool compare_all_groups = true;
    std::array<std::uint32_t, local_shadows::kPickViews> pick_spans{};
};

struct CameraLamps {
    local_shadows::Cache casters;
    ShadowObserver observer;
    SlotMarks outside;
    std::uint32_t seen = 0;
};

// The cull stage of a renderer (manual 15, "Cull stage"): records by slot, the slot tables, the frame and the GPU stage's buffers.
struct Renderer::CullState : ShadowObserver {
    std::map<std::uint64_t, CameraLamps> camera_lamps;
    std::vector<std::uint32_t> flipped_movers;
    std::vector<cull::Record> records;
    std::vector<CullSource> sources;
    std::vector<std::uint64_t> written;        // a bit per slot whose store record changed: its record is made again
    std::vector<std::uint64_t> upload;         // a bit per slot whose cull record the device does not hold yet
    SlotMarks movers;                         // the casters whose record says it moves or is drawn without an entity: what a moving tile may hold
    SlotMarks reach_marks;                    // the slots whose box changed since the depths under the sun's moving casters last read it
    struct Users {
        struct Link { std::uint64_t key = 0; std::uint32_t at = cull::kNone; };
        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> lists;
        std::vector<Link> links;
        void erase(std::uint32_t slot);
        void put(std::uint32_t slot, std::uint64_t key);
        [[nodiscard]] std::span<const std::uint32_t> get(std::uint64_t key) const;
        [[nodiscard]] std::uint64_t bytes() const noexcept;
    };
    struct Address { std::uint64_t serial = 0; std::uint32_t offset = 0; };
    // draw: what the camera's kept draws read and are ordered by; cast: what orders the shadow keys
    struct MaterialInputs { std::uint64_t table = 0, source = 0, draw = 0, cast = 0; };
    Users mesh_users, material_users, record_users, impostor_users, group_users, shader_materials;
    std::vector<Address> addresses;
    std::vector<MaterialInputs> material_seen;
    std::uint32_t material_reads = 0, group_compares = 0;
    void forget_users(std::uint32_t slot);
    std::vector<std::uint32_t> cloth_rows;     // the frame's rows whose cloth says in each frame whether it stepped
    std::vector<std::array<std::uint32_t, 2>> skin_rows;  // the frame's rows that draw a skinned mesh, and that mesh
    SlotMarks skin_slots, skin_before;         // their slots, and those of the frame before
    bool rebuild = true, all_records = true;
    std::uint64_t signature = 0, sync_signature = 0, census_serial = 0;
    std::uint32_t rebuilds = 0, placed = 0;    // tables made whole, slots placed in them, so far
    std::uint32_t moved = 0;                  // owners whose positions changed this frame
    std::uint32_t quad = 0;
    std::uint64_t material_signature = 0;
    const char* rebuild_reason = "cull-rebuild-initial";
    double rebuild_ms = 0;
    // the tables: LOD tables and per slot its position tables (by size class), the kinds and the keys of both segments
    std::vector<std::uint32_t> tables;
    std::vector<std::vector<std::uint32_t>> table_free;   // per block size its freed blocks
    std::uint32_t table_waste = 0;
    // a mesh in the tables: its LOD table's word, whether a level is missing, what the tables read of its levels and of their index counts, its kinds,
    // and the kinds of other parts that map its missing levels to theirs
    struct Mesh { std::uint32_t table = cull::kNone; bool partial = false; std::uint64_t levels = 0, indices = 0; std::vector<std::uint32_t> kinds, followers; };
    std::unordered_map<std::uint32_t, Mesh> meshes;
    std::vector<CullKind> kinds;
    Users kind_materials, kind_impostors;      // per kind the material slot its keys read, and its impostor's
    std::vector<std::uint32_t> free_kinds, free_camera, free_shadow;  // ids of dropped kinds and keys, the next ones take them; a dropped key names no mesh
    std::unordered_map<CullKindKey, std::uint32_t, CullKindKeyHash> kind_ids;
    static constexpr std::size_t kIdleKinds = 64;
    std::map<std::uint64_t, std::uint32_t> idle_kinds;  // the kinds without members, the longest empty first
    std::uint64_t idle_turn = 0;
    std::uint32_t kinds_made = 0;              // this frame
    std::vector<std::uint32_t> slot_kind;      // per slot its kind, kNone
    std::vector<std::uint32_t> slot_member;    // per slot its place in its kind's members
    std::vector<CullCameraKey> camera_keys;
    std::vector<CullShadowKey> shadow_keys;
    std::unordered_map<CullCameraKey, std::uint32_t, CullCameraKeyHash> camera_ids;
    std::vector<CullSortGroup> sort_groups{CullSortGroup{}};  // group zero is permanent
    std::vector<std::uint32_t> sort_users{0}, free_sort_groups;
    std::unordered_map<CullSortGroup, std::uint32_t, CullSortGroupHash> sort_group_ids{{CullSortGroup{}, 0u}};
    std::unordered_map<CullShadowKey, std::uint32_t, CullShadowKeyHash> shadow_ids;
    std::vector<std::vector<std::uint32_t>> camera_key_kinds;  // per camera key the kinds that reach it
    std::vector<std::uint32_t> shadow_key_kinds;               // per shadow key how many
    std::vector<std::uint8_t> camera_cpu;      // per camera key: the CPU places it on the GPU path (transparent, or a renderer that reaches one)
    std::vector<std::uint8_t> camera_fading, shadow_clip_static;  // per key: a fading key; a clip key a member's material reaches without a fade
    std::vector<std::uint32_t> camera_flags, shadow_flags;  // per key: kKeyImpostor, kKeyHlod, kKeyDepth
    struct Parts {
        std::uint32_t head = cull::kNone, cpu = 0;  // on slot zero: first part and number of parts on the CPU
        std::uint32_t prev = cull::kNone, next = cull::kNone;
    };
    std::vector<Parts> parts;
    std::vector<std::uint32_t> part_owner;  // primitive zero for camera jobs, kNone while unplaced
    std::int64_t part_visits = 0;
    std::vector<std::uint32_t> cpu_slots;      // the slots of the CPU's kinds
    std::vector<std::uint64_t> camera_places;  // per key on the CPU its place among draws of one depth: the first slot that draws it, then its level and variant
    bool cpu_dirty = true;
    bool share_loose = false;                  // a renderer that held others in the CPU's share left it
    std::vector<std::uint32_t> shadow_order;   // the shadow keys in draw order
    std::vector<std::uint32_t> shadow_changes, camera_changes;  // the keys made, dropped, gone to the CPU or drawn with another state since shadow_order and the GPU buckets were made
    bool order_dirty = true, lists_dirty = true;
    CullSegment camera, shadow;
    std::uint32_t camera_words = 0, shadow_words = 0;
    std::unordered_map<std::uint64_t, std::uint32_t> group_index;  // LOD group entity to its number, which it keeps while it stands
    std::vector<std::uint64_t> groups;                             // per number its entity, 0 when it is free
    std::vector<std::uint32_t> group_rows, free_groups;            // per extracted group its number; the free numbers, a heap with the lowest first
    std::vector<std::uint32_t> group_moves;                        // the slots whose group got or gave back its number this frame
    // range cells (manual 15, "Range cells"): per group its reference point and range, the cells, the slots each frame decides
    struct RangeGroup { std::uint32_t source = cull::kNone, cell = cull::kNone, levels = 0; float point[3] = {0, 0, 0}; float factor = -1; bool listed = false, leaves = false; };  // factor < 0: no range; listed: in range_free_groups
    struct RangeCell {
        std::uint64_t key = 0;                              // its place in range_cell_ids
        std::array<float, 6> box{3.4e38f, 3.4e38f, 3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f};  // its groups' reference points
        float factor = 0;                                   // their largest range factor
        bool out = false, words_out = false, picks_out = false, casters_out = false;  // past range this frame; its groups' words, its slots' picks and the caster observer say so
        bool leaves = false, left = false;                  // a group of it does; the frame camera saw the last of them go
        std::vector<std::uint32_t> groups, slots;
    };
    struct KeyRange { std::array<float, 6> box{3.4e38f, 3.4e38f, 3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f}; float factor = 0; std::uint64_t leaving = 0; };  // factor < 0: a member without a range; leaving: the range pass in which a member's group still fades out
    struct PartialGroup {
        std::vector<std::uint8_t> ready;
        std::uint32_t wanted = cull::kNone, drawn = cull::kNone, previous = cull::kNone;
        double start = 0;
        bool whole = false, changed = false;
        [[nodiscard]] std::uint32_t choose(std::uint32_t level) const {
            if (level >= ready.size()) return level;
            return resident_level(level, static_cast<std::uint32_t>(ready.size()), [&](auto i) { return ready[i] == 1; });
        }
    };
    std::unordered_map<std::uint64_t, PartialGroup> partial_groups;
    std::vector<Extractor::WaitingLevel> waiting_levels;
    std::vector<std::uint64_t> check_groups;
    std::set<CasterId> waiting_programs;
    std::set<std::uint64_t> warned_assets;
    std::uint32_t partial_meshes = 0;  // of `meshes` those with a level missing
    bool showing_choices = false;
    std::vector<RangeGroup> range_groups;
    std::vector<RangeCell> range_cells;             // one without groups waits in free_cells for the next place that needs one
    std::unordered_map<std::uint64_t, std::uint32_t> range_cell_ids;
    std::vector<std::uint32_t> free_cells;
    std::vector<std::uint32_t> range_free_groups;   // groups without a range, picked every frame
    std::vector<std::uint32_t> range_free_slots;    // slots outside a ranged group, decided every frame
    std::vector<std::uint32_t> slot_cell;           // per slot the cell that lists it, kNone in range_free_slots
    SlotMarks group_marks, seat_marks;              // the groups whose range, members or casters are others, the slots whose group or level is, since the cells were last looked at
    bool seats_dirty = false;                       // one of them is set
    std::uint64_t records_made = 0, slots_seated = 0;  // so far: records written, slots put into a cell or out of one
    std::vector<std::uint32_t> decide;              // the slots every pass decides: the free ones, then those of the cells in range; made again when a cell flips
    bool decide_dirty = true;
    std::vector<std::uint32_t> shadow_movers;       // this frame's movers in range, for the moving tiles
    std::vector<std::uint8_t> slot_out;             // per slot 1 while its cell is out
    std::vector<KeyRange> camera_ranges, shadow_ranges;
    std::vector<std::uint32_t> group_words;         // per group its four frame words, kept between frames
    std::vector<std::uint32_t> group_info;          // per group its own words (cull::GroupInfo)
    std::vector<std::uint32_t> group_casters;       // per group and level the layers of its casters, made where the shadow views pick among a group's levels
    SlotMarks group_cell_slots;                     // grouped members that can give way to a far-field proxy
    float shadow_threshold = 0;                     // this frame's RenderSettings::shadow_lod_threshold
    bool casters_dirty = true;                      // group_casters and group_cell_slots are made whole, else for the marked groups
    std::uint32_t uncertain_rooms = 0;
    std::uint64_t portal_serial = 0;                // the cells the slots' cell words were found in (manual 15, "Cells and portals")
    std::uint64_t range_pass = 0;                   // cull_ranges calls
    std::uint64_t range_builds = 0;                 // how often all cells were made
    std::uint64_t range_version = ~0ull;            // the extractor's LOD group version the groups were made from
    std::array<float, 3> range_origin{};
    bool range_dirty = true, key_ranges_dirty = true, key_ranges_all = true, group_fades = false;  // key_ranges_dirty: of the regrouped keys, key_ranges_all: of every key
    float range_eye[3] = {0, 0, 0}, range_tan = 1, range_reach = 1, range_sway = 0;
    [[nodiscard]] bool range_out(const std::array<float, 6>& box, float factor) const noexcept;
    [[nodiscard]] bool key_out(const KeyRange& key) const noexcept { return key.leaving != range_pass && range_out(key.box, key.factor); }
    bool range_ortho = false;
    std::uint32_t range_out_slots = 0, range_out_cells = 0, range_widened = 0;  // range_widened: groups that widened a cell since the cells were made
    std::vector<std::uint32_t> animate_slots;  // slots whose pick the CPU makes (Animate Cross-fading), by their animate index
    std::vector<std::uint32_t> missing;        // primitive 0 slots without a bound mesh: noted every frame they show
    std::vector<std::uint64_t> missing_key;    // per slot the mesh key it misses, 0
    // the device's tables: regions at word offsets, their capacities, what changed since the last upload
    enum Region : std::uint32_t { kRTables, kRGroups, kRCamOwners, kRShOwners, kRCamWords, kRShWords, kRCamKeys, kRShKeys, kRegions };
    std::array<std::uint32_t, kRegions> region_at{}, region_cap{};
    [[nodiscard]] bool plan_tables(std::uint64_t reach);
    [[nodiscard]] bool work_fits(std::uint64_t reach, std::uint64_t view_count) const noexcept;
    std::array<CullDirty, kRegions> dirty{};
    bool relayout = true;
    // the shadow fit: per 512 slots the union of the boxes
    std::vector<std::array<float, 6>> unions;
    std::vector<std::uint8_t> union_any, union_dirty;
    // the frame
    std::vector<std::uint32_t> frame;
    std::uint32_t views = 0;
    bool gpu = false;                          // this frame's camera and shadow lists come from the GPU stage
    bool runs = false;                         // and its buckets draw in runs with a draw count (manual 15, "Draw runs")
    bool fades = true;                         // a fading key can be reached this frame (cross-fades, fading groups, cells or picks)
    // the CPU stage's bits, fades and counts
    std::vector<std::uint32_t> bits;
    std::vector<float> camera_fades, shadow_fades;
    std::vector<std::uint32_t> alone_bits;     // the CPU stage's bits of the levels a shadow view draws alone, without a fade
    std::vector<std::uint8_t> counted;
    CameraDecisions decisions;
    void decide_camera(RenderStats& stats);
    // the sync pass's per-chunk findings, kept between frames
    struct SyncChunk { std::vector<std::uint32_t> missed, rebound, rematerial, changed; std::vector<std::uint64_t> foreign_local; std::vector<CullSource> sources; };
    std::vector<SyncChunk> sync;
    // the camera's GPU buckets by key and their keys in draw order, kept while the materials and variants stay
    std::vector<Bucket> gpu_buckets;
    std::vector<std::uint32_t> gpu_order;
    std::uint64_t gpu_bucket_signature = 0;
    bool gpu_buckets_dirty = true;
    std::vector<std::uint32_t> frame_buckets;  // the keys of this frame's GPU buckets past the key test, in draw order
    // the GPU stage
    rhi::BufferHandle record_buffer, table_buffer, work_buffer, args_buffer, draws_buffer;
    std::uint64_t record_bytes = 0, table_bytes = 0, work_bytes = 0, args_bytes = 0, draws_bytes = 0;
    std::vector<std::uint32_t> draw_keys;      // this frame's draw runs table (kRunHeaderWords)
    std::uint32_t counted_at = cull::kNone, counted_slots = 0;  // where the marks are clear on the device
    // a frame's uploads until its pass ran: a dropped graph's are written again
    struct Pending { std::uint64_t frame = 0; std::vector<std::array<std::uint32_t, 2>> runs; bool all_records = false, tables = false; std::shared_ptr<std::atomic<bool>> done; };
    std::vector<Pending> pending;
    // the GPU stage's counts and arguments per camera, read back the frames in flight later
    struct Late {
        rhi::BufferHandle buffer; std::uint64_t bytes = 0; bool pending = false; std::uint32_t camera_keys = 0, groups = 0, views = 0, shadow_keys = 0, runs = 0;
        std::vector<std::array<std::uint32_t, 3>> keys;  // per argument: indices, vertices, kKey flags
        std::shared_ptr<std::atomic<bool>> done;         // its pass ran
        rhi::LateReadback read;
    };
    struct Camera { std::vector<Late> late; std::array<std::uint64_t, cull::kLateCounts> applied{}; std::uint32_t submitted = cull::kNone; bool gpu = false; std::uint64_t frame = 0; cull::ViewSizes sizes; };
    std::unordered_map<std::uint64_t, Camera> cameras;
    std::uint64_t camera_id = 0;               // this frame's camera
    std::unique_ptr<Shader> kernels[8];
    rhi::PipelineHandle pipelines[8];
    bool ready = false;                        // all eight GPU cull kernels exist
    [[nodiscard]] std::uint64_t list_bytes() const noexcept;  // the heap of the tables above and of the kinds' members
    void touch(std::uint32_t slot);
    [[nodiscard]] std::uint32_t table_alloc(std::uint32_t n);
    void table_release(std::uint32_t at, std::uint32_t n);
    [[nodiscard]] std::uint32_t position(bool on_camera, std::uint32_t key, std::uint32_t mult);
    void release_position(bool on_camera, std::uint32_t key, std::uint32_t pos, std::uint32_t mult);
    void grow(bool on_camera, std::uint32_t key, std::uint32_t need);
    void move_owner(bool on_camera, std::uint32_t key, std::uint32_t slot, std::uint32_t pos);
    void shorten(bool on_camera, CullRegion& g, std::uint32_t words);
    template <class Row> void order_positions(Row& row_of);
    void make_cpu(std::uint32_t slot);
    void drop_key(bool on_camera, std::uint32_t key);
    void drop_kind(std::uint32_t kind);
    void drop_material(std::uint32_t material);  // the kinds that name a material slot, with their keys; no slot is placed with one
    void trim_kinds();
    void sort_material(std::uint32_t material, bool casts);  // its camera draws are made again at their places; `casts`: its shadow keys find theirs
    void drop_mesh(std::uint32_t mesh);  // its LOD table, its kinds and the keys no other kind reaches; no slot is placed with it
    void animate_remove(std::uint32_t slot);
    void mark_group(std::uint32_t group) { if (group == cull::kNone) return; group_marks.set(group); seats_dirty = true; }
    // a slot's record names another group or level than before
    void reseat(std::uint32_t slot, std::uint32_t was, std::uint32_t now) { seat_marks.set(slot); seats_dirty = true; mark_group(was); mark_group(now); }
    void mark(std::uint32_t slot) {
        if (written.size() <= slot / 64) written.resize(slot / 64 + 1, 0);
        written[slot / 64] |= 1ull << (slot % 64);
    }
    rhi::OffFrameBuild build;
};

}  // namespace jage::renderer
