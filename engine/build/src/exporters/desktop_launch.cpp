// Desktop --launch after a macOS, Windows or Linux client build (manual 28, "Desktop Build & Run").
#include "desktop_launch.hpp"

#include <cstdio>
#include <string>
#include <vector>

#include "jage/build/run_tool.hpp"
#include "jage/platform/file.hpp"

namespace jage::build::detail {
namespace {

using core::json::Value;

constexpr int kDefaultLaunchSeconds = 0;
constexpr std::size_t kOutputTailBytes = 64 * 1024;

std::string option_value(const BuildOptions& o, std::string_view name) {
    std::string value;
    for (const auto& [k, v] : o.exporter_options) if (k == name) value = v;
    return value;
}

bool parse_timeout(std::string_view text, int& out) {
    if (text.empty()) return false;
    std::uint64_t n = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        n = n * 10 + static_cast<std::uint64_t>(c - '0');
        if (n > 86400) return false;
    }
    if (n < 1 || n > 86400) return false;
    out = static_cast<int>(n);
    return true;
}

void emit_line(const BuildOptions& o, bool json, std::string_view line, bool app) {
    if (o.launch_echo) {
        o.launch_echo(line, app);
        return;
    }
    std::FILE* to = json ? stderr : stdout;
    std::fprintf(to, "%.*s\n", static_cast<int>(line.size()), line.data());
    std::fflush(to);
}

std::string resolve_executable(std::string_view platform, const BuildOptions& o, const BuildResult& r) {
    if (!r.executable.empty() && platform::is_regular_file(r.executable)) return r.executable;
    const std::string base = r.layout.empty() ? o.out : r.layout;
    if (platform == "windows") {
        const std::string exe = platform::join(base, "jage-player.exe");
        if (platform::is_regular_file(exe)) return exe;
        const std::string alt = platform::join(o.out, "jage-player.exe");
        if (platform::is_regular_file(alt)) return alt;
        return {};
    }
    if (platform == "macos" && !r.app.empty()) {
        const std::string macos_dir = platform::join(r.app, "Contents/MacOS");
        std::vector<platform::FileInfo> entries;
        if (platform::list_directory(macos_dir, entries)) {
            for (const platform::FileInfo& fi : entries) {
                if (fi.directory) continue;
                const std::string cand = platform::join(macos_dir, fi.name);
                if (platform::is_regular_file(cand)) return cand;
            }
        }
    }
    const std::string exe = platform::join(base, "jage-player");
    if (platform::is_regular_file(exe)) return exe;
    const std::string alt = platform::join(o.out, "jage-player");
    return platform::is_regular_file(alt) ? alt : std::string();
}

}  // namespace

bool desktop_check_launch_options(const BuildOptions& options, std::string_view platform, std::string& error) {
    const bool launch = !option_value(options, "launch").empty();
    const std::string timeout = option_value(options, "launch-timeout");
    if (!timeout.empty()) {
        if (!launch) {
            error = "--launch-timeout needs --launch";
            return false;
        }
        int parsed = 0;
        if (!parse_timeout(timeout, parsed)) {
            error = "--launch-timeout takes seconds, 1 to 86400";
            return false;
        }
    }
    if (!options.run_arguments.empty() && !launch) {
        error = "arguments after -- need --launch";
        return false;
    }
    if (!launch) return true;
    if (options.server) {
        error = "--launch starts the client player; server builds have no local launcher";
        return false;
    }
    if (host_platform() != platform) {
        error = "--launch for " + std::string(platform) + " runs on " + std::string(platform) + " only (this machine is " + std::string(host_platform()) + ")";
        return false;
    }
    return true;
}

bool desktop_launches(const BuildOptions& options) noexcept {
    for (const auto& [k, v] : options.exporter_options) {
        if (k == "launch" && !v.empty()) return true;
    }
    return false;
}

bool desktop_launch(std::string_view platform, std::string_view display_name, const BuildOptions& options,
                    const BuildResult& result, bool json, core::json::Object& report, int& exit_code, std::string& error) {
    exit_code = 1;
    bool launched = false;
    bool ok = false;
    std::string exe;

    if (host_platform() != platform) {
        error = "--launch for " + std::string(platform) + " runs on " + std::string(platform) + " only (this machine is " + std::string(host_platform()) + ")";
    } else {
        exe = resolve_executable(platform, options, result);
        if (exe.empty()) {
            error = "built player executable not found in " + options.out;
        } else {
            int timeout_seconds = kDefaultLaunchSeconds;
            if (const std::string t = option_value(options, "launch-timeout"); !t.empty()) (void)parse_timeout(t, timeout_seconds);
            emit_line(options, json, "launching " + exe, false);

            std::string pending;
            ToolOptions to;
            to.keep = kOutputTailBytes;
            // Stay in the caller's process tree so Operations::cancel stops the launched app.
            to.client = true;
            to.echo = [&](std::string_view chunk, const std::string&) {
                pending.append(chunk);
                for (std::size_t nl = pending.find('\n'); nl != std::string::npos; nl = pending.find('\n')) {
                    std::string_view line = std::string_view(pending).substr(0, nl);
                    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                    emit_line(options, json, line, true);
                    pending.erase(0, nl + 1);
                }
                return false;
            };
            ToolRun tr;
            std::string run_error;
            const bool ended = run_tool(platform::ProgramClass::ProjectCode, exe, options.run_arguments, timeout_seconds, tr, run_error, to);
            if (!pending.empty()) {
                if (pending.back() == '\r') pending.pop_back();
                emit_line(options, json, pending, true);
            }
            if (!ended) {
                launched = tr.timed_out;
                if (tr.timed_out) {
                    error = "the app did not exit within " + std::to_string(timeout_seconds) + " s (--launch-timeout gives it more)";
                } else {
                    error = run_error;
                }
            } else if (tr.exit_code < 0) {
                launched = true;
                error = exe + " ended without an exit code (a signal ended it)";
            } else {
                launched = true;
                exit_code = tr.exit_code;
                ok = true;
            }
        }
    }

    report = {
        {"device", Value(std::string(platform))},
        {"device_name", Value(std::string(display_name))},
        {"installed", Value(false)},
        {"launched", Value(launched)},
        {"executable", Value(exe)},
        {"exit_code", ok ? Value(exit_code) : Value()},
        {"error", Value(ok ? std::string() : error)},
    };
    return ok;
}

}  // namespace jage::build::detail
