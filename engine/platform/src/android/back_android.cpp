// Android's Back (manual 04, "Back"): the shell's OnBackInvokedCallback reaches the glue's thread here, and the default goes back to the shell.
#include <android/api-level.h>
#include <android/looper.h>
#include <android_native_app_glue.h>
#include <jni.h>

#include <atomic>
#include <cstdint>

#include "android_internal.hpp"
#include "android_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/android.hpp"
#include "jage/platform/backend.hpp"

namespace jage::platform::android {
namespace {

std::atomic<std::uint32_t> g_backs{0};
std::atomic<ALooper*> g_looper{nullptr};
std::atomic<bool> g_by_callback{false};

// The shell's jageBack, on the UI thread: counted, and the glue's thread woken to queue it.
void JNICALL on_back(JNIEnv*, jobject) {
    g_backs.fetch_add(1, std::memory_order_relaxed);
    if (ALooper* looper = g_looper.load(std::memory_order_acquire)) ALooper_wake(looper);
}

// The shell's jageBackDefault: Activity.onBackPressed on the UI thread.
void run_default() noexcept {
    android_app* a = app();
    auto* env = static_cast<JNIEnv*>(java_env());
    if (a == nullptr || a->activity == nullptr || env == nullptr) return;
    jclass cls = env->GetObjectClass(a->activity->clazz);
    const jmethodID method = cls != nullptr ? env->GetMethodID(cls, "jageBackDefault", "()V") : nullptr;
    if (method != nullptr) env->CallVoidMethod(a->activity->clazz, method);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        core::emit(core::Severity::Warning, "platform", "Back: the shell has no jageBackDefault; the Back no consumer took does nothing");
    }
    if (cls != nullptr) env->DeleteLocalRef(cls);
}

}  // namespace

void attach_back(void* env_pointer, void* activity_pointer) {
    auto* env = static_cast<JNIEnv*>(env_pointer);
    auto activity = static_cast<jobject>(activity_pointer);
    if (android_app* a = app()) g_looper.store(a->looper, std::memory_order_release);
    backend::set_back_action(&run_default);
    jclass cls = env->GetObjectClass(activity);
    const JNINativeMethod methods[] = {{"jageBack", "()V", reinterpret_cast<void*>(&on_back)}};
    const jfieldID ready = cls != nullptr && env->RegisterNatives(cls, methods, 1) == JNI_OK ? env->GetFieldID(cls, "jageBackReady", "Z") : nullptr;
    if (ready != nullptr) env->SetBooleanField(activity, ready, JNI_TRUE);
    g_by_callback.store(ready != nullptr && android_get_device_api_level() >= 33, std::memory_order_release);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (ready == nullptr) core::emit(core::Severity::Warning, "platform", "Back: the activity has no jageBack; on API 33 and higher the system's default handles Back");
    if (cls != nullptr) env->DeleteLocalRef(cls);
}

bool back_by_callback() noexcept { return g_by_callback.load(std::memory_order_acquire); }

void deliver_backs(std::uint32_t window) {
    for (std::uint32_t n = g_backs.exchange(0, std::memory_order_relaxed); n > 0; --n) {
        for (const std::int32_t action : {kKeyActionDown, kKeyActionUp}) {
            Event e;
            if (translate_key(KeyInput{action, kKeycodeBack, 0, 0}, window, e)) backend::queue_event(e);
        }
    }
}

}  // namespace jage::platform::android
