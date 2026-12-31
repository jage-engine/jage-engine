#pragma once
// A Java world for the host tests of platform::java (manual 04, "Java calls"): classes, overloads, objects, strings, arrays and
// exceptions, with counters for attaches, detaches, listings, lookups and live local and global references.
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../src/common/java_backend.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::java::fake {

using detail::Id;
using detail::Ref;
using detail::Slot;

struct Class;
struct Object {
    Class* cls = nullptr;
    std::u16string text;                  // a String
    std::vector<unsigned char> elements;  // a primitive array
    std::vector<Object*> refs;            // an object array
    std::map<std::string, Slot> fields;
    std::uint64_t proxy_callback = 0;  // a proxy JageCallback.implement made: its interface methods call back with this id
    Type boxed = Type::Void;           // a java.lang.Integer and its twins: the primitive in fields["value"]
};

class Fake;
struct ThreadMark;
using Body = std::function<Slot(Fake& java, Object* self, const Slot* args)>;

struct Method {
    Class* owner = nullptr;
    std::string name;  // "<init>" for a constructor
    std::string descriptor;
    bool is_static = false;
    Body body;
};
struct Field {
    Class* owner = nullptr;
    std::string name;
    std::string descriptor;
    bool is_static = false;
    Slot value{};  // a static field's value
};
struct Class {
    std::string name;
    Class* super = nullptr;
    std::vector<Class*> interfaces;
    std::vector<std::unique_ptr<Method>> methods;
    std::vector<std::unique_ptr<Field>> fields;
    Class* component = nullptr;  // an array class's element class
    Type element = Type::Void;   // a primitive array's element type
    bool array = false;
    Object* object = nullptr;    // the Class object
};

class Fake final : public detail::Backend {
public:
    Fake();
    ~Fake() override;

    Class& define(std::string name, std::string_view super = "java.lang.Object", std::vector<std::string_view> interfaces = {});
    Class* find(std::string_view name);
    Method& method(Class& c, std::string name, std::string descriptor, bool is_static, Body body);
    Field& field(Class& c, std::string name, std::string descriptor, bool is_static);
    Object* make(Class& c);
    Object* make_string(std::u16string_view text);
    void raise(std::string exception_class, std::string message);  // the pending exception of the calling thread
    [[nodiscard]] Ref local(Object* o);                              // a new local reference the call returns
    [[nodiscard]] static Object* deref(Ref r);
    void mark_java_thread();  // the calling thread is one Java made: attach never attaches it
    // An interface method on an object, as Java calls it (the proxy's path when the object is one).
    Slot call_method(Object* target, std::string_view name, std::string_view descriptor, const Slot* args);
    // The box Java makes of a primitive argument of a proxied method.
    Object* make_box(Type type, Slot value);

    Object* activity_object = nullptr;
    bool have_activity = true;
    std::atomic<int> attaches{0}, detaches{0}, listings{0}, lookups{0}, locals{0}, globals{0}, instance_checks{0};
    std::atomic<int> violations{0};          // seam calls made while an exception was pending
    std::atomic<bool> fail_next_string{false};  // the next new_string throws OutOfMemoryError
    bool callbacks = true;                       // JageCallback is registered
    std::atomic<int> proxies{0};
    // As Android's glue: runOnUiThread returns at once, the UI thread stands in a lifecycle call until the native thread pumps (pump_ui).
    bool ui_waits_for_pump = false;
    void pump_ui();
    std::mutex ui_mutex;
    std::condition_variable ui_pumped_cv;
    bool ui_pumped = false;
    std::vector<std::thread> ui_threads;

    bool available() noexcept override;
    bool attach() noexcept override;
    std::uint32_t attached_threads() noexcept override;
    Ref activity() noexcept override;
    Ref load_class(std::string_view binary) noexcept override;
    Ref object_class(Ref object) noexcept override;
    bool class_name(Ref cls, std::string& out) noexcept override;
    Id lookup(Ref cls, MemberKind kind, const char* name, const char* descriptor) noexcept override;
    bool members(Ref cls, MemberKind kind, std::string_view name, std::vector<detail::Listed>& out) noexcept override;
    bool instance_of(Ref object, Ref cls) noexcept override;
    bool assignable(Ref from, Ref to) noexcept override;
    bool same(Ref a, Ref b) noexcept override;
    Slot invoke(Id id, MemberKind kind, Ref target, Type result, const Slot* args) noexcept override;
    Slot get_field(Id id, bool is_static, Ref target, Type type) noexcept override;
    void set_field(Id id, bool is_static, Ref target, Type type, Slot value) noexcept override;
    Ref new_string(const char16_t* text, std::int32_t length) noexcept override;
    std::int32_t string_length(Ref s) noexcept override;
    void string_region(Ref s, std::int32_t length, char16_t* out) noexcept override;
    Ref new_array(Type element, std::int32_t length, Ref element_class) noexcept override;
    std::int32_t array_length(Ref array) noexcept override;
    void set_region(Ref array, Type element, std::int32_t length, const void* data) noexcept override;
    void get_region(Ref array, Type element, std::int32_t length, void* out) noexcept override;
    Ref array_element(Ref array, std::int32_t index) noexcept override;
    void set_array_element(Ref array, std::int32_t index, Ref value) noexcept override;
    bool take_exception(std::string& exception_class, std::string& message) noexcept override;
    Ref new_global(Ref r) noexcept override;
    void delete_global(Ref r) noexcept override;
    void delete_local(Ref r) noexcept override;
    double reference_ns(Ref receiver, std::uint32_t calls) noexcept override;
    Ref new_local(Ref r) noexcept override;
    bool callbacks_registered() noexcept override;
    Ref proxy(std::uint64_t callback, const Ref* interfaces, std::uint32_t count) noexcept override;
    Type unbox(Ref object, Slot& value) noexcept override;
    Ref box(Type type, Slot value) noexcept override;

    [[nodiscard]] bool is_assignable(const Class* from, const Class* to) const;
    Class* array_of(Class* component, Type element);
    Object* class_object(Class& c);

private:
    Slot proxy_invoke(const Method& m, Object* self, const Slot* args);
    void guard();
    struct Box {
        Object* object;
        bool global;
    };
    Ref box(Object* o, bool global);
    std::mutex mutex_;
    std::vector<std::unique_ptr<Class>> classes_;
    std::vector<std::unique_ptr<Object>> objects_;
    std::vector<std::unique_ptr<Box>> boxes_;
    std::atomic<std::uint32_t> attached_{0};
    std::vector<ThreadMark*> marks_;  // the threads attached to this Fake, under the marks' mutex
    friend struct ThreadMark;
};

// The classes the tests and the C# fixture call (the kit's pattern, every type, overloads, a gate, exceptions, listeners called back);
// the activity is a com.example.TestActivity, an android.app.Activity and android.content.Context.
void install_world(Fake& java);
// The gate com.example.Types.slow()V waits at: set by a test, called on the calling thread inside the Java call.
extern std::function<void()> g_slow_hook;
// Above 0 while the fake itself runs: a test's counting operator new leaves the fake's allocations out.
extern constinit thread_local int g_inside;
// The Fake the calling thread is attached to; null when none, also after that Fake ended.
const Fake* thread_mark_owner() noexcept;

}  // namespace jage::platform::java::fake

JAGE_FP_STRICT_END
