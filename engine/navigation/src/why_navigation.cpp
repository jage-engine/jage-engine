#include "why_fields.hpp"

namespace jage::editor::why {
namespace {
void navigation(WhyQuery& q) {
    const auto agent = q.component("NavAgent");
    const auto state = text(agent, "state");
    if (state == "NoPath" || state == "OffMesh")
        q.cause("navigation.path", "Destination", q.name() + " has no path to its Destination on the walkable surface.", "Show me where", "view.focus");
    else if (state == "Waiting")
        q.pending("navigation.waiting", "Destination", q.name() + " is still looking for a path to its Destination.");
    else if (state == "Moving") q.observed = q.name() + " is following its path in Play.";
}

JAGE_REGISTER(object_check_registry, ObjectCheck{"move", "30.navigation", &navigation});
}  // namespace
}  // namespace jage::editor::why
