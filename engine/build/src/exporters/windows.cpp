// The Windows exporter: a plain folder with <Name>.exe, or <Name>.scr for a screensaver, which carries the game's icon and version; Microsoft's Direct3D 12 runtime only for a game that wants Windows 10; NativeAOT links without a timestamp and names its PDB without a path (manual 28).
#include <algorithm>
#include <optional>

#include "../program_identity.hpp"
#include "builtin.hpp"
#include "desktop_launch.hpp"
#include "jage/build/app.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "windows_runtime.hpp"

namespace jage::build {
namespace {

constexpr ExporterChoice kWindows10{"windows_10", "Also run on Windows 10",
                                   "Also runs on Windows 10 from version 1909. The game carries Microsoft's D3D12Core.dll; its line goes into your store's terms.",
                                   "Runs on Windows 11. No file of Microsoft in the game."};
constexpr ExporterOption kOptions[] = {{"screensaver", ""}, {"windows-10", "on|off", false, core::OptionKind::Value, &kWindows10}, {"launch", "", true}, {"launch-timeout", "seconds", true, core::OptionKind::Value}};

class WindowsJob final : public ExportJob {
public:
    bool check_options(std::string& error) override {
        const BuildOptions& o = *in_.options;
        for (const auto& [k, v] : o.exporter_options) if (k == "screensaver" && !v.empty()) screensaver_ = true;
        if (screensaver_ && o.server) { error = "--screensaver names a client's program, and a server build has none"; return false; }
        for (const auto& [k, v] : o.exporter_options) {
            if (k != "windows-10" || v.empty()) continue;
            if (v != "on" && v != "off") { error = "--windows-10 takes on or off"; return false; }
            said_ = v == "on";
        }
        if (o.server && said_.value_or(false)) { error = "--windows-10 on brings a client's Direct3D 12 runtime, and a server build draws nothing"; return false; }
        return detail::desktop_check_launch_options(o, "windows", error);
    }
    bool prepare_shaders(bool plays, std::string_view, BuildResult&, std::string&) override { plays_ = plays; return true; }
    bool open(const core::json::Value&, const AppSettings& app, std::string& error) override {
        app_ = app;
        windows_10_ = !in_.options->server && said_.value_or(app.windows_10);
        // the build plays the finished game once to check its shaders
        if (!plays_ || windows_10_ || detail::system_direct3d_draws(platform::os_version())) return true;
        error = "this computer has Windows 10, where the finished game would not start and its check could not run. Build it on Windows 11, or switch on \"Also run on Windows 10\" in the Build window (--windows-10 on)";
        return false;
    }
    // a screensaver's program is <Name>.scr, which Windows starts with /s, /p and /c (manual 28, "Screensavers")
    bool runtime_file(std::string_view rel, LayoutFile& f) const override {
        if (!ExportJob::runtime_file(rel, f) || (rel == detail::kDirect3DRuntime && !windows_10_)) return false;
        if (f.executable) f.path = program_file();
        return true;
    }
    // the program shows the game: in Explorer, in the taskbar and, by its description, in the Task Manager and the firewall's question
    bool finish_runtime(std::vector<LayoutFile>& files, BuildResult& result, std::string& error) override {
        if (screensaver_) files.push_back(screensaver_marker());
        for (LayoutFile& f : files) {
            if (!f.executable) continue;
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(f.source, bytes)) { error = "cannot read " + f.source; return false; }
            if (!windows_10_ && !detail::use_system_direct3d(bytes, error)) { error = f.source + ": " + error; return false; }
            if (!detail::is_windows_program(bytes)) {
                result.warnings.push_back(f.path + " is no Windows program, so it carries neither the game's icon nor its version");
            } else {
                f.engine_program = core::sha256(bytes);
                detail::ProgramIdentity identity{app_.name, app_.company, app_.version, app_.copyright, f.path, {}};
                if (!app_icon_pngs(in_.project, app_, detail::kProgramIconSizes, identity.icons, error)) return false;
                if (!detail::write_program_identity(bytes, identity, error)) { error = f.source + ": " + error; return false; }
            }
            f.bytes = std::move(bytes);
            f.source.clear();
        }
        if (std::ranges::any_of(files, [](const LayoutFile& f) { return f.path == detail::kDirect3DRuntime; }))
            result.notes.emplace_back("This game carries D3D12Core.dll by Microsoft for Windows 10. Put the line of the manual, \"Give a Windows game to others\", into the terms of your store or download page.");
        return true;
    }
    bool finish_layout(BuildResult& result, const WriteChanged& write, std::string& error) override {
        if (screensaver_) result.executable = platform::join(result.layout, program_file());
        return ExportJob::finish_layout(result, write, error);
    }

private:
    std::string program_file() const { return screensaver_ ? app_file_name(app_.name) + ".scr" : app_program_file(app_.name, "windows"); }
    bool screensaver_ = false;
    bool plays_ = false;
    bool windows_10_ = false;
    std::optional<bool> said_;  // --windows-10, which goes before the project's setting
    AppSettings app_;
};

class WindowsExporter final : public Exporter {
public:
    std::string_view name() const override { return "windows"; }
    std::string_view display_name() const override { return "Windows"; }
    std::string_view family() const override { return "desktop"; }
    std::span<const ExporterOption> options() const override { return kOptions; }
    std::string_view library_extension() const override { return ".dll"; }
    std::string_view symbols_extension() const override { return ".pdb"; }
    // another host plays the census on its own device and compiles the requests for DXIL
    CensusTraits census(std::string_view host) const override {
        return host == name() ? CensusTraits{} : CensusTraits{true, "dxil", {}, {}};
    }
    std::string csharp_refused(std::string_view host) const override {
        return host == name() ? std::string() : "NativeAOT does not compile between operating systems, and its link needs Microsoft's linker and the Windows SDK: build it on Windows";
    }
    // deterministic native output: Windows links without a timestamp and names its PDB without a path
    bool native_target(const NativeGame&, const core::json::Value&, NativeTarget& out, std::string&) const override {
        out.project = "  <ItemGroup>\n    <LinkerArg Include=\"/Brepro\" />\n    <LinkerArg Include=\"/PDBALTPATH:%_PDB%\" />\n  </ItemGroup>\n";
        return true;
    }
    bool launches(const BuildOptions& o) const override { return detail::desktop_launches(o); }
    bool launch(const BuildOptions& o, const BuildResult& r, bool json, core::json::Object& report, int& exit_code, std::string& error) const override {
        if (!r.executable.ends_with(".scr")) return detail::desktop_launch(name(), display_name(), o, r, json, report, exit_code, error);
        // a player option first makes the screensaver's program a plain run, as the application is on macOS
        BuildOptions plain = o;
        if (plain.run_arguments.empty() || !plain.run_arguments[0].starts_with("--")) plain.run_arguments.insert(plain.run_arguments.begin(), "--");
        return detail::desktop_launch(name(), display_name(), plain, r, json, report, exit_code, error);
    }

protected:
    std::unique_ptr<ExportJob> make_job() const override { return std::make_unique<WindowsJob>(); }
};

}  // namespace

const Exporter& detail::windows_exporter() noexcept {
    static const WindowsExporter exporter;
    return exporter;
}

}  // namespace jage::build
