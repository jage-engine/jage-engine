// packs.json: parsing, the default layout and the assignment of items to packs (manual 28).
#include "jage/build/packs.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Type;
using core::json::Value;

bool glob(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') { star = p++; mark = t; }
        else if (p < pattern.size() && pattern[p] == text[t]) { ++p; ++t; }
        else if (star != std::string_view::npos) { p = star + 1; t = ++mark; }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return o;
}

bool valid_name(std::string_view n) {
    if (n.empty() || n.size() > 64) return false;
    return std::all_of(n.begin(), n.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; });
}

// the pack whose part <n> the build writes as packs/<name>.jagepack, or empty
std::string_view part_of(std::string_view name) {
    const std::size_t dash = name.rfind('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 == name.size()) return {};
    const std::string_view n = name.substr(dash + 1);
    if (n[0] == '0' || n == "1" || !std::all_of(n.begin(), n.end(), [](char c) { return c >= '0' && c <= '9'; })) return {};
    return name.substr(0, dash);
}

// A size as bytes, or a string with a KiB, MiB or GiB suffix.
bool parse_size(const Value& v, std::uint64_t& out) {
    if (v.type() == Type::Int && v.as_int() >= 0) { out = static_cast<std::uint64_t>(v.as_int()); return true; }
    if (v.type() != Type::String) return false;
    const std::string& s = v.as_string();
    std::uint64_t unit = 1;
    std::string digits = s;
    for (const auto& [suffix, mult] : {std::pair<std::string_view, std::uint64_t>{"KiB", 1024}, {"MiB", kMiB}, {"GiB", kGiB}})
        if (s.ends_with(suffix)) { unit = mult; digits = s.substr(0, s.size() - suffix.size()); }
    if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    std::uint64_t n = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
    if (ec != std::errc() || end != digits.data() + digits.size() || n > UINT64_MAX / unit) return false;
    out = n * unit;
    return true;
}

bool parse_rules(const Value& v, std::string_view where, std::vector<PackRule>& out, std::vector<std::string>& issues) {
    if (v.type() != Type::Array) { issues.push_back(std::string(where) + " is not a list of rules"); return false; }
    for (const Value& r : v.as_array()) {
        if (r.type() != Type::Object || r.as_object().size() != 1) { issues.push_back(std::string(where) + ": a rule is an object with one key: region, folder, type, tag, list, chunk or all"); continue; }
        const auto& [k, val] = r.as_object().front();
        PackRule rule;
        if (k == "region") rule.by = PackRule::By::Region;
        else if (k == "folder") rule.by = PackRule::By::Folder;
        else if (k == "type") rule.by = PackRule::By::Type;
        else if (k == "tag") rule.by = PackRule::By::Tag;
        else if (k == "list") rule.by = PackRule::By::List;
        else if (k == "all") rule.by = PackRule::By::All;
        else if (k == "chunk") rule.by = PackRule::By::Chunk;
        else { issues.push_back(std::string(where) + ": unknown rule " + k); continue; }
        if (val.type() == Type::String) rule.values.push_back(val.as_string());
        else if (val.type() == Type::Array) { for (const Value& x : val.as_array()) if (x.type() == Type::String) rule.values.push_back(x.as_string()); }
        else if (rule.by != PackRule::By::All) { issues.push_back(std::string(where) + ": rule " + k + " takes a string or a list of strings"); continue; }
        out.push_back(std::move(rule));
    }
    return true;
}

PlatformPacking default_platform(std::string_view name) {
    PlatformPacking p;
    p.name = std::string(name);
    if (name == "android" || name == "ios") { p.chunk = kMobileChunk; p.align_from = kMobileAlignFrom; }
    return p;  // elsewhere Steam's 1 MiB chunks; packs of at most 1 GiB
}

}  // namespace

const PlatformPacking& PacksDocument::platform(std::string_view name) const JAGE_LIFETIMEBOUND {
    for (const PlatformPacking& p : platforms) if (p.name == name) return p;
    static thread_local PlatformPacking fallback;
    fallback = default_platform(name);
    return fallback;
}

bool parse_packs(const Value& v, PacksDocument& out, std::vector<std::string>& issues) {
    const std::size_t before = issues.size();
    out = PacksDocument{};
    out.from_file = true;
    if (v.type() != Type::Object) { issues.push_back("packs.json is not an object"); return false; }
    for (const auto& [k, val] : v.as_object()) {
        if (k == "format") { if (val.as_string() != "jage-packs") issues.push_back("packs.json format is not jage-packs"); }
        else if (k == "version") { if (val.as_int() != 1) issues.push_back("packs.json version " + std::to_string(val.as_int()) + " is not readable here"); }
        else if (k == "platforms") {
            if (val.type() != Type::Object) { issues.push_back("platforms is not an object"); continue; }
            for (const auto& [name, pv] : val.as_object()) {
                PlatformPacking p = default_platform(name);
                if (pv.type() != Type::Object) { issues.push_back("platform " + name + " is not an object"); continue; }
                for (const auto& [pk, x] : pv.as_object()) {
                    if (pk == "chunk") { p.align_from = 0; if (!parse_size(x, p.chunk) || p.chunk == 0 || (p.chunk & (p.chunk - 1)) != 0) issues.push_back("platform " + name + ": chunk is a power of two in bytes"); }
                    else if (pk == "align") { if (!parse_size(x, p.align) || p.align == 0 || (p.align & (p.align - 1)) != 0) issues.push_back("platform " + name + ": align is a power of two in bytes"); }
                    else if (pk == "limit") { if (!parse_size(x, p.limit) || p.limit == 0) issues.push_back("platform " + name + ": limit is a size"); }
                    else if (pk == "frozen_layout") p.frozen_layout = x.as_string();
                    else issues.push_back("platform " + name + ": unknown key " + pk);
                }
                if (p.align > p.chunk) issues.push_back("platform " + name + ": align is at most the chunk");
                if (p.align == p.chunk) p.align = 0;
                out.platforms.push_back(std::move(p));
            }
        } else if (k == "packs") {
            if (val.type() != Type::Array) { issues.push_back("packs is not a list"); continue; }
            out.own_packs = true;
            if (val.as_array().empty()) issues.push_back("packs is empty: without the key the default packs apply");
            for (const Value& pv : val.as_array()) {
                PackDecl d;
                if (pv.type() != Type::Object) { issues.push_back("a pack is not an object"); continue; }
                if (const Value* n = pv.find("name")) d.name = n->as_string();
                const std::string where = "pack " + (d.name.empty() ? std::string("(unnamed)") : d.name);
                if (!valid_name(d.name)) issues.push_back(where + ": the name is 1 to 64 of a-z, 0-9, _ and -");
                for (const auto& [pk, x] : pv.as_object()) {
                    if (pk == "name") continue;
                    if (pk == "include") (void)parse_rules(x, where + " include", d.include, issues);
                    else if (pk == "exclude") (void)parse_rules(x, where + " exclude", d.exclude, issues);
                    else if (pk == "platforms") { if (x.type() == Type::Array) for (const Value& s : x.as_array()) d.platforms.push_back(s.as_string()); else issues.push_back(where + ": platforms is a list"); }
                    else if (pk == "compression") {
                        if (x.type() != Type::Object) { issues.push_back(where + ": compression maps an item type to none or deflate"); continue; }
                        for (const auto& [type, c] : x.as_object()) {
                            Compression comp;
                            if (!parse_compression(c.as_string(), comp)) issues.push_back(where + ": compression of " + type + " is none or deflate");
                            else d.compression[type] = comp;
                        }
                    }
                    else if (pk == "max_size") { if (!parse_size(x, d.max_size)) issues.push_back(where + ": max_size is a size"); }
                    else if (pk == "encrypted") d.encrypted = x.as_bool();
                    else if (pk == "mod_visible") d.mod_visible = x.as_bool();
                    else if (pk == "ship") d.ship = x.as_bool();
                    else if (pk == "development") d.development = x.as_bool();
                    else issues.push_back(where + ": unknown key " + pk);
                }
                if (d.include.empty()) issues.push_back(where + ": no include rule");
                out.packs.push_back(std::move(d));
            }
        } else {
            issues.push_back("packs.json: unknown key " + k);
        }
    }
    for (const PackDecl& d : out.packs) {
        if (d.name == "jage")
            issues.push_back("pack jage: the name is the engine's: the build writes jage.shaders, jage.glyphs, jage.sprites and jage.textures-<format> itself, and a pack's "
                             "sprite and texture blobs go into <pack>.sprites and <pack>.textures-<format>, so this pack's would share the engine's packs and their key");
        const std::string_view whole = part_of(d.name);
        if (!whole.empty() && std::any_of(out.packs.begin(), out.packs.end(), [&](const PackDecl& o) { return o.name == whole; }))
            issues.push_back("pack " + d.name + ": the name is that of a part of pack " + std::string(whole) + " the build splits off when it is over its size, packs/" + d.name + ".jagepack");
    }
    return issues.size() == before;
}

bool load_packs(std::string_view project, std::span<const PackItem> items, PacksDocument& out, std::vector<std::string>& issues) {
    std::string text;
    if (platform::read_text(platform::join(project, "packs.json"), text)) {
        Value v;
        core::json::ParseError err;
        if (!core::json::parse(text, v, err)) { issues.push_back("packs.json: " + err.message); return false; }
        if (!parse_packs(v, out, issues)) return false;
        if (out.own_packs) return true;
    } else {
        out = PacksDocument{};
    }
    PackDecl base;
    base.name = "base";
    base.include.push_back(PackRule{PackRule::By::Type, {"project", "scene", "prefab", "world"}});
    std::vector<std::string> roots, tops;
    bool chunks = false;
    for (const PackItem& it : items) {
        chunks = chunks || it.type == "chunk";
        if (!it.key.starts_with("asset:")) continue;
        const std::size_t slash = it.folder.find('/');
        if (slash == std::string::npos) roots.push_back(it.folder);
        else if (std::find(tops.begin(), tops.end(), it.folder.substr(0, slash)) == tops.end()) tops.push_back(it.folder.substr(0, slash));
    }
    if (!roots.empty()) base.include.push_back(PackRule{PackRule::By::List, roots});
    out.packs.push_back(std::move(base));
    std::sort(tops.begin(), tops.end());
    std::set<std::string> names{"base"};
    // every world's chunks in one pack, which the builder splits at the platform's limit
    if (chunks) {
        PackDecl d;
        d.name = "chunks";
        d.include.push_back(PackRule{PackRule::By::Chunk, {"*"}});
        out.packs.push_back(std::move(d));
        names.insert("chunks");
    }
    for (const std::string& t : tops) {
        std::string name = lower(t);
        for (char& c : name) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) c = '-';
        if (name.size() > 60) name.resize(60);
        while (!names.insert(name).second) name += "-";
        PackDecl d;
        d.name = name;
        d.include.push_back(PackRule{PackRule::By::Folder, {t}});
        d.exclude.push_back(PackRule{PackRule::By::Type, {"project"}});
        out.packs.push_back(std::move(d));
    }
    return true;
}

bool rule_matches(const PackRule& r, const PackItem& item) noexcept {
    auto any = [&](const std::vector<std::string>& candidates) {
        for (const std::string& v : r.values) for (const std::string& c : candidates) if (glob(v, c)) return true;
        return false;
    };
    switch (r.by) {
        case PackRule::By::All: return true;
        case PackRule::By::Region: return any(item.regions);
        case PackRule::By::Tag: return any(item.tags);
        case PackRule::By::List: return any(item.names);
        case PackRule::By::Chunk: return item.type == "chunk" && !item.names.empty() && std::any_of(r.values.begin(), r.values.end(), [&](const std::string& v) { return glob(v, item.names.front()); });
        case PackRule::By::Folder:
            for (const std::string& v : r.values) if (glob(v, item.folder) || (item.folder.size() > v.size() && item.folder.starts_with(v) && item.folder[v.size()] == '/')) return true;
            return false;
        case PackRule::By::Type:
            for (const std::string& v : r.values) {
                if (v.starts_with(".") ? lower(item.folder).ends_with(lower(v)) : glob(v, item.type)) return true;
            }
            return false;
    }
    return false;
}

Assignment assign_packs(const PacksDocument& doc, std::span<const PackItem> items, std::string_view platform, bool development) {
    Assignment a;
    a.pack_of.assign(items.size(), -1);
    const PlatformPacking& pp = doc.platform(platform);
    std::set<std::string> seen;
    for (const PackDecl& d : doc.packs) {
        if (!seen.insert(d.name).second) a.issues.push_back("two packs are named " + d.name);
        if (d.encrypted && d.mod_visible) a.issues.push_back("pack " + d.name + " is encrypted and mod-visible: a mod can only see what it can read");
        if (d.max_size > pp.limit) a.issues.push_back("pack " + d.name + ": max_size " + std::to_string(d.max_size) + " is over the " + std::string(platform) + " limit of " + std::to_string(pp.limit) + " bytes");
    }
    std::vector<std::uint64_t> sizes(doc.packs.size(), 0);
    core::Sha256Stream layout;
    for (std::size_t i = 0; i < items.size(); ++i) {
        std::vector<int> hits;
        for (std::size_t p = 0; p < doc.packs.size(); ++p) {
            const PackDecl& d = doc.packs[p];
            if (d.development && !development) continue;
            if (!d.platforms.empty() && std::find(d.platforms.begin(), d.platforms.end(), platform) == d.platforms.end()) continue;
            const bool in = std::any_of(d.include.begin(), d.include.end(), [&](const PackRule& r) { return rule_matches(r, items[i]); });
            const bool out = std::any_of(d.exclude.begin(), d.exclude.end(), [&](const PackRule& r) { return rule_matches(r, items[i]); });
            if (in && !out) hits.push_back(static_cast<int>(p));
        }
        if (hits.empty()) { a.issues.push_back(items[i].key + " is in no pack on " + std::string(platform)); continue; }
        if (hits.size() > 1) {
            std::string names;
            for (const int h : hits) names += (names.empty() ? "" : ", ") + doc.packs[static_cast<std::size_t>(h)].name;
            a.issues.push_back(items[i].key + " is in more than one pack on " + std::string(platform) + ": " + names);
            continue;
        }
        a.pack_of[i] = hits.front();
        const PackDecl& d = doc.packs[static_cast<std::size_t>(hits.front())];
        if (d.ship) {
            sizes[static_cast<std::size_t>(hits.front())] += items[i].bytes;
            if (items[i].bytes > pp.limit) a.issues.push_back(items[i].key + " alone is over the " + std::string(platform) + " pack limit of " + std::to_string(pp.limit) + " bytes");
        }
        layout.update(items[i].key);
        layout.update(std::string_view("\t"));
        layout.update(d.name);
        layout.update(std::string_view("\n"));
    }
    a.layout_hash = layout.finish().hex();
    if (!development && !pp.frozen_layout.empty() && pp.frozen_layout != a.layout_hash)
        a.issues.push_back("the " + std::string(platform) + " pack layout is frozen at " + pp.frozen_layout + "; this layout is " + a.layout_hash);
    return a;
}

bool pack_ships_on(const PackDecl& d, std::string_view platform, bool development) noexcept {
    return d.ship && (!d.development || development) && (d.platforms.empty() || std::find(d.platforms.begin(), d.platforms.end(), platform) != d.platforms.end());
}

void check_atlas_packs(const PacksDocument& doc, std::span<const PackItem> items, const AtlasMembers& atlas_of, std::string_view platform, Assignment& a, bool development) {
    std::map<std::string, std::size_t, std::less<>> index;
    for (std::size_t i = 0; i < items.size(); ++i) index.emplace(items[i].key, i);
    const std::string fix = "; put the atlas into the pack of its members, or split it so that the members of each pack have an atlas of their own";
    for (const auto& [member, atlas] : atlas_of) {
        const auto mit = index.find("asset:" + member);
        const auto ait = index.find("asset:" + atlas);
        if (mit == index.end() || ait == index.end()) {
            a.issues.push_back("sprite atlas assets/" + atlas + " packs assets/" + member + ", and " + (ait == index.end() ? "the atlas" : "the member") + " is no item of the build: its page has no pack");
            continue;
        }
        const int mp = mit->second < a.pack_of.size() ? a.pack_of[mit->second] : -1;
        const int ap = ait->second < a.pack_of.size() ? a.pack_of[ait->second] : -1;
        if (mp < 0 || ap < 0) continue;  // already an issue: in no pack, or in two
        const PackDecl& m = doc.packs[static_cast<std::size_t>(mp)];
        const PackDecl& t = doc.packs[static_cast<std::size_t>(ap)];
        if (mp == ap || !pack_ships_on(t, platform, development)) continue;
        const std::string head = "sprite atlas assets/" + atlas + " is in ";
        const std::string of = " packs assets/" + member + " of ";
        if (!t.encrypted && m.encrypted) a.issues.push_back(head + "pack " + t.name + ", which is clear, but" + of + "the encrypted pack " + m.name + ": its page would carry " + m.name + "'s pixels without " + m.name + "'s key" + fix);
        else if (t.encrypted && !m.encrypted) a.issues.push_back(head + "the encrypted pack " + t.name + ", but" + of + "pack " + m.name + ", which is clear: its page would put " + m.name + "'s pixels under " + t.name + "'s key" + fix);
        else if (t.encrypted) a.issues.push_back(head + "the encrypted pack " + t.name + ", but" + of + "the encrypted pack " + m.name + ": its page would carry " + m.name + "'s pixels under " + t.name + "'s key" + fix);
        else if (!pack_ships_on(m, platform, development)) a.issues.push_back(head + "pack " + t.name + ", but" + of + "pack " + m.name + ", which does not ship on " + std::string(platform) + ": its page would ship " + m.name + "'s pixels there" + fix);
    }
}

namespace {
// an item key as an issue names it: assets/<path>, document <name>, <file>
std::string shown(std::string_view key) {
    if (key.starts_with("asset:")) return "assets/" + std::string(key.substr(6));
    if (key.starts_with("document:")) return "document " + std::string(key.substr(9));
    const std::size_t colon = key.find(':');
    return std::string(colon == std::string_view::npos ? key : key.substr(colon + 1));
}
#if defined(_WIN32) || defined(__APPLE__)
constexpr bool kFoldsCase = true;  // the volume a project lies on compares names with ASCII case folded
#else
constexpr bool kFoldsCase = false;
#endif
char ascii_lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
std::string lowered(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = ascii_lower(c);
    return out;
}
// what a client compiles into the clear shader pack, by its lower-cased name
bool is_shader_file(std::string_view key) {
    const std::string k = lowered(key);
    return k.ends_with(".slang") || k.ends_with(".hlsl") || k.ends_with(".shadergraph.json") || k.ends_with(".shadersubgraph.json");
}
std::string shader_issue(const std::string& what, const PackDecl& d) {
    return what + " is in the encrypted pack " + d.name + ", but a client build compiles the shaders its game asks for into the clear shader pack, which the player reads without a key: its code would ship there without " + d.name +
           "'s key; put the shader into a clear pack";
}
}  // namespace

void check_derived_packs(const PacksDocument& doc, std::span<const PackItem> items, const DerivedSources& derived, std::string_view platform, Assignment& a, bool development) {
    check_atlas_packs(doc, items, derived.atlas_of, platform, a, development);
    std::map<std::string, std::size_t, std::less<>> index;
    for (std::size_t i = 0; i < items.size(); ++i) index.emplace(items[i].key, i);
    const auto pack_at = [&](std::size_t i) { return i < a.pack_of.size() ? a.pack_of[i] : -1; };
    const std::string fix = "; put its sources into one encrypted pack, or into clear packs only";
    std::set<std::string> said;
    const auto issue = [&](std::string text) { if (said.insert(text).second) a.issues.push_back(std::move(text)); };
    for (const CarriedSource& cs : derived.carried) {
        const auto oit = index.find(cs.owner);
        const auto sit = index.find(cs.source);
        if (oit == index.end() || sit == index.end()) {
            issue(cs.blob + (oit == index.end() ? " ships with " + shown(cs.owner) : " carries " + shown(cs.source)) + ", which is no item of the build: it has no pack");
            continue;
        }
        const int op = pack_at(oit->second), sp = pack_at(sit->second);
        if (op < 0 || sp < 0 || op == sp) continue;
        const PackDecl& o = doc.packs[static_cast<std::size_t>(op)];
        const PackDecl& s = doc.packs[static_cast<std::size_t>(sp)];
        if (!pack_ships_on(o, platform, development)) continue;
        const std::string head = cs.blob + " ships with " + shown(cs.owner) + " in ";
        const std::string of = " carries " + shown(cs.source) + " of ";
        if (!o.encrypted && s.encrypted) issue(head + "pack " + o.name + ", which is clear, but" + of + "the encrypted pack " + s.name + ": it would carry " + s.name + "'s data without " + s.name + "'s key" + fix);
        else if (o.encrypted && !s.encrypted) issue(head + "the encrypted pack " + o.name + ", but" + of + "pack " + s.name + ", which is clear: it would put " + s.name + "'s data under " + o.name + "'s key" + fix);
        else if (o.encrypted) issue(head + "the encrypted pack " + o.name + ", but" + of + "the encrypted pack " + s.name + ": it would carry " + s.name + "'s data under " + o.name + "'s key" + fix);
        else if (!pack_ships_on(s, platform, development)) issue(head + "pack " + o.name + ", but" + of + "pack " + s.name + ", which does not ship on " + std::string(platform) + ": it would ship " + s.name + "'s data there" + fix);
    }
    // one blob of two owners ships once, under the rules of one pack: the other owner's pack must follow the same rules
    const auto rule_of = [&](const PackDecl& d) { return !pack_ships_on(d, platform, development) ? "which does not ship on " + std::string(platform) : d.encrypted ? std::string("which is encrypted") : std::string("which is clear"); };
    for (const SharedBlob& sb : derived.shared) {
        const auto fit = index.find(sb.first);
        const auto oit = index.find(sb.other);
        if (fit == index.end() || oit == index.end()) continue;
        const int fp = pack_at(fit->second), op = pack_at(oit->second);
        if (fp < 0 || op < 0 || fp == op) continue;
        const PackDecl& f = doc.packs[static_cast<std::size_t>(fp)];
        const PackDecl& o = doc.packs[static_cast<std::size_t>(op)];
        const bool fs = pack_ships_on(f, platform, development), os = pack_ships_on(o, platform, development);
        if (fs == os && (!fs || (!f.encrypted && !o.encrypted))) continue;
        issue("the derived blob " + sb.blob + " belongs to " + shown(sb.first) + " in pack " + f.name + ", " + rule_of(f) + ", and to " + shown(sb.other) + " in pack " + o.name + ", " + rule_of(o) +
              ": equal content derives one blob, which ships under one pack's rules; put both into packs of the same rules, or make their content differ");
    }
    // a client compiles every shader its game asks for into the clear shader pack, which a player reads before its first frame
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::string_view key = items[i].key;
        const auto& files = items[i].files;
        const auto input = std::ranges::find_if(files, [&](const auto& file) { return derived.renderer_shaders.contains(file); });
        if (input == files.end() && (!key.starts_with("asset:") || !is_shader_file(key))) continue;
        const int pk = pack_at(i);
        if (pk < 0) continue;
        const PackDecl& d = doc.packs[static_cast<std::size_t>(pk)];
        if (!pack_ships_on(d, platform, development)) {
            if (input != files.end()) issue("shader " + *input + " is in pack " + d.name + ", which does not ship on " + std::string(platform));
        } else if (d.encrypted) issue(shader_issue("shader " + (input != files.end() ? *input : shown(key)), d));
    }
    for (const auto& [file, graph] : derived.shader_reads) {
        const auto fit = index.find(file);
        const auto git = index.find(graph);
        if (fit == index.end() || git == index.end()) continue;
        const int fp = pack_at(fit->second), gp = pack_at(git->second);
        if (fp < 0 || gp < 0 || !pack_ships_on(doc.packs[static_cast<std::size_t>(gp)], platform, development)) continue;
        const PackDecl& d = doc.packs[static_cast<std::size_t>(fp)];
        if (d.encrypted && pack_ships_on(d, platform, development)) issue(shader_issue(shown(file) + ", which the shader graph " + shown(graph) + " compiles in,", d));
    }
    // a font's glyph pages follow it: one set for equal font bytes, so their packs need one key at most
    std::map<std::string, std::vector<std::string>, std::less<>> by_hash;
    for (const auto& [font, hash] : derived.fonts) by_hash[hash].push_back(font);
    for (const auto& [hash, fonts] : by_hash) {
        bool clear = false;
        std::map<std::string, std::string, std::less<>> sealed;  // pack: its first font
        for (const std::string& font : fonts) {
            const auto it = index.find(font);
            const int pk = it == index.end() ? -1 : pack_at(it->second);
            if (pk < 0) { issue("the glyph pages of " + shown(font) + " follow a font that is in no pack of the layout on " + std::string(platform)); continue; }
            const PackDecl& d = doc.packs[static_cast<std::size_t>(pk)];
            if (!pack_ships_on(d, platform, development)) continue;
            if (d.encrypted) sealed.emplace(d.name, font);
            else clear = true;
        }
        if (clear || sealed.size() < 2) continue;
        issue("the glyph pages of " + shown(sealed.begin()->second) + " in the encrypted pack " + sealed.begin()->first + " and of the same font " + shown(sealed.rbegin()->second) + " in the encrypted pack " + sealed.rbegin()->first +
              " are one set, which no one key opens: put the font into one of them, or into a clear pack as well");
    }
}

void check_shader_inputs(const PacksDocument& doc, std::span<const PackItem> items, const Assignment& a, std::span<const std::uint8_t> key_inputs, std::string_view platform, std::vector<std::string>& issues, bool development) {
    core::json::Value v;
    core::json::ParseError perr;
    const core::json::Value* entries = nullptr;
    if (core::json::parse(std::string_view(reinterpret_cast<const char*>(key_inputs.data()), key_inputs.size()), v, perr) && v.type() == core::json::Type::Object) entries = v.find("entries");
    if (entries == nullptr || entries->type() != core::json::Type::Array) { issues.push_back("the shader pack's key inputs do not read: no shader file can be checked against the encrypted packs"); return; }
    std::map<std::string, std::size_t, std::less<>> index, folded;
    for (std::size_t i = 0; i < items.size(); ++i) {
        index.emplace(items[i].key, i);
        folded.emplace(lowered(items[i].key), i);
    }
    std::set<std::string> said;
    for (const core::json::Value& e : entries->as_array()) {
        const core::json::Value* inputs = e.type() == core::json::Type::Object ? e.find("inputs") : nullptr;
        if (inputs == nullptr || inputs->type() != core::json::Type::Array) continue;
        for (const core::json::Value& in : inputs->as_array()) {
            const core::json::Value* name = in.type() == core::json::Type::Object ? in.find("name") : nullptr;
            if (name == nullptr || name->type() != core::json::Type::String) continue;
            const std::string_view n = name->as_string();
            constexpr std::string_view kSource = "source project:";
            if (!n.starts_with(kSource)) continue;
            const std::string path = platform::normalize(n.substr(kSource.size()));
            const std::string key = path.starts_with("assets/") ? "asset:" + path.substr(7) : "file:" + path;
            std::size_t at = items.size();
            if (const auto it = index.find(key); it != index.end()) at = it->second;
            else if (const auto ft = folded.find(lowered(key)); kFoldsCase && ft != folded.end()) at = ft->second;
            const int pk = at < a.pack_of.size() ? a.pack_of[at] : -1;
            if (pk < 0) continue;
            const PackDecl& d = doc.packs[static_cast<std::size_t>(pk)];
            if (d.encrypted && pack_ships_on(d, platform, development) && said.insert(key).second) issues.push_back(shader_issue("shader " + shown(key), d));
        }
    }
}

}  // namespace jage::build
