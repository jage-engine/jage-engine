#pragma once
#include <string>
#include <string_view>

#include "jage/core/fp_strict.hpp"
#include "jage/ui/evidence.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

// Exports UI evidence for a framework-enabled project or starter folder (manual 51).
[[nodiscard]] bool export_framework_evidence(std::string_view project_dir, const jage::ui::EvidenceExportOptions& opt,
                                             jage::ui::EvidenceManifest& out_manifest,
                                             jage::ui::EvidenceExportSummary& out_summary, std::string& error);

}  // namespace jage::framework
JAGE_FP_STRICT_END
