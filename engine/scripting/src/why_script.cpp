#include "why_fields.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor::why {
namespace {
void script(WhyQuery& q) {
    auto& s = q.session;
    const auto& refusal = s.play_refusal();
    if (!s.schema_error().empty() || refusal.contains("compil") || refusal.contains("build failed")) {
        q.cause("script.compile", "Script", q.name() + " cannot run its script because the project did not compile. See the first error in the Console.",
                "Open Console", "window.show", Value(Object{{"panel", Value("console")}}));
    } else if (s.play_build() != 0 || s.schema_work()) {
        q.pending("script.compiling", "Script", "The editor is still compiling the code for " + q.name() + ".");
    }
    const auto& lines = s.console();
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        if (it->severity != core::Severity::Error || (it->subsystem != "scripting" && it->subsystem != "script" && it->subsystem != "csharp")) continue;
        for (const auto& [type, fields] : q.object.components) {
            if (type.empty() || !it->message.contains(type)) continue;
            if (schema::find_type(type) && !it->message.contains(q.name()) && !it->message.contains(q.object.id.str())) continue;
            q.cause("script.failed", type, q.name() + " uses " + type + ", which reported an error. See the Console.",
                    "Open Console", "window.show", Value(Object{{"panel", Value("console")}}));
            return;
        }
    }
}

JAGE_REGISTER(object_check_registry, ObjectCheck{"move", "10.script", &script});
}  // namespace
}  // namespace jage::editor::why
