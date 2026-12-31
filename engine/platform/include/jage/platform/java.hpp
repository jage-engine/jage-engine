#pragma once
// Calls into Java (manual 04, "Java calls"); every platform but Android answers NotAvailable.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::java {

enum class Status : std::uint8_t {
    Ok,
    NotAvailable,  // not Android, no activity (before android_main, after destroy), or the thread does not attach
    NoClass,       // the app's class loader does not find the name
    NoMember,      // no public member of that name takes these arguments, or none has that descriptor
    Ambiguous,     // several overloads take the arguments and none is the most specific: give the descriptor
    Exception,     // Java threw; last_error() has its class and message, nothing stays pending
    BadArgument,   // malformed name or descriptor, invalid UTF-8, an argument or result type the member does not have
    Released,      // a handle that was released or never issued
    Full,          // kMaxHandles handles are alive
};
[[nodiscard]] std::string_view status_name(Status s) noexcept;

enum class Type : std::uint8_t { Void, Boolean, Byte, Char, Short, Int, Long, Float, Double, String, Object };

// 0 is Java's null. A handle owns a global reference: valid on every thread until released.
using Handle = std::uint64_t;
// A resolved method, constructor or field of one class; 0 is none; valid until the process ends.
using Member = std::uint64_t;
inline constexpr std::uint32_t kMaxHandles = 16384;
inline constexpr std::uint32_t kMaxArguments = 16;

// One argument or field value: a view that borrows its text and elements until the call returns. 24 bytes, the ABI's JageJavaValue.
struct Value {
    std::uint32_t type = 0;      // Type, with kArray, kNull, kUtf16 flags
    std::uint32_t count = 0;     // String: bytes (UTF-8) or code units (UTF-16); array: elements
    std::uint64_t bits = 0;      // a scalar's bits (bool, the integers sign-extended, float and double as bit patterns), or a Handle
    const void* data = nullptr;  // String: its text; array: packed elements (bool 1 byte, char UTF-16 units, Handle for objects, Value for strings)
    static constexpr std::uint32_t kArray = 0x10, kNull = 0x20, kUtf16 = 0x40, kTypeMask = 0x0F;

    static Value boolean(bool v) noexcept { return scalar(Type::Boolean, v ? 1u : 0u); }
    static Value byte(std::int8_t v) noexcept { return scalar(Type::Byte, static_cast<std::uint64_t>(static_cast<std::int64_t>(v))); }
    static Value character(char16_t v) noexcept { return scalar(Type::Char, v); }
    static Value short_(std::int16_t v) noexcept { return scalar(Type::Short, static_cast<std::uint64_t>(static_cast<std::int64_t>(v))); }
    static Value int_(std::int32_t v) noexcept { return scalar(Type::Int, static_cast<std::uint64_t>(static_cast<std::int64_t>(v))); }
    static Value long_(std::int64_t v) noexcept { return scalar(Type::Long, static_cast<std::uint64_t>(v)); }
    static Value float_(float v) noexcept;
    static Value double_(double v) noexcept;
    static Value string(std::string_view utf8) noexcept {
        return {static_cast<std::uint32_t>(Type::String), static_cast<std::uint32_t>(utf8.size()), 0, utf8.data()};
    }
    static Value string(std::u16string_view utf16) noexcept {
        return {static_cast<std::uint32_t>(Type::String) | kUtf16, static_cast<std::uint32_t>(utf16.size()), 0, utf16.data()};
    }
    static Value object(Handle h) noexcept { return {static_cast<std::uint32_t>(Type::Object) | (h == 0 ? kNull : 0u), 0, h, nullptr}; }  // borrowed
    static Value null(Type type, bool array = false) noexcept {
        return {static_cast<std::uint32_t>(type) | (array ? kArray : 0u) | kNull, 0, 0, nullptr};
    }
    // bool, int8, char16_t, int16, int32, int64, float, double, Handle
    template <class T> static Value array(std::span<const T> elements) noexcept {
        return {static_cast<std::uint32_t>(element_type<T>()) | kArray, static_cast<std::uint32_t>(elements.size()), 0, elements.data()};
    }
    static Value strings(std::span<const Value> elements) noexcept {
        return {static_cast<std::uint32_t>(Type::String) | kArray, static_cast<std::uint32_t>(elements.size()), 0, elements.data()};
    }

    [[nodiscard]] Type element() const noexcept { return static_cast<Type>(type & kTypeMask); }
    [[nodiscard]] bool is_array() const noexcept { return (type & kArray) != 0; }
    [[nodiscard]] bool is_null() const noexcept { return (type & kNull) != 0 || (element() == Type::Object && !is_array() && bits == 0); }

    template <class T> static constexpr Type element_type() noexcept {
        if constexpr (std::is_same_v<T, bool>) return Type::Boolean;
        else if constexpr (std::is_same_v<T, std::int8_t>) return Type::Byte;
        else if constexpr (std::is_same_v<T, char16_t>) return Type::Char;
        else if constexpr (std::is_same_v<T, std::int16_t>) return Type::Short;
        else if constexpr (std::is_same_v<T, std::int32_t>) return Type::Int;
        else if constexpr (std::is_same_v<T, std::int64_t>) return Type::Long;
        else if constexpr (std::is_same_v<T, float>) return Type::Float;
        else if constexpr (std::is_same_v<T, double>) return Type::Double;
        else {
            static_assert(std::is_same_v<T, Handle>, "a Java array holds bool, int8, char16_t, int16, int32, int64, float, double or Handle");
            return Type::Object;
        }
    }

private:
    static Value scalar(Type t, std::uint64_t bits) noexcept { return {static_cast<std::uint32_t>(t), 0, bits, nullptr}; }
};
static_assert(sizeof(Value) == 24 || sizeof(void*) != 8);

// What a call or a field read returned. Text and elements lie in the calling thread's scratch and stay valid until that thread's
// next call into this namespace; object results are new handles the caller owns.
struct Result {
    Value value;
    [[nodiscard]] bool as_bool() const noexcept { return value.bits != 0; }
    [[nodiscard]] std::int64_t as_integer() const noexcept { return static_cast<std::int64_t>(value.bits); }  // Byte, Char, Short, Int, Long
    [[nodiscard]] double as_real() const noexcept;                                                             // Float, Double
    [[nodiscard]] std::u16string_view as_utf16() const noexcept;                                               // empty for null
    [[nodiscard]] std::string as_utf8() const;                                                                 // a copy
    [[nodiscard]] Handle as_object() const noexcept { return value.element() == Type::Object && !value.is_array() ? value.bits : 0; }
    [[nodiscard]] bool is_null() const noexcept { return value.is_null(); }
    template <class T> [[nodiscard]] std::span<const T> elements() const noexcept {  // empty when the element type differs
        if (!value.is_array() || value.element() != Value::element_type<T>() || value.data == nullptr) return {};
        return {static_cast<const T*>(value.data), value.count};
    }
    [[nodiscard]] std::uint32_t size() const noexcept { return value.is_array() ? value.count : 0; }
    [[nodiscard]] std::u16string_view string_at(std::uint32_t index) const noexcept;
};

struct Error {
    Status status = Status::Ok;
    std::string message;          // what failed, with the candidates for Ambiguous; the exception's getMessage() for Exception
    std::string exception_class;  // java.lang.NumberFormatException; empty unless status is Exception
};
// The calling thread's last failure; unchanged by a call that succeeds.
[[nodiscard]] const Error& last_error() noexcept;

[[nodiscard]] bool available() noexcept;
// a.b.C, a/b/C or a.b.C$Inner through the activity's class loader. A new handle each call; the class itself is found once.
[[nodiscard]] Status find_class(std::string_view name, Handle& out) noexcept;
[[nodiscard]] Status activity(Handle& out) noexcept;  // a new handle of the current activity
[[nodiscard]] Status class_of(Handle object, Handle& out) noexcept;

enum class MemberKind : std::uint8_t { Method, StaticMethod, Constructor, Field, StaticField };
// Exactly the member with this JNI descriptor ("(Landroid/content/Context;I)F", "I" for a field): one JNI lookup, then cached.
[[nodiscard]] Status find_member(Handle cls, MemberKind kind, std::string_view name, std::string_view descriptor, Member& out) noexcept;
// The public member these arguments fit (manual 04, "Naming a member"): reflection once per class, name and argument types, then cached.
// call() answers the member's own result type: a CharSequence asked as a String here comes back as an object handle.
[[nodiscard]] Status resolve_member(Handle cls, MemberKind kind, std::string_view name, std::span<const Value> args, Type result, bool result_array,
                                    Member& out) noexcept;

// target: the object; a class handle or 0 for a static member. A constructor returns the new object in out.
[[nodiscard]] Status call(Member method, Handle target, std::span<const Value> args, Result& out) noexcept;
[[nodiscard]] Status get(Member field, Handle target, Result& out) noexcept;
[[nodiscard]] Status set(Member field, Handle target, const Value& value) noexcept;

[[nodiscard]] Status retain(Handle h, Handle& out) noexcept;  // a second handle of the same object
void release(Handle h) noexcept;                              // any thread; 0 and stale handles are ignored
[[nodiscard]] bool same_object(Handle a, Handle b) noexcept;
[[nodiscard]] bool instance_of(Handle object, Handle cls) noexcept;

// Owns one handle: move only, releases on destruction.
class Ref {
public:
    Ref() = default;
    explicit Ref(Handle h) noexcept : handle_(h) {}
    Ref(Ref&& other) noexcept : handle_(other.take()) {}
    Ref& operator=(Ref&& other) noexcept {
        if (this != &other) {
            release(handle_);
            handle_ = other.take();
        }
        return *this;
    }
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    ~Ref() { release(handle_); }
    [[nodiscard]] Handle get() const noexcept { return handle_; }
    [[nodiscard]] Handle take() noexcept {
        const Handle h = handle_;
        handle_ = 0;
        return h;
    }

private:
    Handle handle_ = 0;
};

// Java calling back (manual 04, "Java callbacks"): the shell's JageCallback reaches a registered handler.
enum class Delivery : std::uint8_t {
    Frame,      // recorded on Java's thread, run on the main thread inside the next poll_events in arrival order; Java gets the zero value
    Immediate,  // run on Java's thread before the Java call returns; the handler may answer a value
};
struct Invocation {
    std::uint64_t callback = 0;
    std::u16string_view method;   // the Java method's name
    std::span<const Value> args;  // object arguments are handles that live until the handler returns: retain() to keep one
};
// result starts as Void; an Immediate handler may set it (its text, elements and object handle are borrowed and read after it returns).
using CallbackFn = void (*)(const Invocation& call, Value& result, void* user);
inline constexpr std::uint32_t kMaxCallbacks = 4096;
inline constexpr std::uint32_t kMaxQueuedCalls = 4096;
// NotAvailable without a backend or when the shell's JageCallback is not registered; Full at kMaxCallbacks.
[[nodiscard]] Status make_callback(CallbackFn fn, void* user, Delivery delivery, std::uint64_t& id) noexcept;
// No call of it starts after this returns; waits for a running call unless called from inside that call.
void drop_callback(std::uint64_t id) noexcept;
// A Java object (java.lang.reflect.Proxy) implementing the named interfaces; every call of one of their methods reaches the callback.
[[nodiscard]] Status implement(std::uint64_t callback, std::span<const std::string_view> interfaces, Handle& out) noexcept;
// Main thread, called by poll_events: runs the recorded Frame calls; the count. Returns on one atomic read when none is recorded.
std::size_t deliver_callbacks() noexcept;

struct Stats {
    std::uint32_t live = 0, peak = 0, attached_threads = 0, members = 0, callbacks = 0;
    std::uint64_t calls = 0, exceptions = 0, resolutions = 0, callback_calls = 0, callback_drops = 0;
    std::uint64_t scratch_bytes = 0;  // of every thread together
    std::int64_t java_ns = 0;         // time inside Java, counted only while the profiler records
};
[[nodiscard]] Stats stats() noexcept;

namespace detail {
// The ABI rows' named path: resolves against the target (the object; the class for a static member and a constructor) and calls,
// reads, or with one argument writes a field; `result` is the asked Type with Value::kArray, Void for any; a null `out` discards it.
[[nodiscard]] Status call_named(Handle target, MemberKind kind, std::u16string_view name, std::span<const Value> args, std::uint32_t result, Result* out) noexcept;
[[nodiscard]] Status call_member(Member method, Handle target, std::span<const Value> args, Result* out) noexcept;  // call(); a null `out` discards
[[nodiscard]] std::u16string_view error_text(std::uint32_t which) noexcept;  // 1 the last error's message, 2 its exception class
}  // namespace detail

}  // namespace jage::platform::java

JAGE_FP_STRICT_END
