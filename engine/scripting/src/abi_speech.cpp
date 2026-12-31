// The speech rows of the ABI table (manual 22, "Engine services"; manual 04, "Text to speech"): jage::platform::speech for C# and modules.
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/speech.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/text_output.hpp"

namespace jage::scripting {
namespace {

namespace sp = platform::speech;

std::string_view view(const char* text, std::uint32_t length) { return text != nullptr ? std::string_view(text, length) : std::string_view(); }

void tts_select(std::uint32_t backend) { sp::select(backend == 1 ? sp::Backend::Null : sp::Backend::System); }

// Read every frame by the C# properties: no lock, no string, no thread started.
std::uint32_t tts_state(std::uint32_t* out) {
    const sp::Flags f = sp::flags();
    if (out != nullptr) {
        out[0] = f.word_events ? 1u : 0u;
        out[1] = f.pause == sp::PauseKind::AtWord ? JAGE_TTS_PAUSE_AT_WORD : JAGE_TTS_PAUSE_IN_PLACE;
        out[2] = sp::speaking() ? 1u : 0u;
        out[3] = sp::paused() ? 1u : 0u;
        out[4] = f.warming ? 1u : 0u;
    }
    return static_cast<std::uint32_t>(f.state);
}

std::uint32_t tts_text(TextOutput out, std::uint32_t which) {
    if (which == JAGE_TTS_TEXT_BACKEND) return out.copy(sp::availability().backend);
    if (which == JAGE_TTS_TEXT_REASON) return out.copy(sp::availability().reason);
    if (which != JAGE_TTS_TEXT_VOICES) return 0;
    std::vector<sp::Voice> voices;
    if (sp::voices(voices) != sp::Status::Ok) return 0;
    std::string text;
    for (const sp::Voice& v : voices) {
        text += v.id + '\t' + v.name + '\t' + v.language + '\t' + std::string(sp::quality_name(v.quality)) + '\t' + (v.network ? "1" : "0") + '\n';
    }
    return out.copy(text);
}
std::uint32_t tts_text_snapshot(std::uint32_t which, char** text) {
    if (text != nullptr) *text = nullptr;
    return tts_text(TextOutput{nullptr, 0, text}, which);
}

std::int32_t tts_speak(const char* text, std::uint32_t length, const char* language, std::uint32_t language_length, const char* voice, std::uint32_t voice_length, const float* params,
                       std::uint32_t flags, std::uint64_t* id) {
    sp::Utterance u;
    u.text = view(text, length);
    u.language = view(language, language_length);
    u.voice = view(voice, voice_length);
    if (params != nullptr) {
        u.rate = params[0];
        u.pitch = params[1];
        u.volume = params[2];
    }
    u.interrupt = (flags & JAGE_TTS_INTERRUPT) != 0;
    sp::UtteranceId got = 0;
    const sp::Status s = sp::speak(u, &got);
    if (id != nullptr) *id = got;
    return static_cast<std::int32_t>(s);
}

std::int32_t tts_control(std::uint32_t op) {
    switch (op) {
    case JAGE_TTS_STOP: return static_cast<std::int32_t>(sp::stop());
    case JAGE_TTS_PAUSE: return static_cast<std::int32_t>(sp::pause());
    case JAGE_TTS_RESUME: return static_cast<std::int32_t>(sp::resume());
    default: return JAGE_TTS_INVALID_PARAMETER;
    }
}

void tts_prepare(const char* language, std::uint32_t language_length, const char* voice, std::uint32_t voice_length) {
    sp::prepare(view(language, language_length), view(voice, voice_length));
}

// The one event taken from the speech queue whose reason did not fit the caller's buffer; the caller asks again at once.
struct Held {
    sp::Event event;
    bool held = false;
};
Held& held() {
    static Held h;
    return h;
}

std::uint32_t tts_event(std::uint32_t* kind, std::uint64_t* id, std::uint32_t* range, char* reason, std::uint32_t capacity) {
    Held& h = held();
    if (!h.held && !sp::poll_one(h.event)) return 0;
    h.held = true;
    const sp::Event& e = h.event;
    if (kind != nullptr) *kind = static_cast<std::uint32_t>(e.type);
    if (id != nullptr) *id = e.id;
    if (range != nullptr) {
        range[0] = e.offset;
        range[1] = e.length;
        range[2] = e.offset16;
        range[3] = e.length16;
        range[4] = static_cast<std::uint32_t>(e.failure);
    }
    const auto need = static_cast<std::uint32_t>(e.reason.size());
    if (need > 0 && (reason == nullptr || capacity < need)) return need + 1;
    if (need > 0) std::memcpy(reason, e.reason.data(), need);
    h.held = false;
    return need + 1;
}

std::int32_t tts_has_voice(const char* language, std::uint32_t length) { return sp::has_voice(view(language, length)); }

std::int32_t tts_null(std::uint32_t op, std::uint32_t arg, const char* text, std::uint32_t length) {
    namespace nb = sp::null_backend;
    switch (op) {
    case JAGE_TTS_NULL_CONFIGURE: {
        nb::Config c;
        c.available = (arg & JAGE_TTS_NULL_AVAILABLE) != 0;
        c.ready = (arg & JAGE_TTS_NULL_READY) != 0;
        c.mode = (arg & JAGE_TTS_NULL_STEPPED) != 0 ? nb::Mode::Stepped : nb::Mode::Immediate;
        c.pause = (arg & JAGE_TTS_NULL_PAUSE_AT_WORD) != 0 ? sp::PauseKind::AtWord : sp::PauseKind::InPlace;
        c.reason = view(text, length);
        nb::configure(c);
        return 1;
    }
    case JAGE_TTS_NULL_SET_READY: nb::set_ready(); return 1;
    case JAGE_TTS_NULL_STEP: return nb::step() ? 1 : 0;
    case JAGE_TTS_NULL_FAIL: return nb::fail_current(view(text, length)) ? 1 : 0;
    case JAGE_TTS_NULL_SET_UNAVAILABLE: nb::set_unavailable(view(text, length)); return 1;
    default: return 0;
    }
}

}  // namespace

void fill_speech_rows(JageApi& t) {
    t.tts_select = &tts_select;
    t.tts_state = &tts_state;
    t.tts_text_snapshot = &tts_text_snapshot;
    t.tts_speak = &tts_speak;
    t.tts_control = &tts_control;
    t.tts_prepare = &tts_prepare;
    t.tts_event = &tts_event;
    t.tts_has_voice = &tts_has_voice;
    t.tts_null = &tts_null;
}

}  // namespace jage::scripting
