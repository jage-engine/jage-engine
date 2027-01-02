// device.list and build.and-run: devices a build can run on and Build & Run for desktop and mobile as an operation (manual 14, "Build And Run"; manual 28, "Devices and Build & Run").
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "device_ask.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/core/doctor.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor {

TestBuild test_build_of(const Session& s, const CommandArgs& a, const std::string& platform) {
    TestBuild out{std::nullopt, platform, s.project_folder()};
    const core::json::Value* all = s.build_and_run.find("platforms");
    const core::json::Value* last = all != nullptr && all->type() == core::json::Type::Object ? all->find(platform) : nullptr;
    const core::json::Value* chosen = last != nullptr && last->type() == core::json::Type::Object ? last->find("test_build") : nullptr;
    if (a.get("test_build") != nullptr) out.said = a.flag("test_build");
    else if (chosen != nullptr && chosen->type() == core::json::Type::Bool) out.said = chosen->as_bool();
    return out;
}

bool TestBuild::decided() const {
    if (said) return *said;
    if (std::string why; platform != build::host_platform()) {
        const build::Exporter* e = build::exporter_for(platform, why);
        return e != nullptr && build::ships_il_client(*e) && Session::folder_has_csharp(project) && !build::native_client_refused(*e, build::host_platform()).empty();
    }
    return !build::native_linker_missing(platform, project).empty();
}

namespace {

using core::json::Object;
using core::json::Type;
using core::json::Value;

// a platform is a name, never a path: it names a folder below <project>/builds
bool platform_name(std::string_view p) {
    const auto ok = [](char c) { return c == '_' || c == '-' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    return !p.empty() && p.size() <= 64 && std::all_of(p.begin(), p.end(), ok);
}

constexpr std::string_view kNoName = "device is empty: name a device by its serial, UDID or name, or leave the parameter out";

// a device given by its name, or by none, is remembered by its id: a second one of that name is another device
void remember_id(Session& s, std::string_view platform, const std::string& given, const std::string& id) {
    bool changed = false;
    const auto put = [&](Value* run) {
        Value* device = run != nullptr && run->type() == Type::Object ? run->find("device") : nullptr;
        if (device == nullptr || device->type() != Type::String || device->as_string() != given || given == id) return;
        *device = Value(id);
        changed = true;
    };
    if (Value* all = s.build_and_run.find("platforms"); all != nullptr) put(all->find(platform));
    if (const Value* last = s.build_and_run.find("platform"); last != nullptr && last->type() == Type::String && last->as_string() == platform) put(&s.build_and_run);
    if (changed) s.save_preferences_beside();
}

std::string remembered(const Session& s, const char* key) {
    const Value* v = s.build_and_run.find(key);
    return v != nullptr && v->type() == Type::String ? v->as_string() : std::string();
}

struct DevicesRead { build::DeviceList list; std::string error; bool ok = false; };

CommandResult device_list(Session& s, const CommandArgs& a) {
    const std::string platform = a.str("platform", "android");
    build::DeviceQuery q;
    q.project = s.has_project() ? s.project_folder() : std::string();
    q.sdk = a.str("sdk");
    q.device = a.str("device");
    if (q.device.empty() && a.get("device") != nullptr) return CommandResult::fail(std::string(kNoName));
    std::string error;
    if (const std::string given = a.str("project"); !given.empty() && !caller_path(s, "project", given, Reach::Read, q.project, error)) return CommandResult::fail(error);
    if (!caller_program_allowed("device.list", "sdk", q.sdk, error)) return CommandResult::fail(error);
    const auto read = std::make_shared<DevicesRead>();
    return checked_first(s, "device.list", a, "List the devices", [read, platform, q] {
        read->ok = build::list_devices(platform, q, read->list, read->error) && (q.device.empty() || build::check_named(platform, read->list, q.device, read->error));
    }, [read, platform](Session&) { return read->ok ? CommandResult::success(build::devices_json(platform, read->list)) : CommandResult::fail(read->error); });
}

// What Build And Run asks this machine before it saves anything, on any thread: the kind of build, the platform module's findings and the device nobody named.
struct RunCheck {
    TestBuild kind;
    std::string platform, project, sdk;
    std::string device;   // remembered, and to be asked for when no build of this person went to it
    bool person = false;

    bool test_build = false;
    std::optional<CommandResult> refused;
    std::optional<build::Device> first;
    std::string error;

    void look();
};

void RunCheck::look() {
    test_build = kind.decided();
    // the platform module's check first: an error finding stops the run with its fix and where it is fixed
    if (const build::PlatformModule* m = build::find_platform_module(platform)) {
        std::vector<core::Finding> findings;
        m->check(build::export_home(), project, findings);
        for (const core::Finding& f : findings) {
            if (f.severity != core::Finding::Severity::Error || (test_build && build::links_finished_csharp(f))) continue;
            const bool of_system = platform == "ios" || platform == build::host_platform();
            const char* next = of_system ? "" : "; jage engine module list names what to install";
            if (build::links_finished_csharp(f)) next = "; a test build needs none (test_build)";
            refused = CommandResult::fail(f.summary + (f.fix.empty() ? std::string() : ": " + f.fix) + next);
            refused->value = Value(Object{{"finding", core::finding_json(f)}});
            return;
        }
    }
    if (device.empty() || build::device_taken(platform, device)) return;
    if (!person) { error = build::first_build_sentence({}, device); return; }
    build::DeviceQuery q;
    q.sdk = sdk;
    build::DeviceList list;
    build::Device now;
    if (build::list_devices(platform, q, list, error) && build::choose_device(platform, list, device, now, error)) first = std::move(now);
}

CommandResult build_and_run(Session& s, const CommandArgs& a) {
    if (s.clearing_cache()) return CommandResult::fail("the project cache is being cleared: build when it is done");
    const std::string remembered_platform = remembered(s, "platform");
    const std::string platform = a.str("platform", remembered_platform.empty() ? std::string(build::host_platform()) : remembered_platform);
    if (!platform_name(platform)) return CommandResult::fail("platform: an exporter's name (letters, digits, - and _), not a path");
    std::string why;
    const build::Exporter* e = build::exporter_for(platform, why);
    if (e == nullptr) return CommandResult::fail(why);
    const auto known = e->options();
    const bool has_launch = std::any_of(known.begin(), known.end(), [](const build::ExporterOption& o) { return o.name == "launch"; });
    const bool has_install = std::any_of(known.begin(), known.end(), [](const build::ExporterOption& o) { return o.name == "install"; });
    const bool has_device = std::any_of(known.begin(), known.end(), [](const build::ExporterOption& o) { return o.name == "device"; });
    if (!has_launch) return CommandResult::fail("the exporter of " + platform + " starts no app: build.run builds it");
    if (e->family() == "desktop" && platform != build::host_platform()) {
        return CommandResult::fail("cannot run a " + std::string(e->display_name()) + " build on " + std::string(build::host_platform()) + ": build.run builds it");
    }

    // the device: for mobile platforms, the one named, else the one remembered for this platform, else the exporter's rule; a simulator is no device to remember
    std::string device = a.str("device"), last;
    const bool unnamed = has_device && device.empty() && a.get("device") != nullptr;
    const Value* given_options = a.get("options");
    const Value* simulated = given_options != nullptr && given_options->type() == Type::Object ? given_options->find("simulator") : nullptr;
    const bool simulator = simulated != nullptr && simulated->type() == Type::String && simulated->as_string() == "true";
    if (!has_device && !device.empty()) return CommandResult::fail("desktop platform " + platform + " takes no device");
    const Value* all = s.build_and_run.find("platforms");
    const Object platforms = all != nullptr && all->type() == Type::Object ? all->as_object() : Object{};
    if (has_device) {
        const auto before_it = std::find_if(platforms.begin(), platforms.end(), [&](const auto& m) { return m.first == platform; });
        const Value* before = before_it == platforms.end() || before_it->second.type() != Type::Object ? nullptr : &before_it->second;
        if (before != nullptr && before->find("device") != nullptr && before->find("device")->type() == Type::String) last = before->find("device")->as_string();
        else if (remembered_platform == platform) last = remembered(s, "device");
        if (device.empty() && !unnamed && !simulator) device = last;
    }

    const std::string saved_store = remembered(s, "storefront");
    const std::string storefront = a.str("storefront", s.project() && !saved_store.empty() && s.project()->stores().find(saved_store) != nullptr ? saved_store : "");
    if (!storefront.empty() && storefront != "steam" && storefront != "epic") return CommandResult::fail("storefront must be steam or epic");
    const std::string given_out = a.str("out");
    std::string out = platform::join(platform::join(s.project_folder(), "builds"), platform), out_error;
    if (!storefront.empty()) out = platform::join(out, storefront);
    if (given_out.empty() ? !platform::confinement_admits_write(out, out_error) : !caller_path(s, "out", given_out, Reach::Write, out, out_error)) return CommandResult::fail(out_error);
    std::vector<std::string> args{"build", s.project_folder(), "--platform", platform, "--out", out};
    if (!storefront.empty()) args.insert(args.end(), {"--storefront", storefront});
    if (has_install) args.push_back("--install");
    if (a.flag("verify_bake")) args.push_back("--verify-bake");
    args.push_back("--launch");
    std::size_t device_word = 0;
    if (has_device && !device.empty()) {
        args.insert(args.end(), {"--device", device});
        device_word = args.size() - 1;
    }
    Object options;
    if (const Value* given = a.get("options"); given != nullptr && given->type() == Type::Object) {
        for (const auto& [name, value] : given->as_object()) {
            const auto it = std::find_if(known.begin(), known.end(), [&](const build::ExporterOption& o) { return o.name == name; });
            if (it == known.end()) return CommandResult::fail("the exporter of " + platform + " has no option " + name);
            if (name == "install" || name == "launch" || name == "device") return CommandResult::fail(name + " is build.and-run's own: device names the device");
            if (value.type() != Type::String) return CommandResult::fail("build.and-run options are text: " + name);
            if (std::string refusal; exporter_tool_folder(name) && !caller_program_allowed("build.and-run", "options." + name, value.as_string(), refusal))
                return CommandResult::fail(refusal);
            if (value.as_string().empty()) continue;
            if (it->value.empty()) {
                if (value.as_string() != "true" && value.as_string() != "false") return CommandResult::fail(name + " is a switch: true or false");
                options.emplace_back(name, value);
                if (value.as_string() == "true") args.push_back("--" + name);
                continue;
            }
            options.emplace_back(name, value);
            args.push_back("--" + name);
            args.push_back(value.as_string());
        }
    }
    const auto check = std::make_shared<RunCheck>();
    check->kind = test_build_of(s, a, platform);
    check->platform = platform;
    check->project = s.project_folder();
    // a device the caller names is taken with that; a remembered one no build of this person went to is asked for, by the serial and name the list has now
    check->person = !mcp_call();
    if (has_device && !simulator && a.get("device") == nullptr) check->device = device;
    if (const auto sdk = std::find_if(options.begin(), options.end(), [](const auto& m) { return m.first == "sdk"; }); sdk != options.end()) check->sdk = sdk->second.as_string();
    return checked_first(s, "build.and-run", a, "Check what the build needs", [check] { check->look(); },
                         [a, check, platform, device, last, options, args, storefront, unnamed, device_word, has_device, simulator, display = std::string(e->display_name())](Session& in) mutable {
        if (check->refused) return std::move(*check->refused);
        if (unnamed) return CommandResult::fail(std::string(kNoName));
        if (!check->error.empty()) return CommandResult::fail(check->error);
        if (check->first) {
            const build::Device& now = *check->first;
            if (!ask_for_device(platform, now.id, now.name)) return CommandResult::fail(build::first_build_sentence(now.name, now.id));
            args[device_word] = device = now.id;
        }
        const bool test_build = check->test_build, person = check->person;
        if (test_build) args.insert(args.end(), {"--development", "--coreclr"});
        args.push_back("--json");
        std::string error;
        if (!in.settle_work(error)) return CommandResult::fail("cannot build while terrain writes are pending: " + error);
        if (!simulator) last = device;
        return saved_first(in, "build.and-run", a, {.all = true}, true, [a, platform, device, last, options, args, storefront, test_build, test_build_given = a.get("test_build") != nullptr, person, has_device, simulator, display](Session& to) {
            if (std::string late; !to.settle_work(late)) return CommandResult::fail("cannot build yet: " + late);  // what the save began
            // the device and the fields per platform, so a project built for desktop, Android and iOS keeps each
            const Value* all = to.build_and_run.find("platforms");
            Object platforms = all != nullptr && all->type() == Type::Object ? all->as_object() : Object{};
            const Value* chosen = all != nullptr && all->type() == Type::Object && all->find(platform) != nullptr && all->find(platform)->type() == Type::Object ? all->find(platform)->find("test_build") : nullptr;
            std::erase_if(platforms, [&](const auto& m) { return m.first == platform; });
            Object kept{{"device", Value(last)}, {"options", Value(options)}};
            // a choice stays, a machine's missing linker is asked again each time
            const bool chosen_before = chosen != nullptr && chosen->type() == Type::Bool;
            if (test_build_given || chosen_before) kept.emplace_back("test_build", Value(test_build));
            platforms.emplace_back(platform, Value(std::move(kept)));
            to.build_and_run = Value(Object{{"storefront", Value(storefront)}, {"platform", Value(platform)}, {"device", Value(last)}, {"options", Value(options)}, {"platforms", Value(std::move(platforms))}});
            to.save_preferences_beside();
            std::string program, error;
            if (!to.tool_program(program, error)) return CommandResult::fail(error);
            const std::string target = has_device && !device.empty() ? device : display;
            const std::string title = "Build and run " + std::string(platform::file_name(to.project_folder())) + " on " + target;
            auto command = args;
            if (to.extensions_allowed()) command.push_back("--trust-extensions");
            return start_operation(to, platform::OperationDesc{title, platform::ProgramClass::Engine, std::move(program), std::move(command), "build"}, a.flag("wait"),
                                   [platform, device, person, remembers = has_device && !simulator, params = a.params, project = to.project_revision()](Session& session, const platform::OperationState& o) {
                session.touch("build");
                if (project != session.project_revision()) return;
                const auto text = [](const Value* v, const char* key) {
                    const Value* t = v != nullptr ? v->find(key) : nullptr;
                    return t != nullptr && t->type() == Type::String ? t->as_string() : std::string();
                };
                if (remembers && o.stage == platform::OperationState::Stage::Succeeded)
                    if (const std::string id = text(o.result.find("launch"), "device"); !id.empty()) remember_id(session, platform, device, id);
                // the build stopped before it began, at a device nobody named: the person is asked, a program names it itself
                const Value* first = person && o.stage == platform::OperationState::Stage::Failed ? o.result.find("first_device") : nullptr;
                const std::string id = text(first, "id");
                if (id.empty() || !person_takes_device(platform, id, text(first, "name"))) return;
                Object again;
                if (params.type() == Type::Object) for (const auto& field : params.as_object()) if (field.first != "device" && field.first != "wait" && field.first != "platform") again.push_back(field);
                again.emplace_back("platform", Value(platform));
                again.emplace_back("device", Value(id));
                if (const CommandResult r = session.run("build.and-run", Value(std::move(again))); !r.ok) session.log(core::Severity::Error, "build", r.error);
            });
        });
    });
}

constexpr CommandParam kDeviceList[] = {{"platform", "string", "the platform whose devices to list, android by default", false},
                                        {"project", "string", "the project whose ABIs decide which device is usable; the open project by default", false},
                                        {"sdk", "string", "an Android SDK folder whose platform-tools/adb lists them; else ANDROID_HOME's, else the module's; refused through MCP, which takes those only", false},
                                        {"device", "string", "the serial, name or model of the one Android device that is asked for its version and ABIs; else the one ANDROID_SERIAL names, else none is asked", false}};
constexpr CommandParam kBuildAndRun[] = {{"verify_bake", "bool", "bake twice in fresh processes and compare every output", false},
                                         {"storefront", "string", "the public steam or epic layout selected from project.json", false}, {"platform", "string", "a platform whose exporter starts the app (host desktop macos/windows/linux, or mobile android/ios); the one used last, else the host platform", false},
                                         {"device", "string", "for mobile platforms, a device's id, name or model of device.list; the one used last for the platform, else the one that is connected; a name given through MCP is for this build alone", false},
                                         {"options", "object", "the exporter's own options by name, as jage build --<name> <value> takes them (launch-timeout among them)", false},
                                         {"test_build", "bool", "the game's C# on .NET's own runtime, for this machine and not for players, which needs no linker; the last choice for the platform, else true where this machine has none", false},
                                         {"out", "string", "builds/<platform> with a subfolder per storefront by default", false},
                                         {"wait", "bool", "returns when the build and the app ended, with the result; else the operation's id at once", false}};

}  // namespace

bool person_takes_device(std::string_view platform, const std::string& id, const std::string& name) {
    return build::device_taken(platform, id) || ask_for_device(platform, id, name);
}

bool ask_for_device(std::string_view platform, const std::string& id, const std::string& name) {
    const std::string shown = name.empty() || name == id ? id : name + " (" + id + ")";
    const std::string text = "Install and start this project on " + shown + "?\n\nNo build of yours went to this device yet. You are asked once for each device.";
    platform::MessageBoxDesc box;
    box.title = "Build & Run";
    box.text = text;
    box.kind = platform::MessageKind::Question;
    box.buttons = platform::MessageButtons::YesNo;
    box.safe_default = true;  // it can open seconds after Cmd+B, while the person types
    if (platform::message_box(box) != platform::MessageResult::Yes) return false;
    if (std::string error; !build::take_device(platform, id, error)) core::emit(core::Severity::Warning, "build", error);
    return true;
}

void link_device_editor_commands() noexcept {}

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("device.list", "List Devices", "Build", "", "the devices connected for a platform with their state, and for one that was asked its system and whether a build of the project runs on it, with the reason when not (jage engine devices)", jage::editor::kDeviceList, &jage::editor::device_list, false, false, false, None);
JAGE_EDITOR_COMMAND("build.and-run", "Build And Run", "File", "Cmd+B", "saves everything, builds the project for the host desktop or a mobile device platform and starts it as an operation whose build and app lines reach the console (jage build --launch --progress)", jage::editor::kBuildAndRun, &jage::editor::build_and_run, true, false, false, Runs);
