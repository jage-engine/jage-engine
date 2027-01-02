#include "jage/ui/panel_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/scene/transform.hpp"

namespace jage::ui {
namespace {
namespace rn = renderer;
struct Panel {
    std::uint64_t image = 0, revision = 0, bytes = 0;
    std::uint32_t slot = 0, source = 0, material = 0;
    float alpha = -1;
    std::string key;
    WorldPanel appearance;
    rn::ProceduralPlace place;
    bool seen = false;
};

class Surfaces final : public PanelRenderer {
public:
    explicit Surfaces(rn::Renderer& renderer) : renderer_(renderer) {}
    ~Surfaces() override {
        for (auto& [id, p] : panels_) release(p);
        if (mesh_) renderer_.meshes().release(mesh_);
        if (vertices_.valid()) renderer_.device().destroy(vertices_);
        if (indices_.valid()) renderer_.device().destroy(indices_);
    }
    void start(std::uint64_t world) override {
        if (world != world_) {
            for (auto& [id, p] : panels_) release(p);
            panels_.clear();
            world_ = world;
        }
        for (auto& [id, p] : panels_) p.seen = false;
    }
    std::uint64_t target(const PanelSurface& surface, float scale) override;
    void finish() override {
        std::erase_if(panels_, [&](auto& item) {
            if (item.second.seen) return false;
            release(item.second);
            return true;
        });
    }
    bool empty() const override { return panels_.empty(); }
    std::uint64_t bytes() const override {
        std::uint64_t size = 0;
        for (const auto& [id, p] : panels_) size += p.bytes;
        return size;
    }
    bool draws_nothing(ecs::World& w) const override { return w.id() != world_ || panels_.empty(); }
    void collect(rn::Renderer&, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) override;
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<rendergraph::ResourceUse>&) override {}
private:
    rn::Renderer& renderer_;
    std::map<std::uint64_t, Panel> panels_;
    std::uint64_t world_ = 0;
    std::uint32_t mesh_ = 0;
    rhi::BufferHandle vertices_{}, indices_{};
    void release(Panel& p) {
        if (!p.key.empty()) renderer_.materials().remove(p.key);
        if (p.image) renderer_.release_render_texture(p.image);
    }
    void quad();
    bool material(Panel& p, const WorldPanel& value, float alpha);
};

void Surfaces::quad() {
    const auto vertex = [](float x, float y) {
        return rn::GpuVertex{x, y, 0, 0, 0, 1, 1, 0, 0, 1, x + 0.5f, 0.5f - y, 0, 0, 0xffffffffu, 0};
    };
    const rn::GpuVertex vertices[]{vertex(-0.5f, -0.5f), vertex(0.5f, -0.5f), vertex(0.5f, 0.5f), vertex(-0.5f, 0.5f)};
    const std::uint32_t indices[]{0, 1, 2, 0, 2, 3};
    if (!vertices_.valid()) vertices_ = renderer_.meshes().upload_vertices(vertices);
    rhi::BufferDesc desc;
    desc.size = sizeof(indices);
    desc.usage = rhi::BufferUsage::Index;
    desc.name = "world-panel";
    if (!indices_.valid()) indices_ = rhi::create_drawn_buffer(renderer_.device(), desc, {reinterpret_cast<const std::uint8_t*>(indices), sizeof(indices)});
    if (vertices_.valid() && indices_.valid()) mesh_ = renderer_.meshes().set_procedural(0, "world-panel", vertices_, 4, indices_, 6);
}

std::uint64_t Surfaces::target(const PanelSurface& s, float scale) {
    if (!mesh_) quad();
    auto [it, fresh] = panels_.try_emplace(s.entity.id());
    Panel& p = it->second;
    p.seen = true;
    const auto pixels = [scale](std::uint32_t size) { return std::max(1u, static_cast<std::uint32_t>(static_cast<float>(size)*scale + 0.5f)); };
    const auto w = pixels(s.width), h = pixels(s.height);
    if (fresh) p.key = "world-panel/" + std::to_string(s.entity.id());
    if (fresh || (p.image && renderer_.render_texture_size(p.image) != std::array{w, h})) {
        if (p.image) renderer_.release_render_texture(p.image);
        p.image = renderer_.create_render_texture(p.key, w, h);
        p.alpha = -1;
        if (!p.image) core::emit(core::Severity::Error, "ui-world", p.key + " cannot create a texture. Reduce size or pixels_per_metre.");
    }
    if (s.panel.material.id) renderer_.ask_material(s.panel.material.id);
    return p.image;
}

bool Surfaces::material(Panel& p, const WorldPanel& v, float alpha) {
    const auto image = renderer_.render_texture_target(p.image).texture;
    if (!image.valid()) return false;
    const auto slot = renderer_.device().bindless_index(image);
    auto& store = renderer_.materials();
    const auto source = v.material.id ? renderer_.bound_material(v.material.id) : rn::MaterialStore::kNoMaterial;
    const auto revision = v.material.id && store.live(source) ? store.revision(source) : 0;
    const auto& old = p.appearance;
    if (p.slot == slot && p.alpha == alpha && p.source == source && revision == p.revision &&
        old.lighting == v.lighting && old.depth == v.depth && old.double_sided == v.double_sided) return true;
    rn::GpuMaterial m;
    std::string shader = v.lighting == WorldLighting::Lit ? "Lit" : "Unlit";
    if (v.material.id) {
        if (!store.live(source)) return false;
        m = *store.record(source);
        shader = store.shader_of(source);
    } else {
        m.flags = rn::kTransparent;
        if (v.lighting == WorldLighting::Unlit) m.flags |= rn::kUnlit;
        if (v.double_sided) m.flags |= rn::kDoubleSided;
        auto state = rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Premultiply, false, v.double_sided ? rn::RenderFace::Both : rn::RenderFace::Front);
        if (v.depth == WorldDepth::AlwaysOnTop) state.ztest = 1 + static_cast<std::uint32_t>(rn::StencilCompare::Always);
        m.render_state = rn::make_render_state(state);
        m.features |= rn::GpuMaterial::kFeatureNoDepthNormals;
        rn::set_temporal_response(m, rn::TemporalResponse::SurfaceReactive);
    }
    m.base_map = slot;
    m.sampler = renderer_.textures().clamp_sampler();
    if (!v.material.id) for (int i = 0; i < 3; ++i) m.base_color[i] *= alpha;
    m.base_color[3] *= alpha;
    p.material = store.add(p.key, m, shader, (m.flags & rn::kTransparent) != 0, (m.flags & rn::kDoubleSided) != 0);
    if (!v.material.id) store.set_queue(p.material, v.depth == WorldDepth::AlwaysOnTop ? 4000 : 3000);
    p.slot = slot;
    p.source = source;
    p.revision = revision;
    p.appearance = v;
    p.alpha = alpha;
    return true;
}

void Surfaces::collect(rn::Renderer&, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) {
    if (!mesh_ || view.world.id() != world_) return;
    JAGE_PROFILE_ZONE("ui.world.panels.collect", "ui");
    const auto origin = renderer_.render_origin();
    for (auto& [id, p] : panels_) {
        const auto e = ecs::Entity::from_id(id);
        const auto* panel = view.world.get_read<WorldPanel>(e);
        if (!panel || !p.image || !view.world.has<scene::Transform>(e) || !view.world.enabled(e) || renderer_.extractor().presented_hidden(id)) continue;
        PanelSurface s{e, *panel, scene::world_of(view.world, e)};
        if (!place_panel(s, view.camera, origin)) continue;
        const auto& v = s.panel;
        const auto centre = s.pose.transform_point({(0.5f - v.pivot.x)*v.size.x, (v.pivot.y - 0.5f)*v.size.y, 0});
        auto& m = p.place.world;
        m = s.pose * scene::Mat4::scale(v.size.x, v.size.y, 1);
        m.m[12] = centre.x; m.m[13] = centre.y; m.m[14] = centre.z;
        const auto target = renderer_.render_texture_target(p.image);
        if (!target.texture.valid()) continue;
        const auto desc = renderer_.device().texture_desc(target.texture);
        p.bytes = 0;
        for (std::uint32_t i = 0; i < desc.mips; ++i)
            p.bytes += std::max(1u, target.width >> i) * std::max(1u, target.height >> i) * (desc.format == rhi::Format::RGBA16Float ? 8u : 4u);
        float alpha = 1;
        if (!view.settings.world_panel_mips) {
            const float depth = -view.view.transform_point({centre.x - origin.x, centre.y - origin.y, centre.z - origin.z}).z;
            const float pixels = std::hypot(m.m[4], m.m[5], m.m[6]) * std::abs(view.projection.m[5]) * static_cast<float>(view.height) * 0.5f /
                                 (view.camera.camera.orthographic ? 1.0f : std::max(0.0001f, depth));
            alpha = std::min(1.0f, 3 - static_cast<float>(target.height) / pixels);
        }
        if (alpha <= 0 || !material(p, v, alpha)) continue;
        rn::ProceduralDraw d;
        d.mesh = mesh_; d.material = p.material; d.place = &p.place;
        d.entity = id; d.layers = v.layers;
        d.sorting_layer = v.sorting_layer; d.order_in_layer = v.order_in_layer; d.sort_bias = v.sort_bias;
        const auto extent = [&](int i) { return (std::abs(m.m[i]) + std::abs(m.m[i + 4])) * 0.5f; };
        d.bounds_min = {centre.x - extent(0), centre.y - extent(1), centre.z - extent(2)};
        d.bounds_max = {centre.x + extent(0), centre.y + extent(1), centre.z + extent(2)};
        out.push_back(d);
    }
}
}  // namespace

std::unique_ptr<PanelRenderer> PanelRenderer::make(renderer::Renderer& renderer) { return std::make_unique<Surfaces>(renderer); }
}  // namespace jage::ui
