// The device platforms' registry: who lists a platform's devices and starts a built app there (manual 28, "Devices and Build & Run").
#include "jage/build/devices.hpp"

#include <algorithm>
#include <vector>

#include "jage/build/export_package.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {

constinit core::Registry<DevicePlatformEntry> device_platform_registry{"device platforms", "build", [](const DevicePlatformEntry& e) noexcept { return e.platform; }};

const DevicePlatformEntry* find_device_platform(std::string_view platform) noexcept { return device_platform_registry.find(platform); }

std::string device_platform_names() {
    std::string names;
    for (const DevicePlatformEntry& e : device_platform_registry.all()) names += (names.empty() ? "" : ", ") + std::string(e.platform);
    return names.empty() ? std::string("none") : names;
}

bool list_devices(std::string_view platform, const DeviceQuery& query, DeviceList& out, std::string& error) {
    out = DeviceList{};
    const DevicePlatformEntry* e = find_device_platform(platform);
    if (e == nullptr || e->list == nullptr) {
        error = "this program lists no " + std::string(platform) + " devices; it lists the devices of: " + device_platform_names();
        return false;
    }
    return e->list(query, out, error);
}

std::string connect_steps(std::string_view platform) {
    if (platform == "android")
        return "no device is connected: on the device open Settings, About phone, and tap Build number seven times; then Settings, Developer options, turn USB debugging on; "
               "connect the cable and allow USB debugging for this computer";
    if (platform == "ios")
        return "no iOS device is connected: connect it with a cable, unlock it and tap Trust; then on the device open Settings, Privacy & Security, turn Developer Mode on "
               "and restart it (manual 28, \"A device for the first time\")";
    return "no " + std::string(platform) + " device is connected";
}

std::vector<std::size_t> named_devices(const DeviceList& list, std::string_view wanted) {
    const auto mark = [](char c) { return static_cast<unsigned char>(c) < 128 && !(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z'); };
    const auto alike = [&](const std::string& name) {
        return std::equal(name.begin(), name.end(), wanted.begin(), wanted.end(), [&](char x, char y) { return x == y || (mark(x) && mark(y)); });
    };
    std::vector<std::size_t> exact, close;
    if (wanted.empty()) return exact;
    for (std::size_t i = 0; i < list.devices.size(); ++i) {
        const Device& d = list.devices[i];
        if (d.id == wanted || d.name == wanted || d.model == wanted) exact.push_back(i);
        else if (alike(d.name) || alike(d.model)) close.push_back(i);
    }
    return exact.empty() ? close : exact;
}

namespace {

std::string connected_devices(const DeviceList& list) {
    std::string out;
    for (const Device& d : list.devices) out += (out.empty() ? "" : ", ") + d.name + " (" + d.id + ", " + d.state + ")";
    return out;
}

std::string_view id_word(std::string_view platform) { return platform == "ios" ? "UDID" : "serial"; }

std::string taken_file() { return platform::join(export_home(), "devices.json"); }

// {"android": ["<serial>"], "ios": ["<udid>"]}; a file that does not read counts as empty
core::json::Value taken_devices() {
    std::string text;
    core::json::Value doc;
    core::json::ParseError perr;
    const std::string file = taken_file();
    const platform::EngineRootAccess own_list(platform::EngineRoot::FeedMemory, file, false);
    if (platform::read_text(file, text) && core::json::parse(text, doc, perr) && doc.type() == core::json::Type::Object) return doc;
    return core::json::Value(core::json::Object{});
}

}  // namespace

bool check_named(std::string_view platform, const DeviceList& list, std::string_view wanted, std::string& error) {
    const std::string by = (wanted == list.named ? "ANDROID_SERIAL " : "--device ") + std::string(wanted), connected = connected_devices(list);
    const std::size_t hits = named_devices(list, wanted).size();
    if (hits == 1) return true;
    if (hits == 0) error = by + " is no connected device (" + (connected.empty() ? std::string("none is connected") : connected) + ")";
    else error = by + " names several devices (" + connected + "): name one by its " + std::string(id_word(platform));
    return false;
}

std::size_t only_device(std::string_view platform, const DeviceList& list) noexcept {
    // adb lists what is plugged in, so a second device that is locked or offline is a second device; other lists hold known ones that are away
    if (platform == "android") return list.devices.size() == 1 ? 0 : std::string::npos;
    std::size_t only = std::string::npos;
    for (std::size_t i = 0; i < list.devices.size(); ++i) {
        if (!may_take(list.devices[i])) continue;
        if (only != std::string::npos) return std::string::npos;
        only = i;
    }
    return only;
}

bool choose_device(std::string_view platform, const DeviceList& list, std::string_view wanted, Device& out, std::string& error) {
    if (wanted.empty()) wanted = list.named;
    const bool named = !wanted.empty();
    std::size_t at = std::string::npos;
    if (named) {
        if (!check_named(platform, list, wanted, error)) return false;
        at = named_devices(list, wanted)[0];
    } else {
        at = only_device(platform, list);
    }
    if (at != std::string::npos) {
        const Device& d = list.devices[at];
        if (!may_take(d)) { error = "the device " + d.name + " (" + d.id + ") takes no build: " + d.why; return false; }
        out = d;
        out.first = !named && !device_taken(platform, d.id);
        if (out.first) error = first_build_sentence(d.name, d.id);
        return !out.first;
    }
    if (list.devices.empty()) { error = connect_steps(platform); return false; }
    if (std::none_of(list.devices.begin(), list.devices.end(), may_take)) {
        std::string why;
        for (const Device& d : list.devices) why += (why.empty() ? "" : "; ") + d.name + " (" + d.id + "): " + d.why;
        error = "no connected device takes the build: " + why;
        return false;
    }
    std::string several;
    for (const Device& d : list.devices) if (may_take(d)) several += (several.empty() ? "" : ", ") + d.name + " (" + d.id + ")";
    error = (platform == "android" ? "several devices are connected (" + connected_devices(list) : "several devices are ready (" + several) + "): name one with --device <" + std::string(id_word(platform)) + ">";
    return false;
}

bool pick_device(std::string_view platform, const DeviceQuery& query, DeviceList& list, Device& out, std::string& error) {
    if (!list_devices(platform, query, list, error) || !choose_device(platform, list, query.device, out, error)) return false;
    const DevicePlatformEntry* e = find_device_platform(platform);
    if (out.asked || e == nullptr || e->read == nullptr) return true;
    if (!e->read(query, list, out, error)) return false;
    if (out.usable) return true;
    error = "the device " + out.name + " (" + out.id + ") takes no build: " + out.why;
    return false;
}

std::string first_build_sentence(std::string_view name, std::string_view id) {
    const std::string serial(id), shown = name.empty() || name == id ? serial : std::string(name) + " (" + serial + ")";
    return "no build of yours went to " + shown + " yet: " +
           (core::mcp_call() ? "name it for this build with --device " + serial + " or the parameter device; a name given through MCP is not kept, only a person's yes is, in the editor's question or with --device in a terminal"
                             : "name it once with --device " + serial + ", then builds go there without it");
}

bool device_taken(std::string_view platform, std::string_view id) {
    const core::json::Value doc = taken_devices();
    const core::json::Value* ids = doc.find(platform);
    if (ids == nullptr || ids->type() != core::json::Type::Array) return false;
    return std::any_of(ids->as_array().begin(), ids->as_array().end(), [&](const core::json::Value& v) { return v.type() == core::json::Type::String && v.as_string() == id; });
}

bool take_device(std::string_view platform, std::string_view id, std::string& error) {
    if (device_taken(platform, id)) return true;
    core::json::Value doc = taken_devices();
    core::json::Array ids;
    if (const core::json::Value* before = doc.find(platform); before != nullptr && before->type() == core::json::Type::Array) ids = before->as_array();
    ids.emplace_back(id);
    if (core::json::Value* before = doc.find(platform); before != nullptr) *before = core::json::Value(std::move(ids));
    else doc.as_object().emplace_back(std::string(platform), core::json::Value(std::move(ids)));
    const std::string file = taken_file(), part = platform::temp_sibling(file);
    if (platform::create_directories(platform::parent_path(file)) && platform::write_text(part, core::json::write(doc) + "\n") && platform::replace_file(part, file)) return true;
    error = "cannot write " + file + ": the next build asks for the device " + std::string(id) + " again";
    return false;
}

bool choose_for_build(std::string_view platform, const DeviceQuery& query, DeviceChoice& out, std::string& error) {
    out = DeviceChoice{};
    DeviceList list;
    Device chosen;
    const bool ok = pick_device(platform, query, list, chosen, error);
    if (ok || chosen.first) out = {chosen.id, chosen.name, !ok};
    if (std::string why; ok && !core::mcp_call() && !take_device(platform, chosen.id, why)) core::emit(core::Severity::Warning, "build", why);
    return ok;
}

core::json::Value first_device_json(const DeviceChoice& choice) {
    if (!choice.first) return {};
    using core::json::Value;
    return Value(core::json::Object{{"first_device", Value(core::json::Object{{"id", Value(choice.id)}, {"name", Value(choice.name)}})}});
}

}  // namespace jage::build
