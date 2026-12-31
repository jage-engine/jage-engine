// jage engine devices: a platform's connected devices, each with whether a build installs on it (manual 28, "Devices and Build & Run"); the MCP tool cli.engine is its twin.
#include <cstdio>
#include <span>
#include <string>

#include "jage/build/devices.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {

int cmd_engine_devices(std::span<const std::string_view> args);

namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

int usage() {
    std::fputs(core::usage_text(*core::find_command("engine")).c_str(), stdout);
    return 2;
}

}  // namespace

core::json::Value devices_json(std::string_view platform, const DeviceList& list) {
    Array devices;
    for (const Device& d : list.devices)
        devices.emplace_back(Object{{"id", Value(d.id)}, {"name", Value(d.name)}, {"model", Value(d.model)}, {"state", Value(d.state)}, {"os", Value(d.os)}, {"detail", Value(d.detail)},
                                    {"usable", Value(d.usable)}, {"why", Value(d.why)}, {"asked", Value(d.asked)}});
    Object o{{"platform", Value(platform)}, {"devices", Value(std::move(devices))}, {"tool", Value(list.tool)}};
    if (list.devices.empty()) o.emplace_back("connect", Value(connect_steps(platform)));
    return Value(std::move(o));
}

int cmd_engine_devices(std::span<const std::string_view> args) {
    std::string platform = "android";
    DeviceQuery q;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--platform" && v) platform = std::string(args[++i]);
        else if (a == "--project" && v) q.project = platform::normalize(args[++i]);
        else if (a == "--sdk" && v) q.sdk = std::string(args[++i]);
        else if (a == "--device" && v) {
            q.device = std::string(args[++i]);
            if (q.device.empty()) { std::printf("%.*s\n", static_cast<int>(kEmptyDevice.size()), kEmptyDevice.data()); return 2; }
        }
        else if (a == "--json") json = true;
        else {
            std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data());
            return usage();
        }
    }
    DeviceList list;
    std::string error;
    if (!list_devices(platform, q, list, error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    if (!q.device.empty() && !check_named(platform, list, q.device, error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    if (json) {
        std::printf("%s\n", core::json::write(devices_json(platform, list)).c_str());
        return 0;
    }
    std::printf("%s devices through %s:\n", platform.c_str(), list.tool.c_str());
    if (list.devices.empty()) std::printf("  %s\n", connect_steps(platform).c_str());
    bool waiting = false;  // a ready device that was not asked about itself
    for (const Device& d : list.devices) {
        const bool unasked = d.ready && !d.asked;
        std::printf("  %s (%s): %s%s%s\n", d.name.c_str(), d.id.c_str(), d.state.c_str(), d.os.empty() ? "" : (", " + d.os).c_str(), d.usable ? ", usable" : "");
        if (!d.usable && !unasked) std::printf("    %s\n", d.why.c_str());
        waiting = waiting || unasked;
    }
    if (!list.named.empty() && !check_named(platform, list, list.named, error)) std::printf("%s\n", error.c_str());
    if (waiting) std::printf("--device <serial> asks one of them for its Android version and says whether a build installs on it\n");
    return 0;
}

}  // namespace jage::build
