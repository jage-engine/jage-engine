// A stand-in of the test plugin with another answer: a planted or replaced file must never be the library a game calls.
#include <stdint.h>

#if defined(_WIN32)
#define JAGE_DECOY_EXPORT __declspec(dllexport)
#else
#define JAGE_DECOY_EXPORT __attribute__((visibility("default")))
#endif

JAGE_DECOY_EXPORT uint32_t jage_testplugin_checksum(const uint8_t* data, uint32_t size) {
    (void)data;
    (void)size;
    return 0xdecafbadu;
}
