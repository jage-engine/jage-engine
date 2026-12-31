#include "builtin.hpp"
#include "../json_members.hpp"
#include "jage/build/build.hpp"

namespace jage::build {
namespace {

class WebJob final : public ExportJob {
public:
    bool check_options(std::string& error) override {
        if (in_.options->coreclr || !in_.options->code_base.empty()) {
            error = "the web player links its game statically and takes neither --coreclr nor --code-base";
            return false;
        }
        return true;
    }

    bool check_runtime(std::string& error) override {
        const auto& rt = *in_.runtime_json;
        if (detail::string_or_empty(rt, "family") != "web" || detail::string_or_empty(rt, "graphics") != "webgpu" ||
            detail::string_or_empty(rt, "shaders") != "precompiled" || !detail::string_member(rt, "web_game", "runtime.json", game_, error)) {
            error = "web needs the web-game runtime with graphics webgpu, precompiled shaders and a web_game entry";
            return false;
        }
        for (const char* file : {"index.html", "jage-embed.mjs", "jage-player.js", "jage-player.wasm", "hosting.txt"}) {
            if (platform::is_regular_file(platform::join(in_.runtime, file))) continue;
            error = "the web runtime at " + in_.runtime + " has no " + file + ". Build jage_player_runtime with web-game";
            return false;
        }
        return true;
    }

    bool check_module(std::string_view, std::string& error) const override {
        error = "web takes no shared --module or player.modules. Link the C++ game with JAGE_WEB_GAME and pass its host build with --census-module";
        return false;
    }

    bool check_modules(std::span<const std::string>, std::size_t& count, std::string&) const override {
        count = game_.empty() ? 0 : 1;
        return true;
    }

    bool finish_layout(BuildResult& result, const WriteChanged&, std::string&) override {
        result.executable = platform::join(result.layout, "index.html");
        result.report_lines.emplace_back("  web: jage web serve \"" + result.layout + "\" (hosting.txt lists the required headers)");
        result.report.emplace_back("web_game", core::json::Value(game_));
        return true;
    }

private:
    std::string game_;
};

class WebExporter final : public Exporter {
public:
    std::string_view name() const override { return "web"; }
    std::string_view display_name() const override { return "Web"; }
    std::string_view family() const override { return "web"; }
    bool server() const override { return false; }
    CensusTraits census(std::string_view) const override { return {true, "wgsl", "vulkan-core", {}, false, true}; }
    std::string csharp_refused(std::string_view) const override { return "C# games cannot be exported to the web"; }
    std::unique_ptr<ExportJob> make_job() const override { return std::make_unique<WebJob>(); }
};

}  // namespace

const Exporter& detail::web_exporter() noexcept {
    static const WebExporter exporter;
    return exporter;
}

}  // namespace jage::build
