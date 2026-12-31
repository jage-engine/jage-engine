#pragma once
#include <cstdint>

#include "jage/platform/application.hpp"

// The game's suspension as C++ code linked into the player sees it (manual 26, "Suspend and resume"): the twin of Application.Suspending and Resumed.
namespace jage::player {

// Suspending runs inside the host's suspend handler on the main thread, before the managed handlers; Resumed at the frame start after the
// Resumed event, before any system. Both under the services lock.
using SuspendingListener = void (*)(const platform::SuspendNotice& notice, void* user);
using ResumedListener = void (*)(std::int64_t slept_ns, void* user);
void add_lifecycle_listener(const void* key, SuspendingListener suspending, ResumedListener resumed, void* user);  // main thread; one per key
void remove_lifecycle_listener(const void* key);

}  // namespace jage::player
