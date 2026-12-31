#pragma once

#include <string>
#include <string_view>

namespace jage::build {

// The engine folder `engine` as one thing to double-click below `out`: JAGE.app with the engine in Contents/Resources, or the folder JAGE with
// JAGE.exe beside engine/ (manual 01, "The engine as one zip"). Unsigned; `made` is its path. Refuses an existing one and removes a half-made one.
[[nodiscard]] bool make_engine_app(std::string_view engine, std::string_view out, std::string& made, std::string& error);

}  // namespace jage::build
