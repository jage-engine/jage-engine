// The Windows exporter: a plain folder with jage-player.exe, or <Name>.scr for a screensaver; NativeAOT links without a timestamp and names its PDB without a path (manual 28).
#include "builtin.hpp"
#include "desktop_launch.hpp"
#include "jage/build/app.hpp"
#include "jage/build/engine_mark.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

constexpr ExporterOption kOptions[] = {{"screensaver", ""}, {"launch", "", true}, {"launch-timeout", "seconds", true, core::OptionKind::Value}};

class WindowsJob final : public ExportJob {
public:
    bool check_options(std::string& error) override {
        const BuildOptions& o = *in_.options;
        for (const auto& [k, v] : o.exporter_options) if (k == "screensaver" && !v.empty()) screensaver_ = true;
        if (screensaver_ && o.server) { error = "--screensaver names a client's program, and a server build has none"; return false; }
        return detail::desktop_check_launch_options(o, "windows", error);
    }
    bool open(const core::json::Value&, const AppSettings& app, std::string&) override {
        name_ = app.name;
        return true;
    }
    // a screensaver's program is <Name>.scr, which Windows starts with /s, /p and /c (manual 28, "Screensavers")
    bool runtime_file(std::string_view rel, LayoutFile& f) const override {
        if (!ExportJob::runtime_file(rel, f)) return false;
        if (screensaver_ && rel == "jage-player.exe") f.path = saver_file();
        return true;
    }
    // Windows shows a program under its description (the Task Manager, the firewall's question): the game's name
    bool finish_runtime(std::vector<LayoutFile>& files, BuildResult& result, std::string& error) override {
        if (screensaver_) files.push_back(screensaver_marker());
        for (LayoutFile& f : files) {
            if (!f.executable) continue;
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(f.source, bytes)) { error = "cannot read " + f.source; return false; }
            if (!name_program(bytes, name_)) { result.warnings.push_back(f.path + " has no version resource for the game's name, so Windows shows its file name"); continue; }
            f.bytes = std::move(bytes);
            f.source.clear();
        }
        return true;
    }
    bool finish_layout(BuildResult& result, const WriteChanged& write, std::string& error) override {
        if (screensaver_) result.executable = platform::join(result.layout, saver_file());
        return ExportJob::finish_layout(result, write, error);
    }

private:
    std::string saver_file() const { return app_file_name(name_) + ".scr"; }
    bool screensaver_ = false;
    std::string name_;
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
