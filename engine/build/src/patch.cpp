// The chunk-delta patch estimator and its budgets (manual 28).
#include "jage/platform/platform_data.hpp"
#include "jage/build/patch.hpp"
#include "load_blocks.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>

#include "json_members.hpp"
#include "layout_paths.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::uint64_t kMB = 1000 * 1000;

bool parse_derivation_list(const Value& arr, std::string_view label, std::vector<DerivationRef>& out, std::string& error) {
    if (arr.type() != Type::Array) { error = std::string(label) + " derivations is not an array"; return false; }
    for (std::size_t i = 0; i < arr.as_array().size(); ++i) {
        const Value& item = arr.as_array()[i];
        const std::string where = std::string(label) + " derivation " + std::to_string(i);
        DerivationRef d;
        std::uint64_t ver = 0;
        const Value* inputs = nullptr;
        if (!detail::object_at(item, where, error) || !detail::string_member(item, "path", where, d.path, error) ||
            !detail::string_member(item, "deriver", where, d.deriver, error) || !detail::size_member(item, "version", where, ver, error) ||
            !detail::array_member(item, "inputs", where, inputs, error) || !detail::string_member(item, "hash", where, d.hash, error) ||
            !detail::size_member(item, "size", where, d.size, error))
            return false;
        if (ver > std::numeric_limits<std::uint32_t>::max()) { error = where + " version is out of range"; return false; }
        d.version = static_cast<std::uint32_t>(ver);
        for (const Value& iv : inputs->as_array()) {
            if (iv.type() != Type::String) { error = where + " inputs must be strings"; return false; }
            d.inputs.push_back(iv.as_string());
        }
        std::sort(d.inputs.begin(), d.inputs.end());
        d.inputs.erase(std::unique(d.inputs.begin(), d.inputs.end()), d.inputs.end());
        out.push_back(std::move(d));
    }
    std::sort(out.begin(), out.end(), [](const DerivationRef& a, const DerivationRef& b) {
        if (a.path != b.path) return a.path < b.path;
        if (a.deriver != b.deriver) return a.deriver < b.deriver;
        return a.inputs < b.inputs;
    });
    return true;
}

std::string join_inputs(const std::vector<std::string>& inputs) {
    std::string out;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        if (i > 0) out += ", ";
        out += inputs[i];
    }
    return out;
}

void collect_changed_derivations(const std::vector<DerivationRef>& base, const std::vector<DerivationRef>& next,
                                 std::vector<DerivationDelta>& out_deltas, std::vector<std::string>& out_inputs) {
    using GroupKey = std::pair<std::string, std::vector<std::string>>;
    std::map<GroupKey, std::vector<const DerivationRef*>> base_groups, next_groups;
    std::set<GroupKey> keys;
    for (const DerivationRef& d : base) {
        GroupKey k{d.deriver, d.inputs};
        base_groups[k].push_back(&d);
        keys.insert(std::move(k));
    }
    for (const DerivationRef& d : next) {
        GroupKey k{d.deriver, d.inputs};
        next_groups[k].push_back(&d);
        keys.insert(std::move(k));
    }
    std::set<std::string> affected;
    for (const GroupKey& k : keys) {
        std::vector<const DerivationRef*> b = base_groups[k];
        std::vector<const DerivationRef*> n = next_groups[k];
        std::vector<bool> b_matched(b.size(), false), n_matched(n.size(), false);
        for (std::size_t ni = 0; ni < n.size(); ++ni) {
            for (std::size_t bi = 0; bi < b.size(); ++bi) {
                if (b_matched[bi]) continue;
                if (b[bi]->path == n[ni]->path && b[bi]->version == n[ni]->version && b[bi]->hash == n[ni]->hash) {
                    b_matched[bi] = true;
                    n_matched[ni] = true;
                    break;
                }
            }
        }
        std::vector<const DerivationRef*> b_rem, n_rem;
        for (std::size_t bi = 0; bi < b.size(); ++bi) if (!b_matched[bi]) b_rem.push_back(b[bi]);
        for (std::size_t ni = 0; ni < n.size(); ++ni) if (!n_matched[ni]) n_rem.push_back(n[ni]);
        const std::size_t paired = std::min(b_rem.size(), n_rem.size());
        for (std::size_t i = 0; i < paired; ++i) {
            DerivationDelta dd;
            dd.deriver = k.first;
            dd.before_version = b_rem[i]->version;
            dd.after_version = n_rem[i]->version;
            dd.before_path = b_rem[i]->path;
            dd.after_path = n_rem[i]->path;
            dd.before_hash = b_rem[i]->hash;
            dd.after_hash = n_rem[i]->hash;
            dd.bytes = n_rem[i]->size;
            dd.inputs = k.second;
            for (const std::string& inp : dd.inputs) affected.insert(inp);
            out_deltas.push_back(std::move(dd));
        }
        for (std::size_t i = paired; i < n_rem.size(); ++i) {
            DerivationDelta dd;
            dd.deriver = k.first;
            dd.after_version = n_rem[i]->version;
            dd.after_path = n_rem[i]->path;
            dd.after_hash = n_rem[i]->hash;
            dd.bytes = n_rem[i]->size;
            dd.inputs = k.second;
            for (const std::string& inp : dd.inputs) affected.insert(inp);
            out_deltas.push_back(std::move(dd));
        }
        for (std::size_t i = paired; i < b_rem.size(); ++i) {
            DerivationDelta dd;
            dd.deriver = k.first;
            dd.before_version = b_rem[i]->version;
            dd.before_path = b_rem[i]->path;
            dd.before_hash = b_rem[i]->hash;
            dd.bytes = b_rem[i]->size;
            dd.inputs = k.second;
            for (const std::string& inp : dd.inputs) affected.insert(inp);
            out_deltas.push_back(std::move(dd));
        }
    }
    std::sort(out_deltas.begin(), out_deltas.end(), [](const DerivationDelta& a, const DerivationDelta& b) {
        if (a.deriver != b.deriver) return a.deriver < b.deriver;
        if (a.inputs != b.inputs) return a.inputs < b.inputs;
        if (a.after_path != b.after_path) return a.after_path < b.after_path;
        return a.before_path < b.before_path;
    });
    out_inputs.assign(affected.begin(), affected.end());
}

bool list_files(const std::string& dir, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& f : entries) {
        if (f.name.empty() || f.name[0] == '.') continue;  // dot files never ship (build.cpp skips them the same way)
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        if (!f.directory) out.push_back(r);
        else if (!list_files(platform::join(dir, f.name), r, out, error)) return false;
    }
    return true;
}

bool parse_hash(std::string_view hex, core::Sha256& out) {
    if (hex.size() != 64) return false;
    for (std::size_t i = 0; i < 32; ++i) {
        const auto [p, ec] = std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2, out.bytes[i], 16);
        if (ec != std::errc() || p != hex.data() + i * 2 + 2) return false;
    }
    return true;
}

std::string mib(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    return buf;
}

// A manifest's path as the walk of its build folder names it: the layout of a bundle sits below the folder.
std::string walked(const std::string& folder, const std::string& layout, const std::string& listed) {
    return layout.size() > folder.size() ? platform::normalize(layout.substr(folder.size() + 1) + "/" + listed) : listed;
}

std::uint64_t chunk_length(const ChunkedFile& f, std::size_t i, std::uint64_t chunk) {
    const std::uint64_t start = static_cast<std::uint64_t>(i) * chunk;
    return std::min<std::uint64_t>(chunk, f.size - start);
}

// A window's rolling sum: its bytes' sum, and each byte times its distance to the window's end, both modulo 2^32.
struct Rolling {
    std::uint32_t a = 0, b = 0;
    void fill(std::span<const std::uint8_t> window) noexcept {
        a = b = 0;
        std::uint32_t n = static_cast<std::uint32_t>(window.size());
        for (const std::uint8_t x : window) { a += x; b += n-- * x; }
    }
    void roll(std::uint8_t out, std::uint8_t in, std::uint32_t n) noexcept { a += in; a -= out; b -= n * out; b += a; }
    [[nodiscard]] std::uint64_t value() const noexcept { return (std::uint64_t{b} << 32) | a; }
};

std::uint64_t weak_sum(std::span<const std::uint8_t> bytes) noexcept {
    Rolling r;
    r.fill(bytes);
    return r.value();
}

using Ranges = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

std::uint64_t overlap(const Ranges& ranges, std::uint64_t from, std::uint64_t to) noexcept {
    std::uint64_t n = 0;
    for (const auto& [a, b] : ranges) if (a < to && b > from) n += std::min(b, to) - std::max(a, from);
    return n;
}

// The bytes of the `changed` chunks of `bytes` that no whole chunk of `base` covers at any offset; `changed` is ascending.
Ranges fetched_ranges(std::span<const std::uint8_t> bytes, const ChunkedFile& base, std::uint64_t chunk, const std::vector<std::size_t>& changed) {
    constexpr std::size_t kFilterBits = std::size_t{1} << 22;
    const auto slot = [](std::uint64_t v) noexcept { return static_cast<std::size_t>((v ^ (v >> 29)) * 0x9E3779B97F4A7C15ull >> 42); };
    std::vector<std::uint64_t> filter(kFilterBits / 64, 0);
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> by_sum;
    for (std::size_t i = 0; i < base.chunks.size() && (i + 1) * chunk <= base.size; ++i) {
        by_sum[base.weak[i]].push_back(static_cast<std::uint32_t>(i));
        filter[slot(base.weak[i]) / 64] |= std::uint64_t{1} << (slot(base.weak[i]) % 64);
    }
    std::unordered_map<std::uint64_t, std::uint8_t> failed;
    Ranges out;
    const std::uint32_t n = static_cast<std::uint32_t>(chunk);
    for (std::size_t k = 0; k < changed.size();) {
        std::size_t last = k;
        while (last + 1 < changed.size() && changed[last + 1] == changed[last] + 1) ++last;
        const std::uint64_t from = changed[k] * chunk, to = std::min<std::uint64_t>(bytes.size(), (changed[last] + 1) * chunk);
        k = last + 1;
        Ranges kept;
        if (bytes.size() >= chunk && !by_sum.empty()) {
            std::uint64_t s = from >= chunk ? from - (chunk - 1) : 0;
            const std::uint64_t end = std::min<std::uint64_t>(to - 1, bytes.size() - chunk);
            Rolling r;
            if (s <= end) r.fill(bytes.subspan(static_cast<std::size_t>(s), static_cast<std::size_t>(chunk)));
            while (s <= end) {
                bool found = false;
                const std::uint64_t v = r.value();
                if ((filter[slot(v) / 64] >> (slot(v) % 64) & 1) != 0) {
                    if (const auto it = by_sum.find(v); it != by_sum.end() && failed[v] < 4) {
                        const core::Sha256 h = core::sha256(bytes.subspan(static_cast<std::size_t>(s), static_cast<std::size_t>(chunk)));
                        for (const std::uint32_t i : it->second) found = found || base.chunks[i] == h;
                        if (!found) ++failed[v];
                    }
                }
                if (found) {
                    kept.emplace_back(s, s + chunk);
                    s += chunk;
                    if (s <= end) r.fill(bytes.subspan(static_cast<std::size_t>(s), static_cast<std::size_t>(chunk)));
                } else {
                    if (s == end) break;
                    r.roll(bytes[static_cast<std::size_t>(s)], bytes[static_cast<std::size_t>(s + chunk)], n);
                    ++s;
                }
            }
        }
        std::uint64_t at = from;
        for (const auto& [a, b] : kept) {
            if (a > at) out.emplace_back(at, std::min(a, to));
            at = std::max(at, b);
            if (at >= to) break;
        }
        if (at < to) out.emplace_back(at, to);
    }
    return out;
}

}  // namespace

bool parse_store(std::string_view text, Store& out) noexcept {
    if (text == "steam") { out = Store::steam(); return true; }
    std::uint64_t limit = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), limit);
    if (ec == std::errc() && end == text.data() + text.size() && limit != 0) { out = Store::limited(limit); return true; }
    // a port's store by name, its limit from its platform data
    const core::json::Value* v = platform::platform_data_member("patch_limits", text);
    if (v == nullptr || (v->type() != core::json::Type::Int && v->type() != core::json::Type::Double) || v->as_int() <= 0) return false;
    out = Store::limited(static_cast<std::uint64_t>(v->as_int()));
    return true;
}

namespace {

// A build folder's index; a file listed in `same` is not read: its chunks are stand-ins derived from its hash.
bool index_folder(std::string_view path, std::uint64_t chunk, ChunkIndex& out, std::string& error, const std::map<std::string, std::string>* same, bool order_only = false) {
    out = ChunkIndex{};
    const std::string p = platform::normalize(path);
    if (!platform::is_directory(p)) {
        std::string text;
        Value v;
        core::json::ParseError perr;
        if (!platform::read_text(p, text)) { error = "no build folder or chunk index at " + p; return false; }
        if (!core::json::parse(text, v, perr)) { error = p + ": " + perr.message; return false; }
        if (!index_from_json(v, out, error)) return false;
        if (order_only) {
            if (out.content.empty()) { error = "the chunk index lists no content"; return false; }
            for (const auto& row : v.find("content")->as_array()) {
                if (!row.find("offset")) { error = "the chunk index has no package offset for " + row.find("path")->as_string(); return false; }
            }
        }
        if (chunk != 0 && chunk != out.chunk) { error = p + " was indexed with " + std::to_string(out.chunk) + "-byte chunks"; return false; }
        return true;
    }
    std::map<std::string, std::string> classes, pack_files, listed_hash;
    std::set<std::string> own_identity;  // a bundle's executable, a Windows game's program: its identity is a listed hash, its chunks are the file's
    std::string text;
    Value manifest;
    core::json::ParseError perr;
    const std::string layout = layout_directory(p);
    const bool found = platform::read_text(platform::join(layout, "manifest.json"), text);
    if (found && core::json::parse(text, manifest, perr)) {
        // the previous build's manifest is read here without its signature: every member is checked before it is used
        if (const Value* files = manifest.find("files")) for (std::size_t i = 0; i < files->as_array().size(); ++i) {
            const Value& f = files->as_array()[i];
            const std::string where = "manifest.json file " + std::to_string(i);
            std::string listed, cls;
            if (!detail::object_at(f, where, error) || !detail::string_member(f, "path", where, listed, error) || !detail::string_member(f, "class", where, cls, error)) return false;
            listed = walked(p, layout, listed);
            classes[listed] = cls;
            listed_hash[listed] = detail::string_or_empty(f, "hash");
            if (const Value* s = f.find("signed"); s != nullptr && s->type() == Type::Bool && s->as_bool()) own_identity.insert(listed);
            // its name, icon and version are packaging, as a signature is
            if (const std::string program = detail::string_or_empty(f, "program"); !program.empty() && program != listed_hash[listed]) {
                listed_hash[listed] = program;
                own_identity.insert(listed);
            }
        }
        if (const Value* c = manifest.find("chunk"); c != nullptr && chunk == 0 && !detail::size_member(manifest, "chunk", "manifest.json", chunk, error)) return false;
        if (const Value* id = manifest.find("identity")) {
            if (const Value* b = id->find("build")) out.build_id = b->as_string();
            if (const Value* pl = id->find("platform")) out.platform = pl->as_string();
        }
        std::vector<std::string> files_of_pack;
        std::vector<std::unique_ptr<Pack>> opened;
        if (const Value* packs = manifest.find("packs")) for (std::size_t i = 0; i < packs->as_array().size(); ++i) {
            const Value& pk = packs->as_array()[i];
            const std::string where = "manifest.json pack " + std::to_string(i);
            std::string file;
            if (!detail::object_at(pk, where, error) || !detail::string_member(pk, "file", where, file, error)) return false;
            if (!detail::inside_build(file)) { error = where + " names " + file + ", outside the build folder"; return false; }
            files_of_pack.push_back(walked(p, layout, file));
            auto pack = std::make_unique<Pack>();
            std::string reason;
            if (!pack->open(platform::join(p, files_of_pack.back()), reason)) {
                if (order_only) { error = file + ": " + reason; return false; }
                pack.reset();
            }
            opened.push_back(std::move(pack));
        }
        if (const Value* content = manifest.find("content")) {
            for (std::size_t i = 0; i < content->as_array().size(); ++i) {
                const Value& c = content->as_array()[i];
                const std::string where = "manifest.json content " + std::to_string(i);
                std::int64_t pk = 0;
                ContentRef r;
                if (!detail::object_at(c, where, error) || !detail::int_member(c, "pack", where, pk, error) || !detail::string_member(c, "path", where, r.path, error) || !detail::string_member(c, "hash", where, r.hash, error) || !detail::size_member(c, "size", where, r.size, error)) return false;
                const bool known = pk >= 0 && static_cast<std::size_t>(pk) < files_of_pack.size();
                if (known) r.pack = files_of_pack[static_cast<std::size_t>(pk)];
                core::Sha256 h;
                const auto* entry = known && opened[static_cast<std::size_t>(pk)] && parse_hash(r.hash, h)
                    ? opened[static_cast<std::size_t>(pk)]->find(h) : nullptr;
                if (entry) {
                    r.offset = entry->offset;
                    r.stored = entry->stored;
                    r.block = entry->block;
                } else if (order_only) {
                    error = "manifest.json has no matching package for " + r.path;
                    return false;
                }
                out.content.push_back(std::move(r));
            }
        }
        if (const Value* derivs = manifest.find("derivations"); derivs != nullptr) {
            if (!parse_derivation_list(*derivs, "manifest.json", out.derivations, error)) return false;
            out.derivations_listed = true;
        }
        classes[walked(p, layout, "manifest.json")] = "meta";
        classes[walked(p, layout, "manifest.sig")] = "meta";
    } else if (order_only) {
        error = found ? "invalid manifest.json: " + perr.message : "cannot read manifest.json";
        return false;
    }
    if (order_only) {
        if (out.content.empty()) { error = "manifest.json lists no content"; return false; }
        return true;
    }
    out.chunk = chunk == 0 ? kMiB : chunk;
    std::vector<std::string> files;
    if (!list_files(p, "", files, error)) return false;
    for (const std::string& f : files) {
        if (same != nullptr) {
            const auto it = same->find(f);
            const auto listed = listed_hash.find(f);
            platform::FileInfo info;
            ChunkedFile cf;
            if (it != same->end() && listed != listed_hash.end() && listed->second == it->second && !own_identity.contains(f) && parse_hash(it->second, cf.hash) && platform::stat(platform::join(p, f), info)) {
                cf.path = f;
                if (const auto c = classes.find(f); c != classes.end()) cf.cls = c->second;
                cf.size = info.size;
                for (std::uint64_t at = 0, i = 0; at < cf.size; at += out.chunk, ++i) cf.chunks.push_back(core::sha256(it->second + ":" + std::to_string(i)));
                out.files.push_back(std::move(cf));
                continue;
            }
        }
        platform::MappedFile mapped;
        std::vector<std::uint8_t> small;
        std::span<const std::uint8_t> bytes;
        platform::FileInfo info;
        if (!platform::stat(platform::join(p, f), info)) { error = "cannot read " + f; return false; }
        if (info.size == 0) bytes = {};
        else if (mapped.open(platform::join(p, f))) bytes = mapped.bytes();
        else if (platform::read_file(platform::join(p, f), small)) bytes = small;
        else { error = "cannot read " + f; return false; }
        ChunkedFile cf;
        cf.path = f;
        if (const auto it = classes.find(f); it != classes.end()) cf.cls = it->second;
        cf.size = bytes.size();
        // a trusted manifest's hash stands for the file's: only its chunks are hashed
        if (const auto listed = listed_hash.find(f); (same == nullptr && !own_identity.contains(f)) || listed == listed_hash.end() || !parse_hash(listed->second, cf.hash)) cf.hash = core::sha256(bytes);
        for (std::uint64_t at = 0; at < bytes.size(); at += out.chunk) {
            const std::span<const std::uint8_t> piece = bytes.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(std::min<std::uint64_t>(out.chunk, bytes.size() - at)));
            cf.chunks.push_back(core::sha256(piece));
            cf.weak.push_back(weak_sum(piece));
        }
        out.files.push_back(std::move(cf));
    }
    std::sort(out.content.begin(), out.content.end(), [](const ContentRef& a, const ContentRef& b) { return a.path < b.path; });
    return true;
}

// path -> hash of every file two build folders' manifests list with the same hash and size
bool same_files(std::string_view base, std::string_view next, std::map<std::string, std::string>& out) {
    const auto listed = [](std::string_view dir, std::map<std::string, std::pair<std::string, std::int64_t>>& to) {
        std::string text;
        Value m;
        core::json::ParseError perr;
        const std::string folder = platform::normalize(dir), layout = layout_directory(folder);
        if (!platform::read_text(platform::join(layout, "manifest.json"), text) || !core::json::parse(text, m, perr) || m.find("files") == nullptr) return false;
        std::string error;
        for (const Value& f : m.find("files")->as_array()) {
            std::string path, hash;
            std::int64_t size = 0;
            if (!detail::string_member(f, "path", "manifest.json file", path, error) || !detail::string_member(f, "hash", "manifest.json file", hash, error) || !detail::int_member(f, "size", "manifest.json file", size, error)) return false;
            if (f.find("signed") == nullptr) to[walked(folder, layout, path)] = {hash, size};
        }
        return true;
    };
    std::map<std::string, std::pair<std::string, std::int64_t>> a, b;
    if (!platform::is_directory(base) || !platform::is_directory(next) || !listed(base, a) || !listed(next, b)) return false;
    for (const auto& [path, entry] : b)
        if (const auto it = a.find(path); it != a.end() && it->second == entry) out[path] = entry.first;
    return true;
}

}  // namespace

bool detail::release_order(std::string_view path, ChunkIndex& index, std::string& error) {
    return index_folder(path, 0, index, error, nullptr, true);
}

bool index_build(std::string_view path, std::uint64_t chunk, ChunkIndex& out, std::string& error) { return index_folder(path, chunk, out, error, nullptr); }

bool index_builds(std::string_view base, std::string_view next, ChunkIndex& a, ChunkIndex& b, std::string& error) {
    std::map<std::string, std::string> same;
    const bool trusted = same_files(base, next, same);
    return index_folder(next, 0, b, error, trusted ? &same : nullptr) && index_folder(base, b.chunk, a, error, trusted ? &same : nullptr);
}

Value index_json(const ChunkIndex& index) {
    Object o;
    o.emplace_back("format", Value("jage-chunks"));
    o.emplace_back("version", Value(2));
    o.emplace_back("chunk", Value(index.chunk));
    o.emplace_back("platform", Value(index.platform));
    o.emplace_back("build", Value(index.build_id));
    Array files;
    for (const ChunkedFile& f : index.files) {
        Object fo;
        fo.emplace_back("path", Value(f.path));
        fo.emplace_back("class", Value(f.cls));
        fo.emplace_back("size", Value(f.size));
        fo.emplace_back("hash", Value(f.hash.hex()));
        Array chunks;
        for (const core::Sha256& c : f.chunks) chunks.emplace_back(c.hex());
        fo.emplace_back("chunks", Value(std::move(chunks)));
        if (f.weak.size() == f.chunks.size() && !f.weak.empty()) {
            Array weak;
            char hex[17];
            for (const std::uint64_t w : f.weak) { std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(w)); weak.emplace_back(std::string(hex)); }
            fo.emplace_back("weak", Value(std::move(weak)));
        }
        files.emplace_back(std::move(fo));
    }
    o.emplace_back("files", Value(std::move(files)));
    Array content;
    for (const ContentRef& c : index.content) content.emplace_back(Object{{"path", Value(c.path)}, {"hash", Value(c.hash)}, {"pack", Value(c.pack)}, {"size", Value(c.size)}, {"offset", Value(c.offset)}, {"stored", Value(c.stored)}, {"block", Value(static_cast<std::uint64_t>(c.block))}});
    o.emplace_back("content", Value(std::move(content)));
    if (index.derivations_listed) {
        Array derivs;
        for (const DerivationRef& d : index.derivations) {
            Array inps;
            for (const std::string& inp : d.inputs) inps.emplace_back(inp);
            derivs.emplace_back(Object{{"path", Value(d.path)}, {"deriver", Value(d.deriver)}, {"version", Value(static_cast<std::uint64_t>(d.version))},
                                       {"inputs", Value(std::move(inps))}, {"hash", Value(d.hash)}, {"size", Value(d.size)}});
        }
        o.emplace_back("derivations", Value(std::move(derivs)));
    }
    return Value(std::move(o));
}

bool index_from_json(const Value& v, ChunkIndex& out, std::string& error) {
    out = ChunkIndex{};
    const Value* format = v.find("format");
    if (format == nullptr || format->as_string() != "jage-chunks") { error = "not a chunk index (format jage-chunks)"; return false; }
    if (v.find("chunk") == nullptr || !detail::size_member(v, "chunk", "the chunk index", out.chunk, error) || out.chunk == 0) { error = "the chunk index has no chunk size"; return false; }
    if (const Value* x = v.find("platform")) out.platform = x->as_string();
    if (const Value* x = v.find("build")) out.build_id = x->as_string();
    if (const Value* files = v.find("files"); files != nullptr && files->type() == Type::Array) {
        for (std::size_t i = 0; i < files->as_array().size(); ++i) {
            const Value& f = files->as_array()[i];
            const std::string where = "chunk index file " + std::to_string(i);
            ChunkedFile cf;
            std::string hash;
            const Value* chunks = nullptr;
            if (!detail::object_at(f, where, error) || !detail::string_member(f, "path", where, cf.path, error) || !detail::size_member(f, "size", where, cf.size, error) || !detail::string_member(f, "hash", where, hash, error) || !detail::array_member(f, "chunks", where, chunks, error)) return false;
            if (const Value* c = f.find("class")) cf.cls = c->as_string();
            if (!parse_hash(hash, cf.hash)) { error = "a bad hash for " + cf.path; return false; }
            if (chunks->as_array().size() != cf.size / out.chunk + (cf.size % out.chunk != 0 ? 1 : 0)) { error = where + " (" + cf.path + ") lists " + std::to_string(chunks->as_array().size()) + " chunks for " + std::to_string(cf.size) + " bytes"; return false; }
            for (const Value& c : chunks->as_array()) {
                core::Sha256 h;
                if (!parse_hash(c.as_string(), h)) { error = "a bad chunk hash for " + cf.path; return false; }
                cf.chunks.push_back(h);
            }
            if (const Value* weak = f.find("weak"); weak != nullptr) {
                if (weak->type() != Type::Array || weak->as_array().size() != cf.chunks.size()) { error = where + " (" + cf.path + ") lists rolling sums that do not match its chunks"; return false; }
                for (const Value& w : weak->as_array()) {
                    std::uint64_t sum = 0;
                    const std::string_view s = w.type() == Type::String ? std::string_view(w.as_string()) : std::string_view();
                    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), sum, 16);
                    if (s.size() != 16 || ec != std::errc() || end != s.data() + s.size()) { error = "a bad rolling sum for " + cf.path; return false; }
                    cf.weak.push_back(sum);
                }
            }
            out.files.push_back(std::move(cf));
        }
    }
    std::map<std::string, std::uint64_t> file_sizes;
    for (const auto& file : out.files) file_sizes.emplace(file.path, file.size);
    if (const Value* content = v.find("content"); content != nullptr && content->type() == Type::Array)
        for (std::size_t i = 0; i < content->as_array().size(); ++i) {
            const Value& c = content->as_array()[i];
            const std::string where = "chunk index content " + std::to_string(i);
            ContentRef r;
            if (!detail::object_at(c, where, error) || !detail::string_member(c, "path", where, r.path, error) || !detail::string_member(c, "hash", where, r.hash, error) || !detail::string_member(c, "pack", where, r.pack, error) || !detail::size_member(c, "size", where, r.size, error)) return false;
            if (c.find("offset") != nullptr && !detail::size_member(c, "offset", where, r.offset, error)) return false;
            if (c.find("block")) {
                std::uint64_t block = 0;
                if (!detail::size_member(c, "block", where, block, error) || !detail::size_member(c, "stored", where, r.stored, error)) return false;
                const auto pack = file_sizes.find(r.pack);
                if (block > UINT32_MAX || (block && (!c.find("offset") || pack == file_sizes.end() || r.offset > pack->second || r.stored > pack->second - r.offset))) {
                    error = where + " has an invalid block range";
                    return false;
                }
                r.block = static_cast<std::uint32_t>(block);
            }
            out.content.push_back(std::move(r));
        }
    if (const Value* derivs = v.find("derivations"); derivs != nullptr) {
        if (!parse_derivation_list(*derivs, "chunk index", out.derivations, error)) return false;
        out.derivations_listed = true;
    }
    return true;
}

bool estimate_patch(const ChunkIndex& base, const ChunkIndex& next, std::string_view next_build, Store store, PatchReport& out, std::string& error) {
    out = PatchReport{};
    if (base.chunk != next.chunk) { error = "the two builds are indexed with different chunk sizes"; return false; }
    out.chunk = next.chunk;
    out.input.base_build_id = base.build_id;
    out.input.next_build_id = next.build_id;
    out.input.platform = !next.platform.empty() ? next.platform : base.platform;
    out.input.chunk = next.chunk;
    out.input.base_files = base.files.size();
    out.input.next_files = next.files.size();
    out.input.patch_limit = store.patch_limit;
    out.input.steam_rules = store.steam_rules;
    out.input.any_offset = store.any_offset;
    out.input.next_from_folder = !next_build.empty();
    std::map<std::string, const ChunkedFile*> old_files;
    for (const ChunkedFile& f : base.files) old_files[f.path] = &f;
    std::map<std::string, std::vector<std::size_t>> changed_chunks;  // per file: the chunk indices the patcher fetches
    std::map<std::string, Ranges> fetched;  // per file searched at any offset: the bytes the patcher fetches
    bool no_sums = false, no_bytes = false, no_file = false;
    for (const ChunkedFile& f : next.files) {
        FileDelta d;
        d.path = f.path;
        d.cls = f.cls;
        d.chunks = f.chunks.size();
        const auto it = old_files.find(f.path);
        std::set<std::array<std::uint8_t, 32>> have;
        if (it == old_files.end()) d.added = true;
        else for (const core::Sha256& c : it->second->chunks) have.insert(c.bytes);
        std::vector<std::size_t>& changed = changed_chunks[f.path];
        for (std::size_t i = 0; i < f.chunks.size(); ++i) {
            if (have.contains(f.chunks[i].bytes)) continue;
            changed.push_back(i);
            d.download += chunk_length(f, i, next.chunk);
        }
        if (store.any_offset && !d.added && !changed.empty()) {
            platform::MappedFile mapped;
            if (next_build.empty()) no_bytes = true;
            else if (it->second->weak.size() != it->second->chunks.size()) no_sums = true;
            else if (mapped.open(platform::join(next_build, f.path)) && mapped.bytes().size() == f.size) {
                Ranges& ranges = fetched[f.path];
                ranges = fetched_ranges(mapped.bytes(), *it->second, next.chunk, changed);
                d.download = 0;
                for (const auto& [a, b] : ranges) d.download += b - a;
                std::erase_if(changed, [&](std::size_t i) { return overlap(ranges, i * next.chunk, (i + 1) * next.chunk) == 0; });
            } else {
                no_file = true;
            }
        }
        d.changed_chunks = changed.size();
        // a file whose identity stayed while chunks of it changed carries a new signature, icon or version: packaging, not its class
        const bool resigned = !d.added && it->second->hash == f.hash && d.download > 0;
        if (d.added || resigned || !(it->second->hash == f.hash)) d.rewrite = f.size;
        if (d.download == 0 && d.rewrite == 0) continue;
        out.download += d.download;
        out.rewrite += d.rewrite;
        if (resigned) out.meta += d.download;
        else if (d.cls == "runtime") out.runtime += d.download;
        else if (d.cls == "code") out.code += d.download;
        else if (d.cls == "content" || d.cls == "data") out.content += d.download;
        else out.meta += d.download;
        out.files.push_back(std::move(d));
    }
    for (const ChunkedFile& f : base.files)
        if (std::none_of(next.files.begin(), next.files.end(), [&](const ChunkedFile& n) { return n.path == f.path; })) {
            FileDelta d;
            d.path = f.path;
            d.cls = f.cls;
            d.removed = true;
            out.files.push_back(std::move(d));
        }
    std::sort(out.files.begin(), out.files.end(), [](const FileDelta& a, const FileDelta& b) { return a.download != b.download ? a.download > b.download : a.path < b.path; });

    // packages: changed by hash against the base manifest, shifted when their bytes stayed but their chunks did not
    std::map<std::string, const ContentRef*> old_content;
    for (const ContentRef& c : base.content) old_content[c.path] = &c;
    std::map<std::string, PackDelta> packs;
    for (const ContentRef& c : next.content) {
        PackDelta& pd = packs[c.pack];
        pd.file = c.pack;
        const auto it = old_content.find(c.path);
        if (it == old_content.end() || it->second->hash != c.hash) { ++pd.changed_packages; out.changed_content += c.size; out.changed_packages.push_back(c.path); }
    }
    if (!next_build.empty()) {
        for (auto& [file, pd] : packs) {
            Pack pack;
            std::string perr;
            if (!pack.open(platform::join(next_build, file), perr)) continue;
            const std::vector<std::size_t>& changed = changed_chunks[file];
            for (const ContentRef& c : next.content) {
                if (c.pack != file) continue;
                const auto it = old_content.find(c.path);
                if (it == old_content.end() || it->second->hash != c.hash || it->second->pack != c.pack || it->second->offset == c.offset) continue;
                core::Sha256 h;
                if (!parse_hash(c.hash, h)) continue;
                const PackEntry* e = pack.find(h);
                if (e == nullptr || e->stored == 0) continue;
                const std::size_t first = static_cast<std::size_t>(e->offset / next.chunk), last = static_cast<std::size_t>((e->offset + e->stored - 1) / next.chunk);
                std::uint64_t moved = 0;
                if (const auto ranges = fetched.find(file); ranges != fetched.end()) moved = overlap(ranges->second, e->offset, e->offset + e->stored);
                else for (const std::size_t i : changed) if (i >= first && i <= last) moved += next.chunk;
                if (moved == 0) continue;
                ++pd.shifted_packages;
                out.shifted.push_back(PackageShift{file, c.path, moved});
            }
        }
    }
    for (auto& [file, pd] : packs) {
        for (const FileDelta& d : out.files) if (d.path == file) pd.download = d.download;
        pd.name = std::string(platform::file_name(file));
        out.packs.push_back(pd);
    }

    if (no_bytes) out.notes.push_back("counted on the fixed grid: the new build is a chunk index, and finding a chunk at another offset takes its files");
    if (no_file) out.notes.push_back("counted on the fixed grid: a file of the new build does not read or is not the size its index names");
    if (no_sums) out.notes.push_back("counted on the fixed grid: the base index holds no rolling sums; index the shipped build again with this engine");
    const bool steam = store.steam_rules;
    auto budget = [&](std::string name, std::uint64_t limit, std::uint64_t measured, bool applies) {
        out.budgets.push_back(Budget{std::move(name), limit, measured, applies});
        if (applies && measured > limit) out.within_budget = false;
    };
    budget("any", store.patch_limit, out.download, true);
    // D25: a runtime update alone 50 MB, code alone 100 MB, content 100 MB plus the changed packages; together they add up
    const bool rt = out.runtime > 0, code = out.code > 0, content = out.content > 0;
    budget("runtime", 50 * kMB, out.runtime + out.meta, rt && !code && !content);
    budget("code-only", 100 * kMB, out.download, steam && code && !rt && !content);
    budget("content", 100 * kMB + out.changed_content, out.download, steam && content && !rt);
    budget("runtime+code", 150 * kMB, out.download, steam && rt && code && !content);
    budget("runtime+content", 150 * kMB + out.changed_content, out.download, steam && rt && content);
    if (base.derivations_listed && next.derivations_listed) collect_changed_derivations(base.derivations, next.derivations, out.changed_derivations, out.affected_inputs);
    else if (base.derivations_listed != next.derivations_listed)
        out.notes.push_back(std::string("changed derivations are not compared: ") + (base.derivations_listed ? "the new build" : "the base") + " is of an engine that recorded none");
    return true;
}

bool PatchReport::code_only_ok(std::uint64_t max_bytes, std::string* reason) const {
    std::vector<std::string> problems;
    if (!within_budget) problems.push_back("exceeds store patch budget");
    if (content > 0 || changed_content > 0 || !changed_packages.empty() || !shifted.empty()) {
        std::string pack_names;
        for (const PackDelta& p : packs) {
            if (p.download == 0 && p.changed_packages == 0 && p.shifted_packages == 0) continue;
            if (!pack_names.empty()) pack_names += ", ";
            pack_names += p.file + " (" + std::to_string(p.download) + " bytes, " + std::to_string(p.changed_packages) + " changed, " + std::to_string(p.shifted_packages) + " shifted)";
        }
        std::string msg = "unrelated content or pack changes (" + std::to_string(content) + " bytes, " + std::to_string(changed_packages.size()) + " changed packages, " + std::to_string(shifted.size()) + " shifted packages)";
        if (!pack_names.empty()) msg += ": " + pack_names;
        problems.push_back(std::move(msg));
    } else {
        for (const PackDelta& p : packs)
            if (p.download > 0 || p.changed_packages > 0 || p.shifted_packages > 0)
                problems.push_back("unrelated pack delta in " + p.file + " (" + std::to_string(p.download) + " bytes)");
        for (const FileDelta& f : files)
            if ((f.cls == "content" || f.cls == "data") && (f.download > 0 || f.added || f.removed))
                problems.push_back("unrelated " + f.cls + " file delta in " + f.path + " (" + std::to_string(f.download) + " bytes)");
    }
    if (runtime > 0) problems.push_back("unrelated runtime delta (" + std::to_string(runtime) + " bytes)");
    if (max_bytes > 0 && download > max_bytes)
        problems.push_back("download " + std::to_string(download) + " bytes exceeds code-only cap " + std::to_string(max_bytes) + " bytes");
    if (!problems.empty()) {
        if (reason != nullptr) {
            reason->clear();
            for (std::size_t i = 0; i < problems.size(); ++i) {
                if (i > 0) *reason += "; ";
                *reason += problems[i];
            }
        }
        return false;
    }
    if (reason != nullptr) reason->clear();
    return true;
}

bool predict_derivation_delta(const ChunkIndex& base, std::span<const std::string> changed_derivers, Store store, PatchReport& out, std::string& error) {
    out = PatchReport{};
    if (base.chunk == 0) { error = "the chunk index has no chunk size"; return false; }
    if (!base.derivations_listed) { error = "the base is of an engine that recorded no derivations, so nobody can tell what a changed deriver costs: compare it with a new build (--new)"; return false; }
    std::set<std::string, std::less<>> wanted;
    for (const std::string& name : changed_derivers) {
        if (std::ranges::none_of(derivers(), [&](const Deriver& d) { return d.name == name; }) && std::ranges::none_of(base.derivations, [&](const DerivationRef& d) { return d.deriver == name; })) {
            std::string names;
            for (const Deriver& d : derivers()) names += (names.empty() ? "" : ", ") + std::string(d.name);
            error = "no deriver is called \"" + name + "\"; this engine has " + names;
            return false;
        }
        wanted.insert(name);
    }
    out.chunk = base.chunk;
    std::map<std::string, const ContentRef*> by_path;
    for (const ContentRef& c : base.content) by_path[c.path] = &c;
    std::map<std::string, std::uint64_t> file_sizes;
    for (const ChunkedFile& f : base.files) file_sizes[f.path] = f.size;
    std::set<std::string> affected_inputs;
    std::map<std::string, std::uint64_t> affected_paths;
    for (const DerivationRef& d : base.derivations) {
        if (!wanted.contains(d.deriver)) continue;
        DerivationDelta dd;
        dd.deriver = d.deriver;
        dd.before_version = d.version;
        dd.after_version = 0;
        dd.before_path = d.path;
        dd.before_hash = d.hash;
        dd.bytes = d.size;
        dd.inputs = d.inputs;
        for (const std::string& inp : d.inputs) affected_inputs.insert(inp);
        affected_paths.emplace(d.path, d.size);
        out.changed_derivations.push_back(std::move(dd));
    }
    std::sort(out.changed_derivations.begin(), out.changed_derivations.end(), [](const DerivationDelta& a, const DerivationDelta& b) {
        if (a.deriver != b.deriver) return a.deriver < b.deriver;
        if (a.inputs != b.inputs) return a.inputs < b.inputs;
        return a.before_path < b.before_path;
    });
    out.affected_inputs.assign(affected_inputs.begin(), affected_inputs.end());
    std::map<std::string, PackDelta> packs;
    for (const auto& [path, sz] : affected_paths) {
        out.changed_packages.push_back(path);
        std::uint64_t pkg_bytes = sz;
        if (const auto it = by_path.find(path); it != by_path.end()) {
            if (pkg_bytes == 0) pkg_bytes = it->second->size;
            PackDelta& pd = packs[it->second->pack];
            pd.file = it->second->pack;
            ++pd.changed_packages;
            pd.download += pkg_bytes;
        }
        out.changed_content += pkg_bytes;
        out.content += pkg_bytes;
    }
    out.download = out.content;
    for (auto& [file, pd] : packs) {
        if (const auto it = file_sizes.find(file); it != file_sizes.end()) out.rewrite += it->second;
        out.packs.push_back(std::move(pd));
    }
    std::sort(out.packs.begin(), out.packs.end(), [](const PackDelta& a, const PackDelta& b) { return a.download != b.download ? a.download > b.download : a.file < b.file; });
    const bool steam = store.steam_rules;
    auto budget = [&](std::string name, std::uint64_t limit, std::uint64_t measured, bool applies) {
        out.budgets.push_back(Budget{std::move(name), limit, measured, applies});
        if (applies && measured > limit) out.within_budget = false;
    };
    budget("any", store.patch_limit, out.download, true);
    budget("content", 100 * kMB + out.changed_content, out.download, steam && out.content > 0);
    return true;
}

bool PatchReport::engine_only_ok() const noexcept {
    return within_budget && code == 0 && content == 0 && changed_content == 0 &&
           changed_packages.empty() && changed_derivations.empty() && runtime + meta <= kEngineOnlyPatchBudget;
}

Value PatchReport::json() const {
    Object o;
    o.emplace_back("input", Value(Object{
        {"base_build_id", Value(input.base_build_id)},
        {"next_build_id", Value(input.next_build_id)},
        {"platform", Value(input.platform)},
        {"chunk", Value(input.chunk)},
        {"base_files", Value(input.base_files)},
        {"next_files", Value(input.next_files)},
        {"next_from_folder", Value(input.next_from_folder)},
        {"store", Value(Object{{"steam_rules", Value(input.steam_rules)}, {"any_offset", Value(input.any_offset)}, {"patch_limit", Value(input.patch_limit)}})},
    }));
    o.emplace_back("chunk", Value(chunk));
    o.emplace_back("download", Value(download));
    o.emplace_back("rewrite", Value(rewrite));
    o.emplace_back("runtime", Value(runtime));
    o.emplace_back("code", Value(code));
    o.emplace_back("content", Value(content));
    o.emplace_back("meta", Value(meta));
    o.emplace_back("changed_content", Value(changed_content));
    o.emplace_back("within_budget", Value(within_budget));
    o.emplace_back("code_only_ok", Value(code_only_ok()));
    o.emplace_back("engine_only_ok", Value(engine_only_ok()));
    Array n;
    for (const std::string& x : notes) n.emplace_back(x);
    o.emplace_back("notes", Value(std::move(n)));
    Array b;
    for (const Budget& x : budgets) b.emplace_back(Object{{"name", Value(x.name)}, {"limit", Value(x.limit)}, {"measured", Value(x.measured)}, {"applies", Value(x.applies)}});
    o.emplace_back("budgets", Value(std::move(b)));
    Array p;
    for (const PackDelta& x : packs) p.emplace_back(Object{{"name", Value(x.name)}, {"file", Value(x.file)}, {"download", Value(x.download)}, {"changed_packages", Value(x.changed_packages)}, {"shifted_packages", Value(x.shifted_packages)}});
    o.emplace_back("packs", Value(std::move(p)));
    Array f;
    for (const FileDelta& x : files) f.emplace_back(Object{{"path", Value(x.path)}, {"class", Value(x.cls)}, {"download", Value(x.download)}, {"rewrite", Value(x.rewrite)}, {"chunks", Value(x.chunks)}, {"changed_chunks", Value(x.changed_chunks)}, {"added", Value(x.added)}, {"removed", Value(x.removed)}});
    o.emplace_back("files", Value(std::move(f)));
    Array c;
    for (const std::string& x : changed_packages) c.emplace_back(x);
    o.emplace_back("changed_packages", Value(std::move(c)));
    Array s;
    for (const PackageShift& x : shifted) s.emplace_back(Object{{"pack", Value(x.pack)}, {"path", Value(x.path)}, {"download", Value(x.download)}});
    o.emplace_back("shifted_packages", Value(std::move(s)));
    Array cd;
    for (const DerivationDelta& x : changed_derivations) {
        Array inps;
        for (const std::string& inp : x.inputs) inps.emplace_back(inp);
        cd.emplace_back(Object{{"deriver", Value(x.deriver)}, {"before_version", Value(static_cast<std::uint64_t>(x.before_version))},
                               {"after_version", Value(static_cast<std::uint64_t>(x.after_version))}, {"before_path", Value(x.before_path)},
                               {"after_path", Value(x.after_path)}, {"before_hash", Value(x.before_hash)}, {"after_hash", Value(x.after_hash)},
                               {"bytes", Value(x.bytes)}, {"inputs", Value(std::move(inps))}});
    }
    o.emplace_back("changed_derivations", Value(std::move(cd)));
    Array ai;
    for (const std::string& inp : affected_inputs) ai.emplace_back(inp);
    o.emplace_back("affected_inputs", Value(std::move(ai)));
    return Value(std::move(o));
}

std::string PatchReport::text() const {
    std::string t = "patch estimate (" + std::to_string(chunk) + "-byte chunks): download " + mib(download) + " (runtime " + mib(runtime) + ", code " + mib(code) + ", content " + mib(content) +
                    ", manifest " + mib(meta) + "), disk rewrite " + mib(rewrite) + ", changed packages " + std::to_string(changed_packages.size()) + " (" + mib(changed_content) + ")\n";
    if (input.base_files > 0 || input.next_files > 0 || !input.base_build_id.empty() || !input.next_build_id.empty()) {
        const std::string base_tag = input.base_build_id.empty() ? std::string("none") : input.base_build_id.substr(0, 12);
        const std::string next_tag = input.next_build_id.empty() ? std::string("none") : input.next_build_id.substr(0, 12);
        t += "  input: base " + base_tag + " (" + std::to_string(input.base_files) + " files) -> new " + next_tag + " (" + std::to_string(input.next_files) + " files)";
        if (!input.platform.empty()) t += ", platform " + input.platform;
        t += std::string(", store ") + (input.steam_rules ? "steam" : "limited") + (input.any_offset ? " (any-offset)" : " (fixed-grid)") + "\n";
    }
    for (const std::string& n : notes) t += "  " + n + "\n";
    for (const PackDelta& p : packs) t += "  pack " + p.file + ": " + mib(p.download) + ", " + std::to_string(p.changed_packages) + " changed, " + std::to_string(p.shifted_packages) + " shifted\n";
    for (const FileDelta& f : files) t += "  file " + f.path + (f.cls.empty() ? std::string() : " [" + f.cls + "]") + ": " + (f.removed ? std::string("removed") : mib(f.download) + " in " + std::to_string(f.changed_chunks) + " of " + std::to_string(f.chunks) + " chunks" + (f.added ? ", new" : "")) + "\n";
    for (const std::string& c : changed_packages) t += "  changed package " + c + "\n";
    for (const DerivationDelta& d : changed_derivations) {
        const std::string ver = "v" + std::to_string(d.before_version) + " -> " + (d.after_version == 0 ? std::string("next") : "v" + std::to_string(d.after_version));
        t += "  changed derivation " + d.deriver + " (" + ver + "): " + join_inputs(d.inputs) + " (" + mib(d.bytes) + ")\n";
    }
    if (!affected_inputs.empty()) t += "  affected inputs (" + std::to_string(affected_inputs.size()) + "): " + join_inputs(affected_inputs) + "\n";
    for (const Budget& b : budgets) if (b.applies) t += "  budget " + b.name + ": " + mib(b.measured) + " of " + mib(b.limit) + (b.measured > b.limit ? " EXCEEDED" : " ok") + "\n";
    if (!within_budget) {
        t += "over budget; the files that shifted:\n";
        for (const FileDelta& f : files) if (f.download > 0) t += "  " + f.path + " " + mib(f.download) + "\n";
        for (const PackageShift& s : shifted) t += "  " + s.pack + ": " + s.path + " moved off its chunks (" + mib(s.download) + ")\n";
    }
    return t;
}

}  // namespace jage::build
