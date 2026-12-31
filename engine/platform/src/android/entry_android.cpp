// The native entry of the Java shell's NativeActivity: android_main, the app's directories, logcat (manual 04, "Android").
#include <android/log.h>
#include <android/native_activity.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "android_internal.hpp"
#include "android_translate.hpp"
#include "../common/java_backend.hpp"
#include "../posix/stream_forward.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/android.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"

// The game's entry, defined by the library the shell loads; a missing one ends the activity with a logged error.
extern "C" __attribute__((weak)) int jage_android_main(int argc, char** argv);
// 1 when the runtime trusts the development manifest key, defined beside jage_android_main by the player; absent means no.
extern "C" __attribute__((weak)) int jage_android_accepts_arguments(void);

namespace jage::platform::android {
namespace {

constexpr std::size_t kLogChunk = 4000;  // under logcat's entry limit of about 4 KB

int priority_of(core::Severity s) {
    switch (s) {
        case core::Severity::Trace: return ANDROID_LOG_VERBOSE;
        case core::Severity::Info: return ANDROID_LOG_INFO;
        case core::Severity::Warning: return ANDROID_LOG_WARN;
        case core::Severity::Error: return ANDROID_LOG_ERROR;
        case core::Severity::Fatal: return ANDROID_LOG_FATAL;
    }
    return ANDROID_LOG_INFO;
}

void write_log(int priority, std::string_view text) {
    while (!text.empty()) {
        const std::size_t n = text.size() <= kLogChunk ? text.size() : core::utf8_prefix(text, kLogChunk);
        const std::string part(text.substr(0, n == 0 ? text.size() : n));
        __android_log_write(priority, kLogTag, part.c_str());
        text.remove_prefix(part.size());
    }
}

void logcat_sink(const core::Diagnostic& d, void*) {
    std::string line(d.subsystem);
    line += ": ";
    line += d.message;
    write_log(priority_of(d.severity), line);
}

posix::StreamForwarder g_forward[2];
int g_priorities[] = {ANDROID_LOG_INFO, ANDROID_LOG_WARN};

void stream_sink(std::string_view line, void* context) {
    write_log(*static_cast<const int*>(context), line);
}

void drain_logcat() {
    if (!posix::StreamForwarder::drain(g_forward, std::chrono::seconds(1)))
        core::emit(core::Severity::Warning, "platform", "stdout or stderr did not fully drain to logcat within the shutdown bound");
}

// A Java string as UTF-8; empty when the reference is null.
std::string utf8_of(JNIEnv* env, jstring s) {
    if (s == nullptr) return {};
    const char* chars = env->GetStringUTFChars(s, nullptr);
    std::string out = chars != nullptr ? chars : "";
    if (chars != nullptr) env->ReleaseStringUTFChars(s, chars);
    return out;
}

bool failed(JNIEnv* env) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionClear();
    return true;
}

// Activity.getCacheDir().getAbsolutePath()
std::string cache_dir(JNIEnv* env, jobject activity) {
    jclass activity_class = env->GetObjectClass(activity);
    jmethodID get_cache = env->GetMethodID(activity_class, "getCacheDir", "()Ljava/io/File;");
    if (failed(env) || get_cache == nullptr) return {};
    jobject file = env->CallObjectMethod(activity, get_cache);
    if (failed(env) || file == nullptr) return {};
    jmethodID absolute = env->GetMethodID(env->GetObjectClass(file), "getAbsolutePath", "()Ljava/lang/String;");
    if (failed(env) || absolute == nullptr) return {};
    auto path = static_cast<jstring>(env->CallObjectMethod(file, absolute));
    if (failed(env)) return {};
    return utf8_of(env, path);
}

// Context.getPackageCodePath(): the APK the system installed, which the libraries in lib/<abi> are read from
std::string package_path(JNIEnv* env, jobject activity) {
    jmethodID code_path = env->GetMethodID(env->GetObjectClass(activity), "getPackageCodePath", "()Ljava/lang/String;");
    if (failed(env) || code_path == nullptr) return {};
    auto path = static_cast<jstring>(env->CallObjectMethod(activity, code_path));
    if (failed(env)) return {};
    return utf8_of(env, path);
}

// getApplicationInfo().flags has ApplicationInfo.FLAG_DEBUGGABLE: jage build --development writes android:debuggable
bool debuggable(JNIEnv* env, jobject activity) {
    jclass activity_class = env->GetObjectClass(activity);
    jmethodID get_info = env->GetMethodID(activity_class, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;");
    env->DeleteLocalRef(activity_class);
    if (failed(env) || get_info == nullptr) return false;
    jobject info = env->CallObjectMethod(activity, get_info);
    if (failed(env) || info == nullptr) return false;
    jclass info_class = env->GetObjectClass(info);
    jfieldID flags = env->GetFieldID(info_class, "flags", "I");
    jfieldID flag = failed(env) || flags == nullptr ? nullptr : env->GetStaticFieldID(info_class, "FLAG_DEBUGGABLE", "I");
    bool on = false;
    if (!failed(env) && flags != nullptr && flag != nullptr) on = (env->GetIntField(info, flags) & env->GetStaticIntField(info_class, flag)) != 0;
    env->DeleteLocalRef(info_class);
    env->DeleteLocalRef(info);
    return on;
}

// getIntent().getStringArrayExtra("jage.args"): the command line the shell was started with
std::vector<std::string> intent_arguments(JNIEnv* env, jobject activity) {
    std::vector<std::string> out;
    jmethodID get_intent = env->GetMethodID(env->GetObjectClass(activity), "getIntent", "()Landroid/content/Intent;");
    if (failed(env) || get_intent == nullptr) return out;
    jobject intent = env->CallObjectMethod(activity, get_intent);
    if (failed(env) || intent == nullptr) return out;
    jmethodID extra = env->GetMethodID(env->GetObjectClass(intent), "getStringArrayExtra", "(Ljava/lang/String;)[Ljava/lang/String;");
    if (failed(env) || extra == nullptr) return out;
    auto array = static_cast<jobjectArray>(env->CallObjectMethod(intent, extra, env->NewStringUTF("jage.args")));
    if (failed(env) || array == nullptr) return out;
    const jsize n = env->GetArrayLength(array);
    for (jsize i = 0; i < n && static_cast<std::size_t>(i) < kMaxIntentArguments; ++i) {
        auto s = static_cast<jstring>(env->GetObjectArrayElement(array, i));
        out.push_back(utf8_of(env, s));
        if (s != nullptr) env->DeleteLocalRef(s);
    }
    return out;
}

}  // namespace

void install_logcat() {
    core::set_diagnostic_sink(&logcat_sink, nullptr);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::FILE* streams[] = {stdout, stderr};
    for (std::size_t i = 0; i < 2; ++i)
        if (!g_forward[i].redirect(streams[i], &stream_sink, &g_priorities[i]))
            core::emit(core::Severity::Warning, "platform", "cannot forward a process stream to logcat: it stays where it was");
}

}  // namespace jage::platform::android

namespace jage::platform {
JavaContext java_context() noexcept {
    const android_app* a = android::app();
    if (a == nullptr || a->activity == nullptr || a->destroyRequested != 0) return {};
    return {a->activity->vm, a->activity->clazz};
}
}  // namespace jage::platform

extern "C" void android_main(android_app* app) {
    namespace a = jage::platform::android;
    namespace core = jage::core;
    a::attach(app);
    if (!a::await_turn()) {  // destroyed while an earlier activity's game ran: this one never starts its own
        a::detach();
        return;
    }
    a::install_logcat();
    a::announce_display();
    a::await_resume();
    ANativeActivity* activity = app->activity;
    auto* env = static_cast<JNIEnv*>(jage::platform::java_env());
    const bool attached = env != nullptr;
    std::vector<std::string> args{"jage"};
    std::string cache, package;
    bool development_app = false;
    if (attached) {
        a::attach_back(env, activity->clazz);
        a::attach_insets(env, activity->clazz);
        cache = a::cache_dir(env, activity->clazz);
        package = a::package_path(env, activity->clazz);
        const std::vector<std::string> extra = a::intent_arguments(env, activity->clazz);
        const bool debuggable = a::debuggable(env, activity->clazz);
        const bool development_key = jage_android_accepts_arguments != nullptr && jage_android_accepts_arguments() != 0;
        args = a::command_line(extra, debuggable, development_key);
        development_app = debuggable;
        if (!extra.empty() && !debuggable)
            core::emit(core::Severity::Info, "platform",
                       development_key ? "the intent's jage.args are accepted: this runtime trusts the development key" : "the intent's jage.args are ignored: not a development build");
    } else {
        core::emit(core::Severity::Error, "platform", "android_main could not attach its thread to the Java VM: no cache directory, no arguments");
    }
    const std::string files = activity->internalDataPath != nullptr ? activity->internalDataPath : "";
    if (cache.empty() && !files.empty()) cache = jage::platform::join(files, "cache");  // without JNI: a folder the app can write
    a::set_directories(files, cache);
    a::set_external_directory(activity->externalDataPath != nullptr ? activity->externalDataPath : "");
    jage::platform::set_process_arguments(args);  // game code reads its words after "--" there (Application.CommandLineArgs)
    jage::platform::set_development_app(development_app);
    std::string error;
    if (!a::mount_assets(error)) core::emit(core::Severity::Error, "platform", "the APK's assets are not mounted: " + error);
    jage::platform::set_data_path(a::kAssetRoot);
    if (package.empty()) core::emit(core::Severity::Error, "platform", "the activity names no package file: the libraries in its lib folder cannot be verified");
    jage::platform::set_package_roots({a::kAssetRoot, a::kLibraryRoot, package});
    if (attached && !jage::platform::java::detail::install_jni_backend()) core::emit(core::Severity::Error, "platform", "Java calls from game code are not available");
    else if (attached) (void)jage::platform::java::detail::set_callbacks_ready(true);
    int code = 1;
    if (jage_android_main == nullptr) {
        core::emit(core::Severity::Fatal, "platform", "the library the activity loaded defines no jage_android_main (manual 04, \"Android\")");
    } else {
        std::vector<char*> argv;
        for (std::string& s : args) argv.push_back(s.data());
        argv.push_back(nullptr);
        code = jage_android_main(static_cast<int>(args.size()), argv.data());
    }
    (void)jage::platform::java::detail::set_callbacks_ready(false);
    jage::platform::java::detail::set_backend(nullptr);
    a::drain_logcat();
    if (jage_android_main != nullptr) core::emit(core::Severity::Info, "platform", "jage_android_main returned " + std::to_string(code));
    ANativeActivity_finish(activity);
    while (app->destroyRequested == 0) a::pump(-1);
    a::detach();
}
