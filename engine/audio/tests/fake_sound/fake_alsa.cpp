// A stand-in for libasound.so.2 without a sound card: the default PCM does not open, and the library reports why.
#include <cerrno>
#include <cstring>
#include <cstdarg>
#include <cstdio>

using ErrorHandler = void (*)(const char*, int, const char*, int, const char*, ...);

namespace {
ErrorHandler g_handler = nullptr;
int g_printed = 0;
bool started = false, overrun = false;
}  // namespace

extern "C" {
int snd_lib_error_set_handler(ErrorHandler handler) {
    g_handler = handler;
    return 0;
}
int snd_pcm_open(void** pcm, const char* name, int stream, int mode) {
    if (stream == 1 && mode == 1 && std::strcmp(name, "jage-capture") == 0) {
        *pcm = &started;
        started = overrun = false;
        return 0;
    }
    *pcm = nullptr;
    if (g_handler != nullptr) {
        g_handler("pcm.c", 2721, "snd_pcm_open_noupdate", -2, "Unknown PCM %s", name);
    } else {
        std::fprintf(stderr, "ALSA lib pcm.c:2721:(snd_pcm_open_noupdate) Unknown PCM %s\n", name);
        ++g_printed;
    }
    return -2;
}
int snd_pcm_set_params(void* pcm, int, int, unsigned, unsigned, int, unsigned) { return pcm == &started ? 0 : -22; }
int snd_pcm_start(void*) { started = true; return 0; }
long snd_pcm_readi(void*, void* data, unsigned long frames) {
    if (!started || frames == 0) return -EAGAIN;
    if (overrun) { started = false; return -EPIPE; }
    overrun = true;
    *static_cast<float*>(data) = 0.25f;
    return 1;
}
int snd_pcm_get_params(void*, unsigned long*, unsigned long*) { return -22; }
long snd_pcm_writei(void*, const void*, unsigned long) { return -22; }
int snd_pcm_recover(void*, int error, int) {
    if (error != -EPIPE) return -22;
    overrun = false;
    return 0;
}
int snd_pcm_delay(void*, long*) { return -22; }
int snd_pcm_close(void*) { return 0; }
int snd_pcm_drop(void*) { return 0; }
int fake_alsa_printed(void) { return g_printed; }
}
