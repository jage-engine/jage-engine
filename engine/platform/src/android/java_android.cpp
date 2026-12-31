// The JNI backend of platform::java and the one thread attach of the platform (manual 04, "Java calls", "Threads and the Java VM").
#include <jni.h>
#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "../common/java_backend.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/android.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

std::atomic<JavaVM*> g_vm{nullptr};
std::atomic<std::uint32_t> g_attached{0};
constinit thread_local JNIEnv* t_env = nullptr;

// A thread this file attached detaches when it ends (developer.android.com/training/articles/perf-jni, "Threads").
void detach_at_exit(void* vm) {
    static_cast<JavaVM*>(vm)->DetachCurrentThread();
    t_env = nullptr;
    g_attached.fetch_sub(1, std::memory_order_relaxed);
}

// The key whose destructor detaches; false when the system gave none, and then no thread is attached here.
bool attach_key(pthread_key_t& out) {
    static pthread_key_t key{};
    static const bool made = pthread_key_create(&key, &detach_at_exit) == 0;
    out = key;
    return made;
}

JNIEnv* attach_thread() noexcept {
    if (t_env != nullptr) return t_env;
    JavaVM* vm = g_vm.load(std::memory_order_acquire);
    if (vm == nullptr) {
        const JavaContext c = java_context();
        vm = static_cast<JavaVM*>(c.vm);
        if (vm == nullptr) return nullptr;
        g_vm.store(vm, std::memory_order_release);
    }
    void* env = nullptr;
    if (vm->GetEnv(&env, JNI_VERSION_1_6) == JNI_OK) {
        t_env = static_cast<JNIEnv*>(env);  // a thread Java made or attached itself: never detached here
        return t_env;
    }
    pthread_key_t key{};
    if (!attach_key(key)) {
        core::emit(core::Severity::Error, "platform", "java: no thread key for the detach at thread exit; the thread is not attached");
        return nullptr;
    }
    JNIEnv* attached = nullptr;
    if (vm->AttachCurrentThread(&attached, nullptr) != JNI_OK) return nullptr;
    if (pthread_setspecific(key, vm) != 0) {
        vm->DetachCurrentThread();
        return nullptr;
    }
    g_attached.fetch_add(1, std::memory_order_relaxed);
    t_env = attached;
    return t_env;
}

}  // namespace

void* java_env() noexcept { return attach_thread(); }

bool run_jni_onload(void* jni_onload, std::string& error) {
    if (jni_onload == nullptr) return true;
    struct Load {
        jint (*fn)(JavaVM*, void*);
        JavaVM* vm;
        jint answer;
    } load{reinterpret_cast<jint (*)(JavaVM*, void*)>(jni_onload), static_cast<JavaVM*>(java_context().vm), JNI_ERR};
    if (load.vm == nullptr) { error = "JNI_OnLoad has no Java VM to run in"; return false; }
    // the handler runs below JageCallback's native method, whose class the app's loader made
    const auto run_it = [](const java::Invocation&, java::Value&, void* user) { auto* l = static_cast<Load*>(user); l->answer = l->fn(l->vm, nullptr); };
    const std::string_view interfaces[] = {"java.lang.Runnable"};
    std::uint64_t id = 0;
    java::Handle runnable = 0, cls = 0;
    java::Member run = 0;
    java::Result none;
    java::Status st = java::make_callback(run_it, &load, java::Delivery::Immediate, id);
    if (st == java::Status::Ok) st = java::implement(id, interfaces, runnable);
    if (st == java::Status::Ok) st = java::find_class("java.lang.Runnable", cls);
    if (st == java::Status::Ok) st = java::find_member(cls, java::MemberKind::Method, "run", "()V", run);
    if (st == java::Status::Ok) st = java::call(run, runnable, {}, none);
    java::release(cls);
    java::release(runnable);
    if (id != 0) java::drop_callback(id);
    if (st != java::Status::Ok) { error = "JNI_OnLoad did not run inside a Java call: " + std::string(java::status_name(st)) + " " + java::last_error().message; return false; }
    if (load.answer < JNI_VERSION_1_2) { error = "JNI_OnLoad answered " + std::to_string(load.answer) + ", no JNI version"; return false; }
    return true;
}

namespace java {
namespace {

using detail::Id;
using detail::Listed;
using detail::Ref;
using detail::Slot;

std::string utf8(JNIEnv* env, jstring s) {
    if (s == nullptr) return {};
    const jsize n = env->GetStringLength(s);
    std::u16string text(static_cast<std::size_t>(n), u'\0');
    if (n > 0) env->GetStringRegion(s, 0, n, reinterpret_cast<jchar*>(text.data()));
    Result r;
    r.value = Value::string(std::u16string_view(text));
    return r.as_utf8();
}

std::string descriptor_of(JNIEnv* env, jclass cls, jmethodID get_name) {
    auto name = static_cast<jstring>(env->CallObjectMethod(cls, get_name));
    std::string n = utf8(env, name);
    env->DeleteLocalRef(name);
    if (n == "boolean") return "Z";
    if (n == "byte") return "B";
    if (n == "char") return "C";
    if (n == "short") return "S";
    if (n == "int") return "I";
    if (n == "long") return "J";
    if (n == "float") return "F";
    if (n == "double") return "D";
    if (n == "void") return "V";
    if (n.empty()) return "V";
    for (char& c : n)
        if (c == '.') c = '/';
    return n.front() == '[' ? n : "L" + n + ";";
}

// The reflection the backend uses, looked up once on the thread that installs it.
struct Reflection {
    jclass class_class = nullptr, method_class = nullptr, constructor_class = nullptr, field_class = nullptr, throwable_class = nullptr;
    jmethodID for_name = nullptr, get_name = nullptr, get_methods = nullptr, get_constructors = nullptr, get_field = nullptr;
    jmethodID method_name = nullptr, method_modifiers = nullptr, method_parameters = nullptr, method_return = nullptr;
    jmethodID constructor_parameters = nullptr, field_type = nullptr, field_modifiers = nullptr, get_message = nullptr, get_class_loader = nullptr;
    jobject loader = nullptr;
    // the boxes of the eight primitives, by Type: the class, valueOf and the unboxing method
    jclass box_class[9] = {};
    jmethodID box_value_of[9] = {}, box_value[9] = {};
};

// The boxes, indexed by Type: class, valueOf's descriptor, the unboxing method and its descriptor.
struct BoxName {
    const char* cls;
    const char* value_of;
    const char* value;
    const char* value_descriptor;
};
constexpr BoxName kBoxes[9] = {
    {nullptr, nullptr, nullptr, nullptr},
    {"java/lang/Boolean", "(Z)Ljava/lang/Boolean;", "booleanValue", "()Z"},
    {"java/lang/Byte", "(B)Ljava/lang/Byte;", "byteValue", "()B"},
    {"java/lang/Character", "(C)Ljava/lang/Character;", "charValue", "()C"},
    {"java/lang/Short", "(S)Ljava/lang/Short;", "shortValue", "()S"},
    {"java/lang/Integer", "(I)Ljava/lang/Integer;", "intValue", "()I"},
    {"java/lang/Long", "(J)Ljava/lang/Long;", "longValue", "()J"},
    {"java/lang/Float", "(F)Ljava/lang/Float;", "floatValue", "()F"},
    {"java/lang/Double", "(D)Ljava/lang/Double;", "doubleValue", "()D"},
};

// JageCallback of the shell (manual 04, "Java callbacks"), registered by android_main.
struct Callbacks {
    jclass cls = nullptr;
    jmethodID implement = nullptr;
    jfieldID ready = nullptr;
    std::atomic<bool> registered{false};
};
Callbacks g_callbacks;

jobject JNICALL callback_call(JNIEnv*, jclass, jlong callback, jstring method, jobjectArray args) {
    return static_cast<jobject>(detail::dispatch_callback(static_cast<std::uint64_t>(callback), method, args));
}

class JniBackend final : public detail::Backend {
public:
    bool install(JNIEnv* env, jobject activity) {
        drop_globals(env);
        bool ok = true;
        auto global_class = [&](const char* name) {
            jclass local = ok ? env->FindClass(name) : nullptr;
            if (local == nullptr) {
                env->ExceptionClear();
                ok = false;
                return static_cast<jclass>(nullptr);
            }
            auto g = static_cast<jclass>(env->NewGlobalRef(local));
            env->DeleteLocalRef(local);
            return g;
        };
        auto method = [&](jclass c, const char* name, const char* descriptor, bool is_static = false) {
            jmethodID m = !ok ? nullptr : is_static ? env->GetStaticMethodID(c, name, descriptor) : env->GetMethodID(c, name, descriptor);
            if (m == nullptr || env->ExceptionCheck()) {
                env->ExceptionClear();
                ok = false;
            }
            return m;
        };
        Reflection& r = r_;
        r.class_class = global_class("java/lang/Class");
        r.method_class = global_class("java/lang/reflect/Method");
        r.constructor_class = global_class("java/lang/reflect/Constructor");
        r.field_class = global_class("java/lang/reflect/Field");
        r.throwable_class = global_class("java/lang/Throwable");
        r.for_name = method(r.class_class, "forName", "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;", true);
        r.get_name = method(r.class_class, "getName", "()Ljava/lang/String;");
        r.get_methods = method(r.class_class, "getMethods", "()[Ljava/lang/reflect/Method;");
        r.get_constructors = method(r.class_class, "getConstructors", "()[Ljava/lang/reflect/Constructor;");
        r.get_field = method(r.class_class, "getField", "(Ljava/lang/String;)Ljava/lang/reflect/Field;");
        r.get_class_loader = method(r.class_class, "getClassLoader", "()Ljava/lang/ClassLoader;");
        r.method_name = method(r.method_class, "getName", "()Ljava/lang/String;");
        r.method_modifiers = method(r.method_class, "getModifiers", "()I");
        r.method_parameters = method(r.method_class, "getParameterTypes", "()[Ljava/lang/Class;");
        r.method_return = method(r.method_class, "getReturnType", "()Ljava/lang/Class;");
        r.constructor_parameters = method(r.constructor_class, "getParameterTypes", "()[Ljava/lang/Class;");
        r.field_type = method(r.field_class, "getType", "()Ljava/lang/Class;");
        r.field_modifiers = method(r.field_class, "getModifiers", "()I");
        r.get_message = method(r.throwable_class, "getMessage", "()Ljava/lang/String;");
        for (std::size_t t = 1; t < 9; ++t) {
            r.box_class[t] = global_class(kBoxes[t].cls);
            r.box_value_of[t] = method(r.box_class[t], "valueOf", kBoxes[t].value_of, true);
            r.box_value[t] = method(r.box_class[t], kBoxes[t].value, kBoxes[t].value_descriptor);
        }
        if (ok) {
            // the activity's class is the app's: its loader finds the app's classes, which FindClass on an attached thread does not
            jclass activity_class = env->GetObjectClass(activity);
            jobject loader = env->CallObjectMethod(activity_class, r.get_class_loader);
            env->DeleteLocalRef(activity_class);
            if (env->ExceptionCheck() || loader == nullptr) {
                env->ExceptionClear();
                ok = false;
            } else {
                r.loader = env->NewGlobalRef(loader);
                env->DeleteLocalRef(loader);
            }
        }
        if (!ok) drop_globals(env);
        return ok;
    }

    // The globals of an earlier install (a second android_main in the process) or of a failed one.
    void drop_globals(JNIEnv* env) {
        for (jobject g : {static_cast<jobject>(r_.class_class), static_cast<jobject>(r_.method_class), static_cast<jobject>(r_.constructor_class),
                          static_cast<jobject>(r_.field_class), static_cast<jobject>(r_.throwable_class), r_.loader})
            if (g != nullptr) env->DeleteGlobalRef(g);
        for (jclass g : r_.box_class)
            if (g != nullptr) env->DeleteGlobalRef(g);
        r_ = Reflection{};
    }

    bool available() noexcept override { return java_context().activity != nullptr; }
    bool attach() noexcept override { return attach_thread() != nullptr; }
    std::uint32_t attached_threads() noexcept override { return g_attached.load(std::memory_order_relaxed); }

    Ref activity() noexcept override {
        const JavaContext c = java_context();
        return c.activity == nullptr ? nullptr : t_env->NewLocalRef(static_cast<jobject>(c.activity));
    }

    Ref load_class(std::string_view binary) noexcept override {
        JNIEnv* env = t_env;
        std::u16string name;
        for (char c : binary) name += static_cast<char16_t>(static_cast<unsigned char>(c));
        jstring n = env->NewString(reinterpret_cast<const jchar*>(name.data()), static_cast<jsize>(name.size()));
        if (n == nullptr) return nullptr;
        jobject cls = env->CallStaticObjectMethod(r_.class_class, r_.for_name, n, JNI_FALSE, r_.loader);
        env->DeleteLocalRef(n);
        return env->ExceptionCheck() ? nullptr : cls;
    }

    Ref object_class(Ref object) noexcept override { return t_env->GetObjectClass(static_cast<jobject>(object)); }

    bool class_name(Ref cls, std::string& out) noexcept override {
        auto s = static_cast<jstring>(t_env->CallObjectMethod(static_cast<jobject>(cls), r_.get_name));
        if (t_env->ExceptionCheck()) return false;
        out = utf8(t_env, s);
        t_env->DeleteLocalRef(s);
        return true;
    }

    Id lookup(Ref cls, MemberKind kind, const char* name, const char* descriptor) noexcept override {
        auto c = static_cast<jclass>(cls);
        switch (kind) {
            case MemberKind::Method: return t_env->GetMethodID(c, name, descriptor);
            case MemberKind::StaticMethod: return t_env->GetStaticMethodID(c, name, descriptor);
            case MemberKind::Constructor: return t_env->GetMethodID(c, "<init>", descriptor);
            case MemberKind::Field: return t_env->GetFieldID(c, name, descriptor);
            case MemberKind::StaticField: return t_env->GetStaticFieldID(c, name, descriptor);
        }
        return nullptr;
    }

    bool members(Ref cls, MemberKind kind, std::string_view name, std::vector<Listed>& out) noexcept override {
        JNIEnv* env = t_env;
        constexpr jint kStatic = 0x0008;  // java.lang.reflect.Modifier.STATIC
        auto c = static_cast<jclass>(cls);
        if (kind == MemberKind::Field || kind == MemberKind::StaticField) {
            std::u16string n;
            for (char ch : name) n += static_cast<char16_t>(static_cast<unsigned char>(ch));
            jstring jn = env->NewString(reinterpret_cast<const jchar*>(n.data()), static_cast<jsize>(n.size()));
            jobject field = env->CallObjectMethod(c, r_.get_field, jn);
            env->DeleteLocalRef(jn);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();  // NoSuchFieldException: no public field of the name
                return true;
            }
            auto type = static_cast<jclass>(env->CallObjectMethod(field, r_.field_type));
            const jint modifiers = env->CallIntMethod(field, r_.field_modifiers);
            Listed l;
            l.descriptor = descriptor_of(env, type, r_.get_name);
            l.is_static = (modifiers & kStatic) != 0;
            l.id = env->FromReflectedField(field);
            env->DeleteLocalRef(type);
            env->DeleteLocalRef(field);
            if (env->ExceptionCheck()) return false;
            out.push_back(std::move(l));
            return true;
        }
        const bool ctor = kind == MemberKind::Constructor;
        auto all = static_cast<jobjectArray>(env->CallObjectMethod(c, ctor ? r_.get_constructors : r_.get_methods));
        if (env->ExceptionCheck() || all == nullptr) return false;
        const jsize n = env->GetArrayLength(all);
        for (jsize i = 0; i < n; ++i) {
            jobject m = env->GetObjectArrayElement(all, i);
            if (!ctor) {
                auto mn = static_cast<jstring>(env->CallObjectMethod(m, r_.method_name));
                const bool same = utf8(env, mn) == name;
                env->DeleteLocalRef(mn);
                if (!same) {
                    env->DeleteLocalRef(m);
                    continue;
                }
            }
            Listed l;
            l.is_static = !ctor && (env->CallIntMethod(m, r_.method_modifiers) & kStatic) != 0;
            auto params = static_cast<jobjectArray>(env->CallObjectMethod(m, ctor ? r_.constructor_parameters : r_.method_parameters));
            l.descriptor = "(";
            const jsize count = params == nullptr ? 0 : env->GetArrayLength(params);
            for (jsize k = 0; k < count; ++k) {
                auto p = static_cast<jclass>(env->GetObjectArrayElement(params, k));
                l.descriptor += descriptor_of(env, p, r_.get_name);
                env->DeleteLocalRef(p);
            }
            env->DeleteLocalRef(params);
            l.descriptor += ')';
            if (ctor) {
                l.descriptor += 'V';
            } else {
                auto rt = static_cast<jclass>(env->CallObjectMethod(m, r_.method_return));
                l.descriptor += descriptor_of(env, rt, r_.get_name);
                env->DeleteLocalRef(rt);
            }
            l.id = env->FromReflectedMethod(m);
            env->DeleteLocalRef(m);
            if (env->ExceptionCheck()) {
                env->DeleteLocalRef(all);
                return false;
            }
            out.push_back(std::move(l));
        }
        env->DeleteLocalRef(all);
        return true;
    }

    bool instance_of(Ref object, Ref cls) noexcept override { return t_env->IsInstanceOf(static_cast<jobject>(object), static_cast<jclass>(cls)) == JNI_TRUE; }
    bool assignable(Ref from, Ref to) noexcept override { return t_env->IsAssignableFrom(static_cast<jclass>(from), static_cast<jclass>(to)) == JNI_TRUE; }
    bool same(Ref a, Ref b) noexcept override { return t_env->IsSameObject(static_cast<jobject>(a), static_cast<jobject>(b)) == JNI_TRUE; }

    Slot invoke(Id id, MemberKind kind, Ref target, Type result, const Slot* args) noexcept override {
        JNIEnv* env = t_env;
        auto m = static_cast<jmethodID>(id);
        const auto* a = reinterpret_cast<const jvalue*>(args);
        Slot s;
        s.j = 0;
        if (kind == MemberKind::Constructor) {
            s.l = env->NewObjectA(static_cast<jclass>(target), m, a);
            return s;
        }
        if (kind == MemberKind::StaticMethod) {
            auto c = static_cast<jclass>(target);
            switch (result) {
                case Type::Void: env->CallStaticVoidMethodA(c, m, a); break;
                case Type::Boolean: s.z = env->CallStaticBooleanMethodA(c, m, a); break;
                case Type::Byte: s.b = env->CallStaticByteMethodA(c, m, a); break;
                case Type::Char: s.c = static_cast<char16_t>(env->CallStaticCharMethodA(c, m, a)); break;
                case Type::Short: s.s = env->CallStaticShortMethodA(c, m, a); break;
                case Type::Int: s.i = env->CallStaticIntMethodA(c, m, a); break;
                case Type::Long: s.j = env->CallStaticLongMethodA(c, m, a); break;
                case Type::Float: s.f = env->CallStaticFloatMethodA(c, m, a); break;
                case Type::Double: s.d = env->CallStaticDoubleMethodA(c, m, a); break;
                case Type::String: case Type::Object: s.l = env->CallStaticObjectMethodA(c, m, a); break;
            }
            return s;
        }
        auto o = static_cast<jobject>(target);
        switch (result) {
            case Type::Void: env->CallVoidMethodA(o, m, a); break;
            case Type::Boolean: s.z = env->CallBooleanMethodA(o, m, a); break;
            case Type::Byte: s.b = env->CallByteMethodA(o, m, a); break;
            case Type::Char: s.c = static_cast<char16_t>(env->CallCharMethodA(o, m, a)); break;
            case Type::Short: s.s = env->CallShortMethodA(o, m, a); break;
            case Type::Int: s.i = env->CallIntMethodA(o, m, a); break;
            case Type::Long: s.j = env->CallLongMethodA(o, m, a); break;
            case Type::Float: s.f = env->CallFloatMethodA(o, m, a); break;
            case Type::Double: s.d = env->CallDoubleMethodA(o, m, a); break;
            case Type::String: case Type::Object: s.l = env->CallObjectMethodA(o, m, a); break;
        }
        return s;
    }

    Slot get_field(Id id, bool is_static, Ref target, Type type) noexcept override {
        JNIEnv* env = t_env;
        auto f = static_cast<jfieldID>(id);
        Slot s;
        s.j = 0;
        if (is_static) {
            auto c = static_cast<jclass>(target);
            switch (type) {
                case Type::Boolean: s.z = env->GetStaticBooleanField(c, f); break;
                case Type::Byte: s.b = env->GetStaticByteField(c, f); break;
                case Type::Char: s.c = static_cast<char16_t>(env->GetStaticCharField(c, f)); break;
                case Type::Short: s.s = env->GetStaticShortField(c, f); break;
                case Type::Int: s.i = env->GetStaticIntField(c, f); break;
                case Type::Long: s.j = env->GetStaticLongField(c, f); break;
                case Type::Float: s.f = env->GetStaticFloatField(c, f); break;
                case Type::Double: s.d = env->GetStaticDoubleField(c, f); break;
                default: s.l = env->GetStaticObjectField(c, f); break;
            }
            return s;
        }
        auto o = static_cast<jobject>(target);
        switch (type) {
            case Type::Boolean: s.z = env->GetBooleanField(o, f); break;
            case Type::Byte: s.b = env->GetByteField(o, f); break;
            case Type::Char: s.c = static_cast<char16_t>(env->GetCharField(o, f)); break;
            case Type::Short: s.s = env->GetShortField(o, f); break;
            case Type::Int: s.i = env->GetIntField(o, f); break;
            case Type::Long: s.j = env->GetLongField(o, f); break;
            case Type::Float: s.f = env->GetFloatField(o, f); break;
            case Type::Double: s.d = env->GetDoubleField(o, f); break;
            default: s.l = env->GetObjectField(o, f); break;
        }
        return s;
    }

    void set_field(Id id, bool is_static, Ref target, Type type, Slot v) noexcept override {
        JNIEnv* env = t_env;
        auto f = static_cast<jfieldID>(id);
        if (is_static) {
            auto c = static_cast<jclass>(target);
            switch (type) {
                case Type::Boolean: env->SetStaticBooleanField(c, f, v.z); break;
                case Type::Byte: env->SetStaticByteField(c, f, v.b); break;
                case Type::Char: env->SetStaticCharField(c, f, v.c); break;
                case Type::Short: env->SetStaticShortField(c, f, v.s); break;
                case Type::Int: env->SetStaticIntField(c, f, v.i); break;
                case Type::Long: env->SetStaticLongField(c, f, v.j); break;
                case Type::Float: env->SetStaticFloatField(c, f, v.f); break;
                case Type::Double: env->SetStaticDoubleField(c, f, v.d); break;
                default: env->SetStaticObjectField(c, f, static_cast<jobject>(v.l)); break;
            }
            return;
        }
        auto o = static_cast<jobject>(target);
        switch (type) {
            case Type::Boolean: env->SetBooleanField(o, f, v.z); break;
            case Type::Byte: env->SetByteField(o, f, v.b); break;
            case Type::Char: env->SetCharField(o, f, v.c); break;
            case Type::Short: env->SetShortField(o, f, v.s); break;
            case Type::Int: env->SetIntField(o, f, v.i); break;
            case Type::Long: env->SetLongField(o, f, v.j); break;
            case Type::Float: env->SetFloatField(o, f, v.f); break;
            case Type::Double: env->SetDoubleField(o, f, v.d); break;
            default: env->SetObjectField(o, f, static_cast<jobject>(v.l)); break;
        }
    }

    Ref new_string(const char16_t* text, std::int32_t length) noexcept override { return t_env->NewString(reinterpret_cast<const jchar*>(text), length); }
    std::int32_t string_length(Ref s) noexcept override { return t_env->GetStringLength(static_cast<jstring>(s)); }
    void string_region(Ref s, std::int32_t length, char16_t* out) noexcept override { t_env->GetStringRegion(static_cast<jstring>(s), 0, length, reinterpret_cast<jchar*>(out)); }

    Ref new_array(Type element, std::int32_t length, Ref element_class) noexcept override {
        JNIEnv* env = t_env;
        switch (element) {
            case Type::Boolean: return env->NewBooleanArray(length);
            case Type::Byte: return env->NewByteArray(length);
            case Type::Char: return env->NewCharArray(length);
            case Type::Short: return env->NewShortArray(length);
            case Type::Int: return env->NewIntArray(length);
            case Type::Long: return env->NewLongArray(length);
            case Type::Float: return env->NewFloatArray(length);
            case Type::Double: return env->NewDoubleArray(length);
            default: return env->NewObjectArray(length, static_cast<jclass>(element_class), nullptr);
        }
    }
    std::int32_t array_length(Ref array) noexcept override { return t_env->GetArrayLength(static_cast<jarray>(array)); }

    void set_region(Ref array, Type element, std::int32_t n, const void* d) noexcept override {
        JNIEnv* env = t_env;
        switch (element) {
            case Type::Boolean: env->SetBooleanArrayRegion(static_cast<jbooleanArray>(array), 0, n, static_cast<const jboolean*>(d)); break;
            case Type::Byte: env->SetByteArrayRegion(static_cast<jbyteArray>(array), 0, n, static_cast<const jbyte*>(d)); break;
            case Type::Char: env->SetCharArrayRegion(static_cast<jcharArray>(array), 0, n, static_cast<const jchar*>(d)); break;
            case Type::Short: env->SetShortArrayRegion(static_cast<jshortArray>(array), 0, n, static_cast<const jshort*>(d)); break;
            case Type::Int: env->SetIntArrayRegion(static_cast<jintArray>(array), 0, n, static_cast<const jint*>(d)); break;
            case Type::Long: env->SetLongArrayRegion(static_cast<jlongArray>(array), 0, n, static_cast<const jlong*>(d)); break;
            case Type::Float: env->SetFloatArrayRegion(static_cast<jfloatArray>(array), 0, n, static_cast<const jfloat*>(d)); break;
            case Type::Double: env->SetDoubleArrayRegion(static_cast<jdoubleArray>(array), 0, n, static_cast<const jdouble*>(d)); break;
            default: break;
        }
    }

    void get_region(Ref array, Type element, std::int32_t n, void* d) noexcept override {
        JNIEnv* env = t_env;
        switch (element) {
            case Type::Boolean: env->GetBooleanArrayRegion(static_cast<jbooleanArray>(array), 0, n, static_cast<jboolean*>(d)); break;
            case Type::Byte: env->GetByteArrayRegion(static_cast<jbyteArray>(array), 0, n, static_cast<jbyte*>(d)); break;
            case Type::Char: env->GetCharArrayRegion(static_cast<jcharArray>(array), 0, n, static_cast<jchar*>(d)); break;
            case Type::Short: env->GetShortArrayRegion(static_cast<jshortArray>(array), 0, n, static_cast<jshort*>(d)); break;
            case Type::Int: env->GetIntArrayRegion(static_cast<jintArray>(array), 0, n, static_cast<jint*>(d)); break;
            case Type::Long: env->GetLongArrayRegion(static_cast<jlongArray>(array), 0, n, static_cast<jlong*>(d)); break;
            case Type::Float: env->GetFloatArrayRegion(static_cast<jfloatArray>(array), 0, n, static_cast<jfloat*>(d)); break;
            case Type::Double: env->GetDoubleArrayRegion(static_cast<jdoubleArray>(array), 0, n, static_cast<jdouble*>(d)); break;
            default: break;
        }
    }

    Ref array_element(Ref array, std::int32_t index) noexcept override { return t_env->GetObjectArrayElement(static_cast<jobjectArray>(array), index); }
    void set_array_element(Ref array, std::int32_t index, Ref value) noexcept override {
        t_env->SetObjectArrayElement(static_cast<jobjectArray>(array), index, static_cast<jobject>(value));
    }

    bool take_exception(std::string& exception_class, std::string& message) noexcept override {
        JNIEnv* env = t_env;
        if (env == nullptr || !env->ExceptionCheck()) return false;
        jthrowable t = env->ExceptionOccurred();
        env->ExceptionClear();  // most JNI functions may not run while one is pending
        jclass c = env->GetObjectClass(t);
        auto n = static_cast<jstring>(env->CallObjectMethod(c, r_.get_name));
        if (env->ExceptionCheck()) env->ExceptionClear();
        else exception_class = utf8(env, n);
        auto m = static_cast<jstring>(env->CallObjectMethod(t, r_.get_message));
        if (env->ExceptionCheck()) env->ExceptionClear();
        else message = utf8(env, m);
        if (n != nullptr) env->DeleteLocalRef(n);
        if (m != nullptr) env->DeleteLocalRef(m);
        env->DeleteLocalRef(c);
        env->DeleteLocalRef(t);
        return true;
    }

    double reference_ns(Ref receiver, std::uint32_t calls) noexcept override {
        JNIEnv* env = t_env;
        if (env == nullptr || calls == 0) return -1;
        jclass cls = env->FindClass(receiver == nullptr ? "java/lang/Math" : "java/lang/Object");
        if (cls == nullptr) {
            env->ExceptionClear();
            return -1;
        }
        jmethodID id = receiver == nullptr ? env->GetStaticMethodID(cls, "abs", "(I)I") : env->GetMethodID(cls, "hashCode", "()I");
        if (id == nullptr) {
            env->ExceptionClear();
            env->DeleteLocalRef(cls);
            return -1;
        }
        jvalue arg{};
        std::int64_t sum = 0;
        bool thrown = false;
        const std::int64_t start = monotonic_ns();
        for (std::uint32_t i = 0; i < calls && !thrown; ++i) {
            arg.i = -static_cast<jint>(i & 0xFFFF);
            sum += receiver == nullptr ? env->CallStaticIntMethodA(cls, id, &arg) : env->CallIntMethodA(static_cast<jobject>(receiver), id, &arg) & 1;
            thrown = env->ExceptionCheck() == JNI_TRUE;  // as the surface's call checks after each JNI call; nothing more is called after one
        }
        const std::int64_t end = monotonic_ns();
        if (thrown) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return thrown || sum < 0 ? -1 : static_cast<double>(end - start) / calls;
    }
    Ref new_local(Ref r) noexcept override { return r == nullptr ? nullptr : t_env->NewLocalRef(static_cast<jobject>(r)); }

    bool callbacks_registered() noexcept override { return g_callbacks.registered.load(std::memory_order_acquire); }

    Ref proxy(std::uint64_t callback, const Ref* interfaces, std::uint32_t count) noexcept override {
        JNIEnv* env = t_env;
        if (!callbacks_registered()) return nullptr;
        jobjectArray classes = env->NewObjectArray(static_cast<jsize>(count), r_.class_class, nullptr);
        if (classes == nullptr) return nullptr;
        for (std::uint32_t i = 0; i < count; ++i) env->SetObjectArrayElement(classes, static_cast<jsize>(i), static_cast<jobject>(interfaces[i]));
        jobject p = env->ExceptionCheck() ? nullptr : env->CallStaticObjectMethod(g_callbacks.cls, g_callbacks.implement, static_cast<jlong>(callback), classes, r_.loader);
        env->DeleteLocalRef(classes);
        return env->ExceptionCheck() ? nullptr : p;
    }

    Type unbox(Ref object, Slot& value) noexcept override {
        JNIEnv* env = t_env;
        jclass c = env->GetObjectClass(static_cast<jobject>(object));
        std::size_t t = 1;
        while (t < 9 && env->IsSameObject(c, r_.box_class[t]) != JNI_TRUE) ++t;
        env->DeleteLocalRef(c);
        if (t == 9) return Type::Void;
        auto o = static_cast<jobject>(object);
        value.j = 0;
        switch (static_cast<Type>(t)) {
            case Type::Boolean: value.z = env->CallBooleanMethod(o, r_.box_value[t]); break;
            case Type::Byte: value.b = env->CallByteMethod(o, r_.box_value[t]); break;
            case Type::Char: value.c = static_cast<char16_t>(env->CallCharMethod(o, r_.box_value[t])); break;
            case Type::Short: value.s = env->CallShortMethod(o, r_.box_value[t]); break;
            case Type::Int: value.i = env->CallIntMethod(o, r_.box_value[t]); break;
            case Type::Long: value.j = env->CallLongMethod(o, r_.box_value[t]); break;
            case Type::Float: value.f = env->CallFloatMethod(o, r_.box_value[t]); break;
            default: value.d = env->CallDoubleMethod(o, r_.box_value[t]); break;
        }
        return static_cast<Type>(t);
    }

    Ref box(Type type, Slot v) noexcept override {
        const auto t = static_cast<std::size_t>(type);
        if (t == 0 || t >= 9) return nullptr;
        jvalue arg{};
        arg.j = v.j;
        return t_env->CallStaticObjectMethodA(r_.box_class[t], r_.box_value_of[t], &arg);
    }

    Ref new_global(Ref r) noexcept override { return r == nullptr ? nullptr : t_env->NewGlobalRef(static_cast<jobject>(r)); }
    void delete_global(Ref r) noexcept override {
        if (r != nullptr) t_env->DeleteGlobalRef(static_cast<jobject>(r));
    }
    void delete_local(Ref r) noexcept override {
        if (r != nullptr) t_env->DeleteLocalRef(static_cast<jobject>(r));
    }

private:
    Reflection r_;
};

JniBackend& jni() {
    static JniBackend b;
    return b;
}

}  // namespace

namespace detail {

bool install_jni_backend() noexcept {
    JNIEnv* env = attach_thread();
    const JavaContext c = java_context();
    if (env == nullptr || c.activity == nullptr) return false;
    if (!jni().install(env, static_cast<jobject>(c.activity))) {
        core::emit(core::Severity::Error, "platform", "java: the reflection classes or the app's class loader are not reachable; Java calls answer NotAvailable");
        return false;
    }
    set_backend(&jni());
    return true;
}

bool set_callbacks_ready(bool ready) noexcept {
    JNIEnv* env = attach_thread();
    Callbacks& c = g_callbacks;
    if (!ready) {
        c.registered.store(false, std::memory_order_release);
        if (env != nullptr && c.cls != nullptr && c.ready != nullptr) env->SetStaticBooleanField(c.cls, c.ready, JNI_FALSE);
        return true;
    }
    Backend* b = backend();
    if (env == nullptr || b != &jni()) return false;
    if (c.cls == nullptr) {
        auto local = static_cast<jclass>(b->load_class("io.jage.shell.JageCallback"));
        if (local != nullptr) {
            c.cls = static_cast<jclass>(env->NewGlobalRef(local));
            env->DeleteLocalRef(local);
        }
        const JNINativeMethod methods[] = {{"call", "(JLjava/lang/String;[Ljava/lang/Object;)Ljava/lang/Object;", reinterpret_cast<void*>(&callback_call)}};
        if (c.cls != nullptr && env->RegisterNatives(c.cls, methods, 1) == JNI_OK) {
            c.implement = env->GetStaticMethodID(c.cls, "implement", "(J[Ljava/lang/Class;Ljava/lang/ClassLoader;)Ljava/lang/Object;");
            c.ready = c.implement != nullptr ? env->GetStaticFieldID(c.cls, "ready", "Z") : nullptr;
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (c.ready == nullptr) {
        core::emit(core::Severity::Error, "platform", "java: the shell's JageCallback is not registered; Java cannot call back (manual 04, \"Java callbacks\")");
        return false;
    }
    env->SetStaticBooleanField(c.cls, c.ready, JNI_TRUE);
    c.registered.store(true, std::memory_order_release);
    return true;
}

}  // namespace detail
}  // namespace java
}  // namespace jage::platform
