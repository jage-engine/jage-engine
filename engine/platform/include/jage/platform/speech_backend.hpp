#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/speech.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The seam between the speech thread and a system's synthesiser (manual 04, "Text to speech"); a port registers its own.
namespace jage::platform::speech {

struct Request {
    UtteranceId id = 0;
    std::string text;
    std::string voice;  // a Voice::id of the ready snapshot, empty: the system's default voice
    float rate = 1.0f, pitch = 1.0f, volume = 1.0f;
};

struct Capabilities {
    bool word_events = false;
    PauseKind pause = PauseKind::InPlace;
};

// Every call comes from the speech thread; none may wait for a callback of the system.
class SystemBackend {
public:
    virtual ~SystemBackend() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;  // "avfoundation", ...
    virtual void open() = 0;   // ends with report_ready or report_unavailable, now or later
    virtual void start(const Request& r) = 0;
    virtual void stop() = 0;   // ends the utterance in flight; what is reported for it afterwards is dropped
    [[nodiscard]] virtual bool pause() = 0;
    [[nodiscard]] virtual bool resume() = 0;
    // Loads `voice` (a Voice::id, empty: the default) so its first utterance starts at once; ends with report_warmed.
    virtual void warm(const std::string& voice);
    virtual void pump() {}  // the backend's own work, run on the speech thread after its report_wake()
    virtual void close() = 0;
};

using SystemBackendFactory = std::unique_ptr<SystemBackend> (*)();
// A port's backend in place of the build's own, with its static name; called from its external registration, before the first use.
void register_system_backend(std::string_view name, SystemBackendFactory factory) noexcept;

// The open() being called (speech thread); a backend hands it to the reports below that its other threads make later,
// so a report of a closed instance is dropped. 0 in a report: the instance open now.
[[nodiscard]] std::uint64_t open_generation() noexcept;

// Reports, from any thread, also from inside a call above: each only posts to the speech thread's mailbox.
void report_ready(const Capabilities& caps, std::vector<Voice> voices, std::uint64_t generation = 0);
void report_unavailable(std::string reason, std::uint64_t generation = 0);
void report_started(UtteranceId id);
void report_word16(UtteranceId id, std::uint32_t offset16, std::uint32_t length16);  // UTF-16 code units of the text
void report_word8(UtteranceId id, std::uint32_t offset, std::uint32_t length);       // UTF-8 bytes of the text
void report_finished(UtteranceId id);
void report_stopped(UtteranceId id);  // the system ended it on its own: reads as Stopped
void report_failed(UtteranceId id, Failure failure, std::string reason);
void report_warmed(std::uint64_t generation = 0);  // the voice of the last warm() is loaded
void report_wake(std::uint64_t generation = 0);    // the backend has work for its pump() on the speech thread (a system event it waits for)

}  // namespace jage::platform::speech

JAGE_FP_STRICT_END
