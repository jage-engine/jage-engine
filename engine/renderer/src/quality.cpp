// source: own, manual 15 "Quality"
#include "jage/renderer/quality.hpp"

#include <algorithm>

#include "jage/core/docs.hpp"
#include "jage/renderer/renderer_settings.hpp"

namespace jage::renderer {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

void md_cell(std::string& out, std::string_view text) {
    for (const char c : text) { if (c == '|') out += "\\|"; else out += c; }
}

void docs_section(std::string& out) { quality_docs(out); }
}  // namespace

namespace {
std::string floor_warning(const ResolvedFeature& f, const QualityRequest& q) {
    return std::string(f.key->key) + " = " + f.state.state + " is under its tier floor: a debug state, not coherent (" + quality_source_reason(f.state.source, q) + ")";
}
}  // namespace


Value quality_report_json(const QualityResolution& r, const QualityRequest& q) {
    Object o;
    o.emplace_back("format", Value("jage-quality-report"));
    o.emplace_back("version", Value(1));
    o.emplace_back("profile", Value(std::string(q.profile)));
    o.emplace_back("family", Value(std::string(q.family)));
    o.emplace_back("tier", Value(q.tier.empty() || q.tier == "auto" ? std::string(q.tier) : r.tier));
    o.emplace_back("quality_tier", Value(r.tier));
    o.emplace_back("quality_tier_source", Value(quality_source_name(r.tier_source)));
    o.emplace_back("platform", Value(std::string(q.platform)));
    Array keys, gaps, issues, warnings;
    for (const ResolvedFeature& f : r.features) {
        const RenderFeatureKey& k = *f.key;
        Object e;
        e.emplace_back("key", Value(k.key));
        e.emplace_back("subsystem", Value(k.subsystem));
        e.emplace_back("setting", Value(k.setting));
        e.emplace_back("binding", Value(k.binding));
        e.emplace_back("state", Value(f.state.state));
        e.emplace_back("source", Value(quality_source_name(f.state.source)));
        e.emplace_back("reason", Value(f.state.reason));
        e.emplace_back("active_state", Value(f.active_state.empty() ? f.state.state : f.active_state));
        e.emplace_back("restart_required", Value(f.restart_required));
        e.emplace_back("states", Value(k.states));
        e.emplace_back("off", Value(k.off));
        e.emplace_back("under_floor", Value(k.debug ? (k.under_floor.empty() ? std::string(k.off) : std::string(k.off) + "|" + std::string(k.under_floor)) : std::string(k.under_floor)));
        e.emplace_back("debug_state", Value(render_feature_state_under_floor(k, f.state.state)));
        e.emplace_back("switch", Value(switch_kind_name(k.sw)));
        e.emplace_back("apply", Value(apply_class_name(k.apply)));
        e.emplace_back("apply_note", Value(k.apply_note));
        e.emplace_back("cost", Value(cost_class_name(k.cost)));
        e.emplace_back("depends", Value(k.depends));
        e.emplace_back("capabilities", Value(k.capabilities));
        e.emplace_back("off_status", Value(off_status_name(k.status)));
        e.emplace_back("off_image", Value(k.off_image));
        e.emplace_back("wrong_rule", Value(k.wrong_rule));
        keys.emplace_back(Value(std::move(e)));
        if (render_feature_key_gap(k)) {
            Object g;
            g.emplace_back("key", Value(k.key));
            g.emplace_back("gap", Value(render_feature_key_gap_kind(k)));
            g.emplace_back("why", Value(render_feature_key_gap_reason(k)));
            gaps.emplace_back(Value(std::move(g)));
        }
    }
    for (const std::string& i : r.issues) issues.emplace_back(Value(i));
    for (const ResolvedFeature& f : r.features)
        if (render_feature_state_under_floor(*f.key, f.state.state)) warnings.emplace_back(Value(floor_warning(f, q)));
    for (const UnlistedFeature& u : settings_without_feature(r))
        if (u.chosen) warnings.emplace_back(Value(unlisted_feature_text(u)));
    o.emplace_back("keys", Value(std::move(keys)));
    o.emplace_back("gaps", Value(std::move(gaps)));
    o.emplace_back("issues", Value(std::move(issues)));
    o.emplace_back("warnings", Value(std::move(warnings)));
    return Value(std::move(o));
}

std::string quality_report_text(const QualityResolution& r, const QualityRequest& q) {
    std::string out = "quality: profile " + std::string(q.profile.empty() ? "(none)" : q.profile) + ", family " + std::string(q.family.empty() ? "(none)" : q.family) + ", tier " + r.tier +
                      " [" + std::string(quality_source_name(r.tier_source)) + "], " + std::to_string(r.features.size()) + " keys\n";
    std::size_t gaps = 0;
    for (const ResolvedFeature& f : r.features) {
        const RenderFeatureKey& k = *f.key;
        out += "  " + std::string(k.key) + " = " + (f.state.state.empty() ? "-" : f.state.state) + "  [" + std::string(quality_source_name(f.state.source)) + "] " + f.state.reason + "\n";
        if (render_feature_key_gap(k)) ++gaps;
    }
    out += "gaps: " + std::to_string(gaps) + "\n";
    for (const ResolvedFeature& f : r.features)
        if (render_feature_key_gap(*f.key))
            out += "  " + std::string(f.key->key) + ": " + std::string(render_feature_key_gap_kind(*f.key)) + "; " + std::string(render_feature_key_gap_reason(*f.key)) + "\n";
    for (const std::string& i : r.issues) out += "issue: " + i + "\n";
    for (const ResolvedFeature& f : r.features)
        if (render_feature_state_under_floor(*f.key, f.state.state)) out += "warning: " + floor_warning(f, q) + "\n";
    for (const UnlistedFeature& u : settings_without_feature(r))
        if (u.chosen) out += "warning: " + unlisted_feature_text(u) + "\n";
    return out;
}

void quality_docs(std::string& out) {
    out += "# Render feature registry\n\n";
    out += "Every quality setting of JAGE in one table. ";
    out += "`jage quality report` shows what a project and a profile use. A gap in that report is a setting without a switch at run time, with a broken or undefined off-state, or whose state follows the wrong rule.\n\n";
    out += "| key | subsystem | setting | switch kind | states | off | apply | cost | depends | needs | off-state | image when off | evidence | measured |\n";
    out += "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";
    std::size_t gaps = 0;
    for (const RenderFeatureKey& k : render_feature_keys()) {
        out += "| `";
        md_cell(out, k.key);
        out += "` | ";
        md_cell(out, k.subsystem);
        out += " | ";
        md_cell(out, k.setting.empty() ? std::string_view(k.binding) : k.setting);
        out += " | ";
        md_cell(out, switch_kind_name(k.sw));
        out += " | ";
        md_cell(out, k.states);
        out += " | ";
        md_cell(out, k.off);
        if (k.debug) { out += " (debug key"; if (!k.under_floor.empty()) { out += "; also "; md_cell(out, k.under_floor); } out += ")"; }
        else if (!k.under_floor.empty()) { out += " (tier floor; under it: "; md_cell(out, k.under_floor == "<" ? std::string_view("less") : k.under_floor); out += ")"; }
        out += " | ";
        md_cell(out, apply_class_name(k.apply));
        if (!k.apply_note.empty()) { out += ": "; md_cell(out, k.apply_note); }
        out += " | ";
        md_cell(out, cost_class_name(k.cost));
        out += " | ";
        md_cell(out, k.depends);
        out += " | ";
        md_cell(out, k.capabilities);
        out += " | ";
        md_cell(out, off_status_name(k.status));
        out += " | ";
        md_cell(out, k.off_image);
        out += " | ";
        md_cell(out, k.evidence);
        out += " | ";
        md_cell(out, k.cost_note);
        out += " |\n";
        if (render_feature_key_gap(k)) ++gaps;
    }
    out += "\n## Project Settings > Rendering\n\n| Key | Group | Label | What you see |\n|---|---|---|---|\n";
    for (const RenderFeatureKey& k : render_feature_keys()) if (!k.group.empty()) {
        out += "| `" + std::string(k.key) + "` | ";
        md_cell(out, k.group);
        out += " | ";
        md_cell(out, k.label);
        out += " | ";
        md_cell(out, k.description);
        if (!k.range.empty()) { out += " "; md_cell(out, k.range); }
        out += " |\n";
    }
    out += "\n## Gaps\n\n" + std::to_string(gaps) + " of " + std::to_string(render_feature_keys().size()) + " keys.\n\n";
    for (const RenderFeatureKey& k : render_feature_keys())
        if (render_feature_key_gap(k)) {
            out += "- `" + std::string(k.key) + "`: " + std::string(render_feature_key_gap_kind(k)) + ". ";
            out += std::string(render_feature_key_gap_reason(k)) + "\n";
        }
}

JAGE_DOCS_SECTION("quality.md", &docs_section);

}  // namespace jage::renderer
