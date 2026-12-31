// The C++ lifecycle listeners of the game (lifecycle.hpp): a list kept in the order of their addition, read on the main thread.
#include "lifecycle.hpp"

#include <algorithm>
#include <vector>

namespace jage::player {
namespace {

struct Listener {
    const void* key = nullptr;
    SuspendingListener suspending = nullptr;
    ResumedListener resumed = nullptr;
    void* user = nullptr;
};

std::vector<Listener>& listeners() {
    static std::vector<Listener> list;
    return list;
}

}  // namespace

void add_lifecycle_listener(const void* key, SuspendingListener suspending, ResumedListener resumed, void* user) {
    std::vector<Listener>& list = listeners();
    const auto it = std::find_if(list.begin(), list.end(), [key](const Listener& l) { return l.key == key; });
    if (it != list.end()) *it = Listener{key, suspending, resumed, user};
    else list.push_back(Listener{key, suspending, resumed, user});
}

void remove_lifecycle_listener(const void* key) {
    std::erase_if(listeners(), [key](const Listener& l) { return l.key == key; });
}

std::size_t detail::run_suspending_listeners(const platform::SuspendNotice& notice) {
    // a copy: a listener may remove itself
    const std::vector<Listener> list = listeners();
    std::size_t heard = 0;
    for (const Listener& l : list)
        if (l.suspending != nullptr) {
            l.suspending(notice, l.user);
            ++heard;
        }
    return heard;
}

void detail::run_resumed_listeners(std::int64_t slept_ns) {
    const std::vector<Listener> list = listeners();
    for (const Listener& l : list) if (l.resumed != nullptr) l.resumed(slept_ns, l.user);
}

}  // namespace jage::player
