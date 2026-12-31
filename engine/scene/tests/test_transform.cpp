// The transform system (LocalToWorld level by level from change versions), the Transform constructors and stable ids.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/camera2d.hpp"
#include "jage/sim/sim.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scene;
namespace e = jage::ecs;
namespace s = jage::schema;

namespace {
#if !defined(NDEBUG)
std::string g_guard_log;
void collect_guard(const jage::core::Diagnostic& d, void*) {
    if (d.severity >= jage::core::Severity::Error) g_guard_log += std::string(d.message) + "\n";
}
#endif
bool same_bits(const sc::Mat4& a, const sc::Mat4& b) { return std::memcmp(a.m, b.m, sizeof a.m) == 0; }
sc::Transform rotated(float x, float y, float z, float turn, float scale) {
    const float c = 1.0f - turn * turn * 0.5f;  // a unit quaternion close to a turn about y, no trigonometry
    const float n = 1.0f / std::sqrt(c * c + turn * turn);
    return sc::Transform::from_position_rotation_scale({x, y, z}, s::Quat{0, turn * n, 0, c * n}, scale);
}
}  // namespace

// LocalToWorld equals the on-demand composition bit for bit, and only what moved is recomposed.
JAGE_TEST(transform, local_to_world_by_level_and_change_versions) {
    sc::link_builtin_components();
    jage::jobs::start(4);
    {
        e::World w;
        std::vector<e::Entity> roots, mids, leaves;
        const e::TypeId t[] = {e::type_id<sc::Transform>()};
        for (int i = 0; i < 300; ++i) {
            roots.push_back(w.create(t));
            *w.get<sc::Transform>(roots.back()) = rotated(static_cast<float>(i), 0, 0, 0.1f, 1.5f);
            for (int k = 0; k < 2; ++k) {
                mids.push_back(w.create(t));
                *w.get<sc::Transform>(mids.back()) = rotated(0, 1, static_cast<float>(k), 0.2f, 0.5f);
                JAGE_CHECK(e::set_parent(w, mids.back(), roots.back()));
                leaves.push_back(w.create(t));
                *w.get<sc::Transform>(leaves.back()) = sc::Transform::from_position(1, 2, 3);
                JAGE_CHECK(e::set_parent(w, leaves.back(), mids.back()));
            }
        }
        // a leaf under a parent without a Transform composes against the grandparent, as the chain does
        const e::Entity bare = w.create();
        JAGE_CHECK(e::set_parent(w, bare, roots[0]));
        const e::Entity under_bare = w.create(t);
        *w.get<sc::Transform>(under_bare) = sc::Transform::from_position(0, 0, 5);
        JAGE_CHECK(e::set_parent(w, under_bare, bare));
        w.advance_tick();
        sc::TransformSystem system;
        sc::TransformStats st = system.update(w);
        JAGE_CHECK(st.added == 0 && st.levels == 3 && st.composed == 1501 && w.has<sc::LocalToWorld>(leaves[0]) && !w.has<sc::LocalToWorld>(bare));  // a Transform brings it on create
        bool exact = true;
        for (const std::vector<e::Entity>* set : {&roots, &mids, &leaves})
            for (const e::Entity x : *set) exact = exact && same_bits(w.get_read<sc::LocalToWorld>(x)->value, sc::world_matrix(w, x));
        JAGE_CHECK(exact && same_bits(w.get_read<sc::LocalToWorld>(under_bare)->value, sc::world_matrix(w, under_bare)));
        // nothing moved: nothing is recomposed
        w.advance_tick();
        st = system.update(w);
        JAGE_CHECK(st.composed == 0 && st.dirty_chunks == 0 && st.added == 0 && st.unchanged);
        // one root moves: its chunk's roots and the rows below that root
        w.advance_tick();
        w.get<sc::Transform>(roots[7])->position.y = 4;
        st = system.update(w);
        const std::size_t root_chunk_rows = w.archetype_of(roots[7])->chunk_rows(0);
        JAGE_CHECK(st.composed == root_chunk_rows + 4 && same_bits(w.get_read<sc::LocalToWorld>(leaves[15])->value, sc::world_matrix(w, leaves[15])));
        JAGE_CHECK(w.get_read<sc::LocalToWorld>(leaves[15])->position().y != w.get_read<sc::LocalToWorld>(leaves[13])->position().y);
        // a reparent stamps the subtree's Parent and recomposes it under the new parent
        w.advance_tick();
        JAGE_CHECK(e::set_parent(w, mids[0], roots[299]));
        st = system.update(w);
        JAGE_CHECK(st.composed > 0 && same_bits(w.get_read<sc::LocalToWorld>(leaves[0])->value, sc::world_matrix(w, leaves[0])));
        // a write in the same tick after an update is seen while the tick stands still
        w.advance_tick();
        w.get<sc::Transform>(roots[3])->position.x = -40;
        (void)system.update(w);
        w.get<sc::Transform>(roots[3])->position.x = -50;
        (void)system.update(w);
        JAGE_CHECK(w.get_read<sc::LocalToWorld>(roots[3])->position().x == -50.0f && same_bits(w.get_read<sc::LocalToWorld>(leaves[6])->value, sc::world_matrix(w, leaves[6])));
        // an entity that lost its LocalToWorld gets it back, one that lost its Transform loses it
        w.advance_tick();
        w.remove(leaves[9], e::type_id<sc::LocalToWorld>());
        w.remove(leaves[8], e::type_id<sc::Transform>());
        st = system.update(w);
        JAGE_CHECK(st.added == 1 && w.has<sc::LocalToWorld>(leaves[9]) && !w.has<sc::LocalToWorld>(leaves[8]) && same_bits(w.get_read<sc::LocalToWorld>(leaves[9])->value, sc::world_matrix(w, leaves[9])));
        // a written depth neither reorders the levels nor grows them: levels come from the chain
        w.advance_tick();
        w.get<e::Parent>(leaves[2])->depth = 3'000'000'000u;
        w.get<sc::Transform>(mids[1])->position.x = 9;
        st = system.update(w);
        JAGE_CHECK(st.levels == 3 && same_bits(w.get_read<sc::LocalToWorld>(leaves[2])->value, sc::world_matrix(w, leaves[2])));
    }
    jage::jobs::stop();
}

JAGE_TEST(transform, presentation_visits_only_written_chunks_and_changed_branches) {
    sc::link_builtin_components();
    e::World w;
    std::vector<e::Entity> roots, gaps, joints, leaves, all;
    for (int i = 0; i < 2048; ++i) {
        const auto root = w.create<sc::Transform>();
        const auto gap = w.create();
        const auto joint = w.create<sc::AffineTransform>();
        const auto leaf = w.create<sc::Transform>();
        const auto side = w.create<sc::Transform>();
        *w.get<sc::Transform>(root) = rotated(static_cast<float>(i), 2, 1, 0.1f, 1.5f);
        auto& affine = *w.get<sc::AffineTransform>(joint);
        affine.matrix[3] = 0.25;
        affine.matrix[9] = -1.5;
        *w.get<sc::Transform>(leaf) = rotated(1, 2, 3, 0.2f, 0.5f);
        JAGE_CHECK(e::set_parent(w, gap, root) && e::set_parent(w, joint, gap));
        JAGE_CHECK(e::set_parent(w, leaf, joint) && e::set_parent(w, side, root));
        roots.push_back(root);
        gaps.push_back(gap);
        joints.push_back(joint);
        leaves.push_back(leaf);
        all.insert(all.end(), {root, joint, leaf, side});
    }
    const auto single = w.create<sc::Transform>();
    all.push_back(single);
    jage::sim::Simulation clock(w, 60);
    const auto check = [&](const char* name) {
        const auto st = sc::scheduled_transform_stats(w);
        std::size_t differ = 0;
        for (const auto x : all) {
            const auto* l = w.get_read<sc::LocalToWorld>(x);
            if (l == nullptr || !same_bits(l->value, sc::world_matrix(w, x))) ++differ;
        }
        std::printf("    %s visited=%llu composed=%llu written=%llu differ=%zu\n", name,
                    static_cast<unsigned long long>(st.visited), static_cast<unsigned long long>(st.composed),
                    static_cast<unsigned long long>(st.written), differ);
        JAGE_CHECK(differ == 0 && st.written <= st.composed && st.composed <= st.visited);
        return st;
    };
    JAGE_CHECK(clock.step_once() == 1);
    clock.present(16666667);
    const auto quiet = check("quiet");
    JAGE_CHECK(quiet.unchanged && quiet.visited == 0);

    const auto measure = [&](const char* name, auto write) {
        std::array<std::int64_t, 31> presentation{}, frame{};
        for (std::size_t i = 0; i < frame.size(); ++i) {
            const auto start = jage::platform::monotonic_ns();
            (void)clock.step_once();
            write();
            const auto before = jage::platform::monotonic_ns();
            clock.present(16666667);
            const auto end = jage::platform::monotonic_ns();
            presentation[i] = end - before;
            frame[i] = end - start;
        }
        std::sort(presentation.begin(), presentation.end());
        std::sort(frame.begin(), frame.end());
        std::printf("    %s median of %zu: present=%.3f us frame=%.3f us\n", name, frame.size(),
                    static_cast<double>(presentation[presentation.size() / 2]) / 1000.0, static_cast<double>(frame[frame.size() / 2]) / 1000.0);
        return check(name);
    };
    const auto still = measure("same-value", [&] { w.get<sc::Transform>(single)->position.y = 0; });
    JAGE_CHECK(still.visited == 1 && still.composed == 1 && still.written == 0);
    const auto moved = measure("one-tree", [&] { w.get<sc::Transform>(roots.front())->position.y += 1; });
    JAGE_CHECK(moved.visited == w.archetype_of(roots.front())->chunk_rows(0) + 3 && moved.written == 4);

    w.get<sc::AffineTransform>(joints[1])->matrix[10] += 5;
    clock.present(16666667);
    const auto late = check("late-affine");
    JAGE_CHECK(late.visited == w.archetype_of(joints[1])->chunk_rows(0) + 1 && late.written == 2);
    w.get<sc::Transform>(leaves.back())->position.x = 7;
    clock.present(16666667);
    const auto child = check("late-leaf");
    JAGE_CHECK(child.visited == child.composed && child.visited < leaves.size() && child.written == 1);

    JAGE_CHECK(e::set_parent(w, gaps[1], roots[2]));
    clock.present(16666667);
    JAGE_CHECK(check("reparent").written == 2);
    w.get<sc::Transform>(roots[2])->position.z += 1;
    clock.present(16666667);
    const auto linked = check("new-parent");
    JAGE_CHECK(linked.visited == linked.composed && linked.written == 6);

    const auto dense = measure("all-trees", [&] {
        for (const auto x : roots) w.get<sc::Transform>(x)->position.y += 1;
    });
    JAGE_CHECK(dense.visited == all.size() - 1 && dense.written == dense.visited);
}

struct FullParentRow {
    float data[(e::max_row_bytes(3) - sizeof(sc::Transform) - sizeof(e::Children)) / sizeof(float)]{};
};
JAGE_COMPONENT(FullParentRow, 1) { b.internal(); JAGE_FIELD(data); }

JAGE_TEST(transform, a_parent_without_room_for_a_world_matrix_still_moves_its_child) {
    sc::link_builtin_components();
    e::World w;
    const auto parent = w.create<sc::Transform, e::Children, FullParentRow>();
    const auto child = w.create<sc::Transform>();
    JAGE_CHECK(e::set_parent(w, child, parent));
    sc::TransformSystem system;
    (void)system.update(w);
    JAGE_CHECK(!w.has<sc::LocalToWorld>(parent));
    w.get<sc::Transform>(parent)->position.x = 5;
    const auto st = system.update(w);
    JAGE_CHECK(st.written == 1 && same_bits(w.get_read<sc::LocalToWorld>(child)->value, sc::world_matrix(w, child)));
}

// An update returns at once while nothing it reads was written; a parent's death and a later write are composed.
JAGE_TEST(transform, an_update_without_a_write_to_what_it_reads_returns_at_once) {
    sc::link_builtin_components();
    jage::jobs::start(2);
    {
        e::World w;
        std::vector<e::Entity> roots, kids;
        const e::TypeId t[] = {e::type_id<sc::Transform>()};
        for (int i = 0; i < 100; ++i) {
            roots.push_back(w.create(t));
            *w.get<sc::Transform>(roots.back()) = sc::Transform::from_position(static_cast<float>(i), 0, 0);
            kids.push_back(w.create(t));
            *w.get<sc::Transform>(kids.back()) = sc::Transform::from_position(0, 1, 0);
            JAGE_CHECK(e::set_parent(w, kids.back(), roots.back()));
        }
        const e::TypeId other[] = {e::type_id<sc::Enabled>()};
        const e::Entity flag = w.create(other);
        sc::TransformSystem system;
        JAGE_CHECK(!system.update(w).unchanged);
        sc::TransformStats st = system.update(w);
        JAGE_CHECK(st.unchanged && st.composed == 0 && st.chunks == 0);
        // a write to a component the system does not read keeps it idle
        w.get<sc::Enabled>(flag)->value = false;
        JAGE_CHECK(system.update(w).unchanged);
        // the same tick: a written Transform is composed, then the system is idle again
        w.get<sc::Transform>(roots[4])->position.y = 7;
        st = system.update(w);
        JAGE_CHECK(!st.unchanged && st.composed > 0 && w.get_read<sc::LocalToWorld>(kids[4])->position().y == 8.0f);
        JAGE_CHECK(system.update(w).unchanged);
        // a destroyed parent: its child composes on its own
        w.destroy(roots[9]);
        st = system.update(w);
        JAGE_CHECK(!st.unchanged && same_bits(w.get_read<sc::LocalToWorld>(kids[9])->value, sc::world_matrix(w, kids[9])) && w.get_read<sc::LocalToWorld>(kids[9])->position().x == 0.0f);
    }
    jage::jobs::stop();
}

// Many frames of mixed writes, three updates a tick: after each, every LocalToWorld equals the composition along the chain.
JAGE_TEST(transform, a_skipped_update_leaves_every_matrix_as_the_composition_gives_it) {
    sc::link_builtin_components();
    jage::jobs::start(4);
    {
        e::World w;
        const e::TypeId t[] = {e::type_id<sc::Transform>()};
        const e::TypeId other = e::type_id<sc::Enabled>();
        std::vector<e::Entity> all;
        std::uint64_t seed = 0x1359;
        const auto next = [&](std::uint64_t n) { seed = seed * 6364136223846793005ULL + 1442695040888963407ULL; return n == 0 ? 0 : (seed >> 33) % n; };
        const auto any = [&] { for (int tries = 0; tries < 8; ++tries) { const e::Entity x = all[static_cast<std::size_t>(next(all.size()))]; if (w.alive(x)) return x; } return e::kNullEntity; };
        const auto make = [&](e::Entity parent) {
            all.push_back(w.create(t));
            const float x = static_cast<float>(next(9)), y = static_cast<float>(next(5)), turn = 0.05f * static_cast<float>(next(4)), size = 1.0f + 0.25f * static_cast<float>(next(3));
            *w.get<sc::Transform>(all.back()) = rotated(x, y, 1, turn, size);
            if (parent.valid()) (void)e::set_parent(w, all.back(), parent);
            return all.back();
        };
        for (int r = 0; r < 24; ++r) {
            e::Entity at = make(e::kNullEntity);
            for (int d = 0; d < 4; ++d) {
                if (d == 1 && r % 3 == 0) { const e::Entity bare = w.create(); (void)e::set_parent(w, bare, at); at = bare; }
                at = make(at);
            }
        }
        sc::TransformSystem system;
        std::size_t mismatched = 0, compared = 0, skipped = 0, run = 0;
        const auto check = [&](int frame, int pass) {
            for (const e::Entity x : all) {
                if (!w.alive(x) || !w.has<sc::Transform>(x)) continue;
                const sc::LocalToWorld* l = w.get_read<sc::LocalToWorld>(x);
                ++compared;
                if (l != nullptr && same_bits(l->value, sc::world_matrix(w, x))) continue;
                if (mismatched++ == 0) std::printf("    frame %d pass %d: entity %u differs from its composition\n", frame, pass, x.index);
            }
        };
        const auto mutate = [&](std::uint64_t ops) {
            for (std::uint64_t k = 0; k < ops; ++k) {
                const e::Entity x = any();
                if (!x.valid()) continue;
                switch (next(11)) {
                    case 0: if (sc::Transform* tr = w.get<sc::Transform>(x)) tr->position.x += 0.5f; break;
                    case 1: {
                        e::Query q(w, e::QueryDesc{{e::type_id<sc::Transform>()}, {}, {}, {}, true});
                        std::span<e::ChunkView> chunks = q.chunks();
                        if (chunks.empty()) break;
                        e::ChunkView& v = chunks[static_cast<std::size_t>(next(chunks.size()))];
                        if (v.count != 0) v.get<sc::Transform>()[static_cast<std::size_t>(next(v.count))].position.y -= 0.25f;
                        break;
                    }
                    case 2: {
                        const e::Entity to = any();
                        bool below = !to.valid() || to == x;
                        for (e::Entity a = to; a.valid() && !below; a = e::parent_of(w, a)) below = a == x;
                        if (!below) (void)e::set_parent(w, x, to);
                        break;
                    }
                    case 3: if (next(3) == 0) w.destroy(x); break;
                    case 4: if (w.has(x, other)) w.remove(x, other); else (void)w.add(x, other); break;
                    case 5: w.set_enabled(x, next(2) == 0); break;
                    case 6: (void)make(x); break;
                    case 7: w.commands().set(x, sc::Transform::from_position(static_cast<float>(next(7)), 0, 2)); w.playback(); break;
                    case 8: if (w.has<sc::Transform>(x)) w.remove(x, e::type_id<sc::Transform>()); else if (w.add(x, e::type_id<sc::Transform>())) *w.get<sc::Transform>(x) = sc::Transform::from_scale(2); break;
                    case 9: if (sc::Transform* tr = w.get<sc::Transform>(x)) tr->rotation = rotated(0, 0, 0, 0.3f, 1).rotation; break;
                    default: break;  // a frame part that writes nothing
                }
            }
        };
        // writes on the job workers between updates, a chunk per worker: spans on even chunks, World::get on odd ones
        const auto parallel_writes = [&] {
            e::Query q(w, e::QueryDesc{{e::type_id<sc::Transform>()}, {}, {}, {}, true});
            std::span<e::ChunkView> chunks = q.chunks();
            const float dz = 0.125f * static_cast<float>(1 + next(3));
            jage::jobs::Counter done;
            jage::jobs::parallel_for(jage::jobs::ParallelForDesc{"transform-writes", "scene", chunks.size(), 1, [&](std::size_t b, std::size_t end) {
                for (std::size_t k = b; k < end; ++k) {
                    e::ChunkView& v = chunks[k];
                    if (v.count == 0) continue;
                    if (k % 2 == 0) {
                        for (sc::Transform& tr : v.get<sc::Transform>()) tr.position.z += dz;
                    } else {
                        const std::span<const e::Entity> ents = v.entities();
                        for (std::uint32_t r = 0; r < v.count; r += 3)
                            if (sc::Transform* tr = w.get<sc::Transform>(ents[r])) tr->position.z -= dz;
                    }
                }
            }, &done});
            jage::jobs::wait(done);
        };
        for (int frame = 0; frame < 300; ++frame) {
            w.advance_tick();
            for (int pass = 0; pass < 3; ++pass) {
                mutate(next(4));  // the steps, the Presentation systems, the frame end
                if (next(3) == 0) parallel_writes();
                const sc::TransformStats st = system.update(w);
                ++run;
                if (st.unchanged) ++skipped;
                check(frame, pass);
            }
        }
        std::printf("    %zu updates, %zu returned at once, %zu matrices compared, %zu differ\n", run, skipped, compared, mismatched);
        JAGE_CHECK(mismatched == 0 && skipped > 100 && skipped < run);
    }
    jage::jobs::stop();
}

// A write to what the transform pass reads, from another thread while the pass runs, is a scheduling error builds with assertions name.
JAGE_TEST(transform, a_write_while_the_pass_reads_its_types_is_named_in_builds_with_assertions) {
#if defined(NDEBUG)
    std::printf("    a build without assertions: the check is not compiled\n");
#else
    sc::link_builtin_components();
    e::World w;
    const e::TypeId t[] = {e::type_id<sc::Transform>()};
    const e::Entity x = w.create(t);
    sc::TransformSystem system;
    (void)system.update(w);
    g_guard_log.clear();
    jage::core::set_diagnostic_sink(&collect_guard, nullptr);
    w.get<sc::Transform>(x)->position.x = 1;  // between passes: fine
    (void)system.update(w);
    const bool quiet = g_guard_log.empty();
    // the window the pass guards, as its update holds it from the structural fix-ups to the arm
    const e::TypeId reads[] = {e::type_id<sc::Transform>(), e::type_id<e::Parent>()};
    w.guard_writes(reads);
    std::thread writer([&] { w.get<sc::Transform>(x)->position.x = 2; w.get<sc::Transform>(x)->position.y = 3; });
    writer.join();
    w.unguard_writes();
    jage::test::install_sink();
    std::printf("    %s", g_guard_log.c_str());
    JAGE_CHECK(quiet && g_guard_log.find("Transform written on thread ") != std::string::npos && g_guard_log.find("must not run concurrently") != std::string::npos);
    JAGE_CHECK(g_guard_log.find('\n') == g_guard_log.size() - 1);  // one diagnostic for the window
#endif
}

// Bug: the job of an asynchronous load composed its scene's places and read the definition of Transform outside a read scope.
JAGE_TEST(transform, a_thread_beside_the_owner_composes_a_document_in_a_read_scope) {
    sc::link_builtin_components();
    namespace j = jage::core::json;
    s::set_owner_thread();
    sc::Document doc;
    const auto place = [&](std::string_view name, sc::LocalId parent, double x) {
        sc::Entity& made = doc.create(name, parent);
        made.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}});
        return made.id;
    };
    const sc::LocalId child = place("Child", place("Parent", {}, 1), 2);
    const sc::Mat4 here = sc::document_world_matrix(doc, child);
    std::string said;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity >= jage::core::Severity::Error) *static_cast<std::string*>(user) += std::string(d.message) + "\n";
    }, &said);
    sc::Mat4 there;
    std::thread([&] { there = sc::document_world_matrix(doc, child); }).join();
    const std::string composed = std::exchange(said, {});
    std::thread([] { (void)s::find_type("Transform"); }).join();  // what the check says of a read without a scope
    jage::test::install_sink();
    std::printf("    composed: %s\n    a read without a scope: %s", composed.empty() ? "nothing said" : composed.c_str(), said.c_str());
    JAGE_CHECK(same_bits(here, there) && here.m[12] == 3.0f);
    JAGE_CHECK(composed.empty() && said.find("read Transform outside a read scope") != std::string::npos);
}

// A matrix times a vector rounds every product and sum on its own, whatever the flags of the including target.
JAGE_TEST(transform, a_matrix_times_a_vector_rounds_every_product_and_sum_on_its_own) {
    volatile float a = 0x1.001p+0f, b = -0x1.002p+0f, x = 0x1.001p+0f, one = 1.0f, zero = 0.0f;
    volatile float ax = a * x, by = b * one;
    const float unfused = ax + by, fused = std::fma(static_cast<float>(a), static_cast<float>(x), static_cast<float>(by));
    JAGE_CHECK(std::memcmp(&unfused, &fused, sizeof unfused) != 0);
    sc::Mat4 m;
    m.at(0, 0) = a;
    m.at(0, 1) = b;
    const float vx = x, vy = one, vz = zero;
    const float tx = m.transform({vx, vy, vz, vz}).x, px = m.transform_point({vx, vy, vz}).x;
    std::printf("    separately rounded %a, fused %a; transform %a, transform_point %a\n", static_cast<double>(unfused), static_cast<double>(fused), static_cast<double>(tx), static_cast<double>(px));
    JAGE_CHECK(std::memcmp(&tx, &unfused, sizeof tx) == 0 && std::memcmp(&px, &unfused, sizeof px) == 0);
}

JAGE_TEST(transform, affine_transform_asymmetric_matrix_and_write_invalidation) {
    sc::link_builtin_components();
    e::World w;
    sc::TransformSystem sys;
    // asymmetric column-major 3x4 (col0=(1,2,0), col1=(3,1,0), col2=(0,0,1), col3=(5,6,7)): M[1][0]=2 != M[0][1]=3, det=-5 < 0
    const e::Entity e = w.create<sc::Transform, sc::AffineTransform, sc::LocalToWorld>();
    *w.get<sc::Transform>(e) = sc::Transform::from_position(99, 99, 99);
    auto& at = *w.get<sc::AffineTransform>(e);
    const double m[12] = {1, 2, 0, 3, 1, 0, 0, 0, 1, 5, 6, 7};
    for (int i = 0; i < 12; ++i) at.matrix[i] = m[i];
    const sc::TransformStats s0 = sys.update(w);
    JAGE_CHECK(!s0.unchanged);
    const sc::Mat4 ltw = w.get_read<sc::LocalToWorld>(e)->value;
    JAGE_CHECK(std::fabs(ltw.at(0, 0) - 1.0f) < 1e-6f && std::fabs(ltw.at(1, 0) - 2.0f) < 1e-6f && std::fabs(ltw.at(0, 1) - 3.0f) < 1e-6f && std::fabs(ltw.at(2, 2) - 1.0f) < 1e-6f);
    JAGE_CHECK(std::fabs(ltw.at(0, 3) - 5.0f) < 1e-6f && std::fabs(ltw.at(1, 3) - 6.0f) < 1e-6f && std::fabs(ltw.at(2, 3) - 7.0f) < 1e-6f);
    JAGE_CHECK(same_bits(ltw, sc::world_matrix(w, e)));
    // unchanged tick skips work; mutating AffineTransform alone invalidates TransformSystem
    JAGE_CHECK(sys.update(w).unchanged);
    w.advance_tick();
    w.get<sc::AffineTransform>(e)->matrix[9] = 12.5;
    const sc::TransformStats s1 = sys.update(w);
    JAGE_CHECK(!s1.unchanged && std::fabs(w.get_read<sc::LocalToWorld>(e)->value.at(0, 3) - 12.5f) < 1e-6f);
    // nearest_trs preserves translation and negative determinant sign on scale
    const sc::Transform approx = sc::nearest_trs(w.get_read<sc::AffineTransform>(e)->matrix);
    JAGE_CHECK(std::fabs(approx.position.x - 12.5f) < 1e-5f && approx.scale.x * approx.scale.y * approx.scale.z < 0.0f);
    // document_world_matrix uses AffineTransform over sibling Transform
    sc::Document doc;
    sc::Entity& de = doc.create("A", {});
    de.components["Transform"] = jage::core::json::Value(jage::core::json::Object{{"position", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(50.0), jage::core::json::Value(0.0), jage::core::json::Value(0.0)})}});
    jage::core::json::Array dm;
    for (int i = 0; i < 12; ++i) dm.emplace_back(m[i]);
    de.components["AffineTransform"] = jage::core::json::Value(jage::core::json::Object{{"matrix", jage::core::json::Value(std::move(dm))}});
    const sc::Mat4 dw = sc::document_world_matrix(doc, de.id);
    JAGE_CHECK(std::fabs(dw.at(1, 0) - 2.0f) < 1e-6f && std::fabs(dw.at(0, 1) - 3.0f) < 1e-6f && std::fabs(dw.at(0, 3) - 5.0f) < 1e-6f);
}

// Entities created while a simulated world is paused compose once instead of every frame, while per-frame writes still compose.
JAGE_TEST(transform, paused_world_composes_created_chunks_once_while_still_composing_per_frame_writes) {
    sc::link_builtin_components();
    e::World w;
    sc::TransformSystem tf;
    w.advance_tick();

    const e::TypeId prop_types[] = {e::type_id<sc::Transform>()};
    for (int i = 0; i < 2000; ++i) {
        const e::Entity e = w.create(prop_types);
        w.get<sc::Transform>(e)->position = {static_cast<float>(i), 0, 0};
    }
    // Distinct archetype so the per-frame writer sits in its own chunk.
    const e::TypeId cam_types[] = {e::type_id<sc::Transform>(), e::type_id<e::StableId>()};
    const e::Entity mover = w.create(cam_types);
    w.get<sc::Transform>(mover)->position = {1.0f, 0, 0};

    const sc::TransformStats first = tf.update(w);
    JAGE_CHECK(first.chunks > 5 && first.dirty_chunks == first.chunks);

    // Tick stands still (paused): only the chunk written in each frame composes.
    for (int frame = 2; frame <= 6; ++frame) {
        const float x = static_cast<float>(frame) * 3.0f;
        w.get<sc::Transform>(mover)->position.x = x;
        const sc::TransformStats st = tf.update(w);
        JAGE_CHECK(!st.unchanged && st.dirty_chunks == 1 && st.composed == 1);
        JAGE_CHECK(std::fabs(w.get_read<sc::LocalToWorld>(mover)->value.at(0, 3) - x) < 1e-5f);
    }
}

// A prefab entity without a stable id is an Issue and gets the same derived id on every load.
JAGE_TEST(stable, prefab_entities_without_stable_ids_get_derived_ones) {
    sc::link_builtin_components();
    const jage::test::TempDir dir_tmp_1("stable-prefab", false);
    const std::string& dir = dir_tmp_1.path();
    sc::Document d;
    d.set_prefab(true);
    sc::Entity& root = d.create("Crate", {});
    (void)d.create("Lid", root.id);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.save(dir, issues) && issues.empty());
    const std::string file = jage::platform::join(jage::platform::join(dir, "objects"), root.id.str() + ".json");
    std::string text;
    JAGE_CHECK(jage::platform::read_text(file, text));
    for (std::size_t at = text.find("\"stable\""); at != std::string::npos; at = text.find("\"stable\"")) text.erase(at, text.find('\n', at) - at + 1);
    JAGE_CHECK(jage::platform::write_text(file, text));
    sc::Document a, b;
    std::vector<sc::Issue> ia, ib;
    JAGE_CHECK(a.load(dir, ia) && b.load(dir, ib) && ia.size() == 2 && ia[0].field == "stable");
    bool same = a.entity_count() == 2;
    for (const sc::LocalId id : a.all()) same = same && a.find(id)->stable != 0 && b.find(id) != nullptr && a.find(id)->stable == b.find(id)->stable;
    JAGE_CHECK(same && a.find(root.id)->stable != a.find(a.find(root.id)->children[0])->stable);
    (void)jage::platform::remove_directory(dir);
}

// Instantiated document entities carry their stable id as a component, found again after a bake and load.
JAGE_TEST(stable, instantiated_entities_carry_their_stable_id_through_a_bake) {
    sc::link_builtin_components();
    sc::Document d;
    sc::Entity& a = d.create("A", {});
    a.components["Transform"] = jage::core::json::Value(jage::core::json::Object{});
    sc::Entity& b = d.create("B", a.id);
    e::World w;
    const sc::Instantiated inst = sc::instantiate(d, w);
    const e::Entity wa = inst.entities.at(a.id), wb = inst.entities.at(b.id);
    JAGE_CHECK(inst.issues.empty() && w.get_read<e::StableId>(wa)->value == a.stable && w.get_read<e::StableId>(wb)->value == b.stable);
    JAGE_CHECK(e::find_stable(w, b.stable) == wb && !e::find_stable(w, 0x1234).valid() && w.has<sc::LocalToWorld>(wa) && !w.has<sc::LocalToWorld>(wb));
    const std::vector<std::uint8_t> bytes = e::bake(w);
    e::World back;
    JAGE_CHECK(e::load_baked(back, bytes));
    const e::Entity ba = e::find_stable(back, a.stable), bb = e::find_stable(back, b.stable);
    JAGE_CHECK(ba.valid() && bb.valid() && e::parent_of(back, bb) == ba);
}

// An entity whose Enabled is false starts disabled with its whole subtree (Unity's activeInHierarchy).
JAGE_TEST(stable, a_disabled_entity_instantiates_disabled_with_its_subtree) {
    sc::link_builtin_components();
    sc::Document d;
    sc::Entity& a = d.create("Variants", {});
    a.components["Enabled"] = jage::core::json::Value(jage::core::json::Object{{"value", jage::core::json::Value(false)}});
    sc::Entity& b = d.create("Variant", a.id);
    sc::Entity& c = d.create("Shown", {});
    e::World w;
    const sc::Instantiated inst = sc::instantiate(d, w);
    JAGE_CHECK(!w.enabled(inst.entities.at(a.id)) && !w.enabled(inst.entities.at(b.id)) && w.enabled(inst.entities.at(c.id)));
    w.set_enabled(inst.entities.at(a.id), true);
    JAGE_CHECK(!w.enabled(inst.entities.at(b.id)));
    const auto* enabled = s::find_type("Enabled");
    JAGE_CHECK(enabled && enabled->fields.size() == 1 && enabled->fields.front().doc.find("at instantiation") != std::string_view::npos &&
               enabled->fields.front().doc.find("SetEnabled") != std::string_view::npos);
}

JAGE_TEST(transform, camera_drag_margins_and_half_life_run_before_composition) {
    sc::link_builtin_components();
    JAGE_CHECK(s::find_type("Camera2D") != nullptr && s::find_type("Parallax2D") != nullptr);
    jage::jobs::start(4);
    {
        e::World w;
        const e::TypeId types[] = {e::type_id<sc::Transform>()};
        const e::Entity target = w.create(types), lens = w.create(types), parent = w.create(types);
        JAGE_CHECK(w.add(lens, e::type_id<sc::Camera2D>()));
        JAGE_CHECK(e::set_parent(w, lens, parent));
        w.get<sc::Transform>(parent)->position = {2, 0, 0};
        w.get<sc::Transform>(lens)->position = {-2, 0, 5};
        auto* follow = w.get<sc::Camera2D>(lens);
        follow->target.id = target.id();
        follow->margins = {1, 2, 3, 4};
        follow->half_life = 0.25f;
        jage::sim::Simulation clock(w, 60);
        w.get<sc::Transform>(target)->position = {2, -3, 20};
        JAGE_CHECK(clock.step_once() == 1);
        auto pose = sc::world_of(w, lens);
        JAGE_CHECK(pose.m[12] == 0 && pose.m[13] == 0 && pose.m[14] == 5);
        w.get<sc::Transform>(target)->position = {10, -11, 20};
        (void)clock.run(15);
        pose = sc::world_of(w, lens);
        JAGE_CHECK(std::fabs(pose.m[12] - 4) < 0.00001f && std::fabs(pose.m[13] + 4) < 0.00001f);
        w.get<sc::Camera2D>(lens)->half_life = 0;
        w.get<sc::Transform>(target)->position = {-8, 12, 0};
        (void)clock.step_once();
        pose = sc::world_of(w, lens);
        JAGE_CHECK(pose.m[12] == -7 && pose.m[13] == 8);
        w.destroy(target);
        (void)clock.step_once();
        JAGE_CHECK(same_bits(pose, sc::world_of(w, lens)));
    }
    jage::jobs::stop();
}
