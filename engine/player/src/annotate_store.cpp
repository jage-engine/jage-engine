#include "jage/player/annotate.hpp"
#include "../../build/src/project_revision.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/natural.hpp"

namespace jage::player::annotate {
namespace {

std::atomic<DiagnosticsRing*> g_active_ring{nullptr};
std::atomic<PackageCompanion> g_companion{nullptr};

constexpr std::string_view kFixedPackageFiles[] = {
    "annotation.json",
    "raw.png",
    "annotated.png",
    "clip.mp4",
    "after.png",
    kAnimationFile,
};

constexpr std::string_view kCategories[] = {
    "look", "ui", "physics", "audio", "performance", "gameplay",
};

core::json::Value vec2_json(const std::array<float, 2>& v) {
    core::json::Array a;
    a.emplace_back(clean_number(v[0]));
    a.emplace_back(clean_number(v[1]));
    return core::json::Value(std::move(a));
}

core::json::Value vec3_json(const std::array<float, 3>& v) {
    core::json::Array a;
    a.emplace_back(clean_number(v[0]));
    a.emplace_back(clean_number(v[1]));
    a.emplace_back(clean_number(v[2]));
    return core::json::Value(std::move(a));
}

core::json::Value vec4_json(const std::array<float, 4>& v) {
    core::json::Array a;
    for (float c : v) a.emplace_back(clean_number(c));
    return core::json::Value(std::move(a));
}

bool read_vec2(const core::json::Value* v, std::array<float, 2>& out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 2) return false;
    for (std::size_t i = 0; i < 2; ++i) {
        if (!v->as_array()[i].is_number()) return false;
        out[i] = static_cast<float>(clean_number(v->as_array()[i].as_double()));
    }
    return true;
}

bool read_vec3(const core::json::Value* v, std::array<float, 3>& out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 3) return false;
    for (std::size_t i = 0; i < 3; ++i) {
        if (!v->as_array()[i].is_number()) return false;
        out[i] = static_cast<float>(clean_number(v->as_array()[i].as_double()));
    }
    return true;
}

bool read_vec4(const core::json::Value* v, std::array<float, 4>& out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 4) return false;
    for (std::size_t i = 0; i < 4; ++i) {
        if (!v->as_array()[i].is_number()) return false;
        out[i] = static_cast<float>(clean_number(v->as_array()[i].as_double()));
    }
    return true;
}

core::json::Value chunk_to_json(const ChunkInfo& c, bool include_state) {
    core::json::Object o;
    o.emplace_back("unit", core::json::Value(static_cast<std::int64_t>(c.unit)));
    o.emplace_back("chunk", core::json::Value(static_cast<std::int64_t>(c.chunk)));
    o.emplace_back("layer", core::json::Value(static_cast<std::int64_t>(c.layer)));
    o.emplace_back("name", core::json::Value(c.name));
    o.emplace_back("cx", c.cx.has_value() ? core::json::Value(static_cast<std::int64_t>(*c.cx)) : core::json::Value(nullptr));
    o.emplace_back("cz", c.cz.has_value() ? core::json::Value(static_cast<std::int64_t>(*c.cz)) : core::json::Value(nullptr));
    if (include_state) o.emplace_back("state", core::json::Value(c.state));
    return core::json::Value(std::move(o));
}

bool chunk_from_json(const core::json::Value& v, ChunkInfo& out) {
    if (v.type() != core::json::Type::Object) return false;
    out = {};
    if (const auto* u = v.find("unit"); u != nullptr && u->is_number()) out.unit = static_cast<std::uint32_t>(std::max<std::int64_t>(0, u->as_int()));
    if (const auto* c = v.find("chunk"); c != nullptr && c->is_number()) out.chunk = static_cast<std::uint32_t>(std::max<std::int64_t>(0, c->as_int()));
    if (const auto* l = v.find("layer"); l != nullptr && l->is_number()) out.layer = static_cast<std::uint32_t>(std::max<std::int64_t>(0, l->as_int()));
    if (const auto* n = v.find("name"); n != nullptr && n->type() == core::json::Type::String) out.name = n->as_string();
    if (const auto* cx = v.find("cx"); cx != nullptr && cx->is_number()) out.cx = static_cast<std::int32_t>(cx->as_int());
    if (const auto* cz = v.find("cz"); cz != nullptr && cz->is_number()) out.cz = static_cast<std::int32_t>(cz->as_int());
    if (const auto* s = v.find("state"); s != nullptr && s->type() == core::json::Type::String) out.state = s->as_string();
    return true;
}

core::json::Value pick3d_to_json(const std::optional<Pick3D>& p) {
    if (!p.has_value() || !p->hit) return core::json::Value(nullptr);
    core::json::Object o;
    o.emplace_back("hit", core::json::Value(true));
    o.emplace_back("source", core::json::Value(p->source));
    o.emplace_back("entity_stable_id", core::json::Value(p->entity_stable_id));
    o.emplace_back("entity_name", core::json::Value(p->entity_name));
    o.emplace_back("scene", core::json::Value(p->scene));
    o.emplace_back("asset_path", core::json::Value(p->asset_path));
    o.emplace_back("subasset", core::json::Value(p->subasset));
    o.emplace_back("material_path", core::json::Value(p->material_path));
    o.emplace_back("shader", core::json::Value(p->shader));
    o.emplace_back("shader_graph", core::json::Value(p->shader_graph));
    o.emplace_back("chunk", p->chunk.has_value() ? chunk_to_json(*p->chunk, false) : core::json::Value(nullptr));
    o.emplace_back("world_pos", vec3_json(p->world_pos));
    o.emplace_back("world_normal", vec3_json(p->world_normal));
    o.emplace_back("distance", core::json::Value(clean_number(p->distance)));
    return core::json::Value(std::move(o));
}

bool pick3d_from_json(const core::json::Value* v, std::optional<Pick3D>& out) {
    out.reset();
    if (v == nullptr || v->type() == core::json::Type::Null) return true;
    if (v->type() != core::json::Type::Object) return false;
    Pick3D p;
    if (const auto* h = v->find("hit"); h != nullptr && h->type() == core::json::Type::Bool) p.hit = h->as_bool();
    if (!p.hit) return true;
    auto str = [&](const char* k, std::string& dst) {
        if (const auto* f = v->find(k); f != nullptr && f->type() == core::json::Type::String) dst = f->as_string();
    };
    str("source", p.source);
    str("entity_stable_id", p.entity_stable_id);
    str("entity_name", p.entity_name);
    str("scene", p.scene);
    str("asset_path", p.asset_path);
    str("subasset", p.subasset);
    str("material_path", p.material_path);
    str("shader", p.shader);
    str("shader_graph", p.shader_graph);
    if (const auto* ch = v->find("chunk"); ch != nullptr && ch->type() == core::json::Type::Object) {
        ChunkInfo ci;
        if (chunk_from_json(*ch, ci)) p.chunk = std::move(ci);
    }
    (void)read_vec3(v->find("world_pos"), p.world_pos);
    (void)read_vec3(v->find("world_normal"), p.world_normal);
    if (const auto* d = v->find("distance"); d != nullptr && d->is_number()) p.distance = static_cast<float>(clean_number(d->as_double()));
    out = std::move(p);
    return true;
}

core::json::Value pickui_to_json(const std::optional<PickUI>& p) {
    if (!p.has_value() || !p->hit) return core::json::Value(nullptr);
    core::json::Object o;
    o.emplace_back("hit", core::json::Value(true));
    o.emplace_back("document", core::json::Value(p->document));
    o.emplace_back("sorting_order", core::json::Value(clean_number(p->sorting_order)));
    o.emplace_back("element_id", core::json::Value(static_cast<std::int64_t>(p->element_id)));
    o.emplace_back("element_name", core::json::Value(p->element_name));
    o.emplace_back("element_type", core::json::Value(p->element_type));
    o.emplace_back("selector", core::json::Value(p->selector));
    std::vector<std::string> classes = p->classes;
    std::sort(classes.begin(), classes.end());
    classes.erase(std::unique(classes.begin(), classes.end()), classes.end());
    core::json::Array cls;
    for (const std::string& c : classes) cls.emplace_back(c);
    o.emplace_back("classes", core::json::Value(std::move(cls)));
    std::vector<std::pair<std::string, std::string>> tokens = p->tokens;
    std::sort(tokens.begin(), tokens.end());
    tokens.erase(std::unique(tokens.begin(), tokens.end()), tokens.end());
    core::json::Array toks;
    for (const auto& [name, val] : tokens) {
        core::json::Object t;
        t.emplace_back("name", core::json::Value(name));
        t.emplace_back("value", core::json::Value(val));
        toks.emplace_back(std::move(t));
    }
    o.emplace_back("tokens", core::json::Value(std::move(toks)));
    o.emplace_back("loc_term", core::json::Value(p->loc_term));
    o.emplace_back("text", core::json::Value(p->text));
    o.emplace_back("bounds_px", vec4_json(p->bounds_px));
    return core::json::Value(std::move(o));
}

bool pickui_from_json(const core::json::Value* v, std::optional<PickUI>& out) {
    out.reset();
    if (v == nullptr || v->type() == core::json::Type::Null) return true;
    if (v->type() != core::json::Type::Object) return false;
    PickUI p;
    if (const auto* h = v->find("hit"); h != nullptr && h->type() == core::json::Type::Bool) p.hit = h->as_bool();
    if (!p.hit) return true;
    auto str = [&](const char* k, std::string& dst) {
        if (const auto* f = v->find(k); f != nullptr && f->type() == core::json::Type::String) dst = f->as_string();
    };
    str("document", p.document);
    if (const auto* so = v->find("sorting_order"); so != nullptr && so->is_number()) p.sorting_order = static_cast<float>(clean_number(so->as_double()));
    if (const auto* eid = v->find("element_id"); eid != nullptr && eid->is_number()) p.element_id = static_cast<std::uint64_t>(std::max<std::int64_t>(0, eid->as_int()));
    str("element_name", p.element_name);
    str("element_type", p.element_type);
    str("selector", p.selector);
    if (const auto* cls = v->find("classes"); cls != nullptr && cls->type() == core::json::Type::Array) {
        for (const auto& c : cls->as_array()) if (c.type() == core::json::Type::String) p.classes.push_back(c.as_string());
    }
    if (const auto* toks = v->find("tokens"); toks != nullptr && toks->type() == core::json::Type::Array) {
        for (const auto& t : toks->as_array()) {
            if (t.type() != core::json::Type::Object) continue;
            const auto* n = t.find("name");
            const auto* val = t.find("value");
            if (n != nullptr && n->type() == core::json::Type::String && val != nullptr && val->type() == core::json::Type::String)
                p.tokens.emplace_back(n->as_string(), val->as_string());
        }
    }
    str("loc_term", p.loc_term);
    str("text", p.text);
    (void)read_vec4(v->find("bounds_px"), p.bounds_px);
    out = std::move(p);
    return true;
}

bool read_project_json_names(std::string_view project_folder, std::string& project_name, std::string& product_name) {
    std::string text;
    if (!platform::read_text(platform::join(project_folder, "project.json"), text)) return false;
    core::json::Value v;
    core::json::ParseError err;
    if (!core::json::parse(text, v, err) || v.type() != core::json::Type::Object) return false;
    if (const auto* n = v.find("name"); n != nullptr && n->type() == core::json::Type::String) project_name = n->as_string();
    if (const auto* settings = v.find("settings"); settings != nullptr && settings->type() == core::json::Type::Object) {
        if (const auto* player = settings->find("player"); player != nullptr && player->type() == core::json::Type::Object) {
            if (const auto* prod = player->find("product_name"); prod != nullptr && prod->type() == core::json::Type::String)
                product_name = prod->as_string();
        }
    }
    return true;
}

void scan_inbox_root(std::string_view root, std::string_view origin, std::string_view category_filter, std::vector<InboxEntry>& out) {
    const std::string inbox_dir = platform::join(root, "inbox");
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(inbox_dir, entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || !valid_id(e.name)) continue;
        const std::string pkg_dir = platform::join(inbox_dir, e.name);
        if (platform::is_link(pkg_dir)) continue;
        Annotation a;
        std::string err;
        if (!read_annotation(pkg_dir, a, err)) continue;
        if (!category_filter.empty() && a.category != category_filter) continue;
        out.push_back(InboxEntry{std::string(origin), std::string(root), pkg_dir, std::move(a)});
    }
}

bool valid_text_field(std::string_view s) {
    return s.size() <= kMaxTextBytes && core::valid_utf8(s);
}

bool copy_file_atomic(std::string_view src, std::string_view dst, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(src, bytes)) { error = "cannot read " + std::string(src); return false; }
    const std::string tmp = platform::temp_sibling(dst);
    if (!platform::write_file(tmp, bytes)) { error = "cannot write " + tmp; return false; }
    if (!platform::replace_file(tmp, dst)) { error = "cannot replace " + std::string(dst); return false; }
    return true;
}

// a person's import moves; an MCP call leaves a source outside its write folders as it is
bool source_stays(std::string_view pkg_dir) {
    const platform::Confinement* held = platform::confinement();
    std::string why;
    return held != nullptr && !platform::inside_folders(platform::is_absolute(pkg_dir) ? std::string(pkg_dir) : platform::join(platform::current_directory(), pkg_dir), held->folders, why);
}

bool import_single_package(std::string_view project_ann_root, std::string_view pkg_dir, ImportResult& out) {
    const std::string pkg_norm = platform::normalize(pkg_dir);
    if (platform::is_link(pkg_norm)) {
        out.skipped.push_back({pkg_norm, "symlink"});
        return true;
    }
    const std::string ann_src = platform::join(pkg_norm, "annotation.json");
    if (platform::is_link(ann_src)) {
        out.skipped.push_back({ann_src, "symlink"});
        return true;
    }
    if (!platform::exists(ann_src)) {
        out.skipped.push_back({pkg_norm, "missing annotation.json"});
        return true;
    }
    Annotation a;
    std::string err;
    if (!read_annotation(pkg_norm, a, err)) {
        out.skipped.push_back({pkg_norm, "invalid annotation.json: " + err});
        return true;
    }
    const std::string orig_id = a.id;
    const std::string dest_id = choose_unused_inbox_id(project_ann_root, orig_id);
    const std::string dest_dir = platform::join(platform::join(project_ann_root, "inbox"), dest_id);
    if (!platform::create_directories(dest_dir)) {
        out.skipped.push_back({pkg_norm, "cannot create destination directory"});
        return true;
    }
    bool all_ok = true;
    std::vector<std::string> moved_sources;
    for (const std::string_view fname : kFixedPackageFiles) {
        const std::string src_file = platform::join(pkg_norm, fname);
        if (platform::is_link(src_file)) {
            out.skipped.push_back({src_file, "symlink"});
            continue;
        }
        if (!platform::exists(src_file)) continue;
        const std::string dst_file = platform::join(dest_dir, fname);
        if (fname == "annotation.json" && dest_id != orig_id) {
            a.id = dest_id;
            std::string json_err;
            if (!rewrite_annotation_json(dest_dir, a, json_err)) {
                out.skipped.push_back({src_file, json_err});
                all_ok = false;
                break;
            }
        } else {
            std::string cp_err;
            if (!copy_file_atomic(src_file, dst_file, cp_err)) {
                out.skipped.push_back({src_file, cp_err});
                all_ok = false;
                break;
            }
        }
        moved_sources.push_back(src_file);
    }
    if (!all_ok) return true;
    const bool kept = source_stays(pkg_norm);
    if (!kept) {
        for (const std::string& src_file : moved_sources) (void)platform::remove_file(src_file);
        // Remove only if the kernel confirms the package directory is now strictly empty (never recursive).
        (void)platform::remove_empty_directory(pkg_norm);
    }
    out.imported.push_back(ImportedPackage{orig_id, dest_id, dest_dir, kept});
    return true;
}

}  // namespace

void set_package_companion(PackageCompanion companion) noexcept { g_companion.store(companion, std::memory_order_release); }

namespace {
// Fold only the comparison key. Each position still points into the original diagnostic.
std::string path_key(std::string_view path, std::vector<std::size_t>* offsets = nullptr) {
    std::string key;
    key.reserve(path.size());
    if (offsets) offsets->push_back(0);
    for (std::size_t i = 0; i < path.size();) {
        char c = path[i++];
        if (c == '\\') c = '/';
#if defined(_WIN32) || defined(__APPLE__)
        if (static_cast<unsigned char>(c) >= 0x80) {
            const auto start = i - 1;
            while (i < path.size() && (static_cast<unsigned char>(path[i]) & 0xC0u) == 0x80u) ++i;
            key += text::fold_for_search(path.substr(start, i - start));
            if (offsets) {
                offsets->resize(key.size() + 1, start);
                offsets->back() = i;
            }
            continue;
        }
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
        key += c;
        if (offsets) offsets->push_back(i);
    }
    return key;
}
}  // namespace

DiagnosticsRing::DiagnosticsRing() : DiagnosticsRing(std::string_view{}) {}

DiagnosticsRing::DiagnosticsRing(std::string_view project_folder) {
    const auto add = [&](std::string_view folder, std::string_view token) {
        if (folder.empty()) return;
        const auto absolute = platform::absolute_path(folder);
        const auto remember = [&](std::string_view path) {
            auto key = path_key(path);
            while (!key.empty() && key.back() == '/') key.pop_back();
            if (key.empty() || key.back() == ':') return;
            if (std::ranges::none_of(roots_, [&](const auto& entry) { return entry.first == key; }))
                roots_.emplace_back(std::move(key), token);
        };
        remember(absolute);
        remember(platform::resolved_path(absolute));
    };
    add(project_folder, "<project>");
    add(platform::persistent_data_path(), "<data>");
    add(platform::user_data_directory(""), "<data>");
    add(platform::user_local_data_directory(""), "<data>");
    add(platform::temp_directory(), "<temp>");
    add(platform::user_home_directory(), "<home>");
    std::ranges::sort(roots_, [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
}

std::string DiagnosticsRing::redact(std::string_view source) const {
    if (source.find_first_of("/\\") == source.npos) return std::string(source);
    std::vector<std::size_t> offsets;
    offsets.reserve(source.size() + 1);
    const auto text_key = path_key(source, &offsets);
    const std::string_view text(text_key);
    std::string result;
    std::size_t copied = 0;
    for (std::size_t i = 0; i < text.size();) {
        const auto start = i++;
        if (text[start] != '/' && (i >= text.size() || text[i] != ':')) continue;
        for (const auto& [key, token] : roots_) {
            if (!text.substr(start).starts_with(key)) continue;
            const auto end = start + key.size();
            if (end < text.size() && std::string_view("/ \t\r\n:;,.)]}\"'").find(text[end]) == text.npos) continue;
            result += source.substr(copied, offsets[start] - copied);
            result += token;
            copied = offsets[end];
            i = end;
            break;
        }
    }
    result += source.substr(copied);
    return result;
}

void DiagnosticsRing::record(core::Severity severity, std::string_view subsystem, std::string_view message) {
    if (severity != core::Severity::Warning && severity != core::Severity::Error) return;
    const std::string sev = severity == core::Severity::Error ? "error" : "warning";
    auto area = redact(subsystem);
    auto line = redact(message);
    const std::lock_guard lock(mutex_);
    if (!entries_.empty()) {
        DiagnosticEntry& back = entries_.back();
        if (back.severity == sev && back.subsystem == area && back.message == line) {
            ++back.count;
            return;
        }
    }
    if (entries_.size() >= kMaxDiagnostics) entries_.pop_front();
    entries_.push_back(DiagnosticEntry{sev, std::move(area), std::move(line), 1});
}

std::vector<DiagnosticEntry> DiagnosticsRing::snapshot() const {
    const std::lock_guard lock(mutex_);
    return std::vector<DiagnosticEntry>(entries_.begin(), entries_.end());
}

void DiagnosticsRing::clear() {
    const std::lock_guard lock(mutex_);
    entries_.clear();
}

void set_active_diagnostics_ring(DiagnosticsRing* ring) noexcept {
    g_active_ring.store(ring, std::memory_order_release);
}

DiagnosticsRing* active_diagnostics_ring() noexcept {
    return g_active_ring.load(std::memory_order_acquire);
}

bool valid_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    const auto first = static_cast<unsigned char>(id[0]);
    if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9'))) return false;
    for (char ch : id) {
        const auto c = static_cast<unsigned char>(ch);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool valid_category(std::string_view category) noexcept {
    for (const std::string_view c : kCategories) if (category == c) return true;
    return false;
}

bool valid_source(std::string_view source) noexcept {
    return source == "player" || source == "editor" || source == "cli";
}

bool valid_status(std::string_view status) noexcept {
    return status == "inbox" || status == "attached" || status == "promoted";
}

bool stays_below_relative(std::string_view rel) noexcept {
    if (rel.empty()) return true;
    if (rel.front() == '~' || platform::is_absolute(rel) || platform::is_absolute(rel, platform::PathForm::Windows)) return false;
    for (char c : rel) if (c == '\0' || c == '\\') return false;
    std::size_t pos = 0;
    while (pos < rel.size()) {
        const std::size_t slash = rel.find('/', pos);
        const std::string_view seg = rel.substr(pos, slash == std::string_view::npos ? std::string_view::npos : slash - pos);
        if (seg == ".." || seg == ".") return false;
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return true;
}

std::string project_id_slug(std::string_view name) {
    std::string out;
    out.reserve(std::min<std::size_t>(name.size(), 64));
    bool prev_dash = false;
    for (char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
            prev_dash = false;
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
            prev_dash = (c == '-');
        } else {
            if (!out.empty() && !prev_dash) {
                out.push_back('-');
                prev_dash = true;
            }
        }
        if (out.size() >= 64) break;
    }
    while (!out.empty() && (out.front() == '-' || out.front() == '_')) out.erase(out.begin());
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.size() > 64) out.resize(64);
    while (!out.empty() && out.back() == '-') out.pop_back();
    return valid_id(out) ? out : std::string("project");
}

std::string project_root(std::string_view project_folder) {
    return platform::normalize(platform::join(project_folder, "annotations"));
}

std::string packaged_root_for_project(std::string_view project_folder, std::string* why) {
    std::string proj_name, prod_name, refused;
    if (why == nullptr) why = &refused;
    why->clear();
    (void)read_project_json_names(project_folder, proj_name, prod_name);
    const std::string app = !prod_name.empty() ? prod_name : !proj_name.empty() ? proj_name : std::string(platform::kEngineFolder);
    std::string folded, rule;
    if (app.find_first_of("/\\") != std::string::npos || !platform::fold_relative(app, folded, rule) || folded != app) {
        *why = "the packaged build's annotations are not reached: \"" + app + "\", the " + (prod_name.empty() ? "name" : "settings.player.product_name") + " of project.json, is no plain folder name";
        return {};
    }
    const std::string data = platform::user_data_directory(app);
    const std::string root = platform::normalize(platform::join(data, "annotations/" + project_id_slug(proj_name)));
    std::string outside;
    if (platform::confinement_admits_read(root, outside)) return root;
    *why = "the packaged build's annotations in " + root + " are a place of their own for an MCP call: start the server with --allow (or --allow-read to list and copy them) and that folder";
    return {};
}

std::string read_project_git_commit(std::string_view project_folder) {
    return build::detail::project_revision(project_folder, false).commit.substr(0, 12);
}

double clean_number(double v) noexcept {
    if (!std::isfinite(v) || v == 0.0) return 0.0;
    return v;
}

PickUI pick_ui_from_binding(const scripting::bindings::UiPickInfo& info) {
    PickUI p;
    p.hit = true;
    p.document = info.document;
    p.sorting_order = info.sorting_order;
    p.element_id = info.element_id;
    p.element_name = info.element_name;
    p.element_type = info.element_type;
    p.selector = info.selector;
    p.classes = info.classes;
    p.tokens = info.tokens;
    p.loc_term = info.loc_term;
    p.text = info.text;
    p.bounds_px = info.bounds_px;
    return p;
}

namespace {
core::json::Value stroke_array(const std::vector<Stroke>& strokes) {
    core::json::Array strokes_arr;
    const std::size_t scount = std::min(strokes.size(), kMaxStrokes);
    for (std::size_t i = 0; i < scount; ++i) {
        const Stroke& s = strokes[i];
        core::json::Object so;
        so.emplace_back("kind", core::json::Value(s.kind));
        if (!s.note.empty()) so.emplace_back("note", core::json::Value(s.note));
        so.emplace_back("color", core::json::Value(s.color));
        so.emplace_back("width", core::json::Value(clean_number(s.width)));
        if (s.kind == "arrow") {
            so.emplace_back("from", vec2_json(s.from));
            so.emplace_back("to", vec2_json(s.to));
            so.emplace_back("pick_3d", pick3d_to_json(s.pick_3d));
            so.emplace_back("pick_ui", pickui_to_json(s.pick_ui));
        } else if (s.kind == "rect") {
            so.emplace_back("min", vec2_json(s.min_pt));
            so.emplace_back("max", vec2_json(s.max_pt));
        } else {
            core::json::Array pts;
            const std::size_t pcount = std::min(s.points.size(), kMaxFreehandPoints);
            for (std::size_t k = 0; k < pcount; ++k) pts.emplace_back(vec2_json(s.points[k]));
            so.emplace_back("points", core::json::Value(std::move(pts)));
        }
        strokes_arr.emplace_back(std::move(so));
    }
    return core::json::Value(std::move(strokes_arr));
}

bool read_strokes(const core::json::Value& v, std::vector<Stroke>& dest, std::string& error) {
    if (const auto* strokes = v.find("strokes"); strokes != nullptr && strokes->type() == core::json::Type::Array) {
        if (strokes->as_array().size() > kMaxStrokes) { error = "too many strokes"; return false; }
        for (const auto& sv : strokes->as_array()) {
            if (sv.type() != core::json::Type::Object) { error = "stroke must be an object"; return false; }
            Stroke s;
            if (const auto* note = sv.find("note")) {
                if (note->type() != core::json::Type::String || !valid_text_field(note->as_string())) { error = "invalid stroke note"; return false; }
                s.note = note->as_string();
            }
            if (const auto* k = sv.find("kind"); k != nullptr && k->type() == core::json::Type::String) s.kind = k->as_string();
            if (s.kind != "arrow" && s.kind != "rect" && s.kind != "freehand") { error = "invalid stroke kind"; return false; }
            if (const auto* c = sv.find("color"); c != nullptr && c->type() == core::json::Type::String) s.color = c->as_string();
            if (const auto* w = sv.find("width"); w != nullptr && w->is_number()) s.width = static_cast<float>(clean_number(w->as_double()));
            if (s.kind == "arrow") {
                if (!read_vec2(sv.find("from"), s.from) || !read_vec2(sv.find("to"), s.to)) { error = "arrow stroke requires from and to"; return false; }
                if (!pick3d_from_json(sv.find("pick_3d"), s.pick_3d) || !pickui_from_json(sv.find("pick_ui"), s.pick_ui)) { error = "invalid arrow pick"; return false; }
            } else if (s.kind == "rect") {
                if (!read_vec2(sv.find("min"), s.min_pt) || !read_vec2(sv.find("max"), s.max_pt)) { error = "rect stroke requires min and max"; return false; }
            } else {
                const auto* pts = sv.find("points");
                if (pts == nullptr || pts->type() != core::json::Type::Array || pts->as_array().size() > kMaxFreehandPoints) { error = "invalid freehand points"; return false; }
                for (const auto& pt : pts->as_array()) {
                    std::array<float, 2> xy{};
                    if (!read_vec2(&pt, xy)) { error = "invalid freehand point"; return false; }
                    s.points.push_back(xy);
                }
            }
            dest.push_back(std::move(s));
        }
    }
    return true;
}
}  // namespace

core::json::Value to_json(const Annotation& a) {
    core::json::Object root;
    root.emplace_back("format", core::json::Value("jage-annotation"));
    root.emplace_back("version", core::json::Value(static_cast<std::int64_t>(kFormatVersion)));
    root.emplace_back("id", core::json::Value(a.id));
    root.emplace_back("project_id", core::json::Value(a.project_id));
    root.emplace_back("source", core::json::Value(a.source));
    root.emplace_back("status", core::json::Value(a.status));
    root.emplace_back("item_id", core::json::Value(a.item_id));
    root.emplace_back("category", core::json::Value(a.category));
    root.emplace_back("summary", core::json::Value(a.summary));
    root.emplace_back("created_utc", core::json::Value(a.created_utc));

    core::json::Object files;
    files.emplace_back("raw", core::json::Value(a.files.raw));
    files.emplace_back("annotated", core::json::Value(a.files.annotated));
    files.emplace_back("clip", core::json::Value(a.files.clip));
    files.emplace_back("after", core::json::Value(a.files.after));
    if (!a.files.animation.empty()) files.emplace_back("animation", core::json::Value(a.files.animation));
    root.emplace_back("files", core::json::Value(std::move(files)));

    core::json::Object image;
    image.emplace_back("width", core::json::Value(static_cast<std::int64_t>(a.image.width)));
    image.emplace_back("height", core::json::Value(static_cast<std::int64_t>(a.image.height)));
    image.emplace_back("dpi_scale", core::json::Value(clean_number(a.image.dpi_scale)));
    image.emplace_back("raw_sha256", core::json::Value(a.image.raw_sha256));
    image.emplace_back("annotated_sha256", core::json::Value(a.image.annotated_sha256));
    root.emplace_back("image", core::json::Value(std::move(image)));

    core::json::Object cam;
    cam.emplace_back("eye", vec3_json(a.camera.eye));
    cam.emplace_back("forward", vec3_json(a.camera.forward));
    cam.emplace_back("up", vec3_json(a.camera.up));
    cam.emplace_back("vfov", core::json::Value(clean_number(a.camera.vfov)));
    cam.emplace_back("near", core::json::Value(clean_number(a.camera.near_plane)));
    cam.emplace_back("far", core::json::Value(clean_number(a.camera.far_plane)));
    cam.emplace_back("orthographic", core::json::Value(a.camera.orthographic));
    cam.emplace_back("ortho_size", core::json::Value(clean_number(a.camera.ortho_size)));
    cam.emplace_back("aspect", core::json::Value(clean_number(a.camera.aspect)));
    cam.emplace_back("exposure_ev100", core::json::Value(clean_number(a.camera.exposure_ev100)));
    cam.emplace_back("post_processing", core::json::Value(a.camera.post_processing));
    root.emplace_back("camera", core::json::Value(std::move(cam)));

    core::json::Object world;
    world.emplace_back("scene", core::json::Value(a.world.scene));
    core::json::Array scenes_arr;
    for (const std::string& s : a.world.scenes) scenes_arr.emplace_back(s);
    world.emplace_back("scenes", core::json::Value(std::move(scenes_arr)));
    world.emplace_back("streamed_world", core::json::Value(a.world.streamed_world));
    std::vector<ChunkInfo> sorted_chunks = a.world.active_chunks;
    std::sort(sorted_chunks.begin(), sorted_chunks.end(), [](const ChunkInfo& x, const ChunkInfo& y) { return x.unit < y.unit; });
    core::json::Array chunks_arr;
    for (const ChunkInfo& c : sorted_chunks) chunks_arr.emplace_back(chunk_to_json(c, true));
    world.emplace_back("active_chunks", core::json::Value(std::move(chunks_arr)));
    if (a.world.floating_origin_ecef.has_value()) {
        core::json::Array ecef;
        for (double d : *a.world.floating_origin_ecef) ecef.emplace_back(clean_number(d));
        world.emplace_back("floating_origin_ecef", core::json::Value(std::move(ecef)));
    } else {
        world.emplace_back("floating_origin_ecef", core::json::Value(nullptr));
    }
    root.emplace_back("world", core::json::Value(std::move(world)));

    core::json::Object env;
    env.emplace_back("engine_version", core::json::Value(a.environment.engine_version));
    env.emplace_back("engine_commit", core::json::Value(a.environment.engine_commit));
    env.emplace_back("project_commit", core::json::Value(a.environment.project_commit));
    if (a.environment.project_dirty) env.emplace_back("project_dirty", core::json::Value(*a.environment.project_dirty));
    env.emplace_back("game_build", core::json::Value(a.environment.game_build));
    env.emplace_back("profile", core::json::Value(a.environment.profile));
    env.emplace_back("quality_tier", core::json::Value(a.environment.quality_tier));
    env.emplace_back("backend", core::json::Value(a.environment.backend));
    env.emplace_back("frame", core::json::Value(static_cast<std::int64_t>(a.environment.frame)));
    env.emplace_back("sim_step", core::json::Value(static_cast<std::int64_t>(a.environment.sim_step)));
    root.emplace_back("environment", core::json::Value(std::move(env)));

    root.emplace_back("strokes", stroke_array(a.strokes));

    core::json::Array pins_arr;
    const std::size_t pcount = std::min(a.pins.size(), kMaxPins);
    for (std::size_t i = 0; i < pcount; ++i) {
        const Pin& p = a.pins[i];
        core::json::Object po;
        po.emplace_back("number", core::json::Value(static_cast<std::int64_t>(i + 1)));
        po.emplace_back("position", vec2_json(p.position));
        core::json::Array px;
        px.emplace_back(static_cast<std::int64_t>(p.pixel[0]));
        px.emplace_back(static_cast<std::int64_t>(p.pixel[1]));
        po.emplace_back("pixel", core::json::Value(std::move(px)));
        po.emplace_back("color", core::json::Value(p.color));
        po.emplace_back("note", core::json::Value(p.note));
        po.emplace_back("pick_3d", pick3d_to_json(p.pick_3d));
        po.emplace_back("pick_ui", pickui_to_json(p.pick_ui));
        pins_arr.emplace_back(std::move(po));
    }
    root.emplace_back("pins", core::json::Value(std::move(pins_arr)));

    core::json::Object tel;
    tel.emplace_back("gpu_frame_ms", core::json::Value(clean_number(a.telemetry.gpu_frame_ms)));
    core::json::Array passes;
    const std::size_t pt_count = std::min(a.telemetry.pass_times_us.size(), kMaxPassTimes);
    for (std::size_t i = 0; i < pt_count; ++i) {
        core::json::Object pt;
        pt.emplace_back("name", core::json::Value(a.telemetry.pass_times_us[i].name));
        pt.emplace_back("gpu_us", core::json::Value(clean_number(a.telemetry.pass_times_us[i].gpu_us)));
        passes.emplace_back(std::move(pt));
    }
    tel.emplace_back("pass_times_us", core::json::Value(std::move(passes)));
    core::json::Array diags;
    const std::size_t dc = std::min(a.telemetry.diagnostics.size(), kMaxDiagnostics);
    for (std::size_t i = 0; i < dc; ++i) {
        core::json::Object d;
        d.emplace_back("severity", core::json::Value(a.telemetry.diagnostics[i].severity));
        d.emplace_back("subsystem", core::json::Value(a.telemetry.diagnostics[i].subsystem));
        d.emplace_back("message", core::json::Value(a.telemetry.diagnostics[i].message));
        d.emplace_back("count", core::json::Value(static_cast<std::int64_t>(a.telemetry.diagnostics[i].count)));
        diags.emplace_back(std::move(d));
    }
    tel.emplace_back("diagnostics", core::json::Value(std::move(diags)));
    root.emplace_back("telemetry", core::json::Value(std::move(tel)));
    return core::json::Value(std::move(root));
}

bool from_json(const core::json::Value& v, Annotation& out, std::string& error) {
    out = {};
    if (v.type() != core::json::Type::Object) { error = "annotation must be a JSON object"; return false; }
    const auto* fmt = v.find("format");
    if (fmt == nullptr || fmt->type() != core::json::Type::String || fmt->as_string() != "jage-annotation") {
        error = "format must be jage-annotation";
        return false;
    }
    const auto* ver = v.find("version");
    if (core::newer_format(v, "jage-annotation", error)) return false;
    if (ver == nullptr || !ver->is_number() || ver->as_int() != static_cast<std::int64_t>(kFormatVersion)) {
        error = "unsupported annotation version";
        return false;
    }
    auto req_str = [&](const char* k, std::string& dst) {
        if (const auto* f = v.find(k); f != nullptr && f->type() == core::json::Type::String) { dst = f->as_string(); return true; }
        return false;
    };
    if (!req_str("id", out.id) || !valid_id(out.id)) { error = "invalid annotation id"; return false; }
    if (!req_str("project_id", out.project_id) || !valid_id(out.project_id)) { error = "invalid project_id"; return false; }
    if (!req_str("source", out.source) || !valid_source(out.source)) { error = "invalid source"; return false; }
    if (!req_str("status", out.status) || !valid_status(out.status)) { error = "invalid status"; return false; }
    (void)req_str("item_id", out.item_id);
    if (!out.item_id.empty() && !valid_id(out.item_id)) { error = "invalid item_id"; return false; }
    if (!req_str("category", out.category) || !valid_category(out.category)) { error = "invalid category"; return false; }
    (void)req_str("summary", out.summary);
    if (!valid_text_field(out.summary)) { error = "summary exceeds 8192 bytes or is not valid UTF-8"; return false; }
    (void)req_str("created_utc", out.created_utc);

    if (const auto* files = v.find("files"); files != nullptr && files->type() == core::json::Type::Object) {
        auto fstr = [&](const char* k, std::string& dst) -> bool {
            if (const auto* f = files->find(k); f != nullptr && f->type() == core::json::Type::String) {
                if (!stays_below_relative(f->as_string())) return false;
                dst = f->as_string();
            }
            return true;
        };
        if (!fstr("raw", out.files.raw) || !fstr("annotated", out.files.annotated) || !fstr("clip", out.files.clip) || !fstr("after", out.files.after) || !fstr("animation", out.files.animation)) {
            error = "unsafe relative path in files";
            return false;
        }
    }
    if (const auto* img = v.find("image"); img != nullptr && img->type() == core::json::Type::Object) {
        if (const auto* w = img->find("width"); w != nullptr && w->is_number()) out.image.width = static_cast<std::uint32_t>(std::max<std::int64_t>(0, w->as_int()));
        if (const auto* h = img->find("height"); h != nullptr && h->is_number()) out.image.height = static_cast<std::uint32_t>(std::max<std::int64_t>(0, h->as_int()));
        if (const auto* d = img->find("dpi_scale"); d != nullptr && d->is_number()) out.image.dpi_scale = static_cast<float>(clean_number(d->as_double()));
        if (const auto* r = img->find("raw_sha256"); r != nullptr && r->type() == core::json::Type::String) out.image.raw_sha256 = r->as_string();
        if (const auto* a = img->find("annotated_sha256"); a != nullptr && a->type() == core::json::Type::String) out.image.annotated_sha256 = a->as_string();
    }
    if (const auto* cam = v.find("camera"); cam != nullptr && cam->type() == core::json::Type::Object) {
        (void)read_vec3(cam->find("eye"), out.camera.eye);
        (void)read_vec3(cam->find("forward"), out.camera.forward);
        (void)read_vec3(cam->find("up"), out.camera.up);
        if (const auto* f = cam->find("vfov"); f != nullptr && f->is_number()) out.camera.vfov = static_cast<float>(clean_number(f->as_double()));
        if (const auto* f = cam->find("near"); f != nullptr && f->is_number()) out.camera.near_plane = static_cast<float>(clean_number(f->as_double()));
        if (const auto* f = cam->find("far"); f != nullptr && f->is_number()) out.camera.far_plane = static_cast<float>(clean_number(f->as_double()));
        if (const auto* f = cam->find("orthographic"); f != nullptr && f->type() == core::json::Type::Bool) out.camera.orthographic = f->as_bool();
        if (const auto* f = cam->find("ortho_size"); f != nullptr && f->is_number()) out.camera.ortho_size = static_cast<float>(clean_number(f->as_double()));
        if (const auto* f = cam->find("aspect"); f != nullptr && f->is_number()) out.camera.aspect = static_cast<float>(clean_number(f->as_double()));
        if (const auto* f = cam->find("exposure_ev100"); f != nullptr && f->is_number()) out.camera.exposure_ev100 = static_cast<float>(clean_number(f->as_double()));
        if (const auto* f = cam->find("post_processing"); f != nullptr && f->type() == core::json::Type::Bool) out.camera.post_processing = f->as_bool();
    }
    if (const auto* world = v.find("world"); world != nullptr && world->type() == core::json::Type::Object) {
        if (const auto* s = world->find("scene"); s != nullptr && s->type() == core::json::Type::String) out.world.scene = s->as_string();
        if (const auto* arr = world->find("scenes"); arr != nullptr && arr->type() == core::json::Type::Array) {
            for (const auto& s : arr->as_array()) if (s.type() == core::json::Type::String) out.world.scenes.push_back(s.as_string());
        }
        if (const auto* sw = world->find("streamed_world"); sw != nullptr && sw->type() == core::json::Type::String) out.world.streamed_world = sw->as_string();
        if (const auto* ch = world->find("active_chunks"); ch != nullptr && ch->type() == core::json::Type::Array) {
            for (const auto& item : ch->as_array()) {
                ChunkInfo ci;
                if (chunk_from_json(item, ci)) out.world.active_chunks.push_back(std::move(ci));
            }
        }
        if (const auto* ecef = world->find("floating_origin_ecef"); ecef != nullptr && ecef->type() == core::json::Type::Array && ecef->as_array().size() == 3) {
            std::array<double, 3> pt{};
            bool ok = true;
            for (std::size_t i = 0; i < 3; ++i) {
                if (!ecef->as_array()[i].is_number()) { ok = false; break; }
                pt[i] = clean_number(ecef->as_array()[i].as_double());
            }
            if (ok) out.world.floating_origin_ecef = pt;
        }
    }
    if (const auto* env = v.find("environment"); env != nullptr && env->type() == core::json::Type::Object) {
        auto estr = [&](const char* k, std::string& dst) {
            if (const auto* f = env->find(k); f != nullptr && f->type() == core::json::Type::String) dst = f->as_string();
        };
        estr("engine_version", out.environment.engine_version);
        estr("engine_commit", out.environment.engine_commit);
        estr("project_commit", out.environment.project_commit);
        if (const auto* dirty = env->find("project_dirty"); dirty && dirty->type() == core::json::Type::Bool) out.environment.project_dirty = dirty->as_bool();
        estr("game_build", out.environment.game_build);
        estr("profile", out.environment.profile);
        estr("quality_tier", out.environment.quality_tier);
        estr("backend", out.environment.backend);
        if (const auto* f = env->find("frame"); f != nullptr && f->is_number()) out.environment.frame = static_cast<std::uint64_t>(std::max<std::int64_t>(0, f->as_int()));
        if (const auto* f = env->find("sim_step"); f != nullptr && f->is_number()) out.environment.sim_step = static_cast<std::uint64_t>(std::max<std::int64_t>(0, f->as_int()));
    }
    if (!read_strokes(v, out.strokes, error)) return false;
    if (const auto* pins = v.find("pins"); pins != nullptr && pins->type() == core::json::Type::Array) {
        if (pins->as_array().size() > kMaxPins) { error = "too many pins"; return false; }
        std::uint32_t idx = 0;
        for (const auto& pv : pins->as_array()) {
            if (pv.type() != core::json::Type::Object) { error = "pin must be an object"; return false; }
            Pin p;
            p.number = ++idx;
            if (!read_vec2(pv.find("position"), p.position)) { error = "pin requires position"; return false; }
            if (const auto* px = pv.find("pixel"); px != nullptr && px->type() == core::json::Type::Array && px->as_array().size() == 2) {
                p.pixel[0] = static_cast<std::int32_t>(px->as_array()[0].as_int());
                p.pixel[1] = static_cast<std::int32_t>(px->as_array()[1].as_int());
            }
            if (const auto* c = pv.find("color"); c != nullptr && c->type() == core::json::Type::String) p.color = c->as_string();
            if (const auto* n = pv.find("note"); n != nullptr && n->type() == core::json::Type::String) p.note = n->as_string();
            if (!valid_text_field(p.note)) { error = "pin note exceeds 8192 bytes or is not valid UTF-8"; return false; }
            if (!pick3d_from_json(pv.find("pick_3d"), p.pick_3d) || !pickui_from_json(pv.find("pick_ui"), p.pick_ui)) { error = "invalid pin pick"; return false; }
            out.pins.push_back(std::move(p));
        }
    }
    if (const auto* tel = v.find("telemetry"); tel != nullptr && tel->type() == core::json::Type::Object) {
        if (const auto* g = tel->find("gpu_frame_ms"); g != nullptr && g->is_number()) out.telemetry.gpu_frame_ms = clean_number(g->as_double());
        if (const auto* pts = tel->find("pass_times_us"); pts != nullptr && pts->type() == core::json::Type::Array) {
            if (pts->as_array().size() > kMaxPassTimes) { error = "too many pass_times_us entries"; return false; }
            for (const auto& pv : pts->as_array()) {
                if (pv.type() != core::json::Type::Object) continue;
                PassTimeEntry e;
                if (const auto* n = pv.find("name"); n != nullptr && n->type() == core::json::Type::String) e.name = n->as_string();
                if (const auto* u = pv.find("gpu_us"); u != nullptr && u->is_number()) e.gpu_us = clean_number(u->as_double());
                out.telemetry.pass_times_us.push_back(std::move(e));
            }
        }
        if (const auto* ds = tel->find("diagnostics"); ds != nullptr && ds->type() == core::json::Type::Array) {
            if (ds->as_array().size() > kMaxDiagnostics) { error = "too many diagnostics entries"; return false; }
            for (const auto& dv : ds->as_array()) {
                if (dv.type() != core::json::Type::Object) continue;
                DiagnosticEntry e;
                if (const auto* s = dv.find("severity"); s != nullptr && s->type() == core::json::Type::String) e.severity = s->as_string();
                if (const auto* s = dv.find("subsystem"); s != nullptr && s->type() == core::json::Type::String) e.subsystem = s->as_string();
                if (const auto* s = dv.find("message"); s != nullptr && s->type() == core::json::Type::String) e.message = s->as_string();
                if (const auto* c = dv.find("count"); c != nullptr && c->is_number()) e.count = static_cast<std::uint32_t>(std::max<std::int64_t>(1, c->as_int()));
                out.telemetry.diagnostics.push_back(std::move(e));
            }
        }
    }
    return true;
}

core::json::Value to_json(const Latest& latest) {
    core::json::Object o;
    o.emplace_back("format", core::json::Value("jage-annotation-latest"));
    o.emplace_back("version", core::json::Value(static_cast<std::int64_t>(kFormatVersion)));
    o.emplace_back("id", core::json::Value(latest.id));
    o.emplace_back("project_id", core::json::Value(latest.project_id));
    o.emplace_back("package_rel", core::json::Value(latest.package_rel));
    o.emplace_back("annotation_rel", core::json::Value(latest.annotation_rel));
    o.emplace_back("raw_rel", core::json::Value(latest.raw_rel));
    o.emplace_back("annotated_rel", core::json::Value(latest.annotated_rel));
    o.emplace_back("category", core::json::Value(latest.category));
    o.emplace_back("summary", core::json::Value(latest.summary));
    o.emplace_back("item_id", core::json::Value(latest.item_id));
    o.emplace_back("shared_utc", core::json::Value(latest.shared_utc));
    return core::json::Value(std::move(o));
}

bool from_json(const core::json::Value& v, Latest& out, std::string& error) {
    out = {};
    if (v.type() != core::json::Type::Object) { error = "latest.json must be an object"; return false; }
    const auto* fmt = v.find("format");
    if (fmt == nullptr || fmt->type() != core::json::Type::String || fmt->as_string() != "jage-annotation-latest") {
        error = "invalid latest.json format";
        return false;
    }
    auto get_s = [&](const char* k, std::string& dst) {
        if (const auto* f = v.find(k); f != nullptr && f->type() == core::json::Type::String) dst = f->as_string();
    };
    get_s("id", out.id);
    get_s("project_id", out.project_id);
    get_s("package_rel", out.package_rel);
    get_s("annotation_rel", out.annotation_rel);
    get_s("raw_rel", out.raw_rel);
    get_s("annotated_rel", out.annotated_rel);
    get_s("category", out.category);
    get_s("summary", out.summary);
    get_s("item_id", out.item_id);
    get_s("shared_utc", out.shared_utc);
    if (!valid_id(out.id)) { error = "invalid id in latest.json"; return false; }
    if (!stays_below_relative(out.package_rel) || !stays_below_relative(out.annotation_rel) ||
        !stays_below_relative(out.raw_rel) || !stays_below_relative(out.annotated_rel)) {
        error = "unsafe path in latest.json";
        return false;
    }
    return true;
}

std::string derive_annotation_id(const Annotation& a) {
    Annotation copy = a;
    copy.id.clear();
    copy.created_utc.clear();
    copy.telemetry = {};
    std::string payload = core::json::write_line(to_json(copy));
    payload += '\n';
    payload += a.image.raw_sha256;
    const core::Sha256 h = core::sha256(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
    return "ann-" + h.hex().substr(0, 12);
}

std::string choose_unused_inbox_id(std::string_view annotations_root, std::string_view base_id) {
    const std::string inbox = platform::join(annotations_root, "inbox");
    if (!platform::exists(platform::join(inbox, base_id))) return std::string(base_id);
    for (int n = 2; n <= 9999; ++n) {
        const std::string cand = std::string(base_id) + "-" + std::to_string(n);
        if (valid_id(cand) && !platform::exists(platform::join(inbox, cand))) return cand;
    }
    return std::string(base_id);
}

bool rewrite_annotation_json(std::string_view package_dir, const Annotation& a, std::string& error) {
    if (!valid_id(a.id)) { error = "invalid annotation id"; return false; }
    if (!valid_category(a.category)) { error = "invalid category"; return false; }
    if (!valid_text_field(a.summary)) { error = "invalid summary"; return false; }
    for (const Stroke& stroke : a.strokes) if (!valid_text_field(stroke.note)) { error = "invalid stroke note"; return false; }
    const std::string text = core::json::write(to_json(a)) + "\n";
    const std::string path = platform::join(package_dir, "annotation.json");
    if (!platform::write_text(path, text)) { error = "cannot write " + path; return false; }
    return true;
}

bool write_annotation(std::string_view annotations_root, Annotation& a, std::span<const std::uint8_t> raw_png,
                      std::span<const std::uint8_t> annotated_png, std::string& package_dir_out, std::string& error,
                      std::span<const std::uint8_t> clip) {
    JAGE_PROFILE_ZONE("annotate.capture", "annotate");
    if (!valid_category(a.category)) { error = "invalid category: " + a.category; return false; }
    if (!valid_source(a.source)) { error = "invalid source: " + a.source; return false; }
    if (!valid_status(a.status)) { error = "invalid status: " + a.status; return false; }
    if (!valid_text_field(a.summary)) { error = "summary exceeds 8192 bytes or is not valid UTF-8"; return false; }
    if (a.strokes.size() > kMaxStrokes) { error = "too many strokes"; return false; }
    for (const Stroke& stroke : a.strokes) if (!valid_text_field(stroke.note)) { error = "invalid stroke note"; return false; }
    if (a.pins.size() > kMaxPins) { error = "too many pins"; return false; }
    for (std::size_t i = 0; i < a.pins.size(); ++i) {
        a.pins[i].number = static_cast<std::uint32_t>(i + 1);
        if (!valid_text_field(a.pins[i].note)) { error = "pin note exceeds 8192 bytes or is not valid UTF-8"; return false; }
    }
    if (!valid_id(a.project_id)) a.project_id = project_id_slug(a.project_id);
    if (!raw_png.empty()) a.image.raw_sha256 = core::sha256(raw_png).hex();
    if (!annotated_png.empty()) a.image.annotated_sha256 = core::sha256(annotated_png).hex();
    if (a.id.empty()) {
        a.id = choose_unused_inbox_id(annotations_root, derive_annotation_id(a));
    } else if (!valid_id(a.id)) {
        error = "invalid annotation id: " + a.id;
        return false;
    } else {
        a.id = choose_unused_inbox_id(annotations_root, a.id);
    }
    const std::string destination = platform::normalize(platform::join(platform::join(annotations_root, "inbox"), a.id));
    const auto pkg_dir = platform::temp_sibling(destination);
    if (platform::exists(pkg_dir) || platform::is_link(pkg_dir) || !platform::create_directories(pkg_dir)) {
        error = "cannot create " + pkg_dir;
        return false;
    }
    struct Pending {
        const std::string& path;
        bool published = false;
        ~Pending() { if (!published) (void)platform::remove_directory(path); }
    } pending{pkg_dir};
    if (!raw_png.empty()) {
        const std::string raw_path = platform::join(pkg_dir, a.files.raw.empty() ? "raw.png" : a.files.raw);
        if (!platform::write_file(raw_path, raw_png)) { error = "cannot write " + raw_path; return false; }
    }
    if (!annotated_png.empty()) {
        const std::string ann_path = platform::join(pkg_dir, a.files.annotated.empty() ? "annotated.png" : a.files.annotated);
        if (!platform::write_file(ann_path, annotated_png)) { error = "cannot write " + ann_path; return false; }
    }
    if (!clip.empty()) {
        const auto clip_path = platform::join(pkg_dir, "clip.mp4");
        std::string full;
        if (platform::write_file(clip_path, clip, full)) a.files.clip = "clip.mp4";
        else {
            a.files.clip.clear();
            if (platform::is_directory(clip_path)) (void)platform::remove_empty_directory(clip_path);
            else if (platform::exists(clip_path)) (void)platform::remove_file(clip_path);
            core::emit(core::Severity::Warning, "annotate", "cannot write clip.mp4" + full + ", saving the annotation without the clip");
        }
    }
    if (const PackageCompanion companion = g_companion.load(std::memory_order_acquire); companion != nullptr) {
        if (const std::vector<std::uint8_t> figure = companion(); !figure.empty()) {
            const std::string figure_path = platform::join(pkg_dir, kAnimationFile);
            if (platform::write_file(figure_path, figure)) a.files.animation = std::string(kAnimationFile);
            else core::emit(core::Severity::Warning, "annotate", "cannot write " + figure_path + ": the annotation is saved without the figure's last seconds");
        }
    }
    if (!rewrite_annotation_json(pkg_dir, a, error)) return false;
    if (!platform::rename_new(pkg_dir, destination, nullptr, &error)) return false;
    pending.published = true;
    package_dir_out = destination;
    return true;
}

bool read_annotation(std::string_view package_dir, Annotation& out, std::string& error) {
    const std::string json_path = platform::join(package_dir, "annotation.json");
    if (platform::is_link(json_path)) { error = "annotation.json is a symlink"; return false; }
    std::string text;
    if (!platform::read_text(json_path, text)) { error = "cannot read " + json_path; return false; }
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) { error = json_path + ": " + perr.message; return false; }
    return from_json(v, out, error);
}

bool write_latest(std::string_view annotations_root, const Annotation& a, std::string_view shared_utc, std::string& error) {
    if (!valid_id(a.id)) { error = "invalid annotation id"; return false; }
    if (!platform::create_directories(annotations_root)) { error = "cannot create " + std::string(annotations_root); return false; }
    Latest latest;
    latest.id = a.id;
    latest.project_id = a.project_id;
    latest.package_rel = "inbox/" + a.id;
    latest.annotation_rel = latest.package_rel + "/annotation.json";
    latest.raw_rel = latest.package_rel + "/" + (a.files.raw.empty() ? "raw.png" : a.files.raw);
    latest.annotated_rel = latest.package_rel + "/" + (a.files.annotated.empty() ? "annotated.png" : a.files.annotated);
    latest.category = a.category;
    latest.summary = a.summary;
    latest.item_id = a.item_id;
    latest.shared_utc = std::string(shared_utc);
    const std::string path = platform::join(annotations_root, "latest.json");
    if (!platform::write_text(path, core::json::write(to_json(latest)) + "\n")) { error = "cannot write " + path; return false; }
    return true;
}

bool read_latest(std::string_view annotations_root, Latest& out, std::string& error) {
    const std::string path = platform::join(annotations_root, "latest.json");
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read " + path; return false; }
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) { error = path + ": " + perr.message; return false; }
    return from_json(v, out, error);
}

std::vector<InboxEntry> list_inbox(std::string_view project_folder, std::string_view origin_filter, std::string_view category_filter, std::string* packaged_refused) {
    std::vector<InboxEntry> out;
    const std::string proj_root = project_root(project_folder);
    if (packaged_refused != nullptr) packaged_refused->clear();
    if (origin_filter.empty() || origin_filter == "all" || origin_filter == "project")
        scan_inbox_root(proj_root, "project", category_filter, out);
    if (origin_filter.empty() || origin_filter == "all" || origin_filter == "packaged") {
        const std::string pkg_root = packaged_root_for_project(project_folder, packaged_refused);
        if (!pkg_root.empty() && pkg_root != proj_root) scan_inbox_root(pkg_root, "packaged", category_filter, out);
    }
    std::sort(out.begin(), out.end(), [](const InboxEntry& a, const InboxEntry& b) {
        if (a.annotation.created_utc != b.annotation.created_utc) return a.annotation.created_utc > b.annotation.created_utc;
        if (a.origin != b.origin) return a.origin < b.origin;
        return a.annotation.id < b.annotation.id;
    });
    return out;
}

bool import_directory(std::string_view project_folder, std::string_view source_dir, ImportResult& out, std::string& error) {
    out = {};
    const std::string src = platform::normalize(source_dir);
    if (src.empty() || !platform::is_directory(src)) { error = "source directory does not exist: " + src; return false; }
    const std::string proj_root = project_root(project_folder);
    const std::string inbox = platform::join(proj_root, "inbox");
    if (!platform::confinement_admits_read(src, error) || !platform::confinement_admits_write(inbox, error)) return false;
    if (!platform::create_directories(inbox)) { error = "cannot create project inbox"; return false; }

    // Case 1: source_dir is a single package directory containing annotation.json.
    if (platform::exists(platform::join(src, "annotation.json")) || platform::is_link(platform::join(src, "annotation.json"))) {
        (void)import_single_package(proj_root, src, out);
        return true;
    }
    // Case 2: source_dir is <root> containing inbox/, or <root>/inbox itself.
    const std::string candidate_inbox = platform::is_directory(platform::join(src, "inbox")) ? platform::join(src, "inbox") : src;
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(candidate_inbox, entries)) { error = "cannot list " + candidate_inbox; return false; }
    for (const platform::FileInfo& e : entries) {
        const std::string pkg = platform::join(candidate_inbox, e.name);
        if (platform::is_link(pkg)) {
            out.skipped.push_back({pkg, "symlink"});
            continue;
        }
        if (!e.directory) continue;
        (void)import_single_package(proj_root, pkg, out);
    }
    return true;
}

namespace {

constexpr std::string_view kStopWords[] = {
    "a", "an", "and", "are", "as", "at", "be", "by", "for", "from", "in", "is",
    "it", "not", "of", "on", "or", "that", "the", "this", "to", "was", "were", "with",
};

bool is_stop_word(std::string_view w) noexcept {
    for (const std::string_view sw : kStopWords) if (w == sw) return true;
    return false;
}

core::json::Value camera_to_json(const CameraPose& c) {
    core::json::Object cam;
    cam.emplace_back("eye", vec3_json(c.eye));
    cam.emplace_back("forward", vec3_json(c.forward));
    cam.emplace_back("up", vec3_json(c.up));
    cam.emplace_back("vfov", core::json::Value(clean_number(c.vfov)));
    cam.emplace_back("near", core::json::Value(clean_number(c.near_plane)));
    cam.emplace_back("far", core::json::Value(clean_number(c.far_plane)));
    cam.emplace_back("orthographic", core::json::Value(c.orthographic));
    cam.emplace_back("ortho_size", core::json::Value(clean_number(c.ortho_size)));
    cam.emplace_back("aspect", core::json::Value(clean_number(c.aspect)));
    cam.emplace_back("exposure_ev100", core::json::Value(clean_number(c.exposure_ev100)));
    cam.emplace_back("post_processing", core::json::Value(c.post_processing));
    return core::json::Value(std::move(cam));
}

void camera_from_json(const core::json::Value* cam, CameraPose& out) {
    if (cam == nullptr || cam->type() != core::json::Type::Object) return;
    (void)read_vec3(cam->find("eye"), out.eye);
    (void)read_vec3(cam->find("forward"), out.forward);
    (void)read_vec3(cam->find("up"), out.up);
    if (const auto* f = cam->find("vfov"); f != nullptr && f->is_number()) out.vfov = static_cast<float>(clean_number(f->as_double()));
    if (const auto* f = cam->find("near"); f != nullptr && f->is_number()) out.near_plane = static_cast<float>(clean_number(f->as_double()));
    if (const auto* f = cam->find("far"); f != nullptr && f->is_number()) out.far_plane = static_cast<float>(clean_number(f->as_double()));
    if (const auto* f = cam->find("orthographic"); f != nullptr && f->type() == core::json::Type::Bool) out.orthographic = f->as_bool();
    if (const auto* f = cam->find("ortho_size"); f != nullptr && f->is_number()) out.ortho_size = static_cast<float>(clean_number(f->as_double()));
    if (const auto* f = cam->find("aspect"); f != nullptr && f->is_number()) out.aspect = static_cast<float>(clean_number(f->as_double()));
    if (const auto* f = cam->find("exposure_ev100"); f != nullptr && f->is_number()) out.exposure_ev100 = static_cast<float>(clean_number(f->as_double()));
    if (const auto* f = cam->find("post_processing"); f != nullptr && f->type() == core::json::Type::Bool) out.post_processing = f->as_bool();
}

core::json::Value world_to_json(const WorldInfo& w) {
    core::json::Object world;
    world.emplace_back("scene", core::json::Value(w.scene));
    core::json::Array scenes_arr;
    for (const std::string& s : w.scenes) scenes_arr.emplace_back(s);
    world.emplace_back("scenes", core::json::Value(std::move(scenes_arr)));
    world.emplace_back("streamed_world", core::json::Value(w.streamed_world));
    std::vector<ChunkInfo> sorted_chunks = w.active_chunks;
    std::sort(sorted_chunks.begin(), sorted_chunks.end(), [](const ChunkInfo& x, const ChunkInfo& y) { return x.unit < y.unit; });
    core::json::Array chunks_arr;
    for (const ChunkInfo& c : sorted_chunks) chunks_arr.emplace_back(chunk_to_json(c, true));
    world.emplace_back("active_chunks", core::json::Value(std::move(chunks_arr)));
    if (w.floating_origin_ecef.has_value()) {
        core::json::Array ecef;
        for (double d : *w.floating_origin_ecef) ecef.emplace_back(clean_number(d));
        world.emplace_back("floating_origin_ecef", core::json::Value(std::move(ecef)));
    } else {
        world.emplace_back("floating_origin_ecef", core::json::Value(nullptr));
    }
    return core::json::Value(std::move(world));
}

void world_from_json(const core::json::Value* world, WorldInfo& out) {
    if (world == nullptr || world->type() != core::json::Type::Object) return;
    if (const auto* s = world->find("scene"); s != nullptr && s->type() == core::json::Type::String) out.scene = s->as_string();
    if (const auto* arr = world->find("scenes"); arr != nullptr && arr->type() == core::json::Type::Array) {
        for (const auto& s : arr->as_array()) if (s.type() == core::json::Type::String) out.scenes.push_back(s.as_string());
    }
    if (const auto* sw = world->find("streamed_world"); sw != nullptr && sw->type() == core::json::Type::String) out.streamed_world = sw->as_string();
    if (const auto* ch = world->find("active_chunks"); ch != nullptr && ch->type() == core::json::Type::Array) {
        for (const auto& item : ch->as_array()) {
            ChunkInfo ci;
            if (chunk_from_json(item, ci)) out.active_chunks.push_back(std::move(ci));
        }
    }
    if (const auto* ecef = world->find("floating_origin_ecef"); ecef != nullptr && ecef->type() == core::json::Type::Array && ecef->as_array().size() == 3) {
        std::array<double, 3> pt{};
        bool ok = true;
        for (std::size_t i = 0; i < 3; ++i) {
            if (!ecef->as_array()[i].is_number()) { ok = false; break; }
            pt[i] = clean_number(ecef->as_array()[i].as_double());
        }
        if (ok) out.floating_origin_ecef = pt;
    }
}

core::json::Array pins_to_json_array(std::span<const Pin> pins) {
    core::json::Array arr;
    const std::size_t pcount = std::min(pins.size(), kMaxPins);
    for (std::size_t i = 0; i < pcount; ++i) {
        const Pin& p = pins[i];
        core::json::Object po;
        po.emplace_back("number", core::json::Value(static_cast<std::int64_t>(i + 1)));
        po.emplace_back("position", vec2_json(p.position));
        core::json::Array px;
        px.emplace_back(static_cast<std::int64_t>(p.pixel[0]));
        px.emplace_back(static_cast<std::int64_t>(p.pixel[1]));
        po.emplace_back("pixel", core::json::Value(std::move(px)));
        po.emplace_back("color", core::json::Value(p.color));
        po.emplace_back("note", core::json::Value(p.note));
        po.emplace_back("pick_3d", pick3d_to_json(p.pick_3d));
        po.emplace_back("pick_ui", pickui_to_json(p.pick_ui));
        arr.emplace_back(std::move(po));
    }
    return arr;
}

void pins_from_json_array(const core::json::Value* v, std::vector<Pin>& out) {
    if (v == nullptr || v->type() != core::json::Type::Array) return;
    for (const auto& pv : v->as_array()) {
        if (pv.type() != core::json::Type::Object || out.size() >= kMaxPins) continue;
        Pin p;
        p.number = static_cast<std::uint32_t>(out.size() + 1);
        (void)read_vec2(pv.find("position"), p.position);
        if (const auto* px = pv.find("pixel"); px != nullptr && px->type() == core::json::Type::Array && px->as_array().size() == 2) {
            if (px->as_array()[0].is_number()) p.pixel[0] = static_cast<std::int32_t>(px->as_array()[0].as_int());
            if (px->as_array()[1].is_number()) p.pixel[1] = static_cast<std::int32_t>(px->as_array()[1].as_int());
        }
        if (const auto* c = pv.find("color"); c != nullptr && c->type() == core::json::Type::String) p.color = c->as_string();
        if (const auto* n = pv.find("note"); n != nullptr && n->type() == core::json::Type::String) p.note = n->as_string();
        (void)pick3d_from_json(pv.find("pick_3d"), p.pick_3d);
        (void)pickui_from_json(pv.find("pick_ui"), p.pick_ui);
        out.push_back(std::move(p));
    }
}

bool copy_item_stills(std::string_view annotations_root, std::string_view item_id, const InboxEntry& inbox,
                      ItemEvidence& ev, std::string& error) {
    const std::string rel_dir = "items/" + std::string(item_id) + "/" + inbox.annotation.id;
    const std::string abs_dir = platform::normalize(platform::join(annotations_root, rel_dir));
    if (!platform::confinement_admits_write(abs_dir, error)) return false;
    if (!platform::create_directories(abs_dir)) { error = "cannot create " + abs_dir; return false; }

    auto copy_still = [&](const std::string& src_name, const char* fallback_name, std::string& dst_rel, bool required) -> bool {
        const std::string fname = src_name.empty() ? std::string(fallback_name) : src_name;
        const std::string src_path = platform::join(inbox.package_dir, fname);
        if (platform::is_link(src_path)) { error = "refused symlink still: " + src_path; return false; }
        if (!platform::exists(src_path)) {
            if (required) { error = "missing still: " + src_path; return false; }
            dst_rel.clear();
            return true;
        }
        const std::string dst_path = platform::join(abs_dir, fallback_name);
        if (!copy_file_atomic(src_path, dst_path, error)) return false;
        dst_rel = rel_dir + "/" + fallback_name;
        return true;
    };

    if (!copy_still(inbox.annotation.files.raw, "raw.png", ev.raw, false)) return false;
    if (!copy_still(inbox.annotation.files.annotated, "annotated.png", ev.annotated, false)) return false;
    if (!inbox.annotation.files.after.empty()) {
        if (!copy_still(inbox.annotation.files.after, "after.png", ev.after, false)) return false;
    } else {
        ev.after.clear();
    }
    // Videos and recorded figures are never copied under annotations/items/; record their inbox names only.
    ev.animation = inbox.annotation.files.animation.empty() ? std::string{} : ("inbox/" + inbox.annotation.id + "/" + inbox.annotation.files.animation);
    ev.clip = inbox.annotation.files.clip.empty() ? std::string{} : ("inbox/" + inbox.annotation.id + "/" + inbox.annotation.files.clip);
    return true;
}

ItemEvidence build_evidence(const Annotation& a) {
    ItemEvidence ev;
    ev.annotation_id = a.id;
    ev.category = a.category;
    ev.summary = a.summary;
    ev.image = a.image;
    ev.camera = a.camera;
    ev.world = a.world;
    ev.environment = a.environment;
    ev.pins = a.pins;
    ev.strokes = a.strokes;
    return ev;
}

}  // namespace

bool valid_item_status(std::string_view status) noexcept {
    return status == "open" || status == "resolved";
}

bool valid_external_id(std::string_view external_id) noexcept {
    if (external_id.size() > 128 || !core::valid_utf8(external_id)) return false;
    for (char ch : external_id) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

std::vector<std::string> tokenize_note_text(std::string_view text) {
    std::vector<std::string> tokens;
    std::string cur;
    auto flush = [&] {
        if (cur.size() >= 2 && !is_stop_word(cur)) tokens.push_back(cur);
        cur.clear();
    };
    for (char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') cur.push_back(static_cast<char>(c - 'A' + 'a'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') cur.push_back(static_cast<char>(c));
        else flush();
    }
    flush();
    std::sort(tokens.begin(), tokens.end());
    tokens.erase(std::unique(tokens.begin(), tokens.end()), tokens.end());
    return tokens;
}

void recompute_anchors(Item& item) {
    ItemAnchors a;
    auto ingest_pick3d = [&](const std::optional<Pick3D>& p3) {
        if (!p3.has_value() || !p3->hit) return;
        if (!p3->entity_stable_id.empty()) a.entity_stable_ids.push_back(p3->entity_stable_id);
        if (!p3->asset_path.empty()) a.asset_paths.push_back(p3->asset_path);
        if (!p3->material_path.empty()) a.material_paths.push_back(p3->material_path);
        if (!p3->shader_graph.empty()) a.shader_graphs.push_back(p3->shader_graph);
        if (p3->chunk.has_value() && (!p3->chunk->name.empty() || p3->chunk->cx.has_value()))
            a.chunks.push_back(ItemChunkAnchor{p3->chunk->name, p3->chunk->cx, p3->chunk->cz});
        a.world_points.push_back({clean_number(p3->world_pos[0]), clean_number(p3->world_pos[1]), clean_number(p3->world_pos[2])});
    };
    auto ingest_pickui = [&](const std::optional<PickUI>& pu) {
        if (!pu.has_value() || !pu->hit) return;
        if (!pu->selector.empty()) a.ui_selectors.push_back(pu->selector);
        if (!pu->loc_term.empty()) a.ui_loc_terms.push_back(pu->loc_term);
    };
    auto ingest_text = [&](std::string_view text) {
        const std::vector<std::string> toks = tokenize_note_text(text);
        a.tokens.insert(a.tokens.end(), toks.begin(), toks.end());
    };

    ingest_text(item.title);
    for (const ItemEvidence& ev : item.evidence) {
        ingest_text(ev.summary);
        for (const Pin& p : ev.pins) {
            ingest_text(p.note);
            ingest_pick3d(p.pick_3d);
            ingest_pickui(p.pick_ui);
        }
        for (const Stroke& s : ev.strokes) {
            ingest_text(s.note);
            if (s.kind == "arrow") {
                ingest_pick3d(s.pick_3d);
                ingest_pickui(s.pick_ui);
            }
        }
    }

    auto dedup_sort = [](std::vector<std::string>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    dedup_sort(a.entity_stable_ids);
    dedup_sort(a.asset_paths);
    dedup_sort(a.material_paths);
    dedup_sort(a.shader_graphs);
    dedup_sort(a.ui_selectors);
    dedup_sort(a.ui_loc_terms);
    dedup_sort(a.tokens);
    if (a.tokens.size() > 128) a.tokens.resize(128);

    std::sort(a.chunks.begin(), a.chunks.end(), [](const ItemChunkAnchor& x, const ItemChunkAnchor& y) {
        if (x.name != y.name) return x.name < y.name;
        if (x.cx != y.cx) return x.cx < y.cx;
        return x.cz < y.cz;
    });
    a.chunks.erase(std::unique(a.chunks.begin(), a.chunks.end(), [](const ItemChunkAnchor& x, const ItemChunkAnchor& y) {
        return x.name == y.name && x.cx == y.cx && x.cz == y.cz;
    }), a.chunks.end());

    std::sort(a.world_points.begin(), a.world_points.end());
    a.world_points.erase(std::unique(a.world_points.begin(), a.world_points.end()), a.world_points.end());
    if (a.world_points.size() > 32) a.world_points.resize(32);

    item.anchors = std::move(a);
}

std::string derive_item_id(std::string_view initial_annotation_id, std::string_view title,
                           std::string_view category, const ItemAnchors& anchors) {
    std::string primary;
    if (!anchors.entity_stable_ids.empty()) primary = anchors.entity_stable_ids.front();
    else if (!anchors.ui_selectors.empty()) primary = anchors.ui_selectors.front();
    else if (!anchors.asset_paths.empty()) primary = anchors.asset_paths.front();
    const std::string payload = std::string(initial_annotation_id) + "\n" + std::string(title) + "\n" + std::string(category) + "\n" + primary;
    const std::string hex = core::sha256(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size())).hex();
    return "item-" + hex.substr(0, 12);
}

std::string choose_unused_item_id(std::string_view annotations_root, std::string_view base_id) {
    const std::string items_dir = platform::join(annotations_root, "items");
    auto exists_item = [&](const std::string& id) {
        const std::string p = platform::join(items_dir, id + ".json");
        return platform::exists(p) || platform::is_link(p);
    };
    std::string candidate(base_id);
    if (!exists_item(candidate)) return candidate;
    for (int suffix = 2; suffix <= 9999; ++suffix) {
        std::string next = std::string(base_id) + "-" + std::to_string(suffix);
        if (next.size() <= 64 && !exists_item(next)) return next;
    }
    return candidate;
}

core::json::Value to_json(const Item& item) {
    core::json::Object root;
    root.emplace_back("format", core::json::Value("jage-annotation-item"));
    root.emplace_back("version", core::json::Value(static_cast<std::int64_t>(kFormatVersion)));
    root.emplace_back("id", core::json::Value(item.id));
    root.emplace_back("status", core::json::Value(item.status));
    root.emplace_back("title", core::json::Value(item.title));
    root.emplace_back("category", core::json::Value(item.category));
    root.emplace_back("external_id", core::json::Value(item.external_id));
    root.emplace_back("created_utc", core::json::Value(item.created_utc));
    root.emplace_back("updated_utc", core::json::Value(item.updated_utc));
    root.emplace_back("resolved_utc", core::json::Value(item.resolved_utc));
    root.emplace_back("resolution", core::json::Value(item.resolution));
    root.emplace_back("primary_annotation_id", core::json::Value(item.primary_annotation_id));

    core::json::Array anns;
    for (const std::string& id : item.annotations) anns.emplace_back(id);
    root.emplace_back("annotations", core::json::Value(std::move(anns)));

    core::json::Array ev_arr;
    for (const ItemEvidence& ev : item.evidence) {
        core::json::Object o;
        o.emplace_back("annotation_id", core::json::Value(ev.annotation_id));
        o.emplace_back("category", core::json::Value(ev.category));
        o.emplace_back("summary", core::json::Value(ev.summary));
        o.emplace_back("raw", core::json::Value(ev.raw));
        o.emplace_back("annotated", core::json::Value(ev.annotated));
        o.emplace_back("after", core::json::Value(ev.after));
        o.emplace_back("clip", core::json::Value(ev.clip));
        if (!ev.animation.empty()) o.emplace_back("animation", core::json::Value(ev.animation));
        core::json::Object img;
        img.emplace_back("width", core::json::Value(static_cast<std::int64_t>(ev.image.width)));
        img.emplace_back("height", core::json::Value(static_cast<std::int64_t>(ev.image.height)));
        img.emplace_back("raw_sha256", core::json::Value(ev.image.raw_sha256));
        img.emplace_back("annotated_sha256", core::json::Value(ev.image.annotated_sha256));
        o.emplace_back("image", core::json::Value(std::move(img)));
        o.emplace_back("camera", camera_to_json(ev.camera));
        o.emplace_back("world", world_to_json(ev.world));
        core::json::Object env;
        env.emplace_back("profile", core::json::Value(ev.environment.profile));
        env.emplace_back("quality_tier", core::json::Value(ev.environment.quality_tier));
        env.emplace_back("engine_commit", core::json::Value(ev.environment.engine_commit));
        env.emplace_back("project_commit", core::json::Value(ev.environment.project_commit));
        if (ev.environment.project_dirty) env.emplace_back("project_dirty", core::json::Value(*ev.environment.project_dirty));
        o.emplace_back("environment", core::json::Value(std::move(env)));
        o.emplace_back("pins", core::json::Value(pins_to_json_array(ev.pins)));
        if (std::any_of(ev.strokes.begin(), ev.strokes.end(), [](const Stroke& stroke) { return !stroke.note.empty(); }))
            o.emplace_back("strokes", stroke_array(ev.strokes));
        ev_arr.emplace_back(std::move(o));
    }
    root.emplace_back("evidence", core::json::Value(std::move(ev_arr)));

    auto str_arr = [](const std::vector<std::string>& v) {
        core::json::Array arr;
        for (const std::string& s : v) arr.emplace_back(s);
        return core::json::Value(std::move(arr));
    };
    core::json::Object anchors;
    anchors.emplace_back("entity_stable_ids", str_arr(item.anchors.entity_stable_ids));
    anchors.emplace_back("asset_paths", str_arr(item.anchors.asset_paths));
    anchors.emplace_back("material_paths", str_arr(item.anchors.material_paths));
    anchors.emplace_back("shader_graphs", str_arr(item.anchors.shader_graphs));
    core::json::Array chunks;
    for (const ItemChunkAnchor& ch : item.anchors.chunks) {
        core::json::Object co;
        co.emplace_back("name", core::json::Value(ch.name));
        co.emplace_back("cx", ch.cx.has_value() ? core::json::Value(static_cast<std::int64_t>(*ch.cx)) : core::json::Value(nullptr));
        co.emplace_back("cz", ch.cz.has_value() ? core::json::Value(static_cast<std::int64_t>(*ch.cz)) : core::json::Value(nullptr));
        chunks.emplace_back(std::move(co));
    }
    anchors.emplace_back("chunks", core::json::Value(std::move(chunks)));
    core::json::Array pts;
    for (const auto& pt : item.anchors.world_points) {
        core::json::Array p;
        p.emplace_back(clean_number(pt[0]));
        p.emplace_back(clean_number(pt[1]));
        p.emplace_back(clean_number(pt[2]));
        pts.emplace_back(std::move(p));
    }
    anchors.emplace_back("world_points", core::json::Value(std::move(pts)));
    anchors.emplace_back("ui_selectors", str_arr(item.anchors.ui_selectors));
    anchors.emplace_back("ui_loc_terms", str_arr(item.anchors.ui_loc_terms));
    anchors.emplace_back("tokens", str_arr(item.anchors.tokens));
    root.emplace_back("anchors", core::json::Value(std::move(anchors)));
    return core::json::Value(std::move(root));
}

bool from_json(const core::json::Value& v, Item& out, std::string& error) {
    out = {};
    if (v.type() != core::json::Type::Object) { error = "item must be a JSON object"; return false; }
    const auto* fmt = v.find("format");
    if (fmt == nullptr || fmt->type() != core::json::Type::String || fmt->as_string() != "jage-annotation-item") {
        error = "format must be jage-annotation-item";
        return false;
    }
    const auto* ver = v.find("version");
    if (ver == nullptr || !ver->is_number() || ver->as_int() != static_cast<std::int64_t>(kFormatVersion)) {
        error = "unsupported item version";
        return false;
    }
    auto str = [&](const char* k, std::string& dst) {
        if (const auto* f = v.find(k); f != nullptr && f->type() == core::json::Type::String) { dst = f->as_string(); return true; }
        return false;
    };
    if (!str("id", out.id) || !valid_id(out.id)) { error = "invalid item id"; return false; }
    if (!str("status", out.status) || !valid_item_status(out.status)) { error = "invalid item status"; return false; }
    (void)str("title", out.title);
    if (!valid_text_field(out.title)) { error = "invalid item title"; return false; }
    if (!str("category", out.category) || !valid_category(out.category)) { error = "invalid item category"; return false; }
    (void)str("external_id", out.external_id);
    if (!valid_external_id(out.external_id)) { error = "invalid external_id"; return false; }
    (void)str("created_utc", out.created_utc);
    (void)str("updated_utc", out.updated_utc);
    (void)str("resolved_utc", out.resolved_utc);
    (void)str("resolution", out.resolution);
    (void)str("primary_annotation_id", out.primary_annotation_id);
    if (const auto* anns = v.find("annotations"); anns != nullptr && anns->type() == core::json::Type::Array) {
        for (const auto& a : anns->as_array()) if (a.type() == core::json::Type::String) out.annotations.push_back(a.as_string());
    }
    if (const auto* evs = v.find("evidence"); evs != nullptr && evs->type() == core::json::Type::Array) {
        for (const auto& e : evs->as_array()) {
            if (e.type() != core::json::Type::Object) continue;
            ItemEvidence ev;
            auto estr = [&](const char* k, std::string& dst) {
                if (const auto* f = e.find(k); f != nullptr && f->type() == core::json::Type::String) dst = f->as_string();
            };
            estr("annotation_id", ev.annotation_id);
            estr("category", ev.category);
            estr("summary", ev.summary);
            estr("raw", ev.raw);
            estr("annotated", ev.annotated);
            estr("after", ev.after);
            estr("clip", ev.clip);
            estr("animation", ev.animation);
            if (!stays_below_relative(ev.raw) || !stays_below_relative(ev.annotated) || !stays_below_relative(ev.after) || !stays_below_relative(ev.clip) || !stays_below_relative(ev.animation)) {
                error = "unsafe relative path in item evidence";
                return false;
            }
            if (const auto* img = e.find("image"); img != nullptr && img->type() == core::json::Type::Object) {
                if (const auto* w = img->find("width"); w != nullptr && w->is_number()) ev.image.width = static_cast<std::uint32_t>(std::max<std::int64_t>(0, w->as_int()));
                if (const auto* h = img->find("height"); h != nullptr && h->is_number()) ev.image.height = static_cast<std::uint32_t>(std::max<std::int64_t>(0, h->as_int()));
                if (const auto* r = img->find("raw_sha256"); r != nullptr && r->type() == core::json::Type::String) ev.image.raw_sha256 = r->as_string();
                if (const auto* a = img->find("annotated_sha256"); a != nullptr && a->type() == core::json::Type::String) ev.image.annotated_sha256 = a->as_string();
            }
            camera_from_json(e.find("camera"), ev.camera);
            world_from_json(e.find("world"), ev.world);
            if (const auto* env = e.find("environment"); env != nullptr && env->type() == core::json::Type::Object) {
                auto nv = [&](const char* k, std::string& dst) {
                    if (const auto* f = env->find(k); f != nullptr && f->type() == core::json::Type::String) dst = f->as_string();
                };
                nv("profile", ev.environment.profile);
                nv("quality_tier", ev.environment.quality_tier);
                nv("engine_commit", ev.environment.engine_commit);
                nv("project_commit", ev.environment.project_commit);
                if (const auto* dirty = env->find("project_dirty"); dirty && dirty->type() == core::json::Type::Bool) ev.environment.project_dirty = dirty->as_bool();
            }
            pins_from_json_array(e.find("pins"), ev.pins);
            if (!read_strokes(e, ev.strokes, error)) return false;
            out.evidence.push_back(std::move(ev));
        }
    }
    if (const auto* anc = v.find("anchors"); anc != nullptr && anc->type() == core::json::Type::Object) {
        auto read_str_arr = [&](const char* k, std::vector<std::string>& dst) {
            if (const auto* arr = anc->find(k); arr != nullptr && arr->type() == core::json::Type::Array)
                for (const auto& s : arr->as_array()) if (s.type() == core::json::Type::String) dst.push_back(s.as_string());
        };
        read_str_arr("entity_stable_ids", out.anchors.entity_stable_ids);
        read_str_arr("asset_paths", out.anchors.asset_paths);
        read_str_arr("material_paths", out.anchors.material_paths);
        read_str_arr("shader_graphs", out.anchors.shader_graphs);
        read_str_arr("ui_selectors", out.anchors.ui_selectors);
        read_str_arr("ui_loc_terms", out.anchors.ui_loc_terms);
        read_str_arr("tokens", out.anchors.tokens);
        if (const auto* chs = anc->find("chunks"); chs != nullptr && chs->type() == core::json::Type::Array) {
            for (const auto& c : chs->as_array()) {
                if (c.type() != core::json::Type::Object) continue;
                ItemChunkAnchor a;
                if (const auto* n = c.find("name"); n != nullptr && n->type() == core::json::Type::String) a.name = n->as_string();
                if (const auto* x = c.find("cx"); x != nullptr && x->is_number()) a.cx = static_cast<std::int32_t>(x->as_int());
                if (const auto* z = c.find("cz"); z != nullptr && z->is_number()) a.cz = static_cast<std::int32_t>(z->as_int());
                out.anchors.chunks.push_back(std::move(a));
            }
        }
        if (const auto* pts = anc->find("world_points"); pts != nullptr && pts->type() == core::json::Type::Array) {
            for (const auto& p : pts->as_array()) {
                if (p.type() != core::json::Type::Array || p.as_array().size() != 3) continue;
                out.anchors.world_points.push_back({clean_number(p.as_array()[0].as_double()), clean_number(p.as_array()[1].as_double()), clean_number(p.as_array()[2].as_double())});
            }
        }
    } else {
        recompute_anchors(out);
    }
    return true;
}

bool read_item(std::string_view annotations_root, std::string_view item_id, Item& out, std::string& error) {
    if (!valid_id(item_id)) { error = "invalid item id: " + std::string(item_id); return false; }
    const std::string path = platform::join(platform::join(annotations_root, "items"), std::string(item_id) + ".json");
    if (platform::is_link(path)) { error = "item file is a symlink"; return false; }
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read " + path; return false; }
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) { error = path + ": " + perr.message; return false; }
    return from_json(v, out, error);
}

bool write_item(std::string_view annotations_root, const Item& item, std::string& error) {
    if (!valid_id(item.id)) { error = "invalid item id: " + item.id; return false; }
    const std::string items_dir = platform::join(annotations_root, "items");
    if (!platform::create_directories(items_dir)) { error = "cannot create " + items_dir; return false; }
    const std::string path = platform::join(items_dir, item.id + ".json");
    if (!platform::write_text(path, core::json::write(to_json(item)) + "\n")) { error = "cannot write " + path; return false; }
    return true;
}

std::vector<Item> list_items(std::string_view project_folder, std::string_view status_filter, std::string_view category_filter) {
    std::vector<Item> out;
    const std::string root = project_root(project_folder);
    const std::string items_dir = platform::join(root, "items");
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(items_dir, entries)) return out;
    for (const platform::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".json")) continue;
        const std::string id = e.name.substr(0, e.name.size() - 5);
        if (!valid_id(id)) continue;
        Item item;
        std::string err;
        if (!read_item(root, id, item, err)) continue;
        if (!status_filter.empty() && status_filter != "all" && item.status != status_filter) continue;
        if (!category_filter.empty() && item.category != category_filter) continue;
        out.push_back(std::move(item));
    }
    std::sort(out.begin(), out.end(), [](const Item& a, const Item& b) {
        if (a.updated_utc != b.updated_utc) return a.updated_utc > b.updated_utc;
        return a.id < b.id;
    });
    return out;
}

bool find_inbox_package(std::string_view project_folder, std::string_view annotation_id, InboxEntry& out, std::string& error) {
    if (!valid_id(annotation_id)) { error = "invalid annotation id: " + std::string(annotation_id); return false; }
    const std::string proj_root = project_root(project_folder);
    const std::string proj_pkg = platform::join(platform::join(proj_root, "inbox"), annotation_id);
    if (!platform::is_link(proj_pkg) && platform::is_directory(proj_pkg)) {
        Annotation a;
        if (read_annotation(proj_pkg, a, error)) {
            out = InboxEntry{"project", proj_root, proj_pkg, std::move(a)};
            return true;
        }
    }
    std::string refused;
    const std::string pkg_root = packaged_root_for_project(project_folder, &refused);
    if (!pkg_root.empty() && pkg_root != proj_root) {
        const std::string pkg_dir = platform::join(platform::join(pkg_root, "inbox"), annotation_id);
        if (!platform::is_link(pkg_dir) && platform::is_directory(pkg_dir)) {
            Annotation a;
            if (read_annotation(pkg_dir, a, error)) {
                out = InboxEntry{"packaged", pkg_root, pkg_dir, std::move(a)};
                return true;
            }
        }
    }
    error = "annotation not found: " + std::string(annotation_id) + (refused.empty() ? std::string() : "; " + refused);
    return false;
}

namespace {
// before the first write of a command that marks the package and writes the item
bool admits_item_write(std::string_view annotations_root, const InboxEntry& inbox, std::string& error) {
    return platform::confinement_admits_write(platform::join(annotations_root, "items"), error) && platform::confinement_admits_write(inbox.package_dir, error);
}
}  // namespace

bool promote_annotation(std::string_view project_folder, std::string_view annotation_id, std::string_view title,
                        std::string_view external_id, std::string_view explicit_item_id, std::string_view utc,
                        Item& out, std::string& error) {
    if (!valid_external_id(external_id)) { error = "invalid external_id"; return false; }
    InboxEntry inbox;
    if (!find_inbox_package(project_folder, annotation_id, inbox, error)) return false;
    const std::string root = project_root(project_folder);
    if (!admits_item_write(root, inbox, error)) return false;

    Item item;
    item.status = "open";
    item.title = title.empty() ? (inbox.annotation.summary.empty() ? inbox.annotation.id : inbox.annotation.summary) : std::string(title);
    if (!valid_text_field(item.title)) { error = "invalid title"; return false; }
    item.category = inbox.annotation.category;
    item.external_id = std::string(external_id);
    item.created_utc = std::string(utc);
    item.updated_utc = std::string(utc);
    item.primary_annotation_id = inbox.annotation.id;
    item.annotations.push_back(inbox.annotation.id);
    item.evidence.push_back(build_evidence(inbox.annotation));
    recompute_anchors(item);

    if (explicit_item_id.empty()) {
        item.id = choose_unused_item_id(root, derive_item_id(inbox.annotation.id, item.title, item.category, item.anchors));
    } else {
        if (!valid_id(explicit_item_id)) { error = "invalid item id: " + std::string(explicit_item_id); return false; }
        item.id = choose_unused_item_id(root, explicit_item_id);
    }

    if (!copy_item_stills(root, item.id, inbox, item.evidence.front(), error)) return false;
    if (!write_item(root, item, error)) return false;

    inbox.annotation.status = "promoted";
    inbox.annotation.item_id = item.id;
    if (!rewrite_annotation_json(inbox.package_dir, inbox.annotation, error)) return false;
    out = std::move(item);
    return true;
}

bool attach_annotation(std::string_view project_folder, std::string_view annotation_id, std::string_view item_id,
                       std::string_view utc, Item& out, std::string& error) {
    InboxEntry inbox;
    if (!find_inbox_package(project_folder, annotation_id, inbox, error)) return false;
    const std::string root = project_root(project_folder);
    if (!admits_item_write(root, inbox, error)) return false;
    Item item;
    if (!read_item(root, item_id, item, error)) return false;

    ItemEvidence ev = build_evidence(inbox.annotation);
    if (!copy_item_stills(root, item.id, inbox, ev, error)) return false;

    bool replaced = false;
    for (ItemEvidence& existing : item.evidence) {
        if (existing.annotation_id == ev.annotation_id) { existing = ev; replaced = true; break; }
    }
    if (!replaced) item.evidence.push_back(std::move(ev));
    if (std::find(item.annotations.begin(), item.annotations.end(), inbox.annotation.id) == item.annotations.end())
        item.annotations.push_back(inbox.annotation.id);
    if (item.primary_annotation_id.empty()) item.primary_annotation_id = inbox.annotation.id;
    item.updated_utc = std::string(utc);
    recompute_anchors(item);
    if (!write_item(root, item, error)) return false;

    inbox.annotation.status = "attached";
    inbox.annotation.item_id = item.id;
    if (!rewrite_annotation_json(inbox.package_dir, inbox.annotation, error)) return false;
    out = std::move(item);
    return true;
}

bool resolve_item(std::string_view project_folder, std::string_view item_id, bool reopen, std::string_view note,
                  std::optional<std::string_view> external_id, std::string_view utc, Item& out, std::string& error) {
    if (!valid_text_field(note)) { error = "invalid resolution note"; return false; }
    if (external_id.has_value() && !valid_external_id(*external_id)) { error = "invalid external_id"; return false; }
    const std::string root = project_root(project_folder);
    if (!platform::confinement_admits_write(platform::join(root, "items"), error)) return false;
    Item item;
    if (!read_item(root, item_id, item, error)) return false;
    item.status = reopen ? "open" : "resolved";
    item.updated_utc = std::string(utc);
    if (reopen) {
        item.resolved_utc.clear();
        if (!note.empty()) item.resolution = std::string(note);
    } else {
        item.resolved_utc = std::string(utc);
        item.resolution = std::string(note);
    }
    if (external_id.has_value()) item.external_id = std::string(*external_id);
    if (!write_item(root, item, error)) return false;
    out = std::move(item);
    return true;
}

}  // namespace jage::player::annotate
