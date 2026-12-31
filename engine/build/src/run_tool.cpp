#include "jage/build/run_tool.hpp"

#include <cstdint>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {

namespace {
std::string quoted(std::string_view a) {
    if (!a.empty() && a.find_first_of(" \"'\\$`") == std::string_view::npos) return std::string(a);
    std::string out = "'";
    for (const char c : a) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

bool batch_file(std::string_view program) {
    if (program.size() < 4) return false;
    std::string tail(program.substr(program.size() - 4));
    for (char& c : tail) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return tail == ".bat" || tail == ".cmd";
}

// JAGE_TEST_ADB and JAGE_TEST_XCRUN name the only program a test reaches a device through, or a copy of it (manual 01, "Devices in tests")
bool device_tool_allowed(std::string_view program, std::span<const std::string> args, std::string& error) {
    const std::string_view name = platform::file_name(program);
    const bool adb = name == "adb" || name == "adb.exe";
    if (!adb && (name != "xcrun" || args.empty() || args[0] != "devicectl")) return true;
    const char* variable = adb ? "JAGE_TEST_ADB" : "JAGE_TEST_XCRUN";
    std::string only, file(program);
    if (!platform::get_env(variable, only)) return true;
    if (!adb) {
        std::string developer;
        file = platform::get_env("DEVELOPER_DIR", developer) && !developer.empty() ? platform::join(developer, "usr/bin/xcrun") : std::string("the selected Xcode's xcrun");
    }
    std::vector<std::uint8_t> allowed, given;
    if (platform::read_file(only, allowed) && platform::read_file(file, given) && !allowed.empty() && allowed == given) return true;
    error = file + " was not started: " + variable + " allows " + only + " and no other program to reach a device from a test";
    return false;
}
}  // namespace

std::string command_line(std::string_view program, std::span<const std::string> args) {
    std::string out = quoted(program);
    for (const std::string& a : args) out += " " + quoted(a);
    return out;
}

std::string last_line(std::string_view text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.remove_suffix(1);
    const std::size_t at = text.rfind('\n');
    return std::string(at == std::string_view::npos ? text : text.substr(at + 1));
}

bool run_tool(platform::ProgramClass program_class, std::string_view program, std::span<const std::string> args, int seconds, ToolRun& out, std::string& error, const ToolOptions& options) {
    out = ToolRun{};
    if (batch_file(program)) {
        error = "cannot run " + std::string(program) + ": cmd.exe reads a .bat or .cmd program's line again by rules of its own; call the program it runs";
        return false;
    }
    if (!device_tool_allowed(program, args, error)) return false;
    const auto stopped = [&] { return options.stop != nullptr && options.stop->load(std::memory_order_acquire); };
    if (stopped()) { error = command_line(program, args) + " was not started: the caller stopped"; return false; }
    const std::vector<std::string_view> a(args.begin(), args.end());
    platform::Process p;
    if (!p.start(program_class, program, a, options.working_directory, true, options.environment, options.server_start ? platform::ProcessTree::ServerStart : options.client ? platform::ProcessTree::Client : platform::ProcessTree::Whole, options.exact_environment)) {
        error = "cannot start " + command_line(program, args);
        return false;
    }
    p.close_stdin();
    const std::int64_t until = seconds > 0 ? platform::monotonic_ns() + static_cast<std::int64_t>(seconds) * 1'000'000'000 : 0;
    std::int64_t grace = 0;
    bool out_open = true, err_open = true;
    const auto tail = [&](std::string& text) {
        // a long run keeps only its tail: what the exit line and an error read
        if (options.keep != 0 && text.size() > 2 * options.keep) text.erase(0, text.size() - options.keep);
    };
    while (out_open || err_open) {
        std::string chunk, err_chunk;
        if (out_open) out_open = p.read(chunk, err_open ? 100 : 200);
        if (err_open) err_open = p.read_stderr(err_chunk, out_open ? 0 : 200);
        out.stdout_text += chunk;
        tail(out.stdout_text);
        chunk += err_chunk;
        if (!chunk.empty()) {
            out.output += chunk;
            tail(out.output);
            if (options.echo && options.echo(chunk, out.output) && grace == 0) grace = platform::monotonic_ns() + static_cast<std::int64_t>(options.stop_seconds) * 1'000'000'000;
        }
        if (!out_open && !err_open) break;
        if (stopped()) {
            p.kill();
            (void)p.wait(5000);
            error = command_line(program, args) + " was stopped: the caller stopped";
            return false;
        }
        if (grace != 0 && platform::monotonic_ns() >= grace) {
            p.kill();
            out.exit_code = p.wait(5000);
            out.stopped = true;
            return true;
        }
        if (seconds > 0 && platform::monotonic_ns() > until) {
            p.kill();
            (void)p.wait(5000);
            out.timed_out = true;
            error = command_line(program, args) + " did not end within " + std::to_string(seconds) + " s and was stopped" +
                    (out.output.empty() ? std::string(", without output") : ", its last line: " + last_line(out.output));
            return false;
        }
    }
    out.exit_code = p.wait(10000);
    return true;
}

}  // namespace jage::build
