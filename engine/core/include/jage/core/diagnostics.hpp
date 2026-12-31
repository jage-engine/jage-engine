#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <source_location>
#include <string_view>

#include "jage/core/lifetime.hpp"

namespace jage::core {

// The diagnostics channel: engine code never writes to a console, the host decides where messages land (manual 02).
enum class Severity : std::uint8_t { Trace, Info, Warning, Error, Fatal };

struct Diagnostic {
    Severity severity;
    std::string_view subsystem;  // e.g. "core", "rhi", "ecs"
    std::string_view message;
    std::source_location where;
};

using DiagnosticSink = void (*)(const Diagnostic&, void* user);

// Installs the host's sink. nullptr restores the default sink, which drops everything except
// Fatal, so a subsystem running without a host (unit tests, bake) stays silent by default.
void set_diagnostic_sink(DiagnosticSink sink, void* user) noexcept;
// The sink installed now and its user pointer: a host that chains to it and puts it back afterwards (the player, chapter 26).
[[nodiscard]] DiagnosticSink diagnostic_sink(void** user = nullptr) noexcept;
// As set_diagnostic_sink with the counts kept. A sink and its user are published as one pair: emit never sees one without the other.
// It returns once no other thread's call of the replaced pair runs (a call on this thread goes on), so its user may be freed then.
void replace_diagnostic_sink(DiagnosticSink sink, void* user) noexcept;

// One listener beside the sink, called after it on the emitting thread; no sink change removes it, null does. Same pairing and return rule.
using DiagnosticListener = void (*)(const Diagnostic&, void* user, void* context);
void set_diagnostic_listener(DiagnosticListener listener, void* user, void* context) noexcept;

void emit(Severity severity, std::string_view subsystem, std::string_view message,
          std::source_location where = std::source_location::current()) noexcept;

// Counters the test harness and the profiler read; reset by set_diagnostic_sink.
struct DiagnosticCounts {
    std::uint64_t trace, info, warning, error, fatal;
};
[[nodiscard]] DiagnosticCounts diagnostic_counts() noexcept;
// The rhi's refusal of a push shorter than its pipeline's push block starts with this; the test harness and `jage test-scene` fail on one.
inline constexpr std::string_view kShortPushPrefix = "push_constants: a short push: ";
[[nodiscard]] std::uint64_t short_pushes() noexcept;  // rhi messages starting with kShortPushPrefix, never reset
[[nodiscard]] std::uint64_t errors_emitted() noexcept;  // Error and Fatal messages on any thread, never reset

class ThreadErrorScope {
public:
    ThreadErrorScope() noexcept;
    ~ThreadErrorScope();
    ThreadErrorScope(const ThreadErrorScope&) = delete;
    ThreadErrorScope& operator=(const ThreadErrorScope&) = delete;
    [[nodiscard]] std::uint64_t errors() const noexcept { return errors_.load(std::memory_order_acquire); }
    // empty until the first message is complete
    [[nodiscard]] std::string_view first_error() const noexcept JAGE_LIFETIMEBOUND { return first_ready_.load(std::memory_order_acquire) ? std::string_view{first_, first_size_} : std::string_view{}; }
    [[nodiscard]] std::string_view first_subsystem() const noexcept JAGE_LIFETIMEBOUND { return first_ready_.load(std::memory_order_acquire) ? std::string_view{subsystem_, subsystem_size_} : std::string_view{}; }
private:
    friend void emit(Severity, std::string_view, std::string_view, std::source_location) noexcept;
    void record(std::string_view subsystem, std::string_view message) noexcept;
    ThreadErrorScope* previous_ = nullptr;
    std::atomic<std::uint64_t> errors_{0};
    std::atomic<bool> first_taken_{false};  // one emitter writes the first message
    std::atomic<bool> first_ready_{false};  // and publishes it
    char first_[255] = {};
    std::size_t first_size_ = 0;
    char subsystem_[32] = {};
    std::size_t subsystem_size_ = 0;
};

class ErrorScopeBinding {
public:
    explicit ErrorScopeBinding(ThreadErrorScope* scope) noexcept;
    ~ErrorScopeBinding();
    ErrorScopeBinding(const ErrorScopeBinding&) = delete;
    ErrorScopeBinding& operator=(const ErrorScopeBinding&) = delete;
private:
    ThreadErrorScope* previous_;
};

// Longest prefix of at most `limit` bytes that does not end inside a UTF-8 sequence.
[[nodiscard]] std::size_t utf8_prefix(std::string_view text, std::size_t limit) noexcept;
// Well-formed UTF-8: no overlong form, no surrogate, nothing past U+10FFFF.
[[nodiscard]] bool valid_utf8(std::string_view s) noexcept;


}  // namespace jage::core
