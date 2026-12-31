// The sections of a project's settings with one reader that its hosts share: what each is and which hosts leave it (manual 11, "Project settings in every host").
#include "jage/scene/project_loader.hpp"

namespace jage::player {
namespace {
using scene::ProjectHost;

constexpr std::uint8_t kEditorAndPlayers = scene::kDrawingHosts | static_cast<std::uint8_t>(ProjectHost::Server);

constexpr std::string_view kPlayer[] = {"player"};
JAGE_PROJECT_LOADER("player", kPlayer, scene::kPlayerHosts, "the player host's window, pacing and code (read_settings) and the packager's product data; the editor's Game View has its own size and rate, a script test no window",
                    nullptr, nullptr);
constexpr std::string_view kQuality[] = {"quality", "renderer"};
JAGE_PROJECT_LOADER("quality", kQuality, scene::kDrawingHosts, "renderer::resolve_quality_tier and renderer::render_settings; a server and a script test draw nothing", nullptr, nullptr);
constexpr std::string_view kParticles[] = {"vfx", "time.maximum_particle_step_s"};
JAGE_PROJECT_LOADER("vfx", kParticles, scene::kDrawingHosts, "Host::apply_vfx_budget at every tier change; a server and a script test have no frame to budget", nullptr, nullptr);
constexpr std::string_view kSprites[] = {"sprites", "render_layers"};
JAGE_PROJECT_LOADER("sprites", kSprites, scene::kDrawingHosts, "renderer::sorting_layers and the layer names of the editor; a server and a script test draw nothing", nullptr, nullptr);
constexpr std::string_view kSplash[] = {"splash"};
JAGE_PROJECT_LOADER("splash", kSplash, static_cast<std::uint8_t>(ProjectHost::Play) | static_cast<std::uint8_t>(ProjectHost::Built), "splash::settings_from_project; only a client's start shows one", nullptr, nullptr);
constexpr std::string_view kStreaming[] = {"streaming"};
JAGE_PROJECT_LOADER("streaming", kStreaming, kEditorAndPlayers, "client_settings of the player host, which the editor's Game View is too; a script test streams no world", nullptr, nullptr);
constexpr std::string_view kLoading[] = {"loading"};
JAGE_PROJECT_LOADER("loading", kLoading, scene::kDrawingHosts, "the player host at the start of its renderer, which the editor's Game View is too; a server and a script test draw nothing", nullptr, nullptr);
constexpr std::string_view kFramework[] = {"framework", "achievements"};
JAGE_PROJECT_LOADER("framework", kFramework, scene::kPlayerHosts, "the packager puts the menus in, framework code reads them; the editor plays the scene that is open", nullptr, nullptr);
constexpr std::string_view kTelemetry[] = {"telemetry"};
JAGE_PROJECT_LOADER("telemetry", kTelemetry, scene::kPlayerHosts, "framework's privacy service, after the player's consent; the editor and a script test send nothing", nullptr, nullptr);
constexpr std::string_view kBuild[] = {"build", "cache"};
JAGE_PROJECT_LOADER("build", kBuild, 0, "the packager and the derivation cache read them, no run of the project does", nullptr, nullptr);
constexpr std::string_view kStorage[] = {"storage"};
JAGE_PROJECT_LOADER("storage", kStorage, 0, "the packager checks them and writes the Apple ones into the bundle's Info.plist, where the platform reads them; no run of the project does", nullptr, nullptr);

}  // namespace
}  // namespace jage::player
