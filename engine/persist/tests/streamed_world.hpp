#pragma once
// A streamed world, its server builds and what to count in it, for the hosted server suites.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/test/test.hpp"

namespace jage::persist::test_detail {

using core::json::Object;
using core::json::Value;

// A 4 x 4 world of 64 m cells under `root`, eight objects in chunk 000_000: its project folder.
inline std::string streamed_project_in(const std::string& root) {
    jage::physics::link_physics_components();
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.cell = 64;
    spec.entities = scene::Distribution{8, 8, 8, 8, 112};
    spec.colliders = scene::Distribution{2, 2, 2, 2, 30};
    scene::WorldReport report;
    std::string error;
    for (spec.seed = 1; spec.seed < 64; ++spec.seed) {
        const std::string folder = platform::join(root, "project-" + std::to_string(spec.seed));
        if (!scene::generate_synthetic_world(folder, spec, report, error)) break;
        if (report.entities[0] != 8 || report.colliders[0] != 2) continue;
        // a server package keeps an object with state: the roots of chunk 000_000 get a NetImportance each
        const std::string dir = platform::join(folder, "scenes/world/chunks/000_000");
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (!doc.load(dir, issues)) break;
        for (const char* name : {"object-3", "object-4", "object-5", "object-6", "object-7"})
            if (const scene::Entity* found = doc.find_name(name)) doc.find(found->id)->components["NetImportance"] = Value(Object{{"value", Value(1.0)}});
        if (!doc.save(dir, issues)) break;
        return folder;
    }
    jage::test::check(false, "a world with eight objects in chunk 000_000 is generated: " + error);
    return platform::join(root, "none");
}

// Entities with this StableId, disabled ones too.
inline std::size_t holders(ecs::World& w, std::uint64_t stable) {
    std::size_t n = 0;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, true});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.get_read<ecs::StableId>();
        for (std::uint32_t i = 0; i < v.count; ++i) n += ids[i].value == stable ? 1 : 0;
    });
    return n;
}

// Streaming sources that are no player body.
inline std::size_t sources(ecs::World& w) {
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<streaming::StreamingSource>()}, {ecs::type_id<replication::NetActor>()}, {}, {}, true});
    return q.entity_count();
}

// A player runtime of the host platform for builds in a test: what the builder copies, no engine inside; `tag` makes another player.
inline std::string fake_runtime(const std::string& root, std::string_view tag) {
    (void)platform::create_directories(platform::join(root, "csharp"));
    (void)platform::write_text(platform::join(root, "runtime.json"), "{\"platform\": \"" + jage::build::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() +
                                                                         "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n");
    (void)platform::write_file(platform::join(root, "jage-player"), std::vector<std::uint8_t>(64 * 1024, static_cast<std::uint8_t>(tag.size())));
    (void)platform::write_text(platform::join(root, "csharp/Jage.Runtime.dll"), "runtime assembly " + std::string(tag));
    return root;
}

inline bool server_build(const std::string& project, const std::string& runtime, const std::string& out, std::uint64_t sequence, const std::string& signing_key = {}) {
    jage::build::BuildOptions o;
    o.project = project;
    o.platform = jage::build::host_platform();
    o.out = out;
    o.runtime = runtime;
    o.server = true;
    o.sequence = sequence;
    o.signing_key = signing_key;
    jage::build::BuildResult r;
    std::string error;
    const bool ok = jage::build::build_project(o, r, error);
    jage::test::check(ok, "the server build of " + out + ": " + error);
    return ok;
}

}  // namespace jage::persist::test_detail
