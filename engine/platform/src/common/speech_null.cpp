// The null speech backend (manual 04, "Text to speech"): silent, scripted, words between ASCII blanks; every profile has it.
#include <mutex>
#include <utility>

#include "speech_internal.hpp"

namespace jage::platform::speech::detail {
namespace {

class NullBackend;

// Touched on the speech thread only, except `last`, which the consumer reads.
struct Script {
    null_backend::Config config;
    NullBackend* live = nullptr;
    std::mutex last_mutex;
    null_backend::Received last;
};
Script& script() {
    static Script& s = *new Script;  // the speech thread may close the backend during the process's exit
    return s;
}

std::vector<Voice> default_voices() {
    Voice en;
    en.id = "jage.null.en-US";
    en.name = "Null English";
    en.language = "en-US";
    en.quality = VoiceQuality::Default;
    Voice de;
    de.id = "jage.null.de-DE";
    de.name = "Null German";
    de.language = "de-DE";
    de.quality = VoiceQuality::Default;
    return {en, de};
}

class NullBackend final : public SystemBackend {
public:
    NullBackend() { script().live = this; }
    ~NullBackend() override {
        if (script().live == this) script().live = nullptr;
    }
    std::string_view name() const noexcept override { return "null"; }

    void open() override {
        open_ = true;
        waiting_ = false;
        const null_backend::Config& c = script().config;
        if (!c.available) report_unavailable(c.reason.empty() ? std::string("the null backend is configured unavailable") : c.reason);
        else if (c.ready) announce();
        else waiting_ = true;
    }

    void start(const Request& r) override {
        id_ = r.id;
        text_ = r.text;
        split_words(text_, words_);
        next_ = 0;
        last_word_ = -1;
        started_ = paused_ = false;
        {
            Script& s = script();
            const std::lock_guard lock(s.last_mutex);
            s.last.text = r.text;
            s.last.voice = r.voice;
            s.last.rate = r.rate;
            s.last.pitch = r.pitch;
            s.last.volume = r.volume;
        }
        if (script().config.mode == null_backend::Mode::Immediate)
            while (step()) {}
    }

    void stop() override { id_ = 0; }
    bool pause() override {
        if (id_ == 0 || script().config.refuse_pause) return false;
        paused_ = true;
        return true;
    }
    bool resume() override {
        if (id_ == 0 || script().config.refuse_resume) return false;
        paused_ = false;
        if (script().config.pause == PauseKind::AtWord) next_ = last_word_ < 0 ? 0 : static_cast<std::size_t>(last_word_);
        return true;
    }
    void warm(const std::string& voice) override {
        {
            Script& s = script();
            const std::lock_guard lock(s.last_mutex);
            s.last.warmed = voice;
        }
        report_warmed();
    }
    void close() override {
        open_ = waiting_ = false;
        id_ = 0;
    }

    // Paused before its start, an utterance still reports Started (as a system does), then holds.
    bool step() {
        if (id_ == 0 || (paused_ && started_)) return false;
        if (!started_) {
            started_ = true;
            report_started(id_);
            return true;
        }
        if (next_ < words_.size()) {
            report_word8(id_, words_[next_].offset, words_[next_].length);
            last_word_ = static_cast<int>(next_);
            ++next_;
            return true;
        }
        report_finished(id_);
        id_ = 0;
        return true;
    }

    bool fail(std::string reason) {
        if (id_ == 0) return false;
        report_failed(id_, Failure::System, std::move(reason));
        id_ = 0;
        return true;
    }

    void ready_now() {
        if (!open_ || !waiting_) return;
        waiting_ = false;
        announce();
    }

    void unavailable_now(std::string reason) {
        if (!open_) return;
        report_unavailable(std::move(reason));
    }

private:
    void announce() {
        const null_backend::Config& c = script().config;
        Capabilities caps;
        caps.word_events = true;
        caps.pause = c.pause;
        report_ready(caps, c.voices.empty() ? default_voices() : c.voices);
    }

    bool open_ = false, waiting_ = false;
    UtteranceId id_ = 0;
    std::string text_;
    std::vector<WordRange> words_;
    std::size_t next_ = 0;
    int last_word_ = -1;
    bool started_ = false, paused_ = false;
};

}  // namespace

std::unique_ptr<SystemBackend> make_null_backend() { return std::make_unique<NullBackend>(); }

void null_apply_config(const null_backend::Config& c) { script().config = c; }
void null_apply_ready() {
    if (NullBackend* b = script().live; b != nullptr) b->ready_now();
}
void null_apply_unavailable(std::string reason) {
    if (NullBackend* b = script().live; b != nullptr) b->unavailable_now(std::move(reason));
}
bool null_apply_step() {
    NullBackend* b = script().live;
    return b != nullptr && b->step();
}
bool null_apply_fail(std::string reason) {
    NullBackend* b = script().live;
    return b != nullptr && b->fail(std::move(reason));
}
null_backend::Received null_last() {
    Script& s = script();
    const std::lock_guard lock(s.last_mutex);
    return s.last;
}

}  // namespace jage::platform::speech::detail
