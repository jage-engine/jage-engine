#include "jage/framework/evidence.hpp"

#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/framework/accessibility.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/framework/menu_stack.hpp"
#include "jage/framework/standard_settings.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/text/localization.hpp"

namespace jage::framework {
namespace {

using namespace jage::ui;

std::string sanitize_file_part(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || ch == '-' || ch == '_') {
            out.push_back(ch);
        } else {
            out.push_back('-');
        }
    }
    return out.empty() ? std::string("item") : out;
}

std::string product_name_for(std::string_view project_dir) {
    std::string text;
    if (jage::platform::read_text(jage::platform::join(project_dir, "project.json"), text)) {
        jage::core::json::Value root;
        jage::core::json::ParseError err;
        if (jage::core::json::parse(text, root, err) && root.type() == jage::core::json::Type::Object) {
            if (const auto* s = root.find("settings"); s && s->type() == jage::core::json::Type::Object) {
                if (const auto* pl = s->find("player"); pl && pl->type() == jage::core::json::Type::Object) {
                    if (const auto* pn = pl->find("product_name");
                        pn && pn->type() == jage::core::json::Type::String && !pn->as_string().empty() &&
                        pn->as_string() != "__NAME__") {
                        return pn->as_string();
                    }
                }
            }
            if (const auto* n = root.find("name");
                n && n->type() == jage::core::json::Type::String && !n->as_string().empty() &&
                n->as_string() != "__NAME__") {
                return n->as_string();
            }
        }
    }
    const std::string norm = jage::platform::normalize(project_dir);
    const std::size_t slash = norm.find_last_of("/\\");
    return slash == std::string::npos ? norm : norm.substr(slash + 1);
}

std::string map_reader_role(std::string_view role) {
    if (role == "heading") return "header";
    if (role == "text" || role == "notice" || role == "document") return "static-text";
    if (role == "field" || role == "binding") return "text-field";
    if (role == "tab") return "tab-button";
    if (role == "choice") return "dropdown";
    if (role == "button" || role == "toggle" || role == "slider" || role == "dropdown" || role == "image") {
        return std::string(role);
    }
    return "none";
}

void merge_framework_reader_tree(Document& doc, const Settings& settings, EvidenceScreen& screen) {
    if (screen.nodes.empty()) return;
    std::unordered_map<std::string, const EvidenceNode*> focus_map;
    for (const EvidenceNode& n : screen.nodes) focus_map.emplace(n.id, &n);

    const std::vector<ReaderNode> raw = reader_tree(doc, &settings);
    EvidenceScreenReader sr;
    sr.present = true;
    sr.title = screen.screen_reader.present && !screen.screen_reader.title.empty() ? screen.screen_reader.title : screen.id;
    for (const ReaderNode& rn : raw) {
        const auto it = focus_map.find(rn.id);
        const bool focusable = it != focus_map.end();
        const std::string mapped = map_reader_role(rn.role);
        if (mapped == "none") continue;
        if (rn.name.empty()) continue;
        if (focusable && it->second->label.empty()) {
            const Element* el = doc.find(rn.id);
            const bool bound_setting = el != nullptr && settings.find(el->attribute("data-jage-setting")) != nullptr;
            const bool has_alt = el != nullptr && !el->attribute("alt").empty();
            if (!bound_setting && !has_alt && el != nullptr && rn.name == el->name()) continue;
        }
        EvidenceScreenReaderNode node;
        if (focusable) node.id = rn.id;
        node.role = mapped;
        node.label = rn.name;
        node.value = rn.value;
        node.hint = rn.hint;
        node.focusable = focusable;
        if (rn.disabled) node.state.emplace_back("disabled");
        if (focusable) {
            node.actions.emplace_back("activate");
            if (node.role == "slider") {
                node.actions.emplace_back("increment");
                node.actions.emplace_back("decrement");
            }
        }
        sr.nodes.push_back(std::move(node));
    }
    sr.present = !sr.nodes.empty();
    screen.screen_reader = std::move(sr);
}

EvidenceFeedback feedback_for_screen(const ScreenDesc& desc) {
    EvidenceFeedback fb;
    fb.declared = true;
    auto resolve = [&](std::string_view key, std::string_view fallback) -> std::optional<std::string> {
        if (const auto it = desc.sounds.find(key); it != desc.sounds.end()) {
            if (it->second.empty() || it->second == "none") return std::nullopt;
            return it->second;
        }
        return std::string(fallback);
    };
    fb.navigate = resolve("move", "jage.ui.move");
    fb.confirm = resolve("confirm", "jage.ui.confirm");
    fb.back = resolve("back", "jage.ui.back");
    fb.error = resolve("error", "jage.ui.error");
    const auto hap = desc.sounds.find("haptics");
    fb.haptics = hap != desc.sounds.end() && !hap->second.empty() && hap->second != "none" && hap->second != "false";
    return fb;
}

std::string screen_kind_for(const ScreenDesc& desc) {
    if (desc.id == "pause") return "pause";
    if (desc.id == "settings" || desc.id == "options") return "settings";
    if (desc.id.find("confirm") != std::string::npos) return "confirm-dialog";
    if (desc.id == "dialog" || desc.id == "jage.dialog") return "dialog";
    return "menu";
}

bool raster_available() {
    for (const jage::rhi::Backend b : jage::rhi::available_backends()) {
        if (b != jage::rhi::Backend::Null) return true;
    }
    return false;
}

std::string pick_longest(const jage::text::LocalizationManager& lang, const std::vector<std::string>& locales,
                         std::string_view fallback) {
    if (locales.empty()) return std::string(fallback);
    std::string best = locales.front();
    std::size_t best_len = 0;
    for (const std::string& code : locales) {
        std::size_t total = 0;
        for (const auto& src : lang.sources()) {
            if (const jage::text::LanguageTable* tbl = src->table(code)) {
                for (const auto& [k, entry] : tbl->entries()) total += entry.value.size();
            }
        }
        if (total > best_len || (total == best_len && code != fallback && best == fallback)) {
            best_len = total;
            best = code;
        }
    }
    return best;
}

struct EvidenceHookRegistrar {
    EvidenceHookRegistrar() noexcept {
        jage::ui::register_project_evidence_hook(&export_framework_evidence);
    }
};
const EvidenceHookRegistrar g_evidence_hook_registrar{};

}  // namespace

bool export_framework_evidence(std::string_view project_dir, const EvidenceExportOptions& opt,
                               EvidenceManifest& out_manifest, EvidenceExportSummary& out_summary,
                               std::string& error) {
    const std::string assets_dir = jage::platform::join(project_dir, "assets");
    const std::string menu_json_path = jage::platform::join(assets_dir, menu_manifest_path);
    if (!jage::platform::exists(menu_json_path)) return false;

    JAGE_PROFILE_ZONE("framework.evidence", "framework");
    const jage::platform::ResolvedRoot assets_root(assets_dir);
    auto read = [&](std::string_view path, std::string& out) {
        std::string full, err;
        return assets_root.inside(path, full, err) && jage::platform::read_text(full, out);
    };

    std::string manifest_text;
    MenuManifest menus;
    if (!read(menu_manifest_path, manifest_text) || !read_manifest(manifest_text, menus, error)) {
        if (error.empty()) error = "cannot read ui/menus/menus.json";
        return false;
    }

    std::shared_ptr<FontSet> fonts;
    if (!load_evidence_fonts(opt, fonts, error)) return false;

    auto language = std::make_shared<jage::text::LocalizationManager>();
    std::vector<std::string> discovered_locales;
    const std::string loc_folder = jage::platform::join(project_dir, "localization");
    auto add_source = [&](const std::string& path) {
        if (!jage::platform::exists(jage::platform::join(path, "source.json"))) return true;
        auto source = std::make_shared<jage::text::LocalizationSource>();
        if (!source->load(path, error)) return false;
        for (const jage::text::LanguageDefinition& lang_def : source->languages) {
            if (std::find(discovered_locales.begin(), discovered_locales.end(), lang_def.code) == discovered_locales.end()) {
                discovered_locales.push_back(lang_def.code);
            }
        }
        language->add_source(std::move(source));
        return true;
    };
    if (!add_source(loc_folder)) return false;
    std::vector<jage::platform::FileInfo> files;
    if (jage::platform::list_directory(loc_folder, files)) {
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        for (const jage::platform::FileInfo& info : files) {
            if (info.directory && !info.link && !add_source(jage::platform::join(loc_folder, info.name))) return false;
        }
    }
    if (!menu_terms(*language)) {
        error = "cannot load built-in framework localization terms";
        return false;
    }
    if (discovered_locales.empty()) discovered_locales = {"en", "de"};

    Settings settings;
    StandardOptions sopts;
    if (jage::platform::exists(jage::platform::join(project_dir, "project.json"))) {
        sopts.project = std::string(project_dir);
    }
    sopts.offline = true;
    sopts.languages = language.get();
    StandardSettings standard(std::move(sopts));
    std::string settings_json;
    const bool has_settings = read("settings/settings.json", settings_json);
    if (has_settings && settings_json.starts_with("\xef\xbb\xbf")) settings_json.erase(0, 3);
    std::string settings_error;
    if (!standard.install(settings, has_settings ? std::string_view(settings_json) : std::string_view("{}"), settings_error)) {
        error = "cannot install framework settings for evidence: " +
                (settings_error.empty() ? std::string("invalid settings/settings.json") : settings_error);
        return false;
    }

    out_manifest = EvidenceManifest{};
    out_manifest.product = !opt.product.empty() ? opt.product : product_name_for(project_dir);
    out_manifest.generator_command = opt.generator_command;
    out_manifest.captured_at = opt.captured_at;
    out_manifest.targets = opt.targets.empty() ? std::vector<std::string>{"pc"} : opt.targets;
    out_manifest.reference_resolution = opt.reference_resolution;
    out_manifest.default_locale = !opt.default_locale.empty()
                                      ? opt.default_locale
                                      : (std::find(discovered_locales.begin(), discovered_locales.end(), "en") != discovered_locales.end()
                                             ? std::string("en")
                                             : discovered_locales.front());
    out_manifest.longest_locale = !opt.longest_locale.empty()
                                      ? opt.longest_locale
                                      : pick_longest(*language, discovered_locales, out_manifest.default_locale);

    if (!opt.options.empty()) {
        out_manifest.options = opt.options;
    } else {
        auto add_opt = [&](std::string_view id) {
            if (std::find(out_manifest.options.begin(), out_manifest.options.end(), id) == out_manifest.options.end()) {
                out_manifest.options.emplace_back(id);
            }
        };
        bool has_bus_volume = false;
        bool has_binding = false;
        for (const Setting* row : settings.rows(true)) {
            if (row == nullptr) continue;
            if (row->desc.key.starts_with("audio.volume.")) has_bus_volume = true;
            if (row->desc.kind == SettingKind::Binding) has_binding = true;
        }
        if (has_binding) add_opt("remapping");
        if (settings.find("accessibility.text_size") != nullptr) add_opt("text-size");
        if (settings.find("accessibility.contrast") != nullptr || settings.find("accessibility.focus") != nullptr) {
            add_opt("colorblind");
        }
        if (settings.find("accessibility.focus") != nullptr) add_opt("focus-marker");
        if (settings.find("accessibility.contrast") != nullptr) add_opt("contrast-levels");
        if (settings.find("accessibility.reduced_motion") != nullptr) add_opt("reduce-motion");
        if (settings.find("subtitles.enabled") != nullptr) add_opt("subtitles");
        if (settings.find("subtitles.size") != nullptr || settings.find("subtitles.opacity") != nullptr) {
            add_opt("subtitle-options");
        }
        if (has_bus_volume) add_opt("volume-per-bus");
        if (settings.find("audio.mono") != nullptr) add_opt("mono-audio");
        if (settings.find("controls.vibration") != nullptr) add_opt("haptics-toggle");
    }
    out_manifest.options_not_applicable = opt.options_na;

    std::unique_ptr<jage::rhi::Device> dev;
    if (opt.write_captures && raster_available()) {
        jage::rhi::DeviceDesc dd;
        dd.name = "jage-ui-evidence";
        dev = jage::rhi::create_device(dd);
    }
    std::string backend_used = "none";

    std::vector<std::string> capture_locales = {out_manifest.default_locale};
    if (out_manifest.longest_locale != out_manifest.default_locale) {
        capture_locales.push_back(out_manifest.longest_locale);
    }
    const auto& res_list = opt.resolutions.empty()
                               ? std::vector<EvidenceResolution>{{opt.reference_resolution.width, opt.reference_resolution.height}}
                               : opt.resolutions;

    auto capture_screen = [&](Document& doc, Painter& painter, const std::string& screen_id) -> bool {
        if (!opt.write_captures) return true;
        const std::string safe_scr = sanitize_file_part(screen_id);
        for (const EvidenceResolution res : res_list) {
            const std::string rstr = format_resolution(res);
            for (const std::string& loc : capture_locales) {
                (void)language->set_language(loc);
                doc.set_media_locale(loc);
                doc.pull_localization();
                const std::string rel = "shots/" + safe_scr + "_" + rstr + "_" + sanitize_file_part(loc) + ".png";
                const std::string full = jage::platform::join(opt.out_dir, rel);
                if (!capture_evidence_png(dev.get(), doc, painter, res.width, res.height,
                                          Color::rgba(0.06f, 0.08f, 0.12f, 1.0f), full, backend_used, error)) {
                    return false;
                }
                out_manifest.screenshots.push_back(EvidenceScreenshot{rel, screen_id, rstr, loc, {}, {}});
            }
        }
        return true;
    };

    for (const ScreenDesc& desc : menus.screens) {
        Document doc;
        doc.set_localization(language);
        (void)language->set_language(out_manifest.default_locale);
        doc.set_media_locale(out_manifest.default_locale);
        if (!load_screen(desc, menus.theme, read, doc, error)) return false;
        for (const std::string& extra : opt.extra_styles) {
            std::string css;
            if (!jage::platform::read_text(extra, css)) {
                error = "cannot read stylesheet " + extra;
                return false;
            }
            (void)doc.add_stylesheet(css, extra);
        }

        Painter painter(fonts);
        doc.set_measure(painter.measure());
        doc.set_size(static_cast<float>(opt.reference_resolution.width), static_cast<float>(opt.reference_resolution.height));
        doc.pull_localization();
        (void)doc.update(0.0f);

        ScreenExtractOptions sopt;
        sopt.screen_id = desc.id;
        sopt.screen_kind = screen_kind_for(desc);
        sopt.initial_focus = desc.default_focus;
        if (desc.back == BackBehaviour::Ignore) {
            sopt.cancel.action = "none";
            sopt.cancel.reason = "top-level start screen ignores back";
        } else {
            sopt.cancel.action = "close";
        }
        sopt.feedback = feedback_for_screen(desc);
        sopt.capture_resolution = EvidenceResolution{opt.reference_resolution.width, opt.reference_resolution.height};
        sopt.scene_samples = opt.scene_samples;
        sopt.include_screen_reader = true;

        EvidenceScreen scr;
        extract_screen_evidence(doc, *fonts, sopt, scr, out_manifest.text, out_manifest.contrast);
        merge_framework_reader_tree(doc, settings, scr);
        out_manifest.screens.push_back(std::move(scr));

        if (!capture_screen(doc, painter, desc.id)) return false;
    }

    (void)jage::platform::create_directories(opt.out_dir);
    const std::string manifest_path = jage::platform::join(opt.out_dir, "manifest.json");
    if (!jage::platform::write_text(manifest_path, serialize_evidence_json(out_manifest))) {
        error = "cannot write " + manifest_path;
        return false;
    }
    out_summary = summarize_evidence(out_manifest, manifest_path, backend_used);
    return true;
}

}  // namespace jage::framework
