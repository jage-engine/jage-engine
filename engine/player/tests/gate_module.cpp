#include <cstdint>
#include <cstdio>
#include <cstring>

#include "jage/scripting/abi.h"

namespace {
int g_token = 0;
int g_runs = 0;
}  // namespace

extern "C" JAGE_ABI_EXPORT std::int32_t jage_module_start_gate(const JageApi* api) {
    ++g_runs;
    g_token = 4242;
    if (api->app_get(JAGE_APP_OFFSCREEN) == 1) {
        const char* title = "ModGate";
        const char* body = "Module refused start.";
        (void)api->app_refuse_start(title, static_cast<std::uint32_t>(std::strlen(title)),
                                    body, static_cast<std::uint32_t>(std::strlen(body)), 77, 1);
    }
    return 1;
}

extern "C" JAGE_ABI_EXPORT std::int32_t jage_module_entry(const JageApi* api, JageSim*, std::uint32_t) {
    char msg[64]{};
    const int len = std::snprintf(msg, sizeof(msg), "token=%d runs=%d", g_token, g_runs);
    if (len > 0) api->diag_emit(JAGE_SEVERITY_INFO, "modgate", msg, static_cast<std::uint32_t>(len));
    return 1;
}
