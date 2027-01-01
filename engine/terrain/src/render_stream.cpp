// A streamed world's terrain in a client (manual 42, "Streaming"): far tiles resident, chunk tiles built on jobs and uploaded in budget.
#include "jage/core/profile_stream.hpp"
#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/terrain/streamed.hpp"
#include "render_internal.hpp"

namespace jage::terrain {

namespace {
enum class TileState : std::uint8_t { Building = 0, Built = 1, Drawn = 2, Missed = 3, Failed = 4 };  // Missed: the far terrain draws it
}  // namespace

struct StreamedTerrain::Impl {
    struct Tile {
        std::uint32_t chunk = 0, cx = 0, cz = 0;
        std::atomic<TileState> state{TileState::Building};
        jobs::Counter done;
        RenderTile tile;
        std::string error;
        // the section's bytes, so a release waits for no job
        streaming::ClientTerrainHead head{};
        std::vector<std::uint16_t> codes;
        std::vector<std::uint8_t> quads;
        std::vector<std::uint16_t> blend;
        bool replaces = false;  // its cell's old tile draws until this one is added
    };
    std::vector<std::unique_ptr<Tile>> retired;                      // released while building, freed once their job ended
    std::vector<std::uint8_t> far_bytes;
    streaming::FarTerrain far;
    scene::WorldTerrain near_t, far_t;
    scene::WorldGrid grid, far_grid;
    std::unique_ptr<TerrainRenderer> near, far_r;
    rhi::Device* device = nullptr;
    mutable std::mutex mutex;
    std::unordered_map<std::uint32_t, std::unique_ptr<Tile>> tiles;  // by chunk, under the mutex
    std::deque<std::uint32_t> order;                                 // chunks in request order, built ones leave at their upload
    std::vector<std::pair<std::uint32_t, std::uint32_t>> leaving;    // released tiles' cells, removed at the next upload step
    std::unordered_map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> renewed;  // by chunk, the cells whose old tile draws on
    std::deque<std::uint32_t> waiting;                               // built tiles that found no slot, added when one frees
    std::vector<RenderTile> far_tiles;  // built, not added yet: the last is the next
    StreamedTerrainCounters c;
    std::atomic<std::int64_t> build_max{0};

    void let_go(std::uint32_t chunk, bool renew);
    void build(Tile& t) {
        const std::int64_t t0 = platform::thread_cpu_ns();
        const bool ok = tile_from_codes(near_t, t.cx, t.cz, t.codes, t.head.apron, t.quads, t.tile, t.error, t.blend);
        t.codes = {};
        t.quads = {};
        t.blend = {};
        t.state.store(ok ? TileState::Built : TileState::Failed, std::memory_order_release);
        const std::int64_t ns = platform::thread_cpu_ns() - t0;
        std::int64_t prev = build_max.load(std::memory_order_relaxed);
        while (ns > prev && !build_max.compare_exchange_weak(prev, ns, std::memory_order_relaxed)) {}
    }
    // a built tile into a slot: drawn, or the far terrain keeps the cell when every slot is taken
    std::uint64_t add(Tile& t) {
        const std::uint64_t bytes = tile_upload_bytes(near_t.samples);
        if (std::exchange(t.replaces, false)) { near->remove(t.cx, t.cz); ++c.removed; }
        if (t.state.load(std::memory_order_acquire) == TileState::Failed) {
            ++c.failed;
            core::emit(core::Severity::Error, "terrain", "chunk " + std::to_string(t.chunk) + ": " + t.error);
            t.state.store(TileState::Missed, std::memory_order_release);  // the far terrain keeps drawing the cell
            return 0;
        }
        // a cell released and asked for again since the last step: its old tile leaves first
        if (const auto it = std::find(leaving.begin(), leaving.end(), std::pair{t.cx, t.cz}); it != leaving.end()) { near->remove(t.cx, t.cz); ++c.removed; leaving.erase(it); }
        if (near->slot_free()) {
            std::string error;
            if (near->add(std::move(t.tile), error)) { t.state.store(TileState::Drawn, std::memory_order_release); ++c.added; return bytes; }
            ++c.failed;
            core::emit(core::Severity::Error, "terrain", "chunk " + std::to_string(t.chunk) + ": " + error);
            t.state.store(TileState::Missed, std::memory_order_release);
            return 0;
        }
        if (t.state.load(std::memory_order_acquire) != TileState::Missed) { ++c.slot_misses; waiting.push_back(t.chunk); }
        t.state.store(TileState::Missed, std::memory_order_release);
        return 0;
    }
};

StreamedTerrain::StreamedTerrain(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

StreamedTerrain::~StreamedTerrain() {
    std::optional<core::LoadWait> held;
    if (!closed()) held.emplace("the terrain tiles of a world that ends");
    for (const auto& [chunk, t] : impl_->tiles) jobs::wait(t->done);
    for (const auto& t : impl_->retired) jobs::wait(t->done);
}

void StreamedTerrain::close() {
    impl_->far_r.reset();
    impl_->near.reset();
}

bool StreamedTerrain::closed() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    return std::all_of(m.tiles.begin(), m.tiles.end(), [](const auto& t) { return t.second->done.done(); }) &&
           std::all_of(m.retired.begin(), m.retired.end(), [](const auto& t) { return t->done.done(); });
}

struct StreamedTerrain::Prepared {
    struct Staging {
        std::shared_ptr<detail::StagedTerrainMaterial> made = std::make_shared<detail::StagedTerrainMaterial>();
        std::shared_ptr<detail::StagedTerrainMaterial> far_made;  // the far terrain has no material: its slots' arrays alone
        std::string error;
        bool ok = false;
        std::uint32_t samples = 0, slots = 0, far_samples = 0, far_slots = 0;  // of the two pools; 0 slots: the terrain makes its own
        jobs::Counter done;
    };
    std::unique_ptr<Impl> impl = std::make_unique<Impl>();
    TerrainMaterial material;
    std::unique_ptr<Staging> staging;  // its job reads `material`

    ~Prepared() { if (staging != nullptr) jobs::wait(staging->done); }
};
void StreamedTerrain::PreparedDelete::operator()(Prepared* p) const noexcept { delete p; }

void StreamedTerrain::set_material_loaders(Prepared& prepared, renderer::MaterialTextureLoader load, renderer::MaterialTextureImportLoader import) {
    prepared.material.surface_texture_load = std::move(load);
    prepared.material.surface_texture_import_load = std::move(import);
}

StreamedTerrain::PreparedPtr StreamedTerrain::prepare(std::vector<std::uint8_t>&& far_bytes, const scene::WorldGrid& grid, TerrainMaterial given, std::uint32_t colour_texels, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.stream.prepare", "terrain");
    PreparedPtr out(new Prepared);
    Impl& m = *out->impl;
    TerrainMaterial& material = out->material;
    material = std::move(given);
    m.far_bytes = std::move(far_bytes);
    if (!streaming::read_far_terrain(m.far_bytes, m.far, error)) { error = "terrain.jagefar: " + error; return nullptr; }
    const streaming::FarTerrainHead& h = m.far.head;
    m.grid = grid;
    detail::init_far_geometry(h, m.near_t, m.far_t, m.far_grid);
    // Baked colour maps span the far tiles; external colour maps cover the world grid (colour_quads left 0).
    const bool external_cmap = material.prebaked.valid ? material.prebaked.colour_map_source : !material.colour_map_file.empty();
    if (!external_cmap) {
        material.colour_quads_x = h.count_x * (h.samples - 1) * h.stride;
        material.colour_quads_z = h.count_z * (h.samples - 1) * h.stride;
    }
    if (!material.prebaked.valid) {
        if (!material.colour_map_file.empty()) {
            if (!detail::load_colour_map_image(material.colour_map_file, material.colour_map_smoothness, material.colour_map, error)) return nullptr;
        } else if (material.colour_map.pixels.empty() && !material.layers.empty()) {
            if (!detail::bake_far_colour_map_image(m.far, m.far_t, m.far_grid, material, colour_texels, material.colour_map, error)) return nullptr;
        }
        auto encoded = std::make_shared<detail::EncodedTerrainMaterial>();
        if (!detail::build_layer_arrays(material, material.layer_size, material.normal_maps, encoded->layers, error, material.mask_maps)) return nullptr;
        const assets::Image& cmap = material.colour_map;
        if (!encoded->layers.records.empty() && cmap.width != 0 && cmap.pixels.size() == static_cast<std::size_t>(cmap.width) * cmap.height * 4 &&
            !detail::encode_colour_map_blob(cmap, assets::MipBuildCause::Terrain, encoded->colour, error, material.colour_map_srgb)) {
            if (!material.colour_map_file.empty()) error = material.colour_map_file + ": " + error;
            return nullptr;
        }
        material.encoded = std::move(encoded);
    }
    // tiles under kPatchQuads * kFarStride quads have no far terrain: a far node would span several of them
    if (h.tile_samples - 1 < kPatchQuads * h.stride) return out;
    m.far_tiles.resize(static_cast<std::size_t>(h.count_x) * h.count_z);
    for (std::uint32_t z = 0; z < h.count_z; ++z)
        for (std::uint32_t x = 0; x < h.count_x; ++x) {
            const std::uint32_t k = z * h.count_x + x;
            if (!tile_from_codes(m.far_t, x, z, m.far.codes[k], 1, m.far.quads[k], m.far_tiles[m.far_tiles.size() - 1 - k], error)) { error = "far tile " + std::to_string(x) + "_" + std::to_string(z) + ": " + error; return nullptr; }
        }
    return out;
}

namespace {
// The arrays of the near slots, then of the far ones, a pair a call; false once none is left.
bool make_pool(StreamedTerrain::Prepared::Staging& s, rhi::Device& device, const detail::TerrainStagePlan& plan) {
    if (s.slots != 0 && s.made->pool == nullptr) {
        s.made->pool = std::make_shared<detail::TerrainPool>(device, plan.slot_device, s.samples, s.slots);
        return true;
    }
    if (s.far_slots == 0 || s.far_made != nullptr) return false;
    s.far_made = std::make_shared<detail::StagedTerrainMaterial>();
    s.far_made->plan = plan;
    s.far_made->pool = std::make_shared<detail::TerrainPool>(device, plan.slot_device, s.far_samples, s.far_slots);
    return true;
}
}  // namespace

bool StreamedTerrain::step(renderer::Renderer& r, Prepared& prepared) {
    if (!staged(prepared) || !r.device().takes_work()) return false;
    if (prepared.staging == nullptr || !prepared.staging->ok) return true;
    Prepared::Staging& s = *prepared.staging;
    const detail::StagedTerrainMaterial& made = *s.made;
    if (!made.plan.slot_device || made.plan != detail::terrain_stage_plan(r)) return true;  // the job made all of it, or `create` lays it out again
    JAGE_PROFILE_ZONE("terrain.stream.step", "terrain");
    constexpr std::uint64_t kStepBytes = std::uint64_t{4} << 20;
    for (const auto& a : {made.albedo, made.normal, made.mask, made.colour}) if (a != nullptr && !r.textures().step_staged_array(*a, kStepBytes)) return false;
    return !make_pool(s, r.device(), made.plan);
}

void StreamedTerrain::stage(renderer::Renderer& r, Prepared& prepared, std::uint32_t slots) {
    if (prepared.staging != nullptr) return;
    prepared.staging = std::make_unique<Prepared::Staging>();
    Prepared::Staging* s = prepared.staging.get();
    s->samples = prepared.impl->near_t.samples;
    s->slots = slots;
    s->far_samples = prepared.impl->far_t.samples;
    s->far_slots = static_cast<std::uint32_t>(prepared.impl->far_tiles.size());
    const auto run = [s, material = &prepared.material, plan = detail::terrain_stage_plan(r), keywords = r.materials().global_keywords(), textures = &r.textures(), device = &r.device()] {
        detail::StagedTerrainMaterial& made = *s->made;
        s->ok = detail::stage_terrain_material(*material, plan, keywords, *textures, made, s->error);
        if (!s->ok || plan.slot_device) return;  // OpenGL ES and WebGPU make their textures and lists on the frame thread, in step
        for (const auto& a : {made.albedo, made.normal, made.mask, made.colour}) if (a != nullptr) textures->record_staged_array(*a);
        while (make_pool(*s, *device, plan)) {}
    };
    if (!jobs::started()) { run(); return; }
    jobs::run(jobs::JobDesc{.name = "terrain.stage", .subsystem = "terrain", .fn = run, .signal = &s->done, .top_level = true, .background = true, .ahead = true});
}

bool StreamedTerrain::staged(const Prepared& prepared) noexcept { return prepared.staging == nullptr || prepared.staging->done.done(); }

std::unique_ptr<StreamedTerrain> StreamedTerrain::create(renderer::Renderer& r, PreparedPtr prepared, std::uint32_t slots, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.stream.start", "terrain");
    TerrainMaterial far_material;
    if (prepared->staging != nullptr) {
        jobs::wait(prepared->staging->done);
        if (!prepared->staging->ok) { error = prepared->staging->error; return nullptr; }
        prepared->material.staged = std::move(prepared->staging->made);
        far_material.staged = std::move(prepared->staging->far_made);
    }
    std::unique_ptr<Impl> impl = std::move(prepared->impl);
    Impl& m = *impl;
    m.device = &r.device();
    m.near = TerrainRenderer::create(r, m.near_t, m.grid, slots, prepared->material, error);
    if (m.near == nullptr) return nullptr;
    // the layers' texels are copied: their memory goes on a job
    if (jobs::started()) {
        TerrainMaterial& done = prepared->material;
        jobs::run(jobs::JobDesc{.name = "terrain.release", .subsystem = "terrain", .fn = [table = std::make_shared<PrebakedTerrainLayers>(std::move(done.prebaked)), own = std::move(done.encoded)]() mutable {
            table.reset();
            own.reset();
        }, .top_level = true, .background = true});
    }
    m.c.far_tiles = 0;
    if (m.far_tiles.empty()) return std::unique_ptr<StreamedTerrain>(new StreamedTerrain(std::move(impl)));
    m.far_r = TerrainRenderer::create(r, m.far_t, m.far_grid, static_cast<std::uint32_t>(m.far_tiles.size()), far_material, error);
    if (m.far_r == nullptr) return nullptr;
    if (!m.far_r->set_far(*m.near, error)) return nullptr;
    m.near->set_morph_top(true);
    return std::unique_ptr<StreamedTerrain>(new StreamedTerrain(std::move(impl)));
}

bool StreamedTerrain::add_far(std::size_t most, std::string& error) {
    Impl& m = *impl_;
    for (; most != 0 && !m.far_tiles.empty(); --most) {
        RenderTile t = std::move(m.far_tiles.back());
        m.far_tiles.pop_back();
        const std::string name = std::to_string(t.cx) + "_" + std::to_string(t.cz);
        if (!m.far_r->add(std::move(t), error)) { error = "far tile " + name + ": " + error; return false; }
        ++m.c.far_tiles;
    }
    return true;
}

std::size_t StreamedTerrain::far_pending() const noexcept { return impl_->far_tiles.size(); }

std::unique_ptr<StreamedTerrain> StreamedTerrain::create(renderer::Renderer& r, std::vector<std::uint8_t>&& far_bytes, const scene::WorldGrid& grid, TerrainMaterial material, std::uint32_t slots,
                                                         std::uint32_t colour_texels, std::string& error) {
    PreparedPtr prepared = prepare(std::move(far_bytes), grid, std::move(material), colour_texels, error);
    if (prepared == nullptr) return nullptr;
    std::unique_ptr<StreamedTerrain> out = create(r, std::move(prepared), slots, error);
    if (out == nullptr || !out->add_far(~std::size_t{0}, error)) return nullptr;
    return out;
}

void StreamedTerrain::want(std::uint32_t chunk, std::uint32_t cx, std::uint32_t cz, const streaming::ClientTerrain& view) {
    Impl& m = *impl_;
    auto t = std::make_unique<Impl::Tile>();
    t->chunk = chunk; t->cx = cx; t->cz = cz;
    t->head = *view.head;
    t->codes.assign(view.codes.begin(), view.codes.end());
    t->quads.assign(view.quads.begin(), view.quads.end());
    t->blend.assign(view.blend.begin(), view.blend.end());
    Impl::Tile* raw = t.get();
    {
        const std::lock_guard lock(m.mutex);
        if (m.tiles.contains(chunk)) return;
        // released since the last upload step and asked for again: the old tile draws until this one is built
        if (const auto it = std::find(m.leaving.begin(), m.leaving.end(), std::pair{cx, cz}); it != m.leaving.end()) {
            m.leaving.erase(it);
            t->replaces = true;
        }
        if (m.renewed.erase(chunk) != 0) t->replaces = true;
        m.tiles.emplace(chunk, std::move(t));
        m.order.push_back(chunk);
        ++m.c.wanted;
    }
    jobs::JobDesc job;
    job.name = "terrain.tile";
    job.subsystem = "terrain";
    job.signal = &raw->done;
    job.background = true;
    job.fn = [&m, raw] { m.build(*raw); };
    jobs::run(std::move(job));
}

bool StreamedTerrain::ready(std::uint32_t chunk) const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.tiles.find(chunk);
    if (it == m.tiles.end()) return true;
    const TileState s = it->second->state.load(std::memory_order_acquire);
    return s == TileState::Drawn || s == TileState::Missed;
}

std::vector<std::uint32_t> StreamedTerrain::building() const {
    const std::lock_guard lock(impl_->mutex);
    return {impl_->order.begin(), impl_->order.end()};
}

void StreamedTerrain::Impl::let_go(std::uint32_t chunk, bool renew) {
    const std::lock_guard lock(mutex);
    const auto it = tiles.find(chunk);
    if (it == tiles.end()) return;
    std::unique_ptr<Tile> t = std::move(it->second);
    tiles.erase(it);
    std::erase(order, chunk);
    std::erase(waiting, chunk);
    if (t->replaces || t->state.load(std::memory_order_acquire) == TileState::Drawn) {
        if (renew) renewed[chunk] = {t->cx, t->cz};
        else leaving.emplace_back(t->cx, t->cz);
    }
    if (!t->done.done()) retired.push_back(std::move(t));
}

void StreamedTerrain::release(std::uint32_t chunk) { impl_->let_go(chunk, false); }
void StreamedTerrain::renew(std::uint32_t chunk) { impl_->let_go(chunk, true); }

void StreamedTerrain::drop_renewed(std::uint32_t chunk) {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    if (auto node = m.renewed.extract(chunk); !node.empty()) m.leaving.push_back(node.mapped());
}

void StreamedTerrain::finish(std::uint32_t chunk) {
    Impl& m = *impl_;
    Impl::Tile* t = nullptr;
    {
        const std::lock_guard lock(m.mutex);
        const auto it = m.tiles.find(chunk);
        if (it == m.tiles.end()) return;
        t = it->second.get();
    }
    {
        const core::LoadWait held("a streamed terrain tile");
        jobs::wait(t->done);
    }
    (void)settle(chunk);
}

bool StreamedTerrain::settle(std::uint32_t chunk) {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.tiles.find(chunk);
    if (it == m.tiles.end()) return true;
    Impl::Tile& t = *it->second;
    if (!t.done.done()) return false;
    const TileState s = t.state.load(std::memory_order_acquire);
    if (s != TileState::Built && s != TileState::Failed) return true;
    std::erase(m.order, chunk);
    m.c.upload_bytes += m.add(t);
    ++m.c.hurried;
    return true;
}

bool StreamedTerrain::update_far(std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, const std::function<bool(std::uint32_t, std::uint32_t, std::uint16_t&)>& code, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.stream.far", "terrain");
    Impl& m = *impl_;
    if (m.far_r == nullptr || x0 > x1 || z0 > z1) return true;
    const std::int64_t stride = m.far.head.stride, q = m.near_t.samples - 1, span = m.far_t.samples - 1, side = m.far_t.samples + 2;
    const std::int64_t last_x = m.grid.count_x * q, last_z = m.grid.count_z * q;
    // a far tile's columns, its apron included, whose near sample lies in lo to hi; past the world's edge they repeat the last one
    const auto columns = [&](std::int64_t cell, std::int64_t lo, std::int64_t hi, std::int64_t last, std::int64_t& a, std::int64_t& b) {
        a = side; b = -1;
        for (std::int64_t i = 0; i < side; ++i) {
            const std::int64_t g = std::clamp<std::int64_t>((cell * span + i - 1) * stride, 0, last);
            if (g < lo || g > hi) continue;
            a = std::min(a, i);
            b = i;
        }
        return a <= b;
    };
    for (std::uint32_t fz = 0; fz < m.far_grid.count_z; ++fz)
        for (std::uint32_t fx = 0; fx < m.far_grid.count_x; ++fx) {
            const RenderTile* tile = m.far_r->tile(fx, fz);
            std::int64_t ax = 0, bx = 0, az = 0, bz = 0;
            if (tile == nullptr || !columns(fx, x0, x1, last_x, ax, bx) || !columns(fz, z0, z1, last_z, az, bz)) continue;
            std::vector<std::uint16_t> codes = tile->codes;
            for (std::int64_t z = az; z <= bz; ++z)
                for (std::int64_t x = ax; x <= bx; ++x) {
                    const auto gx = static_cast<std::uint32_t>(std::clamp<std::int64_t>((fx * span + x - 1) * stride, 0, last_x));
                    const auto gz = static_cast<std::uint32_t>(std::clamp<std::int64_t>((fz * span + z - 1) * stride, 0, last_z));
                    std::uint16_t c = 0;
                    if (code(gx, gz, c)) codes[static_cast<std::size_t>(z * side + x)] = c;
                }
            const TileRect rect{static_cast<std::int32_t>(ax) - 1, static_cast<std::int32_t>(az) - 1, static_cast<std::int32_t>(bx) - 1, static_cast<std::int32_t>(bz) - 1};
            if (!m.far_r->update(fx, fz, rect, codes, 1, error)) return false;
        }
    return true;
}

void StreamedTerrain::upload(std::int64_t until_ns) {
    JAGE_PROFILE_ZONE("terrain.stream.upload", "terrain");
    Impl& m = *impl_;
    if (m.device != nullptr && !m.device->takes_work()) return;
    const std::lock_guard lock(m.mutex);
    std::erase_if(m.retired, [](const std::unique_ptr<Impl::Tile>& t) { return t->done.done(); });
    for (const auto& [cx, cz] : m.leaving) { m.near->remove(cx, cz); ++m.c.removed; }
    m.leaving.clear();
    std::uint64_t spent = 0;
    const auto over = [&] { return spent != 0 && platform::monotonic_ns() >= until_ns; };
    // the ones that waited for a slot first, while slots free up
    while (!m.waiting.empty() && m.near->slot_free() && !over()) {
        const auto it = m.tiles.find(m.waiting.front());
        m.waiting.pop_front();
        if (it == m.tiles.end() || it->second->tile.codes.empty()) continue;
        spent += m.add(*it->second);
    }
    while (!m.order.empty()) {
        const auto it = m.tiles.find(m.order.front());
        if (it == m.tiles.end()) { m.order.pop_front(); continue; }
        Impl::Tile& t = *it->second;
        const TileState s = t.state.load(std::memory_order_acquire);
        if (s == TileState::Building) break;
        if (s == TileState::Built && over()) break;
        spent += m.add(t);
        m.order.pop_front();
    }
    m.c.frame_bytes = spent;
    m.c.frame_bytes_peak = std::max(m.c.frame_bytes_peak, spent);
    m.c.upload_bytes += spent;
    // the frame before's far selection: how many nodes the far terrain drew coarser than the camera asks
    const std::uint32_t clamped = m.far_r != nullptr ? m.far_r->stats().clamped_nodes : 0;
    if (clamped != 0) ++m.c.clamped_frames;
    m.c.clamped_peak = std::max(m.c.clamped_peak, clamped);
    m.c.gpu_bytes = m.near->stats().gpu_bytes + (m.far_r != nullptr ? m.far_r->stats().gpu_bytes : 0);
    m.c.gpu_peak = std::max(m.c.gpu_peak, m.c.gpu_bytes);
}

StreamedTerrainCounters StreamedTerrain::counters() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    StreamedTerrainCounters out = m.c;
    out.resident = m.near->stats().resident;
    out.in_flight = static_cast<std::uint32_t>(m.order.size());
    out.build_ns_max = m.build_max.load(std::memory_order_relaxed);
    return out;
}

TerrainRenderer& StreamedTerrain::near_terrain() noexcept { return *impl_->near; }
TerrainRenderer* StreamedTerrain::far_terrain() noexcept { return impl_->far_r.get(); }

}  // namespace jage::terrain
