#include "material_variants.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/material.hpp"

namespace jage::build {
namespace {

using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::array<std::string_view, 16> kPlainKeywords = {
    "_ALPHAMODULATE_ON",
    "_ALPHAPREMULTIPLY_ON",
    "_ALPHATEST_ON",
    "_CLEARCOAT",
    "_DISTORTION_ON",
    "_EMISSION",
    "_ENVIRONMENTREFLECTIONS_OFF",
    "_FADING_ON",
    "_FLIPBOOKBLENDING_ON",
    "_RECEIVE_SHADOWS_OFF",
    "_SKIN",
    "_SMOOTHNESS_TEXTURE_ALBEDO_CHANNEL_A",
    "_SOFTPARTICLES_ON",
    "_SPECULARHIGHLIGHTS_OFF",
    "_SPECULAR_SETUP",
    "_SURFACE_TYPE_TRANSPARENT",
};

constexpr std::uint64_t kMaxEnumeratedCombos = 1024;

std::string hex32(std::uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", v);
    return buf;
}

std::string plain_canonical(const renderer::RuntimeMaterial& rm) {
    const renderer::MaterialAsset resolved = rm.resolved();
    const renderer::GpuMaterial rec = resolved.record();
    std::string key = "shader=" + resolved.shader + "|flags=" + hex32(rec.flags) + "|variant=" + hex32(rec.variant);
    std::string kws;
    for (const std::string_view kw : kPlainKeywords) {
        if (!rm.has_keyword(kw) || !rm.keyword(kw)) continue;
        if (!kws.empty()) kws += ',';
        kws += kw;
    }
    if (!kws.empty()) key += "|kw=" + kws;
    return key;
}

std::string graph_canonical(std::string_view graph_ref, const std::map<std::string, int>& kws) {
    std::string key = "graph=" + platform::normalize(graph_ref);
    if (!kws.empty()) {
        key += "|kw=";
        bool first = true;
        for (const auto& [k, v] : kws) {
            if (!first) key += ';';
            first = false;
            key += k + "=" + std::to_string(v);
        }
    }
    return key;
}

bool apply_graph_keyword_token(const shadergraph::Graph* graph, std::string_view token, std::map<std::string, int>& kws) {
    if (graph == nullptr) return false;
    const bool off = token.starts_with("!");
    const std::string_view name = off ? token.substr(1) : token;
    for (const shadergraph::Keyword& k : graph->keywords) {
        if (k.kind == shadergraph::KeywordKind::Boolean && k.reference == name) {
            kws[k.reference] = off ? 0 : 1;
            return true;
        }
        if (k.kind == shadergraph::KeywordKind::Enum) {
            for (std::size_t i = 0; i < k.entries.size(); ++i) {
                const std::string full = k.reference + "_" + k.entries[i].reference;
                if (full == name) {
                    kws[k.reference] = off ? k.value : static_cast<int>(i);
                    return true;
                }
            }
        }
    }
    return false;
}

bool parse_plain_material(const Value& v, renderer::MaterialAsset& asset, std::string& error) {
    if (v.find("format") != nullptr) return asset.from_json(v, error);
    Object obj = v.as_object();
    obj.emplace_back("format", Value("jage-material"));
    return asset.from_json(Value(std::move(obj)), error);
}

bool is_plain_material_json(const Value& v) {
    if (v.type() != Type::Object) return false;
    if (renderer::material_json_kind(v) == renderer::MaterialJsonKind::Plain) return true;
    const Value* s = v.find("shader");
    if (s == nullptr || s->type() != Type::String) return false;
    const std::string_view name = s->as_string();
    const auto all = renderer::material_shaders();
    return std::ranges::find(all, name) != all.end();
}

void record_warning(MaterialVariantReport& report, std::string message) {
    core::emit(core::Severity::Warning, "build", message);
    report.warnings.push_back(std::move(message));
}

bool count_plain_material(std::string_view mat_label, const Value& v, const std::vector<std::vector<std::string>>& census_keywords,
                          MaterialVariantCount& out, std::string& error) {
    renderer::MaterialAsset asset;
    std::string merr;
    if (!parse_plain_material(v, asset, merr)) {
        error = std::string(mat_label) + ": " + merr;
        return false;
    }
    const renderer::RuntimeMaterial base(asset);
    out.material = std::string(mat_label);
    out.shader = asset.shader;
    std::set<std::string> keys;
    keys.insert(plain_canonical(base));

    for (const std::vector<std::string>& set : census_keywords) {
        renderer::RuntimeMaterial copy = base;
        for (const std::string& k : set) {
            const bool off = k.starts_with("!");
            const std::string_view name = off ? std::string_view(k).substr(1) : std::string_view(k);
            if (copy.has_keyword(name)) (void)copy.set_keyword(name, !off);
        }
        keys.insert(plain_canonical(copy));
    }

    out.variants = keys.size();
    out.keys.assign(keys.begin(), keys.end());
    return true;
}

bool count_graph_material(std::string_view assets_dir, std::string_view mat_label, const Value& v,
                          const std::vector<std::vector<std::string>>& census_keywords,
                          MaterialVariantCount& out, MaterialVariantReport& report) {
    out.material = std::string(mat_label);
    out.shader = "ShaderGraph";
    std::string graph_ref;
    if (const Value* gr = v.find("graph"); gr != nullptr && gr->type() == Type::String) graph_ref = gr->as_string();
    const Value empty_props(Object{});
    const Value* props_ptr = v.find("properties");
    const Value& props = props_ptr != nullptr && props_ptr->type() == Type::Object ? *props_ptr : empty_props;

    shadergraph::Graph graph;
    bool graph_loaded = false;
    if (!graph_ref.empty()) {
        std::string gpath, gerr;
        if (renderer::resolve_material_graph_path(assets_dir, graph_ref, gpath, gerr) && shadergraph::load_graph(gpath, graph, gerr)) {
            graph_loaded = true;
        } else {
            record_warning(report, std::string(mat_label) + ": cannot read shader graph '" + graph_ref + "'" + (gerr.empty() ? std::string() : ": " + gerr));
        }
    }
    const shadergraph::Graph* gptr = graph_loaded ? &graph : nullptr;
    const std::map<std::string, int> base_kw = graph_loaded ? shadergraph::material_keywords(graph, props) : std::map<std::string, int>{};

    std::set<std::string> keys;
    keys.insert(graph_canonical(graph_ref, base_kw));

    std::uint64_t multi_compile_total = 1;
    if (graph_loaded) {
        std::vector<const shadergraph::Keyword*> mc_keywords;
        for (const shadergraph::Keyword& k : graph.keywords) {
            if (k.definition != shadergraph::KeywordDefinition::MultiCompile) continue;
            mc_keywords.push_back(&k);
            const std::uint64_t states = k.kind == shadergraph::KeywordKind::Boolean ? 2u : std::max<std::uint64_t>(1u, k.entries.size());
            if (multi_compile_total > std::numeric_limits<std::uint64_t>::max() / states) multi_compile_total = std::numeric_limits<std::uint64_t>::max();
            else multi_compile_total *= states;
        }
        if (!mc_keywords.empty() && multi_compile_total <= kMaxEnumeratedCombos) {
            std::vector<std::map<std::string, int>> combos{base_kw};
            for (const shadergraph::Keyword* k : mc_keywords) {
                const int n = k->kind == shadergraph::KeywordKind::Boolean ? 2 : static_cast<int>(std::max<std::size_t>(1, k->entries.size()));
                std::vector<std::map<std::string, int>> next;
                next.reserve(combos.size() * static_cast<std::size_t>(n));
                for (const auto& c : combos) {
                    for (int s = 0; s < n; ++s) {
                        std::map<std::string, int> copy = c;
                        copy[k->reference] = s;
                        next.push_back(std::move(copy));
                    }
                }
                combos = std::move(next);
            }
            for (const auto& c : combos) keys.insert(graph_canonical(graph_ref, c));
        }
    }

    for (const std::vector<std::string>& set : census_keywords) {
        std::map<std::string, int> copy = base_kw;
        for (const std::string& tok : set) (void)apply_graph_keyword_token(gptr, tok, copy);
        keys.insert(graph_canonical(graph_ref, copy));
    }

    out.variants = std::max<std::uint64_t>(keys.size(), multi_compile_total);
    out.keys.assign(keys.begin(), keys.end());
    return true;
}

}  // namespace

namespace detail {

bool parse_max_variants_per_material(const core::json::Value* build_settings, std::uint64_t& out, std::string& error) {
    out = 0;
    if (build_settings == nullptr || build_settings->type() != Type::Object) return true;
    const Value* v = build_settings->find("max_variants_per_material");
    if (v == nullptr || v->type() == Type::Null) return true;
    if (v->type() != Type::Int || v->as_int() < 1) {
        error = "build.max_variants_per_material is an integer of 1 or more";
        return false;
    }
    out = static_cast<std::uint64_t>(v->as_int());
    return true;
}

bool parse_census_keyword_sets(const core::json::Value* build_settings, std::vector<std::vector<std::string>>& out, std::string& error) {
    out.clear();
    if (build_settings == nullptr || build_settings->type() != Type::Object) return true;
    const Value* census = build_settings->find("shader_census");
    if (census == nullptr || census->type() != Type::Object) return true;
    const Value* kw = census->find("keywords");
    if (kw == nullptr) return true;
    const char* const what = "build.shader_census keywords is a list of keyword sets, each a list of keyword names (\"!name\" switches one off)";
    if (kw->type() != Type::Array) { error = what; return false; }
    for (const Value& set : kw->as_array()) {
        if (set.type() != Type::Array || set.as_array().empty()) { error = what; return false; }
        std::vector<std::string> names;
        for (const Value& name : set.as_array()) {
            if (name.type() != Type::String || name.as_string().empty() || name.as_string() == "!") { error = what; return false; }
            names.push_back(name.as_string());
        }
        out.push_back(std::move(names));
    }
    return true;
}

bool check_material_variant_limit(const MaterialVariantReport& report, std::string& error) {
    if (report.max_variants_per_material == 0) return true;
    std::string offenders;
    for (const MaterialVariantCount& m : report.materials) {
        if (m.variants <= report.max_variants_per_material) continue;
        if (!offenders.empty()) offenders += ", ";
        offenders += m.material + " (" + m.shader + "): " + std::to_string(m.variants) + " variants";
    }
    if (offenders.empty()) return true;
    error = "material variant limit exceeded (limit " + std::to_string(report.max_variants_per_material) +
            " per material, total " + std::to_string(report.total_variants) + " across " +
            std::to_string(report.materials.size()) + " materials): " + offenders;
    return false;
}

bool account_material_variants(std::string_view project_root, const core::json::Value* build_settings,
                               const std::vector<std::string>& material_rel_paths,
                               MaterialVariantReport& report, std::string& error, bool enforce_limit) {
    const core::ScopedZone zone("material-variants", "build");
    report = {};
    if (!parse_max_variants_per_material(build_settings, report.max_variants_per_material, error)) return false;
    std::vector<std::vector<std::string>> census_keywords;
    if (!parse_census_keyword_sets(build_settings, census_keywords, error)) return false;

    std::vector<std::string> sorted = material_rel_paths;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

    const std::string assets_dir = platform::join(project_root, "assets");
    for (const std::string& rel : sorted) {
        const std::string mat_label = "assets/" + rel;
        const std::string full = platform::join(assets_dir, rel);
        std::string text;
        if (!platform::read_text(full, text)) {
            record_warning(report, mat_label + ": cannot read material file while counting shader variants");
            continue;
        }
        Value v;
        core::json::ParseError pe;
        if (!core::json::parse(text, v, pe) || v.type() != Type::Object) {
            record_warning(report, mat_label + ": cannot parse material JSON while counting shader variants" +
                                       (pe.message.empty() ? std::string() : ": " + pe.message));
            continue;
        }

        MaterialVariantCount entry;
        if (renderer::is_graph_material(v)) {
            (void)count_graph_material(assets_dir, mat_label, v, census_keywords, entry, report);
        } else if (is_plain_material_json(v)) {
            std::string merr;
            if (!count_plain_material(mat_label, v, census_keywords, entry, merr)) {
                record_warning(report, merr);
                continue;
            }
        } else {
            record_warning(report, mat_label + ": unrecognised material format while counting shader variants");
            continue;
        }
        report.total_variants += entry.variants;
        report.materials.push_back(std::move(entry));
    }

    if (enforce_limit && !check_material_variant_limit(report, error)) return false;
    return true;
}

}  // namespace detail

bool inspect_material_variants(std::string_view project_dir, MaterialVariantReport& report, std::string& error, bool enforce_limit) {
    const std::string root = platform::normalize(project_dir);
    scene::Project project;
    if (!project.open(root, error)) return false;
    std::vector<std::string> materials;
    if (!detail::collect_shipped_materials(root, materials, error, false)) return false;
    return detail::account_material_variants(root, project.settings().find("build"), materials, report, error, enforce_limit);
}

}  // namespace jage::build
