// iOS devices through Xcode's devicectl: the list with what keeps a device from a build (manual 28, "Devices and Build & Run").
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modules/host_checks.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/ios.hpp"
#include "jage/build/metal_library.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/core/json.hpp"

namespace jage::build::ios {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::string_view kXcrun = "/usr/bin/xcrun";
constexpr std::string_view kFirstTime = "manual 28, \"A device for the first time\"";
constexpr int kGraceSeconds = 5;  // after devicectl's own --timeout: its failure line comes before the kill

std::string text_at(const Value* v, std::initializer_list<std::string_view> path) {
    for (const std::string_view key : path) v = v != nullptr && v->type() == Type::Object ? v->find(key) : nullptr;
    return v != nullptr && v->type() == Type::String ? v->as_string() : std::string();
}

// version 5's properties.state.developerModeStatus, an object keyed by the status ({"enabled": {"mode": 1}}) or a text, else the deprecated member
std::string developer_mode(const Value& device) {
    const Value* props = device.find("properties");
    const Value* state = props != nullptr && props->type() == Type::Object ? props->find("state") : nullptr;
    const Value* mode = state != nullptr && state->type() == Type::Object ? state->find("developerModeStatus") : nullptr;
    if (mode != nullptr && mode->type() == Type::String && !mode->as_string().empty()) return mode->as_string();
    if (mode != nullptr && mode->type() == Type::Object && !mode->as_object().empty()) return mode->as_object().front().first;
    return text_at(&device, {"deviceProperties", "developerModeStatus"});
}

// a device's text as one printable line
std::string one_line(std::string s) {
    for (char& c : s)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
    return s;
}

}  // namespace

bool parse_device_list(std::string_view json, DeviceList& out, std::string& error) {
    out.devices.clear();
    Value doc;
    core::json::ParseError perr;
    const Value* list = nullptr;
    if (core::json::parse(json, doc, perr)) list = doc.find("result") != nullptr ? doc.find("result")->find("devices") : nullptr;
    if (list == nullptr || list->type() != Type::Array) { error = "xcrun devicectl list devices wrote no device list"; return false; }
    for (const Value& d : list->as_array()) {
        const Value* props = d.find("properties");
        // the properties dictionary of devicectl's JSON version 5, else the members it replaces
        const auto pick = [&](std::initializer_list<std::string_view> now, std::initializer_list<std::string_view> before) {
            const std::string v = text_at(props, now);
            return v.empty() ? text_at(&d, before) : v;
        };
        if (pick({"hardware", "reality"}, {"hardwareProperties", "reality"}) == "simulated" || pick({"hardware", "platform"}, {"hardwareProperties", "platform"}) != "iOS") continue;
        Device dev;
        const std::string udid = pick({"hardware", "udid"}, {"hardwareProperties", "udid"});
        dev.id = one_line(udid.empty() ? text_at(&d, {"identifier"}) : udid);
        const std::string marketing = pick({"hardware", "marketingName"}, {"hardwareProperties", "marketingName"}), product = pick({"hardware", "productType"}, {"hardwareProperties", "productType"});
        dev.name = one_line(pick({"state", "name"}, {"deviceProperties", "name"}));
        if (dev.name.empty()) dev.name = one_line(marketing);
        dev.model = one_line(product.empty() ? marketing : marketing + " (" + product + ")");
        const std::string os = pick({"software", "osVersionNumber", "stringValue"}, {"deviceProperties", "osVersionNumber"});
        dev.os = os.empty() ? std::string() : "iOS " + one_line(os);
        dev.state = one_line(pick({"connection", "state"}, {"connectionProperties", "tunnelState"}));
        if (dev.state.empty()) dev.state = "unknown";
        const std::string pairing = pick({"connection", "pairingState"}, {"connectionProperties", "pairingState"});
        const std::string transport = pick({"connection", "transportType"}, {"connectionProperties", "transportType"});
        const std::string developer = developer_mode(d);
        const auto add = [&dev](std::string_view label, const std::string& value) {
            if (!value.empty()) dev.detail += (dev.detail.empty() ? "" : ", ") + std::string(label) + " " + one_line(value);
        };
        add("transport", transport);
        add("pairing", pairing);
        add("developer mode", developer);
        if (!pairing.empty() && pairing != "paired") dev.why = "it does not trust this Mac yet: connect it with a cable, unlock it and tap Trust (" + std::string(kFirstTime) + ")";
        else if (dev.state == "unavailable") dev.why = "it is not reachable now: connect the cable and unlock it, or join this Mac's network";
        else if (developer == "disabled") dev.why = "Developer Mode is off: on the device open Settings, Privacy & Security, Developer Mode, turn it on and restart (" + std::string(kFirstTime) + ")";
        else if (!os.empty() && !modules::version_at_least(os, kMinimumOs)) dev.why = "it runs iOS " + os + ", older than the bundle's MinimumOSVersion " + std::string(kMinimumOs);
        dev.asked = true;
        dev.usable = dev.why.empty();
        out.devices.push_back(std::move(dev));
    }
    return true;
}

bool list_devices(const DeviceQuery& query, DeviceList& out, std::string& error) {
    out = DeviceList{};
    if (host_platform() != "macos") { error = "iOS devices are listed by Xcode's devicectl, which runs on a Mac with Xcode"; return false; }
    if (!has_developer_tool("devicectl")) { error = "iOS devices are listed by Xcode's devicectl, which this Mac does not have: install Xcode and open it once"; return false; }
    // devicectl ends itself at the query's limit and writes the list on stdout; the call stays in the caller's tree, so a cancel ends it
    const std::vector<std::string> args{"devicectl", "list", "devices", "--quiet", "--timeout", std::to_string(query.list_seconds), "--json-output", "-"};
    ToolOptions o;
    o.stop = query.stop;
    o.client = true;
    ToolRun r;
    if (!run_tool(platform::ProgramClass::Toolchain, kXcrun, args, query.list_seconds + kGraceSeconds, r, error, o)) { error += ": " + std::string(kFirstTime); return false; }
    if (r.exit_code != 0) {
        error = "xcrun devicectl list devices gave no device list (exit code " + std::to_string(r.exit_code) + ", " + last_line(r.output) + "): install Xcode and open it once";
        return false;
    }
    out.tool = std::string(kXcrun) + " devicectl";
    return parse_device_list(r.stdout_text, out, error);
}

}  // namespace jage::build::ios

namespace jage::build {
namespace {
bool list_ios(const DeviceQuery& query, DeviceList& out, std::string& error) { return ios::list_devices(query, out, error); }
}  // namespace

// the iOS exporter starts its own app (Exporter::launch), so the registry carries its list alone
JAGE_DEVICE_PLATFORM("ios", &list_ios, nullptr);

}  // namespace jage::build
