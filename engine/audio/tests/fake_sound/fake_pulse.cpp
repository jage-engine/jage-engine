// A stand-in for libpulse-simple.so.0 and libpulse.so.0: takes samples at their rate, loses its server once, or has none (FAKE_PULSE=none).
// Its default sink has two channels, or FAKE_PULSE_SINK=6 or 8 in the server's own order: the surrounds before the centre.
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {
struct Spec { int format; std::uint32_t rate; std::uint8_t channels; };
struct Stream { Spec spec; std::uint64_t frames; };
struct Map { std::uint8_t channels; int map[32]; };
struct Sink { const char* name; std::uint32_t index; const char* description; Spec spec; Map map; };
Map g_map{};  // the one the stream was opened with
int g_loop = 0, g_context = 0, g_operation = 0;
Stream g_stream{};
int g_opened = 0;
bool g_refused = false;
}  // namespace

extern "C" {
void* pa_simple_new(const char*, const char*, int, const char*, const char*, const Spec* spec, const Map* map, const void*, int* error) {
    if (const char* mode = std::getenv("FAKE_PULSE"); mode != nullptr && std::strcmp(mode, "none") == 0) { *error = 6; return nullptr; }
    // gone: the first try after the loss finds no server yet
    if (g_opened == 1 && !g_refused) { g_refused = true; *error = 6; return nullptr; }
    ++g_opened;
    g_stream = {*spec, 0};
    if (map != nullptr) g_map = *map;
    return &g_stream;
}
void pa_simple_free(void*) {}
int pa_simple_write(void* stream, const void*, std::size_t bytes, int* error) {
    auto* s = static_cast<Stream*>(stream);
    const std::uint64_t frames = bytes / (sizeof(float) * s->spec.channels);
    if (g_opened == 1 && s->frames > s->spec.rate / 20) { *error = 11; return -1; }
    s->frames += frames;
    std::this_thread::sleep_for(std::chrono::microseconds(frames * 1000000 / s->spec.rate));
    return 0;
}
int pa_simple_flush(void*, int*) { return 0; }
std::uint64_t pa_simple_get_latency(void*, int* error) { *error = 0; return 16000; }
const char* pa_strerror(int error) { return error == 6 ? "Connection refused" : "Connection terminated"; }
int fake_pulse_opened(void) { return g_opened; }
int fake_pulse_position(int channel) { return channel < g_map.channels ? g_map.map[channel] : -1; }
void* pa_mainloop_new(void) { return &g_loop; }
void* pa_mainloop_get_api(void* loop) { return loop; }
int pa_mainloop_iterate(void*, int, int*) { return 0; }
void pa_mainloop_free(void*) {}
void* pa_context_new(void*, const char*) { return &g_context; }
int pa_context_connect(void*, const char*, int, const void*) { return 0; }
int pa_context_get_state(void*) { return 4; }
void pa_context_disconnect(void*) {}
void pa_context_unref(void*) {}
void* pa_context_get_sink_info_by_name(void* context, const char*, void (*answer)(void*, const Sink*, int, void*), void* user) {
    const char* const asked = std::getenv("FAKE_PULSE_SINK");
    const auto channels = static_cast<std::uint8_t>(asked != nullptr ? std::atoi(asked) : 2);
    const Sink sink{"sink", 0, "a sink", {5, 48000, channels}, {channels, {1, 2, 5, 6, 3, 7, 10, 11}}};
    answer(context, &sink, 0, user);
    answer(context, nullptr, 1, user);
    return &g_operation;
}
void pa_operation_unref(void*) {}
}
