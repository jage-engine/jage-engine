// The binary snapshot of an ECS world, which a run recording, the scripting ABI and the Python module hand back: Snapshot::open on the container, then restore and fork over its world section.
// The checksum is recomputed first, so the section table and the sections themselves are what the input decides.
#include <cstdio>
#include <cstring>
#include <string>

#include "fuzz.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"

namespace e = jage::ecs;
namespace s = jage::schema;

struct SnapFuzzBody { s::Vec3 p{}; s::Vec3 v{}; };
JAGE_COMPONENT(SnapFuzzBody, 1) { JAGE_FIELD(p); JAGE_FIELD(v); }
struct SnapFuzzPadded {
    std::uint8_t flag = 0;
    double value = 0;
    s::EntityRef target{};
};
JAGE_COMPONENT(SnapFuzzPadded, 1) { JAGE_FIELD(flag); JAGE_FIELD(value); JAGE_FIELD(target); }
struct SnapFuzzCargo {
    s::Buffer<std::int32_t> items{};
    s::StringId label{};
    s::Buffer<s::StringId> tags{};
};
JAGE_COMPONENT(SnapFuzzCargo, 1) { JAGE_FIELD(items); JAGE_FIELD(label); JAGE_FIELD(tags); }
struct SnapFuzzTag {};
JAGE_COMPONENT(SnapFuzzTag, 1) {}
struct SnapFuzzGroup { std::uint32_t g = 0; };
JAGE_COMPONENT(SnapFuzzGroup, 1) { JAGE_FIELD(g); }
struct SnapFuzzStun { std::int32_t ticks = 0; };
JAGE_COMPONENT(SnapFuzzStun, 1) { b.enableable(); JAGE_FIELD(ticks); }

namespace {

std::vector<std::uint8_t> with_checksum(std::span<const std::uint8_t> input) {
    std::vector<std::uint8_t> bytes(input.begin(), input.end());
    if (bytes.size() >= e::kSnapshotHeaderBytes) {
        const std::uint64_t sum = jage::core::xxh64(bytes.data() + e::kSnapshotHeaderBytes, bytes.size() - e::kSnapshotHeaderBytes, e::kSnapshotChecksumSeed);
        std::memcpy(bytes.data() + 24, &sum, 8);
    }
    return bytes;
}

int run(std::span<const std::uint8_t> input) {
    std::string error;
    const std::shared_ptr<const e::Snapshot> snapshot = e::Snapshot::open(with_checksum(input), error);
    if (snapshot == nullptr) return 0;
    {
        e::World world;
        if (e::restore(world, *snapshot, error)) {
            (void)e::hash_world(world);
            // a world that restored captures again, and that capture restores to the same world
            std::vector<std::uint8_t> again;
            JAGE_FUZZ_REQUIRE(e::capture(world, again, error));
            const std::shared_ptr<const e::Snapshot> reopened = e::Snapshot::open(std::move(again), error);
            JAGE_FUZZ_REQUIRE(reopened != nullptr);
            e::World second;
            JAGE_FUZZ_REQUIRE(e::restore(second, *reopened, error));
            JAGE_FUZZ_REQUIRE(e::hash_world(second).value == e::hash_world(world).value);
        }
    }
    {
        e::World world;
        if (e::fork(world, snapshot, error)) (void)e::hash_world(world);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::fuzz::Bytes> out;
    bool lost = false;
    const auto capture_of = [&](e::World& world) {
        jage::fuzz::Bytes bytes;
        std::string error;
        if (e::capture(world, bytes, error)) out.push_back(std::move(bytes));
        else { std::fprintf(stderr, "ecs_snapshot: a seed world does not capture: %s\n", error.c_str()); lost = true; }
    };
    {
        e::World empty;
        capture_of(empty);
    }
    e::World world;
    std::vector<e::Entity> bodies;
    for (int i = 0; i < 40; ++i) {
        const e::Entity x = world.create<SnapFuzzBody, SnapFuzzPadded>();
        world.get<SnapFuzzBody>(x)->p = {static_cast<float>(i), 1, 2};
        world.get<SnapFuzzPadded>(x)->flag = static_cast<std::uint8_t>(i);
        bodies.push_back(x);
    }
    for (int i = 0; i < 6; ++i) {
        const e::Entity c = world.create<SnapFuzzCargo>();
        SnapFuzzCargo* cargo = world.get<SnapFuzzCargo>(c);
        for (int k = 0; k <= i; ++k) cargo->items.push_back(k * i);
        cargo->label = s::intern("cargo-" + std::to_string(i % 3));
        if (i % 2 == 0) world.set_shared(c, e::SharedValue{e::type_id<SnapFuzzGroup>(), static_cast<std::uint64_t>(i)});
    }
    world.add(bodies[3], e::type_id<SnapFuzzTag>());
    world.destroy(bodies[5]);
    world.set_enabled(bodies[7], false);
    for (int i = 0; i < 70; ++i) {
        const e::Entity x = world.create<SnapFuzzBody, SnapFuzzStun>();
        if (i % 3 == 0) world.set_component_enabled(x, e::type_id<SnapFuzzStun>(), false);
    }
    world.commands().set_component_enabled(bodies[2], e::type_id<SnapFuzzStun>(), false);
    world.advance_tick();
    capture_of(world);
    if (lost) return {};
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(ecs_snapshot, run, seeds);
