// jage publish itch (manual 28).
#include <algorithm>
#include <iterator>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "json_members.hpp"
#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/release_key.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

struct Destination {
    std::string_view platform, channel;
};
constexpr Destination kTargets[] = {{"windows", "windows"}, {"macos", "mac"}, {"linux", "linux"}, {"android", "android"}, {"web", "web"}};

struct Upload {
    std::string platform, channel, folder, version;
    std::int64_t build_id = 0;
    bool pushed = false;
    bool development_key = false;
};

struct Options {
    std::string target, version, archives, public_key;
    std::vector<std::string_view> channels;
    bool dry_run = false;
};

bool slug(std::string_view s) {
    return !s.empty() && s.front() != '-' && s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string_view::npos;
}

bool version_number(std::string_view version) {
    return valid_apple_version(version) && std::count(version.begin(), version.end(), '.') == 2;
}

bool parse(std::span<const std::string_view> args, Options& options, std::string& error) {
    if (args.empty() || args.front() != "itch") { error = "expected jage publish itch --target <user>/<game>"; return false; }
    for (std::size_t i = 1; i < args.size(); ++i) {
        const auto key = args[i];
        if (key == "--dry-run") { options.dry_run = true; continue; }
        if (key == "--json") continue;
        if (++i == args.size() || args[i].empty() || args[i].starts_with("--")) { error = "missing option value, see jage publish --help"; return false; }
        if (key == "--target" && options.target.empty()) options.target = args[i];
        else if (key == "--key" && options.public_key.empty()) options.public_key = args[i];
        else if (key == "--channel") options.channels.push_back(args[i]);
        else if (key == "--version" && options.version.empty()) options.version = args[i];
        else if (key == "--archives" && options.archives.empty()) options.archives = args[i];
        else { error = "unknown or repeated option, see jage publish --help"; return false; }
    }
    const std::string_view target = options.target;
    const auto slash = target.find('/');
    if (slash == target.npos || !slug(target.substr(0, slash)) || !slug(target.substr(slash + 1))) { error = "--target must be <user>/<game>"; return false; }
    if (!options.version.empty() && !version_number(options.version)) { error = "--version must be x.y.z"; return false; }
    return true;
}

std::string build_folder(const Destination& d) { return "builds/" + std::string(d.platform); }

bool select_channels(const Options& options, std::vector<Upload>& uploads, std::string& error) {
    std::vector<Destination> found;
    for (const auto& d : kTargets)
        if (platform::exists(build_folder(d))) found.push_back(d);
    const auto add = [&](const Destination& d, std::string_view name) {
        uploads.push_back({std::string(d.platform), std::string(name), build_folder(d), options.version});
    };
    if (options.channels.empty()) {
        for (const auto& d : found) add(d, d.channel);
    }
    for (const auto arg : options.channels) {
        const auto eq = arg.find('=');
        const auto key = arg.substr(0, eq);
        const auto name = eq == arg.npos ? arg : arg.substr(eq + 1);
        if (!slug(name) || std::any_of(uploads.begin(), uploads.end(), [&](const Upload& u) { return u.channel == name; })) {
            error = "invalid or duplicate --channel";
            return false;
        }
        const auto it = std::find_if(std::begin(kTargets), std::end(kTargets), [&](const Destination& d) { return key == d.channel || key == d.platform; });
        if (it != std::end(kTargets)) add(*it, name);
        else if (eq == arg.npos && found.size() == 1) add(found.front(), name);
        else { error = "choose a build with --channel <platform>=<name>"; return false; }
    }
    if (uploads.empty()) { error = "no builds in builds/{windows,macos,linux,android,web}"; return false; }
    return true;
}

bool prepare(Upload& u, std::string_view public_key, platform::ScopedTempDir& stage, std::string& error) {
    if (!platform::is_directory(u.folder)) { error = "missing build folder " + u.folder; return false; }
    VerifyReport report;
    if (u.platform == "android") {
        std::vector<platform::FileInfo> files;
        std::string apk;
        if (!platform::list_directory(u.folder, files)) { error = "cannot list " + u.folder; return false; }
        for (const auto& file : files) {
            if (file.directory || file.link || !file.name.ends_with(".apk")) continue;
            if (!apk.empty()) { error = "more than one APK in " + u.folder; return false; }
            apk = file.name;
        }
        if (apk.empty()) { error = "no APK in " + u.folder; return false; }
        // Keep the keystore, working files and unpacked layout out of the upload.
        const std::string folder = stage.child(u.channel);
        const std::string copy = platform::join(folder, apk);
        if (!platform::create_directories(folder) || !platform::copy_file(platform::join(u.folder, apk), copy)) { error = "cannot stage the APK"; return false; }
        const std::string key = public_key.empty() ? key_of_build(copy) : std::string(public_key);
        if (!android::verify_package(copy, key, report, error)) return false;
        u.development_key = key == SigningKey::development().public_hex();
        u.folder = folder;
    } else {
        if (u.platform == "web" && !platform::is_regular_file(platform::join(u.folder, "index.html"))) { error = "missing builds/web/index.html"; return false; }
        const std::string key = public_key.empty() ? key_of_build(u.folder) : std::string(public_key);
        if (!verify_build(u.folder, key, report, error)) return false;
        u.development_key = key == SigningKey::development().public_hex();
    }
    if (!report.mismatches.empty()) { error = report.mismatches.front(); return false; }
    if (report.platform != u.platform) { error = "signed platform does not match " + u.platform; return false; }
    if (u.version.empty()) u.version = report.version;
    if (!valid_apple_version(u.version)) { error = "pass --version x.y.z for this build"; return false; }
    return true;
}

std::vector<std::string> push_args(const Options& options, const Upload& u) {
    return {"push", u.folder, options.target + ":" + u.channel, "--userversion", u.version, "--ignore", ".jage-build*"};
}

std::vector<std::string> status_args(const Options& options) {
    return {"status", options.target, "--json"};
}

bool read_status(std::string_view lines, std::string_view target, std::vector<Upload>& uploads) {
    while (!lines.empty()) {
        const auto end = lines.find('\n');
        const auto line = lines.substr(0, end);
        lines.remove_prefix(end == lines.npos ? lines.size() : end + 1);
        Value event;
        core::json::ParseError error;
        if (!core::json::parse(line, event, error) || detail::string_or_empty(event, "type") != "result") continue;
        const Value* result = event.find("value");
        if (!result || detail::string_or_empty(*result, "target") != target) continue;
        const Value* channels = result->find("channels");
        if (!channels || channels->type() != Type::Array) return false;
        for (const auto& channel : channels->as_array()) {
            const auto name = detail::string_or_empty(channel, "name");
            for (const auto field : {"pending", "head"}) {
                const Value* build = channel.find(field);
                const Value* id = build ? build->find("id") : nullptr;
                if (!id || id->type() != Type::Int || id->as_int() <= 0) continue;
                for (auto& u : uploads)
                    if (u.channel == name) u.build_id = id->as_int();
                break;
            }
        }
        return std::all_of(uploads.begin(), uploads.end(), [](const Upload& u) { return u.build_id > 0; });
    }
    return false;
}

bool invoke(const ToolOptions& tool, const std::string& program, const std::vector<std::string>& args, int seconds, ToolRun& run) {
    // Even a timeout diagnostic can contain the child's last line.
    std::string private_error;
    const platform::WipeOnExit wipe(private_error);
    return run_tool(platform::ProgramClass::Toolchain, program, args, seconds, run, private_error, tool) && run.exit_code == 0;
}

constexpr std::string_view kUnix[] = {"butler"};
constexpr std::string_view kWindows[] = {"butler.exe"};
constexpr ToolArchive kArchives[] = {
    {"macos-arm64", "https://github.com/itchio/butler/releases/download/v15.32.0/butler-darwin-arm64.zip", "butler-darwin-arm64.zip",
     "b1983cd1d0460cd39f8e6f1d6858c14f49ea0352ae34f0d40a56ffc30007399e", 9875925, 26165672, "zip", 1, "", kUnix},
    {"linux-x64", "https://github.com/itchio/butler/releases/download/v15.32.0/butler-linux-amd64.zip", "butler-linux-amd64.zip",
     "5db7b053fc9b578b86ffaf3520a12b952eb95c9225171cc5720dfbc9fe4574b3", 10599491, 27117424, "zip", 1, "", kUnix},
    {"windows-x64", "https://github.com/itchio/butler/releases/download/v15.32.0/butler-windows-amd64.zip", "butler-windows-amd64.zip",
     "3b5b0ecbdc881fb5394a9094bce13dfcfc602e9c586224b44adc9f859eaf1222", 10682772, 27237200, "zip", 1, "", kWindows}
};
constexpr ToolPart kButler{"butler", "itch.io butler", "15.32.0", "", "itch/butler/15.32.0", kArchives, {}};

bool install_butler(const std::string& archives, std::string& program, std::string& error) {
    ModuleTable table;
    table.platform = "itch";
    table.parts.push_back(kButler);
    if (const auto pins = test_tool_pins(); !pins.empty()) {
        std::string text;
        if (!platform::read_text(pins, text) || !table.read_pins(text, error)) { error = "invalid JAGE_TOOL_PINS: " + error; return false; }
    }
    const ToolPart* part = table.part("butler");
    const auto host = tool_host();
    const ToolArchive* archive = part ? archive_for_host(*part, host) : nullptr;
    if (!archive || archive->tools.empty()) { error = "no butler for " + host; return false; }
    // an MCP call uses the butler a person's run installed and installs none
    const auto tools = tool_home();
    const platform::EngineRootAccess installed(platform::EngineRoot::Toolchain, tools, false);
    std::string missing;
    bool kept = false;
    if (!quick_check_part(tools, *part, missing)) {
        if (platform::confined()) { error = "itch.io's butler is not installed (" + missing + "), and an MCP call installs no tool: run jage publish itch once in a terminal"; return false; }
        ModuleInstallOptions options;
        options.archives = archives;
        options.parts = {"butler"};
        std::vector<ModulePartReport> reports;
        if (!install_module(table, options, reports, error)) return false;
        kept = reports.front().state == "kept";
    }
    const auto root = tool_part_root(tools, *part, host);
    program = platform::join(root, std::string(archive->tools.front()));
    if (kept || !platform::is_regular_file(program)) { error = "expected the pinned butler in " + root; return false; }
    if (archive == archive_for_host(kButler, host)) {
        const std::string_view hash = host == "macos-arm64" ? "a38febba18ba80897b57596385348e019bbaf107889b4d5748bd35f64df2fffb" :
                                      host == "linux-x64" ? "85ee65c71b59412a83d83bf332faab62c2c38f0ed569c9b13dadadf9823c7129" :
                                      "c3358decbf3ac585833ce12b464c084d7049d51928fb57087a22a6fd2911bc98";
        platform::MappedFile file;
        if (!file.open(program) || core::sha256(file.bytes()).hex() != hash) { error = "cached butler failed its SHA-256 check in " + root; return false; }
    }
    // on Windows a program's name makes it one
    if (!host.starts_with("windows") && !platform::is_executable(program) && !platform::set_executable(program)) { error = "cannot mark butler executable in " + root; return false; }
    return true;
}

std::string push_failure(const ToolRun& run) {
    // Report known failure categories without copying any child output into diagnostics.
    const std::string_view output = run.output;
    if (run.timed_out) return " The upload timed out.";
    if (output.contains("Unauthorized") || output.contains("unauthorized") || output.contains("invalid API key"))
        return " Check authentication with BUTLER_API_KEY.";
    if (output.contains("Forbidden") || output.contains("forbidden")) return " Check upload permissions for this game.";
    if (output.contains("404 Not Found") || output.contains("game not found")) return " Check the account and game slugs.";
    if (output.contains("dial tcp") || output.contains("no such host") || output.contains("connection refused"))
        return " Check the network connection to itch.io.";
    return {};
}

bool publish(const Options& options, std::vector<Upload>& uploads, std::string& error) {
    ToolOptions tool;
    tool.keep = 1024 * 1024;
    auto& key = tool.environment.emplace_back("BUTLER_API_KEY", "").second;
    const platform::WipeOnExit wipe(key);
    if (!platform::read_secret("BUTLER_API_KEY", "env:BUTLER_API_KEY", key, error)) return false;
    std::string program;
    if (!install_butler(options.archives, program, error)) return false;
    for (auto& u : uploads) {
        ToolRun run;
        const platform::WipeOnExit wipe_output(run.output), wipe_stdout(run.stdout_text);
        if (!invoke(tool, program, push_args(options, u), 3600, run)) {
            error = "butler push failed for " + u.channel + "." + push_failure(run) + " Check status before retrying.";
            return false;
        }
        u.pushed = true;
    }
    ToolRun status;
    const platform::WipeOnExit wipe_output(status.output), wipe_stdout(status.stdout_text);
    if (!invoke(tool, program, status_args(options), 60, status) || !read_status(status.stdout_text, options.target, uploads)) {
        error = "pushes completed but butler status did not confirm every channel. Check status before retrying.";
        return false;
    }
    return true;
}

int cmd_publish(std::span<const std::string_view> args) {
    const bool json = std::find(args.begin(), args.end(), "--json") != args.end();
    Options options;
    std::vector<Upload> uploads;
    std::string error;
    platform::ScopedTempDir stage("itch", false);
    int code = 0;
    if (!parse(args, options, error) || !select_channels(options, uploads, error)) code = 2;
    if (code == 0) {
        for (auto& u : uploads) {
            if (prepare(u, options.public_key, stage, error)) continue;
            error = u.channel + ": " + error;
            code = 1;
            break;
        }
    }
    if (code == 0 && !options.dry_run && !publish(options, uploads, error)) code = 1;
    Array channels, warnings;
    for (const auto& u : uploads) {
        if (code && !u.pushed) continue;
        if (u.development_key) {
            const std::string warning = u.channel + " is signed with the development key, which everybody has: build with --release what you give out";
            if (!json) std::printf("warning: %s\n", warning.c_str());
            warnings.emplace_back(warning);
        }
        Object row{{"channel", Value(u.channel)}, {"version", Value(u.version)}};
        std::string line;
        if (options.dry_run) {
            line = "BUTLER_API_KEY=<redacted> " + command_line("butler", push_args(options, u));
            row.emplace_back("command", Value(line));
        } else {
            line = options.target + ":" + u.channel + (u.build_id ? " build " + std::to_string(u.build_id) : " pushed");
            row.emplace_back("build_id", u.build_id ? Value(u.build_id) : Value());
        }
        if (!json) std::puts(line.c_str());
        channels.emplace_back(std::move(row));
    }
    std::string status;
    if (!code && options.dry_run) status = "BUTLER_API_KEY=<redacted> " + command_line("butler", status_args(options));
    if (json) {
        Object result{{"target", Value(options.target)}, {"dry_run", Value(options.dry_run)}, {"channels", Value(std::move(channels))}};
        if (!warnings.empty()) result.emplace_back("warnings", Value(std::move(warnings)));
        if (!status.empty()) result.emplace_back("status", Value(status));
        if (code) result.emplace_back("error", Value(error));
        std::fputs(core::json::write_line(Value(std::move(result))).c_str(), stdout);
    } else if (code) std::puts(error.c_str());
    else if (!status.empty()) std::puts(status.c_str());
    return code;
}

}  // namespace
}  // namespace jage::build

JAGE_COMMAND("publish", "build", "verify game builds in builds/<platform> and push them to itch.io with butler, or preview the commands without uploading",
             "itch --target <user>/<game> [--channel <name>|<platform>=<name>]... [--version <x.y.z>] [--key <hex>] [--dry-run] [--archives <dir>] [--json]", &jage::build::cmd_publish, None,
             {.values = "target channel version key", .paths = "archives", .flags = "dry-run json"});
