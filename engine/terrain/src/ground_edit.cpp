#include <algorithm>
#include <cmath>
#include <set>

#include "edit_detail.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/transform.hpp"

namespace jage::terrain {
namespace {
bool check_world(const scene::Document& world, std::string& error) {
    if (world.kind() != scene::DocumentKind::World || !world.terrain().set) { error = "ground editing needs a world with terrain"; return false; }
    return world.terrain().valid(error) && world.grid().valid(error);
}
GroundWorld ground_world(const scene::Document& world) { return {std::string(world.directory()), world.terrain(), world.grid(), world.layers()}; }
bool chunk_directory(const GroundWorld& world, std::string_view key, const platform::ResolvedRoot* root, std::string& out, std::string& error) {
    std::string chunks;
    return platform::checked_child(root, world.directory, "chunks", chunks, error) && platform::checked_child(root, chunks, key, out, error);
}
bool read_ground(const GroundWorld& world, std::uint32_t x, std::uint32_t z, GroundTile& out, std::string& error, const platform::ResolvedRoot* root) {
    std::string directory;
    if (!chunk_directory(world, world.grid.key_of(x, z), root, directory, error)) return false;
    EditTile tile;
    if (!read_edit_tile(directory, world.terrain, world.grid, x, z, tile, error, root)) return false;
    out.x = x; out.z = z; out.heights = std::move(tile.heights); out.paint = std::move(tile.paint); out.holes = std::move(tile.holes); out.blend = std::move(tile.blend);
    return true;
}
// a field no loaded code declares is data the chunk keeps
void warn_unknown(std::vector<scene::Issue>& issues) {
    for (const scene::Issue& i : scene::take_unknown_fields(issues)) core::emit(core::Severity::Warning, "terrain", i.text());
}
// `unknown`: gathers the fields no loaded code declares for one warning over many chunks; without it the chunk warns itself.
bool load_chunk(const std::string& path, scene::Document& doc, std::string& error, const std::shared_ptr<const platform::ResolvedRoot>& root,
                std::vector<scene::Issue>* unknown = nullptr) {
    std::vector<scene::Issue> issues;
    std::string relative;
    if (root != nullptr && !root->relative_of(path, relative, error)) return false;
    const bool loaded = root != nullptr ? doc.load(root, relative, issues) : doc.load(path, issues);
    if (unknown != nullptr) {
        for (scene::Issue& i : issues) if (i.unknown_field) unknown->push_back(std::move(i));
        std::erase_if(issues, [](const scene::Issue& i) { return i.unknown_field; });
    } else {
        warn_unknown(issues);
    }
    if (!loaded || !issues.empty()) { error = issues.empty() ? "cannot read " + path : issues.front().text(); return false; }
    if (doc.kind() != scene::DocumentKind::Chunk) { error = path + ": expected a chunk document"; return false; }
    return true;
}
bool chunk_key(const GroundWorld& world, std::string_view name, std::uint32_t& x, std::uint32_t& z) {
    const std::size_t at = name.find('@');
    if (!world.grid.parse_key(name.substr(0, at), x, z)) return false;
    if (at == std::string_view::npos) return true;
    const auto& layers = world.layers;
    return std::find(layers.begin(), layers.end(), name.substr(at + 1)) != layers.end();
}
struct Surface {
    const GroundWorld& world;
    const GroundBaseline& baseline;
    const platform::ResolvedRoot* root = nullptr;
    std::map<std::string, GroundTile> current{};
    bool sample(const schema::Vec3& position, bool old, bool& present, float& height, std::string& error) {
        present = false; height = 0;
        const auto& grid = world.grid;
        const std::uint32_t q = world.terrain.samples - 1;
        const double gx = (static_cast<double>(position.x) - grid.origin_x) / grid.cell;
        const double gz = (static_cast<double>(position.z) - grid.origin_z) / grid.cell;
        if (!std::isfinite(gx) || !std::isfinite(gz) || gx < 0 || gz < 0 || gx > grid.count_x || gz > grid.count_z) return true;
        const auto cx = std::min(static_cast<std::uint32_t>(gx), grid.count_x - 1);
        const auto cz = std::min(static_cast<std::uint32_t>(gz), grid.count_z - 1);
        std::string directory;
        if (!chunk_directory(world, grid.key_of(cx, cz), root, directory, error)) return false;
        const GroundTile* tile = nullptr;
        if (old) if (const auto it = baseline.find(directory); it != baseline.end() && !it->second->heights.empty()) tile = it->second.get();
        if (tile == nullptr) {
            auto it = current.find(directory);
            if (it == current.end()) {
                if (!platform::exists(platform::join(directory, scene::kTerrainFile))) return true;
                GroundTile loaded;
                if (!read_ground(world, cx, cz, loaded, error, root)) return false;
                it = current.emplace(directory, std::move(loaded)).first;
            }
            tile = &it->second;
        }
        const double spacing = static_cast<double>(static_cast<float>(grid.cell) / static_cast<float>(q));
        const double x = std::clamp((static_cast<double>(position.x) - (grid.origin_x + static_cast<double>(cx) * grid.cell)) / spacing, 0.0, static_cast<double>(q));
        const double z = std::clamp((static_cast<double>(position.z) - (grid.origin_z + static_cast<double>(cz) * grid.cell)) / spacing, 0.0, static_cast<double>(q));
        const auto ix = std::min(static_cast<std::uint32_t>(x), q - 1), iz = std::min(static_cast<std::uint32_t>(z), q - 1);
        if (!tile->holes.empty() && tile->holes[static_cast<std::size_t>(iz) * q + ix] != 0) return true;
        const std::size_t i = static_cast<std::size_t>(iz) * (q + 1) + ix;
        const double fx = x - ix, fz = z - iz;
        const double h00 = static_cast<double>(tile->heights[i]), h10 = static_cast<double>(tile->heights[i + 1]);
        const double h01 = static_cast<double>(tile->heights[i + q + 1]), h11 = static_cast<double>(tile->heights[i + q + 2]);
        const double value = fx >= fz ? h00 + (h10 - h00) * fx + (h11 - h10) * fz : h00 + (h11 - h01) * fx + (h01 - h00) * fz;
        height = static_cast<float>(value); present = true;
        return true;
    }
};
schema::Vec3 position_of(const scene::Document& doc, scene::LocalId id) {
    const auto m = scene::document_world_matrix(doc, id);
    return {m.m[12], m.m[13], m.m[14]};
}
bool inverse_parent(const scene::Document& doc, const scene::Entity& entity, scene::Mat4& inverse, std::string& error) {
    const scene::Mat4 parent = scene::document_world_matrix(doc, entity.parent);
    const double a = static_cast<double>(parent.m[0]), b = static_cast<double>(parent.m[4]), c = static_cast<double>(parent.m[8]);
    const double d = static_cast<double>(parent.m[1]), e = static_cast<double>(parent.m[5]), f = static_cast<double>(parent.m[9]);
    const double g = static_cast<double>(parent.m[2]), h = static_cast<double>(parent.m[6]), i = static_cast<double>(parent.m[10]);
    const double determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (!std::isfinite(determinant) || determinant == 0) { error = "cannot drop " + entity.name + ": parent transform is singular"; return false; }
    inverse = parent.inverse();
    return true;
}
}

bool capture_ground(const scene::Document& world, const StrokeEdit& edit, GroundBaseline& baseline, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.capture_ground", "terrain");
    if (!check_world(world, error)) return false;
    const GroundWorld at = ground_world(world);
    GroundBaseline added;
    for (const auto& tile : edit.tiles) {
        if (baseline.contains(tile.directory) || added.contains(tile.directory)) continue;
        GroundTile ground;
        if (!world.grid().parse_key(platform::file_name(tile.directory), ground.x, ground.z)) { error = tile.directory + ": not a terrain chunk"; return false; }
        if (!read_ground(at, ground.x, ground.z, ground, error, root)) return false;
        added.emplace(tile.directory, std::make_shared<const GroundTile>(std::move(ground)));
    }
    baseline.merge(added);
    return true;
}

bool changed_tiles(const scene::Document& world, const GroundBaseline& baseline, std::vector<std::string>& out, std::string& error, const platform::ResolvedRoot* root) {
    out.clear();
    if (!check_world(world, error)) return false;
    // an absent quad file is layer 0, or no hole, everywhere
    const auto same = []<typename T>(const std::vector<T>& a, const std::vector<T>& b) {
        if (!a.empty() && !b.empty()) return a == b;
        const auto& held = a.empty() ? b : a;
        return std::all_of(held.begin(), held.end(), [](T v) { return v == 0; });
    };
    const GroundWorld at = ground_world(world);
    for (const auto& [directory, before] : baseline) {
        GroundTile now;
        if (!read_ground(at, before->x, before->z, now, error, root)) return false;
        if (now.heights != before->heights || !same(now.paint, before->paint) || !same(now.holes, before->holes) || !same(now.blend, before->blend)) out.push_back(directory);
    }
    return true;
}

void GroundCheck::place(const scene::Document& doc, std::string_view directory, std::vector<Placed>& out) {
    for (const auto id : doc.all()) {
        const auto* entity = doc.find(id);
        if (entity == nullptr || !entity->components.contains("Transform")) continue;
        Placed placed;
        placed.object.chunk = platform::file_name(directory); placed.object.id = id; placed.object.stable = entity->stable; placed.object.name = entity->name;
        const schema::Vec3 at = position_of(doc, id);
        placed.x = at.x; placed.y = at.y; placed.z = at.z;
        placed.object.y = at.y;
        out.push_back(std::move(placed));
    }
}

bool GroundCheck::prepare(const scene::Document& world, const GroundBaseline& baseline, float threshold, std::string& error,
                          const std::shared_ptr<const platform::ResolvedRoot>& root, const OpenChunk& open) {
    *this = GroundCheck{};
    error.clear();
    if (!check_world(world, error)) return false;
    if (!std::isfinite(threshold) || threshold < 0) { error = "threshold must be nonnegative finite metres"; return false; }
    world_ = ground_world(world);
    baseline_ = baseline;
    threshold_ = threshold;
    root_ = root;
    if (baseline.empty()) return true;
    std::string chunks;
    if (!platform::checked_child(root.get(), world.directory(), "chunks", chunks, error)) return false;
    std::vector<platform::FileInfo> listing;
    if (!platform::list_directory(chunks, listing)) { error = "cannot list " + chunks; return false; }
    std::set<std::string> documents;
    for (const auto& [directory, tile] : baseline) {
        const std::string prefix = std::string(platform::file_name(directory)) + "@";
        documents.insert(directory);
        for (const auto& entry : listing) {
            std::uint32_t x = 0, z = 0;
            if (entry.directory && entry.name.starts_with(prefix) && chunk_key(world_, entry.name, x, z)) documents.insert(platform::join(chunks, entry.name));
        }
    }
    for (const auto& directory : documents) {
        if (const scene::Document* held = open ? open(directory) : nullptr; held != nullptr) place(*held, directory, open_);
        else files_.push_back(directory);
    }
    return true;
}

bool GroundCheck::run(std::vector<GroundObject>& out, std::string& error, const std::function<bool(std::uint64_t, std::uint64_t)>& progress) const {
    JAGE_PROFILE_ZONE("terrain.moved_objects", "terrain");
    out.clear(); error.clear();
    std::vector<std::uint64_t> sizes;
    std::uint64_t total = open_.size(), done = 0;
    for (const auto& directory : files_) {
        std::vector<platform::FileInfo> objects;
        (void)platform::list_directory(platform::join(directory, "objects"), objects);
        sizes.push_back(objects.size());
        total += objects.size();
    }
    Surface surface{world_, baseline_, root_.get()};
    std::vector<GroundObject> result;
    std::vector<scene::Issue> unknown;
    const auto look = [&](const std::vector<Placed>& placed) {
        for (const Placed& p : placed) {
            GroundObject object = p.object;
            const schema::Vec3 at{p.x, p.y, p.z};
            if (!surface.sample(at, true, object.had_ground, object.before, error) || !surface.sample(at, false, object.has_ground, object.after, error)) return false;
            if (object.had_ground != object.has_ground || (object.has_ground && std::abs(static_cast<double>(object.after) - static_cast<double>(object.before)) > static_cast<double>(threshold_)))
                result.push_back(std::move(object));
        }
        return true;
    };
    const auto go_on = [&] {
        if (!progress || progress(done, total)) return true;
        error = "cancelled";
        return false;
    };
    if (!go_on() || !look(open_)) return false;
    done += open_.size();
    for (std::size_t i = 0; i < files_.size(); ++i) {
        if (!go_on()) return false;
        scene::Document doc;
        std::vector<Placed> placed;
        if (!load_chunk(files_[i], doc, error, root_, &unknown)) return false;
        place(doc, files_[i], placed);
        if (!look(placed)) return false;
        done += sizes[i];
    }
    if (!go_on()) return false;
    warn_unknown(unknown);
    std::stable_sort(result.begin(), result.end(), [](const GroundObject& a, const GroundObject& b) { return a.chunk < b.chunk; });
    out = std::move(result);
    return true;
}

bool moved_objects(const scene::Document& world, const GroundBaseline& baseline, float threshold, std::vector<GroundObject>& out, std::string& error,
                   const std::shared_ptr<const platform::ResolvedRoot>& root, const OpenChunk& open) {
    out.clear();
    GroundCheck check;
    return check.prepare(world, baseline, threshold, error, root, open) && check.run(out, error);
}

bool drop_commands(const scene::Document& world, std::string_view chunk, scene::Document& doc, std::span<const scene::LocalId> ids, std::vector<scene::Command>& out, std::string& error,
                   const platform::ResolvedRoot* root) {
    out.clear(); error.clear();
    if (!check_world(world, error)) return false;
    const GroundBaseline empty;
    const GroundWorld ground = ground_world(world);
    Surface surface{ground, empty, root};
    const std::string name(chunk);
    std::map<scene::LocalId, schema::Vec3> targets;
    for (const auto id : ids) {
        const auto* entity = doc.find(id);
        if (entity == nullptr || !entity->components.contains("Transform")) { error = name + "/" + id.str() + ": no authored Transform"; return false; }
        auto position = position_of(doc, id);
        bool present = false;
        float height = 0;
        if (!surface.sample(position, false, present, height, error)) return false;
        if (!present) { error = name + "/" + id.str() + ": no terrain surface under the entity"; return false; }
        position.y = height;
        targets.emplace(id, position);
    }
    // each is applied, so a child reads its moved parent, and all are taken back at the end
    std::vector<scene::Command> back;
    const auto restore = [&](bool ok) {
        for (auto it = back.rbegin(); it != back.rend(); ++it) if (const auto r = scene::apply(doc, *it); !r.ok && ok) { error = r.reason; ok = false; }
        if (!ok) out.clear();
        return ok;
    };
    for (const auto id : doc.all()) {
        const auto it = targets.find(id);
        if (it == targets.end()) continue;
        const auto* entity = doc.find(id);
        scene::Mat4 inverse;
        if (!inverse_parent(doc, *entity, inverse, error)) return restore(false);
        const auto local = inverse.transform_point(it->second);
        if (!std::isfinite(local.x) || !std::isfinite(local.y) || !std::isfinite(local.z)) { error = name + "/" + id.str() + ": drop position is not finite"; return restore(false); }
        const auto position = position_of(doc, id);
        if (position.x == it->second.x && position.y == it->second.y && position.z == it->second.z) continue;
        const core::json::Value value(core::json::Array{core::json::Value(static_cast<double>(local.x)), core::json::Value(static_cast<double>(local.y)), core::json::Value(static_cast<double>(local.z))});
        scene::Command command = scene::cmd_set_property(id, "Transform", "position", value);
        const auto applied = scene::apply(doc, command);
        if (!applied.ok) { error = applied.reason; return restore(false); }
        back.push_back(applied.inverse);
        out.push_back(std::move(command));
    }
    return restore(true);
}

bool prepare_drop(const scene::Document& world, std::span<const ObjectSelection> selection, StrokeEdit& out, std::string& error, const std::shared_ptr<const platform::ResolvedRoot>& root) {
    JAGE_PROFILE_ZONE("terrain.drop", "terrain");
    out = {}; error.clear();
    if (!check_world(world, error)) return false;
    const GroundWorld ground = ground_world(world);
    if (selection.empty()) { error = "drop needs selected chunk entities"; return false; }
    std::map<std::string, std::set<scene::LocalId>> selected;
    for (const auto& object : selection) {
        std::uint32_t x = 0, z = 0;
        if (!object.id.valid() || !chunk_key(ground, object.chunk, x, z)) { error = "selection needs a grid chunk key and a local entity id"; return false; }
        selected[object.chunk].insert(object.id);
    }
    StrokeEdit edit;
    for (const auto& [chunk, ids] : selected) {
        std::string directory;
        scene::Document doc;
        if (!chunk_directory(ground, chunk, root.get(), directory, error) || !load_chunk(directory, doc, error, root)) return false;
        const std::vector<scene::LocalId> list(ids.begin(), ids.end());
        std::vector<scene::Command> commands;
        if (!drop_commands(world, chunk, doc, list, commands, error, root.get())) return false;
        edit.changed += commands.size();
        std::set<scene::LocalId> roots;
        for (const scene::Command& command : commands) {
            if (const auto applied = scene::apply(doc, command); !applied.ok) { error = applied.reason; return false; }
            auto top = command.target;
            while (const auto* entity = doc.find(top)) {
                if (!entity->parent.valid()) break;
                top = entity->parent;
            }
            roots.insert(top);
        }
        std::string scene_file, scene_text;
        if (!roots.empty() && (!platform::checked_child(root.get(), directory, doc.file_name(), scene_file, error) || !platform::read_text(scene_file, scene_text))) {
            if (error.empty()) error = "cannot read " + scene_file;
            return false;
        }
        for (const auto top : roots) {
            std::string file, there;
            if (!platform::checked_child(root.get(), directory, "objects/" + top.str() + ".json", file, error)) return false;
            (void)platform::read_text(file, there);
            const std::string text = doc.object_text(top, scene_text, there);
            if (!detail::file_diff(file, {text.begin(), text.end()}, edit, error)) return false;
        }
    }
    out = std::move(edit);
    return true;
}
}  // namespace jage::terrain
