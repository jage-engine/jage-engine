// The device report of the Java calls: framework classes only, each check one line (manual 26, "The Java report").
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "java_backend.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/java_report.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform::java {
namespace {

constexpr std::string_view kUmlautClef = "\xC3\xA4\xF0\x9D\x84\x9E";  // U+00E4 U+1D11E: one BMP and one supplementary character

std::string failure(std::string_view what) {
    const Error& e = last_error();
    std::string line = "java: " + std::string(what) + " FAILED " + std::string(status_name(e.status)) + ": ";
    if (!e.exception_class.empty()) line += e.exception_class + ": ";
    return line + e.message;
}

// A static call resolved by its arguments; the result as text (strings) or decimal (integers).
struct Caller {
    bool ok = true;
    std::string failed;

    Handle cls(std::string_view name) {
        Handle h = 0;
        if (ok && find_class(name, h) != Status::Ok) note("class " + std::string(name));
        return h;
    }
    void note(const std::string& what) {
        if (!ok) return;
        ok = false;
        failed = failure(what);
    }
    std::string text(Handle on, MemberKind kind, std::string_view name, std::span<const Value> args) {
        if (!ok) return {};
        Member m = 0;
        Result r;
        if (resolve_member(on, kind, name, args, Type::String, false, m) != Status::Ok || call(m, kind == MemberKind::Method ? on : 0, args, r) != Status::Ok) {
            note(std::string(name));
            return {};
        }
        return r.as_utf8();
    }
};

std::string number(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.0f", v);
    return b;
}

struct WorkerCheck {
    Handle shared = 0;
    bool ok = false;
    std::uint32_t attached = 0;
};

void on_worker(void* context) {
    auto& w = *static_cast<WorkerCheck*>(context);
    Handle math = 0;
    Member abs = 0;
    Result r;
    const Value arg = Value::int_(-5);
    Handle cls = 0;
    w.ok = find_class("java.lang.Math", math) == Status::Ok && find_member(math, MemberKind::StaticMethod, "abs", "(I)I", abs) == Status::Ok &&
           call(abs, 0, {&arg, 1}, r) == Status::Ok && r.as_integer() == 5 && class_of(w.shared, cls) == Status::Ok;
    w.attached = stats().attached_threads;
    release(cls);
    release(math);
}


// What the report's callbacks saw (section "Java callbacks" of manual 04); static, so a call that ran late writes nowhere it should not.
struct CallbackCheck {
    std::mutex mutex;
    std::condition_variable done;
    std::string frame;            // the Frame handler's calls, as "name(arguments)"
    std::string immediate;        // the Immediate listener's answer line
    bool ui_ran = false;
    bool ui_elsewhere = false;    // the Runnable ran on a thread that is not the report's
    std::thread::id report_thread;
    Handle smoke = 0;             // JavaSmoke when the APK carries it
    Handle smoke_listener = 0;    // an Immediate JavaSmoke.Listener
};
CallbackCheck g_callback_check;

std::string utf8_of(std::u16string_view s) {
    Result r;
    r.value = Value::string(s);
    return r.as_utf8();
}

std::string argument_text(const Value& v) {
    Result r;
    r.value = v;
    if (v.is_null()) return "null";
    if (v.element() == Type::String && !v.is_array()) return r.as_utf8();
    if (v.element() == Type::Object || v.is_array()) return "object";
    return std::to_string(r.as_integer());
}

void on_frame_call(const Invocation& call, Value&, void*) {
    CallbackCheck& c = g_callback_check;
    std::string line = utf8_of(call.method) + "(";
    for (std::size_t i = 0; i < call.args.size(); ++i) line += (i > 0 ? ", " : "") + argument_text(call.args[i]);
    std::lock_guard lock(c.mutex);
    c.frame += (c.frame.empty() ? "" : " ") + line + ")";
}

void on_immediate_call(const Invocation& call, Value& result, void*) {
    if (utf8_of(call.method) == "answer" && !call.args.empty()) result = Value::int_(static_cast<std::int32_t>(call.args[0].bits) * 2);
}

// The Runnable on the UI thread: JavaSmoke.fire on an Immediate listener when the APK carries it.
void on_ui_run(const Invocation&, Value&, void*) {
    CallbackCheck& c = g_callback_check;
    std::string answer;
    if (c.smoke != 0) {
        const Value args[] = {Value::object(c.smoke_listener), Value::int_(42)};
        Member fire = 0;
        Result r;
        answer = resolve_member(c.smoke, MemberKind::StaticMethod, "fire", args, Type::Int, false, fire) == Status::Ok && call(fire, 0, args, r) == Status::Ok
                     ? "answer(21) = " + std::to_string(r.as_integer())
                     : "answer FAILED " + std::string(status_name(last_error().status));
    }
    std::lock_guard lock(c.mutex);
    c.immediate = answer;
    c.ui_ran = true;
    c.ui_elsewhere = std::this_thread::get_id() != c.report_thread;
    c.done.notify_all();
}

// The callback line: a Frame call recorded on Java's thread and run by deliver_callbacks, an Immediate one on the UI thread.
std::string callback_line(bool& ok) {
    ok = false;
    CallbackCheck& c = g_callback_check;
    {
        std::lock_guard lock(c.mutex);
        c.frame.clear();
        c.immediate.clear();
        c.ui_ran = c.ui_elsewhere = false;
        c.report_thread = std::this_thread::get_id();
    }
    std::uint64_t frame = 0, immediate = 0, ui = 0;
    if (make_callback(&on_frame_call, nullptr, Delivery::Frame, frame) != Status::Ok) return failure("callback");
    (void)make_callback(&on_immediate_call, nullptr, Delivery::Immediate, immediate);
    (void)make_callback(&on_ui_run, nullptr, Delivery::Immediate, ui);
    Handle smoke = 0, frame_listener = 0, run = 0, act = 0, act_class = 0, smoke_listener = 0;
    const bool has_smoke = find_class("com.silentfuture.testgame.JavaSmoke$Listener", smoke) == Status::Ok;
    release(smoke);
    smoke = 0;
    const std::string_view listener_name[] = {"com.silentfuture.testgame.JavaSmoke$Listener"}, runnable[] = {"java.lang.Runnable"};
    bool made = has_smoke ? implement(frame, listener_name, frame_listener) == Status::Ok && implement(immediate, listener_name, smoke_listener) == Status::Ok &&
                                find_class("com.silentfuture.testgame.JavaSmoke", smoke) == Status::Ok
                          : implement(frame, runnable, frame_listener) == Status::Ok;
    made = made && implement(ui, runnable, run) == Status::Ok && activity(act) == Status::Ok && class_of(act, act_class) == Status::Ok;
    std::string line = made ? std::string() : failure("callback");
    Result r;
    // Frame: recorded while Java calls, run here by deliver_callbacks as poll_events does each frame
    if (made) {
        const Value fire_args[] = {Value::object(frame_listener), Value::int_(42)};
        Member m = 0;
        Handle runnable_class = 0;
        const bool called = has_smoke ? resolve_member(smoke, MemberKind::StaticMethod, "fire", fire_args, Type::Int, false, m) == Status::Ok && call(m, 0, fire_args, r) == Status::Ok
                                      : find_class("java.lang.Runnable", runnable_class) == Status::Ok && find_member(runnable_class, MemberKind::Method, "run", "()V", m) == Status::Ok &&
                                            call(m, frame_listener, {}, r) == Status::Ok;
        release(runnable_class);
        const std::size_t ran = deliver_callbacks();
        std::lock_guard lock(c.mutex);
        const std::string want = has_smoke ? "onValue(42, " + std::string(kUmlautClef) + ") answer(21)" : "run()";
        line = called && ran == (has_smoke ? 2u : 1u) && c.frame == want ? "java: callback frame ok " + c.frame : "java: callback FAILED frame " + c.frame;
    }
    // Immediate: Activity.runOnUiThread with a Runnable whose handler runs on the UI thread and there calls JavaSmoke.fire
    if (made && line.starts_with("java: callback frame ok")) {
        {
            std::lock_guard lock(c.mutex);
            c.smoke = smoke;
            c.smoke_listener = smoke_listener;
        }
        const Value task = Value::object(run);
        Member on_ui = 0;
        const bool posted = resolve_member(act_class, MemberKind::Method, "runOnUiThread", {&task, 1}, Type::Void, false, on_ui) == Status::Ok &&
                            call(on_ui, act, {&task, 1}, r) == Status::Ok;
        // Android's activity thread may stand in a lifecycle call until this thread reads the glue's command: wait pumping
        const std::int64_t give_up = monotonic_ns() + 5'000'000'000;
        std::unique_lock lock(c.mutex);
        bool ran = false;
        while (posted && !(ran = c.ui_ran) && monotonic_ns() < give_up) {
            lock.unlock();
            wait_events(0.01);
            lock.lock();
            (void)c.done.wait_for(lock, std::chrono::milliseconds(1), [&] { return c.ui_ran; });
        }
        const bool answered = !has_smoke || c.immediate == "answer(21) = 42";
        if (ran && c.ui_elsewhere && answered) {
            ok = true;
            line += ", immediate ok " + (has_smoke ? c.immediate + " " : std::string()) + "on the UI thread";
        } else {
            line = "java: callback FAILED immediate " + std::string(!posted ? "runOnUiThread not called" : !ran ? "did not run within 5 s" : !c.ui_elsewhere ? "ran on the report's thread" : c.immediate);
        }
    }
    // dropped first: a Runnable that runs after the wait starts no handler
    for (std::uint64_t id : {frame, immediate, ui}) drop_callback(id);
    {
        std::lock_guard lock(c.mutex);
        c.smoke = c.smoke_listener = 0;
    }
    for (Handle h : {smoke, frame_listener, run, act, act_class, smoke_listener}) release(h);
    return line;
}

std::string number_text(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%g", v);
    return b;
}

// A call by name whose result is kept; false notes the failure.
bool call_named_into(Caller& c, Handle on, MemberKind kind, std::string_view name, std::span<const Value> args, Type type, bool array, Result& r) {
    if (!c.ok) return false;
    Member m = 0;
    Handle cls = 0;  // an instance method resolves against the object's class
    const bool instance = kind == MemberKind::Method || kind == MemberKind::Field;
    const bool ok = (!instance || class_of(on, cls) == Status::Ok) && resolve_member(instance ? cls : on, kind, name, args, type, array, m) == Status::Ok &&
                    call(m, instance ? on : 0, args, r) == Status::Ok;
    release(cls);
    if (!ok) c.note(std::string(name));
    return ok;
}

std::string results_line(Caller& c, Handle string) {
    Handle boolean = c.cls("java.lang.Boolean"), byte_ = c.cls("java.lang.Byte"), short_ = c.cls("java.lang.Short"), long_ = c.cls("java.lang.Long");
    Handle float_ = c.cls("java.lang.Float"), double_ = c.cls("java.lang.Double");
    std::string line = "java: results ok";
    Result r;
    Handle hello = 0;
    const Value hello_text = Value::string(std::string_view("hello"));
    Member ctor = 0;
    if (c.ok && (find_member(string, MemberKind::Constructor, {}, "(Ljava/lang/String;)V", ctor) != Status::Ok || call(ctor, 0, {&hello_text, 1}, r) != Status::Ok)) c.note("new String");
    hello = c.ok ? r.as_object() : 0;
    struct Parse {
        Handle cls;
        const char* name;
        const char* text;
        Type type;
    };
    const Parse parses[] = {{boolean, "parseBoolean", "true", Type::Boolean}, {byte_, "parseByte", "-7", Type::Byte}, {short_, "parseShort", "-300", Type::Short},
                            {long_, "parseLong", "5000000000", Type::Long}, {float_, "parseFloat", "1.5", Type::Float}, {double_, "parseDouble", "2.25", Type::Double}};
    for (const Parse& p : parses) {
        const Value arg = Value::string(std::string_view(p.text));
        if (!call_named_into(c, p.cls, MemberKind::StaticMethod, p.name, {&arg, 1}, p.type, false, r)) break;
        if (p.type == Type::Boolean) line += r.as_bool() ? " true" : " false";
        else if (p.type == Type::Float || p.type == Type::Double) line += " " + number_text(r.as_real());
        else line += " " + std::to_string(r.as_integer());
    }
    const Value one = Value::int_(1);
    if (call_named_into(c, hello, MemberKind::Method, "charAt", {&one, 1}, Type::Char, false, r)) {
        line += " " + std::string(1, static_cast<char>(r.as_integer()));
    }
    if (call_named_into(c, hello, MemberKind::Method, "length", {}, Type::Int, false, r)) line += " " + std::to_string(r.as_integer());
    for (Handle h : {boolean, byte_, short_, long_, float_, double_, hello}) release(h);
    return c.ok ? line : c.failed;
}

template <class T> std::string list_text(std::span<const T> items) {
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ", ";
        if constexpr (std::is_same_v<T, bool>) out += items[i] ? "true" : "false";
        else if constexpr (std::is_same_v<T, char16_t>) out += static_cast<char>(items[i]);
        else if constexpr (std::is_floating_point_v<T>) out += number_text(static_cast<double>(items[i]));
        else out += std::to_string(items[i]);
    }
    return out + "]";
}

std::string array_results_line(Caller& c, Handle arrays, Handle point_class) {
    std::string line = "java: array results ok";
    Result r;
    const Value two = Value::int_(2);
    auto copy = [&](const Value& source, Type type) -> bool {
        const Value args[] = {source, two};
        return call_named_into(c, arrays, MemberKind::StaticMethod, "copyOf", args, type, true, r);
    };
    const bool zs[] = {true, false};
    const std::int8_t bs[] = {1, -2};
    const char16_t cs[] = {u'x', u'y'};
    const std::int16_t ss[] = {3, -4};
    const std::int32_t is[] = {5, 6};
    const std::int64_t js[] = {7, 8};
    const float fs[] = {1.5f, 2.5f};
    const double ds[] = {0.25, 0.5};
    if (copy(Value::array<bool>(zs), Type::Boolean)) line += " " + list_text(r.elements<bool>());
    if (copy(Value::array<std::int8_t>(bs), Type::Byte)) line += " " + list_text(r.elements<std::int8_t>());
    if (copy(Value::array<char16_t>(cs), Type::Char)) line += " " + list_text(r.elements<char16_t>());
    if (copy(Value::array<std::int16_t>(ss), Type::Short)) line += " " + list_text(r.elements<std::int16_t>());
    if (copy(Value::array<std::int32_t>(is), Type::Int)) line += " " + list_text(r.elements<std::int32_t>());
    if (copy(Value::array<std::int64_t>(js), Type::Long)) line += " " + list_text(r.elements<std::int64_t>());
    if (copy(Value::array<float>(fs), Type::Float)) line += " " + list_text(r.elements<float>());
    if (copy(Value::array<double>(ds), Type::Double)) line += " " + list_text(r.elements<double>());
    // strings out of a String method, objects out of copyOf(Object[], int)
    const Value letters = Value::string(std::string_view("a,b"));
    Handle strings = c.cls("java.lang.String");
    Handle csv = 0;
    Member ctor = 0, split = 0;
    const Value comma = Value::string(std::string_view(","));
    if (c.ok && find_member(strings, MemberKind::Constructor, {}, "(Ljava/lang/String;)V", ctor) == Status::Ok && call(ctor, 0, {&letters, 1}, r) == Status::Ok) csv = r.as_object();
    if (c.ok && csv != 0 && find_member(strings, MemberKind::Method, "split", "(Ljava/lang/String;)[Ljava/lang/String;", split) == Status::Ok &&
        call(split, csv, {&comma, 1}, r) == Status::Ok && r.size() == 2)
        line += " [" + Result{Value::string(r.string_at(0))}.as_utf8() + ", " + Result{Value::string(r.string_at(1))}.as_utf8() + "]";
    else c.note("split");
    Handle a = 0, b = 0;
    Member point_ctor = 0;
    const Value xy[] = {Value::int_(1), Value::int_(2)};
    if (c.ok && resolve_member(point_class, MemberKind::Constructor, {}, xy, Type::Void, false, point_ctor) == Status::Ok && call(point_ctor, 0, xy, r) == Status::Ok) a = r.as_object();
    if (c.ok && call(point_ctor, 0, xy, r) == Status::Ok) b = r.as_object();
    const Handle points[] = {a, b};
    if (c.ok && copy(Value::array<Handle>(points), Type::Object)) {
        bool all = r.size() == 2;
        for (Handle h : r.elements<Handle>()) {
            all &= instance_of(h, point_class);
            release(h);
        }
        if (all) line += " objects 2 Point";
        else c.note("Arrays.copyOf of Points");
    }
    for (Handle h : {a, b, csv, strings}) release(h);
    return c.ok ? line : c.failed;
}

std::string fields_line(Caller& c) {
    Handle pointf = c.cls("android.graphics.PointF"), build = c.cls("android.os.Build");
    Result r, before, after, time;
    Member ctor = 0, x = 0, t = 0;
    const Value xy[] = {Value::float_(1.5f), Value::float_(3.0f)};
    const Value v = Value::float_(2.5f);
    std::string line;
    if (c.ok && (resolve_member(pointf, MemberKind::Constructor, {}, xy, Type::Void, false, ctor) != Status::Ok || call(ctor, 0, xy, r) != Status::Ok)) c.note("new PointF");
    const Handle p = c.ok ? r.as_object() : 0;
    if (c.ok && (find_member(pointf, MemberKind::Field, "x", "F", x) != Status::Ok || get(x, p, before) != Status::Ok || set(x, p, v) != Status::Ok || get(x, p, after) != Status::Ok))
        c.note("PointF.x");
    if (c.ok && (resolve_member(build, MemberKind::StaticField, "TIME", {}, Type::Long, false, t) != Status::Ok || get(t, 0, time) != Status::Ok)) c.note("Build.TIME");
    if (c.ok) line = "java: fields ok PointF.x " + number_text(before.as_real()) + " then " + number_text(after.as_real()) + ", Build.TIME above 0 " + (time.as_integer() > 0 ? "true" : "false");
    for (Handle h : {p, pointf, build}) release(h);
    return c.ok ? line : c.failed;
}

std::string null_line(Caller& c, Handle string) {
    Handle system = c.cls("java.lang.System");
    Result in, out;
    Member value_of = 0;
    const Value null_object = Value::null(Type::Object), missing = Value::string(std::string_view("jage.no.such.property"));
    if (c.ok && (find_member(string, MemberKind::StaticMethod, "valueOf", "(Ljava/lang/Object;)Ljava/lang/String;", value_of) != Status::Ok || call(value_of, 0, {&null_object, 1}, in) != Status::Ok))
        c.note("String.valueOf(null)");
    (void)call_named_into(c, system, MemberKind::StaticMethod, "getProperty", {&missing, 1}, Type::String, false, out);
    release(system);
    if (c.ok && !out.is_null()) c.note("System.getProperty of a missing key");
    return c.ok ? "java: null ok in \"" + in.as_utf8() + "\", out null" : c.failed;
}
bool positive_number(std::string_view text, double& out) {
    if (text.empty() || text.size() > 12 || text.find_first_not_of("0123456789.") != std::string_view::npos) return false;
    return core::json::read_number(text, out) && out > 0;
}

// a miss with one decimal, so 150.4 over 150 does not read as 150 over 150
void bound_check(std::vector<std::string>& failures, std::string_view what, double measured, double bound) {
    if (bound < 0 || measured <= bound) return;
    char b[32];
    std::snprintf(b, sizeof b, "%.1f", measured);
    failures.push_back("java: cost FAILED " + std::string(what) + " " + b + " over " + number_text(bound));
}

}  // namespace

bool add_cost_bounds(std::string_view text, CostBounds& out, std::string& error) {
    CostBounds b = out;
    bool seen[3] = {false, false, false};
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t comma = text.find(',', at);
        const std::string_view item = text.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at);
        const std::size_t eq = item.find('=');
        const std::string_view key = item.substr(0, eq), value = eq == std::string_view::npos ? std::string_view() : item.substr(eq + 1);
        const int index = key == "member" ? 0 : key == "named" ? 1 : key == "resolution" ? 2 : -1;
        double v = 0;
        if (index < 0) {
            error = "--java-bounds takes member=<ns>,named=<ns>,resolution=<us>, not '" + std::string(item) + "'";
            return false;
        }
        if (seen[index] || !positive_number(value, v)) {
            error = "--java-bounds names " + std::string(key) + (seen[index] ? " twice" : " without a number above 0");
            return false;
        }
        seen[index] = true;
        (index == 0 ? b.member_ns : index == 1 ? b.named_ns : b.resolution_us) = v;
        if (comma == std::string_view::npos) break;
        at = comma + 1;
    }
    out = b;
    return true;
}

std::vector<std::string> cost_lines(const Costs& c, const CostBounds& given, bool development, bool& missed) {
    const CostBounds bounds = development ? CostBounds{} : given;
    std::vector<std::string> out;
    std::string line = "java: cost raw " + number(c.raw) + " ns, member " + number(c.member) + " ns, named " + number(c.named) + " ns, receiver raw " +
                       number(c.receiver_raw) + " ns, receiver " + number(c.receiver) + " ns, constructed raw " + number(c.constructed_raw) + " ns, constructed " +
                       number(c.constructed) + " ns, string " + number(c.string) + " ns, first resolution " + number(c.first_resolution_us) + " us";
    std::vector<std::string> failures;
    if (c.member < 0 || c.raw < 0 || c.named < 0 || c.receiver < 0 || c.receiver_raw < 0 || c.constructed < 0 || c.constructed_raw < 0 || c.first_resolution_us < 0)
        failures.push_back("java: cost FAILED not measured");
    if (!development) bound_check(failures, "member total", c.member, kMemberCeilingNs);
    bound_check(failures, "member", c.member - c.raw, bounds.member_ns);
    bound_check(failures, "receiver", c.receiver - c.receiver_raw, bounds.member_ns);
    bound_check(failures, "constructed", c.constructed - c.constructed_raw, bounds.member_ns);
    bound_check(failures, "named", c.named - c.member, bounds.named_ns);
    bound_check(failures, "resolution", c.first_resolution_us, bounds.resolution_us);
    const bool any = bounds.member_ns >= 0 || bounds.named_ns >= 0 || bounds.resolution_us >= 0;
    if (failures.empty()) {
        if (development) line += ", unchecked: development build";
        else if (!any) line += ", unchecked but for member under " + number(kMemberCeilingNs);
        else {
            line += ", within";
            if (bounds.member_ns >= 0) line += " member " + number(bounds.member_ns);
            if (bounds.named_ns >= 0) line += " named " + number(bounds.named_ns);
            if (bounds.resolution_us >= 0) line += " resolution " + number(bounds.resolution_us);
        }
    }
    missed = !failures.empty();
    out.push_back(std::move(line));
    for (std::string& f : failures) out.push_back(std::move(f));
    return out;
}

std::string availability_line() {
    if (available()) return "java: available";
    if (detail::backend() == nullptr) return "java: not available (no Java VM on " + std::string(platform_name(adapter().platform)) + ")";
    return "java: not available (no activity)";
}

namespace detail {

// The cost lines of the report: by member, by name, on the activity (a subclass receiver), on a constructed object, a string, a first
// resolution, each against its hand-written JNI reference; a miss fails the report.
void cost_report(const ReportOptions& options, Report& report) noexcept {
    constexpr std::uint32_t kCalls = 100000;
    Handle math = 0, act = 0, act_class = 0, activity_class = 0, point_class = 0, point = 0, strings = 0, base = 0;
    Member abs = 0, concat = 0, ctor = 0, service = 0, hash = 0, point_ctor = 0, point_hash = 0;
    Result r;
    Value arg = Value::int_(-5);
    Costs costs;
    const auto time = [](auto&& body, std::uint32_t calls) {
        const std::int64_t t0 = monotonic_ns();
        for (std::uint32_t k = 0; k < calls; ++k) body(k);
        return static_cast<double>(monotonic_ns() - t0) / calls;
    };
    const bool ready = find_class("java.lang.Math", math) == Status::Ok && find_member(math, MemberKind::StaticMethod, "abs", "(I)I", abs) == Status::Ok;
    if (ready) {
        costs.raw = reference_call_ns(0, kCalls);
        costs.member = time([&](std::uint32_t k) {
            arg.bits = static_cast<std::uint64_t>(-static_cast<std::int64_t>(k & 0xFFFF));
            (void)call(abs, 0, {&arg, 1}, r);
        }, kCalls);
        costs.named = time([&](std::uint32_t) {
            Member m = 0;
            (void)resolve_member(math, MemberKind::StaticMethod, "abs", {&arg, 1}, Type::Int, false, m);
            (void)call(m, 0, {&arg, 1}, r);
        }, kCalls);
    }
    // Activity.hashCode on the activity, whose class is the shell's subclass
    if (activity(act) == Status::Ok && find_class("android.app.Activity", activity_class) == Status::Ok &&
        find_member(activity_class, MemberKind::Method, "hashCode", "()I", hash) == Status::Ok && call(hash, act, {}, r) == Status::Ok) {
        costs.receiver_raw = reference_call_ns(act, kCalls);
        costs.receiver = time([&](std::uint32_t) { (void)call(hash, act, {}, r); }, kCalls);
    }
    // Point.hashCode on a new Point: a member of the receiver's own class on a constructed object, the form of a call every frame
    const Value xy[] = {Value::int_(3), Value::int_(4)};
    if (find_class("android.graphics.Point", point_class) == Status::Ok && find_member(point_class, MemberKind::Constructor, {}, "(II)V", point_ctor) == Status::Ok &&
        call(point_ctor, 0, xy, r) == Status::Ok && (point = r.as_object()) != 0 && find_member(point_class, MemberKind::Method, "hashCode", "()I", point_hash) == Status::Ok &&
        call(point_hash, point, {}, r) == Status::Ok) {
        costs.constructed_raw = reference_call_ns(point, kCalls);
        costs.constructed = time([&](std::uint32_t) { (void)call(point_hash, point, {}, r); }, kCalls);
    }
    const Value twenty = Value::string(std::string_view("abcdefghijklmnopqrst"));
    Result made;
    if (find_class("java.lang.String", strings) == Status::Ok && find_member(strings, MemberKind::Constructor, {}, "(Ljava/lang/String;)V", ctor) == Status::Ok &&
        call(ctor, 0, {&twenty, 1}, made) == Status::Ok && (base = made.as_object()) != 0 &&
        find_member(strings, MemberKind::Method, "concat", "(Ljava/lang/String;)Ljava/lang/String;", concat) == Status::Ok)
        costs.string = time([&](std::uint32_t) { (void)call(concat, base, {&twenty, 1}, r); }, 10000);
    const Value name = Value::string(std::string_view("window"));
    if (act != 0 && class_of(act, act_class) == Status::Ok) {
        const std::int64_t t0 = monotonic_ns();
        if (resolve_member(act_class, MemberKind::Method, "getSystemService", {&name, 1}, Type::Object, false, service) == Status::Ok)
            costs.first_resolution_us = static_cast<double>(monotonic_ns() - t0) / 1000.0;
    }
    bool missed = false;
    for (std::string& line : cost_lines(costs, options.bounds, options.development, missed)) report.lines.push_back(std::move(line));
    report.failed |= missed;
    if (options.cost_parts) {
        double parts[4];
        const bool measured = ready && cost_parts_ns(abs, 0, {&arg, 1}, kCalls, parts);
        report.failed |= !measured;
        report.lines.push_back(measured ? "java: cost parts of member, cut after attach " + number(parts[0]) + " ns, pin " + number(parts[1]) + " ns, arguments " +
                                              number(parts[2]) + " ns, invoke " + number(parts[3]) + " ns, whole " + number(costs.member) + " ns"
                                        : failure("cost parts"));
    }
    for (Handle h : {base, strings, point, point_class, act_class, activity_class, act, math}) release(h);
}

}  // namespace detail

Report device_report(Elsewhere elsewhere, const ReportOptions& options) {
    Report report;
    std::vector<std::string>& out = report.lines;
    const CostBounds& given = options.bounds;
    if (options.development && (given.member_ns >= 0 || given.named_ns >= 0 || given.resolution_us >= 0)) {
        out = {"java: bounds are not checked in a development build", "java report FAILED"};
        report.failed = report.refused = true;
        return report;
    }
    if (!available()) {
        out.push_back(availability_line());
        out.push_back("java report end");
        return report;
    }
    // every line is a check: a line that does not hold fails the report
    const auto add = [&report](bool ok, std::string line) {
        report.failed |= !ok;
        report.lines.push_back(std::move(line));
    };
    Caller c;
    // static fields of a framework class and of a nested class
    {
        Handle build = c.cls("android.os.Build"), version = c.cls("android.os.Build$VERSION");
        Result model, sdk;
        Member m = 0, s = 0;
        if (c.ok && (find_member(build, MemberKind::StaticField, "MODEL", "Ljava/lang/String;", m) != Status::Ok || get(m, 0, model) != Status::Ok)) c.note("Build.MODEL");
        if (c.ok && (resolve_member(version, MemberKind::StaticField, "SDK_INT", {}, Type::Int, false, s) != Status::Ok || get(s, 0, sdk) != Status::Ok)) c.note("Build.VERSION.SDK_INT");
        add(c.ok, c.ok ? "java: available, model " + model.as_utf8() + ", sdk " + std::to_string(sdk.as_integer()) : c.failed);
        release(build);
        release(version);
    }
    // one call per argument type, through the app's class loader
    {
        c = Caller{};
        Handle string = c.cls("java.lang.String"), byte_ = c.cls("java.lang.Byte"), short_ = c.cls("java.lang.Short"), arrays = c.cls("java.util.Arrays");
        Handle point_class = c.cls("android.graphics.Point");
        std::string line = "java: types ok ";
        const Value z = Value::boolean(true), b = Value::byte(-7), ch = Value::character(u'ä'), s = Value::short_(-300), i = Value::int_(70000);
        const Value j = Value::long_(5000000000LL), f = Value::float_(1.5f), d = Value::double_(2.25), text = Value::string(kUmlautClef);
        const std::int32_t ints[] = {1, 2, 3};
        const Value letters[] = {Value::string(std::string_view("a")), Value::string(std::string_view("b"))};
        const Value int_array = Value::array<std::int32_t>(ints), string_array = Value::strings(letters);
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&z, 1}) + ",";
        line += c.text(byte_, MemberKind::StaticMethod, "toString", {&b, 1}) + ",";
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&ch, 1}) + ",";
        line += c.text(short_, MemberKind::StaticMethod, "toString", {&s, 1}) + ",";
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&i, 1}) + ",";
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&j, 1}) + ",";
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&f, 1}) + ",";
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&d, 1}) + ",";
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&text, 1}) + ",";
        line += c.text(arrays, MemberKind::StaticMethod, "toString", {&int_array, 1}) + ",";
        line += c.text(arrays, MemberKind::StaticMethod, "toString", {&string_array, 1}) + ",";
        Handle point = 0;
        if (c.ok) {
            Member ctor = 0;
            Result r;
            const Value xy[] = {Value::int_(3), Value::int_(4)};
            if (resolve_member(point_class, MemberKind::Constructor, {}, xy, Type::Void, false, ctor) != Status::Ok || call(ctor, 0, xy, r) != Status::Ok) c.note("new Point");
            point = r.as_object();
        }
        const Value pv = Value::object(point);
        line += c.text(string, MemberKind::StaticMethod, "valueOf", {&pv, 1});
        add(c.ok, c.ok ? line : c.failed);
        // the test game's own class when its APK carries it (manual 28, "A project's own Java"): the same values in one call
        if (Handle smoke = 0; c.ok && find_class("com.silentfuture.testgame.JavaSmoke", smoke) == Status::Ok) {
            const Value every[] = {z, b, ch, s, i, j, f, d, text, int_array, string_array, pv};
            const std::string all = c.text(smoke, MemberKind::StaticMethod, "all", every);
            add(c.ok, c.ok ? "java: project types ok " + all : c.failed);
            release(smoke);
        }
        // every primitive array as an argument
        c = Caller{};
        const bool zs[] = {true, false};
        const std::int8_t bs[] = {1, -2};
        const char16_t cs[] = {u'x', u'y'};
        const std::int16_t ss[] = {3, -4};
        const std::int64_t js[] = {7, 8};
        const float fs[] = {1.5f, 2.5f};
        const double ds[] = {0.25, 0.5};
        const std::int32_t is[] = {5, 6};
        const Value lists[] = {Value::array<bool>(zs), Value::array<std::int8_t>(bs), Value::array<char16_t>(cs), Value::array<std::int16_t>(ss),
                               Value::array<std::int32_t>(is), Value::array<std::int64_t>(js), Value::array<float>(fs), Value::array<double>(ds)};
        std::string arrays_line = "java: array arguments ok";
        for (const Value& v : lists) arrays_line += " " + c.text(arrays, MemberKind::StaticMethod, "toString", {&v, 1});
        add(c.ok, c.ok ? arrays_line : c.failed);
        // every primitive result, static and instance
        c = Caller{};
        {
            std::string checked = results_line(c, string);
            add(c.ok, std::move(checked));
        }
        // array results by content, an object array
        c = Caller{};
        {
            std::string checked = array_results_line(c, arrays, point_class);
            add(c.ok, std::move(checked));
        }
        // fields of other types: a float instance field, a long static field
        c = Caller{};
        {
            std::string checked = fields_line(c);
            add(c.ok, std::move(checked));
        }
        // null into Java and out of it
        c = Caller{};
        {
            std::string checked = null_line(c, string);
            add(c.ok, std::move(checked));
        }
        // array results
        c = Caller{};
        std::string results = "java: arrays ok";
        if (c.ok) {
            Member bytes = 0, split = 0, chars = 0;
            Result r1, r2, r3;
            Handle abcd = 0, csv = 0, hello = 0;
            Member ctor = 0;
            const Value a = Value::string(std::string_view("abcd")), comma = Value::string(std::string_view("a,b,c")), h = Value::string(std::string_view("hello"));
            const Value utf8 = Value::string(std::string_view("UTF-8")), sep = Value::string(std::string_view(","));
            Result made;
            const bool ok = find_member(string, MemberKind::Constructor, {}, "(Ljava/lang/String;)V", ctor) == Status::Ok &&
                            call(ctor, 0, {&a, 1}, made) == Status::Ok && (abcd = made.as_object()) != 0 && call(ctor, 0, {&comma, 1}, made) == Status::Ok &&
                            (csv = made.as_object()) != 0 && call(ctor, 0, {&h, 1}, made) == Status::Ok && (hello = made.as_object()) != 0 &&
                            find_member(string, MemberKind::Method, "getBytes", "(Ljava/lang/String;)[B", bytes) == Status::Ok && call(bytes, abcd, {&utf8, 1}, r1) == Status::Ok &&
                            (results += " bytes " + std::to_string(r1.size()), true) &&
                            find_member(string, MemberKind::Method, "split", "(Ljava/lang/String;)[Ljava/lang/String;", split) == Status::Ok &&
                            call(split, csv, {&sep, 1}, r2) == Status::Ok && (results += ", split " + std::to_string(r2.size()), true) &&
                            find_member(string, MemberKind::Method, "toCharArray", "()[C", chars) == Status::Ok && call(chars, hello, {}, r3) == Status::Ok &&
                            (results += ", chars " + std::to_string(r3.size()), true);
            if (!ok) c.note("array results");
            release(abcd);
            release(csv);
            release(hello);
        }
        add(c.ok, c.ok ? results : c.failed);
        // a constructor's object, an instance field read and written
        c = Caller{};
        if (point != 0) {
            Member x = 0;
            Result before, after;
            const Value seven = Value::int_(7);
            if (resolve_member(point_class, MemberKind::Field, "x", {}, Type::Int, false, x) != Status::Ok || get(x, point, before) != Status::Ok ||
                set(x, point, seven) != Status::Ok || get(x, point, after) != Status::Ok)
                c.note("Point.x");
            add(c.ok, c.ok ? "java: object ok x " + std::to_string(before.as_integer()) + " then " + std::to_string(after.as_integer()) : c.failed);
        }
        release(point);
        // an exception as an error, and nothing pending after it
        {
            Handle integer = 0;
            Member parse = 0;
            Result r;
            const Value bad = Value::string(std::string_view("x")), good = Value::string(std::string_view("42"));
            std::string line2;
            bool then = false;
            if (find_class("java.lang.Integer", integer) == Status::Ok && find_member(integer, MemberKind::StaticMethod, "parseInt", "(Ljava/lang/String;)I", parse) == Status::Ok &&
                call(parse, 0, {&bad, 1}, r) == Status::Exception) {
                line2 = "java: exception " + last_error().exception_class + ": " + last_error().message;
                then = call(parse, 0, {&good, 1}, r) == Status::Ok && r.as_integer() == 42;
                line2 += then ? ", then ok" : ", then FAILED";
            } else {
                line2 = failure("exception");
            }
            add(then, std::move(line2));
            release(integer);
        }
        // the status of each failure
        {
            std::string line3 = "java:";
            Handle missing = 0, builder_class = 0, math = 0;
            Member m = 0;
            line3 += " errors " + std::string(status_name(find_class("io.jage.shell.NoSuchClass", missing)));
            (void)find_class("java.lang.Math", math);
            line3 += " " + std::string(status_name(resolve_member(math, MemberKind::StaticMethod, "noSuchMethod", {}, Type::Void, false, m)));
            Handle builder = 0;
            Member ctor = 0, append = 0;
            Result made;
            if (find_class("java.lang.StringBuilder", builder_class) == Status::Ok && find_member(builder_class, MemberKind::Constructor, {}, "()V", ctor) == Status::Ok &&
                call(ctor, 0, {}, made) == Status::Ok)
                builder = made.as_object();
            Handle runtime = 0;
            (void)class_of(builder, runtime);
            const Value null_arg = Value::null(Type::Object);
            line3 += " " + std::string(status_name(resolve_member(runtime, MemberKind::Method, "append", {&null_arg, 1}, Type::Object, false, append)));
            Member abs = 0;
            Result r;
            const Value five = Value::string(std::string_view("5"));
            line3 += " " + std::string(status_name(find_member(math, MemberKind::StaticMethod, "abs", "(I)I", abs) == Status::Ok ? call(abs, 0, {&five, 1}, r) : Status::Ok));
            add(line3 == "java: errors NoClass NoMember Ambiguous BadArgument", line3);
            release(runtime);
            release(builder);
            release(builder_class);
            release(math);
        }
        // a worker thread attaches and uses a handle made here
        {
            WorkerCheck w;
            (void)activity(w.shared);
            elsewhere(&on_worker, &w);
            const std::uint32_t after = stats().attached_threads;
            const bool worker = w.ok && after + 1 == w.attached;
            add(worker, worker ? "java: thread ok attached " + std::to_string(w.attached) + " then " + std::to_string(after) + ", handle shared"
                                                          : "java: thread FAILED attached " + std::to_string(w.attached) + " then " + std::to_string(after));
            release(w.shared);
        }
        // Java calling back (manual 04, "Java callbacks")
        {
            bool called_back = false;
            std::string callbacks = callback_line(called_back);
            add(called_back, std::move(callbacks));
        }
        // cost (section "Cost" of manual 04)
        detail::cost_report(options, report);
        release(string);
        release(byte_);
        release(short_);
        release(arrays);
        release(point_class);
    }
    const Stats s = stats();
    add(s.live == 0, "java: handles live " + std::to_string(s.live) + ", peak " + std::to_string(s.peak) + ", scratch " + std::to_string(s.scratch_bytes) + ", members " +
                  std::to_string(s.members) + ", exceptions " + std::to_string(s.exceptions));
    out.push_back(report.failed ? "java report FAILED" : "java report end");
    return report;
}

}  // namespace jage::platform::java
