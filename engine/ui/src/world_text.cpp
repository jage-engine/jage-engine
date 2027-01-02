#include "jage/ui/world.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/transform.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::ui {
namespace {
namespace rn = renderer;
constexpr float em = 64;
using schema::Vec3;
using scene::Mat4;

struct Override { std::string text; std::uint64_t change = 0; };
using Overrides = std::map<std::uint64_t, Override>;
std::mutex changes;
std::map<std::uint64_t, Overrides> overrides;
std::uint64_t serial = 0;

void forget(ecs::World& world) {
    const std::lock_guard lock(changes);
    overrides.erase(world.id());
}
[[maybe_unused]] const bool installed = (ecs::on_world_destroy(&forget), true);

struct Key {
    std::string value, language;
    std::uint64_t family, revision;
    float size, width, height, spacing, x, y;
    TextAlign align;
    auto operator<=>(const Key&) const = default;
};
struct Run {
    std::uint64_t page = 0;
    std::uint32_t mesh = 0;
    rhi::BufferHandle vertices{}, indices{};
};
struct Layout {
    TextBlock block;
    std::vector<Run> runs;
    float left = 0, bottom = 0, right = 0, top = 0;
    bool uploaded = false, used = false;
};
struct Sign {
    WorldText value{};
    Mat4 world;
    rn::ProceduralPlace place;
    std::uint64_t change = 0, terms = 0, revision = 0;
    std::string language;
    Layout* current = nullptr;
    Layout* wanted = nullptr;
    bool seen = false;
};
struct Binding {
    std::string key;
    std::uint32_t material = 0;
    bool used = false;
};
using MaterialKey = std::tuple<std::uint32_t, WorldLighting, WorldDepth, bool>;

float linear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
void tint(float* out, const schema::Color& c) {
    out[0] = linear(c.r); out[1] = linear(c.g); out[2] = linear(c.b); out[3] = c.a;
}
float length(const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

// The camera matrix is relative to the render origin. Procedural placements and bounds are absolute.
bool place(Sign& sign, const rn::ProceduralView& view, const Vec3& origin, rn::ProceduralDraw& d) {
    const WorldText& t = sign.value;
    const Mat4& camera = view.camera.world;
    Mat4& m = sign.place.world;
    m = sign.world;
    const float sx = length(m.m), sy = length(m.m + 4), sz = length(m.m + 8);
    if (!(sx > 0 && sy > 0 && sz > 0) || !std::isfinite(sx + sy + sz)) return false;
    const Vec3 p{m.m[12] - origin.x, m.m[13] - origin.y, m.m[14] - origin.z};
    const float x = camera.m[12] - p.x, y = camera.m[13] - p.y, z = camera.m[14] - p.z;
    const float distance2 = x * x + y * y + z * z;
    if (!std::isfinite(distance2) || (t.max_distance > 0 && distance2 > t.max_distance * t.max_distance)) return false;
    const float depth = -view.view.transform_point(p).z;
    const float pixels = t.size * sy * std::abs(view.projection.m[5]) * static_cast<float>(view.height) * 0.5f /
                         (view.camera.camera.orthographic ? 1.0f : std::max(0.0001f, depth));
    const float limit = view.settings.world_text_min_pixels;
    if (pixels <= limit) return false;
    if (t.facing == WorldFacing::Billboard) {
        for (int i = 0; i < 3; ++i) {
            m.m[i] = camera.m[i] * sx;
            m.m[i + 4] = camera.m[i + 4] * sy;
            m.m[i + 8] = camera.m[i + 8] * sz;
        }
    } else if (t.facing == WorldFacing::BillboardUp) {
        const float dx = view.camera.camera.orthographic ? camera.m[8] : x;
        const float dz = view.camera.camera.orthographic ? camera.m[10] : z;
        const float n = std::sqrt(dx * dx + dz * dz);
        const float s = n > 0 ? dx / n : 0, c = n > 0 ? dz / n : 1;
        m.m[0] = c * sx; m.m[1] = 0; m.m[2] = -s * sx;
        m.m[4] = 0; m.m[5] = sy; m.m[6] = 0;
        m.m[8] = s * sz; m.m[9] = 0; m.m[10] = c * sz;
    }
    const Layout& l = *sign.current;
    const Vec3 centre = m.transform_point({(l.left + l.right) / 2, (l.top + l.bottom) / 2, 0});
    const auto extent = [&](int i) { return (std::abs(m.m[i]) * (l.right - l.left) + std::abs(m.m[i + 4]) * (l.top - l.bottom)) / 2; };
    d.bounds_min = {centre.x - extent(0), centre.y - extent(1), centre.z - extent(2)};
    d.bounds_max = {centre.x + extent(0), centre.y + extent(1), centre.z + extent(2)};
    d.place = &sign.place;
    sign.place.words.m[8] = std::min(1.0f, (pixels / limit - 1) * 2);
    return true;
}

class TextSource final : public rn::ProceduralSource {
public:
    TextSource(rn::Renderer& renderer, WorldFontSource source, WorldTextSelection* selection) : renderer_(renderer), source_(source), selection_(selection) {}
    ~TextSource() override { clear(); }
    void begin_frame(rn::Renderer&, ecs::World& world, const rn::RenderSettings&) override;
    void collect(rn::Renderer&, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) override;
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<rendergraph::ResourceUse>&) override {}
    bool unsettled() const noexcept override { return waiting_; }
    bool draws_nothing(ecs::World& world) const override { return !query(world).any(); }
private:
    rn::Renderer& renderer_;
    WorldFontSource source_;
    WorldTextSelection* selection_;
    WorldFonts resources_;
    TextScratch scratch_;
    mutable std::optional<ecs::Query> query_;
    mutable std::uint64_t world_ = 0;
    std::map<Key, Layout> layouts_;
    std::map<std::uint64_t, Sign> signs_;
    std::map<MaterialKey, Binding> bindings_;
    std::set<std::uint64_t> warned_;
    std::uint64_t next_ = 0, shown_world_ = 0;
    bool waiting_ = false;

    ecs::Query& query(ecs::World& world) const {
        if (world.id() != world_) {
            world_ = world.id();
            query_.emplace(world, ecs::QueryDesc{{ecs::type_id<WorldText>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        }
        return *query_;
    }
    void release(Layout& l);
    void clear();
    void sync(Sign& sign, const WorldText& t, const Override& replacement);
    void upload(const Key& key, Layout& l);
    void flush();
    std::uint32_t material(const WorldText& t, std::uint32_t page);
};

void TextSource::release(Layout& l) {
    for (const Run& run : l.runs) {
        if (run.mesh != 0) renderer_.meshes().release(run.mesh);
        if (run.vertices.valid()) renderer_.device().destroy(run.vertices);
        if (run.indices.valid()) renderer_.device().destroy(run.indices);
    }
    l.runs.clear();
}

void TextSource::clear() {
    for (auto& [k, l] : layouts_) release(l);
    for (auto& [k, b] : bindings_) renderer_.materials().remove(b.key);
    layouts_.clear();
    bindings_.clear();
    signs_.clear();
    resources_ = {};
}

void TextSource::sync(Sign& sign, const WorldText& t, const Override& replacement) {
    const WorldText& old = sign.value;
    const FontSet& fonts = *resources_.fonts;
    const std::string_view language = resources_.terms ? resources_.terms->current_language() : std::string_view{};
    const bool changed = !sign.wanted || sign.change != replacement.change || sign.revision != fonts.face_revision() ||
        sign.language != language || sign.terms != resources_.terms_revision || old.text != t.text || old.term != t.term ||
        old.font_family != t.font_family || old.size != t.size || old.align != t.align || old.pivot.x != t.pivot.x ||
        old.pivot.y != t.pivot.y || old.wrap_width != t.wrap_width || old.line_height != t.line_height || old.letter_spacing != t.letter_spacing;
    if (!sign.wanted || old.color.r != t.color.r || old.color.g != t.color.g || old.color.b != t.color.b || old.color.a != t.color.a ||
        old.outline_color.r != t.outline_color.r || old.outline_color.g != t.outline_color.g || old.outline_color.b != t.outline_color.b ||
        old.outline_color.a != t.outline_color.a || old.outline != t.outline) {
        tint(sign.place.words.m, t.color);
        tint(sign.place.words.m + 4, t.outline_color);
        sign.place.words.m[9] = t.outline * em;
    }
    sign.value = t;
    sign.seen = true;
    if (!changed) return;
    sign.language = language;
    sign.terms = resources_.terms_revision;
    sign.change = replacement.change;
    sign.revision = fonts.face_revision();
    std::string value = replacement.change ? replacement.text : std::string(schema::intern_text(t.text));
    if (!replacement.change && value.empty() && t.term.term && resources_.terms) value = resources_.terms->localize(schema::term_text(t.term));
    Key key{std::move(value), sign.language, t.font_family.hash, sign.revision, t.size, t.wrap_width, t.line_height, t.letter_spacing, t.pivot.x, t.pivot.y, t.align};
    auto [it, fresh] = layouts_.try_emplace(std::move(key));
    sign.wanted = &it->second;
    if (fresh) {
        const TextStyle style = world_text_style(t, language);
        if (!style.font_family.empty() && fonts.find_family(style.font_family) >= fonts.count() && warned_.insert(t.font_family.hash).second)
            core::emit(core::Severity::Warning, "ui-world", "no font family '" + style.font_family + "' in the project, using the default face");
        layout_text(it->first.value, style, fonts, scratch_, it->second.block);
    }
}

// One mesh per consecutive page run keeps combining marks in the order the shaper gave them.
void TextSource::upload(const Key& key, Layout& l) {
    auto& glyphs = l.block.glyphs;
    // A space that just finished has an empty quad and no page. Keep the letters on either side in one draw.
    std::erase_if(glyphs, [](const GlyphQuad& g) { return g.w <= 0 || g.h <= 0 || g.u0 == g.u1 || g.v0 == g.v1; });
    const float metres = key.size / em;
    const float px = key.x * (key.width > 0 ? key.width : l.block.width * metres), py = key.y * l.block.height * metres;
    std::vector<rn::GpuVertex> vertices;
    std::vector<std::uint32_t> indices;
    for (std::size_t first = 0; first < glyphs.size();) {
        const auto page = glyphs[first].texture_key;
        vertices.clear();
        indices.clear();
        while (first < glyphs.size() && glyphs[first].texture_key == page) {
            const GlyphQuad& g = glyphs[first++];
            const auto& atlas = resources_.fonts->face(g.face).atlas;
            const float scale = atlas.pixel_size > 0 && atlas.radius > 0 ? em * atlas.radius / atlas.pixel_size : 1;
            const float u = std::abs(g.w / (g.u1 - g.u0)) / scale, v = std::abs(g.h / (g.v1 - g.v0)) / scale;
            const float x = g.x * metres - px, y = py - g.y * metres, r = x + g.w * metres, b = y - g.h * metres;
            if (vertices.empty() && l.runs.empty()) { l.left = x; l.right = r; l.bottom = b; l.top = y; }
            l.left = std::min(x, l.left); l.right = std::max(r, l.right); l.bottom = std::min(b, l.bottom); l.top = std::max(y, l.top);
            const auto base = static_cast<std::uint32_t>(vertices.size());
            const auto corner = [&](float cx, float cy, float cu, float cv) {
                vertices.push_back(rn::GpuVertex{cx, cy, 0, 0, 0, 1, scale, g.embolden, g.color ? 1.0f : 0.0f, 1, cu, cv, u, v, 0xFFFFFFFFu, 0});
            };
            corner(x, b, g.u0, g.v1); corner(r, b, g.u1, g.v1); corner(r, y, g.u1, g.v0); corner(x, y, g.u0, g.v0);
            indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
        }
        Run& run = l.runs.emplace_back();
        run.page = page;
        run.vertices = renderer_.meshes().upload_vertices(vertices);
        rhi::BufferDesc desc;
        desc.size = indices.size() * sizeof(std::uint32_t);
        desc.usage = rhi::BufferUsage::Index;
        desc.name = "world-text";
        run.indices = rhi::create_drawn_buffer(renderer_.device(), desc, {reinterpret_cast<const std::uint8_t*>(indices.data()), indices.size() * sizeof(std::uint32_t)});
        if (run.vertices.valid() && run.indices.valid())
            run.mesh = renderer_.meshes().set_procedural(0, "world-text/" + std::to_string(++next_), run.vertices, static_cast<std::uint32_t>(vertices.size()), run.indices, static_cast<std::uint32_t>(indices.size()));
        if (run.mesh == 0) { release(l); return; }
    }
    l.uploaded = true;
    l.block = {};
}

void TextSource::flush() {
    FontSet& fonts = *resources_.fonts;
    DeviceTextures& pages = *resources_.pages;
    const bool fixed = fonts.clock() == GlyphClock::Fixed;
    if (fixed && fonts.pending() != 0) fonts.settle();
    pages.sync_glyphs(fonts);
    if (!pages.glyphs_pending()) return;
    if (fixed) { pages.settle(); return; }
    auto& dev = renderer_.device();
    auto* cl = dev.create_command_list(rhi::QueueType::Graphics, "world-text-pages");
    if (!cl) return;
    cl->begin();
    (void)pages.record(*cl, rhi::FrameUploads::Mode::Bounded);
    cl->end();
    rhi::CommandList* lists[]{cl};
    renderer_.order_after(rhi::QueueType::Graphics, dev.submit(rhi::QueueType::Graphics, lists));
    dev.destroy_command_list(cl);
}

void TextSource::begin_frame(rn::Renderer&, ecs::World& world, const rn::RenderSettings&) {
    waiting_ = false;
    if (selection_) selection_->rects.clear();
    if (world.id() != shown_world_) {
        clear();
        shown_world_ = world.id();
    }
    auto& q = query(world);
    if (!q.any()) {
        if (resources_.fonts) {
            clear();
            const std::lock_guard lock(changes);
            if (auto it = overrides.find(world.id()); it != overrides.end())
                std::erase_if(it->second, [&](const auto& entry) { return !world.has<WorldText>(ecs::Entity::from_id(entry.first)); });
        }
        return;
    }
    JAGE_PROFILE_ZONE("ui.world.text", "ui");
    bool terms = false;
    for (auto& chunk : q.chunks()) for (const WorldText& t : chunk.get_read<WorldText>()) terms |= t.term.term != 0;
    WorldFonts next = source_(renderer_, terms);
    if (next.fonts != resources_.fonts || next.pages != resources_.pages) clear();
    resources_ = std::move(next);
    if (!resources_.fonts || !resources_.pages) return;
    FontSet& fonts = *resources_.fonts;
    fonts.place_finished();
    resources_.pages->take_atlases(fonts);
    for (auto& [id, sign] : signs_) sign.seen = false;
    for (auto& [key, layout] : layouts_) layout.used = false;
    {
        const std::lock_guard lock(changes);
        const auto found = overrides.find(world.id());
        const Override empty;
        for (auto& chunk : q.chunks()) {
            const auto texts = chunk.get_read<WorldText>();
            const auto entities = chunk.entities();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                const WorldText& t = texts[i];
                if (!chunk.enabled(i) || !t.enabled || t.size <= 0 || !std::isfinite(t.size + t.wrap_width + t.line_height + t.letter_spacing + t.pivot.x + t.pivot.y)) continue;
                const auto id = entities[i].id();
                Sign& sign = signs_[id];
                const Override& value = found != overrides.end() && found->second.contains(id) ? found->second.at(id) : empty;
                sync(sign, t, value);
                sign.wanted->used = true;
            }
        }
        if (found != overrides.end()) std::erase_if(found->second, [&](const auto& entry) { return !world.has<WorldText>(ecs::Entity::from_id(entry.first)); });
    }
    flush();
    std::erase_if(signs_, [](const auto& e) { return !e.second.seen; });
    for (auto& [key, l] : layouts_) {
        if (!l.used || l.uploaded || l.block.face_pending) continue;
        if (l.block.pending_glyphs) (void)fill_pending(l.block, fonts);
        if (l.block.complete(fonts)) upload(key, l);
    }
    for (auto& [id, sign] : signs_) {
        if (sign.wanted->uploaded) sign.current = sign.wanted;
        else waiting_ = true;
        if (sign.current) sign.current->used = true;
    }
    for (auto it = layouts_.begin(); it != layouts_.end();) {
        if (it->second.used) { ++it; continue; }
        release(it->second);
        it = layouts_.erase(it);
    }
    for (auto it = bindings_.begin(); it != bindings_.end();) {
        if (it->second.used) { it->second.used = false; ++it; continue; }
        renderer_.materials().remove(it->second.key);
        it = bindings_.erase(it);
    }
}

std::uint32_t TextSource::material(const WorldText& t, std::uint32_t page) {
    const auto [it, fresh] = bindings_.try_emplace(MaterialKey{page, t.lighting, t.depth, t.double_sided});
    Binding& b = it->second;
    b.used = true;
    if (fresh) {
        rn::GpuMaterial m;
        m.flags = rn::kTransparent;
        if (t.lighting == WorldLighting::Unlit) m.flags |= rn::kUnlit;
        if (t.double_sided) m.flags |= rn::kDoubleSided;
        auto state = rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Premultiply, false, t.double_sided ? rn::RenderFace::Both : rn::RenderFace::Front);
        if (t.depth == WorldDepth::AlwaysOnTop) state.ztest = 1 + static_cast<std::uint32_t>(rn::StencilCompare::Always);
        m.render_state = rn::make_render_state(state);
        rn::set_temporal_response(m, rn::TemporalResponse::SurfaceReactive);
        m.base_map = page;
        m.sampler = renderer_.textures().clamp_sampler();
        b.key = "world-text/" + std::to_string(++next_);
        b.material = renderer_.materials().add(b.key, m, rn::kWorldTextShader, true, t.double_sided);
        renderer_.materials().set_queue(b.material, t.depth == WorldDepth::AlwaysOnTop ? 4000 : 3000);
    }
    return b.material;
}

void TextSource::collect(rn::Renderer&, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) {
    const bool selecting = selection_ && selection_->requested && view.primary && !view.capture;
    if (selecting) selection_->rects.clear();
    if (signs_.empty()) return;
    JAGE_PROFILE_ZONE("ui.world.text.collect", "ui");
    for (auto& [id, sign] : signs_) {
        const WorldText& t = sign.value;
        if (renderer_.extractor().presented_hidden(id)) continue;
        sign.world = scene::world_of(view.world, ecs::Entity::from_id(id));
        rn::ProceduralDraw d;
        if (!sign.current || (t.layers & view.camera.camera.layers) == 0 || !place(sign, view, renderer_.render_origin(), d)) continue;
        d.layers = t.layers;
        d.entity = id;
        d.sorting_layer = t.sorting_layer;
        d.order_in_layer = t.order_in_layer;
        d.sort_bias = t.sort_bias;
        const auto& runs = sign.current->runs;
        if (std::ranges::any_of(runs, [&](const Run& r) { return !resources_.pages->glyph_page(r.page).valid(); })) continue;
        if (selecting && !runs.empty()) {
            const auto& l = *sign.current;
            const auto& pose = sign.place.world;
            selection_->rects.push_back({id, {pose.transform_point({l.left, l.top, 0}), pose.transform_point({l.right, l.top, 0}),
                                               pose.transform_point({l.right, l.bottom, 0}), pose.transform_point({l.left, l.bottom, 0})},
                                         t.depth == WorldDepth::AlwaysOnTop});
        }
        for (const Run& run : runs) {
            d.mesh = run.mesh;
            d.material = material(t, renderer_.device().bindless_index(resources_.pages->glyph_page(run.page)));
            out.push_back(d);
        }
    }
}
}  // namespace

std::unique_ptr<renderer::ProceduralSource> world_text_source(renderer::Renderer& renderer, WorldFontSource source, WorldTextSelection* selection) {
    return std::make_unique<TextSource>(renderer, source, selection);
}

void set_world_text(ecs::World& world, ecs::Entity entity, std::string_view utf8) {
    if (!world.has<WorldText>(entity)) return;
    const std::lock_guard lock(changes);
    auto& value = overrides[world.id()][entity.id()];
    if (value.change == 0 || value.text != utf8) { value.text = utf8; value.change = ++serial; }
}

TextStyle world_text_style(const WorldText& text, std::string_view language) {
    TextStyle style;
    style.font_size = em;
    style.font_family = schema::intern_text(text.font_family);
    style.language = language;
    style.align = text.align;
    style.line_height = text.line_height * em;
    style.letter_spacing = text.letter_spacing * em;
    if (text.wrap_width > 0 && text.size > 0) style.max_width = text.wrap_width / text.size * em;
    return style;
}

schema::Vec2 measure_world_text(const WorldText& text, std::string_view utf8, const FontSet& fonts, std::string_view language) {
    const TextBlock block = layout_text(utf8, world_text_style(text, language), fonts);
    return {text.wrap_width > 0 ? text.wrap_width : block.width * text.size / em, block.height * text.size / em};
}
}  // namespace jage::ui
