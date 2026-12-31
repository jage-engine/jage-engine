// platform::java against the fake Java world: types, strings, errors, resolution, handles, threads, references, allocations, callbacks (manual 04, "Java calls", "Java callbacks").
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#include "alloc_hook.hpp"
#include "java_fake.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/java_report.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace j = jage::platform::java;
namespace fake = jage::platform::java::fake;
using j::Status;
using j::Type;
using j::Value;

namespace {

bool counts_allocations() { return jage::platform::alloc_hook::counts(); }

struct World {
    fake::Fake java;
    World() {
        fake::install_world(java);
        j::detail::set_backend(&java);
    }
    ~World() {
        JAGE_CHECK(java.violations == 0);  // no JNI call with an exception pending, no member on an object of another class
        j::detail::set_backend(nullptr);
    }
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    j::Handle cls(std::string_view name) {
        j::Handle h = 0;
        JAGE_CHECK(j::find_class(name, h) == Status::Ok && h != 0);
        return h;
    }
    j::Handle activity() {
        j::Handle h = 0;
        JAGE_CHECK(j::activity(h) == Status::Ok && h != 0);
        return h;
    }
};

// A static call resolved by its arguments.
Status named(j::Handle cls, std::string_view name, std::span<const Value> args, Type result, j::Result& out, bool array = false) {
    j::Member m = 0;
    if (const Status s = j::resolve_member(cls, j::MemberKind::StaticMethod, name, args, result, array, m); s != Status::Ok) return s;
    return j::call(m, 0, args, out);
}

}  // namespace

JAGE_TEST(java, not_available_without_a_backend) {
    j::detail::set_backend(nullptr);
    j::Handle h = 5;
    j::Member m = 5;
    j::Result r;
    r.value = Value::int_(3);
    const Value arg = Value::int_(1);
    JAGE_CHECK(!j::available());
    JAGE_CHECK(j::find_class("java.lang.Math", h) == Status::NotAvailable && h == 0);
    JAGE_CHECK(j::activity(h) == Status::NotAvailable && h == 0);
    JAGE_CHECK(j::class_of(1, h) == Status::NotAvailable);
    JAGE_CHECK(j::find_member(1, j::MemberKind::StaticMethod, "abs", "(I)I", m) == Status::NotAvailable && m == 0);
    JAGE_CHECK(j::resolve_member(1, j::MemberKind::StaticMethod, "abs", {&arg, 1}, Type::Int, false, m) == Status::NotAvailable);
    JAGE_CHECK(j::call(1, 0, {&arg, 1}, r) == Status::NotAvailable && r.value.type == 0 && r.value.bits == 0);
    JAGE_CHECK(j::get(1, 0, r) == Status::NotAvailable && j::set(1, 0, arg) == Status::NotAvailable);
    JAGE_CHECK(j::retain(1, h) == Status::NotAvailable && !j::same_object(1, 1) && !j::instance_of(1, 1));
    JAGE_CHECK(j::last_error().status == Status::NotAvailable && j::last_error().message == "no Java VM on this platform");
    j::release(1);
    const j::Report report = j::device_report(nullptr);
    JAGE_CHECK(!report.failed && report.lines.size() == 2 && report.lines[0].starts_with("java: not available (no Java VM on ") && report.lines[1] == "java report end");
    JAGE_CHECK(j::detail::reference_call_ns(0, 10) < 0);
}

JAGE_TEST(java, not_available_allocates_nothing) {
    j::detail::set_backend(nullptr);
    const Value arg = Value::int_(1);
    j::Handle h = 0;
    j::Result r;
    (void)j::find_class("java.lang.Math", h);
    jage::platform::alloc_hook::count = 0;
    jage::platform::alloc_hook::watch = true;
    const std::int64_t start = jage::platform::monotonic_ns();
    for (int i = 0; i < 1000000; ++i) {
        (void)j::call(1, 0, {&arg, 1}, r);
        if (i < 10000) (void)j::find_class("java.lang.Math", h);
    }
    const std::int64_t ns = jage::platform::monotonic_ns() - start;
    jage::platform::alloc_hook::watch = false;
    std::printf("not available: %.1f ns per call\n", static_cast<double>(ns) / 1000000.0);
    if (counts_allocations()) JAGE_CHECK(jage::platform::alloc_hook::count == 0);
}

JAGE_TEST(java, every_type_round_trips) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    j::Result r;
    auto echo = [&](const Value& v, Type t, bool array = false) { return named(types, "echo", {&v, 1}, t, r, array) == Status::Ok; };
    JAGE_CHECK(echo(Value::boolean(true), Type::Boolean) && r.as_bool());
    JAGE_CHECK(echo(Value::byte(-7), Type::Byte) && r.as_integer() == -7);
    JAGE_CHECK(echo(Value::character(u'ä'), Type::Char) && r.as_integer() == 0xE4);
    JAGE_CHECK(echo(Value::short_(-300), Type::Short) && r.as_integer() == -300);
    JAGE_CHECK(echo(Value::int_(70000), Type::Int) && r.as_integer() == 70000);
    JAGE_CHECK(echo(Value::long_(5000000000LL), Type::Long) && r.as_integer() == 5000000000LL);
    JAGE_CHECK(echo(Value::float_(1.5f), Type::Float) && r.as_real() == 1.5);
    JAGE_CHECK(echo(Value::double_(2.25), Type::Double) && r.as_real() == 2.25);
    JAGE_CHECK(echo(Value::string(std::string_view("hi")), Type::String) && r.as_utf8() == "hi");
    JAGE_CHECK(echo(Value::null(Type::String), Type::String) && r.is_null());
    const bool zs[] = {true, false};
    const std::int8_t bs[] = {1, -2};
    const char16_t cs[] = {u'x', u'y'};
    const std::int16_t ss[] = {3, -4};
    const std::int32_t is[] = {5, 6, 7};
    const std::int64_t js[] = {8, -9};
    const float fs[] = {1.5f};
    const double ds[] = {0.25, 0.5};
    JAGE_CHECK(echo(Value::array<bool>(zs), Type::Boolean, true) && r.elements<bool>().size() == 2 && r.elements<bool>()[0]);
    JAGE_CHECK(echo(Value::array<std::int8_t>(bs), Type::Byte, true) && r.elements<std::int8_t>()[1] == -2);
    JAGE_CHECK(echo(Value::array<char16_t>(cs), Type::Char, true) && r.elements<char16_t>()[1] == u'y');
    JAGE_CHECK(echo(Value::array<std::int16_t>(ss), Type::Short, true) && r.elements<std::int16_t>()[1] == -4);
    JAGE_CHECK(echo(Value::array<std::int32_t>(is), Type::Int, true) && r.elements<std::int32_t>().size() == 3 && r.elements<std::int32_t>()[2] == 7);
    JAGE_CHECK(echo(Value::array<std::int64_t>(js), Type::Long, true) && r.elements<std::int64_t>()[1] == -9);
    JAGE_CHECK(echo(Value::array<float>(fs), Type::Float, true) && r.elements<float>()[0] == 1.5f);
    JAGE_CHECK(echo(Value::array<double>(ds), Type::Double, true) && r.elements<double>()[1] == 0.5);
    const Value words[] = {Value::string(std::string_view("a")), Value::null(Type::String), Value::string(std::u16string_view(u"c"))};
    JAGE_CHECK(echo(Value::strings(words), Type::String, true) && r.size() == 3 && r.string_at(0) == u"a" && r.string_at(1).empty() && r.string_at(2) == u"c");
    JAGE_CHECK(echo(Value::null(Type::Int, true), Type::Int, true) && r.is_null());
    // an object argument and result, a constructor, instance and static fields
    j::Member ctor = 0, x = 0, counter = 0, label = 0;
    const j::Handle point_class = w.cls("com.example.Point");
    const Value xy[] = {Value::int_(3), Value::int_(4)};
    JAGE_CHECK(j::resolve_member(point_class, j::MemberKind::Constructor, {}, xy, Type::Void, false, ctor) == Status::Ok && j::call(ctor, 0, xy, r) == Status::Ok);
    const j::Handle point = r.as_object();
    JAGE_CHECK(point != 0);
    const Value pv = Value::object(point);
    JAGE_CHECK(echo(pv, Type::Object));
    JAGE_CHECK(j::same_object(r.as_object(), point) && j::instance_of(point, point_class));
    j::release(r.as_object());
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Field, "x", "I", x) == Status::Ok && j::get(x, point, r) == Status::Ok && r.as_integer() == 3);
    JAGE_CHECK(j::set(x, point, Value::int_(7)) == Status::Ok && j::get(x, point, r) == Status::Ok && r.as_integer() == 7);
    JAGE_CHECK(j::find_member(types, j::MemberKind::StaticField, "counter", "I", counter) == Status::Ok && j::get(counter, 0, r) == Status::Ok && r.as_integer() == 41);
    JAGE_CHECK(j::set(counter, types, Value::int_(42)) == Status::Ok && j::get(counter, 0, r) == Status::Ok && r.as_integer() == 42);
    JAGE_CHECK(j::resolve_member(types, j::MemberKind::StaticField, "label", {}, Type::String, false, label) == Status::Ok && j::get(label, 0, r) == Status::Ok && r.as_utf8() == "start");
    JAGE_CHECK(j::set(label, 0, Value::string(std::string_view("end"))) == Status::Ok && j::get(label, 0, r) == Status::Ok && r.as_utf8() == "end");
    // every type in one call
    const std::int32_t ints[] = {1, 2, 3};
    const Value ab[] = {Value::string(std::string_view("a")), Value::string(std::string_view("b"))};
    const Value all[] = {Value::boolean(true), Value::byte(-7), Value::character(u'z'), Value::short_(-300), Value::int_(70000), Value::long_(5000000000LL),
                         Value::float_(1.5f), Value::double_(2.25), Value::string(std::string_view("s")), Value::array<std::int32_t>(ints), Value::strings(ab), pv};
    JAGE_CHECK(named(types, "all", all, Type::String, r) == Status::Ok);
    JAGE_CHECK(r.as_utf8() == "true,-7,z,-300,70000,5000000000,1.500000,2.250000,s,[1 2 3],[a b],com.example.Point");
    j::release(point);
    j::release(point_class);
    j::release(types);
}

JAGE_TEST(java, strings_are_utf16_exact) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    j::Result r;
    const std::string_view utf8("\xC3\xA4\xF0\x9D\x84\x9E\0x", 8);
    const std::u16string expected(u"ä\U0001D11E\0x", 5);
    const Value narrow = Value::string(utf8);
    JAGE_CHECK(named(types, "echo", {&narrow, 1}, Type::String, r) == Status::Ok && r.as_utf16() == expected && r.as_utf8() == utf8);
    const Value wide = Value::string(std::u16string_view(expected));
    JAGE_CHECK(named(types, "echo", {&wide, 1}, Type::String, r) == Status::Ok && r.as_utf16() == expected);
    const Value invalid = Value::string(std::string_view("\xC3"));
    JAGE_CHECK(named(types, "echo", {&invalid, 1}, Type::String, r) == Status::BadArgument && j::last_error().message.find("UTF-8") != std::string::npos);
    j::release(types);
}

JAGE_TEST(java, an_exception_is_an_error_and_nothing_stays_pending) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    j::Result r;
    const Value boom = Value::string(std::string_view("boom"));
    JAGE_CHECK(named(types, "fail", {&boom, 1}, Type::Void, r) == Status::Exception);
    JAGE_CHECK(j::last_error().exception_class == "java.lang.IllegalStateException" && j::last_error().message == "boom");
    std::string c, m;
    JAGE_CHECK(!w.java.take_exception(c, m));
    const Value one = Value::int_(-1);
    JAGE_CHECK(named(types, "echo", {&one, 1}, Type::Int, r) == Status::Ok && r.as_integer() == -1);
    JAGE_CHECK(j::last_error().exception_class == "java.lang.IllegalStateException");  // unchanged by a call that succeeds
    JAGE_CHECK(j::stats().exceptions == 1);
    j::release(types);
}

JAGE_TEST(java, missing_class_member_and_bad_descriptor) {
    World w;
    j::Handle h = 0;
    JAGE_CHECK(j::find_class("com.example.Missing", h) == Status::NoClass && j::last_error().message.find("com.example.Missing") != std::string::npos);
    JAGE_CHECK(j::find_class("bad;name", h) == Status::BadArgument);
    const j::Handle math = w.cls("java/lang/Math");
    j::Member m = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "nope", "(I)I", m) == Status::NoMember);
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I", m) == Status::BadArgument);
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(Q)I", m) == Status::BadArgument);
    JAGE_CHECK(j::find_member(math, j::MemberKind::Method, "abs", "(I)I", m) == Status::NoMember);  // static, asked as instance
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", m) == Status::Ok);
    j::Result r;
    const Value text = Value::string(std::string_view("5"));
    const Value two[] = {Value::int_(1), Value::int_(2)};
    JAGE_CHECK(j::call(m, 0, {&text, 1}, r) == Status::BadArgument && j::last_error().message.find("argument 1") != std::string::npos);
    JAGE_CHECK(j::call(m, 0, two, r) == Status::BadArgument);
    const Value one = Value::int_(1);
    j::Member s = 0;
    JAGE_CHECK(j::resolve_member(math, j::MemberKind::StaticMethod, "abs", {&one, 1}, Type::String, false, s) == Status::NoMember);
    JAGE_CHECK(j::get(m, 0, r) == Status::BadArgument);
    const j::Handle act = w.activity();
    JAGE_CHECK(j::find_member(act, j::MemberKind::StaticMethod, "abs", "(I)I", s) == Status::BadArgument);  // an object where a class is asked
    j::Member sum = 0;
    const j::Handle point = w.cls("com.example.Point");
    JAGE_CHECK(j::find_member(point, j::MemberKind::Method, "sum", "()I", sum) == Status::Ok && j::call(sum, 0, {}, r) == Status::BadArgument);  // a null target
    j::release(point);
    j::release(act);
    j::release(math);
}

JAGE_TEST(java, arguments_resolve_by_assignability) {
    World w;
    const j::Handle kit = w.cls("com.example.Kit"), types = w.cls("com.example.Types");
    const j::Handle act = w.activity();
    j::Result r;
    const Value a = Value::object(act);
    JAGE_CHECK(named(kit, "isDeviceOwner", {&a, 1}, Type::Boolean, r) == Status::Ok && r.as_bool());
    const Value headroom[] = {a, Value::int_(4)};
    JAGE_CHECK(named(kit, "thermalHeadroom", headroom, Type::Float, r) == Status::Ok && r.as_real() == 1.0);
    const Value words[] = {Value::string(std::string_view("a")), Value::string(std::string_view("b"))};
    const Value list = Value::strings(words);
    JAGE_CHECK(named(types, "objects", {&list, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 2);
    const Value null_object = Value::null(Type::Object);
    JAGE_CHECK(named(kit, "isDeviceOwner", {&null_object, 1}, Type::Boolean, r) == Status::Ok && !r.as_bool());
    const Value text = Value::string(std::string_view("t"));
    JAGE_CHECK(named(types, "pick", {&text, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 3);
    const Value small = Value::int_(5);
    JAGE_CHECK(named(types, "takeLong", {&small, 1}, Type::Long, r) == Status::NoMember && j::last_error().message.find("(J)J") != std::string::npos);
    // a CharSequence that is a String, asked as a string by the named path of the ABI
    JAGE_CHECK(j::detail::call_named(types, j::MemberKind::StaticMethod, u"text", {}, static_cast<std::uint32_t>(Type::String), &r) == Status::Ok && r.as_utf8() == "chars");
    JAGE_CHECK(named(types, "text", {}, Type::Object, r) == Status::Ok && r.as_object() != 0);
    j::release(r.as_object());
    j::release(act);
    j::release(types);
    j::release(kit);
}

JAGE_TEST(java, the_most_specific_overload_wins_and_a_tie_is_ambiguous) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    const j::Handle act = w.activity();
    j::Result r;
    const Value a = Value::object(act);
    JAGE_CHECK(named(types, "context", {&a, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 5);
    const Value null_string = Value::null(Type::String);
    JAGE_CHECK(named(types, "pick", {&null_string, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 3);
    JAGE_CHECK(named(types, "tie", {&null_string, 1}, Type::Int, r) == Status::Ambiguous);
    JAGE_CHECK(j::last_error().message.find("(Ljava/lang/String;)I") != std::string::npos && j::last_error().message.find("([C)I") != std::string::npos);
    j::release(act);
    j::release(types);
}

JAGE_TEST(java, a_descriptor_never_lists_members) {
    World w;
    const j::Handle math = w.cls("java.lang.Math");
    j::Member m = 0;
    j::Result r;
    const Value v = Value::int_(-3);
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", m) == Status::Ok && j::call(m, 0, {&v, 1}, r) == Status::Ok && r.as_integer() == 3);
    JAGE_CHECK(w.java.listings == 0 && w.java.lookups == 1);
    j::Member again = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", again) == Status::Ok && again == m && w.java.lookups == 1);
    j::release(math);
}

JAGE_TEST(java, a_named_call_lists_once) {
    World w;
    const j::Handle math = w.cls("java.lang.Math");
    j::Result r;
    const Value v = Value::int_(-3);
    JAGE_CHECK(named(math, "abs", {&v, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 3);
    const int listings = w.java.listings, lookups = w.java.lookups;
    const std::uint64_t resolutions = j::stats().resolutions;
    JAGE_CHECK(named(math, "abs", {&v, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 3);
    JAGE_CHECK(w.java.listings == listings && w.java.lookups == lookups && j::stats().resolutions == resolutions);
    const j::Handle other = w.cls("java.lang.Math");  // a second handle of the class finds the same cache
    JAGE_CHECK(named(other, "abs", {&v, 1}, Type::Int, r) == Status::Ok && j::stats().resolutions == resolutions);
    const Value l = Value::long_(-4);  // other argument types resolve once more
    JAGE_CHECK(named(math, "abs", {&l, 1}, Type::Long, r) == Status::Ok && r.as_integer() == 4 && j::stats().resolutions == resolutions + 1);
    j::release(other);
    j::release(math);
}

JAGE_TEST(java, handles_have_generations) {
    World w;
    const j::Handle math = w.cls("java.lang.Math");
    j::Member m = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", m) == Status::Ok);
    j::release(math);
    j::release(math);
    j::Member again = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", again) == Status::Released);
    const j::Handle reused = w.cls("java.lang.Math");
    JAGE_CHECK((reused & 0xFFFFFFFFu) == (math & 0xFFFFFFFFu) && reused != math);  // the slot again, a new generation
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", again) == Status::Released);
    JAGE_CHECK(j::stats().live == 1);
    std::vector<j::Handle> all;
    j::Handle h = 0;
    while (j::retain(reused, h) == Status::Ok) all.push_back(h);
    JAGE_CHECK(j::last_error().status == Status::Full && all.size() == j::kMaxHandles - 1 && j::stats().live == j::kMaxHandles);
    const int globals = w.java.globals;
    for (j::Handle a : all) j::release(a);
    j::release(reused);
    JAGE_CHECK(j::stats().live == 0 && j::stats().peak == j::kMaxHandles && w.java.globals == globals - static_cast<int>(j::kMaxHandles) && h == 0);
}

JAGE_TEST(java, a_release_during_a_call_waits_for_the_call) {
    World w;
    const j::Handle point_class = w.cls("com.example.Point");
    j::Member ctor = 0, wait = 0;
    j::Result r;
    const Value xy[] = {Value::int_(2), Value::int_(5)};
    JAGE_CHECK(j::resolve_member(point_class, j::MemberKind::Constructor, {}, xy, Type::Void, false, ctor) == Status::Ok && j::call(ctor, 0, xy, r) == Status::Ok);
    const j::Handle point = r.as_object();
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Method, "waitSum", "()I", wait) == Status::Ok);
    std::binary_semaphore inside{0}, go{0};
    fake::g_slow_hook = [&] {
        inside.release();
        go.acquire();
    };
    std::int64_t sum = 0;
    Status status = Status::NotAvailable;
    jage::test::Thread t([&] {
        j::Result out;
        status = j::call(wait, point, {}, out);
        sum = out.as_integer();
    });
    inside.acquire();
    const int globals = w.java.globals;
    j::release(point);
    JAGE_CHECK(w.java.globals == globals);  // the call still holds the reference
    go.release();
    t.join();
    fake::g_slow_hook = nullptr;
    JAGE_CHECK(status == Status::Ok && sum == 7 && w.java.globals == globals - 1);
    JAGE_CHECK(j::call(wait, point, {}, r) == Status::Released);
    j::release(point_class);
}

JAGE_TEST(java, object_array_results_are_owned_handles) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    const std::uint32_t live = j::stats().live;
    j::Result r;
    const Value three = Value::int_(3);
    JAGE_CHECK(named(types, "objects", {&three, 1}, Type::Object, r, true) == Status::Ok && r.size() == 3);
    std::vector<j::Handle> handles(r.elements<j::Handle>().begin(), r.elements<j::Handle>().end());
    JAGE_CHECK(handles.size() == 3 && j::stats().live == live + 3);
    const j::Handle point = w.cls("com.example.Point");
    JAGE_CHECK(j::instance_of(handles[0], point));
    for (j::Handle h : handles) j::release(h);
    JAGE_CHECK(j::stats().live == live + 1);
    j::release(point);
    j::release(types);
}

JAGE_TEST(java, threads_attach_once_and_detach_at_exit) {
    World w;
    const j::Handle math = w.cls("java.lang.Math");
    j::Member m = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", m) == Status::Ok);
    const int attaches = w.java.attaches, detaches = w.java.detaches;
    std::uint32_t attached_inside = 0;
    j::Handle cls = 0;
    jage::test::Thread t([&] {
        j::Result r;
        const Value v = Value::int_(-2);
        (void)j::call(m, 0, {&v, 1}, r);
        (void)j::call(m, 0, {&v, 1}, r);
        (void)j::class_of(math, cls);  // a handle of the main thread used here
        attached_inside = j::stats().attached_threads;
    });
    t.join();
    JAGE_CHECK(w.java.attaches == attaches + 1 && w.java.detaches == detaches + 1 && attached_inside >= 1 && cls != 0);
    jage::test::Thread java_thread([&] {
        w.java.mark_java_thread();
        j::Result r;
        const Value v = Value::int_(-2);
        (void)j::call(m, 0, {&v, 1}, r);
    });
    java_thread.join();
    JAGE_CHECK(w.java.attaches == attaches + 1 && w.java.detaches == detaches + 1);
    j::release(cls);
    j::release(math);
}

// A World that ends while threads that called into it live on leaves no thread's mark on its fake: a mark would write into it at thread exit.
JAGE_TEST(java, a_world_ended_before_its_threads_leaves_no_mark) {
    std::optional<World> w;
    w.emplace();
    const j::Handle math = w->cls("java.lang.Math");
    j::Member m = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", m) == Status::Ok);
    std::binary_semaphore called{0}, ended{0};
    const fake::Fake* during = nullptr;
    const fake::Fake* after = &w->java;
    jage::test::Thread t([&] {
        j::Result r;
        const Value v = Value::int_(-2);
        (void)j::call(m, 0, {&v, 1}, r);
        during = fake::thread_mark_owner();
        called.release();
        ended.acquire();
        after = fake::thread_mark_owner();
    });
    called.acquire();
    JAGE_CHECK(during == &w->java && fake::thread_mark_owner() == &w->java);
    j::release(math);
    w.reset();
    JAGE_CHECK(fake::thread_mark_owner() == nullptr);
    ended.release();
    t.join();
    JAGE_CHECK(after == nullptr);
}

JAGE_TEST(java, every_local_reference_is_deleted) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    JAGE_CHECK(w.java.locals == 0);
    j::Result r;
    const Value text = Value::string(std::string_view("x"));
    const Value words[] = {text, text};
    const Value list = Value::strings(words);
    const std::int32_t ints[] = {1, 2};
    const Value numbers = Value::array<std::int32_t>(ints);
    JAGE_CHECK(named(types, "echo", {&text, 1}, Type::String, r) == Status::Ok && w.java.locals == 0);
    JAGE_CHECK(named(types, "echo", {&list, 1}, Type::String, r, true) == Status::Ok && w.java.locals == 0);
    JAGE_CHECK(named(types, "echo", {&numbers, 1}, Type::Int, r, true) == Status::Ok && w.java.locals == 0);
    JAGE_CHECK(named(types, "fail", {&text, 1}, Type::Void, r) == Status::Exception && w.java.locals == 0);
    const Value three = Value::int_(3);
    JAGE_CHECK(named(types, "objects", {&three, 1}, Type::Object, r, true) == Status::Ok && w.java.locals == 0);
    for (j::Handle h : r.elements<j::Handle>()) j::release(h);
    const j::Handle act = w.activity();
    JAGE_CHECK(w.java.locals == 0);
    j::release(act);
    j::release(types);
}

JAGE_TEST(java, steady_calls_allocate_nothing) {
    World w;
    const j::Handle math = w.cls("java.lang.Math"), types = w.cls("com.example.Types");
    j::Member abs = 0, echo = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", abs) == Status::Ok);
    JAGE_CHECK(j::find_member(types, j::MemberKind::StaticMethod, "echo", "(Ljava/lang/String;)Ljava/lang/String;", echo) == Status::Ok);
    j::Result r;
    const Value v = Value::int_(-9);
    const Value text = Value::string(std::string_view("forty characters of text, give or take!!"));
    for (int i = 0; i < 4; ++i) {
        (void)j::call(abs, 0, {&v, 1}, r);
        (void)j::call(echo, 0, {&text, 1}, r);
        (void)named(math, "abs", {&v, 1}, Type::Int, r);
    }
    const std::uint64_t scratch = j::stats().scratch_bytes;
    jage::platform::alloc_hook::count = 0;
    jage::platform::alloc_hook::watch = true;
    bool ok = true;
    for (int i = 0; i < 10000; ++i) {
        ok &= j::call(abs, 0, {&v, 1}, r) == Status::Ok && r.as_integer() == 9;
        ok &= j::call(echo, 0, {&text, 1}, r) == Status::Ok && r.as_utf16().size() == 40;
        ok &= named(math, "abs", {&v, 1}, Type::Int, r) == Status::Ok;
    }
    jage::platform::alloc_hook::watch = false;
    JAGE_CHECK(ok && j::stats().scratch_bytes == scratch);
    if (counts_allocations()) JAGE_CHECK(jage::platform::alloc_hook::count == 0);
    j::release(types);
    j::release(math);
}

JAGE_TEST(java, the_receiver_must_be_of_the_member_class) {
    World w;
    const j::Handle point_class = w.cls("com.example.Point");
    const j::Handle act = w.activity();
    j::Member sum = 0, x = 0;
    j::Result r;
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Method, "sum", "()I", sum) == Status::Ok);
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Field, "x", "I", x) == Status::Ok);
    JAGE_CHECK(j::call(sum, act, {}, r) == Status::BadArgument && j::last_error().message.find("receiver") != std::string::npos);
    JAGE_CHECK(j::get(x, act, r) == Status::BadArgument && j::set(x, act, Value::int_(1)) == Status::BadArgument);
    JAGE_CHECK(w.java.violations == 0);
    j::release(act);
    j::release(point_class);
}

JAGE_TEST(java, an_object_array_where_object_is_asked) {
    World w;
    const j::Handle types = w.cls("com.example.Types"), point = w.cls("com.example.Point");
    const j::Handle items[] = {point, 0};
    const Value list = Value::array<j::Handle>(items);
    j::Result r;
    JAGE_CHECK(named(types, "size", {&list, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 2);
    j::release(point);
    j::release(types);
}

JAGE_TEST(java, a_pending_exception_never_survives_a_failed_argument) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    j::Member echo = 0;
    j::Result r;
    const Value boom = Value::string(std::string_view("boom"));
    JAGE_CHECK(named(types, "fail", {&boom, 1}, Type::Void, r) == Status::Exception);  // the thread's last error is an Exception now
    JAGE_CHECK(j::find_member(types, j::MemberKind::StaticMethod, "echo", "(Ljava/lang/String;)Ljava/lang/String;", echo) == Status::Ok);
    w.java.fail_next_string = true;
    const Value text = Value::string(std::string_view("x"));
    JAGE_CHECK(j::call(echo, 0, {&text, 1}, r) == Status::Exception && j::last_error().exception_class == "java.lang.OutOfMemoryError");
    std::string c, m;
    JAGE_CHECK(!w.java.take_exception(c, m) && w.java.violations == 0);
    JAGE_CHECK(j::call(echo, 0, {&text, 1}, r) == Status::Ok && r.as_utf8() == "x");
    j::release(types);
}

JAGE_TEST(java, a_discarded_result_makes_no_handle) {
    World w;
    const j::Handle types = w.cls("com.example.Types"), point = w.cls("com.example.Point");
    j::Member echo = 0;
    JAGE_CHECK(j::find_member(types, j::MemberKind::StaticMethod, "echo", "(Ljava/lang/Object;)Ljava/lang/Object;", echo) == Status::Ok);
    const std::uint32_t live = j::stats().live;
    const Value p = Value::object(point);
    JAGE_CHECK(j::detail::call_member(echo, 0, {&p, 1}, nullptr) == Status::Ok && j::stats().live == live);
    JAGE_CHECK(j::detail::call_named(types, j::MemberKind::StaticMethod, u"echo", {&p, 1}, 0, nullptr) == Status::Ok && j::stats().live == live);
    const Value three = Value::int_(3);
    JAGE_CHECK(j::detail::call_named(types, j::MemberKind::StaticMethod, u"objects", {&three, 1}, 0, nullptr) == Status::Ok && j::stats().live == live);
    j::release(point);
    j::release(types);
}

JAGE_TEST(java, a_bridge_method_loses_to_its_covariant_original) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    j::Result r;
    JAGE_CHECK(named(types, "covariant", {}, Type::Void, r) == Status::Ok && r.as_utf8() == "original");
    const std::int32_t ints[] = {1};
    const Value a = Value::array<std::int32_t>(ints);
    JAGE_CHECK(named(types, "arr", {&a, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 1);  // int[] is more specific than Object
    j::release(types);
}

JAGE_TEST(java, a_failed_resolution_lists_once) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    j::Result r;
    JAGE_CHECK(named(types, "nope", {}, Type::Int, r) == Status::NoMember);
    const int listings = w.java.listings;
    JAGE_CHECK(named(types, "nope", {}, Type::Int, r) == Status::NoMember && w.java.listings == listings && j::last_error().message.find("nope") != std::string::npos);
    j::release(types);
}

JAGE_TEST(java, an_object_array_of_other_elements_resolves_again) {
    World w;
    const j::Handle types = w.cls("com.example.Types"), point_class = w.cls("com.example.Point");
    j::Member ctor = 0;
    j::Result r;
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Constructor, {}, "()V", ctor) == Status::Ok && j::call(ctor, 0, {}, r) == Status::Ok);
    const j::Handle point = r.as_object();
    const j::Handle act = w.activity();
    const j::Handle points[] = {point}, others[] = {act};
    const Value good = Value::array<j::Handle>(points), bad = Value::array<j::Handle>(others);
    JAGE_CHECK(named(types, "points", {&good, 1}, Type::Int, r) == Status::Ok && r.as_integer() == 1);
    JAGE_CHECK(named(types, "points", {&bad, 1}, Type::Int, r) == Status::NoMember);
    j::release(act);
    j::release(point);
    j::release(point_class);
    j::release(types);
}

JAGE_TEST(java, a_returned_class_object_is_a_class_handle) {
    World w;
    const j::Handle types = w.cls("com.example.Types");
    j::Result r;
    JAGE_CHECK(named(types, "pointClass", {}, Type::Object, r) == Status::Ok && r.as_object() != 0);
    const j::Handle cls = r.as_object();
    j::Member ctor = 0;
    const Value xy[] = {Value::int_(1), Value::int_(2)};
    JAGE_CHECK(j::resolve_member(cls, j::MemberKind::Constructor, {}, xy, Type::Void, false, ctor) == Status::Ok && j::call(ctor, 0, xy, r) == Status::Ok);
    j::release(r.as_object());
    j::release(cls);
    j::release(types);
}

JAGE_TEST(java, names_are_printable_ascii) {
    World w;
    j::Handle h = 0;
    JAGE_CHECK(j::find_class("com.ex\xC3\xA4mple.Kit", h) == Status::BadArgument && h == 0);
    const j::Handle types = w.cls("com.example.Types");
    j::Member m = 0;
    JAGE_CHECK(j::resolve_member(types, j::MemberKind::StaticMethod, "ech o", {}, Type::Void, false, m) == Status::BadArgument);
    JAGE_CHECK(j::find_member(types, j::MemberKind::StaticMethod, "\xC3\xA4", "()V", m) == Status::BadArgument);
    j::Result r;
    JAGE_CHECK(j::detail::call_named(types, j::MemberKind::StaticMethod, u"ä", {}, 0, &r) == Status::BadArgument);
    j::release(types);
}

JAGE_TEST(java, stats_count) {
    World w;
    jage::core::ProfilerConsumer consumer;
    const j::Handle math = w.cls("java.lang.Math");
    j::Result r;
    const Value v = Value::int_(-1);
    JAGE_CHECK(named(math, "abs", {&v, 1}, Type::Int, r) == Status::Ok);
    const j::Stats s = j::stats();
    JAGE_CHECK(s.calls == 1 && s.resolutions == 1 && s.live == 1 && s.members == 1 && s.exceptions == 0 && s.attached_threads >= 1 && s.scratch_bytes > 0);
    bool zone = false;
    for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) zone |= z.name == "java.call" && z.subsystem == "platform";
    JAGE_CHECK(zone);
    j::release(math);
}

namespace {
void* abs_id(fake::Fake& java) {
    for (auto& m : java.find("java.lang.Math")->methods)
        if (m->descriptor == "(I)I") return m.get();
    return nullptr;
}
}  // namespace

// The host cost against the fake (manual 04, "Cost"): reported, not gated.
JAGE_TEST(java, cost) {
    World w;
    const j::Handle math = w.cls("java.lang.Math"), types = w.cls("com.example.Types");
    j::Member abs = 0, echo = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", abs) == Status::Ok);
    JAGE_CHECK(j::find_member(types, j::MemberKind::StaticMethod, "echo", "(Ljava/lang/String;)Ljava/lang/String;", echo) == Status::Ok);
    j::Result r;
    Value v = Value::int_(-9);
    const Value text = Value::string(std::string_view("forty characters of text, give or take!!"));
    constexpr int kCalls = 200000;
    auto time = [&](auto&& body) {
        for (int i = 0; i < 1000; ++i) body(i);
        const std::int64_t start = jage::platform::monotonic_ns();
        for (int i = 0; i < kCalls; ++i) body(i);
        return static_cast<double>(jage::platform::monotonic_ns() - start) / kCalls;
    };
    std::uint64_t sink = 0;
    const bool always = jage::core::profiler_always();
    jage::core::set_profiler_always(false);
    const double member_quiet = time([&](int i) {
        v.bits = static_cast<std::uint64_t>(-static_cast<std::int64_t>(i));
        (void)j::call(abs, 0, {&v, 1}, r);
        sink += static_cast<std::uint64_t>(r.as_integer());
    });
    const double fake_only = time([&](int i) {
        jage::platform::java::detail::Slot slot[1];
        slot[0].i = -i;
        sink += static_cast<std::uint64_t>(w.java.invoke(abs_id(w.java), j::MemberKind::StaticMethod, nullptr, Type::Int, slot).i);
    });
    jage::core::set_profiler_always(always);
    std::printf("profiler off: member %.1f ns, the fake's own invoke %.1f ns\n", member_quiet, fake_only);
    const double zone = time([&](int i) {
        JAGE_PROFILE_ZONE("java.call", "platform");
        sink += static_cast<std::uint64_t>(i);
    });
    const double clock = time([&](int) { sink += static_cast<std::uint64_t>(jage::platform::monotonic_ns()); });
    std::printf("profiler on: an empty zone %.1f ns, a clock read %.1f ns\n", zone, clock);
    const double member = time([&](int i) {
        v.bits = static_cast<std::uint64_t>(-static_cast<std::int64_t>(i));
        (void)j::call(abs, 0, {&v, 1}, r);
        sink += static_cast<std::uint64_t>(r.as_integer());
    });
    const double by_name = time([&](int) { (void)named(math, "abs", {&v, 1}, Type::Int, r); });
    const double string = time([&](int) { (void)j::call(echo, 0, {&text, 1}, r); });
    std::printf("fake backend: member %.1f ns, named %.1f ns, string (40 units each way) %.1f ns per call (%llu)\n", member, by_name, string, static_cast<unsigned long long>(sink & 1));
    j::release(types);
    j::release(math);
}

// An instance member called on a receiver of a subclass checks the receiver's class in Java once, then by its class index.
JAGE_TEST(java, a_receiver_of_a_subclass_is_checked_once) {
    World w;
    const j::Handle activity_class = w.cls("android.app.Activity"), object_class = w.cls("java.lang.Object"), act = w.activity();
    j::Member hash = 0;
    j::Result r;
    JAGE_CHECK(j::find_member(object_class, j::MemberKind::Method, "hashCode", "()I", hash) == Status::Ok);
    const int before = w.java.instance_checks.load();
    for (int i = 0; i < 100; ++i) JAGE_CHECK(j::call(hash, act, {}, r) == Status::Ok);
    JAGE_CHECK(w.java.instance_checks.load() - before == 1);
    const j::Handle again = w.activity();
    JAGE_CHECK(j::call(hash, again, {}, r) == Status::Ok && w.java.instance_checks.load() - before == 1);
    j::Member sum = 0;
    const j::Handle point_class = w.cls("com.example.Point");
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Method, "sum", "()I", sum) == Status::Ok);
    JAGE_CHECK(j::call(sum, act, {}, r) == Status::BadArgument && j::call(sum, act, {}, r) == Status::BadArgument);
    JAGE_CHECK(w.java.instance_checks.load() - before == 3);
    JAGE_CHECK(j::detail::reference_call_ns(act, 100) >= 0 && j::detail::reference_call_ns(0, 100) >= 0 && j::detail::reference_call_ns(activity_class, 100) < 0);
    for (j::Handle h : {point_class, again, act, object_class, activity_class}) j::release(h);
}

JAGE_TEST(java, cost_bounds_are_given_and_checked) {
    j::CostBounds b;
    std::string error;
    JAGE_CHECK(j::add_cost_bounds("member=150,named=100,resolution=2000", b, error) && b.member_ns == 150 && b.named_ns == 100 && b.resolution_us == 2000);
    b = {};
    JAGE_CHECK(j::add_cost_bounds("named=2.5", b, error) && b.member_ns < 0 && b.named_ns == 2.5 && b.resolution_us < 0);
    for (const char* bad : {"", "member=", "member=0", "member=-1", "member=1x", "member=1,member=2", "speed=3", "member=150,", "member 150", "member=150\\"})
        JAGE_CHECK(!j::add_cost_bounds(bad, b, error) && error.starts_with("--java-bounds") && b.member_ns < 0 && b.named_ns == 2.5);
    const j::CostBounds high{150, 100, 2000}, low{375, 250, 5500};
    const j::Costs pixel{46, 105, 181, 50, 120, 60, 110, 514, 1595}, xcover{55, 238, 365, 60, 250, 70, 220.4, 934, 2762};
    bool missed = true;
    std::vector<std::string> lines = j::cost_lines(pixel, high, false, missed);
    JAGE_CHECK(!missed && lines.size() == 1 &&
               lines[0] == "java: cost raw 46 ns, member 105 ns, named 181 ns, receiver raw 50 ns, receiver 120 ns, constructed raw 60 ns, constructed 110 ns, string 514 ns, first resolution 1595 us, within member 150 named 100 resolution 2000");
    lines = j::cost_lines(xcover, high, false, missed);
    JAGE_CHECK(missed && (lines == std::vector<std::string>{"java: cost raw 55 ns, member 238 ns, named 365 ns, receiver raw 60 ns, receiver 250 ns, constructed raw 70 ns, constructed 220 ns, string 934 ns, first resolution 2762 us",
                                                            "java: cost FAILED member 183.0 over 150", "java: cost FAILED receiver 190.0 over 150", "java: cost FAILED constructed 150.4 over 150",
                                                            "java: cost FAILED named 127.0 over 100", "java: cost FAILED resolution 2762.0 over 2000"}));
    lines = j::cost_lines(xcover, low, false, missed);
    JAGE_CHECK(!missed && lines.size() == 1 && lines[0].ends_with(", within member 375 named 250 resolution 5500"));
    lines = j::cost_lines(xcover, {}, false, missed);
    JAGE_CHECK(!missed && lines.size() == 1 && lines[0].ends_with(", unchecked but for member under 1000"));
    // a repeated --java-bounds adds up key by key, a key given again replaces the earlier one; the line names every key it checked
    j::CostBounds words;
    for (const char* word : {"member=999", "named=250", "resolution=5500", "member=375"}) JAGE_CHECK(j::add_cost_bounds(word, words, error));
    JAGE_CHECK(words.member_ns == 375 && words.named_ns == 250 && words.resolution_us == 5500);
    lines = j::cost_lines(xcover, words, false, missed);
    JAGE_CHECK(!missed && lines.size() == 1 && lines[0].ends_with(", within member 375 named 250 resolution 5500"));
    const j::Costs slow{55, 1200, 1300, 60, 250, 70, 220, 934, 2762};
    lines = j::cost_lines(slow, {}, false, missed);
    JAGE_CHECK(missed && lines.size() == 2 && lines[1] == "java: cost FAILED member total 1200.0 over 1000");
}

// A development app runs its JNI checked and profiled: its figures print unchecked, and bounds given to it are refused before any call.
JAGE_TEST(java, a_development_app_checks_no_cost_and_refuses_bounds) {
    bool missed = true;
    const j::Costs slow{421, 1093, 1300, 60, 250, 70, 220, 934, 2762};
    std::vector<std::string> lines = j::cost_lines(slow, {150, 100, 2000}, true, missed);
    JAGE_CHECK(!missed && lines.size() == 1 && lines[0].ends_with(" first resolution 2762 us, unchecked: development build"));
    j::ReportOptions development;
    development.development = true;
    development.bounds.resolution_us = 5500;
    const j::Report refused = j::device_report(nullptr, development);
    JAGE_CHECK(refused.refused && refused.failed &&
               (refused.lines == std::vector<std::string>{"java: bounds are not checked in a development build", "java report FAILED"}));
    development.bounds = {};
    const j::Report plain = j::device_report(nullptr, development);
    JAGE_CHECK(!plain.refused && !plain.failed && plain.lines.back() == "java report end");
}

// The cut call of --java-cost-parts reaches Java only in its last part and leaves nothing behind.
JAGE_TEST(java, cost_parts_cut_the_call) {
    World w;
    const j::Handle math = w.cls("java.lang.Math");
    j::Member abs = 0;
    JAGE_CHECK(j::find_member(math, j::MemberKind::StaticMethod, "abs", "(I)I", abs) == Status::Ok);
    const Value v = Value::int_(-3);
    double parts[4];
    const std::uint32_t live = j::stats().live;
    JAGE_CHECK(j::detail::cost_parts_ns(abs, 0, {&v, 1}, 1000, parts));
    for (double p : parts) JAGE_CHECK(p >= 0);
    std::printf("cost parts against the fake: attach %.1f, pin %.1f, arguments %.1f, invoke %.1f ns\n", parts[0], parts[1], parts[2], parts[3]);
    JAGE_CHECK(j::stats().live == live && w.java.locals == 0);
    JAGE_CHECK(!j::detail::cost_parts_ns(abs, 0, {}, 1000, parts) && parts[0] < 0);
    j::release(math);
}

// A constructor's object carries its class, a result's object finds it once: by member on its own class, no Java check per call.
JAGE_TEST(java, a_constructed_or_returned_receiver_is_checked_at_most_once) {
    World w;
    const j::Handle point_class = w.cls("com.example.Point");
    j::Member ctor = 0, sum = 0, self = 0;
    j::Result r;
    const Value xy[] = {Value::int_(3), Value::int_(4)};
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Constructor, {}, "(II)V", ctor) == Status::Ok && j::call(ctor, 0, xy, r) == Status::Ok);
    const j::Handle point = r.as_object();
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Method, "sum", "()I", sum) == Status::Ok);
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Method, "self", "()Lcom/example/Point;", self) == Status::Ok);
    const int before = w.java.instance_checks.load();
    bool ok = true;
    for (int i = 0; i < 100; ++i) ok &= j::call(sum, point, {}, r) == Status::Ok && r.as_integer() == 7;
    JAGE_CHECK(ok && w.java.instance_checks.load() - before <= 1);
    JAGE_CHECK(j::call(self, point, {}, r) == Status::Ok);
    const j::Handle returned = r.as_object();
    for (int i = 0; i < 100; ++i) ok &= j::call(sum, returned, {}, r) == Status::Ok && r.as_integer() == 7;
    JAGE_CHECK(ok && w.java.instance_checks.load() - before <= 2);
    for (j::Handle h : {returned, point, point_class}) j::release(h);
}

// The class a member accepted last admits that class only: a receiver of a known unrelated class is still refused.
JAGE_TEST(java, an_accepted_class_never_admits_an_unrelated_receiver) {
    World w;
    const j::Handle activity_class = w.cls("android.app.Activity"), point_class = w.cls("com.example.Point"), act = w.activity();
    j::Member hash = 0, ctor = 0;
    j::Result r;
    JAGE_CHECK(j::find_member(activity_class, j::MemberKind::Method, "hashCode", "()I", hash) == Status::Ok && j::call(hash, act, {}, r) == Status::Ok);
    JAGE_CHECK(j::find_member(point_class, j::MemberKind::Constructor, {}, "()V", ctor) == Status::Ok && j::call(ctor, 0, {}, r) == Status::Ok);
    const j::Handle point = r.as_object();
    JAGE_CHECK(j::call(hash, point, {}, r) == Status::BadArgument && j::call(hash, point, {}, r) == Status::BadArgument);
    JAGE_CHECK(j::call(hash, act, {}, r) == Status::Ok);
    for (j::Handle h : {point, act, point_class, activity_class}) j::release(h);
}

// Two classes of one name (two class loaders): an object of the second resolves the second's members, not the first's.
JAGE_TEST(java, a_class_of_another_loader_has_its_own_index) {
    World w;
    const j::Handle types = w.cls("com.example.Types"), first = w.cls("com.example.Twin");
    j::Result r;
    JAGE_CHECK(named(types, "otherTwin", {}, Type::Object, r) == Status::Ok);
    const j::Handle twin = r.as_object();
    j::Handle runtime = 0;
    JAGE_CHECK(j::class_of(twin, runtime) == Status::Ok && !j::same_object(runtime, first));
    j::Member two = 0, one = 0;
    JAGE_CHECK(j::resolve_member(runtime, j::MemberKind::Method, "two", {}, Type::Int, false, two) == Status::Ok && j::call(two, twin, {}, r) == Status::Ok && r.as_integer() == 2);
    JAGE_CHECK(j::resolve_member(runtime, j::MemberKind::Method, "one", {}, Type::Int, false, one) == Status::NoMember);
    JAGE_CHECK(j::resolve_member(first, j::MemberKind::Method, "one", {}, Type::Int, false, one) == Status::Ok && j::call(one, twin, {}, r) == Status::BadArgument);
    for (j::Handle h : {runtime, twin, first, types}) j::release(h);
}

// Within wide bounds the report passes; a bound under a single duration fails it (a difference of two durations can be negative on a busy host).
JAGE_TEST(java, the_cost_report_fails_on_a_missed_bound) {
    j::ReportOptions wide;
    wide.bounds = {100000, 100000, 1000000};
    wide.cost_parts = true;
    // the pass is a time (the fixed member total of 1000 ns among it), judged by the timing helper; the miss below holds on any host
    {
        World w;
        (void)jage::test::timing_holds("java cost report against the fake", "member 100000 named 100000 resolution 1000000, member total 1000 ns", [&] {
            j::Report pass;
            j::detail::cost_report(wide, pass);
            JAGE_CHECK(pass.lines.size() >= 2 && pass.lines.front().starts_with("java: cost raw ") && pass.lines.back().starts_with("java: cost parts of member, cut after attach "));
            return jage::test::TimingMeasure{!pass.failed && pass.lines.size() == 2 && pass.lines[0].ends_with(", within member 100000 named 100000 resolution 1000000"),
                                             pass.lines.empty() ? std::string() : pass.lines[0]};
        });
    }
    // a world of its own: a member resolved before is found within one tick of the clock, which measures 0
    World w;
    j::ReportOptions tight;
    tight.bounds = {-1, -1, 0.001};
    j::Report miss;
    j::detail::cost_report(tight, miss);
    const auto has = [&miss](std::string_view start) { return std::any_of(miss.lines.begin(), miss.lines.end(), [&](const std::string& l) { return l.starts_with(start); }); };
    JAGE_CHECK(miss.failed && has("java: cost FAILED resolution ") && !has("java: cost FAILED not measured"));
    JAGE_CHECK(j::stats().live == 0);
}

// ---- Java calling back (manual 04, "Java callbacks") ----

namespace {

// What a handler saw: the methods in order, the thread, the arguments as text.
struct Seen {
    std::vector<std::string> calls;
    std::vector<std::thread::id> threads;
    std::vector<j::Handle> objects;
    int answer = 0;
    bool retain = false;
    j::Handle kept = 0;
};

std::string utf8(std::u16string_view s) {
    j::Result r;
    r.value = Value::string(s);
    return r.as_utf8();
}

std::string text_of(const Value& v) {
    if (v.is_null()) return "null";
    j::Result r;
    r.value = v;
    if (v.is_array()) {
        std::string out = "[";
        for (std::uint32_t i = 0; i < r.size(); ++i) {
            if (i > 0) out += ",";
            if (v.element() == Type::Int) out += std::to_string(r.elements<std::int32_t>()[i]);
            else if (v.element() == Type::String) out += static_cast<const Value*>(v.data)[i].is_null() ? "null" : utf8(r.string_at(i));
        }
        return out + "]";
    }
    switch (v.element()) {
        case Type::Boolean: return r.as_bool() ? "true" : "false";
        case Type::Float: case Type::Double: {
            char b[32];
            std::snprintf(b, sizeof b, "%g", r.as_real());
            return b;
        }
        case Type::String: return utf8(r.as_utf16());
        case Type::Object: return "object";
        default: return std::to_string(r.as_integer());
    }
}

void record_call(const j::Invocation& call, Value& result, void* user) {
    auto& seen = *static_cast<Seen*>(user);
    std::string line = utf8(call.method) + "(";
    for (std::size_t i = 0; i < call.args.size(); ++i) {
        line += (i > 0 ? "," : "") + text_of(call.args[i]);
        if (call.args[i].element() == Type::Object && !call.args[i].is_array() && !call.args[i].is_null()) {
            seen.objects.push_back(call.args[i].bits);
            if (seen.retain) (void)j::retain(call.args[i].bits, seen.kept);
        }
    }
    seen.calls.push_back(line + ")");
    seen.threads.push_back(std::this_thread::get_id());
    if (utf8(call.method) == "answer") result = Value::int_(static_cast<std::int32_t>(call.args[0].bits) * 2);
    if (utf8(call.method) == "name") result = Value::string(std::string_view("hand\xC3\xA4"));
}

j::Handle listener(std::uint64_t callback) {
    j::Handle h = 0;
    const std::string_view names[] = {"com.example.Listener"};
    JAGE_CHECK(j::implement(callback, names, h) == Status::Ok && h != 0);
    return h;
}

Status fire(j::Handle fire_class, j::Handle l, std::int32_t n, j::Result& r) {
    const Value args[] = {Value::object(l), Value::int_(n)};
    return named(fire_class, "fire", args, Type::Int, r);
}

}  // namespace

JAGE_TEST(java, a_frame_callback_runs_on_the_delivering_thread_in_order) {
    World w;
    Seen seen;
    std::uint64_t id = 0;
    JAGE_CHECK(j::make_callback(&record_call, &seen, j::Delivery::Frame, id) == Status::Ok && id != 0);
    const j::Handle l = listener(id), fire_class = w.cls("com.example.Fire");
    j::Result r;
    // recorded on the calling thread, which here is another: nothing runs there, Java gets the zero value
    std::thread java([&] { JAGE_CHECK(fire(fire_class, l, 42, r) == Status::Ok && r.as_integer() == 0); });
    java.join();
    JAGE_CHECK(seen.calls.empty() && j::stats().callback_calls == 0);
    JAGE_CHECK(fire(fire_class, l, 8, r) == Status::Ok && r.as_integer() == 0);
    JAGE_CHECK(j::deliver_callbacks() == 4);
    JAGE_CHECK(seen.calls == std::vector<std::string>({"onValue(42,\xC3\xA4\xF0\x9D\x84\x9E)", "answer(21)", "onValue(8,\xC3\xA4\xF0\x9D\x84\x9E)", "answer(4)"}));
    JAGE_CHECK(std::all_of(seen.threads.begin(), seen.threads.end(), [](std::thread::id t) { return t == std::this_thread::get_id(); }));
    JAGE_CHECK(j::deliver_callbacks() == 0 && j::stats().callback_calls == 4 && j::stats().callbacks == 1);
    j::drop_callback(id);
    JAGE_CHECK(j::stats().callbacks == 0);
    j::release(l);
    j::release(fire_class);
    JAGE_CHECK(j::stats().live == 0 && w.java.locals == 0);
}

JAGE_TEST(java, an_immediate_callback_answers_on_the_calling_thread) {
    World w;
    Seen seen;
    std::uint64_t id = 0;
    JAGE_CHECK(j::make_callback(&record_call, &seen, j::Delivery::Immediate, id) == Status::Ok);
    const j::Handle l = listener(id), fire_class = w.cls("com.example.Fire");
    j::Result r;
    std::thread::id caller;
    std::thread java([&] {
        caller = std::this_thread::get_id();
        JAGE_CHECK(fire(fire_class, l, 42, r) == Status::Ok && r.as_integer() == 42);
    });
    java.join();
    JAGE_CHECK(seen.calls == std::vector<std::string>({"onValue(42,\xC3\xA4\xF0\x9D\x84\x9E)", "answer(21)"}) && seen.threads.size() == 2 && seen.threads[1] == caller);
    // a string answer, and Runnable.run on the UI thread, a thread Java made: it is never attached here
    const Value one = Value::object(l);
    JAGE_CHECK(named(fire_class, "name", {&one, 1}, Type::String, r) == Status::Ok && r.as_utf8() == "hand\xC3\xA4");
    const int attaches = w.java.attaches;
    j::Handle run = 0, act = w.activity();
    const std::string_view runnable[] = {"java.lang.Runnable"};
    JAGE_CHECK(j::implement(id, runnable, run) == Status::Ok);
    const Value task = Value::object(run);
    j::Handle act_class = 0;
    j::Member on_ui = 0;
    JAGE_CHECK(j::class_of(act, act_class) == Status::Ok && j::resolve_member(act_class, j::MemberKind::Method, "runOnUiThread", {&task, 1}, Type::Void, false, on_ui) == Status::Ok);
    JAGE_CHECK(j::call(on_ui, act, {&task, 1}, r) == Status::Ok);
    JAGE_CHECK(seen.calls.size() == 4 && seen.calls.back() == "run()" && seen.threads.back() != std::this_thread::get_id());
    JAGE_CHECK(w.java.attaches == attaches && j::deliver_callbacks() == 0 && j::stats().callback_calls == 4);
    j::drop_callback(id);
    for (j::Handle h : {l, fire_class, run, act, act_class}) j::release(h);
    JAGE_CHECK(j::stats().live == 0 && w.java.locals == 0);
}

JAGE_TEST(java, an_implemented_interface_reaches_the_handler) {
    World w;
    Seen seen;
    std::uint64_t id = 0;
    JAGE_CHECK(j::make_callback(&record_call, &seen, j::Delivery::Immediate, id) == Status::Ok);
    const j::Handle l = listener(id), fire_class = w.cls("com.example.Fire"), act = w.activity();
    j::Result r;
    const Value args[] = {Value::object(l), Value::object(act)};
    JAGE_CHECK(named(fire_class, "every", args, Type::Void, r) == Status::Ok);
    JAGE_CHECK(seen.calls.size() == 1 && seen.calls[0] == "every(true,-7,228,-300,70000,5000000000,1.5,2.25,\xC3\xA4\xF0\x9D\x84\x9E,object,[1,2,3],[a,null,c])");
    // the object argument was a handle of the activity while the handler ran, and is dead after it
    JAGE_CHECK(seen.objects.size() == 1 && !j::same_object(seen.objects[0], act));
    j::Handle again = 0;
    JAGE_CHECK(j::retain(seen.objects[0], again) == Status::Released);
    seen.retain = true;
    JAGE_CHECK(named(fire_class, "every", args, Type::Void, r) == Status::Ok && seen.kept != 0 && j::same_object(seen.kept, act));
    j::release(seen.kept);
    JAGE_CHECK(j::stats().live == 3 && w.java.locals == 0);
    // the interface names are checked: an unknown one is NoClass, a dropped callback is Released, no interface is BadArgument
    j::Handle h = 0;
    const std::string_view missing[] = {"com.example.Nothing"};
    JAGE_CHECK(j::implement(id, missing, h) == Status::NoClass && h == 0);
    JAGE_CHECK(j::implement(id, {}, h) == Status::BadArgument);
    j::drop_callback(id);
    const std::string_view names[] = {"com.example.Listener"};
    JAGE_CHECK(j::implement(id, names, h) == Status::Released);
    for (j::Handle x : {l, fire_class, act}) j::release(x);
    JAGE_CHECK(j::stats().live == 0 && w.java.locals == 0);
}

JAGE_TEST(java, a_shell_listener_sends_through_the_same_registry) {
    World w;
    Seen seen;
    std::uint64_t id = 0;
    JAGE_CHECK(j::make_callback(&record_call, &seen, j::Delivery::Immediate, id) == Status::Ok);
    const j::Handle shell = w.cls("io.jage.shell.JageCallback");
    j::Member send = 0;
    JAGE_CHECK(j::find_member(shell, j::MemberKind::StaticMethod, "send", "(JLjava/lang/String;[Ljava/lang/Object;)Ljava/lang/Object;", send) == Status::Ok);
    const j::Handle object_class = w.cls("java.lang.Object");
    j::Result r;
    // JageCallback.send(id, "onDone", new Object[] {"utterance-1"}), as a shell class's listener forwards
    const Value words[] = {Value::string(std::string_view("utterance-1"))};
    Value args[] = {Value::long_(static_cast<std::int64_t>(id)), Value::string(std::string_view("onDone")), Value::strings(words)};
    JAGE_CHECK(j::call(send, 0, args, r) == Status::Ok && r.is_null());
    JAGE_CHECK(seen.calls == std::vector<std::string>({"onDone(utterance-1)"}));
    // an answer comes back as Java's object: a String here
    args[1] = Value::string(std::string_view("name"));
    args[2] = Value::null(Type::Object, true);
    const j::Handle string_class = w.cls("java.lang.String");
    JAGE_CHECK(j::call(send, 0, args, r) == Status::Ok && r.as_object() != 0 && j::instance_of(r.as_object(), string_class) && seen.calls.size() == 2);
    j::release(r.as_object());
    j::release(string_class);
    j::drop_callback(id);
    JAGE_CHECK(j::call(send, 0, args, r) == Status::Ok && r.is_null() && seen.calls.size() == 2 && j::stats().callback_drops == 1);
    for (j::Handle x : {shell, object_class}) j::release(x);
    JAGE_CHECK(j::stats().live == 0 && w.java.locals == 0);
}

JAGE_TEST(java, a_dropped_callback_is_never_called) {
    World w;
    Seen seen;
    std::uint64_t id = 0;
    JAGE_CHECK(j::make_callback(&record_call, &seen, j::Delivery::Frame, id) == Status::Ok);
    const j::Handle l = listener(id), fire_class = w.cls("com.example.Fire");
    j::Result r;
    JAGE_CHECK(fire(fire_class, l, 6, r) == Status::Ok);
    j::drop_callback(id);
    j::drop_callback(id);  // a second drop and a stale id are ignored
    JAGE_CHECK(j::deliver_callbacks() == 0 && seen.calls.empty() && j::stats().callback_drops == 2 && j::stats().live == 2);
    JAGE_CHECK(fire(fire_class, l, 6, r) == Status::Ok && r.as_integer() == 0 && j::stats().callback_drops == 4);
    // dropped from inside its own call: that call ends, the next never starts
    struct Self {
        std::uint64_t id = 0;
        int runs = 0;
    } self;
    const auto drop_self = [](const j::Invocation& call, Value&, void* user) {
        auto& s = *static_cast<Self*>(user);
        ++s.runs;
        j::drop_callback(call.callback);
    };
    JAGE_CHECK(j::make_callback(drop_self, &self, j::Delivery::Immediate, self.id) == Status::Ok);
    const j::Handle l2 = listener(self.id);
    JAGE_CHECK(fire(fire_class, l2, 6, r) == Status::Ok && self.runs == 1 && j::stats().callbacks == 0);
    // a drop on another thread waits for a running Immediate call
    std::binary_semaphore started{0}, finish{0};
    struct Gate {
        std::binary_semaphore* started;
        std::binary_semaphore* finish;
        std::atomic<bool> done{false};
    } gate{&started, &finish};
    const auto slow = [](const j::Invocation&, Value&, void* user) {
        auto& g = *static_cast<Gate*>(user);
        g.started->release();
        g.finish->acquire();
        g.done = true;
    };
    std::uint64_t slow_id = 0;
    JAGE_CHECK(j::make_callback(slow, &gate, j::Delivery::Immediate, slow_id) == Status::Ok);
    const j::Handle l3 = listener(slow_id);
    j::Result r3;
    std::thread java([&] { (void)fire(fire_class, l3, 2, r3); });
    started.acquire();
    std::atomic<bool> dropped{false};
    std::binary_semaphore dropping{0};
    std::thread dropper([&] {
        dropping.release();
        j::drop_callback(slow_id);
        dropped = true;
    });
    // the 20 ms count from the dropper's start: a wasm32 thread takes longer than that to start
    dropping.acquire();
    jage::platform::sleep_ns(20000000);
    JAGE_CHECK(!dropped.load());
    finish.release();
    dropper.join();
    JAGE_CHECK(gate.done.load() && dropped.load());
    java.join();
    for (j::Handle x : {l, l2, l3, fire_class}) j::release(x);
    JAGE_CHECK(j::stats().live == 0 && w.java.locals == 0 && j::stats().callbacks == 0);
}

JAGE_TEST(java, the_frame_queue_is_bounded) {
    World w;
    Seen seen;
    std::uint64_t id = 0;
    JAGE_CHECK(j::make_callback(&record_call, &seen, j::Delivery::Frame, id) == Status::Ok);
    const j::Handle l = listener(id), fire_class = w.cls("com.example.Fire"), act = w.activity();
    j::Result r;
    const Value args[] = {Value::object(l), Value::object(act)};
    // each call records one invocation that holds a handle of its object argument
    for (std::uint32_t i = 0; i < j::kMaxQueuedCalls + 10; ++i) (void)named(fire_class, "every", args, Type::Void, r);
    JAGE_CHECK(j::stats().callback_drops == 10 && j::stats().live == 3 + j::kMaxQueuedCalls);
    JAGE_CHECK(j::deliver_callbacks() == j::kMaxQueuedCalls && seen.calls.size() == j::kMaxQueuedCalls && j::stats().live == 3);
    j::drop_callback(id);
    for (j::Handle x : {l, fire_class, act}) j::release(x);
    JAGE_CHECK(j::stats().live == 0 && w.java.locals == 0);
}

JAGE_TEST(java, callbacks_need_the_registered_shell) {
    const auto none = [](const j::Invocation&, Value&, void*) {};
    std::uint64_t id = 7;
    JAGE_CHECK(j::make_callback(none, nullptr, j::Delivery::Frame, id) == Status::NotAvailable && id == 0);
    j::Handle h = 1;
    const std::string_view names[] = {"java.lang.Runnable"};
    JAGE_CHECK(j::implement(1, names, h) == Status::NotAvailable && h == 0);
    JAGE_CHECK(j::deliver_callbacks() == 0);
    j::drop_callback(12345);
    World w;
    w.java.callbacks = false;
    JAGE_CHECK(j::make_callback(none, nullptr, j::Delivery::Frame, id) == Status::NotAvailable && j::last_error().message.find("JageCallback") != std::string::npos);
    w.java.callbacks = true;
    JAGE_CHECK(j::make_callback(nullptr, nullptr, j::Delivery::Frame, id) == Status::BadArgument);
    JAGE_CHECK(j::make_callback(none, nullptr, j::Delivery::Frame, id) == Status::Ok);
    // a frame without calls costs one atomic read and allocates nothing
    jage::platform::alloc_hook::count = 0;
    jage::platform::alloc_hook::watch = true;
    std::size_t ran = 0;
    for (int i = 0; i < 10000; ++i) ran += j::deliver_callbacks();
    jage::platform::alloc_hook::watch = false;
    JAGE_CHECK(ran == 0);
    if (counts_allocations()) JAGE_CHECK(jage::platform::alloc_hook::count == 0);
    j::drop_callback(id);
}

JAGE_TEST(java, the_device_report_calls_back_through_a_frame_and_the_ui_thread) {
    World w;
    const j::Report report = j::device_report([](void (*fn)(void*), void* context) { std::thread(fn, context).join(); });
    const auto line = std::find_if(report.lines.begin(), report.lines.end(), [](const std::string& l) { return l.starts_with("java: callback "); });
    JAGE_CHECK(line != report.lines.end() && *line == "java: callback frame ok run(), immediate ok on the UI thread");
    if (line != report.lines.end()) std::printf("    %s\n", line->c_str());
    JAGE_CHECK(j::stats().callbacks == 0 && j::stats().live == 0);
}

namespace {
fake::Fake* g_glue = nullptr;
void glue_wait(double) { g_glue->pump_ui(); }
void glue_wake() noexcept {}
}  // namespace

// Android's activity thread stands in onNativeWindowCreated until android_main reads the command: the report's wait must pump.
JAGE_TEST(java, the_device_report_pumps_while_the_ui_thread_waits_for_the_main_thread) {
    World w;
    w.java.ui_waits_for_pump = true;
    g_glue = &w.java;
    jage::platform::backend::set_native_wait(&glue_wait, &glue_wake);
    const std::int64_t start = jage::platform::monotonic_ns();
    const j::Report report = j::device_report([](void (*fn)(void*), void* context) { std::thread(fn, context).join(); });
    const double seconds = static_cast<double>(jage::platform::monotonic_ns() - start) / 1e9;
    jage::platform::backend::set_native_wait(nullptr, nullptr);
    const auto line = std::find_if(report.lines.begin(), report.lines.end(), [](const std::string& l) { return l.starts_with("java: callback "); });
    JAGE_CHECK(line != report.lines.end() && *line == "java: callback frame ok run(), immediate ok on the UI thread");
    if (line != report.lines.end()) std::printf("    %s (report %.2f s)\n", line->c_str(), seconds);
}
