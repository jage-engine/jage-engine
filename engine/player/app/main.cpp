// The built player (manual chapter 26): this executable, player.json, the project's content and the game assemblies beside it.
#include "jage/platform/entry.hpp"
#include "jage/player/player.hpp"

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    return jage::player::main_entry(argc, argv);
}
