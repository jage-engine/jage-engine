#include "object_brush_set.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>
#include <set>

#include "jage/core/content_hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor::brush {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
constexpr std::string_view kFolder = "assets/paint", kEnding = ".paint.json";
constexpr std::int64_t kVersion = 1;

// As a person writes it: 0.85, not the double next to the float.
Value number(float v) {
    double d = static_cast<double>(v);
    (void)core::json::read_number(core::json::shortest_number(v), d);
    return Value(d);
}
Value range_json(const Range& r) { return Value(Array{number(r.low), number(r.high)}); }

struct Number { std::string_view key; float Entry::* field; float low, high; };
constexpr Number kNumbers[] = {
    {"share", &Entry::share, 0, 1},   {"spacing", &Entry::spacing, 0.1f, 200}, {"room", &Entry::room, 0, 100}, {"turn", &Entry::turn, 0, 180},
    {"tilt", &Entry::tilt, 0, 90},    {"sink", &Entry::sink, -10, 10},         {"follow", &Entry::follow, 0, 1},
};
struct Limits { std::string_view key; Range Entry::* field; float low, high; };
constexpr Limits kRanges[] = {
    {"scale", &Entry::scale, 0.01f, 100}, {"slope", &Entry::slope, 0, 90}, {"height", &Entry::height, -kNoHeight, kNoHeight}, {"water", &Entry::water, 0, 1000},
};
}  // namespace

bool good_set_name(std::string_view name, std::string& error) {
    if (!name.empty() && name.size() <= 64 && name.front() != ' ' && name.back() != ' ' &&
        std::all_of(name.begin(), name.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '_'; })) return true;
    error = "a paint set's name holds up to 64 letters, digits, spaces, - and _";
    return false;
}
std::string set_path(std::string_view name) { return std::string(kFolder) + "/" + std::string(name) + std::string(kEnding); }

std::string sets_folder(const Session& s) {
    std::string full, error;
    return s.project() != nullptr && project_path(s, {}, kFolder, full, error) ? full : std::string();
}

SetFiles read_sets(const std::string& folder) {
    SetFiles out;
    std::vector<platform::FileInfo> files;
    if (folder.empty() || !platform::is_directory(folder) || !platform::list_directory(folder, files)) return out;
    for (const platform::FileInfo& f : files) {
        if (f.directory || !f.name.ends_with(kEnding) || f.name.size() <= kEnding.size()) continue;
        const std::string name = f.name.substr(0, f.name.size() - kEnding.size());
        PaintSet set;
        std::string text, error;
        set.name = name;
        out.names.push_back(name);
        if (!good_set_name(name, error)) {}
        else if (!platform::read_text(platform::join(folder, f.name), text)) error = "it cannot be read";
        else if (read_set(text, set, error)) { out.sets.emplace(name, std::move(set)); continue; }
        out.refused.emplace(name, set_path(name) + ": " + error);
    }
    std::sort(out.names.begin(), out.names.end());
    return out;
}

namespace {
// The kind a part of the name says, German compounds among them; nothing where it says none.
std::optional<Kind> kind_said(std::string_view path) {
    const std::size_t from = path.find_last_of('/');
    std::string name(from == std::string_view::npos ? path : path.substr(from + 1));
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto says = [&](std::initializer_list<std::string_view> words) { return std::any_of(words.begin(), words.end(), [&](std::string_view w) { return name.find(w) != std::string::npos; }); };
    if (says({"rock", "stone", "boulder", "cliff", "fels", "stein"})) return Kind::Rock;
    if (says({"fern", "grass", "flower", "moss", "mushroom", "nettle", "clover", "undergrowth", "farn", "gras", "blume", "pilz"})) return Kind::Undergrowth;
    if (says({"bush", "shrub", "hedge", "bramble", "dogwood", "busch", "strauch"})) return Kind::Bush;
    if (says({"tree", "pine", "oak", "beech", "birch", "fir", "spruce", "larch", "maple", "willow", "palm", "baum"})) return Kind::Tree;
    return std::nullopt;
}

// Whether one of `words` is a whole word of the name; words end at what is no letter and before a capital after a small letter.
bool has_word(std::string_view path, std::initializer_list<std::string_view> words) {
    const std::string_view name = path.substr(path.find_last_of('/') + 1);
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    std::string word;
    for (std::size_t i = 0; i <= name.size(); ++i) {
        const char c = i < name.size() ? name[i] : '/';
        const bool letter = lower(c) || upper(c) || static_cast<unsigned char>(c) >= 0x80;
        if (!letter || (upper(c) && i > 0 && lower(name[i - 1]))) {
            if (std::find(words.begin(), words.end(), word) != words.end()) return true;
            word.clear();
        }
        if (letter) word += static_cast<char>(upper(c) ? c - 'A' + 'a' : c);
    }
    return false;
}

// Whether the name says that the thing lies; a plant has a trunk, branches and leaves while it stands.
bool lies(std::string_view path) {
    if (has_word(path, {"fallen", "log", "driftwood", "litter"})) return true;
    return !kind_said(path).has_value() && has_word(path, {"trunk", "branch", "twig", "leaves", "stamm", "zweig"});
}
}  // namespace

Kind kind_of_prefab(std::string_view path) noexcept { return kind_said(path).value_or(Kind::Bush); }

Entry entry_of(std::string_view prefab) {
    Entry e = entry_of(prefab, kind_of_prefab(prefab));
    if (e.kind != Kind::Rock && lies(prefab)) e.follow = 1;
    return e;
}

Entry entry_of(std::string_view prefab, Kind kind) {
    Entry e;
    e.prefab = std::string(prefab);
    std::string_view name = prefab.substr(prefab.find_last_of('/') + 1);
    e.name = std::string(name.substr(0, name.find('.')));
    e.kind = kind;
    switch (kind) {
        case Kind::Tree: break;
        case Kind::Rock: e.spacing = 4; e.room = 0.8f; e.tilt = 12; e.sink = 0.15f; e.follow = 0.7f; e.slope = {0, 60}; break;
        case Kind::Bush: e.spacing = 2; e.room = 0.4f; e.tilt = 5; e.slope = {0, 45}; break;
        case Kind::Undergrowth: e.spacing = 0.8f; e.room = 0.15f; e.tilt = 6; e.slope = {0, 50}; break;
    }
    return e;
}

Value entry_json(const Entry& e) {
    Object o;
    o.emplace_back("name", Value(e.name));
    o.emplace_back("prefab", Value(e.prefab));
    o.emplace_back("kind", Value(kind_name(e.kind)));
    for (const Number& n : kNumbers) o.emplace_back(std::string(n.key), number(e.*n.field));
    for (const Limits& r : kRanges) if (r.key != "height" || e.height != Range{-kNoHeight, kNoHeight}) o.emplace_back(std::string(r.key), range_json(e.*r.field));
    Array layers;
    for (const std::string& l : e.layers) layers.emplace_back(l);
    o.emplace_back("layers", Value(std::move(layers)));
    o.emplace_back("in_water", Value(e.in_water));
    return Value(std::move(o));
}

bool change_entry(const Value& fields, Entry& e, std::string& error) {
    if (fields.type() != Type::Object) { error = "an entry's fields are an object"; return false; }
    Entry next = e;
    for (const auto& [key, v] : fields.as_object()) {
        const std::string named = "'" + key + "'";
        if (key == "name" || key == "prefab") {
            if (v.type() != Type::String || v.as_string().empty() || v.as_string().size() > 256) { error = named + " is a text"; return false; }
            (key == "name" ? next.name : next.prefab) = v.as_string();
            continue;
        }
        if (key == "kind") {
            if (v.type() != Type::String || !parse_kind(v.as_string(), next.kind)) { error = "'kind' is tree, rock, bush or undergrowth"; return false; }
            continue;
        }
        if (key == "in_water") {
            if (v.type() != Type::Bool) { error = "'in_water' is true or false"; return false; }
            next.in_water = v.as_bool();
            continue;
        }
        if (key == "layers") {
            if (v.type() != Type::Array || !std::all_of(v.as_array().begin(), v.as_array().end(), [](const Value& x) { return x.type() == Type::String; })) { error = "'layers' is a list of terrain layer names"; return false; }
            next.layers.clear();
            for (const Value& x : v.as_array()) next.layers.push_back(x.as_string());
            continue;
        }
        if (const auto* n = std::find_if(std::begin(kNumbers), std::end(kNumbers), [&](const Number& x) { return x.key == key; }); n != std::end(kNumbers)) {
            const double d = v.is_number() ? v.as_double() : std::nan("");
            if (!(d >= static_cast<double>(n->low) && d <= static_cast<double>(n->high))) { error = named + " is a number from " + core::json::shortest_number(n->low) + " to " + core::json::shortest_number(n->high); return false; }
            next.*n->field = static_cast<float>(d);
            continue;
        }
        if (const auto* r = std::find_if(std::begin(kRanges), std::end(kRanges), [&](const Limits& x) { return x.key == key; }); r != std::end(kRanges)) {
            const bool pair = v.type() == Type::Array && v.as_array().size() == 2 && v.as_array()[0].is_number() && v.as_array()[1].is_number();
            const double low = pair ? v.as_array()[0].as_double() : 0, high = pair ? v.as_array()[1].as_double() : -1;
            const bool open = key == "water" && high == 0;
            if (!pair || !(low >= static_cast<double>(r->low) && high <= static_cast<double>(r->high) && (low <= high || open))) {
                error = named + " is [low, high] from " + core::json::shortest_number(r->low) + " to " + core::json::shortest_number(r->high);
                return false;
            }
            next.*r->field = {static_cast<float>(low), static_cast<float>(high)};
            continue;
        }
        error = "an entry has no " + named + ": name, prefab, kind, share, spacing, room, turn, tilt, sink, follow, scale, slope, height, water, layers, in_water";
        return false;
    }
    e = std::move(next);
    return true;
}

Value set_json(const PaintSet& set) {
    Array entries;
    for (const Entry& e : set.entries) entries.push_back(entry_json(e));
    return Value(Object{{"format", Value("jage-paint-set")}, {"version", Value(kVersion)}, {"entries", Value(std::move(entries))}});
}

bool read_set(std::string_view text, PaintSet& out, std::string& error) {
    Value v;
    core::json::ParseError wrong;
    if (!core::json::parse(text, v, wrong)) { error = wrong.message; return false; }
    const Value *entries = v.find("entries"), *version = v.find("version");
    if (entries == nullptr || entries->type() != Type::Array) { error = "it has no list of entries"; return false; }
    if (version != nullptr && version->is_number() && version->as_int() > kVersion) { error = "a newer engine wrote it"; return false; }
    std::vector<Entry> read;
    std::set<std::string> names;
    for (const Value& x : entries->as_array()) {
        Kind kind = Kind::Tree;
        const Value *prefab = x.find("prefab"), *said = x.find("kind");
        if (prefab == nullptr || prefab->type() != Type::String) { error = "an entry names no prefab"; return false; }
        const bool stated = said != nullptr && said->type() == Type::String && parse_kind(said->as_string(), kind);
        Entry e = stated ? entry_of(prefab->as_string(), kind) : entry_of(prefab->as_string());
        if (!change_entry(x, e, error)) { error = e.name + ": " + error; return false; }
        if (!names.insert(e.name).second) { error = "two entries are named " + e.name; return false; }
        read.push_back(std::move(e));
    }
    out.entries = std::move(read);
    return true;
}

bool load_set(const Session& s, std::string_view name, PaintSet& out, std::string& error) {
    std::string full, text;
    if (!good_set_name(name, error) || !project_path(s, "set", set_path(name), full, error)) return false;
    if (!platform::exists(full) || platform::is_directory(full) || !platform::read_text(full, text)) { error = "no paint set " + std::string(name) + " at " + set_path(name); return false; }
    if (!read_set(text, out, error)) { error = set_path(name) + ": " + error; return false; }
    out.name = std::string(name);
    return true;
}

bool plan_set(const Session& s, const PaintSet& set, bool fresh, FilePlan& plan, std::string& error) {
    std::string full, text;
    if (!good_set_name(set.name, error) || !project_path(s, "set", set_path(set.name), full, error)) return false;
    std::optional<core::ContentHash> before;
    if (platform::exists(full)) {
        if (fresh) { error = "there is a paint set " + set.name + " already"; return false; }
        if (!platform::read_text(full, text)) { error = "cannot read " + set_path(set.name); return false; }
        before = core::content_hash(std::string_view(text));
    }
    plan.write(set_path(set.name), core::json::write(set_json(set)), before);
    return true;
}
bool plan_set_removal(const Session& s, std::string_view name, FilePlan& plan, std::string& error) {
    std::string full;
    if (!good_set_name(name, error) || !project_path(s, "set", set_path(name), full, error)) return false;
    if (!platform::exists(full)) { error = "no paint set " + std::string(name) + " at " + set_path(name); return false; }
    plan.remove(set_path(name));
    return true;
}

}  // namespace jage::editor::brush
