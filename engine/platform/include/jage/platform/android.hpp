#pragma once
// Android only: the process's Java VM and the activity, for engine code that calls Java (ARCore's C API, manual 04 "The Java shell").
#if defined(__ANDROID__)
#include <string>

namespace jage::platform {

struct JavaContext {
    void* vm = nullptr;        // JavaVM*
    void* activity = nullptr;  // the activity's jobject, a global reference the framework keeps
};
// Both null before android_main and after it ended.
[[nodiscard]] JavaContext java_context() noexcept;
// The calling thread's JNIEnv*, attached on first use and detached at its exit; null without a VM. The one attach of the engine.
[[nodiscard]] void* java_env() noexcept;
// A library's JNI_OnLoad (null: nothing to do) run inside a call from Java, where its FindClass searches the app's classes as under System.loadLibrary.
[[nodiscard]] bool run_jni_onload(void* jni_onload, std::string& error);

}  // namespace jage::platform
#endif
