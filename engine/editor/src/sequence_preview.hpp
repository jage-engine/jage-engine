#pragma once
#include <cstdint>

namespace jage::editor {
class Session;
struct PreviewStamp {
    std::uint64_t revision = 0, time_ns = 0;
    bool active = false, running = false;
    bool waiting = false;  // for what the sequence names
};
[[nodiscard]] PreviewStamp sequence_preview(Session& session);
void tick_sequence_preview(Session& session, float dt);
void close_sequence_preview(Session& session);
}  // namespace jage::editor
