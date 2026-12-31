#pragma once
#include "jage/roads/document.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

struct SurveyFile {
    std::string_view path, text;
};

struct SurveyInput {
    core::json::Value table, world;
    std::span<const SurveyFile> files;
    const Document* previous = nullptr;
    const Document* hand = nullptr;
    Kinds kinds;
};

struct SurveyResult {
    Document base;
    core::json::Value report;
};

// Pure import. On failure the caller keeps the previous base.
bool import_survey(const SurveyInput& input, SurveyResult& out, Problems& problems);
[[nodiscard]] core::json::Array survey_review(const Document& base, const Document& hand);
[[nodiscard]] const core::json::Value& survey_table(const Document& base);
bool survey_credits(const core::json::Value& table, core::json::Array& credits, Problems& problems);

}  // namespace jage::roads
JAGE_FP_STRICT_END
