#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

#include <atomic>
#include <cstdio>
#include <latch>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
struct Captured {
    int calls = 0;
    std::string last;
    jage::core::Severity severity{};
};
void capture(const jage::core::Diagnostic& d, void* user) {
    auto* c = static_cast<Captured*>(user);
    ++c->calls;
    c->last.assign(d.message);
    c->severity = d.severity;
}
}  // namespace

JAGE_TEST(diagnostics, host_sink_receives_every_message_and_counts_follow) {
    Captured c;
    jage::core::set_diagnostic_sink(&capture, &c);
    jage::core::emit(jage::core::Severity::Info, "core", "hello");
    jage::core::emit(jage::core::Severity::Warning, "core", "careful");
    JAGE_CHECK(c.calls == 2);
    JAGE_CHECK(c.last == "careful");
    JAGE_CHECK(c.severity == jage::core::Severity::Warning);
    const auto n = jage::core::diagnostic_counts();
    JAGE_CHECK(n.info == 1 && n.warning == 1 && n.error == 0);
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    JAGE_CHECK(jage::core::diagnostic_counts().info == 0);
}

JAGE_TEST(diagnostics, default_sink_drops_non_fatal_without_a_host) {
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    jage::core::emit(jage::core::Severity::Error, "core", "silent without a host");
    JAGE_CHECK(jage::core::diagnostic_counts().error == 1);
}

JAGE_TEST(diagnostics, thread_error_scopes_count_their_thread_only) {
    using jage::core::Severity;
    Captured c;
    jage::core::set_diagnostic_sink(&capture, &c);
    {
        jage::core::ThreadErrorScope outer;
        jage::core::emit(Severity::Warning, "test", "not an error");
        JAGE_CHECK(outer.errors() == 0 && outer.first_error().empty());
        {
            jage::core::ThreadErrorScope inner;
            jage::core::emit(Severity::Error, "inner-subsystem", std::string(400, 'x'));
            jage::core::emit(Severity::Error, "test", "second");
            JAGE_CHECK(inner.errors() == 2 && inner.first_error() == std::string(255, 'x') && inner.first_subsystem() == "inner-subsystem");
        }
        jage::test::Thread other([] { jage::core::emit(Severity::Error, "test", "another thread"); });
        other.join();
        JAGE_CHECK(outer.errors() == 0);
        jage::core::emit(Severity::Error, "test", "outer");
        JAGE_CHECK(outer.errors() == 1 && outer.first_error() == "outer" && outer.first_subsystem() == "test");
    }
    JAGE_CHECK(c.calls == 5);
    jage::test::install_sink();
}

JAGE_TEST(diagnostics, error_scopes_cut_at_code_points_and_bind_across_threads) {
    using jage::core::Severity;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic&, void*) {}, nullptr);  // silent: 400 errors follow
    const std::string two = std::string(254, 'x') + "\xC3\xA9" + "tail";   // 254 bytes, then a 2-byte e acute across byte 255
    const std::string three = std::string(253, 'y') + "\xE2\x82\xAC" + "!";  // a 3-byte euro sign from byte 253
    JAGE_CHECK(jage::core::utf8_prefix(two, 255) == 254 && jage::core::utf8_prefix(three, 255) == 253 && jage::core::utf8_prefix(three, 256) == 256);
    JAGE_CHECK(jage::core::utf8_prefix("abc", 255) == 3 && jage::core::utf8_prefix("", 4) == 0);
    {
        jage::core::ThreadErrorScope scope;
        jage::core::emit(Severity::Error, "test", two);
        JAGE_CHECK(scope.first_error() == std::string(254, 'x'));
    }
    jage::core::ThreadErrorScope run_a;
    {
        jage::core::ThreadErrorScope run_b;  // this thread works for run b
        std::vector<jage::test::Thread> helpers;
        for (int t = 0; t < 4; ++t)
            helpers.emplace_back([&] {
                jage::core::ThreadErrorScope own;  // the helper's own run
                for (int i = 0; i < 100; ++i) {
                    const jage::core::ErrorScopeBinding bind(&run_a);  // a chunk call of run a
                    jage::core::emit(Severity::Error, "test", "run a");
                }
                JAGE_CHECK(own.errors() == 0);
            });
        for (jage::test::Thread& h : helpers) h.join();
        JAGE_CHECK(run_b.errors() == 0);
    }
    JAGE_CHECK(run_a.errors() == 400 && run_a.first_error() == "run a");
    jage::test::install_sink();
}

namespace {
// a scoped sink's object: written until the scope puts the sink back, then torn down
struct LogObject {
    std::atomic<bool> ended{false};
    std::atomic<int> late{0};
    std::vector<char> bytes;  // a vector: std::string grows inside the uninstrumented libc++ dylib
};
std::atomic<int> g_unpaired{0};
void object_sink(const jage::core::Diagnostic& d, void* user) {
    auto* o = static_cast<LogObject*>(user);
    if (o == nullptr) { g_unpaired.fetch_add(1, std::memory_order_relaxed); return; }
    if (o->ended.load(std::memory_order_acquire)) o->late.fetch_add(1, std::memory_order_relaxed);
    for (int k = 0; k < 16; ++k) o->bytes.insert(o->bytes.end(), d.message.begin(), d.message.end());  // the emitter spends its time inside the sink
}
int g_quiet_user = 0;
void quiet_sink(const jage::core::Diagnostic&, void* user) { if (user != &g_quiet_user) g_unpaired.fetch_add(1, std::memory_order_relaxed); }
}  // namespace

JAGE_TEST(diagnostics, a_sink_put_back_while_another_thread_emits_is_never_called_after) {
    int late = 0;
    std::size_t written = 0;
    for (int round = 0; round < 200; ++round) {
        auto object = std::make_unique<LogObject>();
        jage::core::set_diagnostic_sink(&object_sink, object.get());
        std::atomic<bool> stop{false};
        std::atomic<int> emitted{0};
        jage::test::Thread emitter([&] {
            while (!stop.load(std::memory_order_acquire)) {
                jage::core::emit(jage::core::Severity::Info, "test", "a line from another thread");
                emitted.fetch_add(1, std::memory_order_release);
            }
        });
        while (emitted.load(std::memory_order_acquire) < 8) std::this_thread::yield();
        // the scope's end: the sink goes back, then its object is closed while the thread still emits
        jage::core::set_diagnostic_sink(&quiet_sink, &g_quiet_user);
        object->ended.store(true, std::memory_order_release);
        written += object->bytes.size();
        object->bytes.clear();
        object->bytes.shrink_to_fit();
        late += object->late.load(std::memory_order_relaxed);
        stop.store(true, std::memory_order_release);
        emitter.join();
    }
    std::printf("    200 rounds, %zu bytes written before the ends, %d calls after an end, %d with another sink's user\n", written, late, g_unpaired.load());
    JAGE_CHECK(written > 0 && late == 0 && g_unpaired.load() == 0);
    jage::test::install_sink();
}

namespace {
// a registration's own state: its tag, and whether its replace returned
struct Owned {
    int tag = 0;
    std::atomic<bool> replaced{false};
};
std::atomic<std::uint64_t> g_wrong_pair{0}, g_after_replace{0}, g_calls{0};
void tagged_sink(const jage::core::Diagnostic& d, void* user) {
    const auto* o = static_cast<const Owned*>(user);
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (o->replaced.load(std::memory_order_acquire)) g_after_replace.fetch_add(1, std::memory_order_relaxed);
    if (d.subsystem != "pair" || o->tag <= 0) g_wrong_pair.fetch_add(1, std::memory_order_relaxed);
}
void warm_sink(const jage::core::Diagnostic&, void*) {}
void tagged_listener(const jage::core::Diagnostic& d, void* user, void* context) {
    tagged_sink(d, user);
    if (context != user) g_wrong_pair.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

JAGE_TEST(diagnostics, a_sink_and_its_user_change_as_one_pair_and_a_replaced_one_is_not_called_after_the_replace) {
    using jage::core::Severity;
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    g_wrong_pair = 0;
    g_after_replace = 0;
    g_calls = 0;
    std::vector<std::unique_ptr<Owned>> owned;
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    // the exchange starts once every emitter has emitted: a thread's start can outlast the 4000 registrations
    jage::core::replace_diagnostic_sink(&warm_sink, nullptr);
    std::latch emitting(4);
    for (int i = 0; i < 4; ++i)
        workers.emplace_back([&] {
            jage::core::emit(Severity::Trace, "pair", "x");
            emitting.count_down();
            while (!stop.load(std::memory_order_relaxed)) jage::core::emit(Severity::Trace, "pair", "x");
        });
    emitting.wait();
    Owned* sink_before = nullptr;
    Owned* listener_before = nullptr;
    for (int round = 1; round <= 4000; ++round) {
        owned.push_back(std::make_unique<Owned>());
        Owned* o = owned.back().get();
        o->tag = round;
        if (round % 2 == 0) {
            jage::core::replace_diagnostic_sink(&tagged_sink, o);
            if (sink_before != nullptr) sink_before->replaced.store(true, std::memory_order_release);
            sink_before = o;
        } else {
            jage::core::set_diagnostic_listener(&tagged_listener, o, o);
            if (listener_before != nullptr) listener_before->replaced.store(true, std::memory_order_release);
            listener_before = o;
        }
    }
    stop = true;
    for (std::thread& t : workers) t.join();
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    jage::core::replace_diagnostic_sink(host, host_user);
    std::printf("    %llu calls while 4000 registrations were exchanged\n", static_cast<unsigned long long>(g_calls.load()));
    JAGE_CHECK(g_calls.load() > 0 && g_wrong_pair.load() == 0 && g_after_replace.load() == 0);
}

namespace {
int g_listener_calls = 0, g_sink_calls = 0;
void counting_sink(const jage::core::Diagnostic&, void*) { ++g_sink_calls; }
void counting_listener(const jage::core::Diagnostic&, void*, void*) { ++g_listener_calls; }
void leaving_listener(const jage::core::Diagnostic&, void*, void*) {
    ++g_listener_calls;
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
}
}  // namespace

JAGE_TEST(diagnostics, the_listener_survives_a_sink_change_and_a_replace_keeps_the_counts) {
    using jage::core::Severity;
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    g_listener_calls = g_sink_calls = 0;
    jage::core::set_diagnostic_sink(&counting_sink, nullptr);
    jage::core::set_diagnostic_listener(&counting_listener, nullptr, nullptr);
    jage::core::emit(Severity::Warning, "core", "one");
    jage::core::set_diagnostic_sink(&counting_sink, &g_sink_calls);  // a host that installs its sink again
    jage::core::emit(Severity::Warning, "core", "two");
    JAGE_CHECK(g_listener_calls == 2 && g_sink_calls == 2);
    jage::core::replace_diagnostic_sink(&counting_sink, nullptr);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(jage::core::diagnostic_counts().warning == 1);  // set reset the count to zero before "two", replace and the listener kept it
    // a listener that removes itself inside its own call: no wait on itself, never called again
    jage::core::set_diagnostic_listener(&leaving_listener, nullptr, nullptr);
    jage::core::emit(Severity::Info, "core", "leave");
    jage::core::emit(Severity::Info, "core", "gone");
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);  // the retired one is freed here
    JAGE_CHECK(g_listener_calls == 3);
    jage::core::set_diagnostic_sink(host, host_user);
}

// A sink replaced from a static destructor at exit (the editor session's) finds the exchange's lock alive: the process exits cleanly.
JAGE_TEST(diagnostics, a_sink_replaced_by_a_static_destructor_at_exit_does_not_abort) {
    const std::string_view args[] = {"--exit-sink"};
    jage::platform::ProcessResult r;
    JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, r));
    JAGE_CHECK(r.exit_code == 0);
    if (r.exit_code != 0) std::printf("    exit %d: %s\n", r.exit_code, r.stderr_text.c_str());
}

// Well-formed UTF-8 and nothing else: no overlong form, no surrogate, nothing past U+10FFFF, no truncated or stray byte.
JAGE_TEST(diagnostics, valid_utf8_accepts_well_formed_text_and_refuses_every_ill_formed_kind) {
    const auto valid = [](std::initializer_list<unsigned char> bytes) {
        const std::string s(bytes.begin(), bytes.end());
        return jage::core::valid_utf8(s);
    };
    JAGE_CHECK(jage::core::valid_utf8("") && jage::core::valid_utf8("plain ASCII ~"));
    JAGE_CHECK(valid({0xC2, 0x80}) && valid({0xDF, 0xBF}));                // 2 bytes: U+0080 and U+07FF
    JAGE_CHECK(valid({0xE0, 0xA0, 0x80}) && valid({0xEF, 0xBF, 0xBF}));    // 3 bytes: U+0800 and U+FFFF
    JAGE_CHECK(valid({0xED, 0x9F, 0xBF}) && valid({0xEE, 0x80, 0x80}));    // either side of the surrogates
    JAGE_CHECK(valid({0xF0, 0x90, 0x80, 0x80}) && valid({0xF4, 0x8F, 0xBF, 0xBF}));  // 4 bytes: U+10000 and U+10FFFF
    JAGE_CHECK(valid({'a', 0x00, 'b'}));                                    // an embedded NUL is a code point
    JAGE_CHECK(!valid({0xC0, 0x80}) && !valid({0xC1, 0xBF}));              // overlong 2 bytes
    JAGE_CHECK(!valid({0xE0, 0x80, 0x80}) && !valid({0xE0, 0x9F, 0xBF}));  // overlong 3 bytes
    JAGE_CHECK(!valid({0xF0, 0x80, 0x80, 0x80}) && !valid({0xF0, 0x8F, 0xBF, 0xBF}));  // overlong 4 bytes
    JAGE_CHECK(!valid({0xED, 0xA0, 0x80}) && !valid({0xED, 0xBF, 0xBF}));  // surrogates U+D800 and U+DFFF
    JAGE_CHECK(!valid({0xF4, 0x90, 0x80, 0x80}) && !valid({0xF5, 0x80, 0x80, 0x80}) && !valid({0xF8, 0x88, 0x80, 0x80, 0x80}));  // past U+10FFFF
    JAGE_CHECK(!valid({0xE2, 0x82}) && !valid({'a', 0xF0, 0x9F, 0x98}) && !valid({0xC3}));  // truncated
    JAGE_CHECK(!valid({0x80}) && !valid({'a', 0xBF, 'b'}) && !valid({0xC3, 0xA9, 0xA9}));  // stray continuation
    JAGE_CHECK(!valid({0xFE}) && !valid({0xFF}) && !valid({0xC3, 0x28}));  // no lead byte; a lead without its continuation
}
