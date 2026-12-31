#pragma once

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

namespace jage::player {

// The line of an object built in play (manual 26, "Builds in play"); the test game's alpha-clip hook reads its pipeline form.
inline std::string built_in_play_line(std::uint64_t frame, std::string_view hitch_ms, std::string_view kind, std::string_view name,
                                      std::span<const std::uint64_t> keys, std::string_view cause) {
    std::string s = "built in play, frame " + std::to_string(frame);
    if (!hitch_ms.empty()) s.append(" of ").append(hitch_ms).append(" ms");
    s.append(": ").append(kind).append(" ").append(name);
    for (std::size_t i = 0; i < keys.size(); ++i) {
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(keys[i]));
        s.append(i == 0 ? " key " : ", ").append(hex);
    }
    if (!cause.empty()) s.append(" for ").append(cause);
    return s;
}

}  // namespace jage::player
