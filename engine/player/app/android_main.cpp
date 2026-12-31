// The built player on Android (manual 28, "Android"): the library the activity loads, entered from the platform layer's android_main.
#include <android/api-level.h>

#include "jage/player/determinism_probe.hpp"
#include "jage/player/player.hpp"
#include "jage/audio/audio.hpp"
#include "jage/build/build.hpp"

extern "C" __attribute__((visibility("default"))) int jage_android_main(int argc, char** argv);
extern "C" __attribute__((visibility("default"))) int jage_android_accepts_arguments(void);

// the platform entry asks before the start whether the intent's jage.args count: a runtime that trusts the development key is no product
extern "C" int jage_android_accepts_arguments(void) { return jage::player::accepts_intent_arguments(jage::build::trusted_manifest_key()) ? 1 : 0; }

extern "C" int jage_android_main(int argc, char** argv) {
    bool audio_probe = false;
    bool determinism_probe = false;
    std::string_view device;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--") break;
        if (arg == "--audio-probe") audio_probe = true;
        else if (arg == "--determinism-probe") determinism_probe = true;
        else if (arg == "--audio-device" && i + 1 < argc) device = argv[++i];
    }
    if (determinism_probe) return jage::player::emit_determinism_probe();
    if (audio_probe) {
        if (device.empty()) device = android_get_device_api_level() >= 26 ? "aaudio" : "opensles";
        return jage::audio::output_probe(device) ? 0 : 1;
    }
    return jage::player::main_entry(argc, argv);
}
