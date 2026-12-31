#include <cstdio>
#include <string>
#include <string_view>

#include "jage/platform/entry.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    // hold-pack-lock <lock file>: takes it as a pack does, says "holding" and stays until it is killed, at most two minutes
    if (argc > 2 && std::string_view(argv[1]) == "hold-pack-lock") {
        jage::platform::FileLock lock;
        if (!lock.acquire(argv[2]) || !lock.write_note(std::to_string(jage::platform::current_process_id()))) return 1;
        std::printf("holding\n");
        std::fflush(stdout);
        jage::platform::sleep_ns(120'000'000'000);
        return 0;
    }
    return jage::test::run(argc, argv);
}
