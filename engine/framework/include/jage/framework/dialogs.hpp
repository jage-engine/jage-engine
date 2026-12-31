#pragma once
#include "jage/framework/menu_stack.hpp"

namespace jage::framework {
struct Dialog {
    std::string title, body;
    std::vector<std::string> answers;
    int cancel = -1;
    bool destructive = false;
    int seconds = 0;
    bool titled = false;  // the title is a text, not a term
};
using Answer = std::function<void(int)>;
bool choose(MenuStack& stack, Dialog dialog, Answer answer);
bool confirm(MenuStack& stack, Dialog dialog, std::function<void(bool)> answer);
bool message(MenuStack& stack, Dialog dialog, Answer answer = {});
}  // namespace jage::framework
