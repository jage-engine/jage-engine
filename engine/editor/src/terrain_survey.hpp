#pragma once
#include <cstdint>
#include <string_view>

namespace jage::editor {
class Session;
[[nodiscard]] bool has_survey_preview(Session& session, std::string_view world);
[[nodiscard]] std::uint64_t survey_preview_revision(Session& session, std::string_view world);
}  // namespace jage::editor
