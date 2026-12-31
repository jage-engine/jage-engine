// The meshes and masks of dry volumes from a project's assets (manual 37, "Dry volumes"), in every profile.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/water/dry.hpp"
#include "dry_project.hpp"

namespace jage::water {
namespace {
bool refuse(const assets::Database& db, std::uint64_t asset, const std::string& why) {
    const auto record = db.find(db.resolve_id(assets::AssetId{asset}));
    core::emit(core::Severity::Error, "water", "a WaterExcluder names " + (record != nullptr ? record->path + " (" + assets::AssetId{asset}.str() + ")" : assets::AssetId{asset}.str()) + ": " + why + "; that volume keeps no water out (manual 37, \"Dry volumes\")");
    return false;
}

}  // namespace

bool read_hull(assets::Database& db, std::uint64_t asset, HullMesh& source, std::string& error) {
    std::vector<assets::MeshPrimitive> parts;
    core::Sha256 hash;
    if (!assets::load_model_primitives(db, assets::AssetId{asset}, parts, hash, error, assets::AssetRequester::component_field({}, {}, "WaterExcluder", "mesh"))) return false;
    source = {};
    auto& [positions, indices] = source;
    for (const assets::MeshPrimitive& p : parts) {
        const auto base = static_cast<std::uint32_t>(positions.size());
        for (const auto& v : p.positions) positions.push_back({v.x, v.y, v.z});
        for (const std::uint32_t i : p.indices) indices.push_back(base + i);
    }
    return true;
}

namespace {
bool read_mesh(assets::Database& db, DryAsset a, DryField& field) {
    const auto asset = a.asset;
    HullMesh source, mesh;
    std::string error;
    if (!read_hull(db, asset, source, error)) return refuse(db, asset, error);
    if (a.outline) {
        if (!hull_outline(source, mesh, error)) return refuse(db, asset, error);
    } else if (!close_hull(source, mesh, error, true)) {
        return refuse(db, asset, error);
    }
    if (!make_mesh_field(mesh.positions, mesh.indices, field, error)) return refuse(db, asset, error);
    return true;
}

bool read_mask(assets::Database& db, DryAsset a, DryField& field) {
    const auto asset = a.asset;
    assets::AssetRecord record;
    const assets::AssetId id = db.resolve_id(assets::AssetId{asset});
    if (!db.ensure_imported(id, record, nullptr, assets::AssetRequester::component_field({}, {}, "WaterExcluder", "mask"))) {
        const auto found = db.find(id);
        if (found == nullptr) return refuse(db, asset, "no texture of this project has that id");
        record = *found;
    }
    assets::Image image;
    assets::TextureRole role = assets::TextureRole::Mask;
    std::string error;
    // a build ships the texture's file, a project its import
    if (!assets::read_texture_image(db, record.id, image, role)) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(db.checked_file(record.path), bytes) || !assets::decode_image(bytes, image, error)) return refuse(db, asset, error.empty() ? "the texture does not read" : error);
    }
    if (!make_mask_field(image.width, image.height, detail::red_channel(image), field, error)) return refuse(db, asset, error);
    return true;
}
}  // namespace

std::size_t bind_dry_assets(assets::Database& db, std::span<const DryAsset> wanted) {
    db.ensure_indexed();
    std::size_t bound = 0;
    const assets::KeepModels keep;
    for (const DryAsset& a : wanted) {
        const auto read = a.shape == ExcluderShape::Mesh ? read_mesh : read_mask;
        if (core::on_frame_thread() && !db.derivations().read_only()) {
            assets::detail::ImportWait wait;
            wait.resume = [&db, read, a, finish = detail::expect_field(a)](bool ok) {
                auto field = std::make_shared<DryField>();
                if (!ok || !read(db, a, *field)) field.reset();
                finish(std::move(field));
            };
            const assets::detail::ImportWait::Watch watch(wait);
            assets::AssetRecord record;
            std::string part;
            if (!db.ensure_imported(db.resolve_id(assets::AssetId{a.asset}), record, &part,
                                    assets::AssetRequester::component_field({}, {}, "WaterExcluder", a.shape == ExcluderShape::Mesh ? "mesh" : "mask"))) {
                if (!record.in_flight && record.error.empty()) (void)refuse(db, a.asset, "no asset of this project has that id");
                continue;
            }
        }
        DryField field;
        if (read(db, a, field) && bind_dry_field(a.asset, std::move(field), a.shape == ExcluderShape::Mesh && a.outline)) ++bound;
    }
    return bound;
}

std::size_t bind_dry_assets(const scene::Project& project, std::span<const DryAsset> wanted) {
    if (wanted.empty()) return 0;
    if (core::on_frame_thread() && platform::read_only_root(project.folder()).empty()) {
        using Finish = std::function<void(std::shared_ptr<const DryField>)>;
        std::vector<std::pair<DryAsset, Finish>> reads;
        for (const auto& a : wanted) reads.emplace_back(a, detail::expect_field(a));
        core::emit(core::Severity::Info, "water", "reading dry fields of the project");
        if (!assets::Database::read_in_background(nullptr, [root = project.resolved_root(), reads] {
                assets::Database reader(root);
                const bool open = reader.open();
                if (open) reader.ensure_indexed();
                else core::emit(core::Severity::Error, "water", "cannot open dry field assets");
                for (const auto& [asset, finish] : reads) {
                    const auto read = asset.shape == ExcluderShape::Mesh ? read_mesh : read_mask;
                    auto field = std::make_shared<DryField>();
                    if (!open || !read(reader, asset, *field)) field.reset();
                    finish(std::move(field));
                }
            })) {
            for (const auto& item : reads) item.second(nullptr);
            core::emit(core::Severity::Error, "water", "cannot start the dry field reader");
        }
        return 0;
    }
    assets::Database db(project.resolved_root());
    if (!db.open()) { core::emit(core::Severity::Error, "water", "the project's asset database does not open: its WaterExcluder volumes with a mesh or a mask keep no water out"); return 0; }
    return bind_dry_assets(db, wanted);
}

std::vector<std::uint8_t> detail::red_channel(const assets::Image& image) {
    const std::size_t texels = std::size_t{image.width} * image.height, stride = image.bytes_per_pixel();
    std::vector<std::uint8_t> red(texels);
    for (std::size_t i = 0; i < texels; ++i) {
        const std::uint8_t* at = &image.pixels[i * stride];
        if (image.format == assets::PixelFormat::RGBA8) { red[i] = at[0]; continue; }
        if (image.format == assets::PixelFormat::RGBA16) {
            std::uint16_t v = 0;
            std::memcpy(&v, at, sizeof v);
            red[i] = static_cast<std::uint8_t>((std::uint32_t{v} * 255u + 32767u) / 65535u);
            continue;
        }
        float v = 0;
        std::memcpy(&v, at, sizeof v);
        red[i] = static_cast<std::uint8_t>(v > 0 ? std::floor(std::min(v, 1.0f) * 255.0f + 0.5f) : 0.0f);
    }
    return red;
}

// The worlds of one project share its open database: zones and interiors of a server read the same masks.
void detail::bind_dry_from(const std::shared_ptr<const platform::ResolvedRoot>& root, std::span<const DryAsset> wanted, std::shared_ptr<void>& database) {
    struct Open { std::mutex mutex; std::unordered_map<std::string, std::weak_ptr<assets::Database>> of; };
    static Open& open = *new Open;
    const std::lock_guard<std::mutex> lock(open.mutex);
    std::weak_ptr<assets::Database>& kept = open.of[root->as_given()];
    std::shared_ptr<assets::Database> db = kept.lock();
    const auto lacks = [&](const DryAsset& a) { return db->find(db->resolve_id(assets::AssetId{a.asset})) == nullptr && db->find_subasset_owner(assets::AssetId{a.asset}) == nullptr; };
    if (db == nullptr || std::any_of(wanted.begin(), wanted.end(), lacks)) {
        db = std::make_shared<assets::Database>(root);
        if (!db->open()) {
            core::emit(core::Severity::Error, "water", "the asset database of " + root->as_given() + " does not open: its WaterExcluder volumes with a mesh or a mask keep no water out");
            return;
        }
        db->ensure_indexed();
        kept = db;
    }
    database = db;
    (void)bind_dry_assets(*db, wanted);
}

}  // namespace jage::water
