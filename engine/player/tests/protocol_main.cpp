#include <cstdlib>
#include <string_view>

#include "jage/platform/entry.hpp"
#include "jage/player/protocol.hpp"
#include "jage/test/test.hpp"

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc == 3 && std::string_view(argv[1]) == "--abrupt") {
        jage::player::RunProtocol protocol;
        if (!protocol.start(argv[2])) return 2;
        protocol.frame(1'000'000'000, true, {jage::ar::ThermalStatus::None, 0.5f});
        protocol.frame(100'000'000, true, {jage::ar::ThermalStatus::None, 0.5f});
        std::_Exit(0);
    }
    return jage::test::run(argc, argv);
}
