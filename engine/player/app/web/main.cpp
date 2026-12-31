#include <emscripten/console.h>
#include <emscripten/em_asm.h>
#include <emscripten/emscripten.h>

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>

#include "../../src/pipeline_identity.hpp"
#include "jage/build/build.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/version.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/web.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/player.hpp"
#include "jage/rhi/webgpu.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/shaders/compiler.hpp"

#ifdef JAGE_WEB_GAME
extern "C" std::int32_t JAGE_WEB_ENTRY(const JageApi*, JageSim*, std::uint32_t);
extern "C" void JAGE_WEB_EXIT();
#endif

namespace {

using namespace jage;

void console(const core::Diagnostic& d, void*) {
    if (d.severity < core::Severity::Info) return;
    const std::string text = std::string(d.subsystem) + ": " + std::string(d.message);
    if (d.severity >= core::Severity::Error) emscripten_console_error(text.c_str());
    else if (d.severity == core::Severity::Warning) emscripten_console_warn(text.c_str());
    else emscripten_console_log(text.c_str());
}

struct Page {
    build::Content content;
    player::Options options;
    std::unique_ptr<player::Host> host;
    bool presented = false;

    bool open(std::string& error) {
        build::GameSetup game;
        if (!content.open_game("/game", build::trusted_manifest_key(), "/persistent/installs", game, error)) return false;
        content.mount(game.project);
        content.set_failure_handler([](const std::string& reason) {
            core::emit(core::Severity::Fatal, "player", reason);
            emscripten_force_exit(3);
        });
        platform::set_loose_data_path("/game");
        (void)platform::set_env("JAGE_FONT_LIBRARY", "/game/fonts");
        shaders::set_engine_library_path("/game/shaders");
        (void)platform::set_env("JAGE_SHADER_DEPENDENCIES", "/game/shader-dependencies");
        shaders::set_project_root(game.project);
        shaders::set_precompiled_directory(platform::join(game.project, "cache/shaders"));
        core::set_game_identity({game.build, game.content, game.code_id()});
        (void)scripting::set_running_code(game.code, "this build's game code");
        scripting::set_package_closure(game.packages);
        options.project = game.project;
        options.manifest = "/game/manifest.json";
        options.profile = game.profile;
        options.family = game.family;
        options.development = game.development;
        options.built_stencil = game.stencil;
        options.built_flipped_materials = game.flipped_materials;
        options.shader_pack_key = player::detail::shader_pack_key(content.manifest(), build::kShaderPack);
        options.gles_pack_key = player::detail::shader_pack_key(content.manifest(), build::kShaderPackGles);
        if (const auto* version = content.manifest().find("identity")->find("version")) options.project_version = version->as_string();
        options.splash = player::SplashMode::Off;
        options.pipelined = false;
        options.prewarm = false;
#ifdef JAGE_WEB_GAME
        options.static_name = JAGE_WEB_GAME;
        options.static_entry = &JAGE_WEB_ENTRY;
        options.static_exit = &JAGE_WEB_EXIT;
#endif
        core::emit(core::Severity::Info, "player", content.identity() + " game " + options.static_name);
        return true;
    }

    bool frame() {
        if (!host) {
            if (options.backend == "webgpu") {
                const auto state = rhi::webgpu::device_state();
                if (state == rhi::webgpu::Start::Failed) return finish(3, rhi::webgpu::device_failure());
                if (state != rhi::webgpu::Start::Ready) return true;
            }
            jobs::start();
            host = std::make_unique<player::Host>(options);
            std::string error;
            if (!host->start(error)) return finish(3, error);
        }
        const bool more = host->frame();
        const auto& report = host->report();
        if (!report.failure.empty()) return finish(3, report.failure);
        if (!report.device_lost.empty()) return finish(3, report.device_lost);
        if (!presented && report.frames != 0) {
            presented = true;
            std::uint32_t width = 0, height = 0;
            if (!options.headless) platform::framebuffer_size(host->window(), width, height);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdollar-in-identifier-extension"
            MAIN_THREAD_EM_ASM({ Module['jagePresented']($0, $1); }, width, height);
        }
        if (!more && options.headless) {
            const bool linked = std::ranges::find(report.units, options.static_name) != report.units.end();
            const auto hash = std::to_string(report.world_hash);
            MAIN_THREAD_EM_ASM({
                Module['jageResult'](UTF8ToString($0), $1, $2, $3, UTF8ToString($4));
            }, linked ? options.static_name.c_str() : "", static_cast<unsigned>(report.frames), static_cast<unsigned>(report.steps),
               static_cast<unsigned>(report.entities), hash.c_str());
        }
#pragma clang diagnostic pop
        if (!more) return finish(report.exit_code, {});
        return true;
    }

    bool finish(int code, std::string reason) {
        if (!reason.empty()) core::emit(core::Severity::Error, "player", reason);
        host.reset();
        if (jobs::started()) jobs::stop();
        if (!platform::web::flush_persistent(2.0))
            core::emit(core::Severity::Warning, "player", "Could not save persistent data before exit");
        emscripten_force_exit(code);
        return false;
    }
};

Page page;

}  // namespace

int main(int argc, char** argv) {
    core::set_diagnostic_sink(&console, nullptr);
    std::string error;
    if (!page.open(error)) { core::emit(core::Severity::Error, "player", error); return 3; }
    const std::string_view backend = argc == 2 ? std::string_view(argv[1]) : std::string_view{};
    if (backend == "headless") {
        if (!page.options.development) {
            core::emit(core::Severity::Error, "player", "a headless browser run needs a development build");
            return 3;
        }
        page.options.headless = true;
        page.options.audio_device = "none";
        page.options.frames = 600;
        page.options.fixed_hz = 60;
        // A hidden page can stop receiving animation frames. The simulation owns this worker.
        while (page.frame()) {}
        return 3;
    } else if (backend == "webgl2") {
        page.options.backend = "gles";
        page.options.target_limits = "gles30";
        page.options.device_class = "gl30";
    } else {
        page.options.backend = "webgpu";
        page.options.target_limits = "vulkan-core";
        rhi::webgpu::request_device();
    }
    (void)platform::web::run_presenter([](double, void*) { return page.frame(); }, nullptr);
    return 3;
}
