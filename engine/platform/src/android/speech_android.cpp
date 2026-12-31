// Text-to-speech on Android through TextToSpeech in the shell's JageSpeech (manual 04, "Text to speech"); every Java call goes through platform::java.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/thread.hpp"

#include "../common/speech_internal.hpp"

namespace jage::platform::speech::detail {
namespace {

namespace jv = jage::platform::java;

constexpr std::string_view kClass = "io.jage.shell.JageSpeech";
constexpr std::size_t kWaiterStack = std::size_t{256} << 10;

std::string java_error(std::string_view what) {
    const jv::Error& e = jv::last_error();
    std::string out = std::string(what) + ": " + std::string(jv::status_name(e.status));
    if (!e.exception_class.empty()) out += " " + e.exception_class;
    if (!e.message.empty()) out += " " + e.message;
    return out;
}

class AndroidBackend final : public SystemBackend {
public:
    ~AndroidBackend() override { close(); }
    std::string_view name() const noexcept override { return "android"; }

    void open() override {
        generation_ = open_generation();
        flight_ = {};
        ready_ = false;
        warm_key_ = 0;
        jv::Handle cls = 0;
        const jv::Status found = jv::find_class(kClass, cls);
        const jv::Ref cls_ref(cls);
        if (found == jv::Status::NoClass) return report_unavailable("player.speech is false in project.json: the APK carries no speech shell", generation_);
        if (found != jv::Status::Ok) return report_unavailable(java_error("JageSpeech"), generation_);
        if (!resolve(cls)) return report_unavailable(java_error("JageSpeech's methods"), generation_);
        jv::Handle activity = 0;
        if (jv::activity(activity) != jv::Status::Ok) return report_unavailable(java_error("the activity"), generation_);
        const jv::Ref activity_ref(activity);
        const jv::Value context = jv::Value::object(activity);
        jv::Result made;
        if (jv::call(make_, 0, {&context, 1}, made) != jv::Status::Ok) return report_unavailable(java_error("new JageSpeech"), generation_);
        speech_ = jv::Ref(made.as_object());
        {
            const std::lock_guard lock(mutex_);
            entries_.clear();
            lost_.clear();
            closing_ = false;
        }
        if (!start_thread_with_stack(ThreadKind::Service, kWaiterStack, &AndroidBackend::wait_entries, this, waiter_)) {
            close_java();
            report_unavailable("the speech listener thread did not start", generation_);
        }
    }

    void start(const Request& r) override {
        request_ = r;
        flight_ = {};
        flight_.id = r.id;
        speak_from(0);
    }

    void stop() override {
        flight_ = {};
        if (speech_.get() != 0) stop_java();
    }

    // Stops the audio at once; resume() speaks again from the start of the last reported word (PauseKind::AtWord).
    bool pause() override {
        if (flight_.id == 0 || flight_.key == 0) return false;
        flight_.key = 0;
        stop_java();
        return true;
    }

    bool resume() override {
        if (flight_.id == 0 || flight_.key != 0) return false;
        speak_from(flight_.word16);
        return true;
    }

    // Synthesises one word of the voice into a file; its end (or a speak() that flushes it) reports the warm-up done.
    void warm(const std::string& voice) override {
        warm_key_ = ++next_key_;
        const jv::Value args[] = {jv::Value::long_(warm_key_), jv::Value::string(std::string_view(voice))};
        jv::Result r;
        if (jv::call(warm_, speech_.get(), args, r) != jv::Status::Ok || r.as_integer() != 0) {
            warm_key_ = 0;
            report_warmed(generation_);
        }
    }

    void pump() override {
        std::vector<AndroidEntry> taken;
        std::string lost;
        {
            const std::lock_guard lock(mutex_);
            taken.swap(entries_);
            lost = lost_;
        }
        for (const AndroidEntry& e : taken) handle(e, lost);
    }

    void close() override {
        if (speech_.get() == 0) return;
        {
            const std::lock_guard lock(mutex_);
            closing_ = true;
        }
        wake_.notify_all();
        close_java();
        flight_ = {};
        ready_ = false;
    }

private:
    bool resolve(jv::Handle cls) {
        return jv::find_member(cls, jv::MemberKind::Constructor, {}, "(Landroid/content/Context;)V", make_) == jv::Status::Ok &&
               jv::find_member(cls, jv::MemberKind::Method, "next", "(J)[J", next_) == jv::Status::Ok &&
               jv::find_member(cls, jv::MemberKind::Method, "voices", "()Ljava/lang/String;", voices_) == jv::Status::Ok &&
               jv::find_member(cls, jv::MemberKind::Method, "start", "(JLjava/lang/String;ILjava/lang/String;FFF)I", start_) == jv::Status::Ok &&
               jv::find_member(cls, jv::MemberKind::Method, "warm", "(JLjava/lang/String;)I", warm_) == jv::Status::Ok &&
               jv::find_member(cls, jv::MemberKind::Method, "stop", "()V", stop_) == jv::Status::Ok &&
               jv::find_member(cls, jv::MemberKind::Method, "close", "()V", close_) == jv::Status::Ok;
    }

    bool call_void(jv::Member m) {
        jv::Result ignored;
        return jv::call(m, speech_.get(), {}, ignored) == jv::Status::Ok;
    }

    // While platform::java has no activity the stop cannot reach Java, so the system may finish the utterance.
    void stop_java() {
        if (!call_void(stop_)) core::emit(core::Severity::Warning, "platform", java_error("speech: TextToSpeech.stop did not reach Java, the system may speak on"));
    }

    // JageSpeech.close() ends the service and wakes the waiter with CLOSED; its wait also ends within a second on its own.
    void close_java() {
        if (!call_void(close_))
            core::emit(core::Severity::Warning, "platform", java_error("speech: JageSpeech.close did not reach Java, its TextToSpeech stays bound until the process ends"));
        if (waiter_.joinable) join_thread(waiter_);
        speech_ = jv::Ref();
        const std::lock_guard lock(mutex_);
        entries_.clear();
    }

    void fail(Failure f, std::string reason) {
        const UtteranceId id = flight_.id;
        flight_ = {};
        report_failed(id, f, std::move(reason));
    }

    void speak_from(std::uint32_t from16) {
        flight_.key = ++next_key_;
        flight_.from16 = from16;
        const jv::Value args[] = {jv::Value::long_(flight_.key), jv::Value::string(std::string_view(request_.text)), jv::Value::int_(static_cast<std::int32_t>(from16)),
                                  jv::Value::string(std::string_view(request_.voice)), jv::Value::float_(request_.rate), jv::Value::float_(request_.pitch),
                                  jv::Value::float_(request_.volume)};
        jv::Result r;
        if (jv::call(start_, speech_.get(), args, r) != jv::Status::Ok) return fail(Failure::System, java_error("JageSpeech.start"));
        const std::int64_t code = r.as_integer();
        if (code == -2) return fail(Failure::UnknownVoice, "Android has no installed voice " + request_.voice);
        if (code != 0) return fail(Failure::System, "TextToSpeech.speak refused the utterance");
    }

    void handle(const AndroidEntry& e, const std::string& lost) {
        switch (static_cast<AndroidKind>(e.kind)) {
        case AndroidKind::Ready: {
            if (ready_) return;
            jv::Result r;
            if (jv::call(voices_, speech_.get(), {}, r) != jv::Status::Ok) return report_unavailable(java_error("JageSpeech.voices"), generation_);
            std::vector<Voice> list;
            android_voices(r.as_utf8(), list);
            Capabilities caps;
            caps.word_events = true;
            caps.pause = PauseKind::AtWord;
            ready_ = true;
            return report_ready(caps, std::move(list), generation_);
        }
        case AndroidKind::InitFailed:
            return report_unavailable("TextToSpeech did not start: onInit answered " + std::to_string(e.a) + " (no speech engine, or the engine failed)", generation_);
        case AndroidKind::Closed:
            if (e.a != 0) report_unavailable(lost, generation_);
            return;
        default: break;
        }
        if (warm_key_ != 0 && e.key == warm_key_) {
            const auto k = static_cast<AndroidKind>(e.kind);
            if (k == AndroidKind::Done || k == AndroidKind::Stopped || k == AndroidKind::Error) {
                warm_key_ = 0;
                report_warmed(generation_);
            }
            return;
        }
        const UtteranceId id = flight_.id;
        const AndroidReport r = android_translate(flight_, e);
        switch (r.kind) {
        case AndroidReport::Kind::None: break;
        case AndroidReport::Kind::Started: report_started(id); break;
        case AndroidReport::Kind::Word: report_word16(id, r.offset16, r.length16); break;
        case AndroidReport::Kind::Finished: flight_ = {}; report_finished(id); break;
        case AndroidReport::Kind::Stopped: flight_ = {}; report_stopped(id); break;
        case AndroidReport::Kind::Failed: flight_ = {}; report_failed(id, r.failure, r.reason); break;
        }
    }

    // The waiter: blocks in JageSpeech.next() and hands each entry to the speech thread's pump().
    static void wait_entries(void* self) {
        auto* b = static_cast<AndroidBackend*>(self);
        set_current_thread_name("jage-speech-java");
        const jv::Value wait_ms = jv::Value::long_(1000);
        for (;;) {
            jv::Result r;
            AndroidEntry e;
            const jv::Status st = jv::call(b->next_, b->speech_.get(), {&wait_ms, 1}, r);
            if (st == jv::Status::NotAvailable) {
                // no activity for a while (recreated): the listener keeps its entries until Java answers again
                std::unique_lock lock(b->mutex_);
                if (b->wake_.wait_for(lock, std::chrono::seconds(1), [b] { return b->closing_; })) return;
                continue;
            }
            if (st != jv::Status::Ok) {
                e.kind = static_cast<std::int64_t>(AndroidKind::Closed);
                e.a = 1;
                const std::lock_guard lock(b->mutex_);
                b->lost_ = java_error("the speech listener ended: JageSpeech.next");
            } else if (r.is_null()) {
                const std::lock_guard lock(b->mutex_);
                if (b->closing_) return;
                continue;
            } else {
                const std::span<const std::int64_t> v = r.elements<std::int64_t>();
                if (v.size() == 4) e = {v[0], v[1], v[2], v[3]};
            }
            const bool closed = e.kind == static_cast<std::int64_t>(AndroidKind::Closed);
            if (e.kind != 0) {
                const std::lock_guard lock(b->mutex_);
                b->entries_.push_back(e);
            }
            if (!closed || e.a != 0) report_wake(b->generation_);
            if (closed) return;
        }
    }

    jv::Ref speech_;
    jv::Member make_ = 0, next_ = 0, voices_ = 0, start_ = 0, warm_ = 0, stop_ = 0, close_ = 0;
    std::uint64_t generation_ = 0;
    std::int64_t next_key_ = 0, warm_key_ = 0;  // warm_key_: the warm-up's system utterance, 0 for none
    Request request_;
    AndroidFlight flight_;
    bool ready_ = false;
    ThreadHandle waiter_;
    std::mutex mutex_;  // the waiter's entries, why it ended and closing_
    std::condition_variable wake_;
    bool closing_ = false;
    std::vector<AndroidEntry> entries_;
    std::string lost_;
};

}  // namespace

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<AndroidBackend>(); }
std::string_view builtin_backend_name() noexcept { return "android"; }
std::string_view builtin_missing_reason() noexcept { return ""; }
bool main_thread_slice(double) { return false; }

}  // namespace jage::platform::speech::detail
