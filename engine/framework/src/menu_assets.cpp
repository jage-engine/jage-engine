#include "jage/framework/menu_assets.hpp"

namespace jage::framework {

std::string_view menu_asset(std::string_view path) {
#include "menu_assets.inc"
    return {};
}

bool menu_terms(jage::text::LocalizationManager& language) {
    for (const auto& source : language.sources()) if (source->name == "jage.framework") return true;
    auto source = std::make_shared<jage::text::LocalizationSource>();
    std::string error;
    auto load = [&](std::string_view file, auto& target) {
        jage::core::json::Value data;
        jage::core::json::ParseError problem;
        return jage::core::json::parse(menu_asset(file), data, problem) && target.from_json(data, error);
    };
    if (!load("ui/menus/loc/source.json", *source) ||
        !load("ui/menus/loc/en.json", source->tables["en"]) ||
        !load("ui/menus/loc/de.json", source->tables["de"])) return false;
    language.add_source(std::move(source), -100);
    if (language.current_language().empty()) language.select_initial_language();
    return true;
}

}  // namespace jage::framework
