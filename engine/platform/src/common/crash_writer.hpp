#pragma once
// What the POSIX and the Windows handler share: the text of a record, made without an allocation, a lock or a call that may take one.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "crash_text.hpp"
#include "jage/platform/crash.hpp"

namespace jage::platform::crash_detail {

using namespace crash_text;

struct Module {
    std::uintptr_t base = 0;
    char name[kNameBytes] = {};
    std::uint8_t id[kIdBytes] = {};
    std::size_t id_size = 0;
};

struct Writer {
    char* data;
    std::size_t capacity, size = 0;
    void put(char c) { if (size < capacity) data[size++] = c; }
    void text(const char* s) { while (*s != '\0') put(*s++); }
    void text(std::string_view s) { for (const char c : s) put(c); }
    void decimal(std::uint64_t v);
    void signed_decimal(std::int64_t v);
    void hex(std::uint64_t v);
    void bytes(const std::uint8_t* p, std::size_t n);
    void two_digits(int v) { put(static_cast<char>('0' + v / 10 % 10)); put(static_cast<char>('0' + v % 10)); }
};

// Copies `in` into `out` with every byte outside the token set as '_', "-" when empty.
void safe_token(char* out, std::size_t capacity, const char* in, std::size_t length);

// Whose record it is, set at install while nothing is armed.
struct Record {
    bool report = false;  // version 2, named after its time and role
    std::string_view role;
    std::uint64_t process_start_ms = 0;
    char head[6 * kIdentityBytes + 64] = {};
    std::size_t head_size = 0;
    // two, so a new project never changes the name a crash is reading
    char project[2][kProjectBytes + 1] = {{'-'}, {'-'}};
    std::atomic<int> project_at{0};
    char buffer[32768] = {};
};
extern Record g_record;
std::mutex& gate();  // held by install, remove and a project's change

struct Fault {
    std::int64_t seconds = 0, code = 0;
    std::uint64_t number = 0, address = 0, thread = 0, process = 0;
    std::string_view signal;
    const char* thread_name = "-";
};
struct Stack {
    Module modules[kMaxModules];
    std::size_t used = 0, count = 0;
    std::int32_t of[kMaxFrames];
    std::uint64_t offsets[kMaxFrames];
    // every frame an absolute address
    void unresolved(const std::uintptr_t* pcs, std::size_t n);
};
struct Memory {
    std::uint64_t free = 0, used = 0;
};
// The whole text into g_record.buffer; its size, 0 when it did not fit. `memory` adds a report's memory and last lines.
std::size_t write_text(const Fault& fault, const Stack& stack, const Memory* memory);
// "<UTC time>-<role>-<process>.new.txt"; the calendar by hand, since gmtime may take a lock.
void report_file_name(Writer& w, std::int64_t seconds, std::string_view role, std::uint64_t process);

// The two forms of a start: false for a bad argument. The caller holds gate() and has disarmed the handler.
[[nodiscard]] bool fits(const CrashIdentity& identity);
[[nodiscard]] bool fits(const CrashReportStart& start, std::size_t folder_capacity);
void begin(const CrashIdentity& identity);
void begin(const CrashReportStart& start);
void end();
// The signed-in person's names, which no line of a report has.
std::vector<std::string> person_names();
void add_full_name(std::vector<std::string>& names, std::string_view full);  // and each of its words
[[nodiscard]] Memory memory_now() noexcept;  // zero where nothing reports

// The held run of crash_run.cpp and the report it becomes.
[[nodiscard]] std::uint64_t process_start_ms();
[[nodiscard]] std::string project_name();
void note_due() noexcept;
[[nodiscard]] std::string run_text(const CrashReport& run);
[[nodiscard]] bool parse_run(std::string_view text, CrashReport& out);
[[nodiscard]] std::string ended_text(const CrashReport& run);

}  // namespace jage::platform::crash_detail
