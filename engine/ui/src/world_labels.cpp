#include "jage/ui/world.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <set>
#include <tuple>

#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/validation.hpp"
#include "jage/scene/transform.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"

namespace jage::ui {
scene::CheckDocument world_ui_check(const scene::Project& project);
JAGE_REGISTER(scene::project_checks, scene::ProjectCheck{"world UI", world_ui_check});

namespace {
using schema::Vec3;
using scene::Mat4;

constexpr std::string_view kSheet = R"(
.jage-label {
    position: absolute;
    padding: 5px 12px;
    background-color: #152430ed;
    border-radius: 6px;
    color: #fff8e7;
    font-size: 18px;
    white-space: nowrap;
    text-align: center;
}
)";
constexpr Placement kHidden{0, 0, 0, false};
std::atomic<std::uint32_t> generation{0};

struct Reference {
    Element* ptr = nullptr;
    std::weak_ptr<const void> life;
    void bind(Element& e) { ptr = &e; life = e.lifetime(); }
    Element* get() const { return !life.expired() && ptr->document() ? ptr : nullptr; }
};

struct Item {
    Reference instance;
    ecs::Entity entity{};
    core::Vec3d point;
    WorldLabel desc;
    WorldLabelState state;
    LabelMotion motion;
    LabelBox box;
    Vec3 anchor;
    std::string replacement;
    float distance_alpha = 1, sight = 1;
    std::uint64_t checked = 0, serial = 0;
    std::uint32_t handle = 0;
    bool seen = false, blocked = false, dirty = true, candidate = false;
};

struct Projection {
    Mat4 view, projection;
    Vec3 eye;
    LabelRect viewport, bounds;
    float near_plane;

    Projection(const renderer::ExtractedCamera& camera, Document& doc) {
        const auto& c = camera.camera;
        view = renderer::camera_view(camera.world);
        eye = camera.world.transform_point({});
        near_plane = c.near_plane;
        const float pixels = doc.pixel_grid() > 0 ? doc.pixel_grid() : 1;
        const auto w = core::saturate_cast<std::uint32_t>(std::round(doc.width() * pixels));
        const auto h = core::saturate_cast<std::uint32_t>(std::round(doc.height() * pixels));
        const auto r = renderer::camera_pixel_rect(c, w, h);
        projection = renderer::camera_projection(c, renderer::camera_aspect(c, w, h));
        viewport = {static_cast<float>(r.x) / pixels, static_cast<float>(r.y) / pixels,
                    static_cast<float>(r.width) / pixels, static_cast<float>(r.height) / pixels};
        const Rect safe = doc.safe_rect();
        bounds.x = std::max(viewport.x, safe.x);
        bounds.y = std::max(viewport.y, safe.y);
        bounds.width = std::min(viewport.x + viewport.width, safe.x + safe.width) - bounds.x;
        bounds.height = std::min(viewport.y + viewport.height, safe.y + safe.height) - bounds.y;
    }

    Vec3 project(Vec3 p) const {
        const Vec3 v = view.transform_point(p);
        const auto clip = projection.transform({v.x, v.y, v.z, 1});
        const float w = std::max(0.00001f, std::abs(clip.w));
        return {viewport.x + viewport.width * 0.5f * (1 + clip.x / w),
                viewport.y + viewport.height * 0.5f * (1 - clip.y / w), -v.z};
    }

    bool gather(Item& item, const Mat4& pose) const {
        const auto& d = item.desc;
        const auto a = item.anchor = pose.transform_point(d.offset);
        const float x = a.x - eye.x, y = a.y - eye.y, z = a.z - eye.z;
        const float distance = item.state.distance = std::sqrt(x*x + y*y + z*z);
        const float end = d.max_distance > 0 ? d.max_distance : d.fade_distance * 1.25f;
        if (!std::isfinite(distance) || (end > 0 && distance >= end)) return false;
        item.distance_alpha = d.fade_distance > 0 && distance > d.fade_distance ? (end - distance) / (end - d.fade_distance) : 1;
        const Vec3 p = project(a);
        auto& b = item.box;
        b.depth = p.z;
        b.priority = d.priority;
        b.gap = std::max(0.0f, d.gap);
        b.margin = std::max(0.0f, d.margin);
        b.side = d.side;
        b.moves = d.moves;
        b.clamp = d.edge == LabelEdge::Clamp;
        b.id = item.serial;
        b.owner = item.entity.valid() ? item.entity.id() : item.serial;
        b.anchor = {p.x, p.y};
        if (p.z < near_plane) {
            if (!b.clamp || p.z > 0) return false;
            const float dx = p.x - viewport.x - 0.5f * viewport.width;
            const float dy = p.y - viewport.y - 0.5f * viewport.height;
            const float k = 2 * (viewport.width + viewport.height) / std::max(0.00001f, std::max(std::abs(dx), std::abs(dy)));
            b.anchor.x += dx * k;
            b.anchor.y += dx == 0 && dy == 0 ? viewport.height : dy * k;
            return true;
        }
        if (p.x < bounds.x || p.x > bounds.x + bounds.width || p.y < bounds.y || p.y > bounds.y + bounds.height) return b.clamp;
        if (d.extent.x > 0 || d.extent.y > 0 || d.extent.z > 0) {
            float left = p.x, right = p.x, top = p.y, bottom = p.y;
            for (int i = 0; i < 8; ++i) {
                const auto corner = project(pose.transform_point({d.offset.x + ((i & 1) ? d.extent.x : -d.extent.x),
                                                                  d.offset.y + ((i & 2) ? d.extent.y : -d.extent.y),
                                                                  d.offset.z + ((i & 4) ? d.extent.z : -d.extent.z)}));
                if (corner.z < near_plane) continue;
                left = std::min(left, corner.x);
                right = std::max(right, corner.x);
                top = std::min(top, corner.y);
                bottom = std::max(bottom, corner.y);
            }
            b.anchor = {left, top, right - left, bottom - top};
        }
        return true;
    }
};

bool occluded(ecs::World& world, const Item& item, Vec3 eye) {
    const float d = item.state.distance;
    if (d <= 0.0001f) return false;
    const Vec3 a = item.anchor;
    physics::QueryFilter filter;
    filter.layers = item.desc.occlusion_layers;
    if (item.entity.valid()) {
        filter.ignore = physics::caster_of(world, item.entity);
        filter.ignore_also = item.entity;
    }
    physics::Hit hit;
    return physics::raycast(world, eye, {(a.x - eye.x) / d, (a.y - eye.y) / d, (a.z - eye.z) / d}, d, hit, filter) && hit.distance < d;
}

void remove_instance(Item& item) {
    if (auto* e = item.instance.get(); e && e->parent()) e->parent()->remove(e);
    item.instance = {};
}
}  // namespace

struct LabelLayer::Impl {
    ecs::World& world;
    Document& doc;
    LabelOptions options;
    ecs::Query query;
    scene::OriginWatch origin;
    std::map<std::uint64_t, Item> components;
    std::vector<std::unique_ptr<Item>> attached;
    struct Reservation {
        const Element* element;
        std::weak_ptr<const void> life;
    };
    std::map<std::uint32_t, Reservation> reserved;
    std::set<std::uint64_t> warned;
    std::vector<Item*> active, candidates, rays;
    std::vector<LabelBox> boxes;
    std::vector<LabelMotion*> motion;
    std::vector<LabelPlace> places;
    std::vector<LabelRect> keep;
    LabelScratch scratch;
    Stats stats;
    bool cut = true;
    std::uint32_t next_keep = 0, history = 0;
    std::uint64_t frame = 0, camera_id = 0;
    Reference lines;

    Impl(ecs::World& w, Document& d, const LabelOptions& o)
        : world(w), doc(d), options(o), query(w, ecs::QueryDesc{{ecs::type_id<WorldLabel>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false}), origin(w) {
        if (!o.markup.empty() && !d.load_markup(o.markup)) core::emit(core::Severity::Warning, "ui-world", "Check the XML in labels.markup");
        (void)d.add_stylesheet(kSheet, "world_labels.uss");
        if (!o.style.empty() && !d.add_stylesheet(o.style, "project_labels.uss")) core::emit(core::Severity::Warning, "ui-world", "Check the rules in labels.style");
        d.root().set_picking(false);
    }

    void leaders() {
        if (lines.get()) return;
        auto& element = doc.root().insert(0, make_element("VisualElement"));
        lines.bind(element);
        element.set_picking(false);
        element.set_inline_style("position: absolute; width: 100%; height: 100%");
        element.on_paint = [this](Element&, DrawList& out, const Rect&) {
            for (const auto* item : candidates) {
                const auto& s = item->state;
                if (!item->desc.leader || !s.shown || !s.slot || s.clamped) continue;
                const auto& b = item->box;
                out.line(s.x + b.width / 2, s.y + b.height / 2, b.anchor.x + b.anchor.width / 2, b.anchor.y + b.anchor.height / 2,
                         1.5f, {1, 1, 1, s.opacity * 0.85f});
            }
        };
    }

    void sync(Item& item, const WorldLabel& d) {
        const auto& old = item.desc;
        if (old.template_name != d.template_name) remove_instance(item);
        auto* e = item.instance.get();
        if (!e) {
            const auto key = d.template_name.empty() ? std::string_view("jage-label") : schema::intern_text(d.template_name);
            Element* pattern = doc.find(key);
            ElementPtr root;
            if (pattern && pattern->type() == "Template" && pattern->child_count() == 1) {
                std::unordered_map<const Element*, Element*> copies;
                root = pattern->child(0)->clone(copies);
            } else {
                if (!d.template_name.empty() && warned.insert(d.template_name.hash).second)
                    core::emit(core::Severity::Warning, "ui-world", "Give label template '" + std::string(key) + "' one root. Using jage-label");
                root = make_element("Label");
                root->add_class("jage-label");
            }
            root->set_inline_property("position", "absolute");
            root->set_placement(kHidden);
            root->set_default_picking(false);
            e = &doc.root().add(std::move(root));
            item.instance.bind(*e);
            item.dirty = true;
        }
        if (item.dirty || old.style_class != d.style_class) {
            if (!old.style_class.empty()) e->remove_class(schema::intern_text(old.style_class));
            if (!d.style_class.empty()) e->add_class(schema::intern_text(d.style_class));
        }
        if (item.dirty || old.term != d.term || old.text != d.text) {
            auto* text = e->find("text");
            if (!text) text = e;
            const auto value = item.replacement.empty() ? schema::intern_text(d.text) : std::string_view(item.replacement);
            text->set_attribute("loc", value.empty() ? schema::term_text(d.term) : std::string_view{});
            text->set_text(value);
            if (value.empty() && !d.term.empty()) doc.mark_localization_dirty();
        }
        item.dirty = false;
        item.desc = d;
    }

    void synchronize() {
        JAGE_PROFILE_ZONE("ui.world.labels.sync", "ui");
        active.clear();
        candidates.clear();
        const bool moved = origin.moved();
        for (auto& [id, item] : components) item.seen = false;
        for (auto& chunk : query.chunks()) {
            const auto labels = chunk.get_read<WorldLabel>();
            const auto entities = chunk.entities();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                auto& item = components[entities[i].id()];
                item.entity = entities[i];
                item.serial = entities[i].id();
                item.seen = true;
                sync(item, labels[i]);
                active.push_back(&item);
            }
        }
        for (auto it = components.begin(); it != components.end();) {
            if (it->second.seen) { ++it; continue; }
            remove_instance(it->second);
            it = components.erase(it);
        }
        for (auto& p : attached) if (p && p->handle) {
            auto* e = p->instance.get();
            if (!e || e->parent() != &doc.root() || (p->entity.valid() && !world.alive(p->entity))) {
                if (!p->instance.life.expired()) p->instance.ptr->clear_placement();
                p->handle = 0;
                continue;
            }
            if (moved && !p->entity.valid()) p->point = origin.map(p->point);
            active.push_back(p.get());
        }
        if (std::ranges::any_of(active, [](const auto* i) { return i->desc.leader; })) leaders();
        (void)doc.update();
    }

    void gather(const Projection& projection, const renderer::ExtractedCamera& camera, std::size_t budget) {
        JAGE_PROFILE_ZONE("ui.world.labels.gather", "ui");
        stats.labels = static_cast<std::uint32_t>(active.size());
        const bool simulated = scene::transforms_scheduled(world);
        for (auto* i : active) {
            i->candidate = false;
            i->state = {};
            const auto* e = i->instance.get();
            if (!camera.valid || !e || !i->desc.enabled || !(camera.camera.layers & i->desc.layers) || e->style().display == Display::None) continue;
            Mat4 pose;
            if (i->entity.valid()) {
                if (!world.enabled(i->entity) || !world.has<scene::Transform>(i->entity)) continue;
                pose = simulated ? scene::world_of(world, i->entity) : scene::world_matrix(world, i->entity);
            } else {
                pose.m[12] = static_cast<float>(i->point.x);
                pose.m[13] = static_cast<float>(i->point.y);
                pose.m[14] = static_cast<float>(i->point.z);
            }
            if (!projection.gather(*i, pose)) continue;
            i->box.width = e->box().rect.width;
            i->box.height = e->box().rect.height;
            candidates.push_back(i);
        }
        stats.candidates = static_cast<std::uint32_t>(candidates.size());
        if (candidates.size() > budget) {
            const auto rank = [](const Item* i) { return std::tuple{i->desc.priority, i->state.distance, i->serial}; };
            auto last = candidates.begin() + static_cast<std::ptrdiff_t>(budget);
            std::nth_element(candidates.begin(), last, candidates.end(), [&](const Item* a, const Item* b) { return rank(a) < rank(b); });
            for (auto it = last; it != candidates.end(); ++it) (*it)->state.blocked = true;
            stats.blocked = static_cast<std::uint32_t>(candidates.size() - budget);
            candidates.resize(budget);
        }
        for (auto* i : candidates) i->candidate = true;
        for (auto* i : active) if (!i->candidate) {
            if (auto* e = i->instance.get()) e->set_placement(kHidden);
            i->motion = {};
            i->checked = 0;
            i->blocked = false;
        }
    }

    void visibility(Vec3 eye, std::size_t budget, float dt) {
        JAGE_PROFILE_ZONE("ui.world.labels.occlusion", "ui");
        rays.clear();
        for (auto* i : candidates) {
            if (budget && i->desc.occlusion != LabelOcclusion::None) rays.push_back(i);
            else { i->blocked = false; i->checked = 0; }
        }
        const auto older = [](const Item* a, const Item* b) { return std::tie(a->checked, a->serial) < std::tie(b->checked, b->serial); };
        if (rays.size() > budget) {
            std::nth_element(rays.begin(), rays.begin() + static_cast<std::ptrdiff_t>(budget), rays.end(), older);
            rays.resize(budget);
        }
        ++frame;
        for (auto* i : rays) {
            i->blocked = occluded(world, *i, eye);
            i->checked = frame;
            ++stats.rays;
        }
        for (auto* i : candidates) {
            const auto& d = i->desc;
            i->state.occluded = i->blocked;
            if (i->blocked) ++stats.occluded;
            i->box.suppressed = i->blocked && d.occlusion == LabelOcclusion::Hide;
            const float target = i->blocked && d.occlusion == LabelOcclusion::Fade ? std::clamp(d.occluded_opacity, 0.0f, 1.0f) : 1;
            const float step = cut || options.timing.fade <= 0 ? 1 : std::max(0.0f, dt) / options.timing.fade;
            i->sight += std::clamp(target - i->sight, -step, step);
        }
    }

    void place(LabelRect bounds, float dt) {
        JAGE_PROFILE_ZONE("ui.world.labels.place", "ui");
        boxes.clear();
        motion.clear();
        keep.clear();
        for (auto* i : candidates) {
            boxes.push_back(i->box);
            motion.push_back(&i->motion);
        }
        std::erase_if(reserved, [](const auto& entry) { return entry.second.life.expired(); });
        const auto scale_of = [](const Document& d) { return d.pixel_grid() > 0 ? d.pixel_grid() : 1; };
        for (const auto& [id, ref] : reserved) {
            const auto* e = ref.element;
            if (!e->document() || !e->placement_visible() || e->style().display == Display::None || e->style().visibility == Visibility::Hidden) continue;
            const Rect r = e->box().world;
            const float scale = scale_of(*e->document()) / scale_of(doc);
            keep.push_back({r.x * scale, r.y * scale, r.width * scale, r.height * scale});
        }
        places.resize(boxes.size());
        advance_labels(boxes, motion, keep, bounds, options.anchors_block, options.timing, dt, doc.pixel_grid(), cut, places, scratch);
    }

    void apply() {
        JAGE_PROFILE_ZONE("ui.world.labels.apply", "ui");
        for (std::size_t n = 0; n < candidates.size(); ++n) {
            auto& item = *candidates[n];
            auto* e = item.instance.get();
            if (!e) continue;
            const auto& p = item.motion.visible;
            auto& s = item.state;
            s.x = p.x;
            s.y = p.y;
            s.slot = p.slot;
            s.edge_angle = p.edge_angle;
            s.clamped = !p.in_view && item.box.clamp;
            s.blocked = !item.box.suppressed && (!places[n].placed || (item.motion.shown && !p.placed));
            s.opacity = p.placed ? item.motion.opacity * item.distance_alpha * item.sight : 0;
            s.shown = s.opacity > 0;
            if (s.shown) ++stats.shown;
            if (s.blocked) ++stats.blocked;
            if (s.shown && s.slot) ++stats.moved;
            e->toggle_class("jage-label--clamped", s.clamped);
            e->toggle_class("jage-label--occluded", s.occluded);
            if (auto* arrow = e->find("arrow")) arrow->style().rotate = s.edge_angle * 57.29578f;
            e->set_placement({p.x, p.y, s.opacity, s.shown});
        }
    }

    Item* lookup(LabelHandle h) const {
        if (!h.generation || h.index >= attached.size()) return nullptr;
        auto* p = attached[h.index].get();
        auto* e = p && p->handle == h.generation ? p->instance.get() : nullptr;
        return e && e->parent() == &doc.root() ? p : nullptr;
    }

    LabelHandle add(Element& e, ecs::Entity entity, const LabelDesc& desc) {
        if (e.parent() != &doc.root() || e.placement()) return {};
        std::size_t slot = 0;
        while (slot < attached.size() && attached[slot]->handle) ++slot;
        if (slot == attached.size()) attached.push_back(std::make_unique<Item>());
        auto& i = *attached[slot];
        i = {};
        i.instance.bind(e);
        i.desc = desc;
        i.entity = entity;
        i.handle = ++generation;
        i.serial = (std::uint64_t{1} << 63) | i.handle;
        e.set_placement(kHidden);
        return {static_cast<std::uint32_t>(slot), i.handle};
    }
};

LabelLayer::LabelLayer(ecs::World& world, Document& doc, const LabelOptions& options) : impl_(std::make_unique<Impl>(world, doc, options)) {}
LabelLayer::~LabelLayer() {
    if (auto* lines = impl_->lines.get()) lines->on_paint = {};
    for (auto& [id, i] : impl_->components) remove_instance(i);
    for (const auto& p : impl_->attached) if (p->handle) if (auto* e = p->instance.get()) e->clear_placement();
}
LabelHandle LabelLayer::attach(Element& element, ecs::Entity entity, const LabelDesc& desc) {
    return entity.valid() && impl_->world.has<scene::Transform>(entity) ? impl_->add(element, entity, desc) : LabelHandle{};
}
LabelHandle LabelLayer::attach(Element& element, const double position[3], const LabelDesc& desc) {
    const auto h = impl_->add(element, {}, desc);
    move(h, position);
    return h;
}
void LabelLayer::move(LabelHandle h, const double position[3]) noexcept {
    if (auto* i = impl_->lookup(h); i && !i->entity.valid() && position) i->point = {position[0], position[1], position[2]};
}
void LabelLayer::detach(LabelHandle h) noexcept {
    if (auto* i = impl_->lookup(h)) {
        i->handle = 0;
        i->state = {};
        i->instance.get()->clear_placement();
    }
}
Element* LabelLayer::element(ecs::Entity entity) const noexcept {
    const auto it = impl_->components.find(entity.id());
    return it == impl_->components.end() ? nullptr : it->second.instance.get();
}
void LabelLayer::set_text(ecs::Entity entity, std::string_view utf8) {
    if (!impl_->world.has<WorldLabel>(entity)) return;
    auto& i = impl_->components[entity.id()];
    if (i.replacement != utf8) {
        i.replacement = utf8;
        i.dirty = true;
    }
}
bool LabelLayer::state(ecs::Entity entity, WorldLabelState& out) const noexcept {
    const auto it = impl_->components.find(entity.id());
    if (it == impl_->components.end() || !it->second.seen) return false;
    out = it->second.state;
    return true;
}
bool LabelLayer::state(LabelHandle h, WorldLabelState& out) const noexcept {
    const auto* i = impl_->lookup(h);
    if (!i) return false;
    out = i->state;
    return true;
}
std::uint32_t LabelLayer::keep_out(const Element& e) {
    const auto id = ++impl_->next_keep;
    impl_->reserved.emplace(id, Impl::Reservation{&e, e.lifetime()});
    return id;
}
void LabelLayer::remove_keep_out(std::uint32_t id) noexcept { impl_->reserved.erase(id); }
void LabelLayer::set_timing(const LabelTiming& t) noexcept { impl_->options.timing = t; }
void LabelLayer::settle() noexcept { impl_->cut = true; }
std::size_t LabelLayer::storage_bytes() const noexcept {
    const auto& l = *impl_;
    const auto bytes = [](const auto& items) { return items.capacity() * sizeof(items.front()); };
    return l.scratch.storage_bytes() + l.components.size() * sizeof(decltype(l.components)::value_type) +
           bytes(l.attached) + l.attached.size() * sizeof(Item) + l.reserved.size() * sizeof(decltype(l.reserved)::value_type) +
           bytes(l.active) + bytes(l.candidates) + bytes(l.rays) + bytes(l.boxes) + bytes(l.motion) + bytes(l.places) + bytes(l.keep);
}
const LabelLayer::Stats& LabelLayer::stats() const noexcept { return impl_->stats; }

void LabelLayer::update_labels(const renderer::ExtractedCamera& camera, const renderer::RenderSettings& settings, float dt) {
    auto& l = *impl_;
    l.stats = {};
    l.synchronize();
    l.cut |= camera.entity != l.camera_id || l.history != camera.camera.history_epoch;
    l.history = camera.camera.history_epoch;
    l.camera_id = camera.entity;
    const Projection view(camera, l.doc);
    l.gather(view, camera, settings.world_label_budget);
    l.visibility(view.eye, settings.world_occlusion_rays, dt);
    l.place(view.bounds, dt);
    l.apply();
    l.cut = !camera.valid;
}

void read_label_options(LabelOptions& o, const core::json::Value* v, std::vector<std::string>& issues) {
    o = {};
    if (!v) return;
    using core::json::Type;
    if (v->type() != Type::Object) { issues.emplace_back("ui.world.labels takes an object"); return; }
    for (const auto& [key, value] : v->as_object()) {
        const auto seconds = [&](float& field) {
            if (value.is_number() && value.as_double() >= 0 && value.as_double() <= 3600) field = static_cast<float>(value.as_double());
            else issues.push_back("ui.world.labels." + key + " takes 0 to 3600 seconds");
        };
        if (key == "show_after") seconds(o.timing.show_after);
        else if (key == "hide_after") seconds(o.timing.hide_after);
        else if (key == "move_after") seconds(o.timing.move_after);
        else if (key == "fade") seconds(o.timing.fade);
        else if (key == "glide") seconds(o.timing.glide);
        else if (key == "anchors_block" && value.type() == Type::Bool) o.anchors_block = value.as_bool();
        else if (key == "sorting_order" && value.is_number()) o.sorting_order = core::saturate_cast<std::int32_t>(value.as_double());
        else if (key == "markup" && value.type() == Type::String) o.markup = value.as_string();
        else if (key == "style" && value.type() == Type::String) o.style = value.as_string();
        else issues.push_back("Check the name and value of ui.world.labels." + key + " in manual 13");
    }
}
}  // namespace jage::ui
