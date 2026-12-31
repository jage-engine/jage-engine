#pragma once
#include <mutex>

namespace jage::audio {
// Serializes director changes with the host frame and the script ABI.
std::recursive_mutex& director_mutex();
}  // namespace jage::audio
