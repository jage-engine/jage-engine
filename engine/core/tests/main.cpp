#include <cstring>

#include "jage/platform/entry.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/test/test.hpp"

namespace {
void quiet(const jage::core::Diagnostic&, void*) {}
// built before the first sink exchange, so destroyed after everything that exchange creates
struct ReplacesAtExit {
    ~ReplacesAtExit() { jage::core::set_diagnostic_sink(&quiet, nullptr); }
};
}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc == 2 && std::strcmp(argv[1], "--exit-sink") == 0) {
        static ReplacesAtExit at_exit;
        jage::core::set_diagnostic_sink(&quiet, nullptr);
        jage::core::set_diagnostic_sink(&quiet, &at_exit);
        return 0;
    }
    return jage::test::run(argc, argv);
}
