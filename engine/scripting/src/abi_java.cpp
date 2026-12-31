// The script ABI of the Java calls (manual 04, "Java calls"; manual 22, "Java"): JageJavaValue is platform::java::Value.
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "jage/platform/java.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::scripting {
namespace {

namespace j = platform::java;

static_assert(sizeof(JageJavaValue) == sizeof(j::Value));
static_assert(offsetof(JageJavaValue, type) == offsetof(j::Value, type) && offsetof(JageJavaValue, count) == offsetof(j::Value, count));
static_assert(offsetof(JageJavaValue, bits) == offsetof(j::Value, bits) && offsetof(JageJavaValue, data) == offsetof(j::Value, data));
static_assert(JAGE_JAVA_ARRAY == j::Value::kArray && JAGE_JAVA_NULL == j::Value::kNull && JAGE_JAVA_UTF16 == j::Value::kUtf16);
static_assert(JAGE_JAVA_OBJECT == static_cast<std::uint32_t>(j::Type::Object) && JAGE_JAVA_STRING == static_cast<std::uint32_t>(j::Type::String));
static_assert(JAGE_JAVA_FULL == static_cast<int>(j::Status::Full) && JAGE_JAVA_STATIC_FIELD == static_cast<std::uint32_t>(j::MemberKind::StaticField));
static_assert(JAGE_JAVA_FRAME == static_cast<std::uint32_t>(j::Delivery::Frame) && JAGE_JAVA_IMMEDIATE == static_cast<std::uint32_t>(j::Delivery::Immediate));

std::string utf8(const std::uint16_t* text, std::uint32_t length) {
    j::Result r;
    r.value = j::Value::string(std::u16string_view(reinterpret_cast<const char16_t*>(text), text == nullptr ? 0 : length));
    return r.as_utf8();
}

std::span<const j::Value> values(const JageJavaValue* args, std::uint32_t count) {
    return {reinterpret_cast<const j::Value*>(args), args == nullptr ? 0 : count};
}

std::int32_t status(j::Status s) { return static_cast<std::int32_t>(s); }

std::int32_t java_available() { return j::available() ? 1 : 0; }

std::int32_t java_class(const std::uint16_t* name, std::uint32_t length, std::uint64_t* out) {
    j::Handle h = 0;
    const j::Status s = j::find_class(utf8(name, length), h);
    if (out != nullptr) *out = h;
    else j::release(h);
    return status(s);
}

std::int32_t java_activity(std::uint64_t* out) {
    j::Handle h = 0;
    const j::Status s = j::activity(h);
    if (out != nullptr) *out = h;
    else j::release(h);
    return status(s);
}

std::int32_t java_member(std::uint64_t cls, std::uint32_t kind, const std::uint16_t* name, std::uint32_t name_length, const char* descriptor, std::uint32_t descriptor_length,
                         std::uint64_t* out) {
    j::Member m = 0;
    const j::Status s = kind > JAGE_JAVA_STATIC_FIELD ? j::Status::BadArgument
                                                      : j::find_member(cls, static_cast<j::MemberKind>(kind), utf8(name, name_length),
                                                                       std::string_view(descriptor == nullptr ? "" : descriptor, descriptor == nullptr ? 0 : descriptor_length), m);
    if (out != nullptr) *out = m;
    return status(s);
}

std::int32_t java_call(std::uint64_t member, std::uint64_t target, const JageJavaValue* args, std::uint32_t count, JageJavaValue* result) {
    j::Result r;
    const j::Status s = j::detail::call_member(member, target, values(args, count), result != nullptr ? &r : nullptr);
    if (result != nullptr) *reinterpret_cast<j::Value*>(result) = r.value;
    return status(s);
}

std::int32_t java_call_named(std::uint64_t target, std::uint32_t kind, const std::uint16_t* name, std::uint32_t name_length, const JageJavaValue* args, std::uint32_t count,
                             std::uint32_t result_type, JageJavaValue* result) {
    j::Result r;
    const j::Status s = kind > JAGE_JAVA_STATIC_FIELD ? j::Status::BadArgument
                                                      : j::detail::call_named(target, static_cast<j::MemberKind>(kind),
                                                                              std::u16string_view(reinterpret_cast<const char16_t*>(name), name == nullptr ? 0 : name_length),
                                                                              values(args, count), result_type, result != nullptr ? &r : nullptr);
    if (result != nullptr) *reinterpret_cast<j::Value*>(result) = r.value;
    return status(s);
}

std::int32_t java_field(std::uint64_t member, std::uint64_t target, const JageJavaValue* set, JageJavaValue* get) {
    if (set != nullptr) return status(j::set(member, target, *reinterpret_cast<const j::Value*>(set)));
    j::Result r;
    const j::Status s = j::get(member, target, r);
    if (get != nullptr) *reinterpret_cast<j::Value*>(get) = r.value;
    return status(s);
}

std::int32_t java_retain(std::uint64_t handle, std::uint64_t* out) {
    j::Handle h = 0;
    const j::Status s = j::retain(handle, h);
    if (out != nullptr) *out = h;
    else j::release(h);
    return status(s);
}

void java_release(std::uint64_t handle) { j::release(handle); }

std::uint32_t java_error(std::uint32_t which, const std::uint16_t** text) {
    if (which == 0) {
        if (text != nullptr) *text = nullptr;
        return static_cast<std::uint32_t>(j::last_error().status);
    }
    const std::u16string_view t = j::detail::error_text(which);
    if (text != nullptr) *text = reinterpret_cast<const std::uint16_t*>(t.data());
    return static_cast<std::uint32_t>(t.size());
}

std::uint32_t java_stats(std::uint64_t* out, std::uint32_t capacity) {
    const j::Stats s = j::stats();
    const std::uint64_t v[] = {s.live, s.peak, s.attached_threads, s.members, s.calls, s.exceptions, s.resolutions, s.scratch_bytes,
                               static_cast<std::uint64_t>(s.java_ns), s.callbacks, s.callback_calls, s.callback_drops};
    constexpr auto n = static_cast<std::uint32_t>(sizeof v / sizeof v[0]);
    for (std::uint32_t i = 0; out != nullptr && i < n && i < capacity; ++i) out[i] = v[i];
    return n;
}

std::int32_t java_class_of(std::uint64_t object, std::uint64_t* out) {
    j::Handle h = 0;
    const j::Status s = j::class_of(object, h);
    if (out != nullptr) *out = h;
    else j::release(h);
    return status(s);
}

// A script's handler behind the engine's callback: its function and user value, kept until the callback is dropped.
struct Handler {
    JageJavaCallbackFn fn = nullptr;
    void* user = nullptr;
};
std::mutex g_handlers_mutex;
std::unordered_map<std::uint64_t, std::unique_ptr<Handler>> g_handlers;

void trampoline(const j::Invocation& call, j::Value& result, void* user) {
    const Handler h = *static_cast<const Handler*>(user);  // a drop from inside the handler deletes it
    JageJavaValue answer{};
    managed_call(h.fn, call.callback, reinterpret_cast<const std::uint16_t*>(call.method.data()), static_cast<std::uint32_t>(call.method.size()),
                 reinterpret_cast<const JageJavaValue*>(call.args.data()), static_cast<std::uint32_t>(call.args.size()), &answer, h.user);
    result = *reinterpret_cast<const j::Value*>(&answer);
}

std::int32_t java_callback(JageJavaCallbackFn fn, void* user, std::uint32_t delivery, std::uint64_t* out) {
    if (out != nullptr) *out = 0;
    auto h = std::make_unique<Handler>(Handler{fn, user});
    std::uint64_t id = 0;
    const j::Status s = j::make_callback(fn == nullptr ? nullptr : &trampoline, h.get(), static_cast<j::Delivery>(delivery > JAGE_JAVA_IMMEDIATE ? 0xFFu : delivery), id);
    if (s == j::Status::Ok) {
        std::lock_guard lock(g_handlers_mutex);
        g_handlers[id] = std::move(h);
    }
    if (out != nullptr) *out = id;
    else j::drop_callback(id);
    return status(s);
}

void java_callback_drop(std::uint64_t callback) {
    j::drop_callback(callback);
    std::unique_ptr<Handler> gone;
    std::lock_guard lock(g_handlers_mutex);
    if (auto it = g_handlers.find(callback); it != g_handlers.end()) {
        gone = std::move(it->second);
        g_handlers.erase(it);
    }
}

std::int32_t java_implement(std::uint64_t callback, const JageJavaValue* interfaces, std::uint32_t count, std::uint64_t* out) {
    if (out != nullptr) *out = 0;
    std::vector<std::string> names;
    for (const j::Value& v : values(interfaces, count)) {
        if (v.element() != j::Type::String || v.is_array() || v.is_null()) return JAGE_JAVA_BAD_ARGUMENT;
        j::Result r;
        r.value = v;
        names.push_back(r.as_utf8());
    }
    std::vector<std::string_view> views(names.begin(), names.end());
    j::Handle h = 0;
    const j::Status s = j::implement(callback, views, h);
    if (out != nullptr) *out = h;
    else j::release(h);
    return status(s);
}

}  // namespace

// The rows of JAGE_ABI_JAVA and JAGE_ABI_JAVA_CALLBACKS; abi.cpp's table calls it (manual 22, "Java").
void fill_java(JageApi& t) {
    t.java_available = &java_available;
    t.java_class = &java_class;
    t.java_activity = &java_activity;
    t.java_member = &java_member;
    t.java_call = &java_call;
    t.java_call_named = &java_call_named;
    t.java_field = &java_field;
    t.java_retain = &java_retain;
    t.java_release = &java_release;
    t.java_error = &java_error;
    t.java_stats = &java_stats;
    t.java_class_of = &java_class_of;
    t.java_callback = &java_callback;
    t.java_callback_drop = &java_callback_drop;
    t.java_implement = &java_implement;
}

}  // namespace jage::scripting
