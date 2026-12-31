// The steps of a watched run, the child's lines and the parent's reading of them (manual 04, "Watched runs").
#include "progress_steps.hpp"

#include <atomic>
#include <charconv>
#include <mutex>

#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

struct Steps {
    std::mutex mutex;
    AppendFile file;
    bool asked = false;
};
Steps& steps() {
    static Steps* s = new Steps;  // never destroyed: a step from a thread that outlives the statics still finds it
    return *s;
}
std::atomic<int> g_on{-1};  // -1: JAGE_PROGRESS_FILE not read yet

bool open_steps(Steps& s) {
    if (!s.asked) {
        s.asked = true;
        std::string path;
        const bool named = get_env("JAGE_PROGRESS_FILE", path) && !path.empty();
        const EngineRootAccess starters(EngineRoot::Platform, path);  // the file of the jage that watches this run
        g_on.store(named && s.file.open(path) ? 1 : 0, std::memory_order_release);
    }
    return g_on.load(std::memory_order_acquire) == 1;
}

}  // namespace

bool progress_steps_on() noexcept {
    const int on = g_on.load(std::memory_order_acquire);
    if (on >= 0) return on == 1;
    Steps& s = steps();
    const std::lock_guard lock(s.mutex);
    return open_steps(s);
}

void progress_step(std::string_view step) noexcept {
    if (g_on.load(std::memory_order_acquire) == 0) return;
    Steps& s = steps();
    const std::lock_guard lock(s.mutex);
    if (!open_steps(s)) return;
    const std::int64_t ms = (monotonic_ns() - process_start_ns()) / 1'000'000;
    std::string line = std::to_string(ms) + "\t";
    for (const char c : step) line += c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    line += '\n';
    (void)s.file.write(line);
}

namespace {
constexpr std::int64_t kCountedStepNs = 500'000'000;
constexpr std::string_view kDone = "done ";
}

void progress_done(int code) noexcept {
    if (progress_steps_on()) progress_step(std::string(kDone) + std::to_string(code));
}

CountedSteps::CountedSteps(std::string_view what, std::size_t count) : what_(what), count_(count) {
    if (count_ == 0 || !progress_steps_on()) return;
    progress_step(what_ + ", 0 of " + std::to_string(count_));
    next_ns_.store(monotonic_ns() + kCountedStepNs, std::memory_order_relaxed);
}

void CountedSteps::one_done() noexcept {
    const std::size_t done = done_.fetch_add(1, std::memory_order_relaxed) + 1;
    std::int64_t next = next_ns_.load(std::memory_order_relaxed);
    if (next == 0) return;  // nobody watches
    const std::int64_t now = monotonic_ns();
    if (now >= next && next_ns_.compare_exchange_strong(next, now + kCountedStepNs, std::memory_order_relaxed)) progress_step(what_ + ", " + std::to_string(done) + " of " + std::to_string(count_));
}

namespace detail {

StepWatch::StepWatch(const ProcessWatch& watch) : StepWatch(watch, monotonic_ns()) {}

StepWatch::StepWatch(const ProcessWatch& watch, std::int64_t start_ns)
    : file_(watch.progress_file), stall_ns_(watch.stall_ms * 1'000'000), start_ns_(start_ns), changed_ns_(start_ns_), idle_(start_ns, kPollMs * 1'000'000) {}

void StepWatch::take(const std::string& text, std::int64_t now) {
    if (text.size() <= size_) return;
    size_ = text.size();
    // the step that ran until now is the one seen last before
    if (now - changed_ns_ > longest_ns_) { longest_ns_ = now - changed_ns_; longest_ = last_; }
    changed_ns_ = now;
    const std::size_t nl = text.rfind('\n');
    if (nl == std::string::npos) return;
    const std::size_t prev = nl == 0 ? std::string::npos : text.rfind('\n', nl - 1);
    const std::size_t from = prev == std::string::npos ? 0 : prev + 1;
    const std::string line = text.substr(from, nl - from);
    const std::size_t tab = line.find('\t');
    if (tab == std::string::npos) return;
    std::int64_t ms = -1;
    (void)std::from_chars(line.data(), line.data() + tab, ms);
    last_ = last_step_ = line.substr(tab + 1);
    last_step_ms_ = ms;
    done_.reset();
    if (int code = 0; last_.starts_with(kDone) && std::from_chars(last_.data() + kDone.size(), last_.data() + last_.size(), code).ptr == last_.data() + last_.size()) done_ = code;
}

bool StepWatch::stalled() {
    const std::int64_t now = monotonic_ns();
    std::string text;
    if (!read_text(file_, text)) text.clear();
    return stalled(now, text);
}

bool StepWatch::stalled(std::int64_t now, const std::string& text) {
    const auto idle = idle_.sample(now, text.size() > size_);
    take(text, now);
    return stall_ns_ > 0 && idle >= stall_ns_;
}

void StepWatch::finish(ProcessResult& out) {
    const std::int64_t now = monotonic_ns();
    std::string text;
    if (read_text(file_, text)) take(text, now);
    if (now - changed_ns_ > longest_ns_) { longest_ns_ = now - changed_ns_; longest_ = last_; }
    out.ran_ms = (now - start_ns_) / 1'000'000;
    out.last_step = last_step_;
    out.last_step_ms = last_step_ms_;
    out.longest_step = longest_;
    out.longest_step_ms = longest_ns_ / 1'000'000;
}

}  // namespace detail
}  // namespace jage::platform
