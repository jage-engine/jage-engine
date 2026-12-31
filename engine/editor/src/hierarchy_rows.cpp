// The rows of the Hierarchy panel from the session's open documents.
#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>

#include "jage/editor/hierarchy.hpp"
#include "jage/editor/viewport.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
using core::json::Value;

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) out.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch);
    return out;
}

bool contains_icase(std::string_view hay, std::string_view needle_lower) noexcept {
    if (needle_lower.empty()) return true;
    if (hay.size() < needle_lower.size()) return false;
    const std::size_t limit = hay.size() - needle_lower.size();
    for (std::size_t i = 0; i <= limit; ++i) {
        std::size_t j = 0;
        while (j < needle_lower.size()) {
            const char c = hay[i + j];
            const char lc = c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
            if (lc != needle_lower[j]) break;
            ++j;
        }
        if (j == needle_lower.size()) return true;
    }
    return false;
}

bool own_enabled(const scene::Entity& e) {
    const auto it = e.components.find("Enabled");
    if (it == e.components.end()) return true;
    const Value* on = it->second.find("value");
    return on == nullptr || on->as_bool();
}

std::unordered_set<std::string> keys(const Value& view, std::string_view name) {
    std::unordered_set<std::string> out;
    if (const Value* v = view.find(name); v != nullptr && v->type() == core::json::Type::Array)
        for (const Value& k : v->as_array()) if (k.type() == core::json::Type::String) out.insert(k.as_string());
    return out;
}

std::unordered_set<std::uint64_t> doc_collapsed_ids(std::string_view document, const Value& view) {
    std::unordered_set<std::uint64_t> out;
    const Value* v = view.find("collapsed");
    if (v == nullptr || v->type() != core::json::Type::Array) return out;
    const std::size_t prefix = document.size();
    for (const Value& k : v->as_array()) {
        if (k.type() != core::json::Type::String) continue;
        const std::string& s = k.as_string();
        if (s.size() <= prefix + 1 || s[prefix] != ':' || std::string_view(s).substr(0, prefix) != document) continue;
        const scene::LocalId id = scene::LocalId::parse(std::string_view(s).substr(prefix + 1));
        if (id.valid()) out.insert(id.value);
    }
    return out;
}

std::uint8_t make_flags(bool children, bool folded, bool enabled, bool ancestor, bool active) noexcept {
    return static_cast<std::uint8_t>((children ? 1u : 0u) | (folded ? 2u : 0u) | (enabled ? 4u : 0u) | (ancestor ? 8u : 0u) | (active ? 16u : 0u));
}

struct FlatWalk {
    const scene::Document& doc;
    std::uint16_t doc_index;
    bool active;
    const std::unordered_set<std::uint64_t>& collapsed;
    std::string_view filter_lower;
    std::vector<HierarchyFlatRow>& out;

    bool visit(scene::LocalId id, scene::LocalId parent, std::uint16_t depth, bool parent_enabled) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) return false;
        const bool has_ch = !e->children.empty();
        const bool enabled = parent_enabled && own_enabled(*e);
        if (filter_lower.empty()) {
            const bool folded = has_ch && collapsed.contains(id.value);
            out.push_back(HierarchyFlatRow{id, parent, doc_index, depth, HierarchyRow::Kind::Entity, make_flags(has_ch, folded, enabled, false, active)});
            if (!folded) {
                const std::uint16_t next = static_cast<std::uint16_t>(depth + 1);
                for (const scene::LocalId c : e->children) (void)visit(c, id, next, enabled);
            }
            return true;
        }
        const bool self_match = contains_icase(e->name, filter_lower);
        const std::size_t pos = out.size();
        out.push_back(HierarchyFlatRow{id, parent, doc_index, depth, HierarchyRow::Kind::Entity, make_flags(has_ch, false, enabled, !self_match, active)});
        bool any_child = false;
        const std::uint16_t next = static_cast<std::uint16_t>(depth + 1);
        for (const scene::LocalId c : e->children) any_child = visit(c, id, next, enabled) || any_child;
        if (!self_match && !any_child) { out.resize(pos); return false; }
        return true;
    }
};

struct FlatBuilder {
    Session& s;
    const Value& view;
    std::string filter_lower;
    std::unordered_set<std::string> collapsed, expanded;
    HierarchyFlatList& out;

    void scene(const OpenDocument& d, std::uint16_t depth, std::string name) {
        const bool active = s.active() == &d;
        const std::uint16_t idx = static_cast<std::uint16_t>(out.heads.size());
        HierarchyHeadInfo info;
        info.kind = HierarchyRow::Kind::Scene;
        info.document = d.name;
        info.name = std::move(name);
        info.active = active;
        info.unsaved = s.has_unsaved_changes(d.name);
        out.heads.push_back(std::move(info));
        const std::string fold_key = "scene:" + d.name;
        const bool has_ch = !d.doc->roots().empty();
        const bool folded = active ? collapsed.contains(fold_key) : !expanded.contains(fold_key);
        const bool open = !folded || !filter_lower.empty();
        out.rows.push_back(HierarchyFlatRow{{}, {}, idx, depth, HierarchyRow::Kind::Scene, make_flags(has_ch, folded, true, false, active)});
        if (!open) return;
        const std::unordered_set<std::uint64_t> dc = doc_collapsed_ids(d.name, view);
        out.rows.reserve(out.rows.size() + (filter_lower.empty() ? d.doc->entity_count() : std::min<std::size_t>(d.doc->entity_count(), 256)));
        FlatWalk walk{*d.doc, idx, active, dc, filter_lower, out.rows};
        const std::uint16_t child_depth = static_cast<std::uint16_t>(depth + 1);
        for (const scene::LocalId root : d.doc->roots()) (void)walk.visit(root, {}, child_depth, true);
    }

    void world(const std::string& name) {
        const std::uint16_t idx = static_cast<std::uint16_t>(out.heads.size());
        HierarchyHeadInfo info;
        info.kind = HierarchyRow::Kind::World;
        info.document = info.name = name;
        info.unsaved = s.has_unsaved_changes(name);
        (void)world_chunks(s, info.loaded, info.units);
        const OpenDocument* own = nullptr;
        for (const auto& d : s.documents()) {
            if (!s.in_edited_world(d->name)) continue;
            if (d->name == name) own = d.get();
            info.active = info.active || s.active() == d.get();
        }
        const bool active = info.active;
        out.heads.push_back(std::move(info));
        const bool folded = collapsed.contains("scene:" + name);
        const bool open = !folded || !filter_lower.empty();
        out.rows.push_back(HierarchyFlatRow{{}, {}, idx, 0, HierarchyRow::Kind::World, make_flags(true, folded, true, false, active)});
        if (!open) return;
        if (own != nullptr) {
            const std::unordered_set<std::uint64_t> dc = doc_collapsed_ids(own->name, view);
            out.rows.reserve(out.rows.size() + (filter_lower.empty() ? own->doc->entity_count() : std::min<std::size_t>(own->doc->entity_count(), 256)));
            FlatWalk walk{*own->doc, idx, s.active() == own, dc, filter_lower, out.rows};
            for (const scene::LocalId root : own->doc->roots()) (void)walk.visit(root, {}, 1, true);
        }
        for (const auto& d : s.documents())
            if (d.get() != own && s.in_edited_world(d->name)) scene(*d, 1, d->name.substr(name.size() + 1));
    }
};

struct Rows {
    Session& s;
    const Value& view;
    std::string filter_lower;
    std::unordered_set<std::string> collapsed, expanded;
    std::unordered_set<std::uint64_t> selected;
    std::vector<HierarchyRow> out;

    bool entity(const OpenDocument& d, const std::unordered_set<std::uint64_t>& dc, bool active, scene::LocalId id, scene::LocalId parent, int depth, bool parent_enabled) {
        const scene::Entity* e = d.doc->find(id);
        if (e == nullptr) return false;
        const bool has_ch = !e->children.empty();
        const bool enabled = parent_enabled && own_enabled(*e);
        const bool filtering = !filter_lower.empty();
        const bool self_match = !filtering || contains_icase(e->name, filter_lower);
        const bool folded = !filtering && has_ch && dc.contains(id.value);
        const std::size_t pos = out.size();
        HierarchyRow r;
        r.document = d.name;
        r.id = id;
        r.parent = parent;
        r.depth = depth;
        r.name = e->name;
        r.children = has_ch;
        r.folded = folded;
        r.active = active;
        r.enabled = enabled;
        r.selected = active && selected.contains(id.value);
        r.primary = active && id == s.primary();
        r.ancestor = filtering && !self_match;
        r.prefab = e->prefab != nullptr;
        if (e->components.contains("CsgCombine")) r.csg = "Combine";
        else if (const auto brush = e->components.find("CsgBrush"); brush != e->components.end()) {
            const Value* op = brush->second.find("operation");
            r.csg = op != nullptr && op->type() == core::json::Type::String ? op->as_string() : "Add";
        }
        out.push_back(std::move(r));
        bool any_child = false;
        if (!folded || filtering)
            for (const scene::LocalId c : e->children) any_child = entity(d, dc, active, c, id, depth + 1, enabled) || any_child;
        if (filtering && !self_match && !any_child) { out.resize(pos); return false; }
        return true;
    }

    void scene(const OpenDocument& d, int depth, std::string name) {
        const bool active = s.active() == &d;
        HierarchyRow r;
        r.kind = HierarchyRow::Kind::Scene;
        r.document = d.name;
        r.depth = depth;
        r.name = std::move(name);
        r.active = active;
        r.unsaved = s.has_unsaved_changes(d.name);
        r.children = !d.doc->roots().empty();
        r.folded = active ? collapsed.contains(r.fold_key()) : !expanded.contains(r.fold_key());
        const bool open = !r.folded || !filter_lower.empty();
        out.push_back(std::move(r));
        if (!open) return;
        const std::unordered_set<std::uint64_t> dc = doc_collapsed_ids(d.name, view);
        for (const scene::LocalId root : d.doc->roots()) (void)entity(d, dc, active, root, {}, depth + 1, true);
    }

    void world(const std::string& name) {
        HierarchyRow r;
        r.kind = HierarchyRow::Kind::World;
        r.document = r.name = name;
        r.unsaved = s.has_unsaved_changes(name);
        r.children = true;
        r.folded = collapsed.contains(r.fold_key());
        (void)world_chunks(s, r.loaded, r.units);
        const OpenDocument* own = nullptr;
        for (const auto& d : s.documents()) {
            if (!s.in_edited_world(d->name)) continue;
            if (d->name == name) own = d.get();
            r.active = r.active || s.active() == d.get();
        }
        const bool open = !r.folded || !filter_lower.empty();
        out.push_back(std::move(r));
        if (!open) return;
        if (own != nullptr) {
            const std::unordered_set<std::uint64_t> dc = doc_collapsed_ids(own->name, view);
            for (const scene::LocalId root : own->doc->roots()) (void)entity(*own, dc, s.active() == own, root, {}, 1, true);
        }
        for (const auto& d : s.documents())
            if (d.get() != own && s.in_edited_world(d->name)) scene(*d, 1, d->name.substr(name.size() + 1));
    }
};
}  // namespace

std::unordered_set<std::uint64_t> hierarchy_collapsed_ids(std::string_view document, const Value& view) {
    return doc_collapsed_ids(document, view);
}

void hierarchy_subtree_rows(const OpenDocument& d, std::uint16_t doc_index, scene::LocalId root, std::uint16_t root_depth, bool root_enabled, bool active,
                            const std::unordered_set<std::uint64_t>& collapsed, std::vector<HierarchyFlatRow>& out) {
    out.clear();
    if (d.doc == nullptr) return;
    const scene::Entity* e = d.doc->find(root);
    if (e == nullptr || e->children.empty()) return;
    FlatWalk walk{*d.doc, doc_index, active, collapsed, {}, out};
    const std::uint16_t child_depth = static_cast<std::uint16_t>(root_depth + 1);
    for (const scene::LocalId c : e->children) (void)walk.visit(c, root, child_depth, root_enabled);
}

void hierarchy_flat_rows(Session& s, const Value& view, std::string_view filter, HierarchyFlatList& out) {
    out.heads.clear();
    out.rows.clear();
    FlatBuilder b{s, view, to_lower_ascii(filter), keys(view, "collapsed"), keys(view, "expanded"), out};
    if (const WorldEditing* w = s.world_editing()) b.world(w->world);
    for (const auto& d : s.documents()) if (!s.in_edited_world(d->name)) b.scene(*d, 0, d->name);
}

std::vector<HierarchyRow> hierarchy_rows(Session& s, const Value& view, std::string_view filter) {
    Rows rows{s, view, to_lower_ascii(filter), keys(view, "collapsed"), keys(view, "expanded"), {}, {}};
    for (const scene::LocalId id : s.selection()) rows.selected.insert(id.value);
    if (const WorldEditing* w = s.world_editing()) rows.world(w->world);
    for (const auto& d : s.documents()) if (!s.in_edited_world(d->name)) rows.scene(*d, 0, d->name);
    return std::move(rows.out);
}

bool world_chunks(Session& s, std::size_t& loaded, std::size_t& units) {
    if (s.world_editing() == nullptr) return false;
    const StreamedWorld* w = scene_view(s).streamed();
    if (w == nullptr) return false;
    loaded = static_cast<std::size_t>(w->residency.counters().activated);
    units = static_cast<std::size_t>(w->index.unit_count());
    return true;
}

std::string chunks_text(std::size_t loaded, std::size_t units) { return std::to_string(loaded) + " of " + std::to_string(units) + " chunks"; }

}  // namespace jage::editor
