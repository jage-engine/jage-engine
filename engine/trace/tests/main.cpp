#include "jage/platform/entry.hpp"
#include "jage/test/test.hpp"

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    return jage::test::run(argc, argv);
}
