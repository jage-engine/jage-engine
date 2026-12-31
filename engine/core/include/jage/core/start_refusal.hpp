#pragma once
#include <cstdint>
#include <string_view>

namespace jage::core {

// What can refuse to start on a machine that has all it needs (manual 02, "Refused starts").
enum class StartKind : std::uint8_t { Renderer, GraphicsDevice };

// Hears each refused start, on the thread it happened on. The test runner installs one, a product none; null removes it.
using StartRefusalListener = void (*)(StartKind kind, std::string_view why) noexcept;
void set_start_refusal_listener(StartRefusalListener listener) noexcept;

// The start that failed calls it beside its error return; without a listener it does nothing.
void report_start_refusal(StartKind kind, std::string_view why) noexcept;

}  // namespace jage::core
