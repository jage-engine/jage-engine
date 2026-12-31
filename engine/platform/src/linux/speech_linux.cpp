// Text-to-speech on Linux through speech-dispatcher (manual 04, "Text to speech"): libspeechd.so.2 opened at run time, never linked.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/platform/library.hpp"

#include "../common/speech_internal.hpp"

namespace jage::platform::speech::detail {
namespace {

// libspeechd's public interface as its manual describes it; only the six public callback slots of SPDConnection are declared.
using SpdCallback = void (*)(std::size_t msg_id, std::size_t client_id, int state);
using SpdCallbackIm = void (*)(std::size_t msg_id, std::size_t client_id, int state, char* index_mark);
struct SpdConnection {
    SpdCallback begin, end, cancel, pause, resume;
    SpdCallbackIm im;
};
struct SpdVoice {
    char* name;
    char* language;
    char* variant;
};
constexpr int kModeThreaded = 1;
constexpr int kPriorityText = 3;
constexpr int kDataSsml = 1;
constexpr int kVoiceMale1 = 1;
constexpr int kNotifyBegin = 1, kNotifyEnd = 2, kNotifyIndexMarks = 4, kNotifyCancel = 8;

struct Speechd {
    using Open2 = SpdConnection* (*)(const char*, const char*, const char*, int, void*, int, char**);
    using Close = void (*)(SpdConnection*);
    using Call = int (*)(SpdConnection*);
    using SetInt = int (*)(SpdConnection*, int);
    using SetText = int (*)(SpdConnection*, const char*);
    using Say = int (*)(SpdConnection*, int, const char*);
    using ListVoices = SpdVoice** (*)(SpdConnection*);
    using FreeVoices = void (*)(SpdVoice**);
    Library library;
    Open2 open2 = nullptr;
    Close close = nullptr;
    Say say = nullptr;
    Call cancel = nullptr;
    SetInt notification_on = nullptr, data_mode = nullptr, rate = nullptr, pitch = nullptr, volume = nullptr, voice_type = nullptr;
    SetText synthesis_voice = nullptr;
    ListVoices list_voices = nullptr;
    FreeVoices free_voices = nullptr;

    // Empty when every function is there, else why not.
    std::string load(const std::string& path) {
        std::string error;
        if (!library.open(path, error)) return "libspeechd could not be loaded: " + error;
        const char* missing = nullptr;
        auto find = [&](auto& fn, const char* symbol) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(library.symbol(symbol));
            if (fn == nullptr && missing == nullptr) missing = symbol;
        };
        find(open2, "spd_open2");
        find(close, "spd_close");
        find(say, "spd_say");
        find(cancel, "spd_cancel");
        find(notification_on, "spd_set_notification_on");
        find(data_mode, "spd_set_data_mode");
        find(rate, "spd_set_voice_rate");
        find(pitch, "spd_set_voice_pitch");
        find(volume, "spd_set_volume");
        find(voice_type, "spd_set_voice_type");
        find(synthesis_voice, "spd_set_synthesis_voice");
        find(list_voices, "spd_list_synthesis_voices");
        find(free_voices, "free_spd_voices");
        if (missing == nullptr) return {};
        library.close();
        return path + " has no " + missing;
    }
};

std::string& library_path() {
    static auto* path = new std::string("libspeechd.so.2");
    return *path;
}

// What libspeechd's own thread reports, taken by pump() on the speech thread; the callbacks carry no user pointer.
enum class SpdEvent : std::uint8_t { Begin, End, Cancel, Mark };
struct Pending {
    SpdEvent kind;
    std::size_t msg;
    std::uint32_t mark;
};
struct Bridge {
    std::mutex lock;
    std::uint64_t generation = 0;  // 0: no connection open
    std::vector<Pending> events;
};
Bridge& bridge() {
    static Bridge* const b = new Bridge;  // a late callback after the statics end still finds it
    return *b;
}

void post(SpdEvent kind, std::size_t msg, std::uint32_t mark) {
    Bridge& b = bridge();
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> hold(b.lock);
        if (b.generation == 0) return;
        b.events.push_back({kind, msg, mark});
        generation = b.generation;
    }
    report_wake(generation);
}
void on_begin(std::size_t msg, std::size_t, int) { post(SpdEvent::Begin, msg, 0); }
void on_end(std::size_t msg, std::size_t, int) { post(SpdEvent::End, msg, 0); }
void on_cancel(std::size_t msg, std::size_t, int) { post(SpdEvent::Cancel, msg, 0); }
void on_mark(std::size_t msg, std::size_t, int, char* mark) {
    if (mark == nullptr || *mark < '0' || *mark > '9') return;
    char* end = nullptr;
    const unsigned long n = std::strtoul(mark, &end, 10);
    if (end == nullptr || *end != 0 || n > 0xFFFFFFFFul) return;
    post(SpdEvent::Mark, msg, static_cast<std::uint32_t>(n));
}

class SpeechdBackend final : public SystemBackend {
public:
    std::string_view name() const noexcept override { return "speech-dispatcher"; }

    void open() override {
        generation_ = open_generation();
        if (std::string why = spd_.load(library_path()); !why.empty()) {
            report_unavailable(std::move(why));
            return;
        }
        char* error = nullptr;
        connection_ = spd_.open2("jage", "speech", nullptr, kModeThreaded, nullptr, 1, &error);
        if (connection_ == nullptr) {
            std::string why = "speech-dispatcher refused the connection";
            if (error != nullptr) {
                why += std::string(": ") + error;
                std::free(error);
            }
            report_unavailable(std::move(why));
            return;
        }
        {
            std::lock_guard<std::mutex> hold(bridge().lock);
            bridge().generation = generation_;
            bridge().events.clear();
        }
        connection_->begin = &on_begin;
        connection_->end = &on_end;
        connection_->cancel = &on_cancel;
        connection_->im = &on_mark;
        for (const int n : {kNotifyBegin, kNotifyEnd, kNotifyCancel, kNotifyIndexMarks})
            if (spd_.notification_on(connection_, n) != 0) {
                report_unavailable("speech-dispatcher refused its notifications");
                return;
            }
        if (spd_.data_mode(connection_, kDataSsml) != 0) {
            report_unavailable("speech-dispatcher refused SSML");
            return;
        }
        std::vector<Voice> list;
        if (SpdVoice** voices = spd_.list_voices(connection_); voices != nullptr) {
            for (SpdVoice** v = voices; *v != nullptr; ++v) {
                if ((*v)->name == nullptr || *(*v)->name == 0) continue;
                Voice out;
                out.id = (*v)->name;
                out.name = (*v)->name;
                if ((*v)->language != nullptr) out.language = (*v)->language;
                out.quality = VoiceQuality::Default;
                list.push_back(std::move(out));
            }
            spd_.free_voices(voices);
        }
        if (list.empty()) {
            report_unavailable("speech-dispatcher lists no voice of its output module");
            return;
        }
        Capabilities caps;
        caps.word_events = true;
        caps.pause = PauseKind::AtWord;
        report_ready(caps, std::move(list));
    }

    void start(const Request& r) override {
        const bool voice_ok = r.voice.empty() ? spd_.voice_type(connection_, kVoiceMale1) == 0 : spd_.synthesis_voice(connection_, r.voice.c_str()) == 0;
        if (!voice_ok || spd_.rate(connection_, spd_rate(r.rate)) != 0 || spd_.pitch(connection_, spd_pitch(r.pitch)) != 0 ||
            spd_.volume(connection_, spd_volume(r.volume)) != 0) {
            report_unavailable("speech-dispatcher refused the voice settings: the connection is lost");
            return;
        }
        text_ = r.text;
        words_.clear();
        split_words(text_, words_);
        id_ = r.id;
        started_ = false;
        paused_ = false;
        if (!say_from(0)) {
            id_ = 0;
            report_unavailable("speech-dispatcher refused the message: the connection is lost");
        }
    }

    void stop() override {
        id_ = 0;
        msg_ = 0;
        paused_ = false;
        if (connection_ != nullptr) (void)spd_.cancel(connection_);
    }

    // A pause cancels; the resume speaks on from the last reported word (manual 04).
    bool pause() override {
        if (id_ == 0 || paused_ || spd_.cancel(connection_) != 0) return false;
        msg_ = 0;
        paused_ = true;
        return true;
    }
    bool resume() override {
        if (id_ == 0 || !paused_ || !say_from(word_)) return false;
        paused_ = false;
        return true;
    }

    void pump() override {
        {
            std::lock_guard<std::mutex> hold(bridge().lock);
            taken_.swap(bridge().events);
        }
        for (const Pending& e : taken_) {
            if (id_ == 0 || e.msg != msg_) continue;
            if (!started_ && e.kind != SpdEvent::Cancel) {
                report_started(id_);
                started_ = true;
            }
            switch (e.kind) {
            case SpdEvent::Begin: break;
            case SpdEvent::Mark:
                if (const std::size_t n = std::size_t{base_} + e.mark; n < words_.size()) {
                    word_ = static_cast<std::uint32_t>(n);
                    report_word8(id_, words_[n].offset, words_[n].length);
                }
                break;
            case SpdEvent::End:
                report_finished(id_);
                id_ = 0;
                break;
            case SpdEvent::Cancel:
                report_stopped(id_);
                id_ = 0;
                break;
            }
        }
        taken_.clear();
    }

    void close() override {
        if (connection_ != nullptr) {
            (void)spd_.cancel(connection_);
            spd_.close(connection_);
        }
        connection_ = nullptr;
        {
            std::lock_guard<std::mutex> hold(bridge().lock);
            bridge().generation = 0;
            bridge().events.clear();
        }
        spd_.library.close();
        id_ = 0;
        msg_ = 0;
    }

private:
    // Sends the text from word `first` on; its marks count from 0 there.
    bool say_from(std::uint32_t first) {
        std::vector<WordRange> rest;
        const std::uint32_t from = first < words_.size() ? words_[first].offset : 0;
        for (std::size_t n = first; n < words_.size(); ++n) rest.push_back({words_[n].offset - from, words_[n].length});
        const int msg = spd_.say(connection_, kPriorityText, ssml_with_marks(std::string_view(text_).substr(from), rest).c_str());
        if (msg < 0) return false;
        msg_ = static_cast<std::size_t>(msg);
        base_ = first < words_.size() ? first : 0;
        word_ = base_;
        return true;
    }

    Speechd spd_;
    SpdConnection* connection_ = nullptr;
    std::uint64_t generation_ = 0;
    std::string text_;
    std::vector<WordRange> words_;
    std::uint32_t base_ = 0, word_ = 0;  // the first word of the message sent last, the last word reported
    bool paused_ = false;
    std::vector<Pending> taken_;
    UtteranceId id_ = 0;
    std::size_t msg_ = 0;
    bool started_ = false;
};

}  // namespace

void set_speechd_library(std::string path) { library_path() = path.empty() ? std::string("libspeechd.so.2") : std::move(path); }

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<SpeechdBackend>(); }
std::string_view builtin_backend_name() noexcept { return "speech-dispatcher"; }
std::string_view builtin_missing_reason() noexcept { return ""; }
bool main_thread_slice(double) { return false; }

}  // namespace jage::platform::speech::detail
