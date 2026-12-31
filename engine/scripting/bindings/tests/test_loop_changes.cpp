// Changes of rows inside a C# loop over them (manual 22, "Changes inside a loop"): tests/services/LoopChanges.cs, one run per kind of change.
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>

#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scripting;

namespace {

using Results = std::map<std::string, std::string, std::less<>>;

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%" PRIx64, v);
    return b;
}

// ServicesFixture.Calls.<method> with a kind of change; its key=value lines, empty without the runtime.
Results call(const char* method, const char* kind) {
    Results r;
    if (!jage::test::require_csharp()) return r;
    jage::renderer::link_renderer_components();
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 30);
    const jage::test::TempDir out_dir("services-out-LoopChanges");
    const std::string out = out_dir.child("out.txt");
    JageSim* s = sc::bind(sim);
    std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
    for (const std::string& a : {hex(reinterpret_cast<std::uintptr_t>(s)), out, std::string(kind)}) {
        argument += '\0';
        argument += a;
    }
    std::int32_t result = -1;
    const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", method, argument, result, error);
    sc::unbind(s);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(out, text));
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at), eq = text.find('=', at);
        if (eq < end) r[text.substr(at, eq - at)] = text.substr(eq + 1, end - eq - 1);
        at = end == std::string::npos ? text.size() : end + 1;
    }
    if (!called || result != 0) std::printf("%s: %s %s\n", method, error.c_str(), r.count("error") != 0 ? r["error"].c_str() : "");
    JAGE_CHECK(called && result == 0);
    return r;
}

// The loop ended with an exception that says what was done, names an entity and tells the two ways out.
void refused(const char* kind, std::string_view what) {
    const Results r = call("LoopChanges", kind);
    if (r.empty()) return;
    const std::string& text = r.at("text");
    std::printf("    %s: %s\n", kind, text.c_str());
    JAGE_CHECK(text.find(what) != std::string::npos && text.find("Entity(") != std::string::npos);
    JAGE_CHECK(text.find("ctx.Commands") != std::string::npos && text.find("Query.CollectEntities") != std::string::npos);
}

}  // namespace

JAGE_TEST(loop_changes, a_component_added_in_a_chunk_loop_throws) { refused("add", "NetAlwaysRelevant was added to Entity("); }
JAGE_TEST(loop_changes, a_component_added_to_every_row_throws_before_the_loop_asks_for_a_chunk_that_went) { refused("add_every", "NetAlwaysRelevant was added to Entity("); }
JAGE_TEST(loop_changes, a_component_added_in_a_row_loop_throws) { refused("add_rows", "NetAlwaysRelevant was added to Entity("); }
JAGE_TEST(loop_changes, a_value_set_on_an_entity_without_the_component_throws) { refused("set", "NetInGame was added to Entity("); }
JAGE_TEST(loop_changes, a_component_removed_throws) { refused("remove", "LocalToWorld was removed from Entity("); }
JAGE_TEST(loop_changes, an_entity_destroyed_throws) { refused("destroy", "was destroyed"); }
JAGE_TEST(loop_changes, a_chunk_whose_rows_were_destroyed_throws_at_its_next_read) {
    refused("destroy_all", "was destroyed");
    const Results r = call("LoopChanges", "destroy_all");
    if (!r.empty()) JAGE_CHECK(r.at("left") == "399");
}
JAGE_TEST(loop_changes, an_entity_created_throws) { refused("create", "was created"); }
JAGE_TEST(loop_changes, a_prefab_instantiated_throws) { refused("instantiate", "was instantiated"); }
JAGE_TEST(loop_changes, a_shared_value_set_throws) { refused("shared", "the shared value SimulationLod of Entity("); }
JAGE_TEST(loop_changes, an_animator_call_that_adds_its_component_throws) { refused("animator", "BlendShapes was added to Entity("); }

// The inner loop walks other rows and ends as written, the outer one throws at its next step.
JAGE_TEST(loop_changes, a_change_in_a_nested_loop_throws_in_the_loop_whose_rows_it_moved) {
    refused("nested", "was destroyed");
    const Results r = call("LoopChanges", "nested");
    if (!r.empty()) JAGE_CHECK(r.at("chunks") == "1" && r.at("rows") == "2");
}

JAGE_TEST(loop_changes, a_loop_that_ends_with_the_change_and_changes_of_other_rows_do_not_throw) {
    Results r = call("LoopChanges", "leave");
    if (r.empty()) return;
    JAGE_CHECK(r.at("text") == "none" && r.at("chunks") == "1" && r.at("left") == "399");
    r = call("LoopChanges", "others");
    JAGE_CHECK(r.at("text") == "none" && r.at("rows") == "400" && r.at("chunks") != "1");
}

JAGE_TEST(loop_changes, the_command_buffer_and_a_collected_list_change_every_row) {
    for (const char* kind : {"commands", "collect"}) {
        const Results r = call("LoopChanges", kind);
        if (r.empty()) return;
        JAGE_CHECK(r.at("text") == "none" && r.at("left") == "0");
    }
}

// The exception names the system; one the system does not catch stops that system alone.
JAGE_TEST(loop_changes, the_exception_names_the_system_and_stops_it_alone) {
    refused("system", "in system services.loop_system");
    const Results r = call("LoopChanges", "system_stops");
    if (!r.empty()) JAGE_CHECK(r.at("runs") == "1" && r.at("beat") == "3");
}

JAGE_TEST(loop_changes, a_chunk_system_and_a_parallel_job_refuse_the_change_before_it_is_made) {
    Results r = call("LoopChanges", "chunk_system");
    if (r.empty()) return;
    std::printf("    %s\n", r.at("text").c_str());
    JAGE_CHECK(r.at("text").starts_with("World.Add<NetAlwaysRelevant> in Execute of system services.loop_chunks") && r.at("text").find("ctx.Commands") != std::string::npos);
    r = call("LoopChanges", "parallel");
    std::printf("    %s\n", r.at("text").c_str());
    JAGE_CHECK(r.at("text").starts_with("World.Create<Transform> in a parallel job of system services.loop_jobs") && r.at("left") == "400");
}

JAGE_TEST(loop_changes, a_loop_costs) {
    const Results r = call("LoopCost", "");
    if (r.empty()) return;
    std::printf("    %s ns a chunk (%s chunks), %s ns a row (%s rows)\n", r.at("chunk_ns").c_str(), r.at("chunks").c_str(), r.at("row_ns").c_str(), r.at("rows").c_str());
    JAGE_CHECK(r.at("rows") == "26000");
}
