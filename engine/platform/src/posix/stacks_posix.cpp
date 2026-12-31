// macOS asks the system's sampler for a child's stacks, Linux the child's own threads (manual 04, "Stacks of a child that stands").
#include "../common/process_stacks.hpp"
#include "jage/core/apple_system.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

#include <algorithm>

#if JAGE_STACK_REQUESTS
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <map>
#include <unordered_map>

#include "jage/platform/crash_view.hpp"
#include "open_file.hpp"
#endif

namespace jage::platform::detail {

#if JAGE_OS_MACOS

ProcessStacks read_process_stacks(std::uint32_t pid, std::intptr_t, const std::string& file) {
    constexpr int kLimitMs = 60'000;
    ProcessStacks out;
    const std::string id = std::to_string(pid), sampled = file + ".sample";
    // one second of every thread, a look every 10 ms; the names are read first, as the child may end meanwhile
    const std::string_view args[] = {id, "1", "10", "-mayDie", "-file", sampled};
    Process sampler;
    if (!sampler.start(ProgramClass::Toolchain, "/usr/bin/sample", args, {}, true)) { out.error = "/usr/bin/sample does not start"; return out; }
    sampler.close_stdin();
    std::string said;
    const std::int64_t end = monotonic_ns() + std::int64_t{kLimitMs} * 1'000'000;
    bool more = true, more_errors = true;
    while ((more || more_errors) && monotonic_ns() < end) {
        if (more) more = sampler.read(said, 100);
        if (more_errors) more_errors = sampler.read_stderr(said, more ? 0 : 100);
    }
    const int code = sampler.wait(static_cast<int>(std::max<std::int64_t>((end - monotonic_ns()) / 1'000'000, 0)));
    if (!sampler.exited()) {
        sampler.kill();
        (void)sampler.wait();
        out.error = "/usr/bin/sample did not end within " + std::to_string(kLimitMs / 1000) + " s";
    }
    if (!read_text(sampled, out.text) || out.text.empty()) {
        while (!said.empty() && (said.back() == '\n' || said.back() == '\r')) said.pop_back();
        if (out.error.empty()) out.error = "/usr/bin/sample wrote nothing (exit code " + std::to_string(code) + ")" + (said.empty() ? "" : ": " + said.substr(0, 500));
    }
    (void)remove_file(sampled);
    return out;
}

#elif JAGE_STACK_REQUESTS

namespace {

// a file of /proc, which has no size
std::string proc_text(const std::string& path, std::size_t limit = std::size_t{8} << 20) {
    std::string out;
    const int fd = open_file(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return out;
    char part[16384];
    while (out.size() < limit) {
        const ssize_t got = ::read(fd, part, sizeof part);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        out.append(part, static_cast<std::size_t>(got));
    }
    (void)::close(fd);
    return out;
}

template <class F> void each_line(std::string_view text, F&& f) {
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        f(text.substr(0, end));
        if (end == std::string_view::npos) return;
        text.remove_prefix(end + 1);
    }
}

std::string_view word(std::string_view& line) {
    while (line.starts_with(' ')) line.remove_prefix(1);
    const std::string_view w = line.substr(0, line.find(' '));
    line.remove_prefix(w.size());
    return w;
}

std::uint64_t hex(std::string_view text) {
    if (text.starts_with("0x")) text.remove_prefix(2);
    std::uint64_t v = 0;
    (void)std::from_chars(text.data(), text.data() + text.size(), v, 16);
    return v;
}

// Whether the program has a handler for the request: without one the signal would end it.
bool answers(const std::string& status) {
    bool caught = false;
    each_line(status, [&](std::string_view line) {
        if (!line.starts_with("SigCgt:")) return;
        line.remove_prefix(7);
        while (line.starts_with(' ') || line.starts_with('\t')) line.remove_prefix(1);
        caught = (hex(line) >> (stack_request_signal() - 1) & 1u) != 0;
    });
    return caught;
}

// Where one file's image lies: a mapping of the file's start begins it, the mappings of the same file after it belong to it.
struct Image {
    std::uint64_t base = 0, start = 0, end = 0;
    std::string path;
};
std::vector<Image> images(const std::string& maps) {
    std::vector<Image> out;
    std::uint64_t base = 0;
    std::string of;
    each_line(maps, [&](std::string_view line) {
        const std::string_view range = word(line), rights = word(line), offset = word(line);
        (void)word(line);
        (void)word(line);
        while (line.starts_with(' ')) line.remove_prefix(1);
        const std::size_t dash = range.find('-');
        if (dash == std::string_view::npos || !line.starts_with('/')) return;
        const std::uint64_t start = hex(range.substr(0, dash));
        if (hex(offset) == 0 || of != line) { base = start; of = line; }
        if (rights.find('x') != std::string_view::npos) out.push_back({base, start, hex(range.substr(dash + 1)), of});
    });
    return out;
}

// "S in futex_wait_queue": the state's letter and the place in the kernel, where it tells one
std::string state_of(const std::string& task) {
    const std::string stat = proc_text(task + "/stat"), place = proc_text(task + "/wchan");
    const std::size_t name_end = stat.rfind(')');
    if (name_end == std::string::npos || name_end + 2 >= stat.size()) return {};
    std::string out(1, stat[name_end + 2]);
    if (!place.empty() && place != "0") out += " in " + place;
    return out;
}

}  // namespace

ProcessStacks read_process_stacks(std::uint32_t pid, std::intptr_t, const std::string& file) {
    constexpr std::int64_t kAnswerNs = 3'000'000'000;
    ProcessStacks out;
    const std::string process = "/proc/" + std::to_string(pid), answered = file + ".raw";
    (void)remove_file(answered);
    std::vector<FileInfo> tasks;
    if (!list_directory(process + "/task", tasks) || tasks.empty()) { out.error = process + "/task cannot be read"; return out; }
    for (const FileInfo& t : tasks) {
        ThreadStack s;
        if (std::from_chars(t.name.data(), t.name.data() + t.name.size(), s.id).ec != std::errc()) continue;
        const std::string task = process + "/task/" + t.name;
        s.name = proc_text(task + "/comm");
        while (!s.name.empty() && s.name.back() == '\n') s.name.pop_back();
        s.state = state_of(task);
        out.threads.push_back(std::move(s));
    }
    std::sort(out.threads.begin(), out.threads.end(), [](const ThreadStack& a, const ThreadStack& b) { return a.id < b.id; });
    if (!answers(proc_text(process + "/status"))) { out.error = "the functions: the program answers no request for its stacks"; return out; }
    std::size_t asked = 0;
    for (const ThreadStack& t : out.threads) asked += ::syscall(SYS_tgkill, static_cast<pid_t>(pid), static_cast<pid_t>(t.id), stack_request_signal()) == 0 ? 1u : 0u;
    std::string raw;
    for (const std::int64_t end = monotonic_ns() + kAnswerNs;;) {
        raw = proc_text(answered);
        if (static_cast<std::size_t>(std::count(raw.begin(), raw.end(), '\n')) >= asked || monotonic_ns() >= end) break;
        sleep_ns(20'000'000);
    }
    (void)remove_file(answered);

    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> stacks;
    each_line(raw, [&](std::string_view line) {
        std::uint64_t id = 0;
        const std::string_view first = word(line);
        (void)std::from_chars(first.data(), first.data() + first.size(), id);
        std::vector<std::uint64_t>& pcs = stacks[id];
        if (!pcs.empty()) return;
        for (std::string_view at = word(line); !at.empty(); at = word(line)) pcs.push_back(hex(at));
    });
    // each address once: the first frame of the report stays empty, since a name is looked up one byte before a return address
    const std::vector<Image> mapped = images(proc_text(process + "/maps"));
    CrashReport report;
    report.frames.push_back({});
    std::vector<std::string> files;
    std::map<std::uint64_t, std::size_t> at_frame;
    std::map<std::pair<std::uint64_t, std::string>, std::int32_t> modules;
    for (const auto& [id, pcs] : stacks)
        for (const std::uint64_t pc : pcs) {
            if (!at_frame.emplace(pc, report.frames.size()).second) continue;
            CrashFrame frame{-1, pc};
            const auto in = std::find_if(mapped.begin(), mapped.end(), [pc](const Image& i) { return pc >= i.start && pc < i.end; });
            if (in != mapped.end()) {
                const auto [m, added] = modules.emplace(std::pair(in->base, in->path), static_cast<std::int32_t>(report.modules.size()));
                if (added) {
                    report.modules.push_back({std::string(file_name(in->path)), symbol_file_id(in->path)});
                    files.push_back(in->path);
                }
                frame = {m->second, pc - in->base};
            }
            report.frames.push_back(frame);
        }
    const std::vector<std::string> names = name_crash_frames(report, files);
    std::size_t silent = 0;
    for (ThreadStack& t : out.threads) {
        const auto s = stacks.find(t.id);
        if (s == stacks.end()) { t.state += (t.state.empty() ? "" : ", ") + std::string("gave no answer"); ++silent; continue; }
        for (const std::uint64_t pc : s->second) {
            const std::size_t i = at_frame[pc];
            char offset[20] = {};
            const auto end = std::to_chars(offset, offset + sizeof offset, report.frames[i].offset, 16);
            const std::string place(offset, end.ptr);
            if (report.frames[i].module < 0) { t.frames.push_back("0x" + place + "  (code made at run time)"); continue; }
            t.frames.push_back(report.modules[static_cast<std::size_t>(report.frames[i].module)].name + " + 0x" + place + (names[i].empty() ? "" : "  " + names[i]));
        }
    }
    if (silent != 0) out.error = "the functions of " + std::to_string(silent) + " threads: they gave no answer within " + std::to_string(kAnswerNs / 1'000'000'000) + " s";
    return out;
}

#else

ProcessStacks read_process_stacks(std::uint32_t, std::intptr_t, const std::string&) {
    ProcessStacks out;
    out.error = "this system shows no other process's stacks";
    return out;
}

#endif

}  // namespace jage::platform::detail
