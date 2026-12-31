// The shell's window insets and display rotation (manual 04, "Full screen on Android"): its listeners reach the native side here, read by window_state.
#include <jni.h>

#include <cstdint>

#include "android_internal.hpp"
#include "android_translate.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::platform::android {
namespace {

PublishedShellView g_view;

// The shell's jageInsets, on the UI thread at each insets dispatch, display change and configuration change.
void JNICALL on_insets(JNIEnv*, jobject, jint left, jint top, jint right, jint bottom, jint rotation, jboolean wide) {
    ShellView view;
    view.insets[0] = left;
    view.insets[1] = top;
    view.insets[2] = right;
    view.insets[3] = bottom;
    view.rotation = rotation;
    view.display_wide = wide != JNI_FALSE;
    g_view.publish(view);
}

}  // namespace

void attach_insets(void* env_pointer, void* activity_pointer) {
    auto* env = static_cast<JNIEnv*>(env_pointer);
    auto activity = static_cast<jobject>(activity_pointer);
    jclass cls = env->GetObjectClass(activity);
    const JNINativeMethod methods[] = {{"jageInsets", "(IIIIIZ)V", reinterpret_cast<void*>(&on_insets)}};
    const jfieldID ready = cls != nullptr && env->RegisterNatives(cls, methods, 1) == JNI_OK ? env->GetFieldID(cls, "jageInsetsReady", "Z") : nullptr;
    const jmethodID again = ready != nullptr ? env->GetMethodID(cls, "jageInsetsAgain", "()V") : nullptr;
    if (ready != nullptr) env->SetBooleanField(activity, ready, JNI_TRUE);
    if (again != nullptr) env->CallVoidMethod(activity, again);
    const bool missing = env->ExceptionCheck() || again == nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (missing) core::emit(core::Severity::Warning, "platform", "the activity has no jageInsets; the safe area stays the whole window and the orientation Unknown");
    if (cls != nullptr) env->DeleteLocalRef(cls);
}

ShellView current_shell_view() { return g_view.read(); }

}  // namespace jage::platform::android
