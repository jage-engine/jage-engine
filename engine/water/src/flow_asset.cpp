#include "flow_asset.hpp"
#include "bank_asset.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/streaming/package.hpp"

namespace jage::water::detail {
namespace {

using Bytes = std::vector<std::uint8_t>;
using Fields = std::map<std::uint64_t, std::shared_ptr<Current>>;
constexpr std::string_view kFolder = "water-flow", kExtension = ".jageflows";
constexpr std::size_t kMaxFile = 18u << 20;
static_assert(sizeof(RiverDrop) == 44 && sizeof(FlowPaint) == 28);
constexpr std::size_t kMaxSection = 512u << 20;
static_assert(sizeof(RiverBand) == 32);
static_assert(std::endian::native == std::endian::little && sizeof(FlowCell) == 12 && sizeof(Vec2) == 8);
MakeTexture g_texels = nullptr;

template<class T> bool take(std::span<const std::uint8_t>& bytes, T& out) {
    if (bytes.size() < sizeof out) return false;
    std::memcpy(&out, bytes.data(), sizeof out);
    bytes = bytes.subspan(sizeof out);
    return true;
}

template<class T> void put(Bytes& bytes, const T& v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    bytes.insert(bytes.end(), p, p + sizeof v);
}

Fields wanted(const scene::Document& doc) {
    Fields fields;
    for (const scene::LocalId id : doc.all()) {
        const auto& components = doc.find(id)->components;
        const auto it = components.find("Water");
        if (it == components.end()) continue;
        const auto* ref = it->second.find("flow_field");
        if (!ref || ref->type() != core::json::Type::String) continue;
        const auto key = assets::AssetId::parse(ref->as_string()).value;
        if (key == 0 || fields.contains(key)) continue;
        fields[key] = std::make_shared<Current>(key);
    }
    return fields;
}

template<class T> void append(Bytes& bytes, const std::vector<T>& rows) {
    if (rows.empty()) return;
    const auto* p = reinterpret_cast<const std::uint8_t*>(rows.data());
    bytes.insert(bytes.end(), p, p + sizeof(T) * rows.size());
}

template<class T> bool read_rows(std::span<const std::uint8_t>& bytes, std::vector<T>& rows, std::size_t count) {
    if (count > bytes.size() / sizeof(T)) return false;
    rows.resize(count);
    if (count) std::memcpy(rows.data(), bytes.data(), count * sizeof(T));
    bytes = bytes.subspan(count * sizeof(T));
    return true;
}

std::string quantity(std::size_t n, const char* unit) {
    return std::to_string(n) + " " + unit + (n == 1 ? "" : "s");
}

bool parse(std::span<const std::uint8_t> bytes, FlowField& f, std::string& error) {
    const auto size = bytes.size();
    const auto read = [&](const char* name, auto& value) {
        if (take(bytes, value)) return true;
        error = std::string("JAGEFLOW ") + name + " at byte " + std::to_string(size - bytes.size()) + " has " +
                quantity(bytes.size(), "byte") + ", expected " + std::to_string(sizeof value);
        return false;
    };
    char magic[8];
    if (!read("magic", magic)) return false;
    for (std::size_t i = 0; i < sizeof magic; ++i) {
        if (magic[i] == "JAGEFLOW"[i]) continue;
        error = "JAGEFLOW magic at byte " + std::to_string(i) + " is " + std::to_string(static_cast<unsigned char>(magic[i])) +
                ", expected " + std::to_string("JAGEFLOW"[i]);
        return false;
    }
    std::uint32_t version = 0, mask = 0, strokes = 0, drops = 0, bands = 0;
    if (!read("version", version)) return false;
    if (version < 1 || version > 3) {
        error = "JAGEFLOW version at byte 8 is " + std::to_string(version) + ", expected 1 to 3";
        return false;
    }
    if (!read("width", f.width) || !read("height", f.height) || !read("minimum X", f.min.x) || !read("minimum Z", f.min.y) ||
        !read("maximum X", f.max.x) || !read("maximum Z", f.max.y)) return false;
    if (version >= 2 && (!read("source", f.source) || !read("white water flag", mask) ||
        !read("stroke count", strokes) || !read("drop count", drops))) return false;
    if (version == 3 && (!read("band count", bands) || !read("outlet", f.outlet))) return false;
    if (!validate_flow_header(f, mask, strokes, drops, bands, error)) return false;
    const auto rows = [&](const char* name, std::size_t offset, auto& records, std::size_t count) {
        if (read_rows(bytes, records, count)) return true;
        const auto stride = sizeof(records[0]);
        error = std::string("JAGEFLOW ") + name + " at byte " + std::to_string(offset) + " requires " + quantity(count, "record") +
                " of " + quantity(stride, "byte") + " at byte " + std::to_string(size - bytes.size()) + ", found " +
                quantity(bytes.size(), "byte") + ", missing " + quantity(count - bytes.size() / stride, "record");
        return false;
    };
    if (!rows("grid", 12, f.cells, std::size_t{f.width} * f.height) || !rows("white water flag", 44, f.white_water, mask * f.cells.size()) ||
        !rows("stroke count", 48, f.paint, strokes) || !rows("drop count", 52, f.drops, drops) || !rows("band count", 56, f.sheet, bands)) return false;
    if (!bytes.empty()) {
        error = "JAGEFLOW ends at byte " + std::to_string(size - bytes.size()) + ", found " + quantity(bytes.size(), "extra byte") + ", expected 0";
        return false;
    }
    f.from_banks = f.source != 0 || !f.drops.empty() || !f.sheet.empty();
    return validate_flow(f, error);
}

void publish(Current& target, FlowField field) {
    auto ready = std::make_shared<StoredFlowField>();
    ready->reaches = sheet_reaches(field.sheet);
    ready->generation = next_flow_generation();
    if (g_texels) ready->texels = g_texels(field);
    ready->field = std::move(field);
    target.publish(std::move(ready));
}

bool sources(const platform::ResolvedRoot* root, const Fields& fields, Bytes* section, std::string& error) {
    if (fields.empty()) return true;
    JAGE_PROFILE_ZONE("water.flow-read", "water");
    assets::Manifest manifest;
    std::string path;
    if (!root || !assets::manifest_file(*root, path, error) || !manifest.load(path)) {
        error = "cannot read the flow fields' asset manifest: " + error;
        return false;
    }
    for (const auto& [id, request] : fields) {
        const assets::AssetId asset{id};
        const auto* entry = manifest.find(manifest.resolve(asset));
        Bytes bytes;
        if (!entry || entry->missing || !entry->path.ends_with(".jageflow") || !assets::project_file(*root, entry->path, path, error) ||
            !platform::read_file_bounded(path, kMaxFile, bytes)) {
            error = "Water.flow_field " + asset.str() + " needs a readable .jageflow asset: " + error;
            return false;
        }
        FlowField field;
        if (!parse(bytes, field, error)) { error = entry->path + ": " + error; return false; }
        if (!section) {
            publish(*request, std::move(field));
            continue;
        }
        if (section->size() + 12 + bytes.size() > kMaxSection) { error = "over 512 MiB of flow fields in one document"; return false; }
        put(*section, id);
        put(*section, static_cast<std::uint32_t>(bytes.size()));
        section->insert(section->end(), bytes.begin(), bytes.end());
    }
    return true;
}

bool bake(const platform::ResolvedRoot* root, const scene::Document& doc, Bytes& bytes, std::string& error) {
    bytes.clear();
    if (sources(root, wanted(doc), &bytes, error)) return true;
    bytes.clear();
    return false;
}

bool read_section(std::span<const std::uint8_t> bytes, Fields& fields, std::string& error) {
    JAGE_PROFILE_ZONE("water.flow-decode", "water");
    if (bytes.empty() || bytes.size() > kMaxSection) { error = "invalid size of water flow section"; return false; }
    std::uint64_t previous = 0;
    while (!bytes.empty()) {
        std::uint64_t id = 0;
        std::uint32_t size = 0;
        if (!take(bytes, id) || id <= previous || !take(bytes, size) || size > bytes.size() || size > kMaxFile) {
            error = "invalid water flow section entry";
            return false;
        }
        FlowField field;
        if (!parse(bytes.first(size), field, error)) return false;
        auto& current = fields[id];
        if (!current) current = std::make_shared<Current>(id);
        publish(*current, std::move(field));
        previous = id;
        bytes = bytes.subspan(size);
    }
    return true;
}

scene::SceneBinding binding(Fields fields) {
    return [fields = std::move(fields)](ecs::World& world, std::span<const ecs::Entity> rows) {
        for (const auto row : rows) {
            const Water* body = world.get_read<Water>(row);
            if (!body) continue;
            const auto it = fields.find(body->flow_field.id);
            if (it != fields.end()) bind_flow(world, row, it->second);
        }
    };
}

bool bake_chunk(const platform::ResolvedRoot* root, const scene::Document& doc, Bytes& out, std::string& error) {
    Bytes banks;
    if (!bake(root,doc,out,error) || !pack_banks(root,doc,banks,error)) return false;
    if (banks.empty()) return true;
    if (out.size()+banks.size()+12 > kMaxSection) { error = "over 512 MiB of water in one chunk"; return false; }
    Bytes combined;
    put(combined,std::uint64_t{0});
    put(combined,static_cast<std::uint32_t>(banks.size()));
    combined.insert(combined.end(),banks.begin(),banks.end());
    combined.insert(combined.end(),out.begin(),out.end());
    out = std::move(combined);
    return true;
}
bool decode(std::span<const std::uint8_t> bytes, scene::SceneBinding& bind, std::string& error) {
    Fields fields;
    scene::SceneBinding banks;
    auto header = bytes;
    std::uint64_t id = 0;
    if (take(header,id) && !id) {
        std::uint32_t size = 0;
        if (!take(header,size) || size > header.size() || bytes.size() > kMaxSection) { error = "invalid bank size"; return false; }
        if (!unpack_banks(header.first(size),banks,error)) return false;
        bytes = header.subspan(size);
        if (bytes.empty()) { bind = std::move(banks); return true; }
    }
    if (!read_section(bytes, fields, error)) return false;
    bind = [flows=binding(std::move(fields)),banks=std::move(banks)](ecs::World& w,std::span<const ecs::Entity> rows) {
        flows(w,rows);
        if (banks) banks(w,rows);
    };
    return true;
}

bool bake_scene(const scene::Project& project, const scene::Document& doc, Bytes& bytes, std::string& error, const std::atomic<bool>*) {
    return bake(project.resolved_root().get(), doc, bytes, error);
}

scene::SceneBinding prepare(const scene::Project& project, const scene::Document& doc, bool immediate, scene::SceneReads* reads) {
    Fields fields = wanted(doc);
    if (fields.empty()) return {};
    std::shared_ptr<std::atomic_bool> done;
    if (reads) done = reads->emplace_back(std::make_shared<std::atomic_bool>(false));
    prepare_water_asset(immediate, [fields, root = project.resolved_root(), sidecar = scene::scene_file_path(kFolder, doc.name(), kExtension)](std::string& error) mutable {
        std::string file;
        if (root && root->inside(sidecar, file, error) && platform::exists(file)) {
            Bytes bytes;
            if (platform::read_file_bounded(file, kMaxSection, bytes) && read_section(bytes, fields, error)) return true;
            error = sidecar + " does not load: " + error;
            return false;
        }
        return sources(root.get(), fields, nullptr, error);
    }, std::move(done));
    return binding(std::move(fields));
}
}  // namespace

std::vector<RiverReach> sheet_reaches(std::span<const RiverBand> sheet) {
    constexpr double kPad = 1e-3;
    std::vector<RiverReach> out;
    for (std::size_t from = 0; from + 1 < sheet.size(); from += kReachBands) {
        RiverReach r{double(sheet[from].left.x), double(sheet[from].left.z), double(sheet[from].left.x), double(sheet[from].left.z)};
        for (std::size_t i = from; i <= std::min(from + kReachBands, sheet.size() - 1); ++i) {
            for (const Vec3 p : {sheet[i].left, sheet[i].right}) {
                r.min_x = std::min(r.min_x, double(p.x));
                r.min_z = std::min(r.min_z, double(p.z));
                r.max_x = std::max(r.max_x, double(p.x));
                r.max_z = std::max(r.max_z, double(p.z));
            }
        }
        out.push_back({r.min_x - kPad, r.min_z - kPad, r.max_x + kPad, r.max_z + kPad});
    }
    return out;
}

void set_texture_builder(MakeTexture make) { g_texels = make; }

void register_flows() {
    scene::add_scene_file({kFolder, kExtension, &bake_scene, &prepare});
    streaming::set_flow_section({&bake_chunk, &decode});
}

}  // namespace jage::water::detail


namespace jage::water {

bool encode_flow_field(const FlowField& field, std::vector<std::uint8_t>& bytes, std::string& error) {
    FlowField f = field;
    if (!detail::validate_flow(f, error)) return false;
    bytes = {'J', 'A', 'G', 'E', 'F', 'L', 'O', 'W'};
    detail::put(bytes, std::uint32_t{3});
    detail::put(bytes, f.width);
    detail::put(bytes, f.height);
    detail::put(bytes, f.min);
    detail::put(bytes, f.max);
    detail::put(bytes, f.source);
    detail::put(bytes, static_cast<std::uint32_t>(!f.white_water.empty()));
    detail::put(bytes, static_cast<std::uint32_t>(f.paint.size()));
    detail::put(bytes, static_cast<std::uint32_t>(f.drops.size()));
    detail::put(bytes, static_cast<std::uint32_t>(f.sheet.size()));
    detail::put(bytes, f.outlet);
    detail::append(bytes, f.cells);
    detail::append(bytes, f.white_water);
    detail::append(bytes, f.paint);
    detail::append(bytes, f.drops);
    detail::append(bytes, f.sheet);
    return true;
}

bool write_flow_file(std::string_view path, const FlowField& field, std::string& error) {
    JAGE_PROFILE_ZONE("water.flow-write", "water");
    if (path.empty() || path.find('\0') != std::string_view::npos) {
        error = "JAGEFLOW path is empty or contains a zero byte, expected a file name";
        return false;
    }
    std::vector<std::uint8_t> bytes;
    if (!encode_flow_field(field, bytes, error)) return false;
    std::string reason;
    if (platform::write_file(path, bytes, reason)) return true;
    error = "cannot write JAGEFLOW file " + std::string(path) + reason;
    return false;
}

bool decode_flow_field(std::span<const std::uint8_t> bytes, FlowField& field, std::string& error) {
    FlowField f;
    if (!detail::parse(bytes, f, error)) return false;
    field = std::move(f);
    return true;
}

}  // namespace jage::water
