// A stand-in for libspeechd.so.2 that platform.speech loads in its place: records the calls, sends the events a test asks for.
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace {

using Callback = void (*)(std::size_t, std::size_t, int);
using CallbackIm = void (*)(std::size_t, std::size_t, int, char*);
struct Connection {
    Callback begin, end, cancel, pause, resume;
    CallbackIm im;
    int private_tail[8];
};
struct Voice {
    char* name;
    char* language;
    char* variant;
};

struct State {
    std::mutex lock;
    Connection* open = nullptr;
    bool fail_open = false;
    int mode = -1, data_mode = -1, notifications = 0, says = 0, cancels = 0, closes = 0;
    int rate = 0, pitch = 0, volume = 0, voice_type = 0;
    std::size_t msg = 0;
    std::string text, voice;
};
State& state() {
    static State s;
    return s;
}

char* copy(const char* s) {
    const std::size_t n = std::strlen(s) + 1;
    char* out = static_cast<char*>(std::malloc(n));
    if (out != nullptr) std::memcpy(out, s, n);
    return out;
}

}  // namespace

extern "C" {

#define JAGE_FAKE_EXPORT __attribute__((visibility("default")))

JAGE_FAKE_EXPORT Connection* spd_open2(const char*, const char*, const char*, int mode, void*, int, char** error) {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    if (s.fail_open) {
        if (error != nullptr) *error = copy("fake: no daemon answers");
        return nullptr;
    }
    s.mode = mode;
    s.open = new Connection{};
    return s.open;
}
JAGE_FAKE_EXPORT void spd_close(Connection* c) {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    if (c == s.open) s.open = nullptr;
    ++s.closes;
    delete c;
}
JAGE_FAKE_EXPORT int spd_say(Connection*, int, const char* text) {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    s.text = text;
    ++s.says;
    return static_cast<int>(++s.msg + 40);
}
JAGE_FAKE_EXPORT int spd_cancel(Connection*) {
    std::lock_guard<std::mutex> hold(state().lock);
    ++state().cancels;
    return 0;
}
JAGE_FAKE_EXPORT int spd_set_notification_on(Connection*, int n) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().notifications |= n;
    return 0;
}
JAGE_FAKE_EXPORT int spd_set_data_mode(Connection*, int m) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().data_mode = m;
    return 0;
}
JAGE_FAKE_EXPORT int spd_set_voice_rate(Connection*, int v) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().rate = v;
    return 0;
}
JAGE_FAKE_EXPORT int spd_set_voice_pitch(Connection*, int v) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().pitch = v;
    return 0;
}
JAGE_FAKE_EXPORT int spd_set_volume(Connection*, int v) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().volume = v;
    return 0;
}
JAGE_FAKE_EXPORT int spd_set_voice_type(Connection*, int v) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().voice_type = v;
    state().voice.clear();
    return 0;
}
JAGE_FAKE_EXPORT int spd_set_synthesis_voice(Connection*, const char* v) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().voice = v;
    return 0;
}
JAGE_FAKE_EXPORT Voice** spd_list_synthesis_voices(Connection*) {
    Voice** list = static_cast<Voice**>(std::calloc(3, sizeof(Voice*)));
    const char* names[2][2] = {{"fake-anna", "de-DE"}, {"fake-ben", "en-US"}};
    for (int i = 0; i < 2; ++i) {
        list[i] = static_cast<Voice*>(std::calloc(1, sizeof(Voice)));
        list[i]->name = copy(names[i][0]);
        list[i]->language = copy(names[i][1]);
        list[i]->variant = copy("none");
    }
    return list;
}
JAGE_FAKE_EXPORT void free_spd_voices(Voice** list) {
    for (Voice** v = list; *v != nullptr; ++v) {
        std::free((*v)->name);
        std::free((*v)->language);
        std::free((*v)->variant);
        std::free(*v);
    }
    std::free(list);
}

// The test's side: the next open fails, the counts, the last message, and an event for the last message.
JAGE_FAKE_EXPORT void jage_fake_speechd_fail_open(int fail) {
    std::lock_guard<std::mutex> hold(state().lock);
    state().fail_open = fail != 0;
}
JAGE_FAKE_EXPORT int jage_fake_speechd_count(const char* what) {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    const std::string w = what;
    if (w == "mode") return s.mode;
    if (w == "data_mode") return s.data_mode;
    if (w == "notifications") return s.notifications;
    if (w == "says") return s.says;
    if (w == "cancels") return s.cancels;
    if (w == "closes") return s.closes;
    if (w == "rate") return s.rate;
    if (w == "pitch") return s.pitch;
    if (w == "volume") return s.volume;
    if (w == "voice_type") return s.voice_type;
    return -1;
}
JAGE_FAKE_EXPORT const char* jage_fake_speechd_text(const char* what) {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    return std::string(what) == "voice" ? s.voice.c_str() : s.text.c_str();
}
// kind: 0 begin, 1 end, 2 cancel, 3 index mark; `stale` sends it for the message before the last.
JAGE_FAKE_EXPORT void jage_fake_speechd_emit(int kind, const char* mark, int stale) {
    Connection* c = nullptr;
    std::size_t msg = 0;
    {
        std::lock_guard<std::mutex> hold(state().lock);
        c = state().open;
        msg = state().msg + 40 - (stale != 0 ? 1 : 0);
    }
    if (c == nullptr) return;
    char buffer[32] = {};
    if (mark != nullptr) std::strncpy(buffer, mark, sizeof buffer - 1);
    switch (kind) {
    case 0: if (c->begin != nullptr) c->begin(msg, 1, 0); break;
    case 1: if (c->end != nullptr) c->end(msg, 1, 1); break;
    case 2: if (c->cancel != nullptr) c->cancel(msg, 1, 3); break;
    default: if (c->im != nullptr) c->im(msg, 1, 2, buffer); break;
    }
}

}  // extern "C"
