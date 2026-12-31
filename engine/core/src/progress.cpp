#include "jage/core/progress.hpp"

#include <chrono>
#include <cstdarg>
#include <mutex>
#include <string>
#include <vector>

#include "jage/core/platform_lacks.hpp"
#include "jage/core/work.hpp"
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
#include <csignal>
#endif

namespace jage::core {

namespace {
constexpr std::int64_t kStepEveryNs = 100'000'000;

std::int64_t steady_ns() noexcept { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}  // namespace

Progress::Progress(bool on, std::FILE* out, Clock clock) noexcept : on_(on), out_(out), clock_(clock != nullptr ? clock : &steady_ns) {
    started_ns_ = clock_();
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS) && defined(SIGPIPE)
    // a reader that is gone fails the write (EPIPE) instead of ending the process, as on Windows
    if (on_) (void)std::signal(SIGPIPE, SIG_IGN);
#endif
}

bool Progress::progress_requested(std::span<const std::string_view> args) noexcept {
    for (const std::string_view a : args)
        if (a == "--progress") return true;
    return false;
}

double Progress::seconds() const noexcept { return static_cast<double>(clock_() - started_ns_) / 1e9; }

bool Progress::write(const json::Value& record) {
    if (gone_) return false;
    const std::string line = json::write_line(record);
    if (std::fwrite(line.data(), 1, line.size(), out_) != line.size() || std::fflush(out_) != 0) gone_ = true;
    return !gone_;
}

bool Progress::step(std::string_view step, std::uint64_t done, std::uint64_t total) {
    if (!on_) return true;
    const std::lock_guard lock(mutex_);
    if (gone_) return false;
    const std::int64_t now = clock_();
    const bool fresh = !any_step_ || step != step_;
    const bool last = total != 0 && done == total;
    if (!fresh && !last && now - written_ns_ < kStepEveryNs) return true;
    any_step_ = true;
    step_ = std::string(step);
    written_ns_ = now;
    return write(json::Value(json::Object{{"progress", json::Value(json::Object{{"step", json::Value(step)}, {"done", json::Value(done)}, {"total", json::Value(total)}})}}));
}

bool Progress::output(std::string_view line, std::string_view subsystem) {
    if (!on_) return true;
    json::Object record{{"output", json::Value(line)}};
    if (!subsystem.empty()) record.emplace_back("subsystem", json::Value(subsystem));
    const std::lock_guard lock(mutex_);
    return write(json::Value(std::move(record)));
}

int Progress::succeed(const json::Value& result, int code) {
    const std::lock_guard lock(mutex_);
    if (on_) (void)write(json::Value(json::Object{{"ok", json::Value(true)}, {"result", result}, {"seconds", json::Value(seconds())}}));
    return code;
}

int Progress::refuse(std::string_view sentence, int code, const json::Value& result) {
    const std::lock_guard lock(mutex_);
    json::Object record{{"ok", json::Value(false)}, {"error", json::Value(sentence)}, {"seconds", json::Value(seconds())}};
    if (!result.is_null()) record.emplace_back("result", result);
    if (on_) (void)write(json::Value(std::move(record)));
    return code;
}

void Progress::print(const char* format, ...) {
    va_list args;
    va_start(args, format);
    if (!on_) {
        (void)std::vfprintf(stdout, format, args);
        va_end(args);
        return;
    }
    va_list measured;
    va_copy(measured, args);
    const int size = std::vsnprintf(nullptr, 0, format, measured);
    va_end(measured);
    std::vector<char> text(static_cast<std::size_t>(size < 0 ? 0 : size) + 1);
    (void)std::vsnprintf(text.data(), text.size(), format, args);
    va_end(args);
    std::string_view rest(text.data(), text.size() - 1);
    while (!rest.empty()) {
        const std::size_t end = rest.find('\n');
        if (const std::string_view line = rest.substr(0, end); !line.empty()) { last_line_ = std::string(line); (void)output(line); }
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
    }
}

namespace {
std::mutex g_records_mutex;
Progress* g_records = nullptr;

void report_work() noexcept {
    static thread_local bool inside = false;  // a cancel below moves the revision again
    if (inside) return;
    inside = true;
    const std::vector<WorkState> running = running_work();
    bool gone = false;
    {
        const std::lock_guard lock(g_records_mutex);
        if (g_records != nullptr && !running.empty()) gone = !g_records->step(running.front().step.empty() ? running.front().title : running.front().step, running.front().done, running.front().total);
    }
    if (gone) for (const WorkState& w : running) if (!w.cancel_asked) (void)cancel_work(w.id);
    inside = false;
}
}  // namespace

WorkRecords::WorkRecords(Progress& progress) {
    if (!progress.on()) return;
    { const std::lock_guard lock(g_records_mutex); g_records = &progress; }
    set_work_listener(&report_work);
}

WorkRecords::~WorkRecords() {
    const std::lock_guard lock(g_records_mutex);
    if (g_records == nullptr) return;
    set_work_listener(nullptr);
    g_records = nullptr;
}

}  // namespace jage::core
