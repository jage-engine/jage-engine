#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/style.hpp"
#include "jage/ui/text_layout.hpp"

// Native UI evidence extraction and serialization for external UI gates (manual 13).
namespace jage::ui {

struct EvidenceResolution {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
};

struct EvidenceRect {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
    bool valid = false;
};

struct EvidenceRange {
    double min = 0.0;
    double max = 0.0;
    double step = 0.0;
    bool wraps = false;
    std::string unit;
    bool valid = false;
};

struct EvidenceNode {
    std::string id;
    std::string label;
    std::string kind = "button";
    bool destructive = false;
    std::string confirm = "none";
    bool hold_alternative = false;
    EvidenceRange range;
    EvidenceRect rect;
};

struct EvidenceEdge {
    std::string from;
    std::string dir;
    std::string to;
    bool wrap = false;
};

struct EvidenceCancel {
    std::string action = "close";
    std::string reason;
};

struct EvidenceShortcut {
    std::string input;
    std::string action;
};

struct EvidenceHint {
    std::string action;
    std::string glyph_source = "input-layer";
};

struct EvidenceFeedback {
    bool declared = false;
    std::optional<std::string> navigate;
    std::optional<std::string> confirm;
    std::optional<std::string> back;
    std::optional<std::string> error;
    bool haptics = false;
};

struct EvidenceScreenReaderNode {
    std::string id;
    std::string role = "static-text";
    std::string label;
    std::string value;
    std::string hint;
    std::vector<std::string> state;
    std::vector<std::string> actions;
    bool focusable = false;
};

struct EvidenceScreenReader {
    bool present = false;
    std::string title;
    std::vector<EvidenceScreenReaderNode> nodes;
};

struct EvidenceScreen {
    std::string id;
    std::string kind = "menu";
    std::string initial_focus;
    std::optional<std::string> primary_action;
    EvidenceCancel cancel;
    std::vector<EvidenceShortcut> shortcuts;
    std::vector<EvidenceHint> hints;
    EvidenceFeedback feedback;
    EvidenceScreenReader screen_reader;
    std::vector<EvidenceNode> nodes;
    std::vector<EvidenceEdge> edges;
};

struct EvidenceText {
    std::string screen;
    std::string id;
    std::string role = "label";
    std::string capture = "1920x1080";
    double body_height_px = 0.0;
    double smallest_glyph_px = 0.0;
};

struct EvidenceContrast {
    std::string screen;
    std::string id;
    std::string role = "text";
    std::string fg;
    std::vector<std::string> layers;
    std::string backdrop = "opaque";
    std::vector<std::string> scene_samples;
};

struct EvidenceScreenshot {
    std::string file;
    std::string screen;
    std::string resolution;
    std::string locale;
    std::string focus;
    std::string device;
};

struct EvidenceOptionNA {
    std::string option;
    std::string reason;
};

struct EvidenceReferenceResolution {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    std::string scale_mode = "ScaleWithScreenSize";
    double match = 1.0;
};

struct EvidenceManifest {
    int schema_version = 1;
    std::string product;
    std::string engine = "other";
    std::string generator_name = "jage ui evidence";
    std::string generator_version = "1";
    std::string generator_command;
    std::string captured_at = "1970-01-01T00:00:00Z";
    std::vector<std::string> targets;
    EvidenceReferenceResolution reference_resolution;
    std::string default_locale = "en";
    std::string longest_locale = "en";
    std::vector<std::string> options;
    std::vector<EvidenceOptionNA> options_not_applicable;
    std::vector<EvidenceScreen> screens;
    std::vector<EvidenceText> text;
    std::vector<EvidenceContrast> contrast;
    std::vector<EvidenceScreenshot> screenshots;
};

struct ScreenExtractOptions {
    std::string screen_id = "screen";
    std::string screen_kind = "menu";
    std::string title;
    std::string initial_focus;
    std::optional<std::string> primary_action;
    EvidenceCancel cancel;
    EvidenceFeedback feedback;
    EvidenceResolution capture_resolution{1920, 1080};
    float text_scale = 1.0f;
    std::string canvas_background;
    bool canvas_opaque = false;
    std::vector<std::string> scene_samples;
    bool include_screen_reader = true;
    std::set<std::string, std::less<>> destructive_ids;
    std::map<std::string, std::string, std::less<>> confirm_targets;
};

struct EvidenceExportOptions {
    std::string out_dir;
    std::string product;
    std::vector<std::string> targets = {"pc"};
    std::vector<EvidenceResolution> resolutions = {{1280, 720}, {1920, 1080}, {3840, 2160}, {2560, 1080}};
    std::string default_locale;
    std::string longest_locale;
    EvidenceReferenceResolution reference_resolution{1920, 1080, "ScaleWithScreenSize", 1.0};
    std::vector<std::string> options;
    std::vector<EvidenceOptionNA> options_na;
    std::vector<std::string> scene_samples;
    std::vector<std::string> extra_styles;
    std::vector<std::string> font_specs;
    std::string screen_id;
    std::string screen_kind = "menu";
    std::string cancel_action;
    std::string cancel_reason;
    std::string captured_at = "1970-01-01T00:00:00Z";
    std::string generator_command;
    bool default_fonts = false;
    bool write_captures = true;
};

struct EvidenceExportSummary {
    std::string manifest_path;
    std::string product;
    std::string capture_backend;
    std::size_t screens = 0;
    std::size_t nodes = 0;
    std::size_t edges = 0;
    std::size_t text = 0;
    std::size_t contrast = 0;
    std::size_t screenshots = 0;
};

// Formats a straight-alpha colour scaled by opacity as #rrggbb or #rrggbbaa.
[[nodiscard]] std::string color_to_hex(Color c, float opacity = 1.0f);
[[nodiscard]] bool parse_resolution(std::string_view text, EvidenceResolution& out);
[[nodiscard]] std::string format_resolution(EvidenceResolution r);
[[nodiscard]] bool load_evidence_fonts(const EvidenceExportOptions& opt, std::shared_ptr<FontSet>& out, std::string& error);

// Extracts deterministic focus links, screen reader nodes, effective text sizes and contrast pairs from a laid-out Document.
void extract_screen_evidence(Document& doc, const FontSet& fonts, const ScreenExtractOptions& opt,
                             EvidenceScreen& out_screen, std::vector<EvidenceText>& out_text,
                             std::vector<EvidenceContrast>& out_contrast);

[[nodiscard]] core::json::Value evidence_to_json(const EvidenceManifest& manifest);
[[nodiscard]] std::string serialize_evidence_json(const EvidenceManifest& manifest);
[[nodiscard]] EvidenceExportSummary summarize_evidence(const EvidenceManifest& manifest, std::string_view manifest_path,
                                                       std::string_view capture_backend);
[[nodiscard]] core::json::Value evidence_summary_to_json(const EvidenceExportSummary& summary);

// Deterministic software fallback for headless machines without a native graphics backend.
[[nodiscard]] bool render_document_software(const Document& doc, Painter& painter, std::uint32_t width, std::uint32_t height,
                                            std::vector<std::uint8_t>& out_rgba,
                                            Color clear = Color::rgba(0.11f, 0.12f, 0.15f, 1.0f));

[[nodiscard]] bool capture_evidence_png(rhi::Device* device, Document& doc, Painter& painter, std::uint32_t width,
                                        std::uint32_t height, Color clear, std::string_view png_path,
                                        std::string& backend_used, std::string& error,
                                        const UploadHook& upload = nullptr);

[[nodiscard]] bool export_document_evidence(std::string_view markup_path, const EvidenceExportOptions& opt,
                                            EvidenceManifest& out_manifest, EvidenceExportSummary& out_summary,
                                            std::string& error);

[[nodiscard]] bool export_project_evidence(std::string_view project_dir, const EvidenceExportOptions& opt,
                                           EvidenceManifest& out_manifest, EvidenceExportSummary& out_summary,
                                           std::string& error);

// Optional project provider hook registered by higher layers (such as the game framework).
using ProjectEvidenceHook = bool (*)(std::string_view project_dir, const EvidenceExportOptions& opt,
                                     EvidenceManifest& out_manifest, EvidenceExportSummary& out_summary,
                                     std::string& error);
void register_project_evidence_hook(ProjectEvidenceHook hook) noexcept;

}  // namespace jage::ui
