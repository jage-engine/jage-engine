#include "intermediate.hpp"

#include <algorithm>
#include <cstring>
#include <set>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using core::json::Value;

constexpr char kIndexMagic[8] = {'J', 'A', 'G', 'E', 'D', 'E', 'P', '1'};

// The hash of a dependency now, or nullopt when the file does not exist or cannot be read.
std::optional<core::Sha256> read_dependency_hash(const platform::ResolvedRoot& project, const std::string& relative) {
    std::vector<std::uint8_t> bytes;
    std::string full, error;
    if (!project_file(project, relative, full, error) || !platform::read_file(full, bytes)) return std::nullopt;
    return core::sha256(bytes);
}

std::string dependency_hash_hex(const std::optional<core::Sha256>& h) {
    return h.has_value() ? h->hex() : std::string();
}

// Only a candidate with a different spelling needs the file system to settle the match.
bool case_variant(const std::vector<platform::FileInfo>& entries, std::string_view name, bool directory) {
    return std::ranges::any_of(entries, [&](const platform::FileInfo& f) {
        return f.directory == directory && std::ranges::equal(f.name, name, std::ranges::equal_to{}, fold, fold);
    });
}

}  // namespace

const std::vector<platform::FileInfo>& IntermediateFolders::folders(std::string_view parent) {
    if (const auto i = parents_.find(parent); i != parents_.end()) return i->second;
    auto& names = parents_[std::string(parent)];
    if (!parent.empty() && platform::detail::list_names(parent, names)) std::ranges::sort(names, {}, &platform::FileInfo::name);
    else names.clear();
    return names;
}

void IntermediateFolders::list() {
    // Loose projects group hashes by their first byte. Packs list ids directly below intermediate.
    for (const auto& shard : folders(root_)) {
        if (shard.directory && shard.name.size() == 2 && shard.name.find_first_not_of("0123456789abcdef") == std::string::npos)
            (void)folders(platform::join(root_, shard.name));
    }
}

void IntermediateFolders::check(std::deque<AssetRecord>& records, std::size_t first) {
    for (std::size_t i = first; i < records.size(); ++i) {
        AssetRecord& r = records[i];
        if (!r.imported || r.intermediate_files.empty()) continue;
        const auto& names = folders(platform::parent_path(r.intermediate_dir));
        const std::string_view name = platform::file_name(r.intermediate_dir);
        const auto at = std::ranges::lower_bound(names, name, {}, &platform::FileInfo::name);
        if (at != names.end() && at->name == name && at->directory) continue;
        if (case_variant(names, name, true) && platform::is_directory(r.intermediate_dir)) continue;
        r.imported = false;
        r.missing_intermediates = true;
    }
}

bool IntermediateFiles::complete(const AssetRecord& record) {
    if (record.intermediate_files.empty()) return true;  // packs ship some kinds as source alone
    if (record.intermediate_dir.empty()) return false;
    // a question for one file costs less than opening, reading and closing its folder
    if (record.intermediate_files.size() == 1 && !folders_.contains(record.intermediate_dir)) {
        std::string folded;
        if (!safe_relative(record.intermediate_files.front(), folded)) return false;
        platform::FileInfo hit;
        return platform::stat(platform::join(record.intermediate_dir, folded), hit) && !hit.directory;
    }
    for (const std::string& file : record.intermediate_files) {
        std::string folded;
        if (!safe_relative(file, folded)) return false;
        const std::string_view parent = platform::parent_path(folded);
        const auto [it, fresh] = folders_.try_emplace(parent.empty() ? record.intermediate_dir : platform::join(record.intermediate_dir, parent));
        auto& names = it->second;
        if (fresh && !platform::detail::list_names(it->first, names)) names.clear();
        const std::string_view name = platform::file_name(folded);
        if (std::ranges::any_of(names, [&](const platform::FileInfo& f) { return !f.directory && f.name == name; })) continue;
        platform::FileInfo hit;
        if (!case_variant(names, name, false) || !platform::stat(platform::join(it->first, name), hit) || hit.directory) return false;
    }
    return true;
}

bool safe_relative(const std::string& name, std::string& folded) {
    std::string error;
    return platform::fold_relative(name, folded, error);
}
bool safe_relative(const std::string& name) {
    std::string folded;
    return safe_relative(name, folded);
}

std::vector<std::string> fold_dependencies(std::span<const std::string> deps) {
    std::vector<std::string> out;
    out.reserve(deps.size());
    for (const std::string& d : deps) {
        std::string folded;
        if (safe_relative(d, folded)) out.push_back(std::move(folded));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

DependencySnapshot snapshot_dependencies(const platform::ResolvedRoot& project, std::span<const std::string> deps) {
    DependencySnapshot snap;
    for (const std::string& d : fold_dependencies(deps)) snap.emplace(d, read_dependency_hash(project, d));
    return snap;
}

// The dependency list of an import, stored under the base key.
std::vector<std::uint8_t> pack_index(const std::vector<std::string>& deps) {
    core::json::Array list;
    for (const std::string& d : deps) list.emplace_back(d);
    const std::string text = core::json::write(Value(std::move(list)));
    std::vector<std::uint8_t> blob(kIndexMagic, kIndexMagic + 8);
    blob.insert(blob.end(), text.begin(), text.end());
    return blob;
}

bool unpack_index(std::span<const std::uint8_t> blob, std::vector<std::string>& deps) {
    if (blob.size() < 8 || std::memcmp(blob.data(), kIndexMagic, 8) != 0) return false;
    Value list;
    core::json::ParseError err;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(blob.data() + 8), blob.size() - 8), list, err) || list.type() != core::json::Type::Array) return false;
    for (const Value& d : list.as_array()) {
        std::string folded;
        if (d.type() != core::json::Type::String || !safe_relative(d.as_string(), folded)) return false;
        deps.push_back(std::move(folded));
    }
    return true;
}

core::Sha256 intermediate_key(const core::Sha256& base, const DependencySnapshot& snapshot) {
    DerivationKey k;
    k.input("base", base);
    for (const auto& [d, h] : snapshot) {
        k.input("dependency", d);
        k.input("content", h.has_value() ? *h : core::Sha256{});
    }
    return k.finish();
}

core::Sha256 intermediate_key(const core::Sha256& base, const platform::ResolvedRoot& project, std::span<const std::string> dependencies) {
    return intermediate_key(base, snapshot_dependencies(project, dependencies));
}

VerifyStatus resolve_output_dependencies(const DependencySnapshot& pre, const platform::ResolvedRoot& project, const ImportOutput& out,
                                         DependencySnapshot& resolved_out, std::vector<std::string>& folded_deps_out, std::string& reason_out) {
    resolved_out.clear();
    folded_deps_out.clear();
    reason_out.clear();
    if (!out.error.empty()) { reason_out = out.error; return VerifyStatus::Fatal; }
    if (out.dependency_read_failed) { reason_out = "a dependency vanished or could not be read during import"; return VerifyStatus::Retryable; }

    std::set<std::string> dep_set;
    for (const std::string& d : out.dependencies) {
        std::string folded;
        if (!safe_relative(d, folded)) { reason_out = "invalid dependency path " + d; return VerifyStatus::Fatal; }
        dep_set.insert(std::move(folded));
    }
    folded_deps_out.assign(dep_set.begin(), dep_set.end());

    std::map<std::string, DependencyObservation> obs_map;
    for (const DependencyObservation& obs : out.dependency_hashes) {
        std::string folded;
        if (!safe_relative(obs.path, folded)) { reason_out = "invalid observed dependency path " + obs.path; return VerifyStatus::Fatal; }
        if (dep_set.find(folded) == dep_set.end()) { reason_out = "observed dependency " + folded + " missing from dependencies"; return VerifyStatus::Fatal; }
        const auto it = obs_map.find(folded);
        if (it == obs_map.end()) {
            DependencyObservation copy = obs;
            copy.path = folded;
            obs_map.emplace(std::move(folded), std::move(copy));
        } else {
            DependencyObservation& existing = it->second;
            if (existing.present != obs.present) {
                reason_out = "conflicting presence observations for " + folded;
                return VerifyStatus::Retryable;
            }
            if (existing.mode == DependencyObservation::Mode::Content && obs.mode == DependencyObservation::Mode::Content) {
                if (existing.present && existing.hash != obs.hash) {
                    reason_out = "conflicting content hashes observed for " + folded;
                    return VerifyStatus::Retryable;
                }
            } else if (obs.mode == DependencyObservation::Mode::Content) {
                existing.mode = DependencyObservation::Mode::Content;
                existing.hash = obs.hash;
            }
        }
    }

    for (const std::string& d : dep_set) {
        const auto obs_it = obs_map.find(d);
        if (obs_it != obs_map.end()) {
            const DependencyObservation& obs = obs_it->second;
            if (obs.mode == DependencyObservation::Mode::Content) {
                resolved_out.emplace(d, obs.present ? std::optional<core::Sha256>(obs.hash) : std::nullopt);
            } else {
                const std::optional<core::Sha256> post = read_dependency_hash(project, d);
                if (post.has_value() != obs.present) {
                    reason_out = "dependency presence changed during import: " + d;
                    return VerifyStatus::Retryable;
                }
                resolved_out.emplace(d, post);
            }
        } else {
            const auto pre_it = pre.find(d);
            if (pre_it == pre.end()) {
                reason_out = "dependency " + d + " was not snapshotted before import";
                return VerifyStatus::Retryable;
            }
            const std::optional<core::Sha256> post = read_dependency_hash(project, d);
            if (pre_it->second != post) {
                reason_out = "dependency changed during import: " + d;
                return VerifyStatus::Retryable;
            }
            resolved_out.emplace(d, post);
        }
    }
    return VerifyStatus::Ok;
}

bool fetch_intermediate(const DerivationCache& cache, const core::Sha256& base, std::span<const std::string> known_folded,
                        const DependencySnapshot& pre, const platform::ResolvedRoot& project, const std::string& stage_dir,
                        ImportOutput& out, core::Sha256& actual_key_out) {
    auto try_unpack = [&](std::span<const std::uint8_t> blob) {
        DependencySnapshot unpacked;
        if (!unpack_intermediate(blob, project, stage_dir, out, &unpacked)) return false;
        actual_key_out = intermediate_key(base, unpacked);
        return true;
    };
    std::vector<std::uint8_t> blob;
    if (!known_folded.empty() && cache.read_remote(intermediate_key(base, pre), blob) && try_unpack(blob)) return true;
    out = ImportOutput{};
    blob.clear();
    if (!cache.read_remote(base, blob)) return false;
    std::vector<std::string> deps;
    if (unpack_index(blob, deps)) {  // the base key names the sources this import read; their content names the pack
        blob.clear();
        if (deps.empty() || !cache.read_remote(intermediate_key(base, project, deps), blob)) return false;
    }
    return try_unpack(blob);
}

void publish_intermediate_blob(const DerivationCache& cache, const core::Sha256& base, std::span<const std::string> known_folded,
                               const DependencySnapshot& resolved, std::span<const std::uint8_t> blob) {
    if (blob.empty()) return;
    if (resolved.empty()) { (void)cache.write_remote(base, blob); return; }
    if (!cache.write_remote(intermediate_key(base, resolved), blob)) return;
    std::vector<std::string> deps;
    deps.reserve(resolved.size());
    for (const auto& [d, _] : resolved) deps.push_back(d);
    if (!std::ranges::equal(deps, known_folded)) (void)cache.write_remote(base, pack_index(deps));
}

bool pack_intermediate_with_hashes(const DependencySnapshot& resolved, const std::string& source_dir, const ImportOutput& out, std::vector<std::uint8_t>& blob) {
    core::json::Object header;
    header.emplace_back("kind", Value(static_cast<std::int64_t>(out.kind)));
    core::json::Array files;
    std::vector<std::uint8_t> data;
    for (const std::string& name : out.files) {
        std::string folded;
        std::vector<std::uint8_t> bytes;
        if (!safe_relative(name, folded) || !platform::read_file(platform::join(source_dir, folded), bytes)) return false;
        core::json::Object f;
        f.emplace_back("name", Value(folded));
        f.emplace_back("size", Value(static_cast<std::int64_t>(bytes.size())));
        files.emplace_back(std::move(f));
        data.insert(data.end(), bytes.begin(), bytes.end());
    }
    header.emplace_back("files", Value(std::move(files)));
    core::json::Array subassets;
    for (const std::string& s : out.subassets) subassets.emplace_back(s);
    header.emplace_back("subassets", Value(std::move(subassets)));
    if (!out.renamed.empty()) {
        core::json::Array renamed;
        for (const auto& [before, now] : out.renamed) renamed.emplace_back(core::json::Array{Value(before), Value(now)});
        header.emplace_back("renamed", Value(std::move(renamed)));
    }
    core::json::Array dependencies;
    for (const auto& [d, h] : resolved) {
        core::json::Object o;
        o.emplace_back("path", Value(d));
        o.emplace_back("hash", Value(dependency_hash_hex(h)));
        dependencies.emplace_back(std::move(o));
    }
    header.emplace_back("dependencies", Value(std::move(dependencies)));
    header.emplace_back("metadata", out.metadata);
    const std::string text = core::json::write(Value(std::move(header)));
    blob.assign(kIntermediateMark.begin(), kIntermediateMark.end());
    const std::uint32_t length = static_cast<std::uint32_t>(text.size());
    blob.insert(blob.end(), reinterpret_cast<const std::uint8_t*>(&length), reinterpret_cast<const std::uint8_t*>(&length) + 4);
    blob.insert(blob.end(), text.begin(), text.end());
    blob.insert(blob.end(), data.begin(), data.end());
    return true;
}

bool pack_intermediate(const platform::ResolvedRoot& project, const std::string& intermediate_dir, const ImportOutput& out, std::vector<std::uint8_t>& blob) {
    const DependencySnapshot resolved = snapshot_dependencies(project, out.dependencies);
    return pack_intermediate_with_hashes(resolved, intermediate_dir, out, blob);
}

bool unpack_intermediate(std::span<const std::uint8_t> blob, const platform::ResolvedRoot& project, const std::string& intermediate_dir, ImportOutput& out, DependencySnapshot* resolved_out) {
    if (resolved_out != nullptr) resolved_out->clear();
    if (blob.size() < 12 || std::memcmp(blob.data(), kIntermediateMark.data(), kIntermediateMark.size()) != 0) return false;
    std::uint32_t length = 0;
    std::memcpy(&length, blob.data() + 8, 4);
    if (length > blob.size() - 12) return false;
    Value header;
    core::json::ParseError err;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(blob.data() + 12), length), header, err) || header.type() != core::json::Type::Object) return false;
    const Value* deps = header.find("dependencies");
    if (deps != nullptr && deps->type() == core::json::Type::Array) {
        for (const Value& d : deps->as_array()) {
            const Value* path = d.type() == core::json::Type::Object ? d.find("path") : nullptr;
            const Value* hash = d.type() == core::json::Type::Object ? d.find("hash") : nullptr;
            std::string folded;
            if (path == nullptr || hash == nullptr || path->type() != core::json::Type::String || hash->type() != core::json::Type::String || !safe_relative(path->as_string(), folded)) return false;
            const std::optional<core::Sha256> now = read_dependency_hash(project, folded);
            if (dependency_hash_hex(now) != hash->as_string()) return false;
            if (resolved_out != nullptr) (*resolved_out)[folded] = now;
            out.dependencies.push_back(std::move(folded));
        }
    }
    const Value* files = header.find("files");
    if (files == nullptr || files->type() != core::json::Type::Array) return false;
    std::size_t offset = 12 + length;
    for (const Value& f : files->as_array()) {
        const Value* name = f.type() == core::json::Type::Object ? f.find("name") : nullptr;
        const Value* size = f.type() == core::json::Type::Object ? f.find("size") : nullptr;
        std::string folded;
        if (name == nullptr || size == nullptr || name->type() != core::json::Type::String || size->type() != core::json::Type::Int || !safe_relative(name->as_string(), folded) || size->as_int() < 0) return false;
        const std::uint64_t n = static_cast<std::uint64_t>(size->as_int());
        if (n > blob.size() - offset) return false;
        const std::string path = platform::join(intermediate_dir, folded);
        if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::write_file(path, blob.subspan(offset, static_cast<std::size_t>(n)))) return false;
        out.files.push_back(std::move(folded));
        offset += static_cast<std::size_t>(n);
    }
    if (const Value* kind = header.find("kind"); kind != nullptr && kind->type() == core::json::Type::Int) {
        const std::int64_t k = kind->as_int();
        out.kind = k >= 0 && k <= static_cast<std::int64_t>(Kind::Other) ? static_cast<Kind>(k) : Kind::Other;
    }
    if (const Value* subs = header.find("subassets"); subs != nullptr && subs->type() == core::json::Type::Array)
        for (const Value& s : subs->as_array()) if (s.type() == core::json::Type::String) out.subassets.push_back(s.as_string());
    if (const Value* renamed = header.find("renamed"); renamed != nullptr && renamed->type() == core::json::Type::Array)
        for (const Value& r : renamed->as_array()) if (r.type() == core::json::Type::Array && r.as_array().size() == 2 && r.as_array()[0].type() == core::json::Type::String && r.as_array()[1].type() == core::json::Type::String) out.renamed.emplace_back(r.as_array()[0].as_string(), r.as_array()[1].as_string());
    if (const Value* meta = header.find("metadata")) out.metadata = *meta;
    return true;
}

}  // namespace jage::assets
