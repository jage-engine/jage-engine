// A C++ gameplay module's field period reaches the registry through the ABI (manual 03, the period hint).
#define JAGE_GAMEPLAY_MODULE_NAME "periodmodule"
#include <string>

#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/gameplay.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace period_module {
struct Heading {
    float yaw = 0;
};
}  // namespace period_module

namespace {
void empty_body(jage::gameplay::Module&) {}
}  // namespace

JAGE_GAMEPLAY_COMPONENT(period_module::Heading, "PmHeading", 1) { b.enableable(); JAGE_FIELD(yaw).replicated().period(360); }

JAGE_TEST(types, a_cpp_gameplay_modules_field_period_reaches_the_registry) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    JageSim* sim = jage::scripting::bind(s);
    JAGE_CHECK(jage::gameplay::enter(&jage::scripting::api(), sim, 0, "periodmodule", &empty_body) == 1);
    jage::gameplay::leave();
    jage::scripting::unbind(sim);
    const jage::schema::Type* t = jage::schema::find_type("PmHeading");
    JAGE_CHECK(t != nullptr && t->enableable);
    JAGE_CHECK(t != nullptr && t->module == "periodmodule" && t->fields.size() == 1);
    JAGE_CHECK(t != nullptr && !t->fields.empty() && t->fields[0].replicated && t->fields[0].period == 360.0);
}

JAGE_TEST(types, gameplay_chunks_return_empty_spans_for_missing_columns) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    JageSim* sim = jage::scripting::bind(s);
    JAGE_CHECK(jage::gameplay::enter(&jage::scripting::api(), sim, 0, "periodmodule", &empty_body) == 1);
    jage::gameplay::World world(jage::scripting::handle(w));
    (void)world.create<period_module::Heading>();
    bool visited = false;
    world.query<period_module::Heading>().each_chunk([&](jage::gameplay::Chunk& c) {
        visited = true;
        const auto read = c.read<jage::ecs::Parent>();
        const auto write = c.get<jage::ecs::Parent>();
        JAGE_CHECK(read.size() == 0 && read.data() == nullptr);
        JAGE_CHECK(write.size() == 0 && write.data() == nullptr);
        JAGE_CHECK(c.count() == 1 && c.get<period_module::Heading>().size() == c.count());
        JAGE_CHECK(c.read<period_module::Heading>().size() == c.count());
    });
    JAGE_CHECK(visited);
    jage::gameplay::leave();
    jage::scripting::unbind(sim);
}
