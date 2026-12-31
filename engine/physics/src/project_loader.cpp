// settings.physics of the project a process runs (manual 11, "Project settings in every host").
#include "jolt.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/snapshot.hpp"
#include "jage/scene/project_loader.hpp"

namespace jage::physics {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

namespace {
std::mutex& mutex() { static auto* m = new std::mutex(); return *m; }
Vec3 g_gravity = PhysicsSettings{}.gravity;

constexpr std::string_view kKeys[] = {"gravity"};
JAGE_SETTINGS_SECTION("physics", kKeys);

void load(const scene::ProjectLoad& p, std::vector<std::string>& issues) {
    Vec3 g = PhysicsSettings{}.gravity;
    if (const Value* v = p.find("physics.gravity")) {
        const bool three = v->type() == Type::Array && v->as_array().size() == 3 && v->as_array()[0].is_number() && v->as_array()[1].is_number() && v->as_array()[2].is_number();
        if (!three) {
            issues.emplace_back("physics.gravity is a list of three numbers, m/s2 along x, y and z");
        } else {
            constexpr double kMax = static_cast<double>(std::numeric_limits<float>::max());
            const double x = v->as_array()[0].as_double(), y = v->as_array()[1].as_double(), z = v->as_array()[2].as_double();
            if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && std::fabs(x) <= kMax && std::fabs(y) <= kMax && std::fabs(z) <= kMax)
                g = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
            else issues.emplace_back("physics.gravity is outside float range, m/s2 along x, y and z");
        }
    }
    set_project_gravity(g);
}
Value effective() {
    const Vec3 g = project_gravity();
    return Value(Object{{"physics.gravity", Value(Array{Value(static_cast<double>(g.x)), Value(static_cast<double>(g.y)), Value(static_cast<double>(g.z))})}});
}
constexpr std::string_view kCovers[] = {"physics.gravity"};
JAGE_PROJECT_LOADER("physics", kCovers, scene::kAllHosts, "", &load, &effective);

bool engine_gravity(Vec3 g) { const Vec3 d = PhysicsSettings{}.gravity; return g.x == d.x && g.y == d.y && g.z == d.z; }
Vec3 own_gravity(const ecs::World& world) {
    const detail::Table* t = detail::find_table(const_cast<ecs::World&>(world));
    return t != nullptr && t->own_gravity ? *t->own_gravity : project_gravity();
}
using GravityBytes = std::array<float, 3>;
bool capture_gravity(const ecs::World& world, std::vector<std::uint8_t>& out, std::string&) {
    const Vec3 g = own_gravity(world);
    if (engine_gravity(g)) return true;
    const GravityBytes v{g.x, g.y, g.z};
    out.resize(sizeof v);
    std::memcpy(out.data(), v.data(), sizeof v);
    return true;
}
bool check_gravity(std::span<const std::uint8_t> section, std::uint32_t version, std::string& error) {
    if (section.empty() || version != kGravitySectionVersion) return true;
    GravityBytes v{};
    if (section.size() == sizeof v) {
        std::memcpy(v.data(), section.data(), sizeof v);
        if (std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2])) return true;
    }
    error = "snapshot: gravity section: not three numbers";
    return false;
}
void restore_gravity(ecs::World& world, std::span<const std::uint8_t> section, std::uint32_t version) {
    Vec3 g = PhysicsSettings{}.gravity;
    if (GravityBytes v{}; section.size() == sizeof v && version == kGravitySectionVersion) {
        std::memcpy(v.data(), section.data(), sizeof v);
        g = {v[0], v[1], v[2]};
    } else if (!section.empty()) {
        core::emit(core::Severity::Warning, "physics", "the snapshot's gravity section is of version " + std::to_string(version) + ", this build reads " + std::to_string(kGravitySectionVersion) + ": the project's gravity applies");
        g = project_gravity();
    }
    if (engine_gravity(g) && engine_gravity(project_gravity()) && detail::find_table(world) == nullptr) return;
    detail::table(world).own_gravity = g;
}
[[maybe_unused]] const bool g_gravity_section =
    (ecs::register_snapshot_section(ecs::SnapshotSectionHooks{kGravitySection, kGravitySectionVersion, &capture_gravity, &check_gravity, &restore_gravity}), true);
}  // namespace

Vec3 project_gravity() {
    const std::lock_guard lock(mutex());
    return g_gravity;
}
void set_project_gravity(Vec3 gravity) {
    const std::lock_guard lock(mutex());
    g_gravity = gravity;
}

Vec3 gravity(const ecs::World& world) {
    ecs::Entity first{};
    ecs::Query q(const_cast<ecs::World&>(world), ecs::QueryDesc{{ecs::type_id<PhysicsSettings>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r) && (!first.valid() || v.entities()[r].id() < first.id())) first = v.entities()[r];
    return first.valid() ? world.get_read<PhysicsSettings>(first)->gravity : own_gravity(world);
}

}  // namespace jage::physics
