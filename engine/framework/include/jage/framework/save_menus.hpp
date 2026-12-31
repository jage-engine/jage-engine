#pragma once
#include "jage/framework/menu_stack.hpp"
#include "jage/persist/saves.hpp"

namespace jage::framework {

enum class SavePage { Save, Load };
struct SaveMenuGame {
    using Payload = jage::persist::SavePayload;
    std::function<std::optional<Payload>()> capture;
    std::function<bool(const Payload&)> apply;
    std::function<bool()> dirty;
    std::function<std::optional<Payload>(const Payload&, const Payload&)> merge;
    std::function<void()> closed;
};

bool open_saves(MenuStack& stack, jage::persist::SaveSystem& saves, SaveMenuGame game, SavePage page);
bool open_saves(MenuStack& stack, std::uint64_t store, SaveMenuGame game, SavePage page);

}  // namespace jage::framework
