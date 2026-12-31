// The exporter registry and the defaults of a plain folder build (manual 28, "Exporters").
#include "jage/build/exporter.hpp"

#include <algorithm>
#include <mutex>

#include "exporters/builtin.hpp"
#include "jage/build/build.hpp"
#include "jage/build/app.hpp"
#include "jage/build/storage_checks.hpp"
#include "jage/build/patch.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rhi/device_class.hpp"

namespace jage::build {
namespace {

std::mutex& registry_mutex() { static std::mutex m; return m; }
std::vector<const Exporter*>& registered() { static std::vector<const Exporter*> list; return list; }

}  // namespace

bool ExportJob::check_options(std::string&) { return true; }
std::string ExportJob::runtime_variant() const { return {}; }
bool ExportJob::multi_runtime() const { return false; }
std::vector<std::string> ExportJob::wanted_abis(const core::json::Value*) const { return {}; }
std::span<const ExportRuntime> ExportJob::runtimes() const { return in_.runtimes; }

bool ExportJob::check_runtime(std::string& error) {
    if (platform::exists(platform::join(in_.runtime, "jage-player")) || platform::exists(platform::join(in_.runtime, "jage-player.exe"))) return true;
    error = "the runtime at " + in_.runtime + " has no jage-player; build the target jage_player_runtime";
    return false;
}

bool ExportJob::prepare_shaders(bool, std::string_view, BuildResult&, std::string&) { return true; }
bool ExportJob::open(const core::json::Value&, const AppSettings&, std::string&) { return true; }
std::string ExportJob::layout_folder() const { return {}; }
bool ExportJob::earlier_in_layout() const { return false; }

bool ExportJob::runtime_file(std::string_view rel, LayoutFile& f) const {
    f.path = std::string(rel);
    f.executable = rel == "jage-player" || rel == "jage-player.exe";
    return true;
}

bool ExportJob::runtime_file_for(std::size_t runtime_index, std::string_view rel, LayoutFile& f) const {
    return runtime_index == 0 && runtime_file(rel, f);
}

bool ExportJob::finish_runtime(std::vector<LayoutFile>&, BuildResult&, std::string&) { return true; }
bool ExportJob::is_player(const LayoutFile& f) const { return f.executable; }

std::string runtime_source(std::string_view runtime_dir, std::string_view file, bool framework) {
    if (framework) {
        std::string variant = platform::join(platform::join(runtime_dir, "framework"), file);
        if (platform::exists(variant)) return variant;
    }
    return platform::join(runtime_dir, file);
}

LayoutFile screensaver_marker() {
    LayoutFile f;
    f.path = std::string(kScreensaverMarker);
    f.cls = "meta";
    const std::string_view text = "{\"screensaver\": true}\n";
    f.bytes.assign(text.begin(), text.end());
    return f;
}
std::string ExportJob::module_folder() const { return "modules"; }
bool ExportJob::check_module(std::string_view, std::string&) const { return true; }

bool ExportJob::module_folder_for(const std::string& file, std::string& folder, std::string& error) const {
    if (!check_module(platform::file_name(file), error)) return false;
    folder = module_folder();
    return true;
}

bool ExportJob::check_modules(std::span<const std::string> listed_modules, std::size_t& census_module_count, std::string& error) const {
    (void)error;
    census_module_count = listed_modules.size();
    return true;
}

std::vector<NativeBuildTarget> ExportJob::native_targets() const {
    return {NativeBuildTarget{{}, in_.runtime, native_game_file(), {}}};
}
bool ExportJob::add_code(std::vector<LayoutFile>&, const std::function<bool(const std::string&, const std::string&)>&, std::string&) { return true; }
std::string ExportJob::native_sdk() const { return {}; }
bool ExportJob::add_native_game(LayoutFile&, std::string&) { return true; }
bool ExportJob::add_native_pack_files(const NativeBuildTarget&, std::span<const std::string>, std::string&) { return true; }
std::string ExportJob::native_game_file() const { return exporter_ != nullptr ? exporter_->native_game_file() : std::string(); }
std::optional<std::string> ExportJob::native_library_key() const {
    const core::json::Value* aot = in_.runtime_json != nullptr ? in_.runtime_json->find("aot") : nullptr;
    const core::json::Value* rid = aot != nullptr && aot->type() == core::json::Type::Object ? aot->find("rid") : nullptr;
    return rid != nullptr && rid->type() == core::json::Type::String ? rid->as_string() : std::string();
}
std::string ExportJob::native_library_folder() const { return {}; }
std::string ExportJob::native_library_place() const { return "beside the player"; }
bool ExportJob::add_native_library(LayoutFile&, std::string&) { return true; }
const StageLibraries* ExportJob::stage_libraries() { return nullptr; }
bool ExportJob::finish_shaders(std::string_view, BuildResult&, std::string&) { return true; }
bool ExportJob::meta_files(std::vector<LayoutFile>&, std::string&) { return true; }
std::vector<std::string> ExportJob::notice_features() const { return {}; }
void ExportJob::owned(std::set<std::string>&) const {}
bool ExportJob::reserved(std::string_view) const { return false; }
bool ExportJob::keep(std::string_view) const { return false; }
bool ExportJob::earlier_own(std::string_view, bool) const { return false; }
bool ExportJob::finish_layout(BuildResult&, const WriteChanged&, std::string&) { return true; }
bool ExportJob::prepare_seal(bool, bool, const std::vector<LayoutFile>&, const BuildResult&, std::string&) { return true; }
bool ExportJob::seal(bool, bool, BuildResult&, std::string&, std::string&) { return true; }
bool ExportJob::package(BuildResult&, std::string&, std::string&) { return true; }
bool ExportJob::validate_package(const core::json::Value&, const AppSettings&, const BuildResult&, std::string&) const { return true; }

bool Exporter::server() const { return true; }
std::span<const ExporterOption> Exporter::options() const { return {}; }
RefusedOptions Exporter::refused() const { return {}; }
CensusTraits Exporter::census(std::string_view host) const {
    CensusTraits t;
    if (host != name()) t.refused = "are compiled by a census on " + std::string(name()) + ": build it there";
    return t;
}
bool Exporter::host_notices() const { return family() == "desktop"; }
std::string Exporter::csharp_refused(std::string_view host) const {
    return host == name() ? std::string() : "NativeAOT does not compile between operating systems: build it on " + std::string(display_name());
}
std::string Exporter::csharp_lacks(std::string_view) const { return {}; }
bool ships_il_client(const Exporter& exporter) { return exporter.family() == "desktop" && exporter.server(); }
std::string native_client_refused(const Exporter& exporter, std::string_view host) {
    std::string why = exporter.csharp_refused(host);
    if (!why.empty() && ships_il_client(exporter)) why += ", or make a test build here with --development --coreclr, which ships the C# as IL";
    return why;
}
bool Exporter::csharp_from_engine() const { return false; }
std::string_view Exporter::library_extension() const { return ".so"; }
std::string_view Exporter::symbols_extension() const { return ".so.dbg"; }
std::string Exporter::native_game_file() const { return "game/JageGame" + std::string(library_extension()); }
bool Exporter::native_target(const NativeGame&, const core::json::Value&, NativeTarget&, std::string&) const { return true; }
Store Exporter::default_store() const { return Store::steam(); }
StoragePolicy Exporter::storage_policy() const { return StoragePolicy{}; }
bool Exporter::verifies(std::string_view) const { return false; }
bool Exporter::verify(std::string_view path, std::string_view, VerifyReport&, std::string& error) const {
    error = std::string(path) + " is no package of " + std::string(name());
    return false;
}
bool Exporter::check_settings(const AppSettings&, std::string&) const { return true; }
std::string Exporter::derived_setting(std::string_view, const AppSettings&) const { return {}; }
std::string Exporter::earlier_layout(std::string_view, const platform::FileInfo&) const { return {}; }
bool Exporter::earlier_packaging(std::string_view, std::string_view, std::string_view) const { return false; }
bool Exporter::check_rebase(std::string_view, std::string&) const { return true; }
bool Exporter::rebased(std::string_view, std::string_view, bool, std::vector<std::string>&, std::string&) const { return true; }
std::vector<HostTool> Exporter::host_tools(const core::json::Value&) const { return {}; }
bool Exporter::probe_host(const core::json::Value&, std::vector<core::Finding>&) const { return false; }
bool Exporter::launches(const BuildOptions&) const { return false; }
bool Exporter::launch(const BuildOptions&, const BuildResult&, bool, core::json::Object&, int& exit_code, std::string& error) const {
    exit_code = 1;
    error = "a " + std::string(display_name()) + " build installs and starts nothing";
    return false;
}
std::unique_ptr<ExportJob> Exporter::make_job() const { return std::make_unique<ExportJob>(); }

std::unique_ptr<ExportJob> Exporter::start(const ExportInput& input) const {
    std::unique_ptr<ExportJob> job = make_job();
    job->in_ = input;
    job->exporter_ = this;
    return job;
}

std::vector<const Exporter*> exporters() {
    std::vector<const Exporter*> out(detail::builtin_exporters().begin(), detail::builtin_exporters().end());
    const std::lock_guard<std::mutex> lock(registry_mutex());
    std::vector<const Exporter*> more = registered();
    std::sort(more.begin(), more.end(), [](const Exporter* a, const Exporter* b) { return a->name() < b->name(); });
    out.insert(out.end(), more.begin(), more.end());
    return out;
}

const Exporter* find_exporter(std::string_view name) {
    for (const Exporter* e : exporters()) if (e->name() == name) return e;
    return nullptr;
}

std::string plain_lamp_targets(const Exporter& exporter, const core::json::Value& project_settings) {
    std::vector<std::string_view> names;
    const CensusTraits traits = exporter.census(host_platform());
    if (traits.target == "wgsl") names.push_back("WebGPU");
    if (traits.gles_fallback) names.push_back("WebGL");
    rhi::GraphicsPacks packs;
    if (std::string error; traits.graphics_packs && rhi::read_graphics_packs(project_settings, packs, error) && packs.gles) names.push_back("OpenGL ES");
    std::string out;
    for (const std::string_view n : names) out += (out.empty() ? "" : ", ") + std::string(n);
    return out;
}

bool register_exporter(const Exporter& exporter) {
    if (find_exporter(exporter.name()) != nullptr) return false;
    const std::lock_guard<std::mutex> lock(registry_mutex());
    registered().push_back(&exporter);
    return true;
}

void unregister_exporter(std::string_view name) {
    const std::lock_guard<std::mutex> lock(registry_mutex());
    std::erase_if(registered(), [&](const Exporter* e) { return e->name() == name; });
}

ExporterRegistration::ExporterRegistration(const Exporter& exporter) noexcept { (void)register_exporter(exporter); }

std::string exporter_names(std::string_view last_join) {
    const std::vector<const Exporter*> list = exporters();
    std::string out;
    for (std::size_t i = 0; i < list.size(); ++i) out += (i == 0 ? "" : i + 1 == list.size() ? std::string(last_join) : ", ") + std::string(list[i]->name());
    return out;
}

std::string exporter_usage() {
    std::string out = "platforms, each with the options of its builds:\n";
    for (const Exporter* e : exporters()) {
        out += "  " + std::string(e->name()) + " (" + std::string(e->display_name()) + ")";
        for (const ExporterOption& o : e->options()) out += " [--" + std::string(o.name) + (o.value.empty() ? std::string() : " <" + std::string(o.value) + ">") + "]";
        out += "\n";
    }
    return out;
}

}  // namespace jage::build
