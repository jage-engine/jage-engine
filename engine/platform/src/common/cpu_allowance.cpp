#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>

#include "jage/platform/thread.hpp"

namespace jage::platform {
namespace {

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

// at most 15 digits, so the product with 1000 stays in 64 bits
bool decimal(std::string_view s, std::uint64_t& out) noexcept {
    if (s.empty() || s.size() > 15) return false;
    std::uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
    }
    out = v;
    return true;
}

std::uint32_t millicpus(std::uint64_t quota, std::uint64_t period) noexcept {
    if (quota == 0 || period == 0) return 0;
    const std::uint64_t m = (quota * 1000 + period - 1) / period;
    return m > 0xffffffffu ? 0xffffffffu : static_cast<std::uint32_t>(m);
}

// stdio, not platform::read_text: the kernel's files report a size of 0
bool read_small_file(const std::string& path, std::string& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) return false;
    out.clear();
    char buf[4096];
    std::size_t n = 0;
    while (out.size() < 65536 && (n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return !out.empty();
}

// the smallest limit `read` finds in the folders of the cgroup and its ancestors under the mount; 0 is none
template <class Read>
auto walk_limits(const std::string& mount, std::string_view path, const Read& read) {
    decltype(read(mount)) best = 0;
    std::string dir = !path.empty() && path.front() == '/' ? std::string(path) : std::string("/");
    for (;;) {
        const auto q = read(mount + (dir == "/" ? std::string() : dir));
        if (q != 0 && (best == 0 || q < best)) best = q;
        if (dir == "/") return best;
        const std::size_t slash = dir.rfind('/');
        dir = slash == 0 || slash == std::string::npos ? std::string("/") : dir.substr(0, slash);
    }
}

std::uint32_t walk_quota(const std::string& mount, std::string_view path, bool unified) {
    return walk_limits(mount, path, [unified](const std::string& base) -> std::uint32_t {
        std::string a, b;
        if (unified) return read_small_file(base + "/cpu.max", a) ? cgroup_cpu_max_millicpus(a) : 0;
        return read_small_file(base + "/cpu.cfs_quota_us", a) && read_small_file(base + "/cpu.cfs_period_us", b) ? cgroup_cfs_millicpus(a, b) : 0;
    });
}

// a file of one byte count; "max" and v1's value for no limit (19 digits) are 0
std::uint64_t walk_bytes(const std::string& mount, std::string_view path, const char* file) {
    return walk_limits(mount, path, [file](const std::string& base) -> std::uint64_t {
        std::string text;
        std::uint64_t bytes = 0;
        return read_small_file(base + file, text) && decimal(trim(text), bytes) ? bytes : 0;
    });
}

// the v1 path of the hierarchy that holds `name` in /proc/self/cgroup's text; empty without one
std::string_view controller_path(std::string_view text, std::string_view name) noexcept {
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        const std::size_t first = line.find(':');
        const std::size_t second = first == std::string_view::npos ? first : line.find(':', first + 1);
        if (second != std::string_view::npos && second + 1 < line.size()) {
            std::string_view controllers = line.substr(first + 1, second - first - 1);
            while (!controllers.empty()) {
                const std::size_t comma = controllers.find(',');
                if (controllers.substr(0, comma) == name) return line.substr(second + 1);
                if (comma == std::string_view::npos) break;
                controllers.remove_prefix(comma + 1);
            }
        }
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    return {};
}

unsigned popcount64(std::uint64_t m) noexcept {
    unsigned n = 0;
    for (; m != 0; m &= m - 1) ++n;
    return n;
}

}  // namespace

std::uint32_t cgroup_cpu_max_millicpus(std::string_view cpu_max) noexcept {
    const std::string_view s = trim(cpu_max);
    const std::size_t space = s.find(' ');
    if (space == std::string_view::npos) return 0;
    std::uint64_t quota = 0, period = 0;
    if (!decimal(s.substr(0, space), quota) || !decimal(trim(s.substr(space + 1)), period)) return 0;
    return millicpus(quota, period);
}

std::uint32_t cgroup_cfs_millicpus(std::string_view quota_us, std::string_view period_us) noexcept {
    std::uint64_t quota = 0, period = 0;
    if (!decimal(trim(quota_us), quota) || !decimal(trim(period_us), period)) return 0;
    return millicpus(quota, period);
}

std::uint32_t job_cpu_rate_millicpus(std::uint32_t rate, unsigned system_cpus) noexcept {
    if (rate == 0 || rate > 10000 || system_cpus == 0) return 0;
    return millicpus(static_cast<std::uint64_t>(rate) * system_cpus, 10000);
}

std::uint32_t cgroup_quota_millicpus(std::string_view root, std::string_view proc_self_cgroup_file) {
    std::string cgroups;
    if (!read_small_file(std::string(proc_self_cgroup_file), cgroups)) return 0;
    const std::string mount(root);
    std::uint32_t quota = 0;
    if (const std::string_view p = cgroup_unified_path(cgroups); !p.empty()) quota = walk_quota(mount, p, true);
    // a hybrid system keeps the cpu controller in its v1 hierarchy
    if (const std::string_view p = cgroup_cpu_controller_path(cgroups); quota == 0 && !p.empty()) {
        for (const char* controllers : {"/cpu,cpuacct", "/cpu"}) {
            const std::uint32_t q = walk_quota(mount + controllers, p, false);
            if (q != 0 && (quota == 0 || q < quota)) quota = q;
        }
    }
    return quota;
}

std::uint64_t cgroup_memory_limit_bytes(std::string_view root, std::string_view proc_self_cgroup_file) {
    std::string cgroups;
    if (!read_small_file(std::string(proc_self_cgroup_file), cgroups)) return 0;
    const std::string mount(root);
    std::uint64_t limit = 0;
    if (const std::string_view p = cgroup_unified_path(cgroups); !p.empty()) limit = walk_bytes(mount, p, "/memory.max");
    if (const std::string_view p = controller_path(cgroups, "memory"); limit == 0 && !p.empty()) limit = walk_bytes(mount + "/memory", p, "/memory.limit_in_bytes");
    return limit;
}

std::optional<std::uint64_t> cgroup_memory_left_bytes(std::string_view root, std::string_view proc_self_cgroup_file) {
    std::string cgroups;
    if (!read_small_file(std::string(proc_self_cgroup_file), cgroups)) return {};
    const auto left = [](const std::string& mount, std::string_view path, const char* limit, const char* used, std::string_view idle) {
        // one more than what is left, as walk_limits takes 0 for none
        return walk_limits(mount, path, [&](const std::string& base) -> std::uint64_t {
            std::string text;
            std::uint64_t most = 0, now = 0, files = 0;
            if (!read_small_file(base + limit, text) || !decimal(trim(text), most) || most == 0) return 0;
            if (!read_small_file(base + used, text) || !decimal(trim(text), now)) return 0;
            if (read_small_file(base + "/memory.stat", text)) {
                const std::size_t at = ("\n" + text).find("\n" + std::string(idle) + " ");
                if (at != std::string::npos) (void)decimal(trim(std::string_view(text).substr(at + idle.size() + 1, text.find('\n', at) - at - idle.size() - 1)), files);
            }
            now -= std::min(now, files);
            return most - std::min(most, now) + 1;
        });
    };
    const std::string mount(root);
    std::uint64_t n = 0;
    if (const std::string_view p = cgroup_unified_path(cgroups); !p.empty()) n = left(mount, p, "/memory.max", "/memory.current", "inactive_file");
    if (const std::string_view p = controller_path(cgroups, "memory"); n == 0 && !p.empty())
        n = left(mount + "/memory", p, "/memory.limit_in_bytes", "/memory.usage_in_bytes", "total_inactive_file");
    return n != 0 ? std::optional(n - 1) : std::nullopt;
}

unsigned usable_threads(const CpuAllowance& a) noexcept {
    unsigned n = a.hardware;
    if (a.affinity != 0 && a.affinity < n) n = a.affinity;
    if (a.quota_millicpus != 0) n = std::min(n, static_cast<unsigned>((static_cast<std::uint64_t>(a.quota_millicpus) + 999) / 1000));
    return n == 0 ? 1 : n;
}

unsigned windows_affinity_cpus(std::uint64_t process_mask, std::uint64_t system_mask, unsigned system_cpus) noexcept {
    if (process_mask == 0) return 0;
    // the masks cover one processor group; a full one on a machine of several groups restricts nothing
    if (process_mask == system_mask && popcount64(system_mask) < system_cpus) return 0;
    return popcount64(process_mask);
}

std::string_view cgroup_unified_path(std::string_view text) noexcept {
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        if (line.size() > 3 && line.substr(0, 3) == "0::") return line.substr(3);
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    return {};
}

std::string_view cgroup_cpu_controller_path(std::string_view text) noexcept { return controller_path(text, "cpu"); }

}  // namespace jage::platform
