// A chunk's far-field proxies as one package: index.json and the cell files in a checked container (manual 41, "Far ring").
#include "jage/streaming/proxy_package.hpp"

#include <algorithm>
#include <cstring>
#include <tuple>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::streaming {
namespace {

constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'P', 'R', 'X', 'Y'};

void put32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v) { std::memcpy(b.data() + at, &v, 4); }
void put64(std::vector<std::uint8_t>& b, std::size_t at, std::uint64_t v) { std::memcpy(b.data() + at, &v, 8); }
std::uint32_t get32(const std::uint8_t* p) { std::uint32_t v = 0; std::memcpy(&v, p, 4); return v; }
std::uint64_t get64(const std::uint8_t* p) { std::uint64_t v = 0; std::memcpy(&v, p, 8); return v; }

bool parse_hex(std::string_view text, core::Sha256& out) {
    if (text.size() != 64) return false;
    for (std::size_t k = 0; k < 32; ++k) {
        std::uint8_t v = 0;
        for (std::size_t h = 0; h < 2; ++h) {
            const char c = text[k * 2 + h];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) return false;
            v = static_cast<std::uint8_t>(v * 16 + d);
        }
        out.bytes[k] = v;
    }
    return true;
}

struct Named {
    std::int32_t x = 0, z = 0;
    std::string file;
    std::vector<std::uint8_t> bytes;
};

}  // namespace

std::string proxy_folder(std::string_view world_directory, std::string_view chunk) { return platform::join(platform::join(std::string(world_directory), "hlod"), chunk); }

std::string proxy_folder(const scene::Project& project, std::string_view world, std::string_view chunk) {
    std::string folder, error;
    return project.scene_path(world, "hlod/" + std::string(chunk), folder, error) ? folder : std::string();
}

bool pack_proxy_package(std::string_view folder, std::uint16_t x, std::uint16_t z, const core::Sha256& chunk_digest, std::vector<std::uint8_t>& out, ProxyFolderState& state, std::string& error,
                        const platform::ResolvedRoot* root) {
    out.clear();
    state = ProxyFolderState::Absent;
    std::string index_path;
    if (!platform::checked_child(root, folder, "index.json", index_path, error)) return false;
    std::vector<std::uint8_t> index_bytes;
    if (!platform::read_file(index_path, index_bytes)) return true;
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(index_bytes.data()), index_bytes.size()), v, perr) || v.type() != core::json::Type::Object) { error = index_path + ": not readable JSON"; return false; }
    const core::json::Value* chunk = v.find("chunk");
    core::Sha256 baked_from;
    if (chunk == nullptr || chunk->type() != core::json::Type::String || !parse_hex(chunk->as_string(), baked_from)) { error = index_path + ": no chunk digest (bake the world with jage hlod bake)"; return false; }
    if (!(baked_from == chunk_digest)) { state = ProxyFolderState::Stale; return true; }
    const core::json::Value* cells = v.find("cells");
    if (cells == nullptr || cells->type() != core::json::Type::Array) { error = index_path + ": cells missing"; return false; }
    std::vector<Named> named;
    for (const core::json::Value& c : cells->as_array()) {
        const core::json::Value* file = c.type() == core::json::Type::Object ? c.find("file") : nullptr;
        const core::json::Value* cx = c.type() == core::json::Type::Object ? c.find("x") : nullptr;
        const core::json::Value* cz = c.type() == core::json::Type::Object ? c.find("z") : nullptr;
        if (file == nullptr || file->type() != core::json::Type::String || cx == nullptr || !cx->is_number() || cz == nullptr || !cz->is_number()) { error = index_path + ": a cell without its file and address"; return false; }
        Named n;
        n.x = static_cast<std::int32_t>(cx->as_double());
        n.z = static_cast<std::int32_t>(cz->as_double());
        n.file = file->as_string();
        if (n.file.find('/') != std::string::npos || n.file.find('\\') != std::string::npos || !n.file.ends_with(".jagehlod")) { error = index_path + ": cell file " + n.file + " is no file of the folder"; return false; }
        std::string cell_path;
        if (!platform::checked_child(root, folder, n.file, cell_path, error)) return false;
        if (!platform::read_file(cell_path, n.bytes)) { error = cell_path + ": missing"; return false; }
        named.push_back(std::move(n));
    }
    std::sort(named.begin(), named.end(), [](const Named& a, const Named& b) { return std::tie(a.x, a.z) < std::tie(b.x, b.z); });
    for (std::size_t i = 1; i < named.size(); ++i)
        if (named[i - 1].x == named[i].x && named[i - 1].z == named[i].z) { error = index_path + ": cell (" + std::to_string(named[i].x) + ", " + std::to_string(named[i].z) + ") twice"; return false; }
    std::vector<platform::FileInfo> listed;
    (void)platform::list_directory(std::string(folder), listed);
    for (const platform::FileInfo& f : listed)
        if (!f.directory && f.name.ends_with(".jagehlod") && std::none_of(named.begin(), named.end(), [&](const Named& n) { return n.file == f.name; })) { error = platform::join(std::string(folder), f.name) + ": a cell file its index does not name"; return false; }
    const std::size_t count = named.size() + 1;
    std::size_t at = kProxyHeaderBytes + count * kProxyEntryBytes;
    const auto align = [](std::size_t v) { return (v + 15) & ~std::size_t{15}; };
    std::size_t total = align(at) + index_bytes.size();
    for (const Named& n : named) total = align(total) + n.bytes.size();
    out.assign(total, 0);
    std::memcpy(out.data(), kMagic, 8);
    put32(out, 8, kProxyVersion);
    put32(out, 12, static_cast<std::uint32_t>(count));
    std::memcpy(out.data() + 16, &x, 2);
    std::memcpy(out.data() + 18, &z, 2);
    std::memcpy(out.data() + 24, baked_from.bytes.data(), 32);
    const auto place = [&](std::size_t entry, ProxyFileKind kind, std::int32_t cx, std::int32_t cz, const std::vector<std::uint8_t>& bytes) {
        at = align(at);
        const std::size_t e = kProxyHeaderBytes + entry * kProxyEntryBytes;
        put32(out, e, static_cast<std::uint32_t>(kind));
        std::memcpy(out.data() + e + 4, &cx, 4);
        std::memcpy(out.data() + e + 8, &cz, 4);
        put64(out, e + 16, at);
        put64(out, e + 24, bytes.size());
        if (!bytes.empty()) std::memcpy(out.data() + at, bytes.data(), bytes.size());
        at += bytes.size();
    };
    place(0, ProxyFileKind::Index, 0, 0, index_bytes);
    for (std::size_t i = 0; i < named.size(); ++i) place(i + 1, ProxyFileKind::Cell, named[i].x, named[i].z, named[i].bytes);
    state = ProxyFolderState::Packed;
    return true;
}

bool decode_proxy_package(std::span<const std::uint8_t> bytes, ProxyPackage& out, std::string& error) {
    out = ProxyPackage{};
    if (bytes.size() < kProxyHeaderBytes || std::memcmp(bytes.data(), kMagic, 8) != 0) { error = "not a proxy package"; return false; }
    if (get32(bytes.data() + 8) != kProxyVersion) { error = "a proxy package of version " + std::to_string(get32(bytes.data() + 8)); return false; }
    const std::uint32_t count = get32(bytes.data() + 12);
    if (count == 0 || get32(bytes.data() + 20) != 0 || get64(bytes.data() + 56) != 0) { error = "a proxy package header with no index or nonzero padding"; return false; }
    if ((bytes.size() - kProxyHeaderBytes) / kProxyEntryBytes < count) { error = "a proxy package table past its end"; return false; }
    std::memcpy(&out.x, bytes.data() + 16, 2);
    std::memcpy(&out.z, bytes.data() + 18, 2);
    std::memcpy(out.chunk.bytes.data(), bytes.data() + 24, 32);
    std::uint64_t floor = kProxyHeaderBytes + static_cast<std::uint64_t>(count) * kProxyEntryBytes;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* e = bytes.data() + kProxyHeaderBytes + static_cast<std::size_t>(i) * kProxyEntryBytes;
        ProxyFile f;
        const std::uint32_t kind = get32(e);
        std::memcpy(&f.x, e + 4, 4);
        std::memcpy(&f.z, e + 8, 4);
        const std::uint64_t offset = get64(e + 16), size = get64(e + 24);
        if (kind != (i == 0 ? 0u : 1u) || get32(e + 12) != 0) { error = "proxy package entry " + std::to_string(i) + " of the wrong kind"; return false; }
        if (offset < floor || offset % 16 != 0 || offset > bytes.size() || size > bytes.size() - offset) { error = "proxy package entry " + std::to_string(i) + " outside the package or overlapping"; return false; }
        if (i > 1 && !(std::tie(out.files.back().x, out.files.back().z) < std::tie(f.x, f.z))) { error = "proxy package cells not ordered by x then z"; return false; }
        f.kind = static_cast<ProxyFileKind>(kind);
        f.bytes = bytes.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
        floor = offset + size;
        out.files.push_back(f);
    }
    return true;
}

}  // namespace jage::streaming
