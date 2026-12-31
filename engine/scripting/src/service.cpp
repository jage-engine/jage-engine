#include "jage/scripting/service.hpp"

#include <string>
#include <utility>

#include "jage/core/json.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scripting {

constinit core::Registry<ScriptService> script_service_registry{"script services", "scripting", [](const ScriptService& s) noexcept { return s.name; }};

namespace {

std::uint32_t module_request(TextOutput out, JageWorld* world, const char* service, std::uint32_t service_length, const char* request, std::uint32_t length) {
    const std::string_view name(service != nullptr ? service : "", service != nullptr ? service_length : 0);
    if (const ScriptService* s = script_service_registry.find(name)) return s->request(out, world, request, length);
    core::json::Object answer;
    answer.emplace_back("ok", core::json::Value(false));
    answer.emplace_back("error", core::json::Value("no module offers the service " + std::string(name)));
    return out.copy(core::json::write(core::json::Value(std::move(answer))));
}

const schema::Registration g_abi{[] {
    provide([](JageApi& t) {
        t.module_request = &TextCalls<&module_request>::copy;
        t.module_request_snapshot = &TextCalls<&module_request>::snapshot;
    });
}};

}  // namespace
}  // namespace jage::scripting
