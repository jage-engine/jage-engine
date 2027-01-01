// source: own, manual 15 "Local light shadows"

// The local lights' shadow cache: an atlas of its own whose tiles keep their place and content until something in range changes.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <unordered_map>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/schema/types.hpp"
#include "slot_marks.hpp"
#include "sun_cells.hpp"

namespace jage::renderer::local_shadows {

// The smallest face the screen size asks for, and the smallest the budget shrinks a face to before a light loses its tile.
inline constexpr std::uint32_t kMinFace = 64;
inline constexpr std::uint32_t kFloorFace = 16;
inline constexpr std::uint32_t kMinSide = 256;
// Frames a light may go unlisted before its tile is freed, and a camera undrawn before its casters are forgotten; frames a caster that moved stands still before it rests again.
inline constexpr std::uint32_t kUnseenFrames = 60;
inline constexpr std::uint32_t kRestFrames = 30;

// Power-of-two square tiles in a square of `side`; a tile keeps its place until it is released.
class TileAllocator {
public:
    void reset(std::uint32_t side);
    [[nodiscard]] bool allocate(std::uint32_t size, std::uint32_t& x, std::uint32_t& y);
    void release(std::uint32_t x, std::uint32_t y, std::uint32_t size);
    [[nodiscard]] std::uint32_t side() const noexcept { return side_; }
    [[nodiscard]] std::uint64_t used() const noexcept { return used_; }
private:
    std::uint32_t side_ = 0;
    std::uint64_t used_ = 0;
    std::vector<std::vector<std::uint64_t>> free_;  // per level (0: the whole side), each block as y << 32 | x, sorted
    [[nodiscard]] std::uint32_t level_of(std::uint32_t size) const noexcept;
};

// The diameter in pixels of a sphere of `radius` at `distance` from a camera with `tan_half` the tangent of half its vertical field of view
// (orthographic: `ortho_half` the half height), for a target `height` pixels high; infinite when the camera is inside.
[[nodiscard]] float projected_diameter(float radius, float distance, float tan_half, bool orthographic, float ortho_half, float height) noexcept;
// The face a light gets for its diameter on screen: a power of two from kMinFace to `cap`; `current` holds while the diameter stays within 0.75 octaves of it.
[[nodiscard]] std::uint32_t face_for_screen(float diameter, std::uint32_t current, std::uint32_t cap) noexcept;

// A shadowed spot or point light this frame.
struct Request {
    std::uint64_t key = 0;      // the light's entity, or its index with the top bit set
    std::uint32_t light = 0;    // index into the frame's lights
    std::uint32_t faces = 1;    // 1 spot, 6 point
    float diameter = 0;         // the range sphere's diameter on screen in pixels
    std::uint64_t params = 0;   // a digest of what the tile's depths depend on: kind, position, direction, range, angle
    schema::Vec3 position{};
    float range = 0;
    Frustum frustum{};          // a spot's view relative to the light's position; unused for a point light
    std::uint32_t layers = ~0u, moving_layers = ~0u;  // layer bits in range beyond those already tested by the picks
    bool moving = false;        // a moving caster in range: the light keeps a moving layer beside its static tiles
};

// A light's tile for this frame.
struct Grant {
    std::uint32_t size = 0;     // face texels; 0: no tile (the light folds or casts nothing)
    std::uint32_t x[6]{}, y[6]{};
    bool render = false;        // its views draw this frame
    std::uint32_t shared = 0;   // cube faces already drawn by the other camera
    bool shrunk = false;        // the budget gave it less than its screen size asked for
    bool layered = false;       // its moving layer's tiles: mx, my
    std::uint32_t mx[6]{}, my[6]{};
    bool moving_render = false; // the moving layer draws this frame
};

// A procedural shadow draw by what it draws (mesh, material, counts, bounds, the source's content key), not by the frame buffer and offset it is read from.
[[nodiscard]] std::uint64_t procedural_digest(const ProceduralDraw& d, std::uint64_t seed) noexcept;
// A cube face's guard band for `filter` (0 hard to 3): texels drawn past the face's edge, at most an eighth of the face, so the filter's taps beside a seam read the scene.
[[nodiscard]] std::uint32_t guard_texels(std::uint32_t filter, std::uint32_t face, std::uint32_t extra_guard = 0) noexcept;
// A mesh's box `lo`..`hi` under `m`: the box around it.
[[nodiscard]] Box world_box(const Mat4& m, const schema::Vec3& lo, const schema::Vec3& hi) noexcept;
// Whether a caster box lies in a light's range (a spot's: its view too).
[[nodiscard]] bool touches(const Request& r, const Box& b) noexcept;

struct Settings {
    std::uint32_t face_cap = 1024;       // the largest face
    bool by_screen = true;               // false: every light at face_cap
    std::uint32_t atlas_cap = 4096;      // the atlas side's cap
    std::uint64_t update_texels = 8u << 20;  // texels redrawn a frame beyond tiles without content (the first light always draws)
    bool track = true;                   // the frame camera, whose pass counts the frames
    bool screen = true;                  // a camera of the screen: it sets the face sizes before a target texture's or a mirror's
    bool capture = false;                // a probe can borrow a screen tile but has no screen picks
    std::uint64_t camera = 0, eye = 0;
    bool cache = true;                   // false: every tile draws every frame
    std::uint32_t layers = 0xFFFFFFFFu;  // the render's camera mask
    std::uint32_t moving_interval = 1;   // the moving layers draw every n-th frame
    std::uint64_t signature = 0;         // settings and world the tiles depend on; a change empties the cache
};

struct Counts {
    std::uint32_t lights = 0, views_rendered = 0, views_cached = 0, views_deferred = 0, lights_shrunk = 0, lights_dropped = 0, repacks = 0, views_moving = 0;
    std::uint64_t texels_rendered = 0;
};

struct PickDigest {
    std::uint64_t all = 0;
    std::array<std::uint64_t, 6> faces{};
    float cube_texel = 0;  // nonzero when the picks are also counted by guarded cube face
};

class Cache {
public:
    // The frame's caster boxes that changed the casters at rest: the lights whose range they touch draw their static tiles again.
    void invalidate(std::span<const Box> boxes) { changed_.insert(changed_.end(), boxes.begin(), boxes.end()); }
    // Layer switches and edits of static casters: the static tiles they touch draw this frame, outside the update budget.
    void switch_layers(std::span<const Box> boxes) { switched_.insert(switched_.end(), boxes.begin(), boxes.end()); }
    // Tiles for the requests (most on screen first); `grants` parallels them.
    using Picks = std::function<void(std::span<const std::uint32_t>, std::vector<PickDigest>&)>;
    void plan(std::span<const Request> requests, const Settings& settings, std::vector<Grant>& grants, const Picks& picks = {});
    // A granted light's casters as the cull saw them (keys and counts): a change draws it this frame.
    [[nodiscard]] bool casters_changed(std::uint64_t key, std::uint64_t digest);
    // Draws the light this frame although plan held it (casters_changed said so) when the update budget has room; else it waits a frame.
    [[nodiscard]] bool force(std::uint64_t key) noexcept;
    [[nodiscard]] std::uint32_t side() const noexcept { return tiles_.side(); }
    [[nodiscard]] bool resized() const noexcept { return resized_; }
    [[nodiscard]] const Counts& counts() const noexcept { return counts_; }
    [[nodiscard]] std::uint64_t drawn_total() const noexcept { return drawn_total_; }
    // The budget gave this light less than its screen size asked for in the last plan (it stays first to shrink: no trading of halved tiles).
    [[nodiscard]] bool was_shrunk(std::uint64_t key) const noexcept;
    // The face this light's size on screen asked for in the last plan (0 for a light without an entry), and that plan's settings.
    [[nodiscard]] std::uint32_t wanted(std::uint64_t key) const noexcept;
    [[nodiscard]] const Settings& last_settings() const noexcept { return last_; }
    void mark_all_dirty() noexcept { for (auto& [k, e] : entries_) e.dirty = true; }
    void frame_dropped() noexcept { dropped_.store(true, std::memory_order_release); }
    void recover_dropped_frame() noexcept {
        if (!dropped_.load(std::memory_order_acquire)) return;
        dropped_.store(false, std::memory_order_relaxed);
        invalidate_tiles();
    }
    void invalidate_tiles() noexcept {
        sun_levels.clear();
        for (auto& [k, e] : entries_) e.content = false;
    }
    // A lamp the last plan did not list still has its depths in the atlas: another camera's tile, which a clear would lose.
    [[nodiscard]] bool keeps_unlisted() const noexcept {
        return std::any_of(entries_.begin(), entries_.end(), [](const auto& pair) { return !pair.second.listed && pair.second.allocated && pair.second.content; });
    }
    void clear();

    // The renderer's change tracking of shadow casters (local_shadows.cpp, Renderer::observe_local_casters).
    struct CasterKey {
        std::uint64_t entity;
        std::uint32_t part, primitive;
        bool operator==(const CasterKey&) const = default;
        [[nodiscard]] std::uint64_t digest() const noexcept {
            return entity * 0x9E3779B97F4A7C15ull ^ ((static_cast<std::uint64_t>(part) << 32) | primitive);
        }
    };
    struct CasterHash {
        std::size_t operator()(const CasterKey& key) const noexcept {
            return static_cast<std::size_t>(core::hash_combine(key.digest(), key.part));
        }
    };
    // Per cull slot its caster as this camera last saw it: known with its key and layers, placed once its range cell was in.
    struct Caster {
        CasterKey key{};
        std::uint64_t pose = 0, content = 0, state = 0;
        Box box{};
        std::uint32_t still = 0, layers = 0;
        bool known = false, placed = false, drawn = false, moving = false, always = false, by_pick = false, grouped = false, shades = true, covers = false;  // grouped: its LOD group has a bound impostor
    };
    std::vector<Box> moving_boxes;  // this frame's moving casters: a light whose range they touch keeps a moving layer
    std::vector<std::uint32_t> moving_masks;
    std::vector<std::uint64_t> moving_keys;  // beside each moving box its caster (a sun level's moving tile draws again when one leaves it)
    std::vector<Caster> casters;
    SlotMarks in_motion, parked, resting;  // the slots looked at every frame; those that changed while their range cell was out; those that move only while their group shows them
    std::vector<std::uint32_t> group_words;  // the groups' picks the resting ones were asked with
    [[nodiscard]] std::uint64_t list_bytes() const noexcept { return casters.capacity() * sizeof(Caster) + (in_motion.words.capacity() + parked.words.capacity() + resting.words.capacity()) * sizeof(std::uint64_t) + group_words.capacity() * sizeof(std::uint32_t) + sun_boxes.list_bytes(); }
    std::uint64_t frame = 0, world = 0, range_builds = 0, impostor_groups = 0;  // the frame counter; the world the casters were observed in, the range cells' build and the set of groups with an impostor
    std::uint32_t mask = 0;  // the frame camera's layers then
    bool above = false;      // and whether the map from above was asked for

    // Where the bands of a level begin and the last one ends, in rows or columns that move with what the tile holds
    struct TurnLines { std::array<std::int64_t, kSunTurnBands + 1> at{}; bool columns = false; };
    // The sun's levels (shadows.cpp, manual 15 "Sun shadow cache"): per light and level what its static tile holds.
    struct SunLevel {
        std::uint64_t record = 0;   // what the depths depend on beyond the level's place across the light: direction, radius, depth grid, tile, filter, layer and the atlas
        std::uint64_t casters = 0;  // its procedural draws
        std::uint64_t seen = 0;
        std::int64_t grid_x = 0, grid_y = 0;  // the place across the light its depths hold
        bool content = false;
        bool moving = false;        // drawn with a moving caster in it
        bool moving_content = false;        // its moving tile holds the frame camera's draw at this record and place
        bool moving_seen = false;           // of the casters the camera's receivers need alone: a tile kept over frames takes the whole level's
        bool seen_alone = false;            // this frame's draw of it would hold those alone
        std::vector<std::uint64_t> movers;  // the moving casters in it then, sorted
        std::vector<std::uint64_t> now;     // the moving casters that reach it this frame, sorted
        sun_cells::BlendGrid blend_grid;
        float moving_half = 0;              // half the side of the square its moving tile holds, 0 none (manual 15, "The moving tile")
        std::int64_t moving_u = 0, moving_v = 0;  // that square's place on its own texel grid
        MovingCells moving_cells{};         // and its cells with a caster
        bool band = false;                  // a moving caster's shadow reaches its blend into the next level this frame
        bool band_drawn = false;            // and did when its moving tile last drew: the next level's moving tile draws with it until both drew without
        std::uint32_t turn = 0;     // the band of plants that sway at rest it draws next
        float turn_due = 0;         // the bands their way has asked for since the last one drew
        TurnLines turn_lines;
    };
    // Per sun the direction its levels draw with, kept until the light turns past the threshold (manual 15, "Sun shadow cache").
    struct SunTurn {
        schema::Vec3 direction{};
        std::uint64_t seen = 0, world = 0;
    };
    std::map<std::uint64_t, SunTurn> sun_turns;
    // The longest way along the light from a moving caster's top to what stands under it, and the search for the next one.
    struct SunDrop {
        float way = 0;
        std::uint64_t seen = 0;
        std::size_t next = 0;     // the caster at rest it goes on with
        std::vector<Box> movers;
        std::vector<float> down;
    };
    SunDrop sun_drop;
    // Per sun level the half side its moving tile's square had last: the steps' hysteresis, kept when the tiles are emptied.
    struct MovingSquare { float half = 0; std::uint64_t seen = 0; };
    std::map<std::uint64_t, MovingSquare> moving_squares;
    std::vector<Box> sun_procedural;  // the procedural draws (terrain) of the sun's levels in the frame camera's last render
    schema::Vec3 sun_procedural_origin{};  // the render origin they are relative to
    schema::Vec3 caster_origin{};          // the render origin the casters were last seen with
    bool sun_lower_written = false;   // another render drew into the lower half since the frame camera's last render
    std::map<std::uint64_t, SunLevel> sun_levels;
    sun_cells::ReachBoxes sun_boxes;  // for the sun's turn threshold and blend rule
    std::uint64_t sun_signature = 0;
    std::uint64_t caster_level_key = 0;  // the frame camera's lines and level threshold, 0 before the first render
    std::uint32_t sun_side = 0;   // the atlas side of the frame camera's last render
    bool sun_top_half = false;    // and whether all its levels lie in that side's top half

private:
    struct Entry {
        Request request;
        PickDigest picks;
        Entry* peer = nullptr;
        std::uint32_t shared = 0;
        std::uint64_t casters = 0, camera = 0, eye = 0, seen = 0;
        std::uint32_t layers = 0, mask = 0, size = 0, wanted = 0, waited = 0;
        std::uint32_t x[6]{}, y[6]{};
        bool moving = false, listed = false, allocated = false, content = false;
        bool dirty = true, shrunk = false, captured = false;
        [[nodiscard]] std::uint64_t area() const noexcept { return static_cast<std::uint64_t>(request.faces) * size * size; }
    };
    // The face a lamp's size on screen asks for, and the camera that set it (0: the frame camera).
    struct Ask { std::uint32_t face = 0; float diameter = 0; std::uint64_t camera = 0, frame = 0; bool screen = false; };
    [[nodiscard]] Entry* active(std::uint64_t key) noexcept;
    TileAllocator tiles_;
    std::atomic<bool> dropped_{false};
    std::multimap<std::uint64_t, Entry> entries_;
    std::unordered_map<std::uint64_t, Ask> asks_;
    std::vector<Box> changed_, switched_;
    std::uint64_t signature_ = 0;
    std::uint32_t shrink_ = 0;
    std::uint64_t budget_left_ = 0;  // the update budget's texels left this frame
    bool drew_ = false;              // a light drew this frame
    bool resized_ = false;
    Counts counts_;
    std::uint64_t drawn_total_ = 0;
    Settings last_;
    void share_faces(Entry& e);
    void release(Entry& e);
};

}  // namespace jage::renderer::local_shadows
