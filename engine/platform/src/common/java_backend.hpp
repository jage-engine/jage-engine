#pragma once
// The seam under platform::java (manual 04, "Java calls"): JNI primitives on opaque references. The JNI backend and the tests' fake implement it.
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/java.hpp"
#include "jage/platform/java_report.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::java::detail {

using Ref = void*;  // a jobject: local unless the common code made it global
using Id = void*;   // a jmethodID or jfieldID

// The bytes of a jvalue.
union Slot {
    std::uint8_t z;
    std::int8_t b;
    char16_t c;
    std::int16_t s;
    std::int32_t i;
    std::int64_t j;
    float f;
    double d;
    Ref l;
};
static_assert(sizeof(Slot) == 8);

// One public member that reflection lists: its JNI descriptor ("(ILjava/lang/String;)V", "I" for a field) and its id.
struct Listed {
    std::string descriptor;
    bool is_static = false;
    Id id = nullptr;
};

class Backend {
public:
    virtual ~Backend() = default;
    [[nodiscard]] virtual bool available() noexcept = 0;  // a VM and an activity
    // Makes the calling thread able to call; a thread the backend attached detaches at its exit. False when refused.
    [[nodiscard]] virtual bool attach() noexcept = 0;
    [[nodiscard]] virtual std::uint32_t attached_threads() noexcept = 0;
    [[nodiscard]] virtual Ref activity() noexcept = 0;                  // a local reference, null without one
    [[nodiscard]] virtual Ref load_class(std::string_view binary) noexcept = 0;  // a.b.C$D or [I through the app's loader; null with a pending exception
    [[nodiscard]] virtual Ref object_class(Ref object) noexcept = 0;    // a local reference
    [[nodiscard]] virtual bool class_name(Ref cls, std::string& out) noexcept = 0;  // Class.getName()
    // The member with exactly this descriptor; null with a pending exception.
    [[nodiscard]] virtual Id lookup(Ref cls, MemberKind kind, const char* name, const char* descriptor) noexcept = 0;
    // The public members of a name (constructors: all), inherited ones included; false with a pending exception.
    [[nodiscard]] virtual bool members(Ref cls, MemberKind kind, std::string_view name, std::vector<Listed>& out) noexcept = 0;
    [[nodiscard]] virtual bool instance_of(Ref object, Ref cls) noexcept = 0;
    [[nodiscard]] virtual bool assignable(Ref from, Ref to) noexcept = 0;
    [[nodiscard]] virtual bool same(Ref a, Ref b) noexcept = 0;
    // A method or constructor call; `result` selects the typed JNI function (Object for String and arrays); a constructor answers the object.
    [[nodiscard]] virtual Slot invoke(Id id, MemberKind kind, Ref target, Type result, const Slot* args) noexcept = 0;
    [[nodiscard]] virtual Slot get_field(Id id, bool is_static, Ref target, Type type) noexcept = 0;
    virtual void set_field(Id id, bool is_static, Ref target, Type type, Slot value) noexcept = 0;
    [[nodiscard]] virtual Ref new_string(const char16_t* text, std::int32_t length) noexcept = 0;
    [[nodiscard]] virtual std::int32_t string_length(Ref s) noexcept = 0;
    virtual void string_region(Ref s, std::int32_t length, char16_t* out) noexcept = 0;
    // A primitive array, or for Object an array of `element_class`.
    [[nodiscard]] virtual Ref new_array(Type element, std::int32_t length, Ref element_class) noexcept = 0;
    [[nodiscard]] virtual std::int32_t array_length(Ref array) noexcept = 0;
    virtual void set_region(Ref array, Type element, std::int32_t length, const void* data) noexcept = 0;
    virtual void get_region(Ref array, Type element, std::int32_t length, void* out) noexcept = 0;
    [[nodiscard]] virtual Ref array_element(Ref array, std::int32_t index) noexcept = 0;
    virtual void set_array_element(Ref array, std::int32_t index, Ref value) noexcept = 0;
    // When an exception is pending: clears it, then reads its class name and message; false when none was pending.
    [[nodiscard]] virtual bool take_exception(std::string& exception_class, std::string& message) noexcept = 0;
    [[nodiscard]] virtual Ref new_global(Ref r) noexcept = 0;
    virtual void delete_global(Ref r) noexcept = 0;
    virtual void delete_local(Ref r) noexcept = 0;
    [[nodiscard]] virtual Ref new_local(Ref r) noexcept = 0;
    // Java calling back: whether JageCallback's native method is registered.
    [[nodiscard]] virtual bool callbacks_registered() noexcept = 0;
    // JageCallback.implement: a proxy of the interface classes that calls back with this id; null with a pending exception.
    [[nodiscard]] virtual Ref proxy(std::uint64_t callback, const Ref* interfaces, std::uint32_t count) noexcept = 0;
    // A boxed primitive's type and value (Boolean, Byte, Character, Short, Integer, Long, Float, Double by class); Void for any other object.
    [[nodiscard]] virtual Type unbox(Ref object, Slot& value) noexcept = 0;
    [[nodiscard]] virtual Ref box(Type type, Slot value) noexcept = 0;  // Integer.valueOf and its twins; null with a pending exception
    // The cost reference: nanoseconds per hand-written call, Math.abs(I)I without a receiver, else the receiver's hashCode()I; -1 if none.
    [[nodiscard]] virtual double reference_ns(Ref receiver, std::uint32_t calls) noexcept = 0;
};

// android_main installs the JNI backend, tests a fake; null answers NotAvailable. Handles and members of an earlier backend are dropped.
void set_backend(Backend* backend) noexcept;
[[nodiscard]] Backend* backend() noexcept;
#if defined(__ANDROID__)
[[nodiscard]] bool install_jni_backend() noexcept;  // android_main, after its thread attached
#endif

// JageCallback.call: an invocation of a callback from Java (method a String, args an Object[] or null); the answer as a new local or null.
[[nodiscard]] Ref dispatch_callback(std::uint64_t callback, Ref method, Ref args) noexcept;
#if defined(__ANDROID__)
// android_main: registers JageCallback.call and sets JageCallback.ready, or clears it at the end; false with one Error emitted.
bool set_callbacks_ready(bool ready) noexcept;
#endif

// The device report's cost lines (and --java-cost-parts' line) into report, its failed set on a miss.
void cost_report(const ReportOptions& options, Report& report) noexcept;
// The device report's cost reference: nanoseconds per hand-written JNI call, receiver 0 Math.abs(int), an object its hashCode(); -1 without.
[[nodiscard]] double reference_call_ns(Handle receiver, std::uint32_t calls) noexcept;

// One call by member cut after each of its four parts (the attach check, the pin, the argument conversion, the JNI call); the
// nanoseconds per call of each cut over `calls` calls, -1 for all when the member does not call. The report's --java-cost-parts.
[[nodiscard]] bool cost_parts_ns(Member method, Handle target, std::span<const Value> args, std::uint32_t calls, double (&out)[4]) noexcept;

}  // namespace jage::platform::java::detail

JAGE_FP_STRICT_END
