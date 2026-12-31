#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

struct ReleaseSceneReportRef {
    std::string platform;
    std::string profile;
    std::string report_path;
};

struct ReleaseChecklistOptions {
    std::string project_dir;
    std::string profile = "desktop";
    std::string locale;  // empty checks all discovered locales plus "en"
    std::vector<ReleaseSceneReportRef> scene_reports;
    std::string ui_evidence_report;
    std::string release_gate_report;
    bool require_release_gate = false;
};

struct ReleaseChecklistItem {
    std::string id;
    std::string status;  // "pass", "fail", "missing", or "skipped"
    std::string evidence;
    std::string detail;
};

struct ReleaseChecklistReport {
    bool ok = false;
    bool framework_enabled = false;
    std::string status;  // "pass", "fail", or "skipped"
    std::string profile;
    std::vector<ReleaseChecklistItem> checks;
    std::vector<std::string> missing;
    std::vector<std::string> failures;
};

// Reads <project_dir>/project.json and reports whether settings.framework is true.
[[nodiscard]] bool is_framework_enabled(std::string_view project_dir, bool& enabled, std::string& error);

// Evaluates the native framework release checklist for an enabled game; skips cleanly when settings.framework is not true.
[[nodiscard]] bool evaluate_release_checklist(const ReleaseChecklistOptions& opt, ReleaseChecklistReport& out, std::string& error);

// Deterministic JSON representation written by `jage framework-release check --out <file>`.
[[nodiscard]] jage::core::json::Value release_checklist_json(const ReleaseChecklistReport& report);

}  // namespace jage::framework
JAGE_FP_STRICT_END
