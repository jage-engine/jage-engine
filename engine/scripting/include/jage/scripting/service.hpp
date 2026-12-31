#pragma once
#include <cstdint>
#include <string_view>

#include "jage/core/registry.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/text_output.hpp"

namespace jage::scripting {

// What a script calls by name through module_request (manual 22, "Module services"): JSON in, JSON out, on the caller's thread.
struct ScriptService {
    std::string_view name, doc;
    std::uint32_t (*request)(TextOutput out, JageWorld* world, const char* request, std::uint32_t length);  // `world` is null for a call without one
};
extern core::Registry<ScriptService> script_service_registry;

}  // namespace jage::scripting

#define JAGE_SCRIPT_SERVICE(...) JAGE_REGISTER(::jage::scripting::script_service_registry, ::jage::scripting::ScriptService{__VA_ARGS__})
