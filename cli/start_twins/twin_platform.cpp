// The test platform twin of cli.start_twins: an exporter with Build & Run, two devices, a launcher that echoes and a module (manual 01, "cli.start_twins").
#include <cstdio>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace {
namespace b = jage::build;
namespace p = jage::platform;
using jage::core::json::Value;

constexpr std::string_view kTwin = "twin";

std::string option(const b::BuildOptions& o, std::string_view name) {
    for (const auto& [k, v] : o.exporter_options)
        if (k == name) return v;
    return {};
}

class TwinJob final : public b::ExportJob {
public:
    std::string layout_folder() const override { return "package/content"; }
    bool earlier_in_layout() const override { return true; }
    void owned(std::set<std::string>& listed) const override { listed.insert("twin.pkg"); }
    bool package(b::BuildResult& result, std::string& stage, std::string& error) override {
        result.app = p::join(in_.out, "twin.pkg");
        if (!p::write_text(result.app, "twin package of build " + result.build_id + "\n")) { error = "cannot write " + result.app; return false; }
        result.report_lines.push_back("  twin package " + result.app);
        stage = "package";
        return true;
    }
};

constexpr b::ExporterOption kOptions[] = {{"install", "", true}, {"launch", "", true}, {"device", "id|name", true}};

class TwinExporter final : public b::Exporter {
public:
    std::string_view name() const override { return kTwin; }
    std::string_view display_name() const override { return "Twin"; }
    std::string_view family() const override { return "console"; }
    bool server() const override { return false; }
    std::span<const b::ExporterOption> options() const override { return kOptions; }
    bool launches(const b::BuildOptions& o) const override { return o.platform == kTwin && (!option(o, "install").empty() || !option(o, "launch").empty()); }
    bool launch(const b::BuildOptions& o, const b::BuildResult& r, bool json, jage::core::json::Object& report, int& exit_code, std::string& error) const override {
        const b::DevicePlatformEntry* e = b::find_device_platform(kTwin);
        if (e == nullptr || e->launch == nullptr) { exit_code = 1; error = "this program carries no twin launcher"; return false; }
        return e->launch(o, r, json, report, exit_code, error);
    }

protected:
    std::unique_ptr<b::ExportJob> make_job() const override { return std::make_unique<TwinJob>(); }
};

const TwinExporter kExporter;
JAGE_EXPORTER(kExporter);

bool list_twins(const b::DeviceQuery&, b::DeviceList& out, std::string&) {
    out.tool = p::executable_path();
    out.devices = {b::Device{"twin-1", "Twin One", "TW1", "device", "Twin 1", "abi:twin", true, "", true},
                   b::Device{"twin-2", "Twin Two", "TW2", "unauthorized", "Twin 1", "abi:twin", false, "the device has not allowed this computer: confirm the prompt on it", true}};
    return true;
}

// the launcher echoes what a device would do, as the Android launcher reports it
bool launch_twin(const b::BuildOptions& o, const b::BuildResult& r, bool json, jage::core::json::Object& report, int& exit_code, std::string& error) {
    exit_code = 1;
    b::DeviceList list;
    b::Device device;
    const bool launch = !option(o, "launch").empty();
    const bool ok = list_twins({}, list, error) && b::choose_device(kTwin, list, option(o, "device"), device, error);
    const auto echo = [&](const std::string& line, bool app) {
        if (o.launch_echo) { o.launch_echo(line, app); return; }
        std::fprintf(json ? stderr : stdout, "%s\n", line.c_str());
    };
    if (ok) {
        echo("install " + std::string(p::file_name(r.app)) + " on " + device.id, false);
        if (launch) echo("twin app of build " + r.build_id + " started on " + device.name, true);
        exit_code = 0;
    }
    report = {{"device", Value(device.id)}, {"device_name", Value(device.name)}, {"installed", Value(ok)}, {"launched", Value(ok && launch)},
              {"exit_line", Value(ok && launch)}, {"exit_code", ok ? Value(exit_code) : Value()}, {"error", Value(ok ? std::string() : error)}};
    return ok;
}

JAGE_DEVICE_PLATFORM("twin", &list_twins, &launch_twin);

// its parts come from the pins file of the test (JAGE_TOOL_PINS), its finding is one: every part in place or not
class TwinModule final : public b::PlatformModule {
public:
    std::string_view platform() const override { return kTwin; }
    void check(std::string_view home, std::string_view, std::vector<b::Finding>& out) const override {
        b::ModuleTable table;
        std::string error;
        bool ready = b::module_table(*this, table, error);
        for (const b::ToolPart& part : table.parts) ready = ready && b::quick_check_part(b::tool_home(home), part, error);
        out.push_back(ready ? b::Finding{"tools", b::Finding::Severity::Ok, "the twin tools are installed", "", "", false}
                            : b::Finding{"tools", b::Finding::Severity::Error, "the twin tools are not installed", error, "jage engine module install twin", false});
    }
};

const TwinModule kModule;
JAGE_PLATFORM_MODULE("twin", kModule);

}  // namespace
