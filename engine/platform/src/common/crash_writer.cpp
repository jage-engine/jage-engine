#include "crash_writer.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace crash_detail {

constinit Record g_record;

std::mutex& gate() {
    static auto* m = new std::mutex();
    return *m;
}

namespace {

std::string g_engine_folder, g_project_folder;  // under gate()

constexpr std::string_view severity_name(core::Severity s) {
    switch (s) {
        case core::Severity::Trace: return "trace";
        case core::Severity::Info: return "info";
        case core::Severity::Warning: return "warning";
        case core::Severity::Error: return "error";
        case core::Severity::Fatal: return "fatal";
    }
    return "info";
}

void write_lines(Writer& w) {
    const std::uint64_t count = core::recent_line_count();
    const std::int64_t now = core::recent_lines_clock_ns();
    core::RecentLine line;
    for (std::uint64_t n = count > core::kRecentLines ? count - core::kRecentLines : 0; n < count; ++n) {
        if (!core::recent_line(n, line)) continue;
        w.text("log ");
        w.decimal(static_cast<std::uint64_t>(std::max<std::int64_t>(0, now - line.time_ns)) / 1'000'000);
        w.put(' ');
        w.text(severity_name(line.severity));
        w.put(' ');
        for (std::size_t i = 0; i < line.subsystem_size; ++i) w.put(token_char(line.subsystem[i]) ? line.subsystem[i] : '_');
        if (line.subsystem_size == 0) w.put('-');
        w.put(' ');
        for (std::size_t i = 0; i < line.text_size; ++i) w.put(line.text[i] == '\n' || line.text[i] == '\r' ? ' ' : line.text[i]);
        w.put('\n');
    }
}

void set_line_rules() {
    static const std::vector<std::string> people = person_names();
    static const std::string machine = host_name();
    std::vector<std::string> texts;
    std::vector<core::LineName> folders, words;
    texts.reserve(people.size() + 5);
    const auto add = [&](std::vector<core::LineName>& to, std::string text, std::string_view shown) {
        if (!text.empty()) to.push_back({texts.emplace_back(std::move(text)), shown});
    };
    const auto add_folder = [&](const std::string& folder, std::string_view shown) {
        if (folder.empty()) return;
        add(folders, folder, shown);
        if (std::string real = canonical_path(folder); real != folder) add(folders, std::move(real), shown);
    };
    add_folder(g_project_folder, "<project>");
    add_folder(g_engine_folder, "<engine>");
    for (const std::string& name : people) add(words, name, "<user>");
    add(words, machine, "<host>");
    core::keep_recent_lines({folders, words});
}

void set_head(std::string_view head) {
    std::memcpy(g_record.head, head.data(), head.size());
    g_record.head_size = head.size();
}

}  // namespace

void Writer::decimal(std::uint64_t v) {
    char digits[24];
    std::size_t n = 0;
    do { digits[n++] = static_cast<char>('0' + static_cast<int>(v % 10)); v /= 10; } while (v != 0);
    while (n != 0) put(digits[--n]);
}

void Writer::signed_decimal(std::int64_t v) {
    if (v < 0) { put('-'); decimal(std::uint64_t{0} - static_cast<std::uint64_t>(v)); }
    else decimal(static_cast<std::uint64_t>(v));
}

void Writer::hex(std::uint64_t v) {
    text("0x");
    char digits[16];
    std::size_t n = 0;
    do { digits[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v != 0);
    while (n != 0) put(digits[--n]);
}

void Writer::bytes(const std::uint8_t* p, std::size_t n) {
    if (n == 0) { put('-'); return; }
    for (std::size_t i = 0; i < n; ++i) { put("0123456789abcdef"[p[i] >> 4]); put("0123456789abcdef"[p[i] & 15]); }
}

void safe_token(char* out, std::size_t capacity, const char* in, std::size_t length) {
    std::size_t n = 0;
    for (; n + 1 < capacity && n < length && in[n] != '\0'; ++n) out[n] = token_char(in[n]) ? in[n] : '_';
    if (n == 0 && capacity > 1) out[n++] = '-';
    out[n] = '\0';
}

void Stack::unresolved(const std::uintptr_t* pcs, std::size_t n) {
    used = 0;
    count = n;
    for (std::size_t f = 0; f < n; ++f) {
        of[f] = -1;
        offsets[f] = pcs[f];
    }
}

std::size_t write_text(const Fault& fault, const Stack& stack, const Memory* memory) {
    const Record& r = g_record;
    Writer w{g_record.buffer, sizeof g_record.buffer};
    w.text(std::string_view(r.head, r.head_size));
    if (r.report) {
        w.text("project ");
        w.text(r.project[r.project_at.load(std::memory_order_acquire)]);
        w.text("\nprocess ");
        w.decimal(fault.process);
        w.put(' ');
        w.decimal(r.process_start_ms);
        w.put('\n');
    }
    w.text("time ");
    w.decimal(static_cast<std::uint64_t>(fault.seconds));
    if (r.report) w.text(fault.signal == "SIGABRT" ? "\nreason abort" : "\nreason fault");
    w.text("\nsignal ");
    w.decimal(fault.number);
    w.put(' ');
    w.text(fault.signal);
    w.text("\ncode ");
    w.signed_decimal(fault.code);
    w.text("\naddress ");
    w.hex(fault.address);
    w.text("\nthread ");
    w.decimal(fault.thread);
    w.put(' ');
    w.text(fault.thread_name);
    w.put('\n');
    if (r.report && memory != nullptr) {
        w.text("memory ");
        w.decimal(memory->free);
        w.put(' ');
        w.decimal(memory->used);
        w.text("\nlog-left-out ");
        w.decimal(core::game_lines_left_out());
        w.put('\n');
    }
    for (std::size_t m = 0; m < stack.used; ++m) {
        w.text("module ");
        w.decimal(m);
        w.put(' ');
        w.text(stack.modules[m].name);
        w.put(' ');
        w.bytes(stack.modules[m].id, stack.modules[m].id_size);
        w.put('\n');
    }
    for (std::size_t f = 0; f < stack.count; ++f) {
        w.text("frame ");
        w.signed_decimal(stack.of[f]);
        w.put(' ');
        w.hex(stack.offsets[f]);
        w.put('\n');
    }
    if (r.report && memory != nullptr) write_lines(w);
    w.text("end\n");
    return w.size < w.capacity ? w.size : 0;
}

void report_file_name(Writer& w, std::int64_t seconds, std::string_view role, std::uint64_t process) {
    const std::int64_t days = seconds / 86400, day = seconds % 86400;
    const std::int64_t shifted = days + 719468, era = shifted / 146097, of_era = shifted % 146097;
    const std::int64_t year_of_era = (of_era - of_era / 1460 + of_era / 36524 - of_era / 146096) / 365;
    const std::int64_t of_year = of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100), part = (5 * of_year + 2) / 153;
    const int month = static_cast<int>(part < 10 ? part + 3 : part - 9);
    w.decimal(static_cast<std::uint64_t>(year_of_era + era * 400 + (month <= 2 ? 1 : 0)));
    w.two_digits(month);
    w.two_digits(static_cast<int>(of_year - (153 * part + 2) / 5 + 1));
    w.put('T');
    w.two_digits(static_cast<int>(day / 3600));
    w.two_digits(static_cast<int>(day / 60 % 60));
    w.two_digits(static_cast<int>(day % 60));
    w.text("Z-");
    w.text(role);
    w.put('-');
    w.decimal(process);
    w.text(kCrashReportNew);
}

bool fits(const CrashIdentity& identity) { return token(identity.build, kIdentityBytes) && token(identity.engine, kIdentityBytes) && token(identity.platform, kIdentityBytes); }

bool fits(const CrashReportStart& start, std::size_t folder_capacity) {
    if (start.folder.empty() || start.folder.size() >= folder_capacity || start.folder.find('\0') != std::string::npos || !is_absolute(start.folder)) return false;
    return token(start.command, kIdentityBytes) && fits(CrashIdentity{start.build, start.engine, start.platform});
}

void begin(const CrashIdentity& identity) {
    g_record.report = false;
    core::stop_recent_lines();
    set_head("jage-crash 1\nbuild " + identity.build + "\nengine " + identity.engine + "\nplatform " + identity.platform + "\n");
}

void begin(const CrashReportStart& start) {
    Record& r = g_record;
    r.report = true;
    r.role = crash_role_name(start.role);
    r.process_start_ms = process_start_ms();
    set_head("jage-crash 2\nrole " + std::string(r.role) + "\ncommand " + start.command + "\nbuild " + start.build + "\nengine " + start.engine + "\nplatform " + start.platform + "\n");
    g_engine_folder = start.engine_folder;
    set_line_rules();
    trim_crash_reports(start.folder, kCrashReportsKept);
}

void end() { core::stop_recent_lines(); }

void add_full_name(std::vector<std::string>& names, std::string_view full) {
    names.emplace_back(full);
    for (std::size_t blank = full.find(' '); blank != full.npos; blank = full.find(' ')) {
        names.emplace_back(full.substr(0, blank));
        full.remove_prefix(blank + 1);
    }
    names.emplace_back(full);
}

std::uint64_t process_start_ms() {
    static const auto ms = static_cast<std::uint64_t>((wall_ns() - (monotonic_ns() - process_start_ns())) / 1'000'000);
    return ms;
}

std::string project_name() {
    const std::string_view name = g_record.project[g_record.project_at.load(std::memory_order_acquire)];
    return name == "-" ? std::string() : std::string(name);
}

}  // namespace crash_detail

void set_crash_project(std::string_view folder, std::string_view shown) {
    using namespace crash_detail;
    const std::lock_guard lock(gate());
    Record& r = g_record;
    if (folder == g_project_folder) return;
    g_project_folder = folder;
    const bool readable = core::valid_utf8(shown.empty() ? folder : shown);
    std::string name;
    for (const char c : shown.empty() ? file_name(folder) : shown) {
        const auto byte = static_cast<unsigned char>(c);
        name += byte < 32 || byte == 127 ? ' ' : byte >= 0x80 && !readable ? '?' : c;
    }
    name.resize(core::utf8_prefix(name, kProjectBytes));
    if (name.empty()) name = "-";
    const int next = 1 - r.project_at.load(std::memory_order_relaxed);
    std::memcpy(r.project[next], name.c_str(), name.size() + 1);
    r.project_at.store(next, std::memory_order_release);
    if (r.report && crash_capture_armed()) set_line_rules();
    note_due();
}

}  // namespace jage::platform
