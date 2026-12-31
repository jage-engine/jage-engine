// The native side of web.join: the `net` commands with what the page links and nothing else, so both hold one set of events and components.
#include <cstdio>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"

namespace {

void print(const jage::core::Diagnostic& d, void*) {
    std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}

}  // namespace

int main(int argc, char** argv) {
    jage::core::set_diagnostic_sink(&print, nullptr);
    const jage::core::Command* net = argc > 1 && std::string_view(argv[1]) == "net" ? jage::core::find_command("net") : nullptr;
    if (net == nullptr) {
        std::fprintf(stderr, "usage: jage_web_join_server net <argument>...\n");
        return 2;
    }
    return jage::core::run_command(*net, std::vector<std::string_view>(argv + 2, argv + argc));
}
