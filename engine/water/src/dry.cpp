// Dry volumes (manual 37, "Dry volumes"): the component WaterExcluder, the fields of its assets and the index of a world's volumes
// that the CPU sampler and the renderer's shaders read alike.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/transform.hpp"
#include "jage/water/dry.hpp"
#include "phase.hpp"
#include "dry_project.hpp"
#include "flow_asset.hpp"

using ExcluderShape = jage::water::ExcluderShape;
using ExcluderWaters = jage::water::ExcluderWaters;
JAGE_ENUM(ExcluderWaters, {"Sea", 0}, {"All", 1}, {"Off", 2});
using WaterExcluder = jage::water::WaterExcluder;
JAGE_ENUM(ExcluderShape, {"Box", 0}, {"Mesh", 1}, {"Mask", 2});
JAGE_COMPONENT_IMPL(WaterExcluder, 2) {
    b.doc("a dry volume for the sea or every water (manual 37, \"Dry volumes\")");
    JAGE_FIELD(shape).doc("Box; Mesh: a closed mesh or an open hull; Mask: a texture seen from above over a rectangle with a height range");
    JAGE_FIELD(waters).doc("Sea leaves lakes and rivers wet, All keeps every water out, Off floods the volume");
    JAGE_FIELD(outline).shown_when("shape=Mesh").read_only().doc("use the eight sections accepted in Add Water Excluder");
    JAGE_FIELD(center).doc("m in the entity's space: the middle of the box or the mask, a mesh's own origin");
    JAGE_FIELD(size).shown_when("shape=Box|Mask").doc("m a side; a mask's x and z are its rectangle, y its height range");
    JAGE_FIELD(mesh).shown_when("shape=Mesh").doc("a closed mesh or a hull with a single top rim");
    JAGE_FIELD(mask).shown_when("shape=Mask").doc("dry where its red is 0.5 or more, smooth between texels; its first row lies at the least z");
}
JAGE_MIGRATION(WaterExcluder, 1)(jage::core::json::Value&) {}

namespace jage::water {
namespace {
using schema::Vec3;

// one asset's field: `bound` while code holds it, `held` while an index does; `unread`: nothing was there to read it with
struct Entry { std::shared_ptr<const DryField> bound; std::weak_ptr<const DryField> held; bool failed = false, unread = false;
    std::weak_ptr<void> loading;
    std::shared_ptr<const DryField> arrived;
};
using AssetKey = std::pair<std::uint64_t, bool>;
AssetKey key_of(DryAsset a) { return {a.asset, a.shape == ExcluderShape::Mesh && a.outline}; }
using FieldMap = std::map<AssetKey, std::shared_ptr<const DryField>>;
struct Fields {
    std::mutex mutex;
    std::map<AssetKey, Entry> entries;
    DryBinder binder, services;
};
Fields& fields() {
    static Fields* f = new Fields;
    return *f;
}
std::atomic<std::uint64_t> g_field_version{1}, g_generation{0}, g_builds{0};
// what the binder brings while an index asks it
constinit thread_local FieldMap* t_brought = nullptr;

bool refuse(const char* call, std::uint64_t asset, const std::string& why) {
    char id[24];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(asset));
    core::emit(core::Severity::Error, "water", std::string(call) + " " + id + ": " + why);
    return false;
}

// a world's own project, for a world no binder reads for
struct WorldProject {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<void> database;
};

// The fields of `wanted`, asking the binder, or without one the world's project, once for all that are not there; null for one that
// is not to be had.
FieldMap resolve(const std::vector<DryAsset>& wanted, WorldProject* project) {
    FieldMap out;
    if (wanted.empty()) return out;
    Fields& f = fields();
    std::vector<DryAsset> missing;
    DryBinder binder;
    bool reads = false;
    {
        const std::lock_guard<std::mutex> lock(f.mutex);
        binder = f.binder ? f.binder : f.services;
        reads = binder || (project != nullptr && project->root != nullptr);
        for (const DryAsset& a : wanted) {
            const auto it = f.entries.find(key_of(a));
            std::shared_ptr<const DryField> have = it == f.entries.end() ? nullptr : it->second.bound ? it->second.bound : it->second.held.lock();
            if (it != f.entries.end()) it->second.arrived.reset();
            if (!have && !(it != f.entries.end() && (!it->second.loading.expired() || it->second.failed || (it->second.unread && !reads)))) missing.push_back(a);
            out[key_of(a)] = std::move(have);
        }
    }
    if (missing.empty()) return out;
    FieldMap brought;
    if (reads) {
        t_brought = &brought;
        if (binder) binder(missing);
        else detail::bind_dry_from(project->root, missing, project->database);
        t_brought = nullptr;
    } else {
        core::emit(core::Severity::Warning, "water", std::to_string(missing.size()) + " mesh or mask asset(s) of WaterExcluder volumes are not bound and no project is open to read them: those volumes keep no water out (manual 37, \"Dry volumes\")");
    }
    const std::lock_guard<std::mutex> lock(f.mutex);
    for (const DryAsset& a : missing) {
        const auto it = brought.find(key_of(a));
        if (it != brought.end()) { out[key_of(a)] = it->second; continue; }
        Entry& e = f.entries[key_of(a)];
        if (e.loading.expired() && !e.bound && !e.arrived) (reads ? e.failed : e.unread) = true;
    }
    return out;
}

// a world has another project: what the former one lacked is asked again
void forget_failed() {
    Fields& f = fields();
    const std::lock_guard<std::mutex> lock(f.mutex);
    for (auto& [asset, entry] : f.entries) entry.failed = false;
}

// What an index was made from: a chunk's stamps, and the poses of volumes that hang under others.
struct Stamp {
    std::uint64_t serial = 0, excluder = 0, transform = 0, affine = 0, parent = 0, enabled = 0;
    std::uint32_t count = 0;
    friend bool operator==(const Stamp&, const Stamp&) = default;
};
struct ChannelStamp {
    std::uint64_t entity = 0, generation = 0;
    double placement[12]{};
    friend bool operator==(const ChannelStamp&, const ChannelStamp&) = default;
};
struct Table {
    std::mutex mutex;
    std::vector<ChannelStamp> channels;
    std::vector<Stamp> stamps;
    std::vector<scene::Mat4> hanging;
    std::vector<std::uint64_t> above;        // their parents, up to each root
    std::uint64_t version = 0;               // g_field_version it was made with
    bool made = false;
    WorldProject project;
    std::shared_ptr<const DryVolumes> index;
};
// never destroyed: a World that outlives the statics of this file still calls release from its destructor
struct Tables {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::shared_ptr<Table>> map;
};
Tables& tables() {
    static Tables* t = new Tables;
    return *t;
}
std::shared_ptr<Table> table_of(const ecs::World& world, bool make) {
    Tables& all = tables();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.map.find(&world);
    if (it != all.map.end()) return it->second;
    if (!make) return nullptr;
    return all.map[&world] = std::make_shared<Table>();
}
struct Row { ecs::Entity entity; WaterExcluder volume; scene::Mat4 pose; std::vector<std::uint64_t> above; std::shared_ptr<const DryField> field; };

// seam: the row whose zero line is a sea's seam, cut back when the index is made, and only by a cut of at least `thin` metres
struct Placed { double m[3][4]; double lo[3], hi[3]; int seam = -1; double thin = 0; };
// the rows of the matrix from the world (less the index's origin) to 0 to 1 over the box `lo` to `hi` of the volume's space, and its
// box in the world; false for a pose or a box without a volume
bool place(const scene::Mat4& pose, const double lo[3], const double hi[3], double join, Placed& out) {
    double axis[3][3], at[3];
    for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 3; ++r) axis[c][r] = static_cast<double>(pose.at(r, c));
    for (int r = 0; r < 3; ++r) at[r] = static_cast<double>(pose.at(r, 3));
    double low[3], span[3];
    for (int k = 0; k < 3; ++k) {
        const double length = std::sqrt(axis[k][0] * axis[k][0] + axis[k][1] * axis[k][1] + axis[k][2] * axis[k][2]);
        const double wider = length > 0 ? join / length : 0;
        low[k] = lo[k] - wider;
        span[k] = hi[k] - lo[k] + 2 * wider;
    }
    // columns: one box side in the world each, and its corner
    double side[3][3], corner[3];
    for (int k = 0; k < 3; ++k)
        for (int r = 0; r < 3; ++r) side[k][r] = axis[k][r] * span[k];
    for (int r = 0; r < 3; ++r) corner[r] = at[r] + axis[0][r] * low[0] + axis[1][r] * low[1] + axis[2][r] * low[2];
    const auto cross = [](const double a[3], const double b[3], double o[3]) { o[0] = a[1] * b[2] - a[2] * b[1]; o[1] = a[2] * b[0] - a[0] * b[2]; o[2] = a[0] * b[1] - a[1] * b[0]; };
    double inv[3][3];
    cross(side[1], side[2], inv[0]);
    cross(side[2], side[0], inv[1]);
    cross(side[0], side[1], inv[2]);
    const double det = side[0][0] * inv[0][0] + side[0][1] * inv[0][1] + side[0][2] * inv[0][2];
    if (!std::isfinite(det) || det == 0) return false;
    for (int k = 0; k < 3; ++k) {
        for (int r = 0; r < 3; ++r) out.m[k][r] = inv[k][r] / det;
        out.m[k][3] = -(out.m[k][0] * corner[0] + out.m[k][1] * corner[1] + out.m[k][2] * corner[2]);
        if (!std::isfinite(out.m[k][3])) return false;
    }
    for (int r = 0; r < 3; ++r) {
        out.lo[r] = out.hi[r] = corner[r];
        for (int k = 0; k < 3; ++k) (side[k][r] < 0 ? out.lo[r] : out.hi[r]) += side[k][r];
    }
    return true;
}

// the tree over the volumes' boxes seen from above, a node's cells row by row along +z
class TreeBuilder {
public:
    TreeBuilder(DryVolumes& out, double side) : out_(out), side_(side) {}
    void run() {
        std::vector<std::uint32_t> all;
        for (std::uint32_t i = 0; i < out_.volumes.size(); ++i)
            if ((out_.records[i].shape & DryVolumes::kOff) == 0) all.push_back(i);
        node(all, 0, 0, side_, 1);
    }
private:
    static constexpr double kSmallest = 4;         // m: a cell this small is not divided
    static constexpr std::size_t kMostNodes = 4096;
    struct Reach { double x0, z0, x1, z1; };
    [[nodiscard]] Reach reach(std::uint32_t i) const {
        const DryVolumes::Volume& v = out_.volumes[i];
        // a float of a shader's position rounds by less than this
        const double kPad = out_.records[i].shape == (DryVolumes::kAll | static_cast<std::uint32_t>(ExcluderShape::Mesh)) ? 0.62 : 0.02;
        return {static_cast<double>(v.lo.x) - out_.origin_x - kPad, static_cast<double>(v.lo.z) - out_.origin_z - kPad, static_cast<double>(v.hi.x) - out_.origin_x + kPad, static_cast<double>(v.hi.z) - out_.origin_z + kPad};
    }
    std::uint32_t leaf(const std::vector<std::uint32_t>& in) {
        const auto it = lists_.find(in);
        if (it != lists_.end()) return it->second;
        const auto at = static_cast<std::uint32_t>(out_.list.size() + 1);
        for (const std::uint32_t i : in) out_.list.push_back(i);
        out_.list.back() |= DryVolumes::kLast;
        lists_.emplace(in, at);
        return at;
    }
    std::uint32_t node(const std::vector<std::uint32_t>& in, double x, double z, double side, std::uint32_t depth) {
        const std::size_t base = out_.tree.size();
        out_.tree.resize(base + DryVolumes::kNodeWords, 0);
        const double cell = side / DryVolumes::kNodeSide;
        std::vector<std::uint32_t> here;
        for (std::uint32_t c = 0; c < DryVolumes::kNodeWords; ++c) {
            const double x0 = x + cell * (c % DryVolumes::kNodeSide), z0 = z + cell * (c / DryVolumes::kNodeSide), x1 = x0 + cell, z1 = z0 + cell;
            here.clear();
            bool parts = false;                    // a volume covers only part of the cell
            for (const std::uint32_t i : in) {
                const Reach r = reach(i);
                if (r.x1 < x0 || r.x0 > x1 || r.z1 < z0 || r.z0 > z1) continue;
                here.push_back(i);
                parts = parts || r.x0 > x0 || r.x1 < x1 || r.z0 > z0 || r.z1 < z1;
            }
            if (here.empty()) continue;
            const bool divide = here.size() > DryVolumes::kLeafVolumes && parts && cell > kSmallest && depth < DryVolumes::kMaxDepth && out_.tree.size() / DryVolumes::kNodeWords < kMostNodes;
            const std::uint32_t word = divide ? DryVolumes::kChild | node(std::vector<std::uint32_t>(here), x0, z0, cell, depth + 1) : leaf(here);
            out_.tree[base + c] = word;
        }
        return static_cast<std::uint32_t>(base / DryVolumes::kNodeWords);
    }
    DryVolumes& out_;
    double side_;
    std::map<std::vector<std::uint32_t>, std::uint32_t> lists_;
};

// The box test on three barycentric coordinates keeps sea waves out of the channel.
void channel_prisms(const detail::WaterRow& row, DryVolumes& out, std::vector<Placed>& placed) {
    namespace g = core::geo;
    const auto back = g::transpose(row.sheet.to_field);
    const auto place_point = [&](Vec3 p) {
        return g::mul(back, g::sub(core::Vec3d{double(p.x), double(p.y), double(p.z)}, row.sheet.shift));
    };
    const auto area = [](core::Vec3d a, core::Vec3d b, core::Vec3d c) { return (b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x); };
    const auto prism = [&](core::Vec3d a, core::Vec3d b, core::Vec3d c, int seam, double thin) {
        const auto u = g::sub(b, a), v = g::sub(c, a);
        const double det = area(a, b, c);
        if (std::fabs(det) <= 1e-10) return;
        auto& p = placed.emplace_back();
        p.m[0][0] = v.z / det;
        p.m[0][2] = -v.x / det;
        p.m[1][0] = -u.z / det;
        p.m[1][2] = u.x / det;
        for (int k = 0; k < 2; ++k) p.m[k][3] = -p.m[k][0] * a.x - p.m[k][2] * a.z;
        for (int k = 0; k < 4; ++k) p.m[2][k] = (k == 3 ? 1.0 : 0.0) - p.m[0][k] - p.m[1][k];
        p.seam = seam;
        p.thin = thin;
        p.lo[0] = std::min({a.x, b.x, c.x});
        p.hi[0] = std::max({a.x, b.x, c.x});
        p.lo[2] = std::min({a.z, b.z, c.z});
        p.hi[2] = std::max({a.z, b.z, c.z});
        auto& volume = out.volumes.emplace_back();
        volume.entity = row.entity;
        volume.lo = {static_cast<float>(p.lo[0]), -1e7f, static_cast<float>(p.lo[2])};
        volume.hi = {static_cast<float>(p.hi[0]), 1e7f, static_cast<float>(p.hi[2])};
    };
    const auto& bands = row.sheet.data->field.sheet;
    // a sheet that falls upright ends in bands without ground area
    const auto lies = [](const auto& a, const auto& b) {
        const float lx = b.left.x - a.left.x, lz = b.left.z - a.left.z, rx = b.right.x - a.right.x, rz = b.right.z - a.right.z;
        return a.depth > 0 && b.depth > 0 && (lx * lx + lz * lz > 1e-8f || rx * rx + rz * rz > 1e-8f);
    };
    std::size_t last = bands.empty() ? 0 : bands.size() - 1;
    while (last > 0 && !lies(bands[last - 1], bands[last])) --last;
    for (std::size_t i = 1; i <= last; ++i) {
        const auto& a = bands[i - 1];
        const auto& b = bands[i];
        if (!lies(a, b)) continue;
        const auto l = place_point(a.left), r = place_point(a.right), left = place_point(b.left), right = place_point(b.right);
        // the seam is the second prism's edge from left to right; where the cut takes that prism whole, as on a band that turns on its
        // right bank, the first one's edge beside it is cut too
        const double across = std::sqrt((right.x - left.x) * (right.x - left.x) + (right.z - left.z) * (right.z - left.z));
        const double height = across > 0 ? std::fabs(area(right, left, r)) / across : 0.0;
        prism(l, r, left, i == last ? 2 : -1, height);
        prism(right, left, r, i == last ? 1 : -1, 0);
    }
}

std::shared_ptr<const DryVolumes> make_index(std::vector<Row> rows, std::span<const detail::WaterRow> channels,
                                             const std::shared_ptr<const DryVolumes>& before, WorldProject& project) {
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.entity.id() < b.entity.id(); });
    std::vector<DryAsset> wanted;
    for (const Row& r : rows) {
        const std::uint64_t asset = r.volume.shape == ExcluderShape::Mesh ? r.volume.mesh.id : r.volume.shape == ExcluderShape::Mask ? r.volume.mask.id : 0;
        if (asset != 0 && std::none_of(wanted.begin(), wanted.end(), [&](const DryAsset& a) { return key_of(a) == key_of({asset, r.volume.shape, r.volume.outline}); })) wanted.push_back({asset, r.volume.shape, r.volume.outline});
    }
    const auto have = resolve(wanted, &project);
    auto out = std::make_shared<DryVolumes>();
    std::vector<Placed> placed;
    std::vector<std::shared_ptr<const DryField>> field_of;
    std::vector<const WaterExcluder*> shape_of;
    std::vector<const DryField*> held;
    std::size_t field_bytes = 0;
    for (Row& r : rows) {
        const WaterExcluder& v = r.volume;
        const double center[3] = {static_cast<double>(v.center.x), static_cast<double>(v.center.y), static_cast<double>(v.center.z)};
        const double size[3] = {std::fabs(static_cast<double>(v.size.x)), std::fabs(static_cast<double>(v.size.y)), std::fabs(static_cast<double>(v.size.z))};
        double lo[3], hi[3];
        std::shared_ptr<const DryField> field;
        if (v.shape != ExcluderShape::Box) {
            const auto it = have.find(key_of({v.shape == ExcluderShape::Mesh ? v.mesh.id : v.mask.id, v.shape, v.outline}));
            if (it == have.end() || !it->second) continue;
            field = it->second;
            if (std::find(held.begin(), held.end(), field.get()) == held.end()) {
                if (field_bytes + field->cells.size() > kMaxFieldBytes) {
                    refuse("dry volume", it->first.first, "the meshes and masks of the world's volumes take more than " + std::to_string(kMaxFieldBytes >> 20) + " MB: the ocean stays in this one; a smaller mask does (manual 37, \"Dry volumes\")");
                    continue;
                }
                held.push_back(field.get());
                field_bytes += field->cells.size();
            }
        }
        for (int k = 0; k < 3; ++k) { lo[k] = center[k] - size[k] * 0.5; hi[k] = center[k] + size[k] * 0.5; }
        if (v.shape == ExcluderShape::Mesh) {
            const double l[3] = {static_cast<double>(field->lo.x), static_cast<double>(field->lo.y), static_cast<double>(field->lo.z)}, h[3] = {static_cast<double>(field->hi.x), static_cast<double>(field->hi.y), static_cast<double>(field->hi.z)};
            for (int k = 0; k < 3; ++k) { lo[k] = center[k] + l[k]; hi[k] = center[k] + h[k]; }
        }
        Placed p;
        if (!place(r.pose, lo, hi, v.shape == ExcluderShape::Mesh ? 0.0 : static_cast<double>(kDryJoin), p)) continue;
        if (out->volumes.size() == DryVolumes::kMaxVolumes) {
            core::emit(core::Severity::Warning, "water", std::to_string(rows.size()) + " WaterExcluder volumes at once: the first " + std::to_string(DryVolumes::kMaxVolumes) + " by entity id are kept dry (manual 37, \"Dry volumes\")");
            break;
        }
        DryVolumes::Volume made;
        made.entity = r.entity;
        made.above = std::move(r.above);
        made.lo = {static_cast<float>(p.lo[0]), static_cast<float>(p.lo[1]), static_cast<float>(p.lo[2])};
        made.hi = {static_cast<float>(p.hi[0]), static_cast<float>(p.hi[1]), static_cast<float>(p.hi[2])};
        out->volumes.push_back(std::move(made));
        placed.push_back(p);
        field_of.push_back(std::move(field));
        shape_of.push_back(&v);
    }
    for (const auto& channel : channels) channel_prisms(channel, *out, placed);
    field_of.resize(placed.size());
    if (out->volumes.empty()) return nullptr;
    double x0 = placed[0].lo[0], z0 = placed[0].lo[2], x1 = placed[0].hi[0], z1 = placed[0].hi[2];
    for (const Placed& p : placed) { x0 = std::min(x0, p.lo[0]); z0 = std::min(z0, p.lo[2]); x1 = std::max(x1, p.hi[0]); z1 = std::max(z1, p.hi[2]); }
    // whole metres, so a volume that moves inside the others' rectangle keeps the origin
    out->origin_x = std::floor(x0) - 1;
    out->origin_z = std::floor(z0) - 1;
    const double side = std::max({x1 - out->origin_x, z1 - out->origin_z, 1.0}) + 1;
    out->inv_side = static_cast<float>(1.0 / side);
    for (std::size_t i = 0; i < placed.size(); ++i) {
        DryVolumes::Record rec;
        for (int k = 0; k < 3; ++k) {
            const double* m = placed[i].m[k];
            for (int c = 0; c < 3; ++c) rec.m[k][c] = static_cast<float>(m[c]);
            // the sea begins at the seam itself: a cut of a millimetre, two millionths of the index side where that is more, outlasts the records' floats
            const double metres = std::max(1e-3, side * 2e-6);
            const double cut = k == placed[i].seam && placed[i].thin <= metres ? metres * std::sqrt(m[0] * m[0] + m[2] * m[2]) : 0.0;
            rec.m[k][3] = static_cast<float>(m[3] + m[0] * out->origin_x + m[2] * out->origin_z - cut);
        }
        if (i < shape_of.size()) {
            rec.shape = static_cast<std::uint32_t>(shape_of[i]->shape);
            if (shape_of[i]->waters == ExcluderWaters::All) { rec.shape |= DryVolumes::kAll; out->inland = true; }
            if (shape_of[i]->waters == ExcluderWaters::Off) rec.shape |= DryVolumes::kOff;
        }
        out->field_of.push_back(0);
        if (field_of[i]) {
            const auto it = std::find(out->fields.begin(), out->fields.end(), field_of[i]);
            std::uint32_t row = 0;
            for (auto f = out->fields.begin(); f != it; ++f) row += static_cast<std::uint32_t>(((*f)->cells.size() + 15) / 16);
            if (it == out->fields.end()) {
                out->fields.push_back(field_of[i]);
                out->field_rows = row + static_cast<std::uint32_t>((field_of[i]->cells.size() + 15) / 16);
            }
            rec.field = row + 1;
            rec.size_xy = field_of[i]->nx | field_of[i]->ny << 16;
            rec.size_z = field_of[i]->nz;
            out->field_of.back() = static_cast<std::uint32_t>(std::find(out->fields.begin(), out->fields.end(), field_of[i]) - out->fields.begin());
        }
        out->records.push_back(rec);
    }
    TreeBuilder(*out, side).run();
    out->generation = g_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    out->field_generation = before != nullptr && before->fields == out->fields ? before->field_generation : out->generation;
    g_builds.fetch_add(1, std::memory_order_relaxed);
    return out;
}

// 0 to 255 at a point of a field's box, linear between its cells
float field_value(const DryField& f, bool mesh, float u, float v, float w) {
    const auto along = [&](float t, std::uint32_t n, std::uint32_t& a, std::uint32_t& b) {
        const float last = static_cast<float>(n - 1);
        const float at = std::min(std::max(mesh ? t * last : t * static_cast<float>(n) - 0.5f, 0.0f), last);
        a = static_cast<std::uint32_t>(at);
        b = std::min(a + 1, n - 1);
        return at - static_cast<float>(a);
    };
    std::uint32_t x0 = 0, x1 = 0, y0 = 0, y1 = 0, z0 = 0, z1 = 0;
    const float fx = along(u, f.nx, x0, x1), fz = along(w, f.nz, z0, z1);
    const float fy = mesh ? along(v, f.ny, y0, y1) : 0.0f;
    const auto cell = [&](std::uint32_t x, std::uint32_t y, std::uint32_t z) { return static_cast<float>(f.cells[std::size_t{x} + std::size_t{f.nx} * (y + std::size_t{f.ny} * z)]); };
    const auto layer = [&](std::uint32_t y) {
        const float a = cell(x0, y, z0) + (cell(x1, y, z0) - cell(x0, y, z0)) * fx;
        const float b = cell(x0, y, z1) + (cell(x1, y, z1) - cell(x0, y, z1)) * fx;
        return a + (b - a) * fz;
    };
    const float low = layer(y0);
    return mesh ? low + (layer(y1) - low) * fy : low;
}
}  // namespace

std::function<void(std::shared_ptr<const DryField>)> detail::expect_field(DryAsset source) {
    const auto asset = key_of(source);
    auto token = std::make_shared<int>(0);
    {
        Fields& f = fields();
        const std::lock_guard lock(f.mutex);
        f.entries[asset].loading = token;
    }
    return [asset, token, automatic = t_brought != nullptr](std::shared_ptr<const DryField> field) {
        Fields& f = fields();
        const std::lock_guard lock(f.mutex);
        const auto it = f.entries.find(asset);
        if (it == f.entries.end() || it->second.loading.lock() != token) return;
        Entry& e = it->second;
        e.loading.reset();
        e.failed = !field;
        if (!field) return;
        e.unread = false;
        e.held = field;
        (automatic ? e.arrived : e.bound) = std::move(field);
        g_field_version.fetch_add(1, std::memory_order_release);
    };
}

bool bind_dry_field(std::uint64_t asset, DryField field, bool outline) {
    const AssetKey key{asset, outline};
    auto made = std::make_shared<const DryField>(std::move(field));
    Fields& f = fields();
    const std::lock_guard<std::mutex> lock(f.mutex);
    Entry& e = f.entries[key];
    e.loading.reset();
    e.arrived.reset();
    e.failed = e.unread = false;
    e.held = made;
    if (t_brought != nullptr) { (*t_brought)[key] = std::move(made); return true; }
    e.bound = std::move(made);
    g_field_version.fetch_add(1, std::memory_order_release);
    return true;
}
bool bind_dry_mesh(std::uint64_t asset, std::span<const Vec3> positions, std::span<const std::uint32_t> indices) {
    DryField f;
    std::string error;
    if (!make_mesh_field(positions, indices, f, error)) return refuse("dry volume mesh", asset, error);
    return bind_dry_field(asset, std::move(f));
}
bool bind_dry_mask(std::uint64_t asset, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> coverage) {
    DryField f;
    std::string error;
    if (!make_mask_field(width, height, std::move(coverage), f, error)) return refuse("dry volume mask", asset, error);
    return bind_dry_field(asset, std::move(f));
}
DryBinder set_dry_binder(DryBinder binder) {
    Fields& f = fields();
    const std::lock_guard<std::mutex> lock(f.mutex);
    std::swap(f.binder, binder);
    std::erase_if(f.entries, [](const auto& kv) { return !kv.second.bound; });
    g_field_version.fetch_add(1, std::memory_order_release);
    return binder;
}
DryBinder set_dry_services(DryBinder binder) {
    Fields& f = fields();
    const std::lock_guard<std::mutex> lock(f.mutex);
    std::swap(f.services, binder);
    if (f.binder) return binder;
    std::erase_if(f.entries, [](const auto& kv) { return !kv.second.bound; });
    g_field_version.fetch_add(1, std::memory_order_release);
    return binder;
}
void forget_dry_asset(std::uint64_t asset) {
    Fields& f = fields();
    const std::lock_guard<std::mutex> lock(f.mutex);
    if (f.entries.erase({asset, false}) + f.entries.erase({asset, true}) > 0) g_field_version.fetch_add(1, std::memory_order_release);
}
std::shared_ptr<const DryField> dry_field(DryAsset asset) { return resolve({asset}, nullptr)[key_of(asset)]; }
std::uint64_t dry_index_builds() noexcept { return g_builds.load(std::memory_order_relaxed); }

bool DryVolumes::contains(Vec3 point, ecs::Entity own) const noexcept {
    return find(point, own) != kNone;
}
std::uint32_t DryVolumes::find(Vec3 point, ecs::Entity own, bool fresh) const noexcept {
    if (tree.empty() || (fresh && !inland)) return kNone;
    const float qx = static_cast<float>(static_cast<double>(point.x) - origin_x), qz = static_cast<float>(static_cast<double>(point.z) - origin_z);
    float u = qx * inv_side, v = qz * inv_side;
    if (!(u >= 0 && v >= 0 && u < 1 && v < 1)) return kNone;
    std::uint32_t base = 0, word = 0;
    for (std::uint32_t d = 0; d < kMaxDepth; ++d) {
        u *= static_cast<float>(kNodeSide);
        v *= static_cast<float>(kNodeSide);
        const std::uint32_t cx = std::min(static_cast<std::uint32_t>(u), kNodeSide - 1), cz = std::min(static_cast<std::uint32_t>(v), kNodeSide - 1);
        u -= static_cast<float>(cx);
        v -= static_cast<float>(cz);
        word = tree[base + cx + cz * kNodeSide];
        if ((word & kChild) == 0) break;
        base = (word & ~kChild) * kNodeWords;
    }
    if (word == 0) return kNone;
    for (std::uint32_t i = word - 1;; ++i) {
        const std::uint32_t entry = list[i], index = entry & ~kLast;
        const Record& r = records[index];
        if ((r.shape & kOff) != 0 || (fresh && (r.shape & kAll) == 0)) {
            if ((entry & kLast) != 0) return kNone;
            continue;
        }
        float at[3];
        for (int k = 0; k < 3; ++k) at[k] = r.m[k][0] * qx + r.m[k][1] * point.y + r.m[k][2] * qz + r.m[k][3];
        bool in = at[0] >= 0 && at[0] <= 1 && at[1] >= 0 && at[1] <= 1 && at[2] >= 0 && at[2] <= 1;
        if (in && r.field != 0) in = field_value(*fields[field_of[index]], (r.shape & 0xffu) == static_cast<std::uint32_t>(ExcluderShape::Mesh), at[0], at[1], at[2]) >= 127.5f;
        if (in && own.valid()) in = volumes[index].entity != own && std::find(volumes[index].above.begin(), volumes[index].above.end(), own.id()) == volumes[index].above.end();
        if (in) return index;
        if ((entry & kLast) != 0) return kNone;
    }
}
bool DryVolumes::sea_dry(Vec3 point, float level, ecs::Entity own) const noexcept {
    return excludes(point, level, point.y, false, own);
}
bool DryVolumes::excludes(Vec3 point, float level, float surface, bool fresh, ecs::Entity own) const noexcept {
    if (fresh && !inland) return false;
    return volume_at(point, level, own, fresh).valid() ||
           (point.y > surface && surface != level && find({point.x, surface, point.z}, own, fresh) != kNone);
}
ecs::Entity DryVolumes::volume_at(Vec3 point, float level, ecs::Entity own, bool fresh) const noexcept {
    std::uint32_t i = find(point, own, fresh);
    if (i == kNone && point.y > level) i = find({point.x, level, point.z}, own, fresh);
    return i == kNone ? ecs::Entity{} : volumes[i].entity;
}

std::uint64_t dry_field_revision() noexcept { return g_field_version.load(std::memory_order_acquire); }

void release_dry_volumes(const ecs::World& world) {
    Tables& all = tables();
    std::shared_ptr<Table> gone;
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.map.find(&world);
    if (it == all.map.end()) return;
    gone = std::move(it->second);
    all.map.erase(it);
}

std::vector<detail::WaterRow> detail::sea_channels(ecs::World& world, std::span<const WaterRow> rows) {
    std::vector<WaterRow> out;
    for (const auto& row : rows)
        if (row.sheet.data && row.sheet.data->field.outlet == RiverOutlet::Sea && world.enabled(row.entity)) out.push_back(row);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.entity.id() < b.entity.id(); });
    return out;
}

std::shared_ptr<const DryVolumes> dry_volumes(ecs::World& world) {
    const auto index = detail::indexed_bodies(world);
    return detail::dry_for_channels(world, index->channels);
}

std::shared_ptr<const DryVolumes> detail::dry_for_channels(ecs::World& world, std::span<const WaterRow> channels) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<WaterExcluder>()}, {}, {}, {}, false});
    const std::span<ecs::ChunkView> chunks = q.chunks();
    std::vector<ChannelStamp> keys;
    for (const auto& channel : channels) {
        const auto& view = channel.sheet;
        auto& key = keys.emplace_back();
        key.entity = channel.entity.id();
        key.generation = view.data->generation;
        std::copy_n(view.to_field.m, 9, key.placement);
        key.placement[9] = view.shift.x;
        key.placement[10] = view.shift.y;
        key.placement[11] = view.shift.z;
    }
    std::uint32_t held = static_cast<std::uint32_t>(channels.size());
    for (const ecs::ChunkView& v : chunks) held += v.count;
    const std::shared_ptr<Table> t = table_of(world, held > 0);
    if (t == nullptr) return nullptr;
    const std::lock_guard<std::mutex> lock(t->mutex);
    if (held == 0) { t->index = nullptr; t->made = false; return nullptr; }
    std::vector<Stamp> stamps;
    std::vector<scene::Mat4> hanging;
    std::vector<std::uint64_t> above;
    const std::uint64_t version = g_field_version.load(std::memory_order_acquire);
    for (const ecs::ChunkView& v : chunks) {
        if (v.count == 0) continue;
        stamps.push_back({v.chunk_serial(), v.write_stamp(ecs::type_id<WaterExcluder>()), v.write_stamp(ecs::type_id<scene::Transform>()), v.write_stamp(ecs::type_id<scene::AffineTransform>()), v.write_stamp(ecs::type_id<ecs::Parent>()), v.enabled_stamp(), v.count});
        if (v.column_read(ecs::type_id<ecs::Parent>()) == nullptr) continue;
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            hanging.push_back(scene::world_matrix(world, v.entities()[r]));
            for (ecs::Entity e = ecs::parent_of(world, v.entities()[r]); e.valid(); e = ecs::parent_of(world, e)) above.push_back(e.id());
        }
    }
    const auto same = [](const scene::Mat4& a, const scene::Mat4& b) { return std::equal(std::begin(a.m), std::end(a.m), std::begin(b.m)); };
    std::shared_ptr<const platform::ResolvedRoot> root = scene::project_root_of(world);
    const bool moved = root != t->project.root;
    if (moved) {
        t->project = {std::move(root), nullptr};
        forget_failed();
    }
    if (!moved && t->made && t->channels == keys && t->version == version && t->stamps == stamps && t->above == above && std::equal(t->hanging.begin(), t->hanging.end(), hanging.begin(), hanging.end(), same)) return t->index;
    JAGE_PROFILE_ZONE("water.dry-volumes", "water");
    std::vector<Row> rows;
    for (const ecs::ChunkView& v : chunks) {
        const std::span<const WaterExcluder> volumes = v.get_read<WaterExcluder>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            Row row{v.entities()[r], volumes[r], scene::world_matrix(world, v.entities()[r]), {}, nullptr};
            for (ecs::Entity e = ecs::parent_of(world, row.entity); e.valid(); e = ecs::parent_of(world, e)) row.above.push_back(e.id());
            rows.push_back(std::move(row));
        }
    }
    t->index = make_index(std::move(rows), channels, t->index, t->project);
    t->channels = std::move(keys);
    t->stamps = std::move(stamps);
    t->hanging = std::move(hanging);
    t->above = std::move(above);
    t->version = version;
    t->made = true;
    return t->index;
}

}  // namespace jage::water
