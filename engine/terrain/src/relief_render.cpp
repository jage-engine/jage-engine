#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <utility>

#include "render_impl.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/shader_code.hpp"

namespace jage::terrain {
namespace r = rhi;
namespace rn = renderer;
using namespace detail;

namespace {
std::uint32_t bits(float v) noexcept { return std::bit_cast<std::uint32_t>(v); }
std::int32_t floor_div(std::int32_t a, std::int32_t b) noexcept { return a >= 0 ? a / b : -((b - 1 - a) / b); }
float half_value(std::uint16_t h) noexcept {
    const std::uint32_t e = (h >> 10) & 31u, m = h & 1023u;
    const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(static_cast<float>(m | 1024u), static_cast<int>(e) - 25);
    return (h & 0x8000u) != 0 ? -v : v;
}
r::BindingKind binding_kind(shaders::BindingKind k) noexcept {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}
// The height of a tile's own surface between its samples, on the triangle that is drawn: metres over the world's base
float base_height(const RenderTile& t, float quantum, float x, float z) noexcept {
    const int last = static_cast<int>(t.samples) - 2;
    const int qx = std::clamp(core::saturate_cast<int>(std::floor(x)), 0, last), qz = std::clamp(core::saturate_cast<int>(std::floor(z)), 0, last);
    const float tx = x - static_cast<float>(qx), tz = z - static_cast<float>(qz);
    const float a = static_cast<float>(t.code(qx, qz)), e = static_cast<float>(t.code(qx + 1, qz + 1));
    if (tx >= tz) { const float b = static_cast<float>(t.code(qx + 1, qz)); return (a + (b - a) * tx + (e - b) * tz) * quantum; }
    const float d = static_cast<float>(t.code(qx, qz + 1));
    return (a + (d - a) * tz + (e - d) * tx) * quantum;
}
constexpr std::uint32_t kMirrorBytes = kReliefSide * kReliefSide * 4;
}  // namespace

shaders::CompileRequest detail::relief_request(const r::Device& dev, const char* entry, bool cells) {
    shaders::CompileRequest req;
    const std::string lib = shaders::engine_library_path();
    req.source_path = platform::join(platform::join(lib, "renderer"), "terrain_relief_compose.slang");
    req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
    req.entry = entry;
    req.stage = shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    req.defines.emplace_back("JAGE_TERRAIN_RELIEF=1");
    if (cells) req.defines.emplace_back("JAGE_TERRAIN_CELLS=1");
    req.site = "terrain/relief_render.cpp";
    return req;
}

bool ReliefKernel::build(r::Device& dev, const char* entry, bool cells, std::string& error) {
    result = shaders::compile(relief_request(dev, entry, cells));
    if (!result.ok) { error = std::string("terrain_relief_compose.slang ") + entry + ": " + result.diagnostics; return false; }
    for (const shaders::Binding& b : result.bindings) bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = result.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = bindings;
    if (result.threadgroup.size() == 3) for (std::size_t a = 0; a < 3; ++a) sd.threadgroup[a] = result.threadgroup[a];
    sd.code_hash = result.key;
    sd.name = entry;
    object = dev.create_shader(sd);
    if (object == nullptr) { error = std::string("create_shader failed for ") + entry; return false; }
    r::ComputePipelineDesc cd;
    cd.compute = object.get();
    cd.name = entry;
    pipeline = dev.create_compute_pipeline(cd);
    if (!pipeline.valid()) { error = std::string(entry) + ": no pipeline"; return false; }
    return true;
}

bool TerrainRenderer::Impl::relief_wanted(const rn::RenderSettings& s) const noexcept {
    return detail::relief_capable(dev.capabilities()) && relief_asked(s);
}
bool TerrainRenderer::Impl::relief_asked(const rn::RenderSettings& s) const noexcept {
    if (near_of != nullptr || !s.terrain_lod || uniform >= 0 || tint || rnd.low_profile()) return false;
    return !rnd.ground_patches().empty() || (relief != nullptr && relief->depth > 0 && s.terrain_layers && (s.terrain_relief || s.terrain_relief_detail != 0));
}

std::optional<std::size_t> TerrainRenderer::Impl::relief_form(const rn::RenderSettings& s) const noexcept {
    if (relief == nullptr || relief->failed.load(std::memory_order_acquire) || !relief_wanted(s)) return std::nullopt;
    const double spacing = grid.cell / static_cast<double>(samples - 1);
    const std::uint32_t rings = s.terrain_relief ? relief_plan(spacing, s.terrain_relief_step, s.terrain_relief_distance, s.terrain_relief_distance).rings : 0u;
    const DetailPlan fine = detail_plan(spacing, rings != 0 && s.terrain_relief_detail == 1 ? 0u : s.terrain_relief_detail, s.terrain_relief_distance);
    if (rings == 0 && fine.steps == 0 && rnd.ground_patches().empty()) return std::nullopt;
    return rings == 0 && fine.levels == 0 ? std::size_t{1} : std::size_t{0};
}

void TerrainRenderer::Impl::next_materials(std::uint32_t present, const rn::RenderSettings& next, std::vector<std::uint32_t>& out) const {
    using Form = ReliefState::Form;
    const Form ground{.solid = material, .holes = holes_material, .plain_solid = plain_material, .plain_holes = plain_holes_material, .made = true};
    bool solid = false, holes = false;
    const auto look = [&](const Form& f) { solid = solid || present == f.solid || present == f.plain_solid; holes = holes || present == f.holes || present == f.plain_holes; };
    look(ground);
    if (relief != nullptr) for (const Form& f : relief->forms) if (f.made) look(f);
    if (present == 0 || (!solid && !holes)) return;
    const auto of = [&](const Form& f, bool cut) { return next.terrain_stochastic ? (cut ? f.holes : f.solid) : (cut ? f.plain_holes : f.plain_solid); };
    // the relief draws once its programs are made, until then the plain ground does
    const auto made = [&](std::uint32_t m) { return std::ranges::find(relief->shown, m) != relief->shown.end(); };
    const std::optional<std::size_t> form = relief_form(next);
    const Form* f = form ? &relief->forms[*form] : nullptr;
    const bool raised = f != nullptr && f->made && made(of(*f, false)) && (std::ranges::none_of(nodes, &TerrainNode::cut) || made(of(*f, true)));
    out.push_back(of(raised ? *f : ground, holes));
}

bool TerrainRenderer::Impl::relief_make(bool flat, std::string& error) {
    ReliefState& s = *relief;
    if (s.mesh == 0) {
        std::vector<rn::GpuVertex> vertices;
        std::vector<std::uint32_t> indices;
        constexpr std::uint32_t half = kReliefQuads / 2, row = half + 1;
        for (std::uint32_t q = 0; q < 4; ++q) {
            const std::uint32_t first = static_cast<std::uint32_t>(vertices.size());
            for (std::uint32_t j = 0; j <= half; ++j)
                for (std::uint32_t i = 0; i <= half; ++i) {
                    rn::GpuVertex v{};
                    v.px = static_cast<float>((q & 1u) * half + i);
                    v.py = static_cast<float>(q);
                    v.pz = static_cast<float>((q >> 1) * half + j);
                    v.ny = 1;
                    vertices.push_back(v);
                }
            for (std::uint32_t j = 0; j < half; ++j)
                for (std::uint32_t i = 0; i < half; ++i) {
                    const std::uint32_t a = first + j * row + i, b = a + 1, c = a + row + 1, d = a + row;
                    for (const std::uint32_t k : {a, c, b, a, d, c}) indices.push_back(k);
                }
        }
        s.mesh = rnd.meshes().add_vertices(key_name + "-relief-patch", vertices, indices);
        s.mesh_bytes = vertices.size() * sizeof(rn::GpuVertex) + indices.size() * 4;
    }
    ReliefState::Form& form = s.forms[flat ? 1 : 0];
    if (form.made) return true;
    form.made = true;
    MaterialSource from = source_now();
    from.record.variant |= rn::kLitTerrainRelief;
    if (flat) from.record.variant |= rn::kLitTerrainReliefFlat;
    else if ((from.record.flags & rn::kMaskMap) != 0) from.record.variant |= rn::kLitTerrainMasks;  // the heights part its layers in every tier
    if (!make_pair(from, from.record, flat ? "-relief-flat" : "-relief", flat ? "-relief-flat-holes" : "-relief-holes", form.solid, form.holes, error)) return false;
    form.plain_solid = form.solid;
    form.plain_holes = form.holes;
    if ((from.record.variant & rn::kLitStochastic) != 0 && !make_pair(from, plain_record(from.record), flat ? "-relief-flat-plain" : "-relief-plain", flat ? "-relief-flat-plain-holes" : "-relief-plain-holes", form.plain_solid, form.plain_holes, error)) return false;
    return true;
}

void TerrainRenderer::Impl::relief_release(ReliefField& f) {
    if (f.flood != nullptr) jobs::wait(f.flood->done);
    for (const r::TextureHandle t : {f.ground, f.height, f.surface, f.water, f.detail}) if (t.valid()) dev.destroy(t);
    for (ReliefMirror* m : {&f.far_mirror, &f.near_mirror}) if (m->buffer.valid()) dev.destroy(m->buffer);
    f = ReliefField{};
}

void TerrainRenderer::Impl::relief_release() {
    if (relief == nullptr) return;
    ReliefState& s = *relief;
    s.building.wait();
    for (auto* set : {&s.fields, &s.retired}) for (auto& f : *set) relief_release(*f);
    for (ReliefKernel* k : {&s.compose, &s.finish, &s.detail}) if (k->pipeline.valid()) dev.destroy(k->pipeline);
    s.patches.release(dev);
    if (s.mesh != 0) (void)rnd.meshes().remove(key_name + "-relief-patch");
    if (s.forms[0].made) for (const char* m : {"-relief", "-relief-holes", "-relief-plain", "-relief-plain-holes"}) (void)rnd.materials().remove(key_name + m);
    if (s.forms[1].made) for (const char* m : {"-relief-flat", "-relief-flat-holes", "-relief-flat-plain", "-relief-flat-plain-holes"}) (void)rnd.materials().remove(key_name + m);
    relief.reset();
}

void TerrainRenderer::Impl::relief_dirty(const TileRect& a) {
    if (relief == nullptr) return;
    bool any = false;
    for (auto& f : relief->fields) any |= relief_mark(*f, a);
    if (any) ++relief->version;
}

bool TerrainRenderer::Impl::terrain_relief(double x, double z, float& ground, float& height) const noexcept {
    const std::lock_guard lock(contact_mutex);
    if (relief == nullptr) return false;
    relief->asked.store(std::max(rnd.frame_index(), 1u), std::memory_order_relaxed);
    const auto& c = relief->cpu;
    const double spacing = grid.cell / static_cast<double>(samples - 1), sx = (x - grid.origin_x) / spacing, sz = (z - grid.origin_z) / spacing;
    if (c.plan.rings == 0 || !(sx >= 0 && sz >= 0 && sx < static_cast<double>(grid.count_x) * (samples - 1) && sz < static_cast<double>(grid.count_z) * (samples - 1))) return false;
    const auto cx = static_cast<std::uint32_t>(sx) / (samples - 1), cz = static_cast<std::uint32_t>(sz) / (samples - 1);
    const std::uint32_t slot = slot_by_chunk[static_cast<std::size_t>(cz) * grid.count_x + cx];
    if (slot >= tiles.size() || !tiles[slot]) return false;
    ground = static_cast<float>(terrain.base) + base_height(*tiles[slot], static_cast<float>(terrain.quantum), static_cast<float>(sx - static_cast<double>(cx * (samples - 1))), static_cast<float>(sz - static_cast<double>(cz * (samples - 1))));
    // the coarse copy under the fine one, each running out over its last metres
    float over = 0;
    bool known = false;
    for (const bool near : {false, true}) {
        const auto& data = near ? c.near : c.far;
        if (data == nullptr) continue;
        const auto& at = near ? c.near_at : c.far_at;
        const double scale = static_cast<double>(1u << (c.plan.rings - (near ? c.plan.near_ring : c.plan.water_ring))), px = sx * scale, pz = sz * scale;
        const double fx = std::floor(px), fz = std::floor(pz), last = static_cast<double>(kReliefSide - 1);
        const double inside = std::min({px - at[0], pz - at[1], at[0] + last - px, at[1] + last - pz}) / scale * spacing;
        if (!(inside > 0)) continue;
        const auto value = [&](std::int32_t ox, std::int32_t oz) {
            const std::uint32_t tx = static_cast<std::uint32_t>(static_cast<std::int32_t>(fx) + ox) & (kReliefSide - 1), tz = static_cast<std::uint32_t>(static_cast<std::int32_t>(fz) + oz) & (kReliefSide - 1);
            return half_value((*data)[(static_cast<std::size_t>(tz) * kReliefSide + tx) * 2]);
        };
        const float tx = static_cast<float>(px - fx), tz = static_cast<float>(pz - fz);
        const float h = (value(0, 0) * (1 - tx) + value(1, 0) * tx) * (1 - tz) + (value(0, 1) * (1 - tx) + value(1, 1) * tx) * tz;
        const float share = std::min(static_cast<float>(inside) * (near ? 1.0f : 0.25f), 1.0f);
        over += (h - over) * share;
        known = true;
    }
    if (!known) return false;
    // the drawn relief fades with the way to the camera
    const float dx = static_cast<float>((sx - c.x) * spacing), dz = static_cast<float>((sz - c.z) * spacing), dy = ground - c.height;
    const float t = std::clamp((std::sqrt(dx * dx + dy * dy + dz * dz) - c.plan.fade_start) * c.plan.fade_inverse, 0.0f, 1.0f);
    height = over * (1 - t * t * (3 - 2 * t));
    return true;
}

void TerrainRenderer::Impl::relief_chunk(std::uint32_t cx, std::uint32_t cz) {
    const std::int32_t quads = static_cast<std::int32_t>(samples) - 1, x = static_cast<std::int32_t>(cx) * quads, z = static_cast<std::int32_t>(cz) * quads;
    relief_dirty({x - 1, z - 1, x + quads + 1, z + quads + 1});
}

void TerrainRenderer::Impl::relief_heights_changed() noexcept {
    if (relief == nullptr) return;
    ++relief->version;
    for (auto& f : relief->fields) f->far_mirror.dirty = true;
}

[[nodiscard]] static std::uint64_t relief_camera(const rn::ProceduralView& v) noexcept { return v.camera.entity ^ (v.primary ? 0ull : 1ull << 63); }
TerrainRenderer::GroundRelief TerrainRenderer::ground_relief(const rn::ProceduralView& view) const {
    const Impl& s = *impl_;
    GroundRelief out;
    if (s.relief == nullptr || view.capture || !s.relief_wanted(view.settings)) return out;
    for (const auto& f : s.relief->fields) {
        if (f->camera != relief_camera(view) || s.rnd.frame_index() - f->used > 1) continue;
        out.words.resize(kReliefWords, 0);
        relief_words(f->plan, out.words);
        out.words[0] = f->height_index;
        const schema::Vec3 eye = view.camera.world.transform_point({0, 0, 0});
        for (const float v : {eye.x, eye.y, eye.z}) out.words.push_back(bits(v));
        out.words.push_back(s.samples - 1);
        out.reach = s.relief->reach();
        out.version = s.relief->version;
    }
    return out;
}
bool TerrainRenderer::relief_height(double x, double z, float& ground, float& height) const noexcept { return impl_->terrain_relief(x, z, ground, height); }
bool TerrainRenderer::relief_settled() const noexcept {
    const Impl& s = *impl_;
    if (s.relief == nullptr || (s.relief->depth <= 0 && s.rnd.ground_patches().empty()) || s.relief->failed.load(std::memory_order_acquire)) return true;
    const ReliefField* f = s.relief->current;
    if (f != nullptr && f->fine.levels != 0 && (f->detail_weight < 1 || std::ranges::any_of(f->detail_open, std::identity{}))) return false;
    return f != nullptr && (!f->water_wanted || (f->water_weight >= 1 && f->flood == nullptr && !f->far_mirror.pending));
}

ReliefField* TerrainRenderer::Impl::relief_field(const rn::ProceduralView& v, std::vector<rn::ProceduralDraw>& out) {
    if (relief != nullptr) relief->current = nullptr;
    if (v.capture || !relief_wanted(v.settings)) {
        if (!dev.capabilities().non_uniform_textures && dev.capabilities().binding != r::BindingModel::TextureSlots && relief_asked(v.settings) && !std::exchange(relief_told, true))
            core::emit(core::Severity::Info, "terrain", "the ground is drawn without its relief and its patches: this device reads no texture at an index that differs within a draw");
        if (relief != nullptr && v.primary) {
            const std::lock_guard lock(contact_mutex);
            relief->cpu = {};
        }
        return nullptr;
    }
    ReliefState& s = relief_state();
    const bool cells = (source.record.variant & rn::kLitStochastic) != 0;
    const bool built = s.building.ready(dev, [&d = dev, st = relief.get(), cells] {
        if (!st->compose.build(d, "csCompose", cells, st->error) || !st->finish.build(d, "csFinish", false, st->error) || !st->detail.build(d, "csDetail", cells, st->error)) st->failed.store(true, std::memory_order_release);
    });
    if (!built) return nullptr;
    std::string error;
    const double spacing = grid.cell / static_cast<double>(samples - 1);
    const float reaches = std::min(v.settings.terrain_relief_distance, ranges.range[0]);
    const std::uint32_t steps = v.settings.terrain_relief_detail, now = rnd.frame_index();
    // the drawn points and what a pixel finds between them are switched apart: a tier without the points keeps the stones of its flat ground
    ReliefPlan plan;
    if (v.settings.terrain_relief) plan = relief_plan(spacing, v.settings.terrain_relief_step, v.settings.terrain_relief_distance, ranges.range[0]);
    DetailPlan fine = detail_plan(spacing, plan.rings != 0 && steps == 1 ? 0u : steps, reaches);
    const std::uint64_t id = relief_camera(v);
    const auto own = [&](const auto& k) { return k->camera == id; };
    std::size_t place = kReliefFree;
    if (plan.rings != 0 || fine.levels != 0) {
        const auto held = std::ranges::find_if(s.fields, own);
        if (held == s.fields.end() || !(*held)->raised()) place = relief_place(s.fields, id, v.primary, now);
        if (place == kReliefFull) { plan = {}; fine = detail_plan(spacing, std::min(steps, 1u), reaches); }
    }
    if (plan.rings == 0 && fine.steps == 0 && rnd.ground_patches().empty()) return nullptr;
    const bool flat = plan.rings == 0 && fine.levels == 0;
    if (!s.failed.load(std::memory_order_acquire) && !relief_make(flat, error)) { s.error = error; s.failed.store(true, std::memory_order_release); }
    if (s.failed.load(std::memory_order_acquire)) {
        if (!std::exchange(s.reported, true)) core::emit(core::Severity::Warning, "terrain", "the terrain is drawn without its relief: " + s.error);
        return nullptr;
    }
    // until its programs are made the plain ground draws
    const bool cut = std::any_of(nodes.begin(), nodes.end(), [](const TerrainNode& n) { return n.cut; });
    bool shown = true;
    const ReliefState::Form& form = s.forms[flat ? 1 : 0];
    for (const std::uint32_t m : {stochastic_on ? form.solid : form.plain_solid, !cut ? 0u : stochastic_on ? form.holes : form.plain_holes}) {
        if (m == 0 || std::find(s.shown.begin(), s.shown.end(), m) != s.shown.end()) continue;
        if (rnd.ahead_made(m)) { s.shown.push_back(m); continue; }
        shown = false;
        rn::ProceduralDraw ask = draw({}, 0, 0, camera, camera, false, false);
        ask.mesh = s.mesh;
        ask.material = m;
        ask.ahead = true;
        out.push_back(ask);
    }
    if (!shown) return nullptr;
    // the patches anew when their set changed or one of their maps came in
    std::uint64_t state = rnd.ground_patches_version();
    for (const rn::GroundPatchDraw& d : rnd.ground_patches())
        if (const rn::GpuMaterial* m = rnd.materials().record(d.material)) {
            state = core::hash_combine(state, m->sampler);
            for (const std::uint32_t t : {m->base_map, m->bump_map, m->metallic_gloss_map, m->occlusion_map, m->parallax_map}) state = core::hash_combine(core::hash_combine(state, t), rnd.textures().mip_count(rnd.textures().key_of(t)));
        }
    if (state != s.patch_state) {
        s.patch_state = state;
        const std::vector<TileRect> rects = s.patches.rects;
        const std::vector<PatchPieces> before = s.patches.laid;
        (void)s.patches.build(rnd, terrain, grid, rnd.ground_patches());
        std::vector<TileRect> changed;
        relief_changed(before, rects, s.patches.laid, s.patches.rects, changed);
        for (const TileRect& t : changed) relief_dirty({t.x0 - 1, t.z0 - 1, t.x1 + 1, t.z1 + 1});
    }
    std::erase_if(s.retired, [&](auto& f) { if (now - f->used <= 2 * detail::kFramesInFlight || (f->flood != nullptr && !f->flood->done.done())) return false; relief_release(*f); return true; });
    if (place < s.fields.size()) {
        s.retired.push_back(std::move(s.fields[place]));
        s.fields.erase(s.fields.begin() + static_cast<std::ptrdiff_t>(place));
    }
    // a flat one holds nothing of the GPU's: every camera has its own while it draws
    std::erase_if(s.fields, [&](const auto& k) { return !k->raised() && now - k->used > 1 && k->camera != id; });
    ReliefField* f = nullptr;
    if (const auto held = std::ranges::find_if(s.fields, own); held != s.fields.end()) {
        if ((*held)->plan == plan && (*held)->fine == fine) f = held->get();
        else {
            s.retired.push_back(std::move(*held));
            s.fields.erase(held);
        }
    }
    if (f == nullptr) {
        auto made = std::make_unique<ReliefField>();
        made->camera = id;
        made->plan = plan;
        made->fine = fine;
        const auto texture = [&](r::Format format, std::uint32_t layers, std::uint32_t usage, const char* name, std::uint32_t side = kReliefSide) {
            r::TextureDesc td;
            td.type = layers != 0 ? r::TextureType::Texture2DArray : r::TextureType::Texture2D;
            td.format = format;
            td.width = td.height = side;
            td.layers = std::max(layers, 1u);
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | usage;
            td.residency = r::BindlessResidency::Global;
            td.name = name;
            return dev.create_texture(td);
        };
        const auto name = [&](r::TextureHandle t) { return dev.bindless_alias(dev.bindless_index(t), r::kBindlessGlobalWindow); };
        bool all = true;
        if (plan.rings != 0) {
            made->ground = texture(r::Format::RG16Float, plan.rings, r::TextureUsage::Storage | r::TextureUsage::CopySource, "terrain-relief-ground");
            made->height = texture(r::Format::R16Float, plan.rings, r::TextureUsage::Storage, "terrain-relief-height");
            made->surface = texture(r::Format::RGBA16Float, plan.rings, r::TextureUsage::Storage, "terrain-relief-surface");
            all = made->ground.valid() && made->height.valid() && made->surface.valid();
            if (all) { made->ground_index = name(made->ground); made->height_index = name(made->height); made->surface_index = name(made->surface); }
        }
        if (fine.levels != 0) {
            made->detail = texture(r::Format::R16Float, fine.levels, r::TextureUsage::Storage, "terrain-relief-detail", kDetailSide);
            all = all && made->detail.valid();
            if (made->detail.valid()) made->detail_index = name(made->detail);
        }
        if (!all) { relief_release(*made); s.error = "its field was not made"; s.failed.store(true, std::memory_order_release); return nullptr; }
        for (std::uint32_t u = 0; u < plan.rings; ++u) { made->held[u].assign(static_cast<std::size_t>(kReliefTiles) * kReliefTiles, {INT32_MIN, INT32_MIN}); made->stale[u] = true; }
        for (std::uint32_t u = 0; u < fine.levels; ++u) {
            made->detail_held[u].assign(static_cast<std::size_t>(kDetailTiles) * kDetailTiles, {INT32_MIN, INT32_MIN});
            made->detail_old[u].assign(made->detail_held[u].size(), 0);
            made->detail_open[u] = true;
        }
        made->far_mirror.ring = plan.water_ring;
        made->near_mirror.ring = plan.near_ring;
        s.fields.push_back(std::move(made));
        f = s.fields.back().get();
    }
    if (!s.aliases) {
        const auto name = [&](std::uint32_t t) { return t == 0 ? 0u : dev.bindless_alias(t, r::kBindlessGlobalWindow); };
        s.albedo = name(source.record.splat_array);
        s.mask = (source.record.flags & rn::kMaskMap) != 0 ? name(source.record.mask_array) : 0u;
        s.aliases = true;
    }
    // a field that rested holds heights of its last time: no answer until they are read anew
    if (now - f->used > 1) for (ReliefMirror* m : {&f->near_mirror, &f->far_mirror}) { m->data = nullptr; m->stale = m->pending; m->dirty = true; }
    f->used = now;
    s.current = f;
    // the rain's share where the camera stands
    const auto& wet = rnd.frame_override().wet;
    float share = rnd.wet_frame() ? wet.share : 0.0f;
    for (std::uint32_t z = 0; rnd.wet_frame() && z < std::min(wet.zones, rn::kWeatherZones); ++z) share = std::max(share, wet.zone[z][1]);
    f->water_wanted = plan.rings != 0 && (share > 0 || s.patches.water > 0);
    if (graph_puddles()) share = 0;  // only a pixel knows the graph's word: the rain's water lies in the shading, the ground keeps its shape
    if (std::fabs(share - f->share) > 1.0f / 128 || (share == 0) != (f->share == 0)) { f->share = share; if (f->water_ready) f->refinish = true; ++s.version; }
    if (f->water_ready) f->water_weight = std::min(1.0f, f->water_weight + 1.0f / 24);
    relief_mirrors(*f);
    relief_scroll(*f);
    detail_scroll(*f);
    if (v.primary) {
        const std::lock_guard lock(contact_mutex);
        s.cpu = {f->near_mirror.data, f->far_mirror.data, f->near_mirror.at, f->far_mirror.at, f->plan, static_cast<float>(static_cast<double>(camera.y) + rnd.world_origin_double().y),
                 frame.origin_x + (static_cast<double>(camera.x) - static_cast<double>(frame.offset_x)) / static_cast<double>(frame.spacing),
                 frame.origin_z + (static_cast<double>(camera.z) - static_cast<double>(frame.offset_z)) / static_cast<double>(frame.spacing)};
    }
    s.bytes = s.mesh_bytes;
    for (const auto& k : s.fields) s.bytes += static_cast<std::uint64_t>(kReliefSide) * kReliefSide * (14u * k->plan.rings + (k->water.valid() ? 8u : 0u)) + 2ull * kDetailSide * kDetailSide * k->fine.levels;
    return f;
}

// A tile of level `u` as the kernels read it: its slot, which chunks around it are resident, its place
void TerrainRenderer::Impl::relief_tile(std::vector<std::uint32_t>& out, std::uint32_t u, std::int32_t tx, std::int32_t tz, std::int32_t span) const {
    const std::int32_t cx = floor_div(tx, span), cz = floor_div(tz, span);
    const auto resident = [&](std::int32_t x, std::int32_t z) {
        if (x < 0 || z < 0 || x >= static_cast<std::int32_t>(grid.count_x) || z >= static_cast<std::int32_t>(grid.count_z)) return 0xFFFFFFFFu;
        return slot_by_chunk[static_cast<std::size_t>(z) * grid.count_x + static_cast<std::size_t>(x)];
    };
    const std::uint32_t slot = resident(cx, cz);
    std::uint32_t near = 0, bit = 0;
    for (std::int32_t z = -1; z <= 1; ++z) for (std::int32_t x = -1; x <= 1; ++x) if (x != 0 || z != 0) near |= (resident(cx + x, cz + z) != 0xFFFFFFFFu ? 1u : 0u) << bit++;
    out.push_back(u | (near << 4) | ((slot == 0xFFFFFFFFu ? 0xFFFFu : slot) << 16));
    out.push_back(std::bit_cast<std::uint32_t>(tx));
    out.push_back(std::bit_cast<std::uint32_t>(tz));
    out.push_back(0);
}

// The fine field after the camera, the coarse levels first: what a frame's budget leaves open comes with the next ones, places without a tile before those whose heights changed
void TerrainRenderer::Impl::detail_scroll(ReliefField& f) {
    if (f.fine.levels == 0) return;
    const std::int32_t quads = static_cast<std::int32_t>(samples) - 1, side = static_cast<std::int32_t>(kDetailTiles);
    const double gx = frame.origin_x + (static_cast<double>(camera.x) - static_cast<double>(frame.offset_x)) / static_cast<double>(frame.spacing);
    const double gz = frame.origin_z + (static_cast<double>(camera.z) - static_cast<double>(frame.offset_z)) / static_cast<double>(frame.spacing);
    std::uint32_t left = kDetailBudget;
    f.detail_first = f.fine.levels;
    bool whole = true;
    for (std::uint32_t k = f.fine.levels; k-- > 0;) {
        const std::int32_t below = static_cast<std::int32_t>(f.fine.below - k);
        const double tile = static_cast<double>(std::int64_t{1} << below) / static_cast<double>(kReliefTile);
        const std::array<std::int32_t, 2> at{core::saturate_cast<std::int32_t>(std::floor(gx * tile + 0.5)) - side / 2, core::saturate_cast<std::int32_t>(std::floor(gz * tile + 0.5)) - side / 2};
        if (at != f.detail_at[k]) { f.detail_at[k] = at; f.detail_open[k] = true; }
        if (f.detail_open[k]) {
            const std::int32_t span = (quads << below) / static_cast<std::int32_t>(kReliefTile);
            bool placed = true, fresh = true;
            for (const bool moved : {true, false})
                for (std::int32_t z = 0; z < side; ++z)
                    for (std::int32_t x = 0; x < side; ++x) {
                        const std::int32_t tx = at[0] + x, tz = at[1] + z;
                        const std::size_t c = static_cast<std::size_t>((tz & (side - 1)) * side + (tx & (side - 1)));
                        auto& held = f.detail_held[k][c];
                        const bool here = held[0] == tx && held[1] == tz;
                        if (moved ? here : (!here || f.detail_old[k][c] == 0)) continue;
                        if (left == 0) {
                            (moved ? placed : fresh) = false;
                            if (moved) held = {INT32_MIN, INT32_MIN};  // a tile outside the window hears of no change
                            continue;
                        }
                        --left;
                        held = {tx, tz};
                        f.detail_old[k][c] = 0;
                        relief_tile(f.detail_tiles, k, tx, tz, span);
                    }
            f.detail_open[k] = !placed || !fresh;
            whole = whole && placed;
        }
        if (whole) f.detail_first = k;
    }
    // it comes in over a third of a second once the widest level is whole
    f.detail_weight = f.detail_first < f.fine.levels ? std::min(1.0f, f.detail_weight + 1.0f / 20) : 0.0f;
}

void TerrainRenderer::Impl::relief_scroll(ReliefField& f) {
    const std::int32_t quads = static_cast<std::int32_t>(samples) - 1, side = static_cast<std::int32_t>(kReliefTiles);
    const double gx = frame.origin_x + (static_cast<double>(camera.x) - static_cast<double>(frame.offset_x)) / static_cast<double>(frame.spacing);
    const double gz = frame.origin_z + (static_cast<double>(camera.z) - static_cast<double>(frame.offset_z)) / static_cast<double>(frame.spacing);
    std::vector<std::uint8_t> mark;
    for (std::uint32_t u = 0; u < f.plan.rings; ++u) {
        const std::int32_t below = static_cast<std::int32_t>(f.plan.rings - u);
        const double tile = static_cast<double>(1 << below) / static_cast<double>(kReliefTile);
        const std::array<std::int32_t, 2> at{core::saturate_cast<std::int32_t>(std::floor(gx * tile + 0.5)) - side / 2, core::saturate_cast<std::int32_t>(std::floor(gz * tile + 0.5)) - side / 2};
        const bool moved = at != f.at[u] || f.stale[u];
        if (!moved && !f.refinish) continue;
        f.at[u] = at;
        f.stale[u] = false;
        mark.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side), f.refinish ? std::uint8_t{1} : std::uint8_t{0});
        const std::int32_t span = (quads << below) / static_cast<std::int32_t>(kReliefTile);
        const auto put = [&](std::vector<std::uint32_t>& out, std::int32_t tx, std::int32_t tz) { relief_tile(out, u, tx, tz, span); };
        bool any = false;
        for (std::int32_t z = 0; z < side; ++z)
            for (std::int32_t x = 0; x < side; ++x) {
                const std::int32_t tx = at[0] + x, tz = at[1] + z;
                auto& held = f.held[u][static_cast<std::size_t>(((tz & (side - 1)) * side) + (tx & (side - 1)))];
                if (held[0] == tx && held[1] == tz) continue;
                held = {tx, tz};
                put(f.compose, tx, tz);
                any = true;
                for (std::int32_t dz = std::max(z - 1, 0); dz <= std::min(z + 1, side - 1); ++dz)
                    for (std::int32_t dx = std::max(x - 1, 0); dx <= std::min(x + 1, side - 1); ++dx) mark[static_cast<std::size_t>(dz * side + dx)] = 1;
            }
        if (any) { if (u == f.far_mirror.ring) f.far_mirror.dirty = true; if (u == f.near_mirror.ring) f.near_mirror.dirty = true; }
        for (std::int32_t z = 0; z < side; ++z) for (std::int32_t x = 0; x < side; ++x) if (mark[static_cast<std::size_t>(z * side + x)] != 0) put(f.finish, at[0] + x, at[1] + z);
    }
    f.refinish = false;
}

// The copies the GPU finished, the water found from them on a job, its levels on their way to the texture
void TerrainRenderer::Impl::relief_mirrors(ReliefField& f) {
    for (ReliefMirror* m : {&f.far_mirror, &f.near_mirror}) {
        if (!m->pending || dev.frame_index() <= m->frame) continue;
        m->read.ask(dev, m->buffer);
        if (dev.frame_index() < m->frame + dev.frames_in_flight() || !m->read.ready(dev)) continue;
        m->pending = false;
        m->read.clear();
        if (std::exchange(m->stale, false)) continue;
        const auto* texels = static_cast<const std::uint16_t*>(dev.map(m->buffer));
        if (texels == nullptr) continue;
        auto data = std::make_shared<std::vector<std::uint16_t>>(static_cast<std::size_t>(kReliefSide) * kReliefSide * 2);
        const std::size_t pitch = r::texture_copy_pitch(kReliefSide * 4) / 2;
        for (std::size_t z = 0; z < kReliefSide; ++z) std::memcpy(data->data() + z * kReliefSide * 2, texels + z * pitch, kReliefSide * 4);
        dev.unmap(m->buffer);
        m->data = std::move(data);
        m->at = m->asked;
        if (m == &f.far_mirror && f.water_wanted && f.flood == nullptr) {
            auto job = std::make_shared<ReliefField::Flood>();
            job->ground = m->data;
            job->at = m->at;
            job->tiles = tiles;
            const std::uint32_t below = f.plan.rings - f.plan.water_ring;
            const auto run = [job, below, quantum = static_cast<float>(terrain.quantum)] {
                JAGE_PROFILE_ZONE("terrain.relief-water", "terrain");
                const std::uint32_t side = kReliefSide, mask = side - 1;
                std::vector<float> base(static_cast<std::size_t>(side) * side), h(base.size()), own(base.size()), level, depth, share;
                const float step = 1.0f / static_cast<float>(1u << below);
                const RenderTile* tile = nullptr;
                for (std::uint32_t z = 0; z < side; ++z)
                    for (std::uint32_t x = 0; x < side; ++x) {
                        const std::int32_t px = job->at[0] + static_cast<std::int32_t>(x), pz = job->at[1] + static_cast<std::int32_t>(z);
                        const std::size_t c = static_cast<std::size_t>(z) * side + x;
                        const auto inside = [&](const RenderTile& t) {
                            const std::int32_t span = static_cast<std::int32_t>(t.samples - 1) << below;
                            return px >= 0 && pz >= 0 && px / span == static_cast<std::int32_t>(t.cx) && pz / span == static_cast<std::int32_t>(t.cz);
                        };
                        if (tile == nullptr || !inside(*tile)) {
                            tile = nullptr;
                            for (const auto& t : job->tiles) if (t != nullptr && inside(*t)) { tile = t.get(); break; }
                        }
                        if (tile == nullptr) { h[c] = -4.0e30f; continue; }
                        const std::int32_t quads = static_cast<std::int32_t>(tile->samples - 1);
                        const float lx = static_cast<float>(px - (static_cast<std::int32_t>(tile->cx) * quads << below)) * step, lz = static_cast<float>(pz - (static_cast<std::int32_t>(tile->cz) * quads << below)) * step;
                        base[c] = base_height(*tile, quantum, lx, lz);
                        const std::size_t at = (static_cast<std::size_t>(static_cast<std::uint32_t>(pz) & mask) * side + (static_cast<std::uint32_t>(px) & mask)) * 2;
                        h[c] = base[c] + half_value((*job->ground)[at]);
                        own[c] = half_value((*job->ground)[at + 1]);
                    }
                relief_flood(h, own, side, level, depth, share);
                job->texels.assign(base.size() * 2, 0.0f);
                for (std::uint32_t z = 0; z < side; ++z)
                    for (std::uint32_t x = 0; x < side; ++x) {
                        const std::size_t c = static_cast<std::size_t>(z) * side + x;
                        const std::uint32_t px = static_cast<std::uint32_t>(job->at[0]) + x, pz = static_cast<std::uint32_t>(job->at[1]) + z;
                        const std::size_t at = (static_cast<std::size_t>(pz & mask) * side + (px & mask)) * 2;
                        // the level over the world's base; the water of its own in 255ths before the point, the hollow's depth behind it
                        job->texels[at] = depth[c] > 0 ? level[c] : 0.0f;
                        job->texels[at + 1] = depth[c] > 0 ? std::round(std::clamp(share[c], 0.0f, 1.0f) * 255.0f) + depth[c] : 0.0f;
                    }
            };
            f.flood = job;
            jobs::run(jobs::JobDesc{.name = "terrain.relief-water", .subsystem = "terrain", .fn = run, .signal = &job->done, .top_level = true, .background = true});
        }
    }
    if (f.flood != nullptr && f.flood->done.done()) {
        f.upload = std::move(f.flood->texels);
        f.water_at = f.flood->at;
        f.flood.reset();
        f.water_ready = true;
        f.refinish = true;
        ++relief->version;
    }
}

void TerrainRenderer::Impl::relief_head(std::vector<std::uint32_t>& w, const ReliefField& f) const {
    w.resize(kReliefHead, 0);
    const std::span<std::uint32_t> out(w.data() + kHeaderWords, kReliefWords);
    relief_words(f.plan, out);
    out[0] = f.height_index; out[1] = f.surface_index; out[2] = rnd.sampler_index(true, true);
    out[4] = relief->patches.index;
    out[23] = bits(f.water_weight);
    if (f.fine.steps == 0) return;
    std::uint32_t* d = w.data() + kHeaderWords + kReliefWords;
    // the steps look for what the drawn points leave out; without the points for the layers' whole heights
    const bool points = f.plan.rings != 0;
    const float rest = std::clamp(relief->reach() * 0.5f, 0.003f, 0.02f), above = points ? rest : relief->rise, reach = points ? rest : relief->sink;
    const bool flat = f.fine.levels == 0;
    d[0] = f.detail_index; d[1] = f.fine.levels; d[2] = flat ? 0u : std::min(f.detail_first, f.fine.levels - 1); d[3] = f.fine.below; d[4] = bits(f.fine.fine);
    d[5] = flat || f.detail_weight > 0 ? f.fine.steps : 0u; d[6] = bits(above); d[7] = bits(reach); d[8] = bits(f.detail_weight);
    d[9] = bits(f.fine.fade_start); d[10] = bits(f.fine.fade_inverse);
    d[11] = !flat && ((material_flags & kFlagNoNormalMaps) != 0 || source.record.normal_array == 0) ? 1u : 0u;
    if (graph_puddles()) d[11] |= 2u;
}

void TerrainRenderer::Impl::relief_draws(const std::vector<TerrainNode>& from, const ReliefField& f, const std::function<bool(const TerrainNode&)>& sees, bool cuts, bool content, bool rings, std::vector<rn::ProceduralDraw>& out) {
    std::vector<std::uint32_t> words = header();
    relief_head(words, f);
    const std::size_t head = words.size(), patches_at = kHeaderWords + 4;
    struct Part { std::uint32_t first = 0, count = 0; schema::Vec3 lo{3e38f, 3e38f, 3e38f}, hi{-3e38f, -3e38f, -3e38f}; } parts[2];
    std::uint32_t node_ranges[2]{0xFFFFFFFFu, 0xFFFFFFFFu};
    const ReliefState::Form& form = relief->forms[f.plan.rings == 0 && f.fine.levels == 0 ? 1 : 0];
    const auto shown = [&](int pass) { return pass == 1 ? (stochastic_on ? form.holes : form.plain_holes) : (stochastic_on ? form.solid : form.plain_solid); };
    for (int pass = 0; pass < 2; ++pass) {
        Part& p = parts[pass];
        bool outside = false;
        p.first = static_cast<std::uint32_t>((words.size() - head) / kNodeWords);
        for (const TerrainNode& n : from) {
            if ((n.cut && cuts) != (pass == 1)) continue;
            if (!sees(n)) { outside = true; continue; }
            append(words, n);
            if (auto* work = rnd.view_work()) work->node(node_ranges[pass], n.level, n.lo, n.hi);
            p.lo = {std::min(p.lo.x, n.lo.x), std::min(p.lo.y, n.lo.y), std::min(p.lo.z, n.lo.z)};
            p.hi = {std::max(p.hi.x, n.hi.x), std::max(p.hi.y, n.hi.y), std::max(p.hi.z, n.hi.z)};
        }
        p.count = static_cast<std::uint32_t>((words.size() - head) / kNodeWords) - p.first;
        if (p.count == 0 && outside && !content) {
            const rn::GpuMesh* patch = rnd.meshes().mesh(rings ? relief->mesh : draw({}, 0, 0, {}, {}, pass == 1, false).mesh);
            if (patch != nullptr) rnd.world_holds(shown(pass), patch->layout);
        }
    }
    if (words.size() == head) return;
    const r::BufferHandle buffer = rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4), r::BufferUsage::Storage, "terrain-relief-nodes");
    stats.gpu_bytes += words.size() * 4;
    for (int pass = 0; pass < 2; ++pass) {
        const Part& p = parts[pass];
        if (p.count == 0) continue;
        std::uint64_t digest = 0;
        if (content) {
            digest = relief->version + 1;
            for (std::size_t k = 0; k < head; ++k) if (k != patches_at) digest = core::hash_combine(digest, words[k]);  // the patches' heights are in the version
            for (std::size_t k = 0; k < static_cast<std::size_t>(p.count) * kNodeWords; ++k) digest = core::hash_combine(digest, words[head + p.first * kNodeWords + k]);
            for (std::uint32_t k = 0; !slot_edits.empty() && k < p.count; ++k) digest = core::hash_combine(digest, slot_edits[words[head + (p.first + k) * kNodeWords] & 0xFFFFu]);
        }
        rn::ProceduralDraw d = draw(buffer, p.first, p.count, p.lo, p.hi, pass == 1, false, digest);
        if (rings) d.mesh = relief->mesh;
        d.material = shown(pass);
        d.draw_base = kReliefHead / kNodeWords + p.first;
        d.terrain_range = node_ranges[pass];
        out.push_back(d);
        stats.relief_nodes += p.count;
    }
}

void TerrainRenderer::Impl::relief_casters(const ReliefNodes& n, const ReliefField& f, const rn::ProceduralShadowView& to, std::vector<rn::ProceduralDraw>& out) {
    const auto sees = [&](const TerrainNode& t) { return to.casts(t.lo, t.hi); };
    relief_draws(n.rings, f, sees, hole_casters, true, true, out);
    relief_draws(n.flat, f, sees, hole_casters, true, false, out);
}

bool TerrainRenderer::Impl::relief_shadows(const ReliefField& f, const rn::ProceduralShadowView& to, std::vector<rn::ProceduralDraw>& out) {
    // rings finer than half the level's texel add nothing to its picture
    const float texel = to.view != nullptr ? to.view->texel_world : 0.0f;
    std::uint32_t first = 0;
    while (first < f.plan.rings && f.plan.step(first) < texel * 0.5f) ++first;
    if (first >= f.plan.rings) return false;
    // the camera's place held on a grid an eighth of the first ring wide: the level is drawn again only when it moves on by that much
    const float grid_step = std::exp2(std::floor(std::log2(std::max(f.plan.range[first] * 0.125f, 0.25f))));
    const schema::Vec3 eye = camera;
    const auto held = [&](float v) { return std::round(v / grid_step) * grid_step; };
    const schema::Vec3 at{held(eye.x), held(eye.y), held(eye.z)};
    std::vector<TerrainNode> own;
    ReliefNodes parted;
    select_nodes(view, frame, ranges, at, own, nullptr, nullptr);
    relief_nodes(own, f.plan, first, frame.spacing, relief->reach(), at, &relief->patches, true, parted);
    // asked of the level, not of this view: a strip or a rect takes its ground from where the level it lies in took it
    if (parted.rings.empty()) return false;
    camera = at;
    std::vector<std::vector<rn::ProceduralDraw>> plain(1);
    collect_view_nodes({&to, 1}, plain, parted.plain, true);
    out.insert(out.end(), plain[0].begin(), plain[0].end());
    relief_casters(parted, f, to, out);
    camera = eye;
    return true;
}

void TerrainRenderer::Impl::record_ahead(rn::Renderer& renderer, rendergraph::Graph& graph, std::vector<rendergraph::ResourceUse>& reads) {
    (void)renderer;
    if (relief == nullptr || relief->current == nullptr) return;
    ReliefField& f = *relief->current;
    ReliefState& s = *relief;
    // the draws find the field through the bindless table: only a declared read waits for this pass on Metal
    const auto declare = [&] {
        const std::pair<r::TextureHandle, r::ResourceState> field[] = {{f.height, f.state}, {f.surface, f.state}, {f.detail, f.detail_state}};
        for (const auto& [texture, state] : field)
            if (texture.valid() && state == r::ResourceState::ShaderRead) reads.push_back({graph.import_texture(texture, state, "terrain-relief-field"), rendergraph::Access::ShaderRead});
    };
    const auto buffer_of = [&](const std::vector<std::uint32_t>& list, bool water, const char* name) {
        std::vector<std::uint32_t> w = header();
        relief_head(w, f);
        w[3] &= ~kFlagNoMasks;  // the heights are read where the shading reads no mask, too
        if (f.fine.steps != 0) w[kHeaderWords + kReliefWords + 5] = f.fine.steps;  // they join as the steps will find them, before the first is taken
        w.resize(kReliefHead + kComposeWords, 0);
        std::uint32_t* c = w.data() + kReliefHead;
        const rn::GpuMaterial* m = rnd.materials().record(material);
        c[0] = s.albedo; c[1] = s.mask; c[2] = m != nullptr ? m->splat_sampler : 0u;
        if (m != nullptr && s.depth > 0 && (material_flags & kFlagNoLayers) == 0) { c[3] = m->terrain_layer_first; c[4] = m->terrain_layer_count; }
        if ((source.record.flags & rn::kHeightBlend) != 0) c[5] = bits(source.record.height_transition);
        if (stochastic_on) { c[6] = bits(source.record.stochastic[0]); c[7] = bits(source.record.stochastic[1]); }
        c[8] = f.ground_index;
        c[9] = static_cast<std::uint32_t>(list.size() / 4);
        c[10] = water && f.water_ready && f.water_wanted ? f.water_index : 0u;
        c[11] = f.plan.water_ring;
        c[12] = std::bit_cast<std::uint32_t>(f.water_at[0] + static_cast<std::int32_t>(kReliefSide / 2));
        c[13] = std::bit_cast<std::uint32_t>(f.water_at[1] + static_cast<std::int32_t>(kReliefSide / 2));
        c[14] = bits(f.share);
        w.insert(w.end(), list.begin(), list.end());
        return rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(w.data()), w.size() * 4), r::BufferUsage::Storage, name);
    };
    r::BufferHandle fresh;
    constexpr std::uint32_t pitch = r::texture_copy_pitch(kReliefSide * 4), wide = r::texture_copy_pitch(kReliefSide * 8);
    if (!f.upload.empty()) {
        if (!f.water.valid()) {
            r::TextureDesc td;
            td.format = r::Format::RG32Float;
            td.width = td.height = kReliefSide;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
            td.residency = r::BindlessResidency::Global;
            td.name = "terrain-relief-water";
            f.water = dev.create_texture(td);
            if (f.water.valid()) f.water_index = dev.bindless_alias(dev.bindless_index(f.water), r::kBindlessGlobalWindow);
            else f.water_ready = false;
        }
        if (f.water.valid()) {
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(wide) * kReliefSide, 0);
            for (std::size_t z = 0; z < kReliefSide; ++z) std::memcpy(bytes.data() + z * wide, f.upload.data() + z * kReliefSide * 2, kReliefSide * 8);
            fresh = rnd.upload_frame_buffer(bytes, r::BufferUsage::CopySource, "terrain-relief-fresh");
        }
        f.upload.clear();
    }
    // a ring's ground back to the CPU: the water's when it is wanted and moved on, the near one while something stands on it
    struct Copy { r::BufferHandle to; std::uint32_t ring; };
    std::vector<Copy> copies;
    const bool feet = s.asked.load(std::memory_order_relaxed) + 120 > rnd.frame_index() && s.asked.load(std::memory_order_relaxed) != 0;
    for (ReliefMirror* m : {&f.far_mirror, &f.near_mirror}) {
        const std::array<std::int32_t, 2> at{f.at[m->ring][0] * static_cast<std::int32_t>(kReliefTile), f.at[m->ring][1] * static_cast<std::int32_t>(kReliefTile)};
        const bool far = m == &f.far_mirror, wanted = f.plan.rings != 0 && (far ? f.water_wanted || feet : feet);
        if (!wanted || !m->dirty || m->pending || m->read.open(dev) || (far && f.flood != nullptr)) continue;
        // the water follows the camera in steps of four tiles; an edit asks at once
        if (far && m->data != nullptr && std::abs(at[0] - m->at[0]) < 32 && std::abs(at[1] - m->at[1]) < 32 && relief->version == f.version) continue;
        if (!m->buffer.valid()) {
            r::BufferDesc bd;
            bd.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(pitch) * kReliefSide, kMirrorBytes);
            bd.usage = r::BufferUsage::CopyDest;
            bd.memory = r::MemoryKind::Readback;
            bd.name = "terrain-relief-mirror";
            m->buffer = dev.create_buffer(bd);
            if (!m->buffer.valid()) continue;
        }
        m->read.clear();
        m->pending = true;
        m->dirty = false;
        m->frame = dev.frame_index();
        m->asked = at;
        if (far) f.version = relief->version;
        copies.push_back({m->buffer, m->ring});
    }
    if (f.compose.empty() && f.finish.empty() && f.detail_tiles.empty() && !fresh.valid() && copies.empty()) { declare(); return; }
    const std::uint32_t composed = static_cast<std::uint32_t>(f.compose.size() / 4), finished = static_cast<std::uint32_t>(f.finish.size() / 4);
    const std::uint32_t fine = static_cast<std::uint32_t>(f.detail_tiles.size() / 4);
    stats.relief_tiles = composed + finished + fine;
    const r::BufferHandle compose = composed != 0 ? buffer_of(f.compose, false, "terrain-relief-compose") : r::BufferHandle{};
    const r::BufferHandle finish = finished != 0 ? buffer_of(f.finish, true, "terrain-relief-finish") : r::BufferHandle{};
    const r::BufferHandle details = fine != 0 ? buffer_of(f.detail_tiles, false, "terrain-relief-fine") : r::BufferHandle{};
    f.compose.clear();
    f.finish.clear();
    f.detail_tiles.clear();
    const r::BufferHandle layers = rnd.materials().terrain_layer_buffer();
    rendergraph::PassDesc d;
    d.name = "terrain-relief";
    d.side_effects = true;
    if (upload_prologue) d.prologue = [ahead = upload_prologue](rendergraph::PassContext& ctx) { ahead(ctx.list); };
    if (fresh.valid()) {
        d.prologue = [ahead = upload_prologue, water = f.water, before = f.water_state, fresh](rendergraph::PassContext& ctx) {
            if (ahead) ahead(ctx.list);
            const r::TextureBarrier to[] = {{water, before, r::ResourceState::CopyDest}};
            ctx.list.barrier(to, {});
            r::TextureRegion region;
            region.width = region.height = kReliefSide;
            ctx.list.copy_buffer_to_texture(fresh, 0, wide, water, region);
            const r::TextureBarrier back[] = {{water, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
            ctx.list.barrier(back, {});
        };
        f.water_state = r::ResourceState::ShaderRead;
    }
    d.execute = [st = relief.get(), ground = f.ground, height = f.height, surface = f.surface, detail = f.detail, before = f.state, detail_before = f.detail_state, compose, finish, details, composed, finished, fine, layers](rendergraph::PassContext& ctx) {
        const auto run = [&](const ReliefKernel& k, r::BufferHandle words, std::uint32_t groups) {
            ctx.list.set_pipeline(k.pipeline);
            // a tier without the points has no field of them
            const auto write = [&](std::uint32_t slot, r::TextureHandle texture) { if (texture.valid()) ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, slot, texture, r::TextureRange{}); };
            for (const r::ShaderBinding& b : k.bindings) {
                if (b.name == "gDrawBuffer") ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, words, 0);
                else if (b.name == "gTerrainLayers") { if (layers.valid()) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, layers, 0); }
                else if (b.name == "gGroundOut") write(b.slot, ground);
                else if (b.name == "gHeightOut") write(b.slot, height);
                else if (b.name == "gDetailOut") write(b.slot, detail);
                else if (b.name == "gSurfaceOut") write(b.slot, surface);
            }
            ctx.list.dispatch(groups, 1, 1);
        };
        const auto to = [&](std::initializer_list<r::TextureHandle> textures, r::ResourceState a, r::ResourceState b) {
            std::vector<r::TextureBarrier> list;
            for (const r::TextureHandle t : textures) list.push_back({t, a, b});
            ctx.list.barrier(list, {});
        };
        if (composed != 0) {
            to({ground}, before, r::ResourceState::ShaderWrite);
            run(st->compose, compose, composed);
            to({ground}, r::ResourceState::ShaderWrite, r::ResourceState::ShaderRead);
        }
        if (finished != 0) {
            to({height, surface}, before, r::ResourceState::ShaderWrite);
            run(st->finish, finish, finished);
            to({height, surface}, r::ResourceState::ShaderWrite, r::ResourceState::ShaderRead);
        }
        if (fine != 0) {
            to({detail}, detail_before, r::ResourceState::ShaderWrite);
            run(st->detail, details, fine);
            to({detail}, r::ResourceState::ShaderWrite, r::ResourceState::ShaderRead);
        }
    };
    if (fine != 0) f.detail_state = r::ResourceState::ShaderRead;
    if (composed != 0) f.state = r::ResourceState::ShaderRead;
    if (!copies.empty()) {
        d.epilogue = [copies, ground = f.ground](rendergraph::PassContext& ctx) {
            const r::TextureBarrier to[] = {{ground, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
            ctx.list.barrier(to, {});
            for (const Copy& c : copies) {
                r::TextureRegion region;
                region.layer = c.ring;
                region.width = region.height = kReliefSide;
                ctx.list.copy_texture_to_buffer(ground, region, c.to, 0, pitch);
            }
            const r::TextureBarrier back[] = {{ground, r::ResourceState::CopySource, r::ResourceState::ShaderRead}};
            ctx.list.barrier(back, {});
        };
    }
    (void)graph.add_pass(std::move(d));
    declare();
}

}  // namespace jage::terrain
