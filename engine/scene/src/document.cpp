#include "jage/scene/document.hpp"
#include "jage/scene/validation.hpp"

#include <memory>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "jage/core/file_format.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/load_room.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "filed_text.hpp"

static_assert(jage::core::format_version("jage-scene") == jage::scene::kSceneFormatVersion, "core/file_format.hpp names the version this file reads and writes");

namespace jage::scene {
namespace {
bool write_object(const std::string& file, const std::string& text, bool durable) {
    if (durable) return platform::write_text(file, text);
    bool exists = false;
    if (platform::create_exclusive(file, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), &exists, false)) return true;
    return exists && platform::write_text(file, text);
}
// The first component below an object, or singleton of a scene file, that is newer than its type here; empty when every one is known.
std::string newer_component(const core::json::Value& entity) {
    if (entity.type() != core::json::Type::Object) return {};
    // an object's components, and the singletons of a scene file
    for (const char* member : {"components", "singletons"})
        if (const core::json::Value* comps = entity.find(member); comps != nullptr && comps->type() == core::json::Type::Object)
            for (const auto& [type, value] : comps->as_object()) {
                const core::json::Value* v = value.type() == core::json::Type::Object ? value.find("$v") : nullptr;
                const schema::Type* st = v != nullptr && v->is_number() ? schema::find_type(type) : nullptr;
                if (st != nullptr && v->as_int() > static_cast<std::int64_t>(st->version)) return core::newer_format_text("component " + type, v->as_int(), static_cast<std::int64_t>(st->version));
            }
    if (const core::json::Value* children = entity.find("children"); children != nullptr && children->type() == core::json::Type::Array)
        for (const core::json::Value& c : children->as_array()) if (std::string found = newer_component(c); !found.empty()) return found;
    return {};
}
// Why the file at `file` may not be replaced or removed by a save; `text` is what stands there.
bool newer_on_disk(const std::string& file, const std::string& text, std::vector<Issue>& issues) {
    std::string why;
    if (!core::newer_file(file, text, why) && text.find("\"$v\"") != std::string::npos) {
        core::json::Value v;
        core::json::ParseError err;
        const schema::ReadScope read("scene");
        if (core::json::parse(text, v, err)) why = newer_component(v);
    }
    if (why.empty()) return false;
    issues.push_back(of_newer_engine(Issue{file, "", "", "", "", why + "; nothing of the document is saved"}));
    return true;
}
// An object file's stem from scene.json or a listing: one plain name, never a path.
bool plain_stem(std::string_view stem) {
    if (stem.empty() || stem == "." || stem == ".." || stem.find_first_of("/\\") != std::string_view::npos) return false;
    std::string folded, error;
    return platform::fold_relative(stem, folded, error);
}
constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
std::map<std::uint32_t, std::vector<FormatMigration>>& migrations() { static auto* m = new std::map<std::uint32_t, std::vector<FormatMigration>>(); return *m; }
}  // namespace

std::string LocalId::str() const {
    char buf[7];
    std::uint32_t v = value;
    for (int i = 5; i >= 0; --i) { buf[i] = kAlphabet[v & 31]; v >>= 5; }
    buf[6] = 0;
    return buf;
}
LocalId LocalId::parse(std::string_view s) noexcept {
    if (s.size() != 6) return {};
    std::uint32_t v = 0;
    for (const char c : s) {
        const char* p = std::strchr(kAlphabet, c);
        if (p == nullptr || c == 0) return {};
        v = (v << 5) | static_cast<std::uint32_t>(p - kAlphabet);
    }
    return LocalId{v};
}

std::uint64_t random_stable_id() noexcept {
    static thread_local std::mt19937_64 rng{static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^ std::random_device{}()};
    std::uint64_t v = 0;
    while (v < kFirstStableRef) v = rng();
    return v;
}

bool parse_stable_ref(std::string_view text, std::uint64_t& id) noexcept {
    if (text.size() != 16) return false;
    std::uint64_t v = 0;
    for (const char c : text) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return false;
        v = (v << 4) | static_cast<std::uint64_t>(d);
    }
    if (v < kFirstStableRef) return false;
    id = v;
    return true;
}

std::string stable_ref_text(std::uint64_t id) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(id));
    return buf;
}

std::string_view kind_name(DocumentKind kind) noexcept {
    switch (kind) {
        case DocumentKind::Prefab: return "prefab";
        case DocumentKind::World: return "world";
        case DocumentKind::Chunk: return "chunk";
        case DocumentKind::Scene: break;
    }
    return "scene";
}

namespace {
// one token of a key pattern: {x}, {z}, {x:0N}, {z:0N}; returns the characters it spans, 0 when it is none
std::size_t key_token(std::string_view p, std::size_t i, char& axis, int& width) {
    if (p.size() < i + 3 || p[i] != '{' || (p[i + 1] != 'x' && p[i + 1] != 'z')) return 0;
    axis = p[i + 1];
    width = 0;
    if (p[i + 2] == '}') return 3;
    if (p.size() < i + 6 || p[i + 2] != ':' || p[i + 3] != '0' || p[i + 4] < '1' || p[i + 4] > '9' || p[i + 5] != '}') return 0;
    width = p[i + 4] - '0';
    return 6;
}
}  // namespace

std::string WorldGrid::key_of(std::uint32_t x, std::uint32_t z) const {
    std::string out;
    for (std::size_t i = 0; i < key.size();) {
        char axis = 0;
        int width = 0;
        if (const std::size_t n = key_token(key, i, axis, width); n != 0) {
            char buf[16];
            std::snprintf(buf, sizeof buf, "%0*u", width, axis == 'x' ? x : z);
            out += buf;
            i += n;
        } else {
            out += key[i++];
        }
    }
    return out;
}

bool WorldGrid::parse_key(std::string_view name, std::uint32_t& x, std::uint32_t& z) const {
    bool has_x = false, has_z = false;
    std::size_t at = 0;
    for (std::size_t i = 0; i < key.size();) {
        char axis = 0;
        int width = 0;
        if (const std::size_t n = key_token(key, i, axis, width); n != 0) {
            std::size_t end = at;
            while (end < name.size() && name[end] >= '0' && name[end] <= '9' && end - at < 9) ++end;
            std::uint32_t v = 0;
            if (end == at || std::from_chars(name.data() + at, name.data() + end, v).ec != std::errc{}) return false;
            (axis == 'x' ? x : z) = v;
            (axis == 'x' ? has_x : has_z) = true;
            at = end;
            i += n;
        } else {
            if (at >= name.size() || name[at] != key[i]) return false;
            ++at;
            ++i;
        }
    }
    return has_x && has_z && at == name.size() && x < count_x && z < count_z && key_of(x, z) == name;
}

bool WorldGrid::valid(std::string& error) const {
    if (!(cell > 0) || !(cell < 1e9)) { error = "the cell size is a positive number of metres"; return false; }
    if (!(origin_x > -1e12 && origin_x < 1e12) || !(origin_z > -1e12 && origin_z < 1e12)) { error = "the origin is a finite position"; return false; }
    if (count_x == 0 || count_z == 0 || count_x > kMaxGridCount || count_z > kMaxGridCount) { error = "the grid counts are 1 to " + std::to_string(kMaxGridCount) + " cells per axis"; return false; }
    bool has_x = false, has_z = false;
    for (std::size_t i = 0; i < key.size();) {
        char axis = 0;
        int width = 0;
        if (const std::size_t n = key_token(key, i, axis, width); n != 0) { (axis == 'x' ? has_x : has_z) = true; i += n; continue; }
        const char c = key[i++];
        if (c == '/' || c == '\\' || c == '{' || c == '}' || c == '.' || static_cast<unsigned char>(c) < 0x20) { error = "the key pattern holds a character a directory name cannot: " + key; return false; }
    }
    if (!has_x || !has_z) { error = "the key pattern names {x} and {z}: " + key; return false; }
    return true;
}

namespace {
// the files directory_digest reads, sorted, each with its listed size and time
void digest_files(std::string_view directory, const platform::ResolvedRoot* root, std::vector<std::pair<std::string, platform::FileInfo>>& files) {
    struct Folder {
        std::string path;
        std::vector<std::string> above;  // resolved paths of this folder and the ones it was reached through, against link cycles
    };
    // one spelling on every system: forward slashes, so a joined plain folder and a resolved link compare alike
    const auto resolved = [](std::string_view path) { const std::string r = platform::resolved_path(path); return r.empty() ? r : platform::normalize(r); };
    std::vector<Folder> stack{Folder{std::string(directory), {}}};
    const std::string self = root != nullptr ? resolved(directory) : std::string();
    if (root != nullptr) stack.back().above.push_back(self);
    std::size_t links = 0;
    bool capped = false;
    while (!stack.empty()) {
        const Folder d = std::move(stack.back());
        stack.pop_back();
        std::vector<platform::FileInfo> list;
        if (!platform::list_directory(d.path, list)) continue;
        for (const platform::FileInfo& f : list) {
            std::string p = platform::join(d.path, f.name);
            // a listed link counts under its listed name when the root accepts it; refused or without a root it is left out
            if (std::string checked, why; f.link && (root == nullptr || !root->below(d.path, f.name, checked, why))) continue;
            if (!f.directory) { files.emplace_back(std::move(p), f); continue; }
            Folder next{std::move(p), {}};
            if (root != nullptr) {
                // only a link is resolved on disk; a plain folder's resolved path is its parent's plus its name
                std::string at = f.link ? resolved(next.path) : d.above.empty() || d.above.back().empty() ? std::string() : platform::join(d.above.back(), f.name);
                if (f.link) {
                    // a link to the digested folder or above it (the project root included), or back up its own chain, is left out
                    if (at.empty() || self.empty() || platform::detail::root_contains(self, at) || std::find(d.above.begin(), d.above.end(), at) != d.above.end()) continue;
                    if (links == kMaxDigestLinks) {
                        if (!capped) core::emit(core::Severity::Warning, "scene", "folder " + std::string(directory) + ": more than " + std::to_string(kMaxDigestLinks) + " folder links below it; the rest are left out of its digest");
                        capped = true;
                        continue;
                    }
                    ++links;
                }
                next.above = d.above;
                next.above.push_back(std::move(at));
            }
            stack.push_back(std::move(next));
        }
    }
    std::sort(files.begin(), files.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
}
}  // namespace

core::Sha256 directory_digest(std::string_view directory, const platform::ResolvedRoot* root, FolderTexts* read) {
    std::vector<std::pair<std::string, platform::FileInfo>> files;
    digest_files(directory, root, files);
    core::Sha256Stream h;
    for (const auto& [f, info] : files) {
        std::vector<std::uint8_t> b;
        if (!platform::read_file(f, b)) continue;
        h.update(std::string_view(f).substr(directory.size()));
        h.update(b);
        if (read != nullptr && !info.link && platform::extension(f) == ".json") read->files.emplace(f, std::string(reinterpret_cast<const char*>(b.data()), b.size()));
    }
    return h.finish();
}

core::Sha256 directory_stamps(std::string_view directory, const platform::ResolvedRoot* root, std::int64_t& newest_ns) {
    std::vector<std::pair<std::string, platform::FileInfo>> files;
    digest_files(directory, root, files);
    core::Sha256Stream h;
    newest_ns = 0;
    for (const auto& [f, info] : files) {
        h.update(std::string_view(f).substr(directory.size()));
        const std::uint64_t stamp[3] = {info.size, static_cast<std::uint64_t>(info.modified_ns), static_cast<std::uint64_t>(info.changed_ns)};
        h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(stamp), sizeof stamp));
        // a linked file's listed time is the link's own: it never settles
        newest_ns = info.link ? std::numeric_limits<std::int64_t>::max() : std::max(newest_ns, info.modified_ns);
    }
    return h.finish();
}

void register_format_migration(std::uint32_t from, FormatMigration fn) { migrations()[from].push_back(fn); }

std::string Issue::text() const {
    std::string s = file;
    if (!entity.empty()) s += " entity " + entity;
    if (!component.empty()) s += " component " + component;
    if (!field.empty()) s += " field " + field;
    if (!expected.empty()) s += " expected " + expected;
    return s + ": " + message;
}

std::vector<std::string> take_unknown_components(std::vector<Issue>& issues) {
    std::map<std::string, std::pair<const Issue*, std::size_t>> types;
    for (const Issue& i : issues) if (i.unknown_type) ++types.try_emplace(i.component, &i, 0).first->second.second;
    std::vector<std::string> lines;
    for (const auto& [type, seen] : types)
        lines.push_back("unknown component " + type + " on " + std::to_string(seen.second) + (seen.second == 1 ? " object" : " objects") + ", kept as data: the game's code is not loaded or does not declare it (first: " + seen.first->entity + " in " + seen.first->file + ")");
    std::erase_if(issues, [](const Issue& i) { return i.unknown_type; });
    return lines;
}

namespace {
constexpr const char* kUnknownField = "unknown field, kept as data: neither this engine nor the game's code declares it";
// "layers[3].tint", an override's "layers.3.tint" too, of any place in the list
std::string without_places(std::string_view field) {
    std::string out;
    while (!field.empty()) {
        const std::size_t end = field.find(']');
        const std::size_t dot = field.find('.');
        if (end != field.npos && dot < end && field.find('[') < dot) {
            if (!out.empty()) out += '.';
            out += field.substr(0, field.find('['));
            out += "[]";
            out += field.substr(dot, end - dot);
            field.remove_prefix(std::min(field.size(), end + 2));
            continue;
        }
        const std::string_view part = field.substr(0, dot);
        field.remove_prefix(std::min(field.size(), part.size() + 1));
        if (part.find_first_not_of("0123456789") == std::string_view::npos) { out += "[]"; continue; }
        if (!out.empty()) out += '.';
        const std::size_t open = part.find('[');
        out += part.substr(0, open);
        if (open != std::string_view::npos) out += "[]";
    }
    return out;
}
}  // namespace

const Issue* first_fault(std::span<const Issue> issues, std::size_t from) {
    for (std::size_t i = from; i < issues.size(); ++i)
        if (!issues[i].unknown_field) return &issues[i];
    return nullptr;
}

std::vector<Issue> take_unknown_fields(std::vector<Issue>& issues) {
    constexpr std::size_t kMost = 20;
    std::vector<Issue> out;
    std::vector<std::set<std::pair<std::uint64_t, std::string_view>>> objects;
    std::map<std::pair<std::string_view, std::string>, std::size_t> fields;
    for (const Issue& i : issues) {
        if (!i.unknown_field) continue;
        const auto [at, first] = fields.try_emplace({i.component, without_places(i.field)}, out.size());
        if (first) { out.push_back(i); objects.emplace_back(); }
        objects[at->second].emplace(i.stable, i.file);
    }
    for (std::size_t i = 0; i < out.size(); ++i)
        if (const std::size_t more = objects[i].size() - 1; more != 0) out[i].message += "; on this and " + std::to_string(more) + (more == 1 ? " more object" : " more objects");
    if (out.size() > kMost + 1) {
        out[kMost].message = std::string(kUnknownField) + "; and " + std::to_string(out.size() - kMost - 1) + " more such fields";
        out.resize(kMost + 1);
    }
    std::erase_if(issues, [](const Issue& i) { return i.unknown_field; });
    return out;
}

Document Document::copy() const {
    Document d;
    d.directory_ = directory_;
    d.name_ = name_;
    d.files_ = files_;
    d.unread_ = unread_;
    d.left_out_ = left_out_;
    d.renamed_ = renamed_;
    d.rewrites_ = rewrites_;
    d.whole_ = whole_;
    d.root_ = root_;
    d.relative_ = relative_;
    d.kind_ = kind_;
    d.space_ = space_;
    d.space_in_file_ = space_in_file_;
    d.space_explicit_ = space_explicit_;
    d.grid_ = grid_;
    d.layers_ = layers_;
    d.terrain_ = terrain_;
    d.vegetation_table_ = vegetation_table_;
    d.layer_ = layer_;
    d.bounds_ = bounds_;
    d.always_loaded_ = always_loaded_;
    d.portals_ = portals_;
    for (const auto& [id, e] : entities_)
        d.entities_.emplace(id, Entity{e.id, e.stable, e.name, e.parent, e.children, e.components, e.component_order, e.prefab ? std::make_unique<PrefabInstance>(*e.prefab) : nullptr});
    d.roots_ = roots_;
    d.singletons_ = singletons_;
    d.next_id_ = next_id_;
    d.kept_next_id_ = kept_next_id_;
    return d;
}

const Entity* Document::find(LocalId id) const noexcept JAGE_LIFETIMEBOUND { const auto it = entities_.find(id); return it == entities_.end() ? nullptr : &it->second; }
Entity* Document::find(LocalId id) noexcept JAGE_LIFETIMEBOUND { const auto it = entities_.find(id); return it == entities_.end() ? nullptr : &it->second; }
const Entity* Document::find_name(std::string_view name) const noexcept JAGE_LIFETIMEBOUND { for (const LocalId id : all()) if (const auto it = entities_.find(id); it != entities_.end() && it->second.name == name) return &it->second; return nullptr; }
std::vector<LocalId> Document::roots() const { return roots_; }
void Document::collect(LocalId id, std::vector<LocalId>& out) const {
    const Entity* e = find(id);
    if (e == nullptr) return;
    out.push_back(id);
    for (const LocalId c : e->children) collect(c, out);
}
std::vector<LocalId> Document::all() const { std::vector<LocalId> out; for (const LocalId r : roots_) collect(r, out); return out; }
std::vector<LocalId> Document::subtree(LocalId root) const { std::vector<LocalId> out; collect(root, out); return out; }

namespace {
LocalId object_id(std::string_view file) { return LocalId::parse(file.substr(8, file.size() - 13)); }  // objects/<id>.json
}  // namespace

void Document::leave_out(const std::string& file, LocalId object, bool there) {
    unread_.push_back(file);
    left_out_.push_back(LeftOut{file, object_id(file), object, there});
}

void Document::leave_unread(const Document& disk) {
    for (LeftOut l : disk.left_out_) {
        const Entity* e = find(l.id);
        if ((e != nullptr && !e->parent.valid()) || std::find(unread_.begin(), unread_.end(), l.file) != unread_.end()) continue;
        l.held = e != nullptr;
        l.lost = find(l.object) == nullptr;
        reserve_id(l.id);
        unread_.push_back(l.file);
        left_out_.push_back(std::move(l));
    }
}

bool Document::unread_object(LocalId id, bool root) const {
    return id.valid() && std::ranges::any_of(left_out_, [&](const LeftOut& l) { return l.there && l.id == id && (root || !l.held); });
}

std::vector<std::string> Document::lost() const {
    std::vector<std::string> out;
    for (const LeftOut& l : left_out_) if (l.lost) out.push_back(l.file);
    return out;
}

std::vector<std::string> Document::kept_files(std::string_view directory) const {
    std::vector<std::string> out;
    std::vector<platform::FileInfo> files;
    (void)platform::list_directory(platform::join(directory.empty() ? std::string_view(directory_) : directory, "objects"), files);
    for (const platform::FileInfo& fi : files) {
        if (fi.directory || platform::extension(fi.name) != ".json") continue;
        const Entity* e = find(LocalId::parse(std::string_view(fi.name).substr(0, fi.name.size() - 5)));
        if (e == nullptr || e->parent.valid()) out.push_back("objects/" + fi.name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string Document::kept_text() const {
    const std::vector<std::string> kept = kept_files();
    if (kept.empty()) return {};
    std::string names;
    for (std::size_t i = 0; i < kept.size() && i < 8; ++i) names += (i == 0 ? "" : ", ") + kept[i];
    if (kept.size() > 8) names += " and " + std::to_string(kept.size() - 8) + " more";
    return names + ": not loaded or not readable, so the save left " + (kept.size() == 1 ? "it as it is" : "them as they are");
}

// A child's old id in its root's file meant that child, unless an object of the same root holds it.
void Document::point_at_new_ids(const std::vector<std::pair<LocalId, LocalId>>& ids) {
    const auto root_of = [&](LocalId id) { const Entity* e = find(id); while (e != nullptr && e->parent.valid()) e = find(e->parent); return e != nullptr ? e->id : LocalId{}; };
    std::map<LocalId, std::map<LocalId, LocalId>> roots;
    for (const auto& [old, now] : ids) if (const LocalId root = root_of(now); root_of(old) != root) roots[root].emplace(old, now);
    for (const auto& [root, now] : roots) {
        const auto remap = [&](std::string_view, core::json::Value& cell) { if (const auto it = now.find(LocalId::parse(cell.as_string())); it != now.end()) cell = core::json::Value(it->second.str()); };
        for (const LocalId id : subtree(root)) {
            Entity* e = find(id);
            for (auto& [type, value] : e->components) if (const schema::Type* st = schema::find_type(type)) visit_entity_refs(*st, value, remap);
            if (e->prefab == nullptr) continue;
            for (Override& o : e->prefab->overrides) {  // "<prefab id>/<component>/<field>" or "<component>/<field>"
                const std::string_view path = o.path, head = path.substr(0, std::min(path.rfind('/'), path.size()));
                const std::size_t before = head.rfind('/');
                const schema::Type* st = head.size() == path.size() ? nullptr : schema::find_type(before == std::string_view::npos ? head : head.substr(before + 1));
                if (st != nullptr) visit_override_entity_refs(*st, path.substr(head.size() + 1), o.value, remap);
            }
        }
    }
}

void Document::own_root_files(const Document& saved) const {
    std::erase_if(left_out_, [&](const LeftOut& l) { const Entity* e = saved.find(l.id); return e != nullptr && !e->parent.valid(); });
}

// Asked for each file of the document before it is written or removed; `name` is relative to the document's folder.
Document::Hold Document::hold(std::string_view name, const std::string& path, bool removes, std::vector<Issue>& issues) const {
    std::string text;
    const bool there = !platform::is_link(path) && platform::read_text(path, text);  // a link is replaced, what it points at stays
    if (there && newer_on_disk(path, text, issues)) return Hold::Refused;
    if (!name.starts_with("objects/")) return Hold::None;
    const bool unread = std::ranges::any_of(left_out_, [&](const LeftOut& l) { return l.file == name; });
    if (!removes) {
        if (!unread || !platform::exists(path)) return Hold::None;
        issues.push_back(Issue{path, "", "", "id", "", "this file was not loaded and an object at the top of the scene has its id: move the file away, or put the object under another one"});
        return Hold::Refused;
    }
    if (unread) return Hold::Stays;
    core::json::Value v;
    core::json::ParseError error;
    return there && !core::json::parse(text, v, error) ? Hold::Stays : Hold::None;
}

Entity& Document::create(std::string_view name, LocalId parent, LocalId id, std::uint64_t stable) JAGE_LIFETIMEBOUND {
    link_builtin_components();
    if (id.value > kLastLocalId) {
        core::emit(core::Severity::Error, "scene", directory_ + ": the id " + std::to_string(id.value) + " of " + std::string(name) + " lies past the last one, " + std::to_string(kLastLocalId) + "; it gets a free one");
        id = {};
    }
    if (!id.valid() || (!loading_ && unread_object(id, !parent.valid()))) id = next_id();
    if (id.value >= next_id_) next_id_ = id.value + 1;
    Entity e;
    e.id = id;
    e.stable = stable != 0 ? stable : random_stable_id();
    e.name = std::string(name);
    e.parent = parent;
    Entity& stored = entities_[id] = std::move(e);
    if (Entity* p = find(parent)) p->children.push_back(id); else roots_.push_back(id);
    return stored;
}

LocalId Document::free_id(LocalId after) const noexcept {
    std::uint32_t id = after.value < kLastLocalId ? after.value + 1 : 1;
    // an id a file the load left out has is not free either
    const auto taken = [&](LocalId i) { return entities_.contains(i) || std::ranges::any_of(left_out_, [&](const LeftOut& l) { return l.there && l.id == i; }); };
    for (; taken(LocalId{id}); id = id < kLastLocalId ? id + 1 : 1) {}
    return LocalId{id};
}

namespace {
// Raises `next` past every id below `end` that a text in `v` names.
void past_named(const core::json::Value& v, std::uint32_t end, std::uint32_t& next) noexcept {
    if (v.type() == core::json::Type::Array) { for (const core::json::Value& x : v.as_array()) past_named(x, end, next); return; }
    if (v.type() == core::json::Type::Object) { for (const auto& x : v.as_object()) past_named(x.second, end, next); return; }
    if (v.type() != core::json::Type::String) return;
    if (const LocalId id = LocalId::parse(v.as_string()); id.valid() && id.value < end) next = std::max(next, id.value + 1);
}
}  // namespace

// Instances name a prefab's objects by these ids, so a prefab never gives one out twice.
std::uint32_t Document::saved_next_id() const noexcept {
    if (kind_ == DocumentKind::Prefab) return next_id_;
    std::uint32_t next = std::max(kept_next_id_, entities_.empty() ? 1 : entities_.rbegin()->first.value + 1);
    if (next >= next_id_) return next;
    // what still names an object that is gone must not name the next one made
    for (const auto& [type, value] : singletons_) past_named(value, next_id_, next);
    for (const auto& [id, e] : entities_) {
        for (const auto& [type, value] : e.components) past_named(value, next_id_, next);
        if (e.prefab != nullptr) for (const Override& o : e.prefab->overrides) past_named(o.value, next_id_, next);
    }
    return next;
}

bool Document::destroy(LocalId id) {
    Entity* e = find(id);
    if (e == nullptr) return false;
    for (const LocalId c : std::vector<LocalId>(e->children)) (void)destroy(c);
    e = find(id);
    if (Entity* p = find(e->parent)) p->children.erase(std::remove(p->children.begin(), p->children.end(), id), p->children.end());
    else roots_.erase(std::remove(roots_.begin(), roots_.end(), id), roots_.end());
    entities_.erase(id);
    return true;
}

bool Document::is_ancestor(LocalId ancestor, LocalId id) const noexcept {
    const Entity* e = find(id);
    while (e != nullptr && e->parent.valid()) { if (e->parent == ancestor) return true; e = find(e->parent); }
    return false;
}

bool Document::reparent(LocalId id, LocalId parent, std::size_t index) {
    Entity* e = find(id);
    if (e == nullptr || id == parent || is_ancestor(id, parent)) return false;
    if (parent.valid() && find(parent) == nullptr) return false;
    std::vector<LocalId>& from = e->parent.valid() ? find(e->parent)->children : roots_;
    from.erase(std::remove(from.begin(), from.end(), id), from.end());
    e->parent = parent;
    std::vector<LocalId>& to = parent.valid() ? find(parent)->children : roots_;
    to.insert(to.begin() + static_cast<std::ptrdiff_t>(std::min(index, to.size())), id);
    return true;
}

namespace {
void put_hex(core::json::Object& o, const char* key, std::uint64_t v) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v)); o.emplace_back(key, core::json::Value(std::string(buf))); }
std::uint64_t get_hex(const core::json::Value* v) { if (v == nullptr) return 0; return std::strtoull(v->as_string().c_str(), nullptr, 16); }
// The component as its type reads it: the migration ladder, defaults for missing fields, type checks; an unknown field stays.
core::json::Value as_read(const schema::Type& st, const core::json::Value& value, std::vector<schema::Issue>& issues) {
    std::vector<std::uint8_t> storage(st.size);
    if (st.copy != nullptr) st.copy(storage.data(), st.defaults); else std::memcpy(storage.data(), st.defaults, st.size);
    (void)schema::from_json(st, value, storage.data(), issues, scene_ref_codec());
    core::json::Value out = schema::to_json(st, storage.data(), scene_ref_codec());
    if (st.destroy != nullptr) st.destroy(storage.data());
    if (std::ranges::any_of(issues, [](const schema::Issue& s) { return s.unknown_field; })) (void)schema::carry_unknown(st, value, out);
    return out;
}
// The issue of one component value, of one object or of a singleton.
Issue of_component(std::string file, const Entity* owner, const std::string& type, const schema::Issue& s) {
    Issue i{std::move(file), owner != nullptr ? owner->name : std::string(), type, s.field, "", s.unknown_field ? std::string(kUnknownField) : s.message};
    i.unknown_field = s.unknown_field;
    return owner != nullptr ? object_issue(owner->stable, std::move(i)) : i;
}
}  // namespace

core::json::Value detail::held_form(const schema::Type& type, const core::json::Value& value, std::vector<schema::Issue>& issues) {
    core::json::Value read = as_read(type, value, issues);
    // what the type does not read stays as the file has it, so a save writes no default over it
    if (std::ranges::any_of(issues, [](const schema::Issue& s) { return s.error && !s.duplicate_key; })) return value;
    return read;
}

bool read_list_override(std::string_view path, core::json::Value& value, std::string& reason) {
    if (value.type() != core::json::Type::Array) return true;
    const auto slash = path.rfind('/');
    if (slash == path.npos) return true;
    const auto owner = path.substr(0, slash);
    const auto field = path.substr(slash + 1);
    const schema::ReadScope read("scene");
    const auto child = owner.rfind('/');
    const auto* type = schema::find_type(child == owner.npos ? owner : owner.substr(child + 1));
    if (type == nullptr) return true;
    const auto list = std::ranges::find(type->fields, field, &schema::Field::name);
    if (list == type->fields.end() || list->keyed.empty()) return true;
    core::json::Value input(core::json::Object{});
    input.set("$v", static_cast<std::int64_t>(type->version));
    input.set(field, value);
    std::vector<schema::Issue> issues;
    const auto component = as_read(*type, input, issues);
    for (const auto& issue : issues) if (issue.error) {
        if (issue.duplicate_key) value = core::json::Array{};
        reason = issue.message;
        return false;
    }
    if (const auto* entries = component.find(field)) value = *entries;
    return true;
}

core::json::Object detail::own_members(const Entity& e) {
    core::json::Object o;
    o.emplace_back("id", core::json::Value(e.id.str()));
    put_hex(o, "stable", e.stable);
    o.emplace_back("name", core::json::Value(e.name));
    if (e.prefab != nullptr) {
        core::json::Object p;
        p.emplace_back("path", core::json::Value(e.prefab->path));
        core::json::Object ov;
        for (const Override& x : e.prefab->overrides) ov.emplace_back(x.path, x.value);
        p.emplace_back("overrides", core::json::Value(std::move(ov)));
        o.emplace_back("prefab", core::json::Value(std::move(p)));
    }
    core::json::Object comps;
    for (const auto& [type, value] : e.components) comps.emplace_back(type, value);  // std::map: alphabetical
    o.emplace_back("components", core::json::Value(std::move(comps)));
    if (!e.component_order.empty()) {
        core::json::Array ord;
        for (const std::string& t : e.component_order) ord.emplace_back(t);
        o.emplace_back("component_order", core::json::Value(std::move(ord)));
    }
    return o;
}

core::json::Value Document::entity_json(LocalId id) const {
    const Entity* e = find(id);
    if (e == nullptr) return core::json::Value();
    core::json::Object o = detail::own_members(*e);
    core::json::Array children;
    for (const LocalId c : e->children) children.emplace_back(entity_json(c));
    o.emplace_back("children", core::json::Value(std::move(children)));
    return core::json::Value(std::move(o));
}

void Document::take_read_forms(std::span<const Issue> issues) {
    std::unordered_set<std::uint64_t> named;
    for (const Issue& i : issues) if (i.of_object && !i.component.empty()) named.insert(i.stable);
    if (named.empty()) return;
    for (auto& [id, e] : entities_) {
        if (!named.contains(e.stable)) continue;
        std::vector<schema::Issue> said;
        for (auto& [type, value] : e.components)
            if (const schema::Type* st = schema::find_type(type)) value = as_read(*st, value, said);
    }
}

bool Document::entity_from_json(const core::json::Value& v, LocalId parent, std::string_view file, std::vector<Issue>& issues, bool as_held) {
    const core::json::Value* idv = v.find("id");
    if (idv == nullptr) { issues.push_back(dropped_object(get_hex(v.find("stable")), Issue{std::string(file), "", "", "id", "string", "entity without id"})); return false; }
    LocalId id = LocalId::parse(idv->as_string());
    if (idv->as_string().empty() || (!loading_ && unread_object(id, !parent.valid()))) id = next_id();  // an empty id asks for a fresh one (duplicates, pasted subtrees)
    if (!id.valid() || entities_.contains(id)) { issues.push_back(dropped_object(get_hex(v.find("stable")), Issue{std::string(file), idv->as_string(), "", "id", "unique six-character id", "bad or duplicate id"})); return false; }
    const core::json::Value* namev = v.find("name");
    std::uint64_t stable = get_hex(v.find("stable"));
    if (loading_) {
        if (stable == 0) {
            // the document's directory name and the entity order: the same id on every load and machine
            const std::size_t slash = directory_.find_last_of('/');
            rewrites_ = true;
            stable = core::hash_combine(core::fnv1a64(slash == std::string::npos ? directory_ : directory_.substr(slash + 1)), loaded_);
            if (stable == 0) stable = 1;
            if (kind_ == DocumentKind::Prefab) issues.push_back(object_issue(stable, Issue{std::string(file), namev != nullptr ? namev->as_string() : "", "", "stable", "a 16-digit hex stable id", "prefab entity without a stable id: derived from the document and the entity order"}));
        }
        ++loaded_;
    }
    Entity& e = create(namev != nullptr ? namev->as_string() : "", parent, id, stable);
    if (const core::json::Value* p = v.find("prefab")) {
        auto inst = std::make_unique<PrefabInstance>();
        if (const core::json::Value* path = p->find("path")) inst->path = path->as_string();
        if (const core::json::Value* ov = p->find("overrides")) for (const auto& [k, val] : ov->as_object()) {
            inst->overrides.push_back(Override{k, val});
            std::string why;
            if (!as_held && !read_list_override(k, inst->overrides.back().value, why))
                core::emit(core::Severity::Warning, "scene", std::string(file) + ": " + e.name + "/" + k + ": " + why);
        }
        std::sort(inst->overrides.begin(), inst->overrides.end(), [](const Override& a, const Override& b) { return a.path < b.path; });
        e.prefab = std::move(inst);
    }
    if (const core::json::Value* comps = v.find("components")) {
        for (const auto& [type, value] : comps->as_object()) {
            if (as_held) { e.components[type] = value; continue; }
            const schema::ReadScope read("scene");  // one component: an asynchronous load reads off the owner thread
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr) { issues.push_back(object_issue(e.stable, Issue{std::string(file), e.name, type, "", "a registered component type", "unknown component kept as data", true})); e.components[type] = value; continue; }
            std::vector<schema::Issue> si;
            core::json::Value held = detail::held_form(*st, value, si);
            for (const schema::Issue& s : si) {
                if (s.duplicate_key) core::emit(core::Severity::Warning, "scene", std::string(file) + ": " + e.name + "/" + type + ": " + s.message);
                else issues.push_back(of_component(std::string(file), &e, type, s));
            }
            e.components[type] = std::move(held);
        }
    }
    if (const core::json::Value* ord = v.find("component_order"); ord != nullptr && ord->type() == core::json::Type::Array) {
        for (const core::json::Value& item : ord->as_array()) if (item.type() == core::json::Type::String && !item.as_string().empty()) e.component_order.push_back(item.as_string());
    }
    if (const core::json::Value* children = v.find("children")) {
        std::size_t index = 0;
        for (const core::json::Value& c : children->as_array()) {
            if (!entity_from_json(c, id, file, issues, as_held) && loading_ && c.type() == core::json::Type::Object) skipped_children_.push_back(SkippedChild{id, index, c, std::string(file)});
            ++index;
        }
    }
    return true;
}

namespace {
constexpr std::string_view kHeaderFields[] = {"format", "version", "name", "kind", "space", "grid", "layers", "terrain", "vegetation",
                                              "layer", "bounds", "always_loaded", "portals", "singletons", "objects", "next_id"};
// A key that is not in the list does not compile.
struct HeaderField {
    std::string_view key;
    consteval HeaderField(const char* name) : key(*std::ranges::find(kHeaderFields, std::string_view(name))) {}
};
}  // namespace

std::span<const std::string_view> Document::header_fields() noexcept { return kHeaderFields; }

core::json::Value Document::scene_json() const {
    core::json::Object o;
    const auto put = [&o](HeaderField field, core::json::Value value) { o.emplace_back(std::string(field.key), std::move(value)); };
    put("format", core::json::Value("jage-scene"));
    put("version", core::json::Value(static_cast<std::int64_t>(kSceneFormatVersion)));
    put("name", core::json::Value(name_));
    put("kind", core::json::Value(kind_name(kind_)));
    if (space_ != WorldSpace::Local || space_explicit_) put("space", core::json::Value(world_space_name(space_explicit_ ? space_in_file_ : space_)));
    const auto triple = [](const double* v) { return core::json::Value(core::json::Array{core::json::Value(v[0]), core::json::Value(v[1]), core::json::Value(v[2])}); };
    if (kind_ == DocumentKind::World) {
        core::json::Object g;
        g.emplace_back("origin", core::json::Value(core::json::Array{core::json::Value(grid_.origin_x), core::json::Value(grid_.origin_z)}));
        g.emplace_back("cell", core::json::Value(grid_.cell));
        g.emplace_back("count", core::json::Value(core::json::Array{core::json::Value(static_cast<std::int64_t>(grid_.count_x)), core::json::Value(static_cast<std::int64_t>(grid_.count_z))}));
        g.emplace_back("key", core::json::Value(grid_.key));
        put("grid", core::json::Value(std::move(g)));
        core::json::Array l;
        for (const std::string& n : layers_) l.emplace_back(n);
        put("layers", core::json::Value(std::move(l)));
        if (terrain_.set) {
            core::json::Object t;
            t.emplace_back("samples", core::json::Value(static_cast<std::int64_t>(terrain_.samples)));
            t.emplace_back("base", core::json::Value(terrain_.base));
            t.emplace_back("quantum", core::json::Value(terrain_.quantum));
            core::json::Array names;
            for (const std::string& n : terrain_.layers) names.emplace_back(n);
            t.emplace_back("layers", core::json::Value(std::move(names)));
            if (std::any_of(terrain_.layer_materials.begin(), terrain_.layer_materials.end(), [](std::uint64_t m) { return m != 0; })) {
                core::json::Array materials;
                for (const std::uint64_t m : terrain_.layer_materials) {
                    char text[17] = {};
                    if (m != 0) std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(m));
                    materials.emplace_back(std::string(text));
                }
                t.emplace_back("layer_materials", core::json::Value(std::move(materials)));
            }
            if (terrain_.survey.set) {
                core::json::Object sv;
                sv.emplace_back("crs", core::json::Value(static_cast<std::int64_t>(terrain_.survey.crs)));
                sv.emplace_back("origin", core::json::Value(core::json::Array{core::json::Value(terrain_.survey.origin_east), core::json::Value(terrain_.survey.origin_north)}));
                sv.emplace_back("scale", core::json::Value(terrain_.survey.scale));
                sv.emplace_back("convergence", core::json::Value(terrain_.survey.convergence));
                if (!terrain_.survey.credit.empty()) sv.emplace_back("credit", core::json::Value(terrain_.survey.credit));
                t.emplace_back("survey", core::json::Value(std::move(sv)));
            }
            put("terrain", core::json::Value(std::move(t)));
        }
        if (!vegetation_table_.empty()) put("vegetation", core::json::Value(core::json::Object{{"table", core::json::Value(vegetation_table_)}}));
    }
    if (kind_ == DocumentKind::Chunk) {
        if (!layer_.empty()) put("layer", core::json::Value(layer_));
        if (bounds_.set) { core::json::Object b; b.emplace_back("min", triple(bounds_.min)); b.emplace_back("max", triple(bounds_.max)); put("bounds", core::json::Value(std::move(b))); }
        if (always_loaded_) put("always_loaded", core::json::Value(true));
        if (!portals_.empty()) {
            core::json::Array ps;
            for (const ChunkPortal& p : portals_) {
                core::json::Object po;
                po.emplace_back("to", core::json::Value(p.to));
                po.emplace_back("kind", core::json::Value(p.kind == PortalKind::Door ? "door" : "teleporter"));
                core::json::Object frame;
                frame.emplace_back("position", triple(p.position));
                frame.emplace_back("rotation", core::json::Value(core::json::Array{core::json::Value(p.rotation[0]), core::json::Value(p.rotation[1]), core::json::Value(p.rotation[2]), core::json::Value(p.rotation[3])}));
                po.emplace_back("frame", core::json::Value(std::move(frame)));
                core::json::Array ap;
                for (const auto& [u, v] : p.aperture) ap.emplace_back(core::json::Array{core::json::Value(u), core::json::Value(v)});
                po.emplace_back("aperture", core::json::Value(std::move(ap)));
                if (p.kind == PortalKind::Teleporter) po.emplace_back("destination", triple(p.destination));
                ps.emplace_back(std::move(po));
            }
            put("portals", core::json::Value(std::move(ps)));
        }
    }
    core::json::Object singles;
    for (const auto& [type, value] : singletons_) singles.emplace_back(type, value);
    put("singletons", core::json::Value(std::move(singles)));
    core::json::Array objects;
    for (const LocalId r : roots_) objects.emplace_back(r.str());  // the always-loaded order of root files
    put("objects", core::json::Value(std::move(objects)));
    put("next_id", core::json::Value(static_cast<std::int64_t>(saved_next_id())));
    return core::json::Value(std::move(o));
}

namespace {
// the names a folder of objects holds, a missing one none; without all of them nobody knows whose files a save removes
bool list_objects(const std::string& objects, std::vector<platform::FileInfo>& out, std::vector<Issue>& issues) {
    if (platform::list_if_there(objects, out)) return true;
    issues.push_back(Issue{objects, "", "", "", "", "cannot be read to its end"});
    return false;
}
// An object's file as any thread read it.
struct ObjectRead {
    const platform::FileInfo* listed = nullptr;
    bool ahead = false;  // a plain listed file, read beside the others
    bool there = false, whole = false;
    std::uint64_t hash = 0, bytes = 0;
    std::int64_t read_ns = 0, parse_ns = 0;
    core::json::Value value;
    std::string error;
};
}  // namespace

std::vector<std::string> object_names(std::vector<std::string> order, std::span<const platform::FileInfo> files) {
    std::unordered_set<std::string> named(order.begin(), order.end());
    for (const platform::FileInfo& fi : files) {
        if (fi.directory || platform::extension(fi.name) != ".json") continue;
        if (std::string stem = fi.name.substr(0, fi.name.size() - 5); named.insert(stem).second) order.push_back(std::move(stem));
    }
    return order;
}

bool Document::load(std::string_view directory, std::vector<Issue>& issues) { return load(directory, issues, {}); }

bool Document::load(std::string_view directory, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step) {
    root_.reset();
    relative_.clear();
    return read_folder(nullptr, {}, platform::normalize(directory), issues, step);
}

bool Document::load(std::shared_ptr<const platform::ResolvedRoot> root, std::string_view relative, std::vector<Issue>& issues) { return load(std::move(root), relative, issues, {}); }

bool Document::load(std::shared_ptr<const platform::ResolvedRoot> root, std::string_view relative, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step, const FolderTexts* texts) {
    root_.reset();
    relative_.clear();
    std::string dir, error;
    if (root == nullptr || !root->inside(relative, dir, error)) { issues.push_back(Issue{std::string(relative), "", "", "", "a folder inside the project", root == nullptr ? "no root" : error}); return false; }
    if (!read_folder(root.get(), relative, dir, issues, step, texts)) return false;
    root_ = std::move(root);
    relative_ = std::string(relative);
    return true;
}

bool Document::read_folder(const platform::ResolvedRoot* root, std::string_view relative, std::string_view directory, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step, const FolderTexts* texts) {
    JAGE_PROFILE_ZONE("scene.load", "scene");
    directory_ = std::string(directory);
    read_times_ = {};
    const std::int64_t began = platform::monotonic_ns();
    struct Whole { FolderReadTimes& t; std::int64_t began; ~Whole() { t.build_ns = platform::monotonic_ns() - began - t.read_ns - t.parse_ns; } } whole{read_times_, began};
    entities_.clear(); roots_.clear(); singletons_.clear(); next_id_ = 1; kept_next_id_ = 1;
    files_.clear(); files_read_.clear(); unread_.clear(); left_out_.clear(); renamed_.clear(); skipped_children_.clear(); rewrites_ = false; whole_ = false;
    kind_ = DocumentKind::Scene; space_ = space_in_file_ = WorldSpace::Local; space_explicit_ = false; grid_ = WorldGrid{}; layers_.clear(); terrain_ = WorldTerrain{}; vegetation_table_.clear(); layer_.clear(); bounds_ = ChunkBounds{}; always_loaded_ = false; portals_.clear();
    const std::string rel(relative);
    // below a root every fixed child is checked by it; a refusal is the load's
    const auto child = [&](std::string_view name, std::string& out) {
        if (root == nullptr) { out = platform::join(directory_, name); return true; }
        std::string error;
        if (root->inside(rel + "/" + std::string(name), out, error)) return true;
        issues.push_back(Issue{platform::join(directory_, name), "", "", "", "a file inside the project", error});
        return false;
    };
    const auto text_at = [texts](const std::string& file, std::string& out) {
        if (texts != nullptr) if (const auto it = texts->files.find(file); it != texts->files.end()) { out = it->second; return true; }
        return platform::read_text(file, out);
    };
    // any thread; what the object files need of each other waits for object_in
    const auto read_object = [&text_at](const std::string& file, ObjectRead& r) {
        std::string text;
        core::json::ParseError why;
        const std::int64_t t0 = platform::monotonic_ns();
        r.there = text_at(file, text);
        const std::int64_t t1 = platform::monotonic_ns();
        r.read_ns = t1 - t0;
        if (!r.there) return;
        r.bytes = text.size();
        r.hash = file_hash(text);
        r.whole = core::json::parse(text, r.value, why);
        r.error = std::move(why.message);
        r.parse_ns = platform::monotonic_ns() - t1;
    };
    const auto text_of = [&text_at, this](const std::string& file, std::string& out) {
        const std::int64_t t0 = platform::monotonic_ns();
        const bool ok = text_at(file, out);
        read_times_.read_ns += platform::monotonic_ns() - t0;
        if (ok) ++read_times_.files, read_times_.bytes += out.size();
        return ok;
    };
    const auto parse_timed = [this](const std::string& text, core::json::Value& out, core::json::ParseError& err) {
        const std::int64_t t0 = platform::monotonic_ns();
        const bool ok = core::json::parse(text, out, err);
        read_times_.parse_ns += platform::monotonic_ns() - t0;
        return ok;
    };
    std::string scene_file, chunk_file, objects;
    if (!child("scene.json", scene_file)) return false;
    bool chunk = false;
    if (!platform::exists(scene_file)) {
        if (!child("chunk.json", chunk_file)) return false;
        chunk = platform::exists(chunk_file);
    }
    if (chunk) scene_file = chunk_file;
    std::string text;
    if (!text_of(scene_file, text)) { issues.push_back(Issue{scene_file, "", "", "", "", "cannot read scene.json or chunk.json"}); return false; }
    files_[chunk ? "chunk.json" : "scene.json"] = file_hash(text);
    core::json::Value scene;
    core::json::ParseError err;
    if (!parse_timed(text, scene, err)) { issues.push_back(Issue{scene_file, "", "", "", "JSON", "malformed: " + err.message}); return false; }
    if (scene.type() != core::json::Type::Object) { issues.push_back(Issue{scene_file, "", "", "", "a JSON object", "malformed: not an object"}); return false; }
    if (std::string newer; core::newer_format(scene, "jage-scene", newer)) { issues.push_back(of_newer_engine(Issue{scene_file, "", "", "", "", newer})); return false; }
    std::uint32_t version = scene.find("version") != nullptr ? static_cast<std::uint32_t>(scene.find("version")->as_int()) : 1;
    rewrites_ = version < kSceneFormatVersion;
    auto migrate = [&](core::json::Value& file, bool is_scene) { for (std::uint32_t v = version; v < kSceneFormatVersion; ++v) { const auto it = migrations().find(v); if (it != migrations().end()) for (const FormatMigration fn : it->second) fn(file, is_scene); } };
    migrate(scene, true);
    if (const core::json::Value* n = scene.find("name")) name_ = n->as_string();
    if (const core::json::Value* k = scene.find("kind")) {
        const std::string& s = k->as_string();
        kind_ = s == "prefab" ? DocumentKind::Prefab : s == "world" ? DocumentKind::World : s == "chunk" ? DocumentKind::Chunk : DocumentKind::Scene;
    }
    if (const core::json::Value* sp = scene.find("space"); sp != nullptr && sp->type() == core::json::Type::String) {
        WorldSpace parsed = WorldSpace::Local;
        if (parse_world_space(sp->as_string(), parsed)) {
            set_space(parsed);
        } else {
            issues.push_back(Issue{scene_file, "", "", "space", "local | flat | geodetic", "unknown world space \"" + sp->as_string() + "\"; local assumed"});
        }
    }
    if (chunk) kind_ = DocumentKind::Chunk;
    else if (kind_ == DocumentKind::Chunk) { issues.push_back(Issue{scene_file, "", "", "kind", "chunk.json", "a chunk is described by chunk.json; read as a scene"}); kind_ = DocumentKind::Scene; }
    read_kind_fields(scene, scene_file, issues);
    {
        const schema::ReadScope scope("scene");
        if (std::string newer = newer_component(scene); !newer.empty()) { issues.push_back(of_newer_engine(Issue{scene_file, "", "", "", "", std::move(newer)})); return false; }
    }
    if (const core::json::Value* s = scene.find("singletons")) for (const auto& [type, value] : s->as_object()) {
        singletons_[type] = value;
        const schema::ReadScope scope("scene");
        const schema::Type* st = schema::find_type(type);
        std::vector<schema::Issue> si;
        if (st != nullptr) (void)as_read(*st, value, si);
        for (const schema::Issue& i : si) if (i.unknown_field) issues.push_back(of_component(scene_file, nullptr, type, i));
    }
    std::vector<std::string> order;
    if (const core::json::Value* objs = scene.find("objects")) for (const core::json::Value& o : objs->as_array()) order.push_back(o.as_string());
    // every objects/<id>.json; the scene file's order first, unknown files after it
    if (!child("objects", objects)) return false;
    std::vector<platform::FileInfo> files;
    // a save removes the object files the document does not know
    if (!list_objects(objects, files, issues)) return false;
    std::unordered_map<std::string, const platform::FileInfo*> listed;
    listed.reserve(files.size());
    for (const platform::FileInfo& fi : files) listed.emplace(fi.name, &fi);
    const std::vector<std::string> names = object_names(std::move(order), files);
    loading_ = true;
    loaded_ = 0;
    struct Copy { std::string own, file; core::json::Value value; };
    std::vector<Copy> copies;  // files whose object has the id another file is named after: that file is read first
    // small files together, a large one alone: one job's worth
    constexpr std::size_t kPieceFiles = 16;
    constexpr std::uint64_t kPieceBytes = 64 * 1024;
    std::vector<ObjectRead> reads(names.size());
    std::vector<std::size_t> pieces{0};  // where each begins, then the end
    std::vector<std::uint64_t> piece_bytes;
    for (std::size_t i = 0; i < names.size(); ++i) {
        ObjectRead& r = reads[i];
        const auto seen = listed.find(names[i] + ".json");
        r.listed = seen != listed.end() ? seen->second : nullptr;
        r.ahead = r.listed != nullptr && !r.listed->link && !r.listed->directory && plain_stem(names[i]);
        const std::uint64_t size = r.listed != nullptr ? r.listed->size : 0;
        if (i == pieces.back()) piece_bytes.push_back(0);
        else if (i - pieces.back() == kPieceFiles || piece_bytes.back() + size > kPieceBytes) { pieces.push_back(i); piece_bytes.push_back(0); }
        piece_bytes.back() += size;
    }
    if (!names.empty()) pieces.push_back(names.size());
    const auto path_of = [&](std::size_t i) { return platform::join(objects, names[i] + ".json"); };
    std::int64_t files_read_ns = 0, files_parse_ns = 0;  // of every thread
    const auto object_in = [&](std::size_t at) {
        const std::string& stem = names[at];
        ObjectRead& r = reads[at];
        if (step && at != 0) step(at, names.size());
        const std::string file = path_of(at);
        const std::string own = "objects/" + stem + ".json";
        if (!plain_stem(stem)) { issues.push_back(dropped_object(0, Issue{file, stem, "", "", "a file name", "an object name that is a path; object skipped"})); return true; }
        // a listed entry is used only when it is no link or its link resolves inside the root
        // the listing's link flag; a name scene.json gives that the listing lacks is examined itself
        const bool is_link = r.listed != nullptr ? r.listed->link : platform::is_link(file);
        if (std::string checked, why; root != nullptr && is_link && !root->inside(rel + "/objects/" + stem + ".json", checked, why)) {
            issues.push_back(dropped_object(0, Issue{file, stem, "", "", "a file inside the project", why + "; object skipped"}));
            leave_out(own, LocalId::parse(stem), true);
            return true;
        }
        if (!r.ahead) read_object(file, r);
        files_read_ns += r.read_ns;
        files_parse_ns += r.parse_ns;
        if (r.there) ++read_times_.files, read_times_.bytes += r.bytes;
        if (!r.there) { issues.push_back(dropped_object(0, Issue{file, stem, "", "", "", "listed in scene.json but missing"})); leave_out(own, LocalId::parse(stem), platform::exists(file)); return true; }
        if (!is_link) files_[own] = r.hash;
        if (!is_link && r.listed != nullptr) files_read_.push_back({own, r.listed->size, r.listed->modified_ns});
        core::json::Value ov = std::move(r.value);
        if (!r.whole) { issues.push_back(dropped_object(0, Issue{file, stem, "", "", "JSON", "malformed: " + r.error + "; object skipped"})); leave_out(own, LocalId::parse(stem), true); return true; }
        {
            const schema::ReadScope scope("scene");
            if (std::string newer = newer_component(ov); !newer.empty()) {
                issues.push_back(of_newer_engine(Issue{file, stem, "", "", "", std::move(newer)}));
                loading_ = false;
                return false;
            }
        }
        migrate(ov, false);
        if (const core::json::Value* id = ov.find("id"); id != nullptr && id->as_string() != stem && listed.contains(id->as_string() + ".json")) { copies.push_back(Copy{own, file, std::move(ov)}); return true; }
        if (!entity_from_json(ov, {}, file, issues)) { const core::json::Value* id = ov.find("id"); leave_out(own, id != nullptr ? LocalId::parse(id->as_string()) : LocalId{}, true); }
        else if (roots_.back().str() != stem) renamed_.push_back(roots_.back());
        return true;
    };
    if (step) step(0, names.size());
    bool complete = true;
    {
        jobs::LoadRoom room;
        const jobs::OrderedRun run = jobs::run_in_order(room, {.name = "scene-files", .subsystem = "scene", .count = piece_bytes.size(),
            .bytes = [&](std::size_t p) { return piece_bytes[p]; },
            .make = [&](std::size_t p) {
                JAGE_PROFILE_ZONE("scene.files", "scene");
                std::uint64_t held = 0;
                for (std::size_t i = pieces[p]; i < pieces[p + 1]; ++i) if (reads[i].ahead) { read_object(path_of(i), reads[i]); held += reads[i].value.held_bytes(); }
                return held;
            },
            .take = [&](std::size_t p) {
                for (std::size_t i = pieces[p]; i < pieces[p + 1] && complete; ++i) complete = object_in(i);
                return complete;
            },
            .files = [&](std::size_t p, std::vector<std::string>& out) { for (std::size_t i = pieces[p]; i < pieces[p + 1]; ++i) if (reads[i].ahead) out.push_back(path_of(i)); }});
        // the wall time of the files goes to the two in the shares every thread spent on them
        const double share = files_read_ns + files_parse_ns == 0 ? 0.0 : static_cast<double>(files_parse_ns) / static_cast<double>(files_read_ns + files_parse_ns);
        const std::int64_t parse = static_cast<std::int64_t>(static_cast<double>(run.made_ns) * share);
        read_times_.parse_ns += parse;
        read_times_.read_ns += run.made_ns - parse;
        read_times_.threads = run.threads;
    }
    if (!complete) return false;
    for (const Copy& c : copies) {
        const std::string& id = c.value.find("id")->as_string();
        const bool held = unread_object(LocalId::parse(id), true);
        if (held) issues.push_back(dropped_object(get_hex(c.value.find("stable")), Issue{c.file, id, "", "id", "", "it has the id of objects/" + id + ".json, which could not be read; object skipped"}));
        if (held || !entity_from_json(c.value, {}, c.file, issues)) leave_out(c.own, LocalId::parse(id), true);
        else renamed_.push_back(roots_.back());
    }
    if (const core::json::Value* n = scene.find("next_id")) {
        const std::int64_t next = n->is_number() ? n->as_int() : 0, end = std::int64_t{kLastLocalId} + 1;
        if (next < 1 || next > end) issues.push_back(Issue{scene_file, "", "", "next_id", "1 to " + std::to_string(end), std::to_string(next) + " lies outside the ids a file can name; new objects get free ones"});
        next_id_ = std::max(next_id_, static_cast<std::uint32_t>(std::clamp<std::int64_t>(next, 1, end)));
    }
    kept_next_id_ = next_id_;
    for (LeftOut& l : left_out_) {
        reserve_id(l.id);
        l.held = find(l.id) != nullptr;
        l.lost = find(l.object) == nullptr;
    }
    rewrites_ = rewrites_ || !skipped_children_.empty();
    // a child without an id of its own gets one after every file has its ids: a save writes its root's file again
    std::vector<std::pair<LocalId, LocalId>> fresh;
    for (std::size_t i = 0; i < skipped_children_.size(); ++i) {
        SkippedChild c = std::move(skipped_children_[i]);
        const core::json::Value* had = c.value.find("id");
        const LocalId old = had != nullptr && had->type() == core::json::Type::String ? LocalId::parse(had->as_string()) : LocalId{};
        c.value.set("id", core::json::Value(std::string()));
        const LocalId id = next_id();
        if (!entity_from_json(c.value, c.parent, c.file, issues)) continue;
        (void)reparent(id, c.parent, c.index);
        if (old.valid()) fresh.emplace_back(old, id);
        issues.push_back(object_issue(find(id)->stable, Issue{c.file, find(id)->name, "", "id", "", "the child has the new id " + id.str() + "; a save writes it"}));
    }
    point_at_new_ids(fresh);
    skipped_children_.clear();
    loading_ = false;
    take_origin_space(scene_file);
    if (step) step(names.size(), names.size());
    return true;
}

std::optional<WorldSpace> said_space(const core::json::Value& component) noexcept {
    const core::json::Value* const space = component.find("space");
    if (space == nullptr || space->type() != core::json::Type::String) return std::nullopt;
    if (space->as_string() == "Flat") return WorldSpace::Flat;
    if (space->as_string() == "Geodetic") return WorldSpace::Geodetic;
    return std::nullopt;
}

// A document that names no space has that of its first WorldOrigin, geodetic where that says none.
void Document::take_origin_space(const std::string& file) {
    if (space_explicit_ && space_ == WorldSpace::Local) return;
    if (std::ranges::none_of(entities_, [](const auto& e) { return e.second.components.contains("WorldOrigin"); })) return;
    for (const LocalId id : all()) {
        const Entity* const e = find(id);
        const auto origin = e->components.find("WorldOrigin");
        if (origin == e->components.end()) continue;
        const std::optional<WorldSpace> says = said_space(origin->second);
        if (!space_explicit_) {
            space_ = says.value_or(WorldSpace::Geodetic);
        } else if (says && *says != space_) {
            core::emit(core::Severity::Warning, "scene", file + ": its \"space\" is \"" + std::string(world_space_name(space_)) + "\", but the WorldOrigin of " + e->name + " says \"" +
                       std::string(world_space_name(*says)) + "\"; the WorldOrigin counts, and a save leaves the line as it is");
            space_ = *says;
        }
        return;
    }
}

void Document::read_kind_fields(const core::json::Value& scene, const std::string& file, std::vector<Issue>& issues) {
    const auto number = [](const core::json::Value* v, double& out) { if (v == nullptr || !v->is_number()) return false; out = v->as_double(); return true; };
    const auto triple = [&](const core::json::Value* v, double* out) {
        if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 3) return false;
        for (int i = 0; i < 3; ++i) if (!number(&v->as_array()[static_cast<std::size_t>(i)], out[i])) return false;
        return true;
    };
    if (kind_ == DocumentKind::World) {
        const core::json::Value* g = scene.find("grid");
        WorldGrid grid;
        bool ok = g != nullptr && g->type() == core::json::Type::Object;
        if (ok) {
            const core::json::Value* origin = g->find("origin");
            const core::json::Value* count = g->find("count");
            ok = origin != nullptr && origin->type() == core::json::Type::Array && origin->as_array().size() == 2 && number(&origin->as_array()[0], grid.origin_x) && number(&origin->as_array()[1], grid.origin_z);
            ok = ok && number(g->find("cell"), grid.cell);
            ok = ok && count != nullptr && count->type() == core::json::Type::Array && count->as_array().size() == 2 && count->as_array()[0].type() == core::json::Type::Int && count->as_array()[1].type() == core::json::Type::Int;
            if (ok) {
                const std::int64_t cx = count->as_array()[0].as_int(), cz = count->as_array()[1].as_int();
                ok = cx > 0 && cz > 0 && cx <= kMaxGridCount && cz <= kMaxGridCount;
                grid.count_x = ok ? static_cast<std::uint32_t>(cx) : 1;
                grid.count_z = ok ? static_cast<std::uint32_t>(cz) : 1;
            }
            if (const core::json::Value* k = g->find("key"); ok && k != nullptr) grid.key = k->as_string();
        }
        std::string why = "grid {origin [x, z], cell, count [nx, nz], key}";
        if (ok && !grid.valid(why)) ok = false;
        if (ok) grid_ = grid;
        else issues.push_back(left_out(Issue{file, "", "", "grid", "grid {origin [x, z], cell, count [nx, nz], key}", "a world without a valid grid: " + why + "; one 512 m cell assumed"}));
        if (const core::json::Value* l = scene.find("layers"); l != nullptr && l->type() == core::json::Type::Array)
            for (const core::json::Value& n : l->as_array()) {
                if (n.type() != core::json::Type::String || n.as_string().empty()) continue;
                if (n.as_string().find('@') != std::string::npos || std::find(layers_.begin(), layers_.end(), n.as_string()) != layers_.end())
                    issues.push_back(left_out(Issue{file, "", "", "layers", "unique layer names without '@'", "layer " + n.as_string() + " is dropped"}));
                else layers_.push_back(n.as_string());
            }
        if (layers_.size() > 32) { issues.push_back(left_out(Issue{file, "", "", "layers", "at most 32 layer names", "layers past the 32nd are dropped"})); layers_.resize(32); }
        if (const core::json::Value* t = scene.find("terrain")) {
            WorldTerrain terrain;
            terrain.set = true;
            const core::json::Value* s = t->type() == core::json::Type::Object ? t->find("samples") : nullptr;
            bool fine = s != nullptr && s->type() == core::json::Type::Int && s->as_int() > 0 && s->as_int() <= kMaxHeightSamples;
            if (fine) terrain.samples = static_cast<std::uint32_t>(s->as_int());
            fine = fine && number(t->find("base"), terrain.base) && number(t->find("quantum"), terrain.quantum);
            if (const core::json::Value* l = fine ? t->find("layers") : nullptr; l != nullptr) {
                fine = l->type() == core::json::Type::Array;
                for (std::size_t i = 0; fine && i < l->as_array().size(); ++i) {
                    fine = l->as_array()[i].type() == core::json::Type::String;
                    if (fine) terrain.layers.push_back(l->as_array()[i].as_string());
                }
            }
            if (const core::json::Value* l = fine ? t->find("layer_materials") : nullptr; l != nullptr) {
                fine = l->type() == core::json::Type::Array;
                for (std::size_t i = 0; fine && i < l->as_array().size(); ++i) {
                    const core::json::Value& m = l->as_array()[i];
                    fine = m.type() == core::json::Type::String && m.as_string().size() <= 16 && m.as_string().find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
                    if (fine) terrain.layer_materials.push_back(m.as_string().empty() ? 0 : std::strtoull(m.as_string().c_str(), nullptr, 16));
                }
            }
            if (const core::json::Value* sv = fine ? t->find("survey") : nullptr; sv != nullptr) {
                fine = sv->type() == core::json::Type::Object;
                if (fine) {
                    terrain.survey.set = true;
                    const core::json::Value* crs = sv->find("crs");
                    fine = crs != nullptr && crs->type() == core::json::Type::Int && crs->as_int() > 0 && crs->as_int() <= 0xFFFFFFFFLL;
                    if (fine) terrain.survey.crs = static_cast<std::uint32_t>(crs->as_int());
                    const core::json::Value* org = fine ? sv->find("origin") : nullptr;
                    fine = fine && org != nullptr && org->type() == core::json::Type::Array && org->as_array().size() == 2 &&
                           number(&org->as_array()[0], terrain.survey.origin_east) && number(&org->as_array()[1], terrain.survey.origin_north);
                    if (const core::json::Value* sc = fine ? sv->find("scale") : nullptr; sc != nullptr) fine = number(sc, terrain.survey.scale);
                    if (const core::json::Value* cv = fine ? sv->find("convergence") : nullptr; cv != nullptr) fine = number(cv, terrain.survey.convergence);
                    if (const core::json::Value* cr = fine ? sv->find("credit") : nullptr; cr != nullptr) {
                        fine = cr->type() == core::json::Type::String;
                        if (fine) terrain.survey.credit = cr->as_string();
                    }
                }
            }
            std::string reason = "terrain {samples, base, quantum, layers, layer_materials}";
            if (fine && !terrain.valid(reason)) fine = false;
            if (fine) terrain_ = std::move(terrain);
            else issues.push_back(left_out(Issue{file, "", "", "terrain", "terrain {samples, base, quantum, layers}", "a malformed terrain block: " + reason + "; the world has no terrain"}));
        }
        if (const core::json::Value* v = scene.find("vegetation")) {
            const core::json::Value* t = v->type() == core::json::Type::Object ? v->find("table") : nullptr;
            const bool fine = t != nullptr && t->type() == core::json::Type::String && !t->as_string().empty() && t->as_string().find('\\') == std::string::npos;
            if (fine) vegetation_table_ = t->as_string();
            else issues.push_back(left_out(Issue{file, "", "", "vegetation", "vegetation {table}", "a malformed vegetation block: the table is no relative path; the world has no cells"}));
        }
    }
    if (kind_ == DocumentKind::Chunk) {
        if (const core::json::Value* l = scene.find("layer")) layer_ = l->as_string();
        if (const core::json::Value* a = scene.find("always_loaded")) always_loaded_ = a->type() == core::json::Type::Bool && a->as_bool();
        if (const core::json::Value* b = scene.find("bounds")) {
            ChunkBounds cb;
            cb.set = triple(b->find("min"), cb.min) && triple(b->find("max"), cb.max) && cb.min[0] <= cb.max[0] && cb.min[1] <= cb.max[1] && cb.min[2] <= cb.max[2];
            if (cb.set) bounds_ = cb;
            else issues.push_back(left_out(Issue{file, "", "", "bounds", "bounds {min [x, y, z], max [x, y, z]} with min <= max", "malformed bounds ignored"}));
        }
        if (const core::json::Value* ps = scene.find("portals"); ps != nullptr && ps->type() == core::json::Type::Array) {
            std::size_t at = 0;
            for (const core::json::Value& pv : ps->as_array()) {
                const std::string field = "portals[" + std::to_string(at++) + "]";
                ChunkPortal p;
                const core::json::Value* to = pv.find("to");
                const core::json::Value* kind = pv.find("kind");
                const core::json::Value* frame = pv.find("frame");
                const core::json::Value* rot = frame != nullptr ? frame->find("rotation") : nullptr;
                bool ok = pv.type() == core::json::Type::Object && to != nullptr && to->type() == core::json::Type::String && !to->as_string().empty();
                if (ok) p.to = to->as_string();
                ok = ok && kind != nullptr && kind->type() == core::json::Type::String && (kind->as_string() == "door" || kind->as_string() == "teleporter");
                if (ok) p.kind = kind->as_string() == "door" ? PortalKind::Door : PortalKind::Teleporter;
                ok = ok && frame != nullptr && triple(frame->find("position"), p.position);
                if (ok && rot != nullptr) {
                    ok = rot->type() == core::json::Type::Array && rot->as_array().size() == 4;
                    for (std::size_t i = 0; ok && i < 4; ++i) ok = number(&rot->as_array()[i], p.rotation[i]);
                }
                if (const core::json::Value* ap = pv.find("aperture"); ok && ap != nullptr && ap->type() == core::json::Type::Array) {
                    for (const core::json::Value& q : ap->as_array()) {
                        double u = 0, v = 0;
                        if (q.type() != core::json::Type::Array || q.as_array().size() != 2 || !number(&q.as_array()[0], u) || !number(&q.as_array()[1], v)) { ok = false; break; }
                        p.aperture.emplace_back(u, v);
                    }
                }
                ok = ok && p.aperture.size() >= 3;
                if (ok && p.kind == PortalKind::Teleporter) ok = triple(pv.find("destination"), p.destination);
                if (ok) portals_.push_back(std::move(p));
                else issues.push_back(left_out(Issue{file, "", "", field, "a portal {to, kind door|teleporter, frame {position, rotation}, aperture [[x, y], ...] of 3 or more points, destination for a teleporter}", "malformed portal ignored"}));
            }
        }
    }
}

bool Document::save(std::string_view directory, std::vector<Issue>& issues, bool durable, FileHashes* written) const { return write_folder(nullptr, {}, platform::normalize(directory), issues, durable, written); }

bool Document::save(const std::shared_ptr<const platform::ResolvedRoot>& root, std::string_view relative, std::vector<Issue>& issues, bool durable, FileHashes* written) const {
    std::string dir, error;
    if (root == nullptr || !root->inside(relative, dir, error)) { issues.push_back(Issue{std::string(relative), "", "", "", "a folder inside the project", root == nullptr ? "no root" : error}); return false; }
    return write_folder(root.get(), relative, dir, issues, durable, written);
}

bool Document::write_folder(const platform::ResolvedRoot* root, std::string_view relative, std::string_view dir, std::vector<Issue>& issues, bool durable, FileHashes* written) const {
    JAGE_PROFILE_ZONE("scene.save", "scene");
    const std::string rel(relative);
    std::string objects = platform::join(dir, "objects"), scene_file = platform::join(dir, file_name()), error;
    if (root != nullptr) {
        if (!root->inside(rel + "/objects", objects, error)) { issues.push_back(Issue{platform::join(dir, "objects"), "", "", "", "a folder inside the project", error}); return false; }
        if (!root->inside(rel + "/" + file_name(), scene_file, error)) { issues.push_back(Issue{platform::join(dir, file_name()), "", "", "", "a file inside the project", error}); return false; }
    }
    if (!platform::create_directories(objects)) { issues.push_back(Issue{std::string(dir), "", "", "", "", "cannot create the scene directory"}); return false; }
    // write what belongs, remove object files that no longer do; a link at an entry is replaced, never read or written through
    std::unordered_set<std::string> keep;
    std::vector<platform::FileInfo> before;
    if (!list_objects(objects, before, issues)) return false;
    std::unordered_map<std::string, bool> listed;  // each listed entry and whether it is a link: replaced, never compared through
    listed.reserve(before.size());
    for (const platform::FileInfo& fi : before) listed.emplace(fi.name, fi.link);
    const core::json::Value scene = scene_json();
    std::string scene_text = core::json::write(scene) + "\n", existing;
    const bool scene_there = platform::read_text(scene_file, existing);
    bool scene_same = scene_there && existing == scene_text, all_same = scene_same;
    struct Own { LocalId root; std::string name, text, there; bool same = false, read = false; };  // `there`: what the file says, of one that is not the same
    std::vector<Own> own;
    own.reserve(roots_.size());
    for (const LocalId r : roots_) {
        Own o{r, r.str() + ".json", core::json::write(entity_json(r)) + "\n", {}};
        const std::string file = platform::join(objects, o.name);
        // a name the listing spells otherwise (a case-insensitive file system) is examined itself, as the load does
        const auto seen = listed.find(o.name);
        const bool is_link = root != nullptr && (seen != listed.end() ? seen->second : platform::is_link(file));
        o.read = !is_link && platform::read_text(file, o.there);
        o.same = o.read && o.there == o.text;
        if (o.same) o.there = std::string();
        all_same = all_same && o.same;
        keep.insert(o.name);
        own.push_back(std::move(o));
    }
    const auto leaves = [&](const platform::FileInfo& fi) { return !fi.directory && platform::extension(fi.name) == ".json" && !keep.contains(fi.name); };
    // its own folder gets what was edited, and an object that moved takes its text along
    if (!all_same && scene_there && !whole_ && dir == directory_) {
        if (detail::FiledText filed(existing); filed.usable()) {
            for (const Own& o : own) if (!o.same && o.read) filed.add("objects/" + o.name, o.there);
            for (const platform::FileInfo& fi : before)
                if (std::string text; leaves(fi) && !fi.link && platform::read_text(platform::join(objects, fi.name), text)) filed.add("objects/" + fi.name, std::move(text));
            scene_text = filed.scene_text(scene);
            scene_same = scene_text == existing;
            for (Own& o : own) {
                if (o.same) continue;
                o.text = filed.object_text(*this, o.root);
                o.same = o.read && o.text == o.there;
            }
        }
    }
    // every file a save would replace or remove is asked before the first one changes
    if (!scene_same && hold(file_name(), scene_file, false, issues) == Hold::Refused) return false;
    for (const Own& o : own) if (!o.same && hold("objects/" + o.name, platform::join(objects, o.name), false, issues) == Hold::Refused) return false;
    for (const platform::FileInfo& fi : before) if (leaves(fi) && hold("objects/" + fi.name, platform::join(objects, fi.name), true, issues) == Hold::Refused) return false;
    for (const Own& o : own) {
        const std::string file = platform::join(objects, o.name);
        if (!o.same && !write_object(file, o.text, durable)) { issues.push_back(Issue{file, o.name.substr(0, o.name.size() - 5), "", "", "", "cannot write"}); return false; }
        if (written != nullptr) (*written)["objects/" + o.name] = file_hash(o.text);
    }
    std::vector<platform::FileInfo> files;
    if (!list_objects(objects, files, issues)) return false;
    for (const platform::FileInfo& fi : files) {
        if (!leaves(fi)) continue;
        const std::string file = platform::join(objects, fi.name);
        const Hold held = hold("objects/" + fi.name, file, true, issues);
        if (held == Hold::Refused) return false;
        if (held == Hold::Stays) {
            if (std::string kept; written != nullptr && !fi.link && platform::read_text(file, kept)) (*written)["objects/" + fi.name] = file_hash(kept);
            keep.insert(fi.name);
            continue;
        }
        if (!platform::remove_file(file)) { issues.push_back(Issue{file, "", "", "", "", "cannot remove the file of a deleted object"}); return false; }
        if (written != nullptr) written->erase("objects/" + fi.name);
    }
    if (!scene_same && !write_object(scene_file, scene_text, durable)) { issues.push_back(Issue{scene_file, "", "", "", "", "cannot write"}); return false; }
    if (written != nullptr) {
        (*written)[file_name()] = file_hash(scene_text);
        std::erase_if(*written, [&](const auto& f) { return f.first != file_name() && !keep.contains(f.first.substr(f.first.rfind('/') + 1)); });
    }
    if (dir == directory_) own_root_files();
    return true;
}

std::string Document::object_text(LocalId root, std::string_view scene_file, std::string_view object_file) const {
    detail::FiledText filed(scene_file);
    if (whole_ || !filed.usable()) return core::json::write(entity_json(root)) + "\n";
    filed.add("objects/" + root.str() + ".json", std::string(object_file));
    return filed.object_text(*this, root);
}

bool Document::changed_files(std::string_view directory, const FileHashes& on_disk, const OlderForms& older, std::vector<FileChange>& out, std::vector<Issue>& issues) const {
    out.clear();
    std::unordered_set<std::string> keep;
    const auto hash_of = [&](const std::string& name) { const auto it = on_disk.find(name); return it != on_disk.end() ? it->second : 0; };
    const auto held = [&](const std::string& name, bool removes) { return hold(name, platform::join(directory, name), removes, issues); };
    const auto refused = [&] { out.clear(); return false; };
    // the text of a file as `on_disk` knows it, none of one another program wrote since
    const auto known = [&](const std::string& name, std::string& text) { return hash_of(name) != 0 && platform::read_text(platform::join(directory, name), text) && file_hash(text) == hash_of(name); };
    const core::json::Value scene = scene_json();
    FileChange scene_change{file_name(), core::json::write(scene) + "\n", hash_of(file_name()), false};
    struct Own { LocalId root; FileChange change; };
    std::vector<Own> own;  // the objects whose file is not in today's form
    for (const LocalId r : roots_) {
        const std::string file = r.str() + ".json", name = "objects/" + file;
        std::string text = core::json::write(entity_json(r)) + "\n";
        const std::uint64_t is = hash_of(name), wanted = file_hash(text);
        keep.insert(file);
        if (is == wanted) continue;
        if (const auto it = older.find(name); is != 0 && it != older.end() && it->second.file == is && it->second.text == wanted) continue;
        own.push_back(Own{r, FileChange{name, std::move(text), is, false}});
    }
    std::vector<platform::FileInfo> files;
    std::vector<Issue> unlisted;
    const bool listed = list_objects(platform::join(directory, "objects"), files, unlisted);
    std::erase_if(files, [&](const platform::FileInfo& fi) { return fi.directory || platform::extension(fi.name) != ".json" || keep.contains(fi.name); });
    const bool scene_same = scene_change.before == file_hash(scene_change.text);
    if (std::string text; !whole_ && (!own.empty() || !scene_same) && known(scene_change.name, text)) {
        if (detail::FiledText filed(text); filed.usable()) {
            for (const Own& o : own) if (std::string object; known(o.change.name, object)) filed.add(o.change.name, std::move(object));
            for (const platform::FileInfo& fi : files) if (std::string object; !fi.link && known("objects/" + fi.name, object)) filed.add("objects/" + fi.name, std::move(object));
            scene_change.text = filed.scene_text(scene);
            for (Own& o : own) o.change.text = filed.object_text(*this, o.root);
        }
    }
    for (Own& o : own) {
        if (o.change.before == file_hash(o.change.text)) continue;
        if (held(o.change.name, false) == Hold::Refused) return refused();
        out.push_back(std::move(o.change));
    }
    if (!listed) { issues.insert(issues.end(), unlisted.begin(), unlisted.end()); return refused(); }
    for (const platform::FileInfo& fi : files) {
        const std::string name = "objects/" + fi.name;
        const Hold h = held(name, true);
        if (h == Hold::Refused) return refused();
        if (h == Hold::None) out.push_back({name, {}, hash_of(name), true});
    }
    if (scene_change.before != file_hash(scene_change.text)) {
        if (held(file_name(), false) == Hold::Refused) return refused();
        out.push_back(std::move(scene_change));
    }
    return true;
}

OlderForms Document::older_forms() const {
    OlderForms out;
    if (rewrites_ || whole_) return out;
    for (const LocalId r : roots_) {
        const std::string name = "objects/" + r.str() + ".json";
        const auto it = files_.find(name);
        if (it == files_.end() || std::find(renamed_.begin(), renamed_.end(), r) != renamed_.end()) continue;
        if (const std::uint64_t text = file_hash(core::json::write(entity_json(r)) + "\n"); text != it->second) out[name] = {it->second, text};
    }
    return out;
}

std::vector<DocumentFile> document_files(std::string_view directory, std::vector<std::string>* others, bool* whole) {
    std::vector<DocumentFile> out;
    const std::string folder = platform::normalize(directory);
    for (const char* name : {"scene.json", "chunk.json"})
        if (platform::FileInfo fi; platform::stat(platform::join(folder, name), fi) && !fi.directory) {
            if (out.empty()) out.push_back({name, fi.size, fi.modified_ns}); else if (others != nullptr) others->emplace_back(name);
        }
    std::vector<platform::FileInfo> objects;
    const bool read = platform::list_if_there(platform::join(folder, "objects"), objects);
    if (whole != nullptr) *whole = read;
    for (const platform::FileInfo& fi : objects)
        if (!fi.directory && platform::extension(fi.name) == ".json") {
            if (!fi.link) out.push_back({"objects/" + fi.name, fi.size, fi.modified_ns}); else if (others != nullptr) others->push_back("objects/" + fi.name);
        }
    return out;
}

bool Document::save() const {
    std::vector<Issue> issues;
    return save(issues);
}

bool Document::save(std::vector<Issue>& issues) const {
    if (root_ != nullptr) return save(root_, relative_, issues);
    return !directory_.empty() && save(directory_, issues);
}

void validate_component(const Document& doc, const Entity* owner, const std::string& type, const core::json::Value& value,
                        std::vector<Issue>& issues) {
    const bool singleton = owner == nullptr;
    const std::string entity = owner != nullptr ? owner->name : std::string();
    const auto add = [&](Issue i) { issues.push_back(owner != nullptr ? object_issue(owner->stable, std::move(i)) : std::move(i)); };
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr || (singleton && !st->is_component)) { add(Issue{std::string(doc.directory()), entity, type, "", "a registered component type", singleton ? "unknown singleton" : "unknown component"}); return; }
    std::vector<std::uint8_t> storage(st->size);
    if (st->copy != nullptr) st->copy(storage.data(), st->defaults); else std::memcpy(storage.data(), st->defaults, st->size);
    std::vector<schema::Issue> si;
    core::json::Value v = value;
    (void)schema::from_json(*st, v, storage.data(), si, scene_ref_codec());
    for (const schema::Issue& s : si) issues.push_back(of_component(std::string(doc.directory()), owner, type, s));
    if (st->destroy != nullptr) st->destroy(storage.data());
}

void Document::validate(std::vector<Issue>& issues) const {
    for (const LocalId id : all()) {
        const auto found = entities_.find(id);
        if (found == entities_.end()) continue;  // all() lists only ids the map holds; one lookup, never .at()
        const Entity& e = found->second;
        for (const auto& [type, value] : e.components) validate_component(*this, &e, type, value, issues);
        if (const auto ait = e.components.find("AffineTransform"); ait != e.components.end()) {
            double m[12] = {};
            if (!read_affine_json(ait->second, m) || !affine_matrix_valid(m))
                issues.push_back(object_issue(e.stable, Issue{std::string(directory_), e.name, "AffineTransform", "matrix", "12 finite entries with a non-singular 3x3", "non-finite or singular AffineTransform matrix"}));
        }
        if (const auto wit = e.components.find("WorldPosition"); space_ == WorldSpace::Geodetic && wit != e.components.end()) {
            const core::json::Value* at = wit->second.find("ecef");
            bool placed = false;
            if (at != nullptr && at->type() == core::json::Type::Array) for (const core::json::Value& axis : at->as_array()) placed = placed || axis.as_double() != 0;
            if (!placed) issues.push_back(Issue{std::string(directory_), e.name, "WorldPosition", "ecef", "a place on the earth", "it stands at the earth's centre: its place was never set"});
        }
        if (const auto panel = e.components.find("WorldPanel"); panel != e.components.end()) {
            const auto* density = panel->second.find("pixels_per_metre");
            const auto* size = panel->second.find("size");
            const double scale = density && density->is_number() ? density->as_double() : 512;
            if (size && size->type() == core::json::Type::Array) for (const auto& side : size->as_array()) {
                if (!side.is_number() || (side.as_double() > 0 && side.as_double() * scale <= 4096)) continue;
                issues.push_back(object_issue(e.stable, Issue{std::string(directory_), e.name, "WorldPanel", "size", "1 to 4096 layout points per side", "Set positive dimensions and reduce size or pixels_per_metre to fit 4096 points per side."}));
                break;
            }
        }
        if (const auto cit = e.components.find("Collider"); cit != e.components.end()) {
            bool curved = false;
            if (const core::json::Value* sv = cit->second.find("shape")) {
                if (sv->type() == core::json::Type::String) {
                    const std::string& name = sv->as_string();
                    curved = name == "Sphere" || name == "Capsule" || name == "Cylinder";
                } else if (sv->is_number()) {
                    const std::int64_t k = sv->as_int();
                    curved = k == 1 || k == 2 || k == 3;
                }
            }
            if (curved) {
                bool has_affine = false;
                for (const Entity* cur = &e; cur != nullptr; cur = cur->parent.valid() ? find(cur->parent) : nullptr)
                    if (cur->components.contains("AffineTransform")) { has_affine = true; break; }
                if (has_affine) {
                    Mat4 w = document_world_matrix(*this, id);
                    if (const core::json::Value* rv = cit->second.find("rotation"); rv != nullptr && rv->type() == core::json::Type::Array && rv->as_array().size() == 4) {
                        const schema::Quat rq{static_cast<float>(rv->as_array()[0].as_double()), static_cast<float>(rv->as_array()[1].as_double()),
                                              static_cast<float>(rv->as_array()[2].as_double()), static_cast<float>(rv->as_array()[3].as_double())};
                        w = w * Mat4::rotation(rq);
                    }
                    const double m[12] = {static_cast<double>(w.at(0, 0)), static_cast<double>(w.at(1, 0)), static_cast<double>(w.at(2, 0)),
                                          static_cast<double>(w.at(0, 1)), static_cast<double>(w.at(1, 1)), static_cast<double>(w.at(2, 1)),
                                          static_cast<double>(w.at(0, 2)), static_cast<double>(w.at(1, 2)), static_cast<double>(w.at(2, 2)), 0.0, 0.0, 0.0};
                    if (affine_linear_shear(m) > 1e-5)
                        issues.push_back(object_issue(e.stable, Issue{std::string(directory_), e.name, "Collider", "shape", "Mesh, Convex or Box for a sheared AffineTransform", "sheared Sphere, Capsule or Cylinder collider under AffineTransform is not supported"}));
                }
            }
        }
        if (e.prefab != nullptr && e.prefab->path.empty()) issues.push_back(object_issue(e.stable, Issue{std::string(directory_), e.name, "", "prefab.path", "a prefab directory", "instance without a prefab path"}));
    }
    for (const auto& [type, value] : singletons_) validate_component(*this, nullptr, type, value, issues);
}

std::uint64_t Document::content_hash() const {
    std::uint64_t h = core::fnv1a64(core::json::write(scene_json()));
    for (const LocalId r : roots_) h = core::hash_combine(h, core::fnv1a64(core::json::write(entity_json(r))));
    return h;
}

}  // namespace jage::scene
