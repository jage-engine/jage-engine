#include "request_index.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <span>
#include <tuple>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::shaders {
namespace {
using detail::RequestIndex;
using Digest = RequestIndex::Digest;
constexpr std::string_view kHeader = "SFRQ0002";

struct BuildRoots {
    std::string library, dependencies, cache, project, generated, generated_as_written;
};

std::string normalized(std::string_view path) {
    std::string n = platform::normalize(path);
#if defined(_WIN32)
    for (char& c : n) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
    return n;
}

std::string index_path(const std::string& path, std::span<const BuildRoots> physical) {
    const std::string n = normalized(path);
    const auto under = [&](const std::string& base, std::string_view tag) -> std::string {
        if (base.empty()) return {};
        const std::string root = normalized(base);
        if (n == root) return std::string(tag);
        if (!root.empty() && n.starts_with(root) && (root.back() == '/' || n[root.size()] == '/'))
            return std::string(tag) + n.substr(root.size() + (root.back() == '/' ? 0 : 1));
        return {};
    };
    if (auto rel = under(engine_library_path(), "lib:"); !rel.empty()) return rel;
    for (const BuildRoots& roots : physical) if (auto rel = under(roots.library, "lib:"); !rel.empty()) return rel;
    if (auto rel = under(dependency_library_path(), "dep:"); !rel.empty()) return rel;
    for (const BuildRoots& roots : physical) if (auto rel = under(roots.dependencies, "dep:"); !rel.empty()) return rel;
    if (auto rel = under(cache_directory(), "cache:"); !rel.empty()) return rel;
    for (const BuildRoots& roots : physical)
        for (const std::string* folder : {&roots.cache, &roots.generated, &roots.generated_as_written})
            if (auto rel = under(*folder, "cache:"); !rel.empty()) return rel;
    if (auto rel = under(project_root(), "project:"); !rel.empty()) return rel;
    for (const BuildRoots& roots : physical) if (auto rel = under(roots.project, "project:"); !rel.empty()) return rel;
    return {};
}

std::uint64_t declaration(const std::string& path, std::string_view entry, std::span<const BuildRoots> physical = {}) {
    return core::fnv1a64(index_path(path, physical) + '\n' + std::string(entry.substr(0, entry.find('<'))));
}

Digest digest_of(const std::string& identity) {
    Digest d;
    std::copy_n(core::sha256(identity).bytes.begin(), d.size(), d.begin());
    return d;
}

std::string identity(const CompileRequest& req, std::span<const BuildRoots> physical = {}) {
    std::string text;
    const auto add = [&](std::string_view field) { text += std::to_string(field.size()) + ":"; text += field; };
    const std::string source = index_path(req.source_path, physical);
    add(source);
    add(req.entry);
    add(stage_name(req.stage));
    add(target_name(req.target));
    const auto& target = target_info(req.target);
    add(!req.profile.empty() ? req.profile : target.spirv_to_glsl_es ? std::string(kSlotsProfile) : default_profile());
    text += req.debug_info ? 'd' : '-';
    text += req.optimize ? 'o' : '-';
    if (target.code == core::ShaderCode::Metal && req.stage == Stage::Fragment) text += req.metal_quad_guard == MetalQuadGuard::On ? 'b' : '-';
    for (const auto& d : req.defines) { text += 'D'; add(d); }
    // the source's own folder is searched in any case, and a request names it only where it lies in the project: a cache in the build's, not in a player's
    const std::string own = source.substr(0, source.find_last_of('/') == std::string::npos ? source.find(':') + 1 : source.find_last_of('/'));
    for (const auto& p : req.search_paths)
        if (const std::string folder = index_path(p, physical); folder != own) { text += 'P'; add(folder); }
    for (const auto& w : req.disabled_warnings) { text += 'W'; add(w); }
    return text;
}

void append(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
}

std::string decode(std::span<const std::uint8_t> bytes, RequestIndex& out) {
    if (bytes.size() < kHeader.size() + 8) return "truncated header";
    if (!std::equal(kHeader.begin(), kHeader.end(), bytes.begin())) return "unknown header or version";
    bytes = bytes.subspan(kHeader.size());
    const auto read = [&] {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) value |= static_cast<std::uint64_t>(bytes[i]) << (i * 8);
        bytes = bytes.subspan(8);
        return value;
    };
    const auto digest = [&] {
        Digest d;
        std::copy_n(bytes.begin(), d.size(), d.begin());
        bytes = bytes.subspan(d.size());
        return d;
    };
    const auto count = read();
    if (count > bytes.size() / (Digest{}.size() + 8)) return "truncated requests";
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto id = digest();
        if (!out.keys.emplace(id, read()).second) return "duplicate request";
    }
    if (bytes.size() < 8) return "truncated declaration count";
    const auto names = read();
    if (bytes.size() % 8 != 0 || bytes.size() / 8 != names) return "truncated or extra declarations";
    if ((count == 0) != (names == 0)) return "inconsistent declaration count";
    while (!bytes.empty()) if (!out.declarations.insert(read()).second) return "duplicate declaration";
    return {};
}

std::mutex g_index_mutex;
std::string g_directory;
std::shared_ptr<const RequestIndex> g_index;
}  // namespace

bool make_request_index(std::span<const PackedRequest> requests, std::vector<std::uint8_t>& bytes, std::string& error, std::string_view generated) {
    bytes.clear();
    RequestIndex out;
    // The census resolves project paths on disk, including generated stages in a cache below the project.
    const auto roots = [&](std::string (*form)(std::string_view)) {
        const auto of = [form](const std::string& root) { return root.empty() ? std::string{} : form(root); };
        return BuildRoots{of(engine_library_path()), of(dependency_library_path()), of(cache_directory()), of(project_root()), of(std::string(generated)), std::string(generated)};
    };
    // Windows: the full path keeps a mapped drive and short folder names, the resolved one names the folder on the disk
    const std::array<BuildRoots, 2> physical{roots(platform::canonical_path), roots(platform::resolved_path)};
    std::set<std::tuple<std::string, std::string, std::vector<std::string>>> scanned;
    const auto rooted = [&](const std::string& path) {
        if (!index_path(path, physical).empty()) return true;
        error = "shader request path outside the library, dependency, cache and project roots: " + path;
        return false;
    };
    for (const auto& [req, key] : requests) {
        if (!rooted(req.source_path)) return false;
        for (const auto& path : req.search_paths) if (!rooted(path)) return false;
        const auto [it, inserted] = out.keys.emplace(digest_of(identity(req, physical)), key);
        if (!inserted && it->second != key) {
            error = "the pack has two different shader keys for " + std::string(platform::file_name(req.source_path)) + " " + req.entry;
            return false;
        }
        out.declarations.insert(declaration(req.source_path, req.entry, physical));
        if (!scanned.emplace(req.source_path, req.profile, req.search_paths).second) continue;
        std::set<std::string> names;
        if (!detail::collect_entry_names(req, names)) {
            error = "cannot read shader declarations from " + req.source_path;
            return false;
        }
        out.declarations.insert(declaration(req.source_path, "", physical));
        for (const auto& name : names) out.declarations.insert(declaration(req.source_path, name, physical));
    }
    bytes.insert(bytes.end(), kHeader.begin(), kHeader.end());
    append(bytes, out.keys.size());
    for (const auto& [id, key] : out.keys) {
        bytes.insert(bytes.end(), id.begin(), id.end());
        append(bytes, key);
    }
    append(bytes, out.declarations.size());
    for (const std::uint64_t id : out.declarations) append(bytes, id);
    return true;
}

bool reads_request_index(std::span<const std::uint8_t> bytes, std::string& error) {
    RequestIndex part;
    error = decode(bytes, part);
    return error.empty();
}

namespace detail {
bool RequestIndex::lookup(const CompileRequest& req, std::uint64_t& key) const {
    const std::string text = identity(req);
    const auto it = keys.find(digest_of(text));
    key = it == keys.end() ? core::fnv1a64(text) : it->second;
    return it != keys.end();
}

bool RequestIndex::declares(const std::string& path, std::string_view entry) const {
    return declarations.contains(declaration(path, entry)) || declarations.contains(declaration(path, "*"));
}

bool RequestIndex::undeclared(const std::string& path, std::string_view entry) const {
    return declarations.contains(declaration(path, "")) && !declares(path, entry);
}

void reset_request_index() {
    std::lock_guard lock(g_index_mutex);
    g_directory.clear();
    g_index.reset();
}

std::shared_ptr<const RequestIndex> request_index(const std::string& directory) {
    if (directory.empty()) return {};
    std::unique_lock lock(g_index_mutex);
    if (directory == g_directory) return g_index;
    g_directory = directory;
    std::shared_ptr<RequestIndex> index;
    for (const auto file : {kRequestIndexFile, kGlesRequestIndexFile}) {
        const auto path = platform::join(directory, file);
        if (!platform::exists(path)) continue;
        if (!index) index = std::make_shared<RequestIndex>();
        std::vector<std::uint8_t> bytes;
        RequestIndex part;
        std::string reason = platform::read_file(path, bytes) ? decode(bytes, part) : "cannot read file";
        // The target distinguishes the requests, while a declaration can appear in both packs.
        if (reason.empty()) {
            index->keys.merge(part.keys);
            index->declarations.merge(part.declarations);
            if (!part.keys.empty()) reason = "duplicate request across packs";
        }
        if (!reason.empty()) {
            index->error = "invalid precompiled shader request index " + path + ": " + reason;
            break;
        }
    }
    g_index = index;
    lock.unlock();
    if (index && !index->error.empty()) core::emit(core::Severity::Error, "shaders", index->error);
    return index;
}
}  // namespace detail
}  // namespace jage::shaders
