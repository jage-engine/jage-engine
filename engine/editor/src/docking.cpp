#include "jage/editor/docking.hpp"

#include <algorithm>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "editor_code.hpp"
#include "inspector_attributes.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/panels.hpp"

namespace jage::editor {
namespace {
constexpr PanelInfo kPanels[] = {
    {"hierarchy", "Hierarchy", "Cmd+1", true}, {"viewport", "Scene", "Cmd+2", true}, {"inspector", "Inspector", "Cmd+3", true},
    {"assets", "Project", "Cmd+4", true}, {"console", "Console", "Cmd+5", true}, {"validation", "Validation", "Cmd+6", true},
    {"profiler", "Profiler", "Cmd+7", true}, {"script", "Script Editor", "Cmd+8", true}, {"palette", "Command Palette", "Cmd+K", true, true},
    {"session", "Session", "", true}, {"library", "Shared Library", "", true}, {"settings", "Project Settings", "", true}, {"preferences", "Preferences", "", true},
    {"game", "Game", "Cmd+9", true}, {"shadergraph", "Shader Graph", "", true}, {"vfxgraph", "VFX Graph", "", true}, {"build", "Build", "", true}, {"packages", "Packages", "", true}, {"audio", "Audio", "", true}, {"particles", "Particle System", "", true},
    {"animgraph", "Animation Graph", "", true}, {"sequencer", "Sequencer", "", true}, {"animtimeline", "Animation Timeline", "", true}, {"avatar", "Avatar", "", true}, {"annotations", "Annotations", "", true}, {"world_audit", "World Audit", "", true}, {"terrain", "Terrain", "", true}, {"paint", "Paint Objects", "", true}, {"localisation", "Localisation", "", true},
    {"road_profile", "Height Profile", "", true},
    {"roads", "Roads", "", true},
    {"slicer", "Sprite Slicer", "", true},
    {"tile_palette", "Tile Palette", "", true},
};
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::unique_ptr<DockNode> leaf(DockLayout& l, std::initializer_list<const char*> tabs) { auto n = std::make_unique<DockNode>(); n->id = l.next_id(); for (const char* t : tabs) n->tabs.emplace_back(t); return n; }
std::unique_ptr<DockNode> split(DockLayout& l, DockSplit s, float ratio, std::unique_ptr<DockNode> a, std::unique_ptr<DockNode> b) { auto n = std::make_unique<DockNode>(); n->id = l.next_id(); n->split = s; n->ratio = ratio; n->first = std::move(a); n->second = std::move(b); return n; }

bool dockable(std::string_view panel, const Session* session) { const PanelInfo* p = panel_info(panel, session); return p != nullptr && !p->overlay; }

DockNode* find_in(DockNode* node, std::string_view panel, DockNode* parent, DockNode** parent_out) {
    if (node == nullptr) return nullptr;
    if (node->leaf()) { if (std::find(node->tabs.begin(), node->tabs.end(), panel) != node->tabs.end()) { if (parent_out != nullptr) *parent_out = parent; return node; } return nullptr; }
    if (DockNode* f = find_in(node->first.get(), panel, node, parent_out)) return f;
    return find_in(node->second.get(), panel, node, parent_out);
}
void collect(const DockNode* node, std::vector<std::string>& out) { if (node == nullptr) return; if (node->leaf()) { out.insert(out.end(), node->tabs.begin(), node->tabs.end()); return; } collect(node->first.get(), out); collect(node->second.get(), out); }
Value node_json(const DockNode& n) {
    Object o;
    o.emplace_back("id", Value(static_cast<std::int64_t>(n.id)));
    if (n.leaf()) { Array tabs; for (const std::string& t : n.tabs) tabs.emplace_back(t); o.emplace_back("tabs", Value(std::move(tabs))); o.emplace_back("active", Value(static_cast<std::int64_t>(n.active))); }
    else { o.emplace_back("split", Value(n.split == DockSplit::Horizontal ? "horizontal" : "vertical")); o.emplace_back("ratio", Value(static_cast<double>(n.ratio))); o.emplace_back("first", node_json(*n.first)); o.emplace_back("second", node_json(*n.second)); }
    return Value(std::move(o));
}
std::unique_ptr<DockNode> node_from(const Value& v, std::uint32_t& max_id, const Session* session) {
    auto n = std::make_unique<DockNode>();
    if (const Value* id = v.find("id")) n->id = static_cast<std::uint32_t>(id->as_int());
    max_id = std::max(max_id, n->id);
    if (const Value* tabs = v.find("tabs")) { for (const Value& t : tabs->as_array()) if (dockable(t.as_string(), session)) n->tabs.push_back(t.as_string()); if (const Value* a = v.find("active")) n->active = static_cast<std::size_t>(a->as_int()); if (n->active >= n->tabs.size()) n->active = 0; return n; }
    const Value* s = v.find("split");
    n->split = s != nullptr && s->as_string() == "vertical" ? DockSplit::Vertical : DockSplit::Horizontal;
    if (const Value* r = v.find("ratio")) n->ratio = std::clamp(static_cast<float>(r->as_double()), 0.05f, 0.95f);
    const Value* f = v.find("first");
    const Value* sec = v.find("second");
    if (f == nullptr || sec == nullptr) { n->split = DockSplit::None; return n; }
    n->first = node_from(*f, max_id, session);
    n->second = node_from(*sec, max_id, session);
    return n;
}
}  // namespace

constinit core::Registry<PanelEntry> panel_registry{"editor panels", "editor", [](const PanelEntry& p) noexcept { return p.id; }};
namespace {
bool built_in_panel(std::string_view id) noexcept { return std::any_of(std::begin(kPanels), std::end(kPanels), [&](const PanelInfo& p) { return p.id == id; }); }
}  // namespace
constinit core::Registry<ImageSource> image_source_registry{"editor image sources", "editor", [](const ImageSource& i) noexcept { return i.scheme; }};
constinit core::Registry<InspectorAction> inspector_action_registry{"editor inspector actions", "editor",
                                                                    [](const InspectorAction& a) noexcept { return a.id; },
                                                                    [](const InspectorAction& a) noexcept { return a.component; }};
constinit core::Registry<ViewNote> view_note_registry{"editor view notes", "editor", [](const ViewNote& n) noexcept { return n.id; }};
constinit core::Registry<InspectorContent> inspector_content_registry{"editor inspector contents", "editor", [](const InspectorContent& c) noexcept { return c.id; }};
std::unique_ptr<Panel> make_registered_panel(std::string_view id) {
    const PanelEntry* p = built_in_panel(id) ? nullptr : panel_registry.find(id);
    return p != nullptr && p->make != nullptr ? p->make() : nullptr;
}

std::span<const PanelInfo> panel_infos() noexcept {
    // the built-in panels, then those a library registers, for the process's life
    static const std::vector<PanelInfo> all = [] {
        std::vector<PanelInfo> out(std::begin(kPanels), std::end(kPanels));
        for (const PanelEntry& p : panel_registry.all()) {
            if (built_in_panel(p.id)) { core::emit(core::Severity::Error, "editor", "panel " + std::string(p.id) + " of a library is refused: a built-in panel has that id"); continue; }
            out.push_back(PanelInfo{p.id, p.title, {}, true, false});
        }
        return out;
    }();
    return all;
}
const PanelInfo* panel_info(std::string_view id, const Session* session) noexcept {
    if (session) if (const auto* code = static_cast<const EditorCode*>(session->find_command_state("editor-code"))) {
        const auto it = code->windows.find(id);
        if (it != code->windows.end()) return &it->second.info;
    }
    for (const PanelInfo& p : panel_infos()) if (p.id == id) return &p;
    if (!id.starts_with("window:")) return nullptr;
    for (const PanelInfo* p : window_panel_infos()) if (p->id == id) return p;
    return nullptr;
}
std::vector<const PanelInfo*> window_panel_infos() {
    // the attribute windows the registry holds; their texts live as long as the process, as kPanels' do
    static std::deque<std::string> texts;
    static std::deque<PanelInfo> infos;
    std::vector<const PanelInfo*> out;
    for (const auto& [id, title] : inspector_windows()) {
        const auto it = std::find_if(infos.begin(), infos.end(), [&](const PanelInfo& p) { return p.id == id && p.title == title; });
        if (it != infos.end()) { out.push_back(&*it); continue; }
        texts.push_back(id);
        const std::string_view sid = texts.back();
        texts.push_back(title);
        infos.push_back(PanelInfo{sid, texts.back(), {}, true, false});
        out.push_back(&infos.back());
    }
    return out;
}

DockLayout::DockLayout() { reset_default(); }
DockLayout::DockLayout(const Session& session) : session_(&session) { reset_default(); }

void DockLayout::reset_default() {
    floating_.clear();
    maximised_.clear();
    ids_ = 0;
    // the default: hierarchy beside scene and game, the project and console dock under both, the inspector full height right
    auto top = split(*this, DockSplit::Horizontal, 0.24f, leaf(*this, {"hierarchy"}), leaf(*this, {"viewport", "game"}));
    auto left = split(*this, DockSplit::Vertical, 0.68f, std::move(top), leaf(*this, {"assets", "console", "validation", "profiler"}));
    root_ = split(*this, DockSplit::Horizontal, 0.78f, std::move(left), leaf(*this, {"inspector"}));
}

DockNode* DockLayout::find_panel(std::string_view panel, DockNode** parent_out) JAGE_LIFETIMEBOUND {
    if (parent_out != nullptr) *parent_out = nullptr;
    if (DockNode* n = find_in(root_.get(), panel, nullptr, parent_out)) return n;
    for (FloatingGroup& f : floating_) if (DockNode* n = find_in(f.root.get(), panel, nullptr, parent_out)) return n;
    return nullptr;
}
bool DockLayout::contains(std::string_view panel) const { return const_cast<DockLayout*>(this)->find_panel(panel) != nullptr; }
std::vector<std::string> DockLayout::panels() const { std::vector<std::string> out; collect(root_.get(), out); for (const FloatingGroup& f : floating_) collect(f.root.get(), out); return out; }

bool DockLayout::activate(std::string_view panel) {
    DockNode* n = find_panel(panel);
    if (n == nullptr) return false;
    n->active = static_cast<std::size_t>(std::find(n->tabs.begin(), n->tabs.end(), panel) - n->tabs.begin());
    return true;
}

void DockLayout::normalise(std::unique_ptr<DockNode>& node) {
    if (node == nullptr || node->leaf()) return;
    normalise(node->first);
    normalise(node->second);
    auto empty = [](const std::unique_ptr<DockNode>& n) { return n == nullptr || (n->leaf() && n->tabs.empty()); };
    if (empty(node->first) && empty(node->second)) { node->split = DockSplit::None; node->tabs.clear(); node->first.reset(); node->second.reset(); return; }
    if (empty(node->first)) { std::unique_ptr<DockNode> keep = std::move(node->second); node = std::move(keep); return; }
    if (empty(node->second)) { std::unique_ptr<DockNode> keep = std::move(node->first); node = std::move(keep); return; }
}

bool DockLayout::close(std::string_view panel) {
    DockNode* n = find_panel(panel);
    if (n == nullptr) return false;
    if (maximised_ == panel) maximised_.clear();
    n->tabs.erase(std::find(n->tabs.begin(), n->tabs.end(), panel));
    if (n->active >= n->tabs.size()) n->active = 0;
    normalise(root_);
    if (root_ == nullptr || (root_->leaf() && root_->tabs.empty())) { root_ = std::make_unique<DockNode>(); root_->id = next_id(); }
    for (FloatingGroup& f : floating_) normalise(f.root);
    floating_.erase(std::remove_if(floating_.begin(), floating_.end(), [](const FloatingGroup& f) { return f.root == nullptr || (f.root->leaf() && f.root->tabs.empty()); }), floating_.end());
    return true;
}

bool DockLayout::dock(std::string_view panel, std::string_view target_panel, DockEdge edge) {
    if (!dockable(panel, session_) || panel == target_panel) return false;
    maximised_.clear();  // a panel maximised over the group would hide the one it takes in
    (void)close(panel);
    DockNode* target = find_panel(target_panel);
    if (target == nullptr) return dock_root(panel, edge);
    if (edge == DockEdge::Center) { target->tabs.emplace_back(panel); target->active = target->tabs.size() - 1; return true; }
    // split the target group: the old leaf becomes one child, the new panel the other
    auto old = std::make_unique<DockNode>();
    old->id = next_id();
    old->tabs = target->tabs;
    old->active = target->active;
    auto fresh = std::make_unique<DockNode>();
    fresh->id = next_id();
    fresh->tabs.emplace_back(panel);
    target->tabs.clear();
    target->split = (edge == DockEdge::Left || edge == DockEdge::Right) ? DockSplit::Horizontal : DockSplit::Vertical;
    target->ratio = (edge == DockEdge::Left || edge == DockEdge::Top) ? 0.3f : 0.7f;
    const bool new_first = edge == DockEdge::Left || edge == DockEdge::Top;
    target->first = new_first ? std::move(fresh) : std::move(old);
    target->second = new_first ? std::move(old) : std::move(fresh);
    return true;
}

bool DockLayout::dock_tab(std::string_view panel, std::string_view target_panel, std::size_t index) {
    const std::string moved(panel), beside(target_panel);  // the views may point into the tabs that move
    if (!dockable(moved, session_) || moved == beside) return false;
    DockNode* target = find_panel(beside);
    if (target == nullptr) return false;
    if (const auto at = std::find(target->tabs.begin(), target->tabs.end(), moved); at != target->tabs.end()) {
        if (static_cast<std::size_t>(at - target->tabs.begin()) < index) --index;
        target->tabs.erase(at);
    } else {
        (void)close(moved);
        target = find_panel(beside);  // normalising may have moved the group
        if (target == nullptr) return false;
    }
    index = std::min(index, target->tabs.size());
    target->tabs.insert(target->tabs.begin() + static_cast<std::ptrdiff_t>(index), moved);
    target->active = index;
    return true;
}

bool DockLayout::dock_root(std::string_view panel, DockEdge edge) {
    if (!dockable(panel, session_)) return false;
    (void)close(panel);
    auto fresh = std::make_unique<DockNode>();
    fresh->id = next_id();
    fresh->tabs.emplace_back(panel);
    if (root_->leaf() && root_->tabs.empty()) { root_ = std::move(fresh); return true; }
    if (edge == DockEdge::Center) { DockNode* n = root_.get(); while (!n->leaf()) n = n->first.get(); n->tabs.emplace_back(panel); n->active = n->tabs.size() - 1; return true; }
    auto node = std::make_unique<DockNode>();
    node->id = next_id();
    node->split = (edge == DockEdge::Left || edge == DockEdge::Right) ? DockSplit::Horizontal : DockSplit::Vertical;
    node->ratio = (edge == DockEdge::Left || edge == DockEdge::Top) ? 0.25f : 0.75f;
    const bool new_first = edge == DockEdge::Left || edge == DockEdge::Top;
    node->first = new_first ? std::move(fresh) : std::move(root_);
    node->second = new_first ? std::move(root_) : std::move(fresh);
    root_ = std::move(node);
    return true;
}

bool DockLayout::undock(std::string_view panel, float x, float y, float width, float height, std::string_view display) {
    if (!dockable(panel, session_)) return false;
    (void)close(panel);
    FloatingGroup f;
    f.x = x; f.y = y; f.width = std::max(240.0f, width); f.height = std::max(180.0f, height);
    f.display = std::string(display);
    f.window = next_id();
    f.root = std::make_unique<DockNode>();
    f.root->id = next_id();
    f.root->tabs.emplace_back(panel);
    floating_.push_back(std::move(f));
    return true;
}

bool DockLayout::reopen(std::string_view panel) {
    if (!dockable(panel, session_)) return false;
    if (!maximised_.empty() && maximised_ != panel) maximised_.clear();
    if (contains(panel)) return activate(panel);
    auto tab_with = [&](std::initializer_list<const char*> siblings) -> bool {
        for (const char* s : siblings)
            if (contains(s)) return dock(panel, s, DockEdge::Center);
        return false;
    };
    if (panel == "hierarchy") return dock_root(panel, DockEdge::Left);
    if (panel == "inspector") return dock_root(panel, DockEdge::Right);
    if (panel == "roads") return tab_with({"hierarchy"}) || dock_root(panel, DockEdge::Left);
    if (panel == "annotations") return tab_with({"inspector"}) || dock_root(panel, DockEdge::Right);
    if (panel == "viewport" || panel == "game" || panel == "vfxgraph" || panel == "animgraph" || panel == "slicer") {
        if (tab_with({"viewport", "game"})) return true;
        return dock_root(panel, DockEdge::Center);
    }
    // the ones that lie wide: a list of files, lines of text, a time line
    if (panel == "road_profile" || panel == "assets" || panel == "console" || panel == "validation" || panel == "profiler" || panel == "animrewind") {
        if (tab_with({"assets", "console", "validation", "profiler"})) return true;
        return dock_root(panel, DockEdge::Bottom);
    }
    return dock_root(panel, DockEdge::Right);
}

bool DockLayout::maximise(std::string_view panel) {
    if (!dockable(panel, session_) || !contains(panel)) return false;
    if (maximised_ == panel) { maximised_.clear(); return true; }
    (void)activate(panel);
    maximised_ = std::string(panel);
    return true;
}

bool DockLayout::unmaximise() noexcept {
    if (maximised_.empty()) return false;
    maximised_.clear();
    return true;
}

bool parse_dock_edge(std::string_view name, DockEdge& out) noexcept {
    if (name.empty() || name == "tab") out = DockEdge::Center;
    else if (name == "left") out = DockEdge::Left;
    else if (name == "right") out = DockEdge::Right;
    else if (name == "top") out = DockEdge::Top;
    else if (name == "bottom") out = DockEdge::Bottom;
    else return false;
    return true;
}

DockDropTarget compute_dock_drop_zone(float gx, float gy, float gw, float gh, float px, float py,
                                      std::string_view target_panel, bool single_tab_self) {
    DockDropTarget out;
    if (gw <= 1.0f || gh <= 1.0f || target_panel.empty()) return out;
    const float rx = (px - gx) / gw;
    const float ry = (py - gy) / gh;
    if (rx < 0.0f || rx > 1.0f || ry < 0.0f || ry > 1.0f) return out;
    if (single_tab_self) return out;
    out.target_panel = std::string(target_panel);
    constexpr float kEdge = 0.25f;
    constexpr float kPreviewShare = 0.36f;
    const float dl = rx, dr = 1.0f - rx, dt = ry, db = 1.0f - ry;
    const float nearest = std::min({dl, dr, dt, db});
    if (nearest >= kEdge) {
        out.kind = DockDropKind::Tab;
        out.x = gx; out.y = gy; out.width = gw; out.height = gh;
        return out;
    }
    if (nearest == dl) {
        out.kind = DockDropKind::Left;
        out.x = gx; out.y = gy; out.width = gw * kPreviewShare; out.height = gh;
    } else if (nearest == dr) {
        out.kind = DockDropKind::Right;
        out.width = gw * kPreviewShare; out.x = gx + gw - out.width; out.y = gy; out.height = gh;
    } else if (nearest == dt) {
        out.kind = DockDropKind::Top;
        out.x = gx; out.y = gy; out.width = gw; out.height = gh * kPreviewShare;
    } else {
        out.kind = DockDropKind::Bottom;
        out.height = gh * kPreviewShare; out.x = gx; out.y = gy + gh - out.height; out.width = gw;
    }
    return out;
}

void place_floating_on_displays(FloatingGroup& group, std::span<const platform::DisplayInfo> displays) {
    group.width = std::max(240.0f, group.width);
    group.height = std::max(180.0f, group.height);
    if (displays.empty()) return;
    const platform::DisplayInfo* target = nullptr;
    if (!group.display.empty()) {
        for (const platform::DisplayInfo& d : displays)
            if (d.name == group.display && d.width > 0 && d.height > 0) { target = &d; break; }
    }
    if (target == nullptr && group.display.empty()) {
        const float cx = group.x + group.width * 0.5f, cy = group.y + 16.0f;
        for (const platform::DisplayInfo& d : displays) {
            if (d.width == 0 || d.height == 0) continue;
            const float dx = static_cast<float>(d.x), dy = static_cast<float>(d.y);
            if (cx >= dx && cx < dx + static_cast<float>(d.width) && cy >= dy && cy < dy + static_cast<float>(d.height)) { target = &d; break; }
        }
    }
    if (target == nullptr) {
        for (const platform::DisplayInfo& d : displays)
            if (d.primary && d.width > 0 && d.height > 0) { target = &d; break; }
        if (target == nullptr) target = &displays.front();
    }
    if (target == nullptr || target->width == 0 || target->height == 0) return;
    const float dx = static_cast<float>(target->x), dy = static_cast<float>(target->y);
    const float dw = static_cast<float>(target->width), dh = static_cast<float>(target->height);
    group.width = std::min(group.width, std::max(240.0f, dw));
    group.height = std::min(group.height, std::max(180.0f, dh));
    group.x = std::clamp(group.x, dx, dx + std::max(0.0f, dw - group.width));
    group.y = std::clamp(group.y, dy, dy + std::max(0.0f, dh - group.height));
    group.display = target->name;
}

bool DockLayout::redock_floating(std::size_t index, std::string_view target_panel, DockEdge edge) {
    if (index >= floating_.size()) return false;
    std::vector<std::string> tabs;
    collect(floating_[index].root.get(), tabs);
    floating_.erase(floating_.begin() + static_cast<std::ptrdiff_t>(index));
    bool ok = true;
    for (std::size_t i = 0; i < tabs.size(); ++i) ok = (i == 0 ? dock(tabs[i], target_panel, edge) : dock(tabs[i], tabs[0], DockEdge::Center)) && ok;
    return ok;
}

bool DockLayout::set_ratio(std::uint32_t split_id, float ratio) {
    std::function<bool(DockNode*)> walk = [&](DockNode* n) { if (n == nullptr || n->leaf()) return false; if (n->id == split_id) { n->ratio = std::clamp(ratio, 0.05f, 0.95f); return true; } return walk(n->first.get()) || walk(n->second.get()); };
    if (walk(root_.get())) return true;
    for (FloatingGroup& f : floating_) if (walk(f.root.get())) return true;
    return false;
}

Value DockLayout::to_json() const {
    Object o;
    o.emplace_back("version", Value(1));
    o.emplace_back("root", node_json(*root_));
    Array fl;
    for (const FloatingGroup& f : floating_) {
        Object g;
        g.emplace_back("x", Value(static_cast<double>(f.x)));
        g.emplace_back("y", Value(static_cast<double>(f.y)));
        g.emplace_back("width", Value(static_cast<double>(f.width)));
        g.emplace_back("height", Value(static_cast<double>(f.height)));
        if (!f.display.empty()) g.emplace_back("display", Value(f.display));
        g.emplace_back("root", node_json(*f.root));
        fl.emplace_back(Value(std::move(g)));
    }
    o.emplace_back("floating", Value(std::move(fl)));
    if (!maximised_.empty()) o.emplace_back("maximised", Value(maximised_));
    return Value(std::move(o));
}

bool DockLayout::from_json(const Value& v) {
    const Value* r = v.find("root");
    if (r == nullptr) return false;
    std::uint32_t max_id = 0;
    std::unique_ptr<DockNode> root = node_from(*r, max_id, session_);
    std::vector<FloatingGroup> fl;
    if (const Value* f = v.find("floating")) for (const Value& g : f->as_array()) {
        FloatingGroup fg;
        auto num = [&](const char* k, float& out) { if (const Value* x = g.find(k)) out = static_cast<float>(x->as_double()); };
        num("x", fg.x); num("y", fg.y); num("width", fg.width); num("height", fg.height);
        if (const Value* disp = g.find("display"); disp != nullptr && disp->type() == core::json::Type::String) fg.display = disp->as_string();
        if (const Value* gr = g.find("root")) fg.root = node_from(*gr, max_id, session_);
        if (fg.root != nullptr) fl.push_back(std::move(fg));
    }
    root_ = std::move(root);
    floating_ = std::move(fl);
    maximised_.clear();
    ids_ = max_id;
    for (FloatingGroup& f : floating_) f.window = next_id();
    normalise(root_);
    if (root_ == nullptr || (root_->leaf() && root_->tabs.empty())) reset_default();
    if (const Value* mx = v.find("maximised"); mx != nullptr && mx->type() == core::json::Type::String && contains(mx->as_string()))
        maximised_ = mx->as_string();
    return true;
}

std::string DockLayout::text() const {
    std::string out;
    std::function<void(const DockNode&, int)> walk = [&](const DockNode& n, int depth) {
        out += std::string(static_cast<std::size_t>(depth) * 2, ' ');
        if (n.leaf()) { out += "group:"; for (std::size_t i = 0; i < n.tabs.size(); ++i) out += (i ? "," : " ") + n.tabs[i] + (i == n.active ? "*" : ""); out += "\n"; return; }
        char buf[64];
        std::snprintf(buf, sizeof buf, "%s %.2f\n", n.split == DockSplit::Horizontal ? "hsplit" : "vsplit", static_cast<double>(n.ratio));
        out += buf;
        walk(*n.first, depth + 1);
        walk(*n.second, depth + 1);
    };
    walk(*root_, 0);
    for (const FloatingGroup& f : floating_) { out += "floating\n"; walk(*f.root, 1); }
    return out;
}

}  // namespace jage::editor
