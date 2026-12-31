#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <iterator>
#include <utility>

#include "casters.hpp"
#include "front_bend.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::vegetation {
namespace rn = renderer;
using rn::local_shadows::Box;

namespace {
constexpr float kTurnSeconds = static_cast<float>(rn::kSunTurnBands) / 60.0f;
constexpr std::uint32_t kLullFrames = 600;      // the wind stays below what the plants are held for this long before it counts
constexpr std::uint32_t kFullFade = static_cast<std::uint32_t>(kRankBand + 0.5f);
constexpr std::uint32_t kFadeFrames = 50;       // a walking eye's changes grow and shrink over this many frames
constexpr std::uint64_t kHeld = 8;              // a block keeps its places until the eye has walked this part of its distance
constexpr float kFullWind = 20.0f;              // m/s, more bends no plant further (shadergraph_vegetation.slang, veg_blown)
constexpr float kBend = 0.02f;                  // the tip's way per m/s, metre of height and wind response, the wave and the gust double it
constexpr float kTwoPi = 6.2831853f, kGustRate = 1.2f;  // the gust's slower wave on top of the wave
constexpr std::uint32_t kWalkFrames = 8;        // a walking eye's changes stand in the levels after this many frames at most, an eighth of the circle a frame
constexpr double kJump = 4.0;                   // metres in a frame: the eye did not walk
constexpr float kWinds[] = {0, 0.5f, 0.75f, 1, 1.5f, 2, 3, 4, 6, 8, 12, 16, 20};
constexpr std::uint32_t kSlotBits = 0xFu << 10;

float wind_step(float speed) noexcept {
    for (const float w : kWinds) if (speed <= w) return w;
    return kWinds[std::size(kWinds) - 1];
}
float wave_rate(float speed, float wavelength) noexcept { return 0.5f * speed / std::max(wavelength, 1.0f); }  // veg_wave_rate
std::uint32_t fade_step(std::uint32_t was, std::uint32_t is, std::uint32_t frames) noexcept {
    return is >= was ? was + (is - was) * frames / kFadeFrames : was - (was - is) * frames / kFadeFrames;
}
// The eighth of the circle around the eye a block's middle lies in.
std::uint32_t eighth_of(const GridEye& eye, const CasterSite& s, std::uint32_t quads) noexcept {
    const std::uint32_t side = std::max(quads, 1u), per = blocks_per_axis(side);
    const auto way = [&](std::int32_t chunk, std::int32_t eye_chunk, std::uint32_t at, std::uint32_t n) {
        return (static_cast<double>(chunk) - eye_chunk + (n + 0.5) * kBlockSide / side) * kEyeUnits - at;
    };
    const double x = way(s.chunk_x, eye.chunk_x, eye.x, s.block % per), z = way(s.chunk_z, eye.chunk_z, eye.z, s.block / per);
    return (x < 0 ? 1u : 0u) | (z < 0 ? 2u : 0u) | (std::fabs(x) < std::fabs(z) ? 4u : 0u);
}
float share(std::uint32_t byte) noexcept { return static_cast<float>(byte) / 255.0f; }
Box around(const Box& a, const Box& b) noexcept {
    return Box{{std::min(a.lo.x, b.lo.x), std::min(a.lo.y, b.lo.y), std::min(a.lo.z, b.lo.z)}, {std::max(a.hi.x, b.hi.x), std::max(a.hi.y, b.hi.y), std::max(a.hi.z, b.hi.z)}};
}
constexpr std::uint32_t kHeights = 16;          // the shadows take a plant's height at the next sixteenth of its row's greatest
std::uint32_t row_of(std::uint16_t kind) noexcept { return kind & 0x3FFu; }
std::uint32_t height_of(std::uint16_t kind) noexcept { return (kind >> 10) & (kHeights - 1); }
std::size_t form_index(std::uint16_t kind) noexcept { return std::size_t{row_of(kind)} * kHeights + height_of(kind); }
float top_of(std::uint16_t kind) noexcept { return static_cast<float>(height_of(kind) + 1) / static_cast<float>(kHeights); }
template <typename F>
void over_jobs(const char* name, std::size_t count, std::size_t batch, F&& run) {
    if (!jobs::started() || count <= batch) { run(std::size_t{0}, count); return; }
    jobs::Counter done;
    jobs::ParallelForDesc d;
    d.name = name;
    d.subsystem = "vegetation";
    d.count = count;
    d.batch = batch;
    d.signal = &done;
    d.fn = run;
    jobs::parallel_for(std::move(d));
    jobs::wait(done);
}
}  // namespace

void Casters::reset(rn::Renderer& r, const Table& table, const TableBake& bake, double quantum, double spacing, float slope, std::uint32_t quads) {
    static std::atomic<std::uint64_t> serial{0};
    rnd_ = &r;
    table_ = &table;
    bake_ = &bake;
    quantum_ = quantum;
    spacing_ = spacing;
    slope_ = slope;
    quads_ = quads;
    serial_ = serial.fetch_add(1, std::memory_order_relaxed) + 1;
    plant_casts_.assign(table.source.plants.size(), 0);
    ways_.assign(plant_casts_.size(), 0.0f);
    least_.assign(plant_casts_.size(), kWholeHeight);
    reach_ = 0;
    for (std::size_t p = 0; p < plant_casts_.size(); ++p) {
        const VegetationPlant& v = table.source.plants[p];
        plant_casts_[p] = v.caster_reach > 0.0f ? 1 : 0;
        least_[p] = least_height(v);
        reach_ = std::max(reach_, std::min(v.caster_reach, v.reach));
    }
    cover_casts_.assign(table.covers.size(), 0);
    for (std::size_t c = 0; c < table.covers.size(); ++c)
        for (std::uint32_t i = 0; i < table.covers[c].count && i < kCoverPlants; ++i)
            if (const std::uint32_t p = table.covers[c].plant[i]; p < plant_casts_.size() && plant_casts_[p] != 0) cover_casts_[c] = 1;
}

bool Casters::take_forms() {
    const std::vector<Form> before = std::exchange(forms_, std::vector<Form>(table_->plants.size()));
    bool changed = before.size() != forms_.size();
    const float speed = std::min(wind_, kFullWind), rate = wave_rate(wind_, table_->source.wavelength);
    weather::GustField held = gusts_;
    held.speed = static_cast<decltype(held.speed)>(wind_);
    for (std::size_t p = 0; p < forms_.size(); ++p) {
        Form& f = forms_[p];
        const VegetationPlant& v = table_->source.plants[p];
        const std::uint32_t key = table_->plants[p].first_key;
        if (plant_casts_[p] == 0 || key >= bake_->keys.size()) continue;
        const std::uint32_t row = bake_->keys[key].class_row;
        f.always = row < bake_->classes.size() && rnd_->caster_reads_frame(bake_->classes[row].material);
        const float bend = v.wind * v.max_height * speed * kBend;
        f.sway = 2.0f * bend;
        f.travel = std::min(f.sway, bend * kTwoPi * rate * kGustRate * kTurnSeconds);
        if (const FrontBend b = front_bend(v, table_->source.gust_share, held, open_); b.angle > 0) {
            f.sway = std::max(f.sway, 0.5f * v.max_height * (b.angle + b.back));
            f.travel = std::max(f.travel, std::min(f.sway, 0.5f * v.max_height * b.rate * kTurnSeconds));
        }
        f.radius = f.rise = v.mesh_height;
        const rn::GpuMesh* m = rnd_->meshes().mesh(bake_->keys[key].mesh);
        schema::Vec3 lo{}, hi{};
        if (m != nullptr) { lo = m->bounds_min; hi = m->bounds_max; }
        for (std::uint32_t l = 1; m != nullptr && table_->plants[p].own && l < table_->plants[p].levels && key + l < bake_->keys.size(); ++l)
            if (const rn::GpuMesh* n = rnd_->meshes().mesh(bake_->keys[key + l].mesh); n != nullptr) {
                lo = {std::min(lo.x, n->bounds_min.x), std::min(lo.y, n->bounds_min.y), std::min(lo.z, n->bounds_min.z)};
                hi = {std::max(hi.x, n->bounds_max.x), std::max(hi.y, n->bounds_max.y), std::max(hi.z, n->bounds_max.z)};
            }
        if (m == nullptr) { changed = changed || before[p].radius != f.radius || before[p].rise != f.rise; continue; }
        const float x = std::max(std::fabs(lo.x), std::fabs(hi.x)), z = std::max(std::fabs(lo.z), std::fabs(hi.z));
        f.radius = std::sqrt(x * x + z * z);
        f.rise = std::max(hi.y, 0.0f);
        f.drop = std::min(lo.y, 0.0f);
        const float dx = hi.x - lo.x, dy = hi.y - lo.y, dz = hi.z - lo.z;
        f.across = std::sqrt(dx * dx + dy * dy + dz * dz) * v.max_height / std::max(v.mesh_height, 1e-4f);
        f.loaded = static_cast<std::uint32_t>(m->lods.size());
        const std::uint32_t levels = std::clamp<std::uint32_t>(table_->plants[p].levels, 1u, kMaxLevels);
        f.levels = table_->plants[p].own ? levels : std::clamp(f.loaded, 1u, levels);
        for (std::uint32_t l = 0; l < f.levels && key + l < bake_->keys.size(); ++l) {
            const KeyBake& at = bake_->keys[key + l];
            const rn::GpuMesh* mesh = rnd_->meshes().mesh(at.mesh);
            if (mesh == nullptr || at.level >= mesh->lods.size()) continue;
            f.fraction[l] = mesh->lods[at.level].screen_fraction;
            f.triangles[l] = mesh->lods[at.level].index_count / 3;
        }
        changed = changed || before[p].radius != f.radius || before[p].rise != f.rise || before[p].drop != f.drop;
    }
    return changed;
}

void Casters::take_wind(const CasterFrame& f) {
    const bool primary = f.primary;
    const float step = wind_step(f.wind), before = wind_;
    // how gusty it is and how open the ground lies go up in eighths, so a weather that changes slowly moves few plants between the tiles
    const double gusty = std::ceil(f.gusts.gustiness * 8) / 8;
    const float open = std::ceil(f.open * 8) / 8;
    if (gusts_.active != f.gusts.active || (f.gusts.active && (gusts_.gustiness != gusty || open_ != open))) settles_ = 2 * rn::kSunTurnBands;
    gusts_ = f.gusts;
    gusts_.gustiness = gusty;
    open_ = open;
    if (primary) {
        const double since = std::clamp(f.seconds - seconds_, 0.0, 1.0);
        seconds_ = f.seconds;
        // the wave's own way by the metres the wind has blown and that of the change of wind, whatever made it: no more than from one end of the sway to the other
        const float speed = std::min(f.wind, kFullWind), k = f.wind > 0 ? speed / f.wind : 0.0f, x = f.wind_x * k, z = f.wind_z * k;
        const double cycles = static_cast<double>(wave_rate(1, table_->source.wavelength)) * f.blown;
        const float wave = kTwoPi * kGustRate * static_cast<float>(std::min(std::fabs(cycles - cycles_), 1.0)), least = std::min(speed, std::hypot(blown_[0], blown_[1]));
        const float blown = kBend * (least * std::min(wave, 2.0f) + 2.0f * std::hypot(x - blown_[0], z - blown_[1]));
        for (std::size_t p = 0; p < plant_casts_.size(); ++p) {
            const VegetationPlant& v = table_->source.plants[p];
            if (plant_casts_[p] != 0) ways_[p] = v.max_height * std::max(blown * v.wind, 0.5f * front_bend(v, table_->source.gust_share, gusts_, open_).rate * static_cast<float>(since));
        }
        blown_[0] = x;
        blown_[1] = z;
        cycles_ = cycles;
        if (settles_ > 0) --settles_;
    }
    if (step >= wind_ || !primary) {
        wind_ = std::max(wind_, step);
        if (primary) { quiet_ = 0; lull_ = 0; }
    } else {
        lull_ = std::max(lull_, step);
        if (++quiet_ < kLullFrames) return;
        wind_ = lull_;
        quiet_ = 0;
        lull_ = 0;
    }
    if (wind_ != before) settles_ = 2 * rn::kSunTurnBands;
}

std::uint16_t Casters::kind_of(const Record& r) const noexcept {
    const std::uint32_t plant = record_plant(r), height = std::max(height_share(least_[plant], r), 1u);
    return static_cast<std::uint16_t>(plant | (height - 1) * kHeights / kWholeHeight << 10 | (record_still(r) ? kStill : 0u));
}

Casters::Hold Casters::hold(std::uint16_t kind, float texel) const noexcept {
    const Form& f = forms_[row_of(kind)];
    if (f.always) return Hold::Always;
    // a lower plant answers a gust sooner, so its way in a turn stays the tallest one's
    if (f.sway * top_of(kind) <= sway_texels_ * texel) return Hold::Rests;
    return f.travel <= sway_texels_ * texel ? Hold::Turns : Hold::Sways;
}

std::uint32_t Casters::mesh_level(std::uint16_t kind, const rn::ShadowView& view, unsigned step) const noexcept {
    if (table_->plants[row_of(kind)].own || view.level == 0 || view.camera_levels || shadow_lod_threshold_ <= 0) return 0;
    const Form& f = forms_[row_of(kind)];
    const float radius = 0.5f * f.across * top_of(kind);
    return rn::shadow_mesh_level(0, f.levels, radius * radius, rn::shadow_lod_span2(view.texel_world * rn::level_error(step), shadow_lod_threshold_),
                                 [&](std::uint32_t l) { return f.fraction[l]; });
}

std::uint32_t Casters::screen_level(const Record& r, const GridEye& eye, const CasterSite& s) const noexcept {
    const std::uint32_t plant = record_plant(r);
    return std::min(camera_level(frame_.plants[plant], height_share(least_[plant], r), place_distance2(eye, s.chunk_x, s.chunk_z, quads_, r)), forms_[plant].levels - 1);
}

Box Casters::plant_box(const Record& r, float x, float base, float z, bool sways) const noexcept {
    const std::uint32_t plant = record_plant(r);
    const VegetationPlant& v = table_->source.plants[plant];
    const Form& f = forms_[plant];
    const float height = (v.min_height + (v.max_height - v.min_height) * share(record_size(r))) * share(record_growth(r)), scale = height / std::max(v.mesh_height, 1e-4f);
    const float gx = (static_cast<float>((r.w[3] >> 8) & 0xFFu) - 128.0f) * slope_, gz = (static_cast<float>((r.w[3] >> 16) & 0xFFu) - 128.0f) * slope_;
    const float lean = std::max(f.rise, -f.drop) * scale * v.lean / std::sqrt(1.0f + gx * gx + gz * gz), unit = static_cast<float>(spacing_) / 128.0f;
    const float px = x + static_cast<float>(record_x(r)) * unit, pz = z + static_cast<float>(record_z(r)) * unit;
    const float py = base + static_cast<float>(static_cast<double>(record_height(r)) * (quantum_ / 256.0)) - v.sink;
    const float out = f.radius * scale + (sways ? f.sway * (height / std::max(v.max_height, 1e-4f)) : 0.0f), ax = out + std::fabs(gx) * lean, az = out + std::fabs(gz) * lean;
    // an upright plant's foot follows the slope under its width
    const float foot = (1.0f - v.lean) * f.radius * scale * std::hypot(gx, gz);
    return Box{{px - ax, py + f.drop * scale - std::min(foot, kFootFall), pz - az}, {px + ax, py + std::max(f.rise * scale, std::min(foot, kFootRise)), pz + az}};
}

Box Casters::block_box(const Block& b, const CasterSite& s) const noexcept {
    float sway = 0;
    for (const std::uint16_t k : b.kinds) sway = std::max(sway, (k & kStill) != 0 ? 0.0f : forms_[row_of(k)].sway * top_of(k));
    return Box{{s.x + b.lo.x - sway, base_ + b.lo.y - lift_, s.z + b.lo.z - sway}, {s.x + b.hi.x + sway, base_ + b.hi.y + lift_, s.z + b.hi.z + sway}};
}

void Casters::finish(Block& b) const {
    b.kinds.clear();
    b.heights.clear();
    b.content = 0;
    Box all{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
    for (const Record& r : b.records) {
        const std::uint16_t kind = kind_of(r);
        const std::uint32_t height = height_share(least_[record_plant(r)], r);
        const auto at = std::lower_bound(b.kinds.begin(), b.kinds.end(), kind);
        const auto span = b.heights.begin() + (at - b.kinds.begin());
        if (at != b.kinds.end() && *at == kind) *span = {std::min((*span)[0], height), std::max((*span)[1], height)};
        else { b.heights.insert(span, {height, height}); b.kinds.insert(at, kind); }
        const std::uint64_t words[2] = {(std::uint64_t{r.w[1]} << 32) | r.w[0], (std::uint64_t{r.w[3]} << 32) | (r.w[2] & ~kSlotBits)};
        b.content = core::hash_combine(core::hash_combine(b.content + 1, words[0]), words[1]);
        all = around(all, plant_box(r, 0, 0, 0, false));
    }
    if (b.records.empty()) all = Box{};
    b.lo = all.lo;
    b.hi = all.hi;
    b.stale = false;
}

Casters::Stood Casters::stand_at(const Record& r, const GridEye& eye, const GridEye& screen, const CasterSite& s) const noexcept {
    const PlantFrame& p = frame_.plants[record_plant(r)];
    const std::uint64_t d2 = place_distance2(eye, s.chunk_x, s.chunk_z, quads_, r);
    const std::uint32_t keep = past_pixels(p, height_share(p.least, r), d2) ? kNoKeep : caster_keep(p, d2);
    const auto held2 = p.own ? place_distance2(screen, s.chunk_x, s.chunk_z, quads_, r) : d2;
    const PlaceLevel at = p.own ? place_level(p, r, held2) : PlaceLevel{0, record_rank(r)};
    if (keep == kNoKeep || at.level == kNoLevel || at.rank > keep) return {};
    float fade = rank_fade(p, at.rank, static_cast<std::uint32_t>(d2));
    if (p.own) fade = std::min(fade, level_growth(p, r, held2));
    const auto steps = static_cast<std::uint32_t>(fade * kRankBand + 0.5f);
    return steps == 0 ? Stood{} : Stood{steps, at.level};
}

// between two levels the one before shrinks away in the first half, the next grows in the second
Casters::Stood Casters::Stand::at(std::uint32_t frames) const noexcept {
    if (steady()) return is;
    if (was.steps == 0 || is.steps == 0 || was.level == is.level) return {fade_step(was.steps, is.steps, frames), is.steps != 0 ? is.level : was.level};
    constexpr std::uint32_t kHalf = kFadeFrames / 2;
    return frames < kHalf ? Stood{fade_step(was.steps, 0, 2 * frames), was.level} : Stood{fade_step(0, is.steps, 2 * (frames - kHalf)), is.level};
}

Casters::Stand Casters::stand_of(const Block& b, const Record& r, const CasterSite& s) const noexcept {
    Stand out;
    out.is = b.casts ? stand_at(r, b.eye, b.level_eye, s) : Stood{};
    out.was = b.fades == 0 ? out.is : b.cast ? stand_at(r, b.before, b.before_level, s) : Stood{};
    return out;
}

Casters::Shown Casters::show(const Block& b, const CasterSite& s) const {
    Shown out;
    for (const std::uint16_t k : b.kinds) out.kinds.push_back({k, 0, 0, {}});
    for (const Record& r : b.records) {
        const Stand st = stand_of(b, r, s);
        if (!st.steady()) { ++out.fading; continue; }
        if (st.is.steps == 0) continue;
        const auto at = std::lower_bound(out.kinds.begin(), out.kinds.end(), kind_of(r), [](const Kind& a, std::uint16_t v) { return a.kind < v; });
        const std::uint64_t words[2] = {(std::uint64_t{r.w[1]} << 32) | r.w[0], (std::uint64_t{r.w[3]} << 32) | (r.w[2] & ~kSlotBits)};
        at->places = core::hash_combine(core::hash_combine(at->places + 1, words[0]), words[1] + st.is.steps + (std::uint64_t{st.is.level} << 8));
        const std::uint32_t level = frame_.plants[record_plant(r)].own ? 0u : screen_level(r, b.screen, s);
        if (level != 0) at->levels[level - 1] = core::hash_combine(at->levels[level - 1], at->count + 1u);
        ++at->count;
        ++out.count;
    }
    std::erase_if(out.kinds, [](const Kind& k) { return k.count == 0; });
    return out;
}

std::uint64_t Casters::span_of(const Block& b, const CasterSite& s) const {
    const SquaredSpan d = block_distance2(screen_, s.chunk_x, s.chunk_z, quads_, s.block);
    std::uint64_t h = 0x5645475350414E53ull;
    for (std::size_t k = 0; k < b.kinds.size(); ++k) {
        const std::uint16_t kind = b.kinds[k];
        const PlantFrame& f = frame_.plants[row_of(kind)];
        if (f.own) continue;  // its places draw the level they stand at
        const std::uint32_t level = camera_level(f, b.heights[k][1], d.least);
        if (level != camera_level(f, b.heights[k][0], d.greatest)) return 0;
        h = core::hash_combine(h, (std::uint64_t{kind} << 32) | level);
    }
    return h == 0 ? 1 : h;
}

bool Casters::walked(const Block& b, const CasterSite& s) const noexcept {
    const auto way = [](std::int32_t a, std::uint32_t x, std::int32_t c, std::uint32_t y) { return (std::int64_t{a} - c) * kEyeUnits + std::int64_t{x} - std::int64_t{y}; };
    const std::int64_t x = way(eye_.chunk_x, eye_.x, b.eye.chunk_x, b.eye.x), z = way(eye_.chunk_z, eye_.z, b.eye.chunk_z, b.eye.z);
    return static_cast<std::uint64_t>(x * x + z * z) * (kHeld * kHeld) > block_distance2(b.eye, s.chunk_x, s.chunk_z, quads_, s.block).least;
}

void Casters::take_slot(std::uint32_t slot, std::uint32_t blocks) {
    for (Block& b : blocks_[slot]) if (b.shown.count != 0) drop(b);
    blocks_[slot].assign(blocks, Block{});
}

void Casters::touch(std::uint32_t slot, std::uint32_t block) {
    if (block < blocks_[slot].size()) blocks_[slot][block].stale = blocks_[slot][block].touched = true;
}

void Casters::drop(Block& b) {
    gone_.push_back(Change{b.box, {}, {}});
    for (const Kind& k : b.shown.kinds) gone_.back().kinds.push_back(k.kind);
    b.shown = Shown{};
    b.casts = b.cast = false;
    b.fades = 0;
    b.span = 0;
}

void Casters::adopt(Block& b, const CasterSite& s, Shown now) {
    Change c;
    // the kinds whose places differ, in either set
    auto a = b.shown.kinds.begin();
    auto n = now.kinds.begin();
    while (a != b.shown.kinds.end() || n != now.kinds.end()) {
        if (n == now.kinds.end() || (a != b.shown.kinds.end() && a->kind < n->kind)) { c.kinds.push_back((a++)->kind); continue; }
        if (a == b.shown.kinds.end() || n->kind < a->kind) { c.kinds.push_back((n++)->kind); continue; }
        if (a->places != n->places || a->count != n->count) c.kinds.push_back(a->kind);
        else for (std::uint32_t l = kMaxLevels - 1; l > 0; --l) {
            if (a->levels[l - 1] == n->levels[l - 1]) continue;
            c.screen.push_back({a->kind, l});
            break;
        }
        ++a;
        ++n;
    }
    const Box box = block_box(b, s);
    c.box = b.shown.count == 0 ? box : now.count == 0 ? b.box : around(b.box, box);
    changed_.push_back(std::move(c));
    b.shown = std::move(now);
    b.box = box;
}

void Casters::look(const CasterFrame& f) {
    JAGE_PROFILE_ZONE("vegetation.casters", "vegetation");
    ++looks_;
    changed_.clear();
    now_.clear();
    kept_.clear();
    count_ = 0;
    primary_ = f.primary;
    base_ = f.base;
    shadow_lod_threshold_ = f.shadow_lod_threshold;
    if (sway_texels_ != f.sway_texels) { sway_texels_ = f.sway_texels; settles_ = 2 * rn::kSunTurnBands; }
    relief_ = f.relief;
    lift_ = f.lift;
    eye_ = f.eye;
    screen_ = f.error_step != 0 ? f.screen : f.eye;
    frame_ = f.cull != nullptr ? *f.cull : CullFrame{};
    error_step_ = f.error_step;
    full_plants_.assign(f.full_plants.begin(), f.full_plants.end());
    sites_.assign(f.sites.begin(), f.sites.end());
    std::sort(sites_.begin(), sites_.end(), [](const CasterSite& a, const CasterSite& b) { return a.gz != b.gz ? a.gz < b.gz : a.gx < b.gx; });
    take_wind(f);
    if (take_forms()) for (std::vector<Block>& slot : blocks_) for (Block& b : slot) if (!b.stale) finish(b);
    std::vector<std::size_t> grow;
    for (std::size_t i = 0; i < sites_.size(); ++i) {
        const CasterSite& s = sites_[i];
        const Block& b = blocks_[s.slot][s.block];
        if (b.stale && s.ready && (s.in_reach || b.shown.count != 0)) grow.push_back(i);
    }
    over_jobs("vegetation.casters", grow.size(), 8, [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            Block& b = blocks_[sites_[grow[i]].slot][sites_[grow[i]].block];
            f.grow(sites_[grow[i]], b.records);
            finish(b);
        }
    });
    if (f.primary) {
        ++steps_;
        std::uint64_t tables = (f.casting ? 1u : 0u) | (std::uint64_t{error_step_} << 1);
        for (std::size_t p = 0; p < frame_.plants.size(); ++p) {
            if (plant_casts_[p] == 0) continue;
            tables = core::hash_combine(tables, (std::uint64_t{frame_.plants[p].caster2} << 32) | frame_.plants[p].step2);
            for (const std::uint8_t k : frame_.plants[p].keep) tables = core::hash_combine(tables, k);
            const PlantFrame& plant = frame_.plants[p];
            tables = core::hash_combine(tables, (std::uint64_t{plant.pixel_d2} << 32) | plant.shift[kMaxLevels - 1]);
            for (std::uint32_t l = 0; plant.own && l + 1 < plant.levels; ++l) {
                tables = core::hash_combine(tables, (std::uint64_t{plant.level_d2[l]} << 32) | plant.band_d2[l]);
                tables = core::hash_combine(tables, (std::uint64_t{plant.shift[l]} << 32) | (plant.by_height[l] ? 1u << 16 : 0u) | plant.ranks[l]);
            }
        }
        // a cut, a jump of the eye and other reaches change every block at once, a walk an eighth of the circle a frame
        const auto apart = [](std::int32_t a, std::uint32_t x, std::int32_t b, std::uint32_t y) { return std::fabs((static_cast<double>(a) - b) * kEyeUnits + static_cast<double>(x) - static_cast<double>(y)); };
        const double jump = kJump * kEyeUnits / std::max(spacing_ * std::max(quads_, 1u), 1e-6);
        const bool all = !looked_ || f.cut || tables != tables_ || apart(eye_.chunk_x, eye_.x, last_.chunk_x, last_.x) > jump || apart(eye_.chunk_z, eye_.z, last_.chunk_z, last_.z) > jump;
        tables_ = tables;
        looked_ = true;
        last_ = eye_;
        for (const CasterSite& s : sites_) {
            Block& b = blocks_[s.slot][s.block];
            b.seen = looks_;
            if (b.stale) { b.touched = b.touched && !s.ready; continue; }  // not grown again yet: the levels keep what stood there
            const bool at_once = all || b.touched;
            const bool turn = at_once || eighth_of(eye_, s, quads_) == steps_ % kWalkFrames || steps_ - b.turned >= kWalkFrames;
            b.touched = false;
            if (b.fades != 0 && b.fades < kFadeFrames) ++b.fades;
            if (!turn) continue;
            b.turned = steps_;
            bool places = at_once;
            if (at_once) {
                b.eye = eye_;
                b.level_eye = screen_;
                b.casts = s.in_reach;
                b.fades = 0;
            } else if (b.fades == kFadeFrames) {
                b.fades = 0;
                places = true;
            } else if (b.fades == 0 && (s.in_reach != b.casts || walked(b, s))) {
                b.before = std::exchange(b.eye, eye_);
                b.before_level = std::exchange(b.level_eye, screen_);
                b.cast = std::exchange(b.casts, s.in_reach);
                b.fades = 1;
                places = std::any_of(b.records.begin(), b.records.end(), [&](const Record& r) { return !stand_of(b, r, s).steady(); });
                if (!places) b.fades = 0;
            }
            const std::uint64_t span = span_of(b, s);
            b.screen = screen_;
            if (!places && span != 0 && span == b.span) continue;
            b.span = span;
            Shown now = show(b, s);
            b.shown.fading = now.fading;
            if (now.kinds != b.shown.kinds) adopt(b, s, std::move(now));
        }
        for (std::vector<Block>& slot : blocks_) for (Block& b : slot) if (b.shown.count != 0 && b.seen != looks_) drop(b);
        changed_.insert(changed_.end(), std::make_move_iterator(gone_.begin()), std::make_move_iterator(gone_.end()));
        gone_.clear();
        for (const CasterSite& s : sites_) {
            Block& b = blocks_[s.slot][s.block];
            if (b.shown.count == 0) continue;
            b.box = block_box(b, s);
            kept_.push_back({&b, &s});
        }
    }
    for (const CasterSite& s : sites_) {
        const Block& b = blocks_[s.slot][s.block];
        if (!(s.in_reach || (f.primary && (b.casts || b.fades != 0))) || !s.ready || b.stale || b.records.empty()) continue;
        now_.push_back({&b, &s});
        count_ += f.primary ? b.shown.count + b.shown.fading : static_cast<std::uint64_t>(std::count_if(b.records.begin(), b.records.end(), [&](const Record& r) { return stand_at(r, eye_, screen_, s).steps != 0; }));
    }
}

void Casters::boxes(std::vector<Box>& out) const {
    for (const Place& at : now_) out.push_back(block_box(*at.block, *at.site));
    if (primary_) for (const Place& at : kept_) if (at.block->stale || !at.site->ready) out.push_back(at.block->box);
}

void Casters::level(const rn::ShadowView& v, rn::VegetationLevel& out) const {
    std::vector<Hold> holds(forms_.size() * kHeights, Hold::Rests);
    std::vector<std::uint32_t> levels(holds.size(), 0);
    out.record = core::hash_combine(core::hash_combine(0x56454745ull, serial_), relief_);
    for (std::size_t p = 0; p < forms_.size(); ++p) {
        if (plant_casts_[p] == 0) continue;
        const auto plant = static_cast<std::uint32_t>(p);
        const std::uint32_t key = table_->plants[p].first_key;
        std::uint64_t all = 0;  // per height two bits of the tile and two of the mesh level
        for (std::uint32_t h = 0; h < kHeights; ++h) {
            const auto kind = static_cast<std::uint16_t>(plant | h << 10);
            const Hold how = holds[form_index(kind)] = hold(kind, v.texel_world);
            const std::uint32_t level = levels[form_index(kind)] = mesh_level(kind, v, error_step_);
            // Rests and Turns stand in the same tile: a wind that turns the one into the other changes the level a band at a time
            all = all << 4 | (how == Hold::Always ? 2u : how == Hold::Sways ? 1u : 0u) << 2 | level;
        }
        out.record = core::hash_combine(core::hash_combine(out.record, (std::uint64_t{plant} << 32) | std::min(forms_[p].loaded, 255u)), all);
        if (key >= bake_->keys.size() || bake_->keys[key].class_row >= bake_->classes.size()) continue;
        for (std::uint32_t l = 0; l < forms_[p].levels && key + l < bake_->keys.size(); ++l) {
            const KeyBake& part = bake_->keys[key + l];
            out.record = core::hash_combine(out.record, part.page);
            if (table_->plants[p].own) out.record = core::hash_combine(out.record, part.mesh);
        }
        out.record = core::hash_combine(out.record, (std::uint64_t{std::bit_cast<std::uint32_t>(forms_[p].radius)} << 32) | std::bit_cast<std::uint32_t>(forms_[p].rise));
        const std::uint32_t material = bake_->classes[bake_->keys[key].class_row].material;
        out.record = core::hash_combine(core::hash_combine(out.record, (std::uint64_t{material} << 32) | bake_->keys[key].mesh), rnd_->materials().revision(material));
    }
    const auto moves = [&](std::uint16_t kind) { const Hold h = holds[form_index(kind)]; return h == Hold::Always || (h == Hold::Sways && (kind & kStill) == 0); };
    // the bands go round once while the tip that travels furthest crosses a texel; a wind that turned rest into turns or back has them go round at once
    for (const Place& at : kept_)
        for (const Kind& k : at.block->shown.kinds) {
            const Hold h = holds[form_index(k.kind)];
            if ((k.kind & kStill) != 0 || (h != Hold::Turns && h != Hold::Rests)) continue;
            if (h == Hold::Turns) out.turn = std::max(out.turn, static_cast<float>(rn::kSunTurnBands) * ways_[row_of(k.kind)] / (sway_texels_ * v.texel_world));
            if (settles_ > 0) out.turn = std::max(out.turn, 1.0f);
        }
    if (out.turn > 0)
        for (const Place& at : kept_) {
            std::uint64_t rest = 0;
            for (const Kind& k : at.block->shown.kinds) if (!moves(k.kind)) rest += k.count;
            if (rest == 0) continue;
            out.resting.push_back(at.block->box);
            out.work.push_back(rest);
        }
    // A camera switch hidden by the ring's coarser mesh leaves the kept tile alone.
    const auto visible = [&](const ScreenChange& x) { return !moves(x.kind) && x.level > levels[form_index(x.kind)]; };
    for (const Change& c : changed_)
        if (!std::all_of(c.kinds.begin(), c.kinds.end(), moves) || std::any_of(c.screen.begin(), c.screen.end(), visible)) out.changed.push_back(c.box);
    for (const Place& at : now_) {
        const CasterSite& s = *at.site;
        const Shown& shown = at.block->shown;
        if (shown.fading == 0 && std::none_of(shown.kinds.begin(), shown.kinds.end(), [&](const Kind& k) { return moves(k.kind); })) continue;
        out.moving.push_back(block_box(*at.block, s));
        const std::uint64_t what = core::hash_combine(at.block->content, fade_step(0, kFullFade, at.block->fades));
        out.moving_keys.push_back(core::hash_combine(core::hash_combine(core::hash_combine(0x5645474341535452ull, static_cast<std::uint64_t>(s.gx)), static_cast<std::uint64_t>(s.gz)), what));
    }
}

void Casters::list(std::span<const rn::ProceduralShadowView> views, std::vector<CasterList>& out, rn::TriangleDemand* demand) const {
    JAGE_PROFILE_ZONE("vegetation.shadow-lists", "vegetation");
    out.assign(views.size(), CasterList{});
    std::vector<rn::TriangleDemand> costs(demand != nullptr ? views.size() : 0);
    const auto one = [&](const rn::ProceduralShadowView& view, CasterList& o, std::size_t index) {
        const rn::ShadowView& v = *view.view;
        o.view = view.index;
        o.level = v.level;
        o.layer = v.layer;
        o.strip = v.strip;
        struct How { Hold hold = Hold::Rests; std::uint32_t level = 0; };
        std::vector<How> how(forms_.size() * kHeights);
        for (std::size_t i = 0; i < how.size(); ++i) {
            const auto kind = static_cast<std::uint16_t>(i / kHeights | i % kHeights << 10);
            if (plant_casts_[row_of(kind)] != 0) how[i] = {hold(kind, v.texel_world), mesh_level(kind, v, error_step_)};
        }
        std::vector<std::pair<std::uint32_t, Record>> listed;
        const auto take = [&](const std::vector<Place>& places, bool resting) {
            for (const Place& at : places) {
                const Block& b = *at.block;
                const CasterSite& s = *at.site;
                const Box all = block_box(b, s);
                if (!view.casts(all.lo, all.hi)) continue;
                for (const Record& r : b.records) {
                    const std::uint16_t kind = kind_of(r);
                    const How& h = how[form_index(kind)];
                    const bool still = h.hold == Hold::Rests || h.hold == Hold::Turns || (h.hold == Hold::Sways && record_still(r));
                    if (still ? !resting && (!v.kept || b.fades == 0) : resting) continue;
                    const Stood here = v.kept ? Stood{} : stand_at(r, eye_, screen_, s);
                    const Stand st = v.kept ? stand_of(b, r, s) : Stand{here, here};
                    const Stood at_it = st.at(b.fades);
                    if (at_it.steps == 0 || (still && st.steady()) != resting) continue;
                    Box box = plant_box(r, s.x, base_, s.z, h.hold != Hold::Rests && !record_still(r));
                    box.lo.y -= lift_;
                    box.hi.y += lift_;
                    if (!view.casts(box.lo, box.hi)) continue;
                    Record c = r;
                    c.w[2] = (r.w[2] & ~(0xFFu << 14)) | (at_it.steps - 1) << 14 | (h.hold == Hold::Rests ? 1u << 30 : 0u) | 1u << 31;
                    const std::uint32_t p = record_plant(r);
                    const auto& eye = v.kept && resting ? b.screen : screen_;
                    const Form& form = forms_[p];
                    const std::uint32_t level = table_->plants[p].own ? at_it.level : h.level + 1 == form.levels ? h.level : std::max(h.level, screen_level(r, eye, s));
                    listed.emplace_back(table_->plants[p].first_key + level, c);
                    if (demand == nullptr || p >= full_plants_.size()) continue;
                    if (form.levels == 1) { costs[index].fixed(form.triangles[0]); continue; }
                    if (table_->plants[p].own) {
                        const auto range = place_distance2(v.kept ? b.eye : eye_, s.chunk_x, s.chunk_z, quads_, r);
                        const auto held2 = place_distance2(v.kept ? b.level_eye : screen_, s.chunk_x, s.chunk_z, quads_, r);
                        if (range > full_plants_[p].caster2) { costs[index].fixed(form.triangles[level]); continue; }
                        costs[index].levels([&](unsigned i) { return kept_level(plant_at_error(full_plants_[p], i), r, static_cast<std::uint32_t>(range), held2); },
                                            [&](unsigned l) { return l == kNoLevel ? 0u : form.triangles[l]; });
                        continue;
                    }
                    const auto d2 = place_distance2(eye, s.chunk_x, s.chunk_z, quads_, r);
                    const std::uint32_t height = height_share(least_[p], r);
                    if (camera_level(full_plants_[p], height, d2) >= form.levels - 1) { costs[index].fixed(form.triangles[form.levels - 1]); continue; }
                    costs[index].levels([&](unsigned i) {
                        const auto camera = camera_level(plant_at_error(full_plants_[p], i), height, d2);
                        return std::max(mesh_level(kind, v, i), std::min(camera, form.levels - 1));
                    }, [&](unsigned l) { return form.triangles[l]; });
                }
            }
        };
        if (v.layer != 2) take(v.kept ? kept_ : now_, true);
        if (v.layer != 1) take(now_, false);
        Lists& l = o.plants;
        l.counts.assign(table_->keys, 0);
        l.offsets.assign(table_->keys, 0);
        for (const auto& [k, r] : listed) ++l.counts[k];
        for (std::uint32_t k = 1; k < table_->keys; ++k) l.offsets[k] = l.offsets[k - 1] + l.counts[k - 1];
        l.instances.assign(listed.size(), Record{});
        std::vector<std::uint32_t> next = l.offsets;
        for (const auto& [k, r] : listed) l.instances[next[k]++] = r;
    };
    over_jobs("vegetation.shadow-lists", views.size(), 1, [&](std::size_t begin, std::size_t end) { for (std::size_t i = begin; i < end; ++i) one(views[i], out[i], i); });
    if (demand != nullptr) for (const auto& cost : costs) demand->include(cost);
}

}  // namespace jage::vegetation
