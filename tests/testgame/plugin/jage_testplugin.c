// The test game's own native library (manual 28, "Native libraries"): one function the C++ module and the C# game call by name.
#include <stdint.h>

#if defined(_WIN32)
#define JAGE_TESTPLUGIN_EXPORT __declspec(dllexport)
#else
#define JAGE_TESTPLUGIN_EXPORT __attribute__((visibility("default")))
#endif

JAGE_TESTPLUGIN_EXPORT uint32_t jage_testplugin_checksum(const uint8_t* data, uint32_t size) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < size; ++i) h = (h ^ data[i]) * 16777619u;
    return h;
}
