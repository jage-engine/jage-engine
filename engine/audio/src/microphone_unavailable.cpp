#include "jage/audio/voice.hpp"

namespace jage::audio {
std::vector<InputDevice> microphones() { return {}; }
std::unique_ptr<Microphone> open_microphone(const std::string&) { return {}; }
}  // namespace jage::audio
