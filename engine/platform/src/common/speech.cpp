// System text-to-speech (manual 04, "Text to speech"): the consumer's calls, the speech thread that owns the backend, the mailbox between them.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/thread.hpp"
#include "speech_internal.hpp"

namespace jage::platform::speech {
namespace detail {

LockCounts& lock_counts() noexcept {
    static LockCounts counts;
    return counts;
}

std::string normalized_language(std::string_view language) {
    std::string out;
    out.reserve(language.size());
    for (const char c : language) out.push_back(c == '_' ? '-' : (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    return out;
}

namespace {
std::string_view primary_of(std::string_view normal) { return normal.substr(0, normal.find('-')); }
}  // namespace

bool language_matches(std::string_view voice_language, std::string_view asked) {
    const std::string v = normalized_language(voice_language), q = normalized_language(asked);
    if (v == q) return true;
    return q.find('-') == std::string::npos && primary_of(v) == q;
}

bool same_primary_language(std::string_view a, std::string_view b) {
    const std::string x = normalized_language(a), y = normalized_language(b);
    return primary_of(x) == primary_of(y);
}

void OffsetCursor::step() noexcept {
    const auto c = static_cast<unsigned char>(text_[byte_]);
    const std::uint32_t n = c < 0x80 ? 1u : (c & 0xE0) == 0xC0 ? 2u : (c & 0xF0) == 0xE0 ? 3u : 4u;
    unit_ += n == 4 ? 2u : 1u;
    byte_ = std::min<std::uint32_t>(static_cast<std::uint32_t>(text_.size()), byte_ + n);
}

std::uint32_t OffsetCursor::byte_of(std::uint32_t unit) noexcept {
    if (unit < unit_) byte_ = unit_ = 0;
    while (unit_ < unit && byte_ < text_.size()) step();
    return byte_;
}

std::uint32_t OffsetCursor::unit_of(std::uint32_t byte) noexcept {
    if (byte < byte_) byte_ = unit_ = 0;
    while (byte_ < byte && byte_ < text_.size()) step();
    return unit_;
}

namespace {
bool ascii_blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
}  // namespace

void split_words(std::string_view text, std::vector<WordRange>& out) {
    out.clear();
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && ascii_blank(text[i])) ++i;
        const std::size_t start = i;
        while (i < text.size() && !ascii_blank(text[i])) ++i;
        if (i > start) out.push_back({static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(i - start)});
    }
}

namespace {
// One code point at text[i] as UTF-16 units; i moves past it. The text is valid UTF-8 (speak() checked it).
void next_utf16(std::string_view text, std::size_t& i, char16_t (&units)[2], int& count) noexcept {
    const auto c = static_cast<unsigned char>(text[i]);
    std::uint32_t cp = c;
    std::size_t n = 0;
    if (c >= 0xF0) { cp = c & 0x07u; n = 3; }
    else if (c >= 0xE0) { cp = c & 0x0Fu; n = 2; }
    else if (c >= 0xC0) { cp = c & 0x1Fu; n = 1; }
    for (std::size_t k = 1; k <= n && i + k < text.size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
    i += n + 1;
    if (cp >= 0x10000) {
        cp -= 0x10000;
        units[0] = static_cast<char16_t>(0xD800 + (cp >> 10));
        units[1] = static_cast<char16_t>(0xDC00 + (cp & 0x3FFu));
        count = 2;
    } else {
        units[0] = static_cast<char16_t>(cp);
        count = 1;
    }
}
}  // namespace

SapiText sapi_text(std::string_view text, int pitch) {
    SapiText t;
    const std::string prefix = "<pitch absmiddle=\"" + std::to_string(pitch) + "\"/>";
    for (const char c : prefix) t.xml.push_back(static_cast<char16_t>(c));
    t.prefix = static_cast<std::uint32_t>(t.xml.size());
    std::uint32_t source = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        char16_t units[2] = {0, 0};
        int count = 0;
        next_utf16(text, i, units, count);
        const char16_t* escape = nullptr;
        if (count == 1 && units[0] == u'&') escape = u"&amp;";
        else if (count == 1 && units[0] == u'<') escape = u"&lt;";
        else if (count == 1 && units[0] == u'>') escape = u"&gt;";
        if (escape != nullptr) {
            for (const char16_t* e = escape; *e != 0; ++e) {
                t.xml.push_back(*e);
                t.source_unit.push_back(source);
            }
        } else {
            for (int k = 0; k < count; ++k) {
                t.xml.push_back(units[k]);
                t.source_unit.push_back(source + static_cast<std::uint32_t>(k));
            }
        }
        source += static_cast<std::uint32_t>(count);
    }
    t.source_unit.push_back(source);  // the end
    return t;
}

std::uint32_t sapi_source_unit(const SapiText& t, std::uint32_t xml_unit) noexcept {
    if (xml_unit <= t.prefix) return 0;
    const std::uint32_t i = xml_unit - t.prefix;
    return i < t.source_unit.size() ? t.source_unit[i] : t.source_unit.back();
}

namespace {
void append_escaped(std::string& out, std::string_view text) {
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out.push_back(c);
        }
    }
}
}  // namespace

std::string ssml_with_marks(std::string_view text, const std::vector<WordRange>& words) {
    std::string out = "<speak>";
    std::uint32_t at = 0;
    for (std::size_t n = 0; n < words.size(); ++n) {
        append_escaped(out, text.substr(at, words[n].offset - at));
        out += "<mark name=\"" + std::to_string(n) + "\"/>";
        append_escaped(out, text.substr(words[n].offset, words[n].length));
        at = words[n].offset + words[n].length;
    }
    append_escaped(out, text.substr(std::min<std::size_t>(at, text.size())));
    out += "</speak>";
    return out;
}

int log_scale(float factor, float base, int span, int limit) noexcept {
    if (!(factor > 0.0f)) return -limit;
    const double v = std::round(static_cast<double>(span) * std::log(static_cast<double>(factor)) / std::log(static_cast<double>(base)));
    return static_cast<int>(std::clamp(v, static_cast<double>(-limit), static_cast<double>(limit)));
}
int sapi_rate(float rate) noexcept { return log_scale(rate, 3.0f, 10, 10); }
int sapi_pitch(float pitch) noexcept { return log_scale(pitch, 2.0f, 10, 10); }
int sapi_volume(float volume) noexcept { return static_cast<int>(std::clamp(std::round(100.0 * static_cast<double>(volume)), 0.0, 100.0)); }
int spd_rate(float rate) noexcept { return log_scale(rate, 3.0f, 100, 100); }
int spd_pitch(float pitch) noexcept { return log_scale(pitch, 2.0f, 100, 100); }
int spd_volume(float volume) noexcept { return static_cast<int>(std::clamp(std::round(200.0 * static_cast<double>(volume) - 100.0), -100.0, 100.0)); }

// The null backend's script, run on the speech thread (speech_null.cpp).
void null_apply_config(const null_backend::Config& c);
void null_apply_ready();
void null_apply_unavailable(std::string reason);
bool null_apply_step();
bool null_apply_fail(std::string reason);
null_backend::Received null_last();

}  // namespace detail

namespace {

using Clock = std::chrono::steady_clock;

enum class Kind : std::uint8_t {
    Speak, Stop, Pause, Resume, Select, Prepare, Shutdown, Marker,
    Ready, Unavailable, Started, Word16, Word8, Finished, Stopped, Failed, Warmed, Wake
};
enum class NullOp : std::uint8_t { None, Configure, SetReady, SetUnavailable, Step, Fail };

struct Message {
    Kind kind = Kind::Prepare;
    Failure failure = Failure::None;
    Backend backend = Backend::System;
    NullOp op = NullOp::None;
    bool interrupt = false;  // Speak
    bool warm = false;       // Prepare: asked by prepare(), which warms and retries
    UtteranceId id = 0;
    std::uint32_t a = 0, b = 0;
    std::uint64_t seq = 0;
    std::uint64_t generation = 0;  // a seam report's open(); 0 the current one
    Request request;
    std::string language;
    std::string reason;
    Capabilities caps;
    std::vector<Voice> voices;
    null_backend::Config config;
};

struct Snapshot {
    std::string_view backend = "none";
    std::string reason;
    std::vector<Voice> voices;
};

// State, word events, warming and pause kind in one word, so flags() takes no lock.
constexpr std::uint32_t pack(State s, bool word_events, bool warming, PauseKind p) noexcept {
    return static_cast<std::uint32_t>(s) | (word_events ? 0x10u : 0u) | (warming ? 0x20u : 0u) | (p == PauseKind::AtWord ? 0x40u : 0u);
}

// Both ends of the mailbox keep this room, so a burst of calls before the thread wakes grows nothing on the caller.
constexpr std::size_t kMailRoom = 8;

// Never freed: a system thread may report after shutdown and must find valid memory.
struct Shared {
    std::mutex mail_mutex;
    std::condition_variable mail_signal;
    std::vector<Message> mail;
    bool held = false;  // detail::hold_thread: the thread takes no mail
    bool waiting = false;  // the thread waits for mail (detail::wait_until_idle)
    std::condition_variable idle_signal;
    std::mutex out_mutex;
    std::condition_variable out_signal;
    std::vector<Event> out;
    std::uint32_t refused_pauses = 0, refused_resumes = 0;  // the worker could not do a request the consumer counts as done
    Snapshot snapshot;
    std::atomic<std::uint32_t> flags{pack(State::Unavailable, false, false, PauseKind::InPlace)};
    std::uint64_t handled = 0;
    bool marker_result = false;
    std::atomic<std::uint64_t> next_seq{0};
    std::mutex life_mutex;
    ThreadHandle thread;
    std::atomic<bool> running{false};
    std::atomic<Backend> selected{Backend::System};
    std::atomic<SystemBackendFactory> factory{nullptr};
    std::atomic<const char*> factory_name{nullptr};
    std::atomic<std::uint64_t> generation{0};
    std::atomic<double> start_timeout{detail::kStartTimeoutSeconds};
    std::atomic<std::uint64_t> warm_asked{0};  // prepare() calls with a warm-up; the worker counts those it took
    std::mutex warm_mutex;                     // orders prepare()'s warming bit against the worker's publication
    bool exit_hook = false;
};

Shared& shared() {
    static Shared& s = *new Shared;
    return s;
}

// The thread sleeps only on an empty mailbox, so only the first message of a burst wakes it.
void post(Message&& m) {
    Shared& s = shared();
    bool wake = false;
    {
        const std::lock_guard lock(s.mail_mutex);
        detail::lock_counts().mailbox.fetch_add(1, std::memory_order_relaxed);
        wake = s.mail.empty();
        s.mail.push_back(std::move(m));
    }
    if (wake) s.mail_signal.notify_one();
}

// The consumer's view: plain fields, one thread at a time.
struct Consumer {
    UtteranceId next_id = 1;
    std::uint32_t open = 0;
    bool paused = false, pause_requested = false, resume_requested = false;
    UtteranceId paused_id = 0;
    Backend selected = Backend::System;
};
Consumer& consumer() {
    static Consumer c;
    return c;
}

// The build's backend name for System: the registered port's, the built-in one's, or "none".
std::string_view system_name() noexcept {
    Shared& s = shared();
    if (s.factory.load() != nullptr) {
        const char* n = s.factory_name.load();
        return n != nullptr ? std::string_view(n) : std::string_view("registered");
    }
    return detail::builtin_backend_name();
}

bool system_missing() noexcept { return shared().factory.load() == nullptr && detail::builtin_backend_name() == "none"; }

std::atomic<bool> g_unavailable_reported{false};

void report_unavailable_once(const std::string& reason) {
    if (!g_unavailable_reported.exchange(true)) core::emit(core::Severity::Warning, "platform", "text-to-speech is unavailable: " + reason);
}

class Worker;
constinit thread_local Worker* t_worker = nullptr;

class Worker {
public:
    explicit Worker(Backend selected) : selected_(selected) {}

    // Reports from the speech thread itself are handled after the message that caused them.
    void local(Message&& m) { local_.push_back(std::move(m)); }

    // A message from the mailbox, then every report it caused; a marker is answered after them.
    bool handle(Message& m) {
        JAGE_PROFILE_ZONE("speech.thread", "platform");
        const bool go = dispatch(m);
        drain_local();
        if (marker_pending_) answer_marker();
        return go;
    }

    void drain_local() {
        while (!local_.empty()) {
            spare_.swap(local_);
            for (Message& m : spare_) (void)dispatch(m);
            spare_.clear();
        }
    }

    // After a batch: the events to the outbox and the start's deadline; how long the thread may sleep.
    Clock::duration tick() {
        Clock::duration sleep = std::chrono::hours(1);
        if (state_ == BackendState::Starting) {
            const Clock::time_point now = Clock::now();
            if (now >= deadline_) {
                unavailable("the speech service did not answer within " + std::to_string(core::saturate_cast<int>(std::ceil(shared().start_timeout.load()))) + " s");
                drain_local();
            } else {
                sleep = std::min<Clock::duration>(sleep, deadline_ - now);
            }
        }
        flush();
        return sleep;
    }

    void flush() {
        Shared& s = shared();
        if (staged_.empty() && refused_pauses_ == 0 && refused_resumes_ == 0) return;
        {
            const std::lock_guard lock(s.out_mutex);
            detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
            for (Event& e : staged_) s.out.push_back(std::move(e));
            s.refused_pauses += refused_pauses_;
            s.refused_resumes += refused_resumes_;
        }
        staged_.clear();
        refused_pauses_ = refused_resumes_ = 0;
        s.out_signal.notify_all();
        core::counter("speech-open", "platform", static_cast<std::int64_t>(queue_.size() + (flight_ ? 1u : 0u)));
    }

private:
    enum class BackendState : std::uint8_t { Closed, Starting, Ready, Unavailable };
    struct Pending {
        Request request;
        std::string language;
    };
    struct Flight {
        Request request;
        bool started = false, paused = false, pause_pending = false;
        std::uint32_t units = 0;  // UTF-16 length of the text
        detail::OffsetCursor cursor;
    };

    bool dispatch(Message& m) {
        const bool seam = m.kind == Kind::Ready || m.kind == Kind::Unavailable || m.kind == Kind::Warmed || m.kind == Kind::Wake;
        if (seam && m.generation != 0 && m.generation != generation_) return true;  // a closed instance
        switch (m.kind) {
        case Kind::Speak: speak(m); break;
        case Kind::Stop: stop_all(); break;
        case Kind::Pause: pause(); break;
        case Kind::Resume: resume(); break;
        case Kind::Select: select(m.backend); break;
        case Kind::Prepare: prepare(m); break;
        case Kind::Shutdown:
            stop_all();
            close_backend();
            return false;
        case Kind::Marker: marker(m); break;
        case Kind::Ready: ready(m); break;
        case Kind::Unavailable: unavailable(std::move(m.reason)); break;
        case Kind::Started: started(m.id); break;
        case Kind::Word16: word(m.id, m.a, m.b, true); break;
        case Kind::Word8: word(m.id, m.a, m.b, false); break;
        case Kind::Finished: end(m.id, EventType::Finished, Failure::None, {}); break;
        case Kind::Stopped: end(m.id, EventType::Stopped, Failure::None, {}); break;
        case Kind::Failed: end(m.id, EventType::Failed, m.failure, std::move(m.reason)); break;
        case Kind::Warmed:
            if (warming_) {
                warming_ = false;
                publish_flags();
            }
            break;
        case Kind::Wake:
            if (SystemBackend* b = current(); b != nullptr && open_now()) b->pump();
            break;
        }
        return true;
    }

    bool open_now() const { return state_ == BackendState::Starting || state_ == BackendState::Ready; }

    SystemBackend* current() {
        if (selected_ == Backend::Null) {
            if (!null_) null_ = detail::make_null_backend();
            return null_.get();
        }
        if (!system_made_) {
            system_made_ = true;
            const SystemBackendFactory f = shared().factory.load();
            system_ = f != nullptr ? f() : detail::make_builtin_backend();
        }
        return system_.get();
    }

    State public_state() const {
        return state_ == BackendState::Ready ? State::Ready : (state_ == BackendState::Starting ? State::Starting : State::Unavailable);
    }

    void publish_flags() {
        const std::lock_guard lock(shared().warm_mutex);
        const bool asked = shared().warm_asked.load() != warm_taken_;
        shared().flags.store(pack(public_state(), state_ == BackendState::Ready && caps_.word_events, warming_ || warm_pending_ || asked, caps_.pause), std::memory_order_release);
    }

    void publish(std::string reason = {}) {
        Shared& s = shared();
        SystemBackend* b = current();
        {
            const std::lock_guard lock(s.out_mutex);
            detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
            s.snapshot.backend = b != nullptr ? b->name() : std::string_view("none");
            s.snapshot.reason = std::move(reason);
            s.snapshot.voices = state_ == BackendState::Ready ? voices_ : std::vector<Voice>{};
        }
        publish_flags();
    }

    // Opens the backend unless it is open; an Unavailable one only when `retry` (prepare()).
    void ensure_open(bool retry = false) {
        if (open_now()) return;
        if (state_ == BackendState::Unavailable && !retry) return;
        SystemBackend* b = current();
        if (b == nullptr) {
            state_ = BackendState::Unavailable;
            publish(shared().factory.load() != nullptr ? std::string("the registered text-to-speech backend made no instance") : std::string(detail::builtin_missing_reason()));
            return;
        }
        state_ = BackendState::Starting;
        warming_ = false;
        caps_ = {};
        voices_.clear();
        generation_ = shared().generation.fetch_add(1) + 1;
        deadline_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(shared().start_timeout.load()));
        publish();
        b->open();
    }

    void close_backend() {
        if (SystemBackend* b = current(); b != nullptr && open_now()) b->close();
        local_.clear();
        if (state_ != BackendState::Unavailable) state_ = BackendState::Closed;
        warming_ = warm_pending_ = false;
        pause_held_ = false;
    }

    void emit(EventType type, UtteranceId id, Failure failure = Failure::None, std::string reason = {}) {
        Event e;
        e.type = type;
        e.failure = failure;
        e.id = id;
        e.reason = std::move(reason);
        staged_.push_back(std::move(e));
    }

    void prepare(Message& m) {
        ensure_open(m.warm);
        if (!m.warm) return;
        warm_taken_ = std::max(warm_taken_, m.seq);
        warm_pending_ = true;
        warm_language_ = std::move(m.language);
        warm_voice_ = std::move(m.request.voice);
        if (state_ == BackendState::Ready) start_warm();
        else if (state_ != BackendState::Starting) warm_pending_ = false;
        publish_flags();
    }

    // The voice the resolution rule picks for the pending warm-up; an unknown one warms nothing.
    void start_warm() {
        if (!warm_pending_) return;
        warm_pending_ = false;
        std::string id;
        if (!warm_voice_.empty()) {
            const auto v = std::find_if(voices_.begin(), voices_.end(), [&](const Voice& x) { return x.id == warm_voice_; });
            if (v == voices_.end()) return publish_flags();
            id = v->id;
        } else if (!warm_language_.empty()) {
            const int i = match_voice(voices_, warm_language_);
            if (i < 0) return publish_flags();
            id = voices_[static_cast<std::size_t>(i)].id;
        }
        warming_ = true;
        publish_flags();
        current()->warm(id);
    }

    void speak(Message& m) {
        reopened_ = false;
        ensure_open();
        if (m.interrupt) stop_all();
        if (state_ == BackendState::Unavailable) {
            emit(EventType::Failed, m.request.id, Failure::Unavailable, shared_reason());
            return;
        }
        queue_.push_back({std::move(m.request), std::move(m.language)});
        advance();
    }

    std::string shared_reason() {
        Shared& s = shared();
        const std::lock_guard lock(s.out_mutex);
        return s.snapshot.reason;
    }

    void advance() {
        while (!flight_ && state_ == BackendState::Ready && !queue_.empty()) {
            Pending p = std::move(queue_.front());
            queue_.pop_front();
            Request& r = p.request;
            if (!r.voice.empty()) {
                const auto v = std::find_if(voices_.begin(), voices_.end(), [&](const Voice& x) { return x.id == r.voice; });
                if (v == voices_.end()) {
                    emit(EventType::Failed, r.id, Failure::UnknownVoice, "no installed voice has the id " + r.voice);
                    continue;
                }
                if (!p.language.empty() && !detail::same_primary_language(v->language, p.language)) {
                    emit(EventType::Failed, r.id, Failure::UnknownLanguage, "the voice " + r.voice + " speaks " + v->language + ", not " + p.language);
                    continue;
                }
            } else if (!p.language.empty()) {
                const int i = match_voice(voices_, p.language);
                if (i < 0) {
                    emit(EventType::Failed, r.id, Failure::UnknownLanguage, "no installed voice speaks " + p.language);
                    continue;
                }
                r.voice = voices_[static_cast<std::size_t>(i)].id;
            }
            flight_ = true;
            flight_data_.request = std::move(r);
            flight_data_.started = flight_data_.paused = flight_data_.pause_pending = false;
            flight_data_.cursor.reset(flight_data_.request.text);
            flight_data_.units = flight_data_.cursor.unit_of(static_cast<std::uint32_t>(flight_data_.request.text.size()));
            current()->start(flight_data_.request);
            if (pause_held_ && flight_) {
                pause_held_ = false;
                pause();
            }
        }
    }

    void stop_all() {
        const bool had = flight_;
        if (flight_) emit(EventType::Stopped, flight_data_.request.id);
        for (const Pending& p : queue_) emit(EventType::Stopped, p.request.id);
        queue_.clear();
        flight_ = false;
        pause_held_ = false;
        if (had) {
            if (SystemBackend* b = current(); b != nullptr) b->stop();
        }
    }

    // A pause for an utterance not yet in flight (queued, or the backend still starting) is held and applied at its start.
    void pause() {
        if (!flight_) {
            if (!queue_.empty() && !pause_held_) pause_held_ = true;
            else ++refused_pauses_;
            return;
        }
        if (flight_data_.paused) return;
        SystemBackend* b = current();
        if (b == nullptr || !b->pause()) {
            ++refused_pauses_;
            return;
        }
        flight_data_.paused = true;
        if (flight_data_.started) emit(EventType::Paused, flight_data_.request.id);
        else flight_data_.pause_pending = true;
    }

    void resume() {
        if (!flight_ && pause_held_) {
            pause_held_ = false;
            return;
        }
        if (!flight_ || !flight_data_.paused) {
            ++refused_resumes_;
            return;
        }
        SystemBackend* b = current();
        if (b == nullptr || !b->resume()) {
            ++refused_resumes_;
            return;
        }
        flight_data_.paused = false;
        if (flight_data_.pause_pending) flight_data_.pause_pending = false;
        else emit(EventType::Resumed, flight_data_.request.id);
    }

    void select(Backend which) {
        if (which == selected_) return;
        stop_all();
        close_backend();
        state_ = BackendState::Closed;
        selected_ = which;
        ensure_open();
    }

    void marker(Message& m) {
        bool result = true;
        switch (m.op) {
        case NullOp::None: break;
        case NullOp::Configure:
            if (selected_ == Backend::Null) {
                stop_all();
                close_backend();
                state_ = BackendState::Closed;
            }
            detail::null_apply_config(m.config);
            if (selected_ == Backend::Null) ensure_open();
            break;
        case NullOp::SetReady: detail::null_apply_ready(); break;
        case NullOp::SetUnavailable: detail::null_apply_unavailable(std::move(m.reason)); break;
        case NullOp::Step: result = detail::null_apply_step(); break;
        case NullOp::Fail: result = detail::null_apply_fail(std::move(m.reason)); break;
        }
        marker_pending_ = true;
        marker_seq_ = m.seq;
        marker_result_ = result;
    }

    void answer_marker() {
        marker_pending_ = false;
        flush();
        Shared& s = shared();
        {
            const std::lock_guard lock(s.out_mutex);
            detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
            s.handled = std::max(s.handled, marker_seq_);
            s.marker_result = marker_result_;
        }
        s.out_signal.notify_all();
    }

    void ready(Message& m) {
        if (state_ != BackendState::Starting) return;
        state_ = BackendState::Ready;
        caps_ = m.caps;
        voices_ = std::move(m.voices);
        publish();
        start_warm();
        advance();
    }

    // The start failed (Starting): what waits fails with Unavailable, which is final until prepare(). The service died
    // (Ready): the open utterances fail with System and the backend opens again at once, once per utterance the game spoke.
    void unavailable(std::string reason) {
        const bool died = state_ == BackendState::Ready;
        if (state_ != BackendState::Starting && !died) return;
        const Failure f = died ? Failure::System : Failure::Unavailable;
        if (flight_) emit(EventType::Failed, flight_data_.request.id, f, reason);
        for (const Pending& p : queue_) emit(EventType::Failed, p.request.id, f, reason);
        queue_.clear();
        flight_ = false;
        pause_held_ = false;
        if (SystemBackend* b = current(); b != nullptr) b->close();
        local_.clear();
        warming_ = warm_pending_ = false;
        if (died) report_unavailable_once(reason);
        else core::emit(core::Severity::Info, "platform", "text-to-speech is unavailable: " + reason);
        if (died && !reopened_) {
            reopened_ = true;
            state_ = BackendState::Closed;
            ensure_open();
            return;
        }
        state_ = BackendState::Unavailable;
        publish(std::move(reason));
    }

    void synthesise_start() {
        if (flight_data_.started) return;
        flight_data_.started = true;
        emit(EventType::Started, flight_data_.request.id);
        if (flight_data_.pause_pending) {
            flight_data_.pause_pending = false;
            emit(EventType::Paused, flight_data_.request.id);
        }
    }

    bool mine(UtteranceId id) const { return flight_ && id != 0 && id == flight_data_.request.id; }

    void started(UtteranceId id) {
        if (mine(id)) synthesise_start();
    }

    // The system's range, clamped to the text.
    void word(UtteranceId id, std::uint32_t a, std::uint32_t b, bool utf16) {
        if (!mine(id)) return;
        synthesise_start();
        Event e;
        e.type = EventType::Word;
        e.id = id;
        detail::OffsetCursor& c = flight_data_.cursor;
        const auto bytes = static_cast<std::uint32_t>(flight_data_.request.text.size());
        const std::uint32_t limit = utf16 ? flight_data_.units : bytes;
        const std::uint32_t first = std::min(a, limit);
        const std::uint32_t last = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::uint64_t{first} + b, limit));
        if (utf16) {
            e.offset = c.byte_of(first);
            e.length = c.byte_of(last) - e.offset;
            e.offset16 = c.unit_of(e.offset);
            e.length16 = c.unit_of(e.offset + e.length) - e.offset16;
        } else {
            e.offset16 = c.unit_of(first);
            e.length16 = c.unit_of(last) - e.offset16;
            e.offset = c.byte_of(e.offset16);
            e.length = c.byte_of(e.offset16 + e.length16) - e.offset;
        }
        staged_.push_back(std::move(e));
    }

    void end(UtteranceId id, EventType type, Failure failure, std::string reason) {
        if (!mine(id)) return;
        if (type == EventType::Finished) synthesise_start();
        emit(type, id, failure, std::move(reason));
        flight_ = false;
        advance();
    }

public:
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

private:
    Backend selected_;
    std::unique_ptr<SystemBackend> system_, null_;
    bool system_made_ = false;
    BackendState state_ = BackendState::Closed;
    bool reopened_ = false;  // the backend reopened after a death since the game last spoke
    bool warming_ = false, warm_pending_ = false;
    bool pause_held_ = false;
    std::string warm_language_, warm_voice_;
    std::uint64_t generation_ = 0, warm_taken_ = 0;
    std::uint32_t refused_pauses_ = 0, refused_resumes_ = 0;
    Capabilities caps_;
    std::vector<Voice> voices_;
    std::deque<Pending> queue_;
    bool flight_ = false;
    Flight flight_data_;
    Clock::time_point deadline_{};
    std::vector<Message> local_, spare_;
    std::vector<Event> staged_;
    bool marker_pending_ = false, marker_result_ = false;
    std::uint64_t marker_seq_ = 0;
};

void thread_main(void*) {
    set_current_thread_name("jage-speech");
    Shared& s = shared();
    Worker w(s.selected.load());
    t_worker = &w;
    std::vector<Message> batch;
    batch.reserve(kMailRoom);
    bool run = true;
    Clock::duration sleep = std::chrono::hours(1);
    while (run) {
        {
            std::unique_lock lock(s.mail_mutex);
            detail::lock_counts().mailbox.fetch_add(1, std::memory_order_relaxed);
            s.waiting = true;
            s.idle_signal.notify_all();
            s.mail_signal.wait_for(lock, sleep, [&] { return !s.mail.empty() && !s.held; });
            s.waiting = false;
            if (!s.held) batch.swap(s.mail);
        }
        for (Message& m : batch) {
            if (!run) break;
            run = w.handle(m);
        }
        batch.clear();
        sleep = w.tick();
    }
    w.flush();
    t_worker = nullptr;
}

void exit_teardown() { shutdown(); }

// Starts the speech thread on first use; any thread. A build without a backend starts none while System is selected.
void ensure_thread() {
    Shared& s = shared();
    if (s.running.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(s.life_mutex);
    if (s.running.load(std::memory_order_relaxed)) return;
    const bool none = s.selected.load() == Backend::System && system_missing();
    {
        // what the thread will publish, so a call right after the start reads no stale state
        const std::lock_guard out(s.out_mutex);
        s.snapshot.backend = s.selected.load() == Backend::Null ? std::string_view("null") : system_name();
        s.snapshot.reason = none ? std::string(detail::builtin_missing_reason()) : std::string();
        s.snapshot.voices.clear();
        s.flags.store(pack(none ? State::Unavailable : State::Starting, false, false, PauseKind::InPlace));
    }
    if (none) return;
    {
        const std::lock_guard mail(s.mail_mutex);
        s.mail.reserve(kMailRoom);
    }
    if (!start_thread_with_stack(ThreadKind::Service, std::size_t{256} << 10, &thread_main, nullptr, s.thread)) {
        core::emit(core::Severity::Error, "platform", "the speech thread could not be started");
        return;
    }
    if (!s.exit_hook) {
        // the thread ends before the statics it uses do
        s.exit_hook = true;
        (void)std::atexit(&exit_teardown);
    }
    s.running.store(true, std::memory_order_release);
    Message m;
    m.kind = Kind::Prepare;
    post(std::move(m));
}

// Waits until the speech thread handled everything posted before; runs a null script step on the way.
bool sync(NullOp op = NullOp::None, std::string reason = {}, const null_backend::Config* config = nullptr) {
    ensure_thread();
    Shared& s = shared();
    if (!s.running.load(std::memory_order_acquire)) return false;
    Message m;
    m.kind = Kind::Marker;
    m.op = op;
    m.reason = std::move(reason);
    if (config != nullptr) m.config = *config;
    m.seq = s.next_seq.fetch_add(1) + 1;
    const std::uint64_t seq = m.seq;
    post(std::move(m));
    std::unique_lock lock(s.out_mutex);
    detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
    s.out_signal.wait(lock, [&] { return s.handled >= seq; });
    return s.marker_result;
}

void post_report(Message&& m) {
    if (t_worker != nullptr) t_worker->local(std::move(m));
    else post(std::move(m));
}

bool in_range(float v, float lo, float hi) noexcept { return v >= lo && v <= hi; }  // false for NaN

// The consumer's view of one handed-out event.
void note(Consumer& c, const Event& e) {
    switch (e.type) {
    case EventType::Paused:
        c.paused = true;
        c.pause_requested = false;
        c.paused_id = e.id;
        break;
    case EventType::Resumed:
        c.paused = false;
        c.resume_requested = false;
        break;
    case EventType::Finished: case EventType::Stopped: case EventType::Failed:
        if (c.open > 0) --c.open;
        if (e.id == c.paused_id || c.open == 0) {
            c.paused = c.resume_requested = false;
            c.paused_id = 0;
        }
        if (c.open == 0) c.pause_requested = false;
        break;
    case EventType::Started: case EventType::Word: break;
    }
}

// Requests the worker could not carry out end the consumer's request flags (outbox lock held).
void note_refusals(Consumer& c, Shared& s) {
    if (s.refused_pauses > 0) c.pause_requested = false;
    if (s.refused_resumes > 0) c.resume_requested = false;
    s.refused_pauses = s.refused_resumes = 0;
}

}  // namespace

namespace detail {
bool thread_running() noexcept { return shared().running.load(); }
void set_start_timeout(double seconds) noexcept { shared().start_timeout.store(seconds); }
void hold_thread(bool held) {
    Shared& s = shared();
    {
        const std::lock_guard lock(s.mail_mutex);
        s.held = held;
    }
    s.mail_signal.notify_one();
}
void wait_until_idle() {
    Shared& s = shared();
    std::unique_lock lock(s.mail_mutex);
    s.idle_signal.wait(lock, [&] { return !s.running.load(std::memory_order_acquire) || (s.waiting && (s.mail.empty() || s.held)); });
}
std::uint64_t LoopWatch::begin(std::uint64_t frame) {
    const std::lock_guard lock(mutex_);
    // an utterance that takes the place of a waiting one waits since that one's frame
    if (!open_ || turned_ == last_) frame_ = frame;
    open_ = true;
    return ++last_;
}

void LoopWatch::end() {
    const std::lock_guard lock(mutex_);
    open_ = false;
}

void LoopWatch::turned(std::uint64_t utterance) {
    const std::lock_guard lock(mutex_);
    turned_ = std::max(turned_, utterance);
}

LoopWatch::State LoopWatch::check(std::uint64_t utterance, std::uint64_t frame, double seconds) const {
    const std::lock_guard lock(mutex_);
    if (!open_ || turned_ >= utterance) return State::Fine;
    // a process without frames never counts one
    return frame != 0 && frame < frame_ + 2 && seconds < kPatience ? State::Busy : State::Stands;
}

CapabilityInfo text_to_speech_capability() noexcept {
    if (system_missing()) return {false, "none", builtin_missing_reason()};
    return {true, system_name(), ""};
}
}  // namespace detail

std::string_view status_name(Status s) noexcept {
    switch (s) {
    case Status::Ok: return "ok";
    case Status::NotAvailable: return "not-available";
    case Status::NotReady: return "not-ready";
    case Status::InvalidText: return "invalid-text";
    case Status::InvalidParameter: return "invalid-parameter";
    case Status::NotSpeaking: return "not-speaking";
    }
    return "invalid-parameter";
}

std::string_view failure_name(Failure f) noexcept {
    switch (f) {
    case Failure::None: return "none";
    case Failure::UnknownVoice: return "unknown-voice";
    case Failure::UnknownLanguage: return "unknown-language";
    case Failure::Unavailable: return "unavailable";
    case Failure::System: return "system";
    }
    return "system";
}

std::string_view quality_name(VoiceQuality q) noexcept {
    switch (q) {
    case VoiceQuality::Unknown: return "unknown";
    case VoiceQuality::Default: return "default";
    case VoiceQuality::Enhanced: return "enhanced";
    case VoiceQuality::Premium: return "premium";
    }
    return "unknown";
}

std::string_view state_name(State s) noexcept {
    switch (s) {
    case State::Unavailable: return "unavailable";
    case State::Starting: return "starting";
    case State::Ready: return "ready";
    }
    return "unavailable";
}

std::string_view event_name(EventType t) noexcept {
    switch (t) {
    case EventType::Started: return "started";
    case EventType::Word: return "word";
    case EventType::Paused: return "paused";
    case EventType::Resumed: return "resumed";
    case EventType::Finished: return "finished";
    case EventType::Stopped: return "stopped";
    case EventType::Failed: return "failed";
    }
    return "failed";
}

int match_voice(const std::vector<Voice>& voices, std::string_view language) noexcept {
    int best = -1;
    for (std::size_t i = 0; i < voices.size(); ++i) {
        const Voice& v = voices[i];
        if (!detail::language_matches(v.language, language)) continue;
        if (best < 0) { best = static_cast<int>(i); continue; }
        const Voice& b = voices[static_cast<std::size_t>(best)];
        if (v.network != b.network ? !v.network : v.quality > b.quality) best = static_cast<int>(i);
    }
    return best;
}

void register_system_backend(std::string_view name, SystemBackendFactory factory) noexcept {
    Shared& s = shared();
    s.factory_name.store(name.data());
    s.factory.store(factory);
}

std::uint64_t open_generation() noexcept { return t_worker != nullptr ? t_worker->generation() : 0; }

void report_ready(const Capabilities& caps, std::vector<Voice> voices, std::uint64_t generation) {
    Message m;
    m.kind = Kind::Ready;
    m.caps = caps;
    m.voices = std::move(voices);
    m.generation = generation;
    post_report(std::move(m));
}
void report_unavailable(std::string reason, std::uint64_t generation) {
    Message m;
    m.kind = Kind::Unavailable;
    m.reason = std::move(reason);
    m.generation = generation;
    post_report(std::move(m));
}
namespace {
void report_simple(Kind kind, UtteranceId id, std::uint32_t a = 0, std::uint32_t b = 0, std::uint64_t generation = 0) {
    Message m;
    m.kind = kind;
    m.id = id;
    m.a = a;
    m.b = b;
    m.generation = generation;
    post_report(std::move(m));
}
}  // namespace
void report_started(UtteranceId id) { report_simple(Kind::Started, id); }
void report_word16(UtteranceId id, std::uint32_t offset16, std::uint32_t length16) { report_simple(Kind::Word16, id, offset16, length16); }
void report_word8(UtteranceId id, std::uint32_t offset, std::uint32_t length) { report_simple(Kind::Word8, id, offset, length); }
void report_finished(UtteranceId id) { report_simple(Kind::Finished, id); }
void report_stopped(UtteranceId id) { report_simple(Kind::Stopped, id); }
void report_warmed(std::uint64_t generation) { report_simple(Kind::Warmed, 0, 0, 0, generation); }
void report_wake(std::uint64_t generation) { report_simple(Kind::Wake, 0, 0, 0, generation); }
void SystemBackend::warm(const std::string&) { report_warmed(); }
void report_failed(UtteranceId id, Failure failure, std::string reason) {
    Message m;
    m.kind = Kind::Failed;
    m.id = id;
    m.failure = failure;
    m.reason = std::move(reason);
    post_report(std::move(m));
}

void select(Backend b) {
    Consumer& c = consumer();
    if (b == c.selected) return;
    c.selected = b;
    Shared& s = shared();
    s.selected.store(b);
    if (!s.running.load(std::memory_order_acquire)) {
        // an unstarted thread: the snapshot names what the next use opens
        const std::lock_guard lock(s.out_mutex);
        const bool none = b == Backend::System && system_missing();
        s.snapshot.backend = b == Backend::Null ? std::string_view("null") : system_name();
        s.snapshot.reason = none ? std::string(detail::builtin_missing_reason()) : std::string();
        s.flags.store(pack(none ? State::Unavailable : State::Starting, false, false, PauseKind::InPlace));
        return;
    }
    Message m;
    m.kind = Kind::Select;
    m.backend = b;
    post(std::move(m));
    (void)sync();
}

Backend selected() noexcept { return consumer().selected; }

void prepare(std::string_view language, std::string_view voice) {
    Shared& s = shared();
    ensure_thread();
    if (!s.running.load(std::memory_order_acquire)) return;
    Message m;
    m.kind = Kind::Prepare;
    m.warm = true;
    m.language = language;
    m.request.voice = voice;
    // warming from the call on, so wait_ready() right after it waits for the warm-up; the worker publishes the end
    {
        const std::lock_guard lock(s.warm_mutex);
        m.seq = s.warm_asked.fetch_add(1) + 1;
        s.flags.fetch_or(0x20u);
    }
    post(std::move(m));
    if (consumer().selected == Backend::Null) (void)sync();
}

Status speak(const Utterance& u, UtteranceId* id) {
    JAGE_PROFILE_ZONE("speech.speak", "platform");
    if (u.text.empty() || u.text.size() > kMaxTextBytes || !core::valid_utf8(u.text)) return Status::InvalidText;
    if (!in_range(u.rate, 0.5f, 2.0f) || !in_range(u.pitch, 0.5f, 2.0f) || !in_range(u.volume, 0.0f, 1.0f)) return Status::InvalidParameter;
    Consumer& c = consumer();
    Shared& s = shared();
    ensure_thread();
    if (!s.running.load(std::memory_order_acquire)) {
        report_unavailable_once(std::string(availability().reason));
        return Status::NotAvailable;
    }
    if (c.selected == Backend::Null) (void)sync();
    if (static_cast<State>(s.flags.load(std::memory_order_acquire) & 0x0Fu) == State::Unavailable) {
        report_unavailable_once(std::string(availability().reason));
        return Status::NotAvailable;
    }
    if (!u.voice.empty() && !u.language.empty()) {
        const std::lock_guard lock(s.out_mutex);
        detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
        for (const Voice& v : s.snapshot.voices)
            if (v.id == u.voice && !detail::same_primary_language(v.language, u.language)) return Status::InvalidParameter;
    }
    Message m;
    m.kind = Kind::Speak;
    m.interrupt = u.interrupt;
    m.request.id = c.next_id++;
    m.request.text = u.text;
    m.request.voice = u.voice;
    m.request.rate = u.rate;
    m.request.pitch = u.pitch;
    m.request.volume = u.volume;
    m.language = u.language;
    if (id != nullptr) *id = m.request.id;
    post(std::move(m));
    ++c.open;
    return Status::Ok;
}

namespace {
Status command(Kind kind) {
    Message m;
    m.kind = kind;
    post(std::move(m));
    return Status::Ok;
}
}  // namespace

Status stop() {
    if (consumer().open == 0) return Status::NotSpeaking;
    consumer().pause_requested = consumer().resume_requested = false;
    return command(Kind::Stop);
}

Status pause() {
    Consumer& c = consumer();
    if (c.open == 0 || (c.paused && !c.resume_requested) || c.pause_requested) return Status::NotSpeaking;
    c.pause_requested = true;
    c.resume_requested = false;
    return command(Kind::Pause);
}

Status resume() {
    Consumer& c = consumer();
    if (c.open == 0 || (!(c.paused && !c.resume_requested) && !c.pause_requested)) return Status::NotSpeaking;
    if (c.paused) c.resume_requested = true;
    c.pause_requested = false;
    return command(Kind::Resume);
}

bool speaking() noexcept { return consumer().open != 0; }
bool paused() noexcept { return consumer().paused; }

std::size_t poll(std::vector<Event>& out) {
    Consumer& c = consumer();
    if (c.open == 0) return 0;
    if (c.selected == Backend::Null && shared().running.load(std::memory_order_acquire)) (void)sync();
    Shared& s = shared();
    const std::size_t first = out.size();
    {
        const std::lock_guard lock(s.out_mutex);
        detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
        note_refusals(c, s);
        if (s.out.empty()) return 0;
        for (Event& e : s.out) out.push_back(std::move(e));
        s.out.clear();
    }
    for (std::size_t i = first; i < out.size(); ++i) note(c, out[i]);
    return out.size() - first;
}

bool poll_one(Event& out) {
    Consumer& c = consumer();
    if (c.open == 0) return false;
    if (c.selected == Backend::Null && shared().running.load(std::memory_order_acquire)) (void)sync();
    Shared& s = shared();
    {
        const std::lock_guard lock(s.out_mutex);
        detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
        note_refusals(c, s);
        if (s.out.empty()) return false;
        out = std::move(s.out.front());
        s.out.erase(s.out.begin());
    }
    note(c, out);
    return true;
}

bool wait(double timeout_seconds) {
    Consumer& c = consumer();
    if (c.open == 0) return false;
    if (c.selected == Backend::Null && shared().running.load(std::memory_order_acquire)) (void)sync();
    Shared& s = shared();
    if (timeout_seconds <= 0) {
        (void)detail::main_thread_slice(0.0);
        const std::lock_guard lock(s.out_mutex);
        detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
        return !s.out.empty();
    }
    const Clock::time_point deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(timeout_seconds));
    for (;;) {
        std::unique_lock lock(s.out_mutex);
        detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
        if (!s.out.empty()) return true;
        const Clock::time_point now = Clock::now();
        if (now >= deadline) return false;
        const Clock::duration slice = std::min<Clock::duration>(deadline - now, std::chrono::milliseconds(20));
        lock.unlock();
        if (!detail::main_thread_slice(std::chrono::duration<double>(slice).count())) {
            lock.lock();
            s.out_signal.wait_for(lock, slice, [&] { return !s.out.empty(); });
        }
    }
}

void shutdown() {
    Shared& s = shared();
    const std::lock_guard life(s.life_mutex);
    // a hold a test left set would keep the Shutdown message from the thread, and the next start's mail with it
    detail::hold_thread(false);
    g_unavailable_reported.store(false);
    if (!s.running.load(std::memory_order_acquire)) return;
    Message m;
    m.kind = Kind::Shutdown;
    post(std::move(m));
    join_thread(s.thread);
    {
        const std::lock_guard lock(s.mail_mutex);
        std::vector<Message>().swap(s.mail);  // a start reserves the room again
    }
    s.warm_asked.store(0);
    s.flags.fetch_and(~0x20u);
    s.running.store(false, std::memory_order_release);
}

Flags flags() noexcept {
    const std::uint32_t f = shared().flags.load(std::memory_order_acquire);
    Flags out;
    out.state = static_cast<State>(f & 0x0Fu);
    out.word_events = (f & 0x10u) != 0;
    out.warming = (f & 0x20u) != 0;
    out.pause = (f & 0x40u) != 0 ? PauseKind::AtWord : PauseKind::InPlace;
    if (!shared().running.load(std::memory_order_acquire) && out.state != State::Unavailable) out.state = State::Starting;
    return out;
}

int has_voice(std::string_view language) {
    Shared& s = shared();
    if (static_cast<State>(s.flags.load(std::memory_order_acquire) & 0x0Fu) != State::Ready) return -1;
    const std::lock_guard lock(s.out_mutex);
    detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
    return match_voice(s.snapshot.voices, language) >= 0 ? 1 : 0;
}

Availability availability() {
    Shared& s = shared();
    const Flags f = flags();
    Availability a;
    a.state = f.state;
    a.word_events = f.word_events;
    a.warming = f.warming;
    a.pause = f.pause;
    if (!s.running.load(std::memory_order_acquire)) {
        // nothing started yet (or after shutdown): what the next use opens
        const bool null = s.selected.load() == Backend::Null;
        a.backend = null ? std::string_view("null") : system_name();
        if (!null && system_missing()) {
            a.state = State::Unavailable;
            a.reason = std::string(detail::builtin_missing_reason());
        }
        return a;
    }
    const std::lock_guard lock(s.out_mutex);
    detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
    a.backend = s.snapshot.backend;
    a.reason = s.snapshot.reason;
    return a;
}

Status voices(std::vector<Voice>& out) {
    ensure_thread();
    Shared& s = shared();
    const State st = flags().state;
    if (st == State::Starting) return Status::NotReady;
    if (st == State::Unavailable) {
        report_unavailable_once(std::string(availability().reason));
        return Status::NotAvailable;
    }
    const std::lock_guard lock(s.out_mutex);
    detail::lock_counts().outbox.fetch_add(1, std::memory_order_relaxed);
    out = s.snapshot.voices;
    return Status::Ok;
}

State wait_ready(double timeout_seconds) {
    ensure_thread();
    Shared& s = shared();
    const Clock::time_point deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, timeout_seconds)));
    for (;;) {
        const Flags f = flags();
        if ((f.state != State::Starting && !f.warming) || !s.running.load()) return f.state;
        const Clock::time_point now = Clock::now();
        if (now >= deadline) return f.state;
        const Clock::duration slice = std::min<Clock::duration>(deadline - now, std::chrono::milliseconds(20));
        if (!detail::main_thread_slice(std::chrono::duration<double>(slice).count())) {
            std::unique_lock lock(s.out_mutex);
            s.out_signal.wait_for(lock, slice);
        }
    }
}

namespace null_backend {

void configure(const Config& c) { (void)sync(NullOp::Configure, {}, &c); }
void set_ready() { (void)sync(NullOp::SetReady); }
void set_unavailable(std::string_view reason) { (void)sync(NullOp::SetUnavailable, std::string(reason)); }
bool step() { return sync(NullOp::Step); }
bool fail_current(std::string_view reason) { return sync(NullOp::Fail, std::string(reason)); }
Received last_received() {
    (void)sync();
    return detail::null_last();
}

}  // namespace null_backend
}  // namespace jage::platform::speech
