#include "jage/streaming/index.hpp"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>

#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"

namespace jage::streaming {
namespace {

static_assert(std::endian::native == std::endian::little, "world.jageworld is read in place as little endian");

std::uint32_t u32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
double f64(const std::uint8_t* p) { double v; std::memcpy(&v, p, 8); return v; }

struct SectionEntry { std::uint32_t id = 0, items = 0, offset = 0, bytes = 0; };

}  // namespace

bool WorldIndex::parse(std::span<const std::uint8_t> bytes, WorldIndex& out, std::string& error) {
    JAGE_PROFILE_ZONE("streaming.index-read", "streaming");
    if (bytes.size() < kHeaderBytes + 32 || std::memcmp(bytes.data(), kIndexMagic, 8) != 0) { error = "not a world index (magic JAGEWRLD)"; return false; }
    WorldIndex w;
    w.version_ = u32(bytes.data() + 8);
    if (w.version_ == 0 || w.version_ > kIndexVersion) { error = "index version " + std::to_string(w.version_) + ", this engine reads 1 to " + std::to_string(kIndexVersion); return false; }
    const std::size_t body = bytes.size() - 32;
    w.hash_ = core::sha256(bytes.first(body));
    if (std::memcmp(w.hash_.bytes.data(), bytes.data() + body, 32) != 0) { error = "the footer hash does not match the bytes"; return false; }
    const std::uint32_t kind = u32(bytes.data() + 12);
    if (kind > 1) { error = "unknown index kind " + std::to_string(kind); return false; }
    w.kind_ = static_cast<IndexKind>(kind);
    const std::uint32_t count = u32(bytes.data() + 16), sections = u32(bytes.data() + 20);
    const std::uint32_t nx = u32(bytes.data() + 24), nz = u32(bytes.data() + 28);
    w.grid_.origin_x = f64(bytes.data() + 32);
    w.grid_.origin_z = f64(bytes.data() + 40);
    w.grid_.cell = f64(bytes.data() + 48);
    const std::uint32_t layer_count = u32(bytes.data() + 56), grid_chunks = u32(bytes.data() + 60);
    if (nx == 0 || nz == 0 || nx > 0xFFFE || nz > 0xFFFE || static_cast<std::uint64_t>(nx) * nz != grid_chunks || grid_chunks > count) { error = "the grid does not match the chunk count"; return false; }
    if (!(w.grid_.cell > 0) || !(w.grid_.cell < 1e9)) { error = "the cell size is not a positive number"; return false; }
    w.grid_.inv_cell = 1.0 / w.grid_.cell;
    if (!std::isfinite(w.grid_.inv_cell) || !std::isfinite(w.grid_.origin_x) || !std::isfinite(w.grid_.origin_z)) { error = "the grid's origin or cell size is not a finite number"; return false; }
    w.grid_.nx = static_cast<std::int32_t>(nx);
    w.grid_.nz = static_cast<std::int32_t>(nz);
    if (sections > 16 || kHeaderBytes + static_cast<std::size_t>(sections) * kSectionEntryBytes > body) { error = "the section table does not fit"; return false; }
    SectionEntry table[10];
    // version 1..4 sections 1..6, version 5 section 7 materials, version 6 section 8 flipped materials, version 7 section 9 navigation
    const std::uint32_t last_section = w.version_ >= kIndexVersionNavigation ? 9 : w.version_ >= kIndexVersionFlippedMaterials ? 8 : w.version_ >= kIndexVersionMaterials ? 7 : w.version_ >= 3 ? 6 : w.version_ >= 2 ? 5 : 4;
    if (layer_count == 0 || layer_count > kMaxLayers) { error = "the index names " + std::to_string(layer_count) + " layers, 1 to " + std::to_string(kMaxLayers) + " allowed"; return false; }
    for (std::uint32_t s = 0; s < sections; ++s) {
        const std::uint8_t* e = bytes.data() + kHeaderBytes + static_cast<std::size_t>(s) * kSectionEntryBytes;
        SectionEntry entry{u32(e), u32(e + 4), u32(e + 8), u32(e + 12)};
        if (entry.id == 0 || entry.id > last_section || table[entry.id].id != 0) { error = "unknown or repeated section " + std::to_string(entry.id) + " in a version " + std::to_string(w.version_) + " index"; return false; }
        if (static_cast<std::uint64_t>(entry.offset) + entry.bytes > body || entry.offset % 8 != 0) { error = "section " + std::to_string(entry.id) + " lies outside the file"; return false; }
        table[entry.id] = entry;
    }
    for (std::uint32_t id = 1; id <= 4; ++id) if (table[id].id == 0) { error = "section " + std::to_string(id) + " is missing"; return false; }
    // records
    const SectionEntry& rec = table[static_cast<int>(Section::Records)];
    if (rec.items != count || rec.bytes != static_cast<std::uint64_t>(count) * sizeof(ChunkRecord)) { error = "the record section does not hold one 64-byte record per chunk"; return false; }
    w.records_.resize(count);
    if (count != 0) std::memcpy(w.records_.data(), bytes.data() + rec.offset, rec.bytes);
    // adjacency
    const SectionEntry& adj = table[static_cast<int>(Section::Adjacency)];
    const std::uint64_t offsets_bytes = (static_cast<std::uint64_t>(count) + 1) * 4;
    if (adj.bytes != offsets_bytes + static_cast<std::uint64_t>(adj.items) * sizeof(Neighbour)) { error = "the adjacency section has the wrong size"; return false; }
    w.offsets_.resize(count + 1);
    std::memcpy(w.offsets_.data(), bytes.data() + adj.offset, static_cast<std::size_t>(offsets_bytes));
    w.neighbours_.resize(adj.items);
    if (adj.items != 0) std::memcpy(w.neighbours_.data(), bytes.data() + adj.offset + offsets_bytes, static_cast<std::size_t>(adj.items) * sizeof(Neighbour));
    if (w.offsets_[0] != 0 || w.offsets_[count] != adj.items) { error = "the adjacency offsets do not span the neighbour list"; return false; }
    for (std::uint32_t c = 0; c < count; ++c) if (w.offsets_[c] > w.offsets_[c + 1]) { error = "the adjacency offsets fall"; return false; }
    // portals: records, then their aperture points
    if (const SectionEntry& po = table[static_cast<int>(Section::Portals)]; po.id != 0) {
        const std::uint64_t records = static_cast<std::uint64_t>(po.items) * sizeof(PortalRecord);
        if (po.items > 0xFFFF || po.bytes < records || (po.bytes - records) % 8 != 0) { error = "the portal section has the wrong size"; return false; }
        w.portals_.resize(po.items);
        if (po.items != 0) std::memcpy(w.portals_.data(), bytes.data() + po.offset, static_cast<std::size_t>(records));
        w.vertices_.resize(static_cast<std::size_t>((po.bytes - records) / 4));
        if (!w.vertices_.empty()) std::memcpy(w.vertices_.data(), bytes.data() + po.offset + records, w.vertices_.size() * 4);
        std::uint64_t next = 0;
        for (const PortalRecord& p : w.portals_) {
            const bool door = p.kind == static_cast<std::uint16_t>(PortalKind::Door), tele = p.kind == static_cast<std::uint16_t>(PortalKind::Teleporter);
            if (p.from >= count || p.to >= count || p.from == p.to || (!door && !tele) || (door && p.from > p.to) || p.vertices < 3 || p.first != next) { error = "a portal record is out of range"; return false; }
            next += p.vertices;
        }
        if (next * 2 != w.vertices_.size()) { error = "the portal points do not fill the portal section"; return false; }
    }
    w.grid_chunks_ = grid_chunks;
    w.explicit_.assign(count, 0);
    for (std::uint32_t c = 0; c < count; ++c) {
        w.explicit_[c] = w.offsets_[c + 1];
        for (std::uint32_t i = w.offsets_[c]; i < w.offsets_[c + 1]; ++i) {
            const Neighbour& n = w.neighbours_[i];
            if (n.chunk >= count) { error = "a neighbour entry is out of range"; return false; }
            if (n.kind == static_cast<std::uint16_t>(PortalKind::TerrainEdge)) {
                if (n.side > 3 || c >= grid_chunks || n.chunk >= grid_chunks || w.explicit_[c] != w.offsets_[c + 1]) { error = "a terrain edge is out of range or after an explicit portal"; return false; }
                ++w.terrain_edges_;
                continue;
            }
            if (w.explicit_[c] == w.offsets_[c + 1]) w.explicit_[c] = i;
            const bool known = n.side < w.portals_.size() && n.kind == w.portals_[n.side].kind;
            const PortalRecord* p = known ? &w.portals_[n.side] : nullptr;
            if (p == nullptr || !((p->from == c && p->to == n.chunk) || (n.kind == static_cast<std::uint16_t>(PortalKind::Door) && p->to == c && p->from == n.chunk))) {
                error = "a neighbour entry of chunk " + std::to_string(c) + " does not match its portal record";
                return false;
            }
        }
    }
    // names: the sorted table, then the strings
    const SectionEntry& nam = table[static_cast<int>(Section::Names)];
    const std::uint64_t table_bytes = static_cast<std::uint64_t>(count) * 8;
    if (nam.items != count || nam.bytes < table_bytes) { error = "the name section does not hold one entry per chunk"; return false; }
    w.names_.assign(reinterpret_cast<const char*>(bytes.data() + nam.offset + table_bytes), static_cast<std::size_t>(nam.bytes - table_bytes));
    if (!w.names_.empty() && w.names_.back() != '\0') { error = "the name strings are not terminated"; return false; }
    w.sorted_.resize(count);
    std::vector<std::uint8_t> named(count, 0);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t at = u32(bytes.data() + nam.offset + static_cast<std::size_t>(i) * 8), r = u32(bytes.data() + nam.offset + static_cast<std::size_t>(i) * 8 + 4);
        if (r >= count || named[r] != 0 || at >= w.names_.size() || w.records_[r].name != at) { error = "a name entry does not match its record"; return false; }
        named[r] = 1;
        w.sorted_[i] = r;
        if (i != 0 && !(w.name(w.sorted_[i - 1]) < w.name(r))) { error = "the name table is not sorted"; return false; }
        if (w.name(r).find('@') != std::string_view::npos) { error = "chunk name " + std::string(w.name(r)) + " holds '@', which names a layer unit"; return false; }
    }
    // strings: the key pattern, then the layer names
    const SectionEntry& str = table[static_cast<int>(Section::Strings)];
    std::string strings(reinterpret_cast<const char*>(bytes.data() + str.offset), str.bytes);
    if (str.items != layer_count + 1 || strings.empty() || strings.back() != '\0') { error = "the string section does not hold the key pattern and the layer names"; return false; }
    std::size_t at = 0;
    for (std::uint32_t i = 0; i <= layer_count; ++i) {
        const std::size_t end = strings.find('\0', at);
        if (end == std::string::npos) { error = "the string section ends early"; return false; }
        if (i == 0) w.key_ = strings.substr(at, end - at); else w.layers_.push_back(strings.substr(at, end - at));
        at = end + 1;
    }
    for (std::uint32_t l = 0; l < layer_count; ++l) {
        if (w.layers_[l].find('@') != std::string::npos) { error = "layer name " + w.layers_[l] + " holds '@', which ends a unit's chunk name"; return false; }
        if (std::find(w.layers_.begin(), w.layers_.begin() + static_cast<std::ptrdiff_t>(l), w.layers_[l]) != w.layers_.begin() + static_cast<std::ptrdiff_t>(l)) { error = "layer " + w.layers_[l] + " is named twice"; return false; }
    }
    w.layer_parents_.assign(layer_count, kNoChunk);
    for (std::uint32_t l = 0; l < layer_count; ++l) {
        const std::size_t dot = w.layers_[l].rfind('.');
        if (dot == std::string::npos) continue;
        const auto it = std::find(w.layers_.begin(), w.layers_.end(), w.layers_[l].substr(0, dot));
        if (it == w.layers_.end()) { error = "layer " + w.layers_[l] + " has no parent layer " + w.layers_[l].substr(0, dot); return false; }
        w.layer_parents_[l] = static_cast<std::uint32_t>(it - w.layers_.begin());
    }
    for (std::uint32_t c = 0; c < count; ++c) {
        const ChunkRecord& r = w.records_[c];
        if (r.layers == 0 || (layer_count < 32 && (r.layers >> layer_count) != 0)) { error = "chunk " + std::to_string(c) + " names a layer the index does not hold"; return false; }
        if (r.cover[0] > r.cover[2] || r.cover[1] > r.cover[3] || r.cover[2] >= nx || r.cover[3] >= nz) { error = "chunk " + std::to_string(c) + " covers cells outside the grid"; return false; }
        if (c < grid_chunks && (r.x != c % nx || r.z != c / nx || (r.flags & flags::kGraph) != 0)) { error = "chunk " + std::to_string(c) + " is not at its grid cell"; return false; }
        if (c >= grid_chunks && (r.x != kGraphCoordinate || r.z != kGraphCoordinate || (r.flags & (flags::kGraph | flags::kFarReaching)) != flags::kGraph)) { error = "chunk " + std::to_string(c) + " after the grid is not a graph chunk"; return false; }
        if (c >= grid_chunks && !(r.min[0] < r.max[0] && r.min[1] < r.max[1] && r.min[2] < r.max[2])) { error = "graph chunk " + std::to_string(c) + " has empty bounds"; return false; }
        if (c >= grid_chunks && !(std::isfinite(r.min[0]) && std::isfinite(r.min[1]) && std::isfinite(r.min[2]) && std::isfinite(r.max[0]) && std::isfinite(r.max[1]) && std::isfinite(r.max[2]))) {
            error = "graph chunk " + std::to_string(c) + " has bounds that are not finite";
            return false;
        }
        if ((r.flags & flags::kFarReaching) != 0) w.far_.push_back(c);
    }
    if (!w.derive(error)) return false;
    w.has_layer_units_ = w.version_ == kIndexVersionLayers || (w.version_ >= kIndexVersionMaterials && std::any_of(w.records_.begin(), w.records_.end(), [](const ChunkRecord& r) { return r.layers != 1u; }));
    // packages: per target an id, then one entry per chunk
    if (const SectionEntry& pk = table[static_cast<int>(Section::Packages)]; pk.id != 0) {
        const std::uint64_t units = static_cast<std::uint64_t>(count) * w.unit_layers();
        const std::uint64_t per_target = 8 + units * sizeof(PackageEntry);
        if (!detail::package_section_holds(pk.items, pk.bytes, per_target)) { error = "the package section does not hold one entry per unit for each of its targets"; return false; }
        for (std::uint32_t t = 0; t < pk.items; ++t) {
            const std::uint8_t* head = bytes.data() + pk.offset + t * per_target;
            const std::uint32_t target = u32(head);
            if (target < static_cast<std::uint32_t>(PackageTarget::Server) || target > static_cast<std::uint32_t>(PackageTarget::Proxy) || u32(head + 4) != 0) { error = "unknown package target " + std::to_string(target); return false; }
            for (const auto& [seen, list] : w.packages_) if (seen == static_cast<PackageTarget>(target)) { error = "package target " + std::to_string(target) + " repeated"; return false; }
            std::vector<PackageEntry> entries(static_cast<std::size_t>(units));
            if (units != 0) std::memcpy(entries.data(), head + 8, static_cast<std::size_t>(units) * sizeof(PackageEntry));
            for (std::size_t u = 0; u < entries.size(); ++u)
                if (entries[u].stored > kMaxPackageBytes) { error = "unit " + std::to_string(u) + " names a package of " + std::to_string(entries[u].stored) + " bytes, at most 2^40"; return false; }
            w.packages_.emplace_back(static_cast<PackageTarget>(target), std::move(entries));
        }
    }
    // materials (version 5): flags head (8 bytes), then sorted deduplicated MaterialUse entries
    if (w.version_ >= kIndexVersionMaterials && table[static_cast<int>(Section::Materials)].id == 0) { error = "section 7 is missing"; return false; }
    if (const SectionEntry& mat = table[static_cast<int>(Section::Materials)]; mat.id != 0) {
        const std::uint64_t expected = 8 + static_cast<std::uint64_t>(mat.items) * sizeof(MaterialUse);
        if (mat.bytes != expected) { error = "the material section has the wrong size"; return false; }
        w.material_flags_ = u32(bytes.data() + mat.offset);
        const std::uint32_t known_flags = material_flags::kHasHlod | material_flags::kHasTerrainCdlod | (w.version_ >= kIndexVersionFlippedMaterials ? material_flags::kHasFlipped : 0u);
        if (u32(bytes.data() + mat.offset + 4) != 0 || (w.material_flags_ & ~known_flags) != 0) {
            error = "the material section carries unknown flags";
            return false;
        }
        w.materials_.resize(mat.items);
        if (mat.items != 0) std::memcpy(w.materials_.data(), bytes.data() + mat.offset + 8, static_cast<std::size_t>(mat.items) * sizeof(MaterialUse));
        for (std::size_t i = 0; i < w.materials_.size(); ++i) {
            if (i != 0 && std::tie(w.materials_[i - 1].material_id, w.materials_[i - 1].layout_hash) >= std::tie(w.materials_[i].material_id, w.materials_[i].layout_hash)) {
                error = "the material section is not strictly sorted";
                return false;
            }
        }
        w.has_materials_ = true;
    }
    // flipped materials (version 6): sorted deduplicated MaterialUse entries drawn under det < 0
    if (w.version_ >= kIndexVersionFlippedMaterials && table[static_cast<int>(Section::FlippedMaterials)].id == 0) { error = "section 8 is missing"; return false; }
    if (const SectionEntry& fm = table[static_cast<int>(Section::FlippedMaterials)]; fm.id != 0) {
        const std::uint64_t expected = static_cast<std::uint64_t>(fm.items) * sizeof(MaterialUse);
        if (fm.bytes != expected) { error = "the flipped material section has the wrong size"; return false; }
        w.flipped_materials_.resize(fm.items);
        if (fm.items != 0) std::memcpy(w.flipped_materials_.data(), bytes.data() + fm.offset, static_cast<std::size_t>(fm.items) * sizeof(MaterialUse));
        for (std::size_t i = 0; i < w.flipped_materials_.size(); ++i) {
            if (i != 0 && std::tie(w.flipped_materials_[i - 1].material_id, w.flipped_materials_[i - 1].layout_hash) >= std::tie(w.flipped_materials_[i].material_id, w.flipped_materials_[i].layout_hash)) {
                error = "the flipped material section is not strictly sorted";
                return false;
            }
        }
    }
    // navigation (version 7): one entry per profile in profile order, one settings hash
    if (const SectionEntry& nv = table[static_cast<int>(Section::Navigation)]; nv.id != 0) {
        if (nv.items > 8 || nv.bytes != static_cast<std::uint64_t>(nv.items) * sizeof(NavigationEntry)) { error = "the navigation section has the wrong size"; return false; }
        w.navigation_.resize(nv.items);
        if (nv.items != 0) std::memcpy(w.navigation_.data(), bytes.data() + nv.offset, nv.bytes);
        for (std::size_t i = 0; i < w.navigation_.size(); ++i)
            if (w.navigation_[i].profile != i || w.navigation_[i].settings_hash != w.navigation_[0].settings_hash) { error = "the navigation section's profiles are out of order or name two settings"; return false; }
    }
    w.file_bytes_ = bytes.size();
    out = std::move(w);
    return true;
}

bool detail::package_section_holds(std::uint64_t targets, std::uint64_t bytes, std::uint64_t per_target) noexcept {
    // at most one list per target, the length checked by division: a product of file values never wraps
    return targets <= 3 && per_target != 0 && bytes / per_target == targets && bytes % per_target == 0;
}

const PackageEntry* WorldIndex::package(PackageTarget target, std::uint32_t unit) const noexcept JAGE_LIFETIMEBOUND {
    for (const auto& [t, list] : packages_) if (t == target) return unit < list.size() ? &list[unit] : nullptr;
    return nullptr;
}

std::uint32_t WorldIndex::unit_layer(std::uint32_t unit) const noexcept {
    if (has_layer_units_) return unit / chunk_count();
    const std::uint32_t mask = records_[unit].layers;
    return mask == 0 ? 0u : static_cast<std::uint32_t>(std::countr_zero(mask));
}

bool WorldIndex::unit_present(std::uint32_t unit) const noexcept {
    if (unit >= unit_count()) return false;
    const ChunkRecord& r = records_[unit_chunk(unit)];
    if ((r.flags & (flags::kAbsent | flags::kFailed)) != 0) return false;
    return !has_layer_units_ || (r.layers >> unit_layer(unit) & 1u) != 0;
}

std::string WorldIndex::unit_name(std::uint32_t unit) const {
    std::string n(name(unit_chunk(unit)));
    if (has_layer_units_ && unit >= chunk_count()) n += "@" + layers_[unit_layer(unit)];
    return n;
}

bool WorldIndex::has_target(PackageTarget target) const noexcept {
    return std::any_of(packages_.begin(), packages_.end(), [&](const auto& p) { return p.first == target; });
}

std::string_view target_name(PackageTarget target) noexcept { return target == PackageTarget::Server ? "server" : target == PackageTarget::Client ? "client" : "proxy"; }

bool index_with_packages(std::span<const std::uint8_t> index, std::span<const TargetPackages> targets, std::vector<std::uint8_t>& out, std::string& error) {
    WorldIndex parsed;
    if (!WorldIndex::parse(index, parsed, error)) return false;
    for (const TargetPackages& t : targets) if (t.chunks.size() != parsed.unit_count()) { error = "a target names " + std::to_string(t.chunks.size()) + " packages for " + std::to_string(parsed.unit_count()) + " units"; return false; }
    const std::uint32_t sections = u32(index.data() + 20);
    std::vector<SectionEntry> kept;
    for (std::uint32_t s = 0; s < sections; ++s) {
        const std::uint8_t* e = index.data() + kHeaderBytes + static_cast<std::size_t>(s) * kSectionEntryBytes;
        SectionEntry entry{u32(e), u32(e + 4), u32(e + 8), u32(e + 12)};
        if (entry.id != static_cast<std::uint32_t>(Section::Packages) && entry.id != static_cast<std::uint32_t>(Section::Navigation)) kept.push_back(entry);
    }
    const TargetPackages* nav = nullptr;
    for (const TargetPackages& t : targets) if (t.target == PackageTarget::Server && !t.navigation.empty()) nav = &t;
    if (nav != nullptr && parsed.version() < kIndexVersionFlippedMaterials) { error = "a version " + std::to_string(parsed.version()) + " index takes no navigation section: build the index again"; return false; }
    if (nav != nullptr && nav->navigation.size() > 8) { error = "more than 8 navigation profiles"; return false; }
    std::sort(kept.begin(), kept.end(), [](const SectionEntry& a, const SectionEntry& b) { return a.id < b.id; });
    const std::uint32_t total = static_cast<std::uint32_t>(kept.size()) + (targets.empty() ? 0u : 1u) + (nav != nullptr ? 1u : 0u);
    std::vector<std::uint8_t> b(index.begin(), index.begin() + kHeaderBytes);
    std::uint32_t version = parsed.version() >= kIndexVersionGraph ? parsed.version() : targets.empty() ? kIndexVersionPlain : 2u;
    if (nav != nullptr) version = kIndexVersionNavigation;
    std::memcpy(b.data() + 8, &version, 4);
    std::memcpy(b.data() + 20, &total, 4);
    b.resize(kHeaderBytes + total * kSectionEntryBytes, 0);
    const auto align8 = [&] { while (b.size() % 8 != 0) b.push_back(0); };
    const auto entry = [&](std::uint32_t slot, std::uint32_t id, std::uint32_t items, std::size_t begin) {
        const std::uint32_t v[4] = {id, items, static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(b.size() - begin)};
        std::memcpy(b.data() + kHeaderBytes + slot * kSectionEntryBytes, v, sizeof v);
    };
    std::uint32_t slot = 0;
    for (const SectionEntry& e : kept) {
        align8();
        const std::size_t begin = b.size();
        b.insert(b.end(), index.begin() + static_cast<std::ptrdiff_t>(e.offset), index.begin() + static_cast<std::ptrdiff_t>(e.offset) + static_cast<std::ptrdiff_t>(e.bytes));
        entry(slot++, e.id, e.items, begin);
    }
    if (!targets.empty()) {
        align8();
        const std::size_t begin = b.size();
        for (const TargetPackages& t : targets) {
            const std::uint32_t head[2] = {static_cast<std::uint32_t>(t.target), 0};
            const auto* p = reinterpret_cast<const std::uint8_t*>(head);
            b.insert(b.end(), p, p + sizeof head);
            const auto* c = reinterpret_cast<const std::uint8_t*>(t.chunks.data());
            b.insert(b.end(), c, c + t.chunks.size() * sizeof(PackageEntry));
        }
        entry(slot++, static_cast<std::uint32_t>(Section::Packages), static_cast<std::uint32_t>(targets.size()), begin);
    }
    if (nav != nullptr) {
        align8();
        const std::size_t begin = b.size();
        const auto* p = reinterpret_cast<const std::uint8_t*>(nav->navigation.data());
        b.insert(b.end(), p, p + nav->navigation.size() * sizeof(NavigationEntry));
        entry(slot++, static_cast<std::uint32_t>(Section::Navigation), static_cast<std::uint32_t>(nav->navigation.size()), begin);
    }
    align8();
    const core::Sha256 footer = core::sha256(b);
    b.insert(b.end(), footer.bytes.begin(), footer.bytes.end());
    out = std::move(b);
    return WorldIndex::parse(out, parsed, error);
}

bool WorldIndex::read(std::string_view path, WorldIndex& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    return parse(bytes, out, error);
}

bool WorldIndex::derive(std::string& error) {
    const std::uint32_t cells = grid_chunks_;
    const auto nx = static_cast<std::uint32_t>(grid_.nx);
    // the cells a graph chunk's bounds overlap, half-open like a position's cell; `beyond` when they reach past the grid
    const auto span = [&](std::uint32_t c, std::int64_t& x0, std::int64_t& x1, std::int64_t& z0, std::int64_t& z1, bool& beyond) {
        const ChunkRecord& r = records_[c];
        const std::int64_t ux0 = grid_.unbounded(static_cast<double>(r.min[0]), grid_.origin_x), uz0 = grid_.unbounded(static_cast<double>(r.min[2]), grid_.origin_z);
        const std::int64_t ux1 = grid_.unbounded(static_cast<double>(r.max[0]), grid_.origin_x), uz1 = grid_.unbounded(static_cast<double>(r.max[2]), grid_.origin_z);
        beyond = ux0 < 0 || uz0 < 0 || ux1 >= grid_.nx || uz1 >= grid_.nz;
        x0 = std::max<std::int64_t>(0, ux0);
        z0 = std::max<std::int64_t>(0, uz0);
        x1 = std::min<std::int64_t>(grid_.nx - 1, ux1);
        z1 = std::min<std::int64_t>(grid_.nz - 1, uz1);
        return x0 <= x1 && z0 <= z1;
    };
    // both lists' lengths in 64 bits before any is filled: the per-cell counts below stay inside 32 bits
    std::uint64_t overlays = 0, covers = 0;
    for (std::uint32_t c = grid_chunks_; c < records_.size(); ++c) {
        std::int64_t x0 = 0, x1 = 0, z0 = 0, z1 = 0;
        bool beyond = false;
        if (span(c, x0, x1, z0, z1, beyond)) overlays += static_cast<std::uint64_t>(x1 - x0 + 1) * static_cast<std::uint64_t>(z1 - z0 + 1);
    }
    for (std::uint32_t c = 0; c < cells; ++c) {
        const ChunkRecord& r = records_[c];
        covers += static_cast<std::uint64_t>(r.cover[2] - r.cover[0] + 1) * static_cast<std::uint64_t>(r.cover[3] - r.cover[1] + 1);
    }
    if (overlays > kMaxCellEntries || covers > kMaxCellEntries) {
        error = "the covers name " + std::to_string(covers) + " and the graph chunks " + std::to_string(overlays) + " cells, at most " + std::to_string(kMaxCellEntries) + " each";
        return false;
    }
    outside_.clear();
    overlay_start_.assign(static_cast<std::size_t>(cells) + 1, 0);
    covering_start_.assign(static_cast<std::size_t>(cells) + 1, 0);
    for (int pass = 0; pass < 2; ++pass) {
        for (std::uint32_t c = grid_chunks_; c < records_.size(); ++c) {
            std::int64_t x0 = 0, x1 = 0, z0 = 0, z1 = 0;
            bool beyond = false;
            const bool over = span(c, x0, x1, z0, z1, beyond);
            if (pass == 0 && (beyond || !over)) outside_.push_back(c);
            if (!over) continue;
            for (std::int64_t z = z0; z <= z1; ++z)
                for (std::int64_t x = x0; x <= x1; ++x) {
                    const auto cell = static_cast<std::uint32_t>(z * nx + x);
                    if (pass == 0) ++overlay_start_[cell + 1]; else overlay_[overlay_start_[cell]++] = c;
                }
        }
        for (std::uint32_t c = 0; c < cells; ++c) {
            const ChunkRecord& r = records_[c];
            for (std::uint32_t z = r.cover[1]; z <= r.cover[3]; ++z)
                for (std::uint32_t x = r.cover[0]; x <= r.cover[2]; ++x) {
                    const std::uint32_t cell = z * nx + x;
                    if (cell == c) continue;
                    if (pass == 0) ++covering_start_[cell + 1]; else covering_[covering_start_[cell]++] = c;
                }
        }
        if (pass == 0) {
            for (std::uint32_t c = 0; c < cells; ++c) { overlay_start_[c + 1] += overlay_start_[c]; covering_start_[c + 1] += covering_start_[c]; }
            overlay_.resize(overlay_start_[cells]);
            covering_.resize(covering_start_[cells]);
        } else {
            // the placing pass moved each start to the next cell's
            for (std::uint32_t c = cells; c > 0; --c) { overlay_start_[c] = overlay_start_[c - 1]; covering_start_[c] = covering_start_[c - 1]; }
            overlay_start_[0] = covering_start_[0] = 0;
        }
    }
    return true;
}

float round_down(double v) noexcept { const auto f = static_cast<float>(v); return static_cast<double>(f) > v ? std::nextafter(f, -INFINITY) : f; }
float round_up(double v) noexcept { const auto f = static_cast<float>(v); return static_cast<double>(f) < v ? std::nextafter(f, INFINITY) : f; }

void graph_space(ChunkRecord& r, const GridLookup& grid, const double min[3], const double max[3]) noexcept {
    const auto cell = [](std::int64_t v, std::int32_t n) { return static_cast<std::uint16_t>(std::clamp<std::int64_t>(v, 0, static_cast<std::int64_t>(n) - 1)); };
    for (int a = 0; a < 3; ++a) { r.min[a] = round_down(min[a]); r.max[a] = round_up(max[a]); }
    r.cover[0] = cell(grid.unbounded(min[0], grid.origin_x), grid.nx);
    r.cover[1] = cell(grid.unbounded(min[2], grid.origin_z), grid.nz);
    r.cover[2] = std::max(r.cover[0], cell(grid.unbounded(max[0], grid.origin_x), grid.nx));
    r.cover[3] = std::max(r.cover[1], cell(grid.unbounded(max[2], grid.origin_z), grid.nz));
}

bool WorldIndex::set_space(std::uint32_t chunk, const double min[3], const double max[3], std::string& error) {
    if (chunk >= chunk_count() || !is_graph(chunk)) { error = "only a graph chunk's space is its bounds"; return false; }
    const ChunkRecord was = records_[chunk];
    graph_space(records_[chunk], grid_, min, max);
    if (derive(error)) return true;
    records_[chunk] = was;
    return false;
}

std::uint32_t WorldIndex::locate(double x, double y, double z) const noexcept { return place_of(x, y, z).chunk; }

Place WorldIndex::place_of(double x, double y, double z) const noexcept {
    Place p;
    const auto clamp32 = [](std::int64_t v) { return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, INT32_MIN / 4, INT32_MAX / 4)); };
    p.x = clamp32(grid_.unbounded(x, grid_.origin_x));
    p.z = clamp32(grid_.unbounded(z, grid_.origin_z));
    const auto inside = [&](std::uint32_t c) {
        const ChunkRecord& r = records_[c];
        return x >= static_cast<double>(r.min[0]) && x < static_cast<double>(r.max[0]) && y >= static_cast<double>(r.min[1]) && y < static_cast<double>(r.max[1]) &&
               z >= static_cast<double>(r.min[2]) && z < static_cast<double>(r.max[2]);
    };
    const std::uint32_t cell = grid_.cell_of(x, z);
    for (const std::uint32_t g : cell == kNoChunk ? std::span<const std::uint32_t>(outside_) : overlay(cell))
        if (inside(g)) { p.chunk = g; return p; }
    p.chunk = cell;
    return p;
}

void WorldIndex::walk(const Place& from, std::int32_t radius, WalkScratch& s, std::vector<Reach>& out) const {
    out.clear();
    if (radius < 0) return;
    const std::uint32_t n = chunk_count();
    if (s.stamp.size() != n) {
        s.stamp.assign(n, 0);
        s.chunk_stamp.assign(n, 0);
        s.hops.assign(n, 0);
        s.chunk_hops.assign(n, 0);
        s.generation = 0;
    }
    if (++s.generation == 0) {
        std::fill(s.stamp.begin(), s.stamp.end(), 0);
        std::fill(s.chunk_stamp.begin(), s.chunk_stamp.end(), 0);
        s.generation = 1;
    }
    const std::uint32_t gen = s.generation;
    if (s.levels.size() < static_cast<std::size_t>(radius) + 1) s.levels.resize(static_cast<std::size_t>(radius) + 1);
    for (std::int32_t l = 0; l <= radius; ++l) s.levels[static_cast<std::size_t>(l)].clear();
    const auto reach = [&](std::uint32_t place, std::int32_t h) {
        if (s.stamp[place] == gen && s.hops[place] <= h) return;
        s.stamp[place] = gen;
        s.hops[place] = h;
        s.levels[static_cast<std::size_t>(h)].push_back(place);
    };
    const std::int32_t nx = grid_.nx, nz = grid_.nz;
    if (from.chunk != kNoChunk) {
        reach(from.chunk, 0);
    } else {
        // beyond the grid: its border cells within the radius, each at its Chebyshev distance
        const std::int64_t x0 = std::max<std::int64_t>(0, static_cast<std::int64_t>(from.x) - radius), x1 = std::min<std::int64_t>(nx - 1, static_cast<std::int64_t>(from.x) + radius);
        const std::int64_t z0 = std::max<std::int64_t>(0, static_cast<std::int64_t>(from.z) - radius), z1 = std::min<std::int64_t>(nz - 1, static_cast<std::int64_t>(from.z) + radius);
        for (std::int64_t z = z0; z <= z1; ++z)
            for (std::int64_t x = x0; x <= x1; ++x) {
                if (x != 0 && z != 0 && x != nx - 1 && z != nz - 1) continue;
                const std::int64_t h = std::max(std::abs(x - from.x), std::abs(z - from.z));
                if (h <= radius) reach(static_cast<std::uint32_t>(z * nx + x), static_cast<std::int32_t>(h));
            }
    }
    for (std::int32_t l = 0; l <= radius; ++l) {
        for (std::size_t i = 0; i < s.levels[static_cast<std::size_t>(l)].size(); ++i) {
            const std::uint32_t p = s.levels[static_cast<std::size_t>(l)][i];
            if (s.hops[p] != l || l == radius) continue;
            if (p < grid_chunks_) {
                const std::int32_t px = static_cast<std::int32_t>(p % static_cast<std::uint32_t>(nx)), pz = static_cast<std::int32_t>(p / static_cast<std::uint32_t>(nx));
                for (std::int32_t dz = -1; dz <= 1; ++dz)
                    for (std::int32_t dx = -1; dx <= 1; ++dx) {
                        const std::int32_t qx = px + dx, qz = pz + dz;
                        if ((dx | dz) == 0 || qx < 0 || qz < 0 || qx >= nx || qz >= nz) continue;
                        reach(static_cast<std::uint32_t>(qz * nx + qx), l + 1);
                    }
            }
            for (const Neighbour& e : explicit_neighbours(p)) reach(e.chunk, l + 1);
        }
    }
    s.touched.clear();
    const auto want = [&](std::uint32_t c, std::int32_t h) {
        if (s.chunk_stamp[c] != gen) { s.chunk_stamp[c] = gen; s.chunk_hops[c] = h; s.touched.push_back(c); }
        else if (h < s.chunk_hops[c]) s.chunk_hops[c] = h;
    };
    for (std::int32_t l = 0; l <= radius; ++l)
        for (const std::uint32_t p : s.levels[static_cast<std::size_t>(l)]) {
            if (s.hops[p] != l) continue;
            want(p, l);
            if (p >= grid_chunks_) continue;
            for (std::uint32_t i = covering_start_[p]; i < covering_start_[p + 1]; ++i) want(covering_[i], l);
        }
    std::sort(s.touched.begin(), s.touched.end());
    out.reserve(s.touched.size());
    for (const std::uint32_t c : s.touched) {
        std::int32_t own = s.chunk_hops[c];
        if (c < grid_chunks_ && s.stamp[c] == gen) own = s.hops[c];
        else if (c < grid_chunks_) {
            const ChunkRecord& r = records_[c];
            own = static_cast<std::int32_t>(std::max<std::int64_t>(radius + 1, std::max(std::abs(static_cast<std::int64_t>(r.x) - from.x), std::abs(static_cast<std::int64_t>(r.z) - from.z))));
        }
        out.push_back(Reach{c, s.chunk_hops[c], own});
    }
}

std::string_view portal_kind_name(std::uint16_t kind) noexcept {
    switch (static_cast<PortalKind>(kind)) {
    case PortalKind::TerrainEdge: return "terrain_edge";
    case PortalKind::Door: return "door";
    case PortalKind::Teleporter: return "teleporter";
    }
    return "unknown";
}

void WorldIndex::chunks_wanted(std::int32_t x, std::int32_t z, std::int32_t radius, std::vector<std::uint32_t>& out) const {
    out.clear();
    if (radius < 0) return;
    // a chunk that is not far-reaching covers at most the cells next to it
    const std::int64_t reach = static_cast<std::int64_t>(radius) + 1;
    const std::int64_t x0 = std::max<std::int64_t>(0, x - reach), x1 = std::min<std::int64_t>(grid_.nx - 1, static_cast<std::int64_t>(x) + reach);
    const std::int64_t z0 = std::max<std::int64_t>(0, z - reach), z1 = std::min<std::int64_t>(grid_.nz - 1, static_cast<std::int64_t>(z) + reach);
    const auto wanted = [&](std::uint32_t c) {
        const CellRange r = covered(c);
        return static_cast<std::int64_t>(x) >= static_cast<std::int64_t>(r.x0) - radius && static_cast<std::int64_t>(x) <= static_cast<std::int64_t>(r.x1) + radius &&
               static_cast<std::int64_t>(z) >= static_cast<std::int64_t>(r.z0) - radius && static_cast<std::int64_t>(z) <= static_cast<std::int64_t>(r.z1) + radius;
    };
    for (std::int64_t cz = z0; cz <= z1; ++cz)
        for (std::int64_t cx = x0; cx <= x1; ++cx) {
            const std::uint32_t c = static_cast<std::uint32_t>(cz * grid_.nx + cx);
            if ((records_[c].flags & flags::kFarReaching) == 0 && wanted(c)) out.push_back(c);
        }
    const std::size_t window = out.size();
    for (const std::uint32_t c : far_) if (wanted(c)) out.push_back(c);
    if (out.size() != window) std::inplace_merge(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(window), out.end());
}

std::string_view WorldIndex::name(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND {
    if (chunk >= records_.size()) return {};
    return std::string_view(names_.data() + records_[chunk].name);
}

std::uint32_t WorldIndex::find(std::string_view n) const noexcept {
    const auto it = std::lower_bound(sorted_.begin(), sorted_.end(), n, [this](std::uint32_t r, std::string_view key) { return name(r) < key; });
    return it != sorted_.end() && name(*it) == n ? *it : kNoChunk;
}

std::uint32_t WorldIndex::find_unit(std::string_view n) const noexcept {
    const std::size_t at = n.rfind('@');
    if (at == std::string_view::npos || !has_layer_units_) return find(n);
    const std::uint32_t chunk = find(n.substr(0, at));
    const auto layer = std::find(layers_.begin(), layers_.end(), n.substr(at + 1));
    if (chunk == kNoChunk || layer == layers_.end() || layer == layers_.begin()) return kNoChunk;
    return unit_of(chunk, static_cast<std::uint32_t>(layer - layers_.begin()));
}

std::size_t WorldIndex::resident_bytes() const noexcept {
    std::size_t n = sizeof *this + records_.capacity() * sizeof(ChunkRecord) + offsets_.capacity() * 4 + neighbours_.capacity() * sizeof(Neighbour);
    n += sorted_.capacity() * 4 + far_.capacity() * 4 + names_.capacity() + key_.capacity() + layers_.capacity() * sizeof(std::string);
    for (const std::string& l : layers_) n += l.capacity();
    n += packages_.capacity() * sizeof(packages_[0]) + portals_.capacity() * sizeof(PortalRecord) + vertices_.capacity() * 4 + explicit_.capacity() * 4;
    n += (overlay_start_.capacity() + overlay_.capacity() + outside_.capacity() + covering_start_.capacity() + covering_.capacity()) * 4;
    n += materials_.capacity() * sizeof(MaterialUse);
    for (const auto& p : packages_) n += p.second.capacity() * sizeof(PackageEntry);
    return n;
}

std::string flag_names(std::uint32_t f) {
    std::string s;
    const auto add = [&](std::uint32_t bit, const char* name) { if ((f & bit) != 0) { if (!s.empty()) s += ','; s += name; } };
    add(flags::kAlwaysLoaded, "always-loaded");
    add(flags::kFailed, "failed");
    add(flags::kAbsent, "absent");
    add(flags::kExplicitBounds, "explicit-bounds");
    add(flags::kOutlier, "outlier");
    add(flags::kFarReaching, "far-reaching");
    add(flags::kGraph, "graph");
    return s;
}

core::json::Value index_json(const WorldIndex& index) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
    const auto hex8 = [](const std::uint8_t* d) { static const char* digits = "0123456789abcdef"; std::string s; for (int i = 0; i < 8; ++i) { s += digits[d[i] >> 4]; s += digits[d[i] & 15]; } return s; };
    const GridLookup& g = index.grid();
    Object grid{{"origin", Value(Array{Value(g.origin_x), Value(g.origin_z)})}, {"cell", Value(g.cell)}, {"count", Value(Array{u(static_cast<std::uint64_t>(g.nx)), u(static_cast<std::uint64_t>(g.nz))})}, {"key", Value(std::string(index.key_pattern()))}};
    Array layers;
    for (const std::string& l : index.layer_names()) layers.emplace_back(l);
    Array chunks;
    std::uint64_t entities = 0, shapes = 0;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        const ChunkRecord& r = index.record(c);
        entities += r.entities;
        shapes += r.shapes;
        Array flag_list;
        const std::string names = flag_names(r.flags);
        for (std::string_view rest = names; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            flag_list.emplace_back(std::string(rest.substr(0, comma)));
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        }
        Object packages;
        for (const PackageTarget t : {PackageTarget::Server, PackageTarget::Client, PackageTarget::Proxy}) {
            const PackageEntry* p = index.package(t, c);
            if (p == nullptr) continue;
            core::Sha256 h;
            std::memcpy(h.bytes.data(), p->sha256, 32);
            packages.emplace_back(std::string(target_name(t)), Value(Object{{"sha256", Value(p->present() ? h.hex() : std::string())}, {"stored", u(p->stored)}}));
        }
        Array neighbours;
        for (const Neighbour& n : index.neighbours(c)) {
            Object o{{"chunk", Value(std::string(index.name(n.chunk)))}, {"kind", Value(std::string(portal_kind_name(n.kind)))}};
            o.emplace_back(n.kind == static_cast<std::uint16_t>(PortalKind::TerrainEdge) ? "side" : "portal", u(n.side));
            neighbours.emplace_back(std::move(o));
        }
        const auto v3 = [](const float* p) { return Value(Array{Value(static_cast<double>(p[0])), Value(static_cast<double>(p[1])), Value(static_cast<double>(p[2]))}); };
        chunks.emplace_back(Object{{"name", Value(std::string(index.name(c)))},
                                   {"x", u(r.x)},
                                   {"z", u(r.z)},
                                   {"flags", Value(std::move(flag_list))},
                                   {"layers", u(r.layers)},
                                   {"bounds", Value(Object{{"min", v3(r.min)}, {"max", v3(r.max)}})},
                                   {"cover", Value(Array{u(r.cover[0]), u(r.cover[1]), u(r.cover[2]), u(r.cover[3])})},
                                   {"entities", u(r.entities)},
                                   {"shapes", u(r.shapes)},
                                   {"digest", Value(hex8(r.digest))},
                                   {"packages", Value(std::move(packages))},
                                   {"neighbours", Value(std::move(neighbours))}});
    }
    Array portals;
    for (const PortalRecord& p : index.portals()) {
        const auto f3 = [](const float* v) { return Value(Array{Value(static_cast<double>(v[0])), Value(static_cast<double>(v[1])), Value(static_cast<double>(v[2]))}); };
        Array aperture;
        const std::span<const float> pts = index.portal_vertices(p);
        for (std::size_t i = 0; i + 1 < pts.size(); i += 2) aperture.emplace_back(Array{Value(static_cast<double>(pts[i])), Value(static_cast<double>(pts[i + 1]))});
        Object o{{"from", Value(std::string(index.name(p.from)))}, {"to", Value(std::string(index.name(p.to)))}, {"kind", Value(std::string(portal_kind_name(p.kind)))},
                 {"position", f3(p.position)},
                 {"rotation", Value(Array{Value(static_cast<double>(p.rotation[0])), Value(static_cast<double>(p.rotation[1])), Value(static_cast<double>(p.rotation[2])), Value(static_cast<double>(p.rotation[3]))})},
                 {"aperture", Value(std::move(aperture))}};
        if (p.kind == static_cast<std::uint16_t>(PortalKind::Teleporter)) o.emplace_back("destination", f3(p.destination));
        portals.emplace_back(std::move(o));
    }
    return Value(Object{{"format", Value("jage-world-index")},
                        {"version", u(index.version())},
                        {"kind", Value(index.kind() == IndexKind::Grid ? "grid" : "graph")},
                        {"sha256", Value(index.hash().hex())},
                        {"bytes", u(index.file_bytes())},
                        {"grid", Value(std::move(grid))},
                        {"layers", Value(std::move(layers))},
                        {"chunk_count", u(index.chunk_count())},
                        {"portals", u(index.portal_count())},
                        {"terrain_edges", u(index.terrain_edge_count())},
                        {"graph_chunks", u(index.chunk_count() - index.grid_chunk_count())},
                        {"portal_records", Value(std::move(portals))},
                        {"entities", u(entities)},
                        {"shapes", u(shapes)},
                        {"materials", u(index.materials().size())},
                        {"flipped_materials", u(index.flipped_materials().size())},
                        {"has_hlod", Value(index.has_hlod())},
                        {"has_terrain_cdlod", Value(index.has_terrain_cdlod())},
                        {"has_flipped", Value(index.has_flipped())},
                        {"chunks", Value(std::move(chunks))}});
}

}  // namespace jage::streaming
