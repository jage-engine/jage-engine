// The ARCore backend on Android (manual 40, "The ARCore backend"): the C API from the app's libarcore_sdk_c.so and the shell through JNI.
#include <android/api-level.h>
#include <android/hardware_buffer.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCameraMetadataTags.h>
#include <dlfcn.h>
#include <jni.h>

#include <string>

#include "arcore_session.hpp"
#include "arcore_translate.hpp"
#include "jage/platform/android.hpp"

namespace jage::ar {
namespace {

static_assert(ACAMERA_SENSOR_EXPOSURE_TIME == arcore::kTagExposureTime && ACAMERA_SENSOR_ROLLING_SHUTTER_SKEW == arcore::kTagRollingShutterSkew);
static_assert(ACAMERA_CONTROL_AF_MODE == arcore::kTagAfMode && ACAMERA_LENS_FOCUS_DISTANCE == arcore::kTagFocusDistance);
static_assert(ACAMERA_TYPE_INT64 == arcore::kMetadataInt64 && ACAMERA_TYPE_BYTE == arcore::kMetadataByte && ACAMERA_TYPE_FLOAT == arcore::kMetadataFloat);

constexpr const char* kLibrary = "libarcore_sdk_c.so";
constexpr const char* kCameraPermission = "android.permission.CAMERA";

struct Loaded {
    arcore::Api api;
    std::string failure;
};

Loaded load() {
    Loaded l;
    void* lib = ::dlopen(kLibrary, RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) {
        const char* why = ::dlerror();
        l.failure = std::string(kLibrary) + " does not load (" + (why != nullptr ? why : "no reason") + "): an AR app sets player.android_ar in project.json (manual 28, \"ARCore\")";
        return l;
    }
#define JAGE_ARCORE_RESOLVE(name)                                                                  \
    if (l.failure.empty()) {                                                                       \
        l.api.name = reinterpret_cast<decltype(&::name)>(::dlsym(lib, #name));                     \
        if (l.api.name == nullptr) l.failure = std::string(kLibrary) + " has no " #name;           \
    }
    JAGE_ARCORE_FUNCTIONS(JAGE_ARCORE_RESOLVE)
#undef JAGE_ARCORE_RESOLVE
    if (android_get_device_api_level() >= 26) {
        using AcquireFn = void (*)(AHardwareBuffer*);
        using ReleaseFn = void (*)(AHardwareBuffer*);
        using DescribeFn = void (*)(const AHardwareBuffer*, AHardwareBuffer_Desc*);
        static const auto ahb_acquire = reinterpret_cast<AcquireFn>(::dlsym(RTLD_DEFAULT, "AHardwareBuffer_acquire"));
        static const auto ahb_release = reinterpret_cast<ReleaseFn>(::dlsym(RTLD_DEFAULT, "AHardwareBuffer_release"));
        static const auto ahb_describe = reinterpret_cast<DescribeFn>(::dlsym(RTLD_DEFAULT, "AHardwareBuffer_describe"));
        if (ahb_acquire != nullptr && ahb_release != nullptr && ahb_describe != nullptr) {
            l.api.buffer_acquire = [](void* b) { ahb_acquire(static_cast<AHardwareBuffer*>(b)); };
            l.api.buffer_release = [](void* b) { ahb_release(static_cast<AHardwareBuffer*>(b)); };
            l.api.buffer_describe = [](const void* b, std::uint32_t* w, std::uint32_t* h, std::uint32_t* f) {
                AHardwareBuffer_Desc d{};
                ahb_describe(static_cast<const AHardwareBuffer*>(b), &d);
                *w = d.width;
                *h = d.height;
                *f = d.format;
            };
        }
    }
    return l;
}

const Loaded& loaded() {
    static const Loaded l = load();
    return l;
}

bool cleared(JNIEnv* env) {
    if (!env->ExceptionCheck()) return true;
    env->ExceptionClear();
    return false;
}

// The shell's members (engine/build/android/JageActivity.java, an app with player.android_ar), looked up on the calling thread's JNIEnv.
class JniShell final : public arcore::Shell {
public:
    bool java(void*& env, void*& activity, std::string& error) override {
        if (!loaded().failure.empty()) { error = loaded().failure; return false; }
        JNIEnv* e = nullptr;
        jobject a = nullptr;
        if (!attach(e, a, error)) return false;
        env = e;
        activity = a;
        return true;
    }

    int camera_permission() override {
        JNIEnv* env = nullptr;
        jobject activity = nullptr;
        std::string error;
        if (!attach(env, activity, error)) return 0;
        jclass cls = env->GetObjectClass(activity);
        jmethodID m = env->GetMethodID(cls, "jagePermission", "(Ljava/lang/String;)I");
        env->DeleteLocalRef(cls);
        if (!cleared(env) || m == nullptr) return 0;
        jstring name = env->NewStringUTF(kCameraPermission);
        const jint answer = env->CallIntMethod(activity, m, name);
        env->DeleteLocalRef(name);
        return cleared(env) ? answer : 0;
    }

    bool display(std::array<std::int32_t, 3>& out) override {
        JNIEnv* env = nullptr;
        jobject activity = nullptr;
        std::string error;
        if (!attach(env, activity, error)) return false;
        jclass cls = env->GetObjectClass(activity);
        jmethodID m = env->GetMethodID(cls, "jageDisplay", "()[I");
        env->DeleteLocalRef(cls);
        if (!cleared(env) || m == nullptr) return false;
        auto values = static_cast<jintArray>(env->CallObjectMethod(activity, m));
        if (!cleared(env) || values == nullptr) return false;
        const bool three = env->GetArrayLength(values) == 3;
        if (three) env->GetIntArrayRegion(values, 0, 3, out.data());
        env->DeleteLocalRef(values);
        return three && cleared(env);
    }

private:
    static bool attach(JNIEnv*& env, jobject& activity, std::string& error) {
        const platform::JavaContext c = platform::java_context();
        if (c.vm == nullptr || c.activity == nullptr) { error = "no activity: the ARCore backend runs in an Android app"; return false; }
        env = static_cast<JNIEnv*>(platform::java_env());
        if (env == nullptr) { error = "the thread does not attach to the Java VM"; return false; }
        activity = static_cast<jobject>(c.activity);
        return true;
    }
};

JniShell& shell() {
    static JniShell s;
    return s;
}

// A library that did not load leaves the table empty and the shell's java() answers its failure, so configure is Unsupported naming it.
std::unique_ptr<Backend> make_arcore_backend() { return arcore::make_session(loaded().api, shell()); }

struct Registration {
    Registration() noexcept { register_backend(BackendKind::ArCore, &make_arcore_backend); }
};
const Registration g_registration;

}  // namespace
}  // namespace jage::ar
