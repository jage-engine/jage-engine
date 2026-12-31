#include "runtime_files.hpp"

#include <algorithm>

#include "package_internal.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"
#include "jage/ui/text_layout.hpp"

#ifndef JAGE_ENGINE_ONLY_FONTS
#define JAGE_ENGINE_ONLY_FONTS ""
#endif

namespace jage::build::detail {

bool from_engine(const std::string& dir, const core::json::Value& runtime_json, std::string_view folder) {
    const core::json::Value* list = runtime_json.find("engine_files");
    if (list == nullptr || list->type() != core::json::Type::Array || platform::is_directory(platform::join(dir, folder))) return false;
    return std::ranges::any_of(list->as_array(), [&](const core::json::Value& v) { return v.type() == core::json::Type::String && v.as_string() == folder; });
}

bool add_engine_fonts(std::vector<std::pair<std::string, std::string>>& files, std::string& error) {
    const std::string library = ui::engine_font_directory();
    std::vector<platform::FileInfo> entries;
    if (library.empty()) return true;
    if (!platform::list_if_there(library, entries)) { error = "cannot read the folder " + library + " to its end"; return false; }
    std::ranges::sort(entries, {}, &platform::FileInfo::name);
    constexpr std::string_view editor_only = "," JAGE_ENGINE_ONLY_FONTS ",";
    for (const platform::FileInfo& e : entries)
        if (!e.directory && !e.name.starts_with(".") && editor_only.find("," + e.name + ",") == std::string_view::npos) files.emplace_back("fonts/" + e.name, platform::join(library, e.name));
    return true;
}

bool add_engine_dotnet(std::vector<std::pair<std::string, std::string>>& files, std::string& error) {
    scripting::Toolchain tc;
    if (!scripting::need_toolchain(tc, error)) return false;
    // the pinned runtime where the SDK holds it, else the one a later SDK of this machine brings
    const std::string runtimes = platform::join(tc.dotnet_home, "shared/Microsoft.NETCore.App");
    std::string version = tc.runtime_version;
    if (!platform::is_directory(platform::join(runtimes, version))) {
        scripting::MachineSdk sdk;
        const std::string roots[] = {tc.dotnet_home};
        if (!scripting::find_machine_sdk(roots, tc.pinned_sdk, tc.runtime_version, sdk) || sdk.runtime.empty()) { error = "the .NET SDK at " + tc.dotnet_home + " holds no runtime " + tc.runtime_version; return false; }
        version = sdk.runtime;
    }
    for (const std::string& folder : {"host/fxr/" + version, "shared/Microsoft.NETCore.App/" + version}) {
        std::vector<std::string> rels;
        const std::string from = platform::join(tc.dotnet_home, folder);
        if (!platform::is_directory(from) || !walk_files(from, false, rels, error)) { if (error.empty()) error = "the .NET SDK at " + tc.dotnet_home + " has no " + folder; return false; }
        for (const std::string& rel : rels) files.emplace_back("dotnet/" + folder + "/" + rel, platform::join(from, rel));
    }
    return true;
}

bool add_engine_native_pack(const core::json::Value& runtime_json, std::vector<std::pair<std::string, std::string>>& files, std::string& error) {
    scripting::Toolchain tc;
    if (!scripting::need_toolchain(tc, error)) return false;
    const core::json::Value* aot = runtime_json.find("aot");
    const auto text = [&](std::string_view name) { const core::json::Value* v = aot != nullptr ? aot->find(name) : nullptr; return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string(); };
    const std::string pack = "microsoft.netcore.app.runtime.nativeaot." + text("rid") + "." + text("runtime_version") + ".nupkg";
    const std::string file = platform::join(tc.root, "share/jage/nuget/" + pack);
    std::string why;
    if (!platform::exists(file) && !(core::fetch_engine_part(kPartAot, why) && platform::exists(file))) {
        error = !why.empty() ? why : "this engine has no " + pack + " in share/jage/nuget, with which other systems compile a game for this one: pack the runtime of an installed engine";
        return false;
    }
    files.emplace_back("nuget/" + pack, file);
    return true;
}

}  // namespace jage::build::detail
