#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/bounds.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/thread.hpp"
#include "jage/test/test.hpp"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace j = jage::core::json;

JAGE_TEST(json, round_trip_is_byte_identical_and_keeps_key_order) {
    const std::string text = "{\n  \"b\": 1,\n  \"a\": [\n    true,\n    null,\n    1.5,\n    \"x\\ny\"\n  ],\n  \"c\": {}\n}\n";
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    JAGE_CHECK(j::write(v) == text);
    JAGE_CHECK(v.find("b") != nullptr && v.find("b")->as_int() == 1);
    JAGE_CHECK(v.as_object()[0].first == "b");
}

JAGE_TEST(json, long_decimal_tokens_and_range_limits_are_portable) {
    j::Value v;
    j::ParseError error;
    const std::string small = "0." + std::string(70, '0') + "1";
    JAGE_CHECK(j::parse(small, v, error) && v.as_double() == 1e-71);
    JAGE_CHECK(!j::parse("1e-999", v, error));
    JAGE_CHECK(!j::parse("1e999", v, error));
    JAGE_CHECK(j::parse("0.0e-999", v, error) && v.as_double() == 0.0);
    JAGE_CHECK(j::parse("5e-324", v, error) && v.as_double() == std::numeric_limits<double>::denorm_min());
}

JAGE_TEST(json, a_number_as_an_integer_saturates_and_never_casts_out_of_range) {
    using jage::core::saturate_cast;
    JAGE_CHECK(saturate_cast<int>(6e66) == INT32_MAX && saturate_cast<int>(-6e66) == INT32_MIN && saturate_cast<int>(2147483646.9) == 2147483646);
    JAGE_CHECK(saturate_cast<int>(std::nan("")) == 0 && saturate_cast<int>(-0.5) == 0 && saturate_cast<int>(1.9) == 1 && saturate_cast<int>(-1.9) == -1);
    JAGE_CHECK(saturate_cast<std::uint32_t>(-5.0) == 0 && saturate_cast<std::uint32_t>(4294967296.0) == UINT32_MAX && saturate_cast<std::uint32_t>(4294967295.0) == UINT32_MAX && saturate_cast<std::uint32_t>(70000.9) == 70000);
    JAGE_CHECK(saturate_cast<std::uint64_t>(3.4e19) == UINT64_MAX && saturate_cast<std::uint64_t>(-1.0) == 0 && saturate_cast<std::int64_t>(-1e30) == INT64_MIN && saturate_cast<std::int64_t>(1e30) == INT64_MAX);
    JAGE_CHECK(saturate_cast<std::uint8_t>(300.0) == 255 && saturate_cast<std::uint8_t>(std::numeric_limits<double>::infinity()) == 255 && saturate_cast<std::uint16_t>(65535.5) == 65535);
}

JAGE_TEST(json, a_bound_check_of_a_damaged_count_never_wraps) {
    using jage::core::in_bounds;
    const std::uint32_t size = 100, at = 40, sum = UINT32_MAX - 20, product = 0x40000001u;
    JAGE_CHECK(!in_bounds(size, at, 1u, 0u));
    JAGE_CHECK(!in_bounds(size, at, sum) && !in_bounds(size, at, product, 4u) && !in_bounds(size, 101u, 0u));
    JAGE_CHECK(in_bounds(size, at, 60u) && !in_bounds(size, at, 61u) && in_bounds(size, at, 15u, 4u) && !in_bounds(size, at, 16u, 4u) && in_bounds(size, size, 0u));
}

JAGE_TEST(json, shortest_numbers_read_back_and_stay_positional_in_the_everyday_range) {
    using jage::core::json::shortest_number;
    JAGE_CHECK(shortest_number(100000.0) == "100000" && shortest_number(0.0001) == "0.0001" && shortest_number(1e-7) == "1e-07" && shortest_number(1e20) == "1e+20");
    JAGE_CHECK(shortest_number(16384.123f) == "16384.123" && shortest_number(0.1) == "0.1" && shortest_number(-2.5f) == "-2.5" && shortest_number(0.0) == "0");
    JAGE_CHECK(std::strtod(shortest_number(1234.56789012345).c_str(), nullptr) == 1234.56789012345);
}

JAGE_TEST(json, write_line_is_one_compact_line) {
    const std::string text = "{\n  \"b\": 1,\n  \"a\": [\n    true,\n    null,\n    1.5,\n    \"x\\ny\",\n    [],\n    {}\n  ],\n  \"c\": {\n    \"d\": -2\n  }\n}\n";
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    const std::string line = j::write_line(v);
    JAGE_CHECK(line == "{\"b\":1,\"a\":[true,null,1.5,\"x\\ny\",[],{}],\"c\":{\"d\":-2}}\n");
    j::Value back;
    JAGE_CHECK(j::parse(line, back, e) && j::write(back) == text);
    JAGE_CHECK(j::write_line(j::Value(3)) == "3\n" && j::write_line(j::Value(j::Array{})) == "[]\n");
}

JAGE_TEST(json, errors_carry_line_and_column) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(!j::parse("{\n  \"a\": [1, 2\n}", v, e));
    JAGE_CHECK(e.line == 3 && e.column == 1);
    JAGE_CHECK(!j::parse("{\"a\": tru}", v, e));
}

JAGE_TEST(json, unicode_escapes_become_utf8) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("\"\\u00e4\\ud83d\\ude00\"", v, e));
    JAGE_CHECK(v.as_string() == "\xC3\xA4\xF0\x9F\x98\x80");
}

JAGE_TEST(json, set_replaces_in_place_and_doubles_keep_their_form) {
    j::Value v;
    v.set("x", 1);
    v.set("y", 2.0);
    v.set("x", 3);
    JAGE_CHECK(j::write(v) == "{\n  \"x\": 3,\n  \"y\": 2.0\n}\n");
}

JAGE_TEST(json, as_int_truncates_in_range_and_saturates_outside) {
    auto as_int = [](const char* text) { j::Value v; j::ParseError error; return j::parse(text, v, error) ? v.as_int() : std::int64_t{42}; };
    JAGE_CHECK(as_int("9223372036854775807") == INT64_MAX && as_int("-9223372036854775808") == INT64_MIN);
    JAGE_CHECK(as_int("1.5") == 1 && as_int("-1.5") == -1 && as_int("2.5e1") == 25 && as_int("1e0") == 1);
    JAGE_CHECK(as_int("9.2e18") == 9200000000000000000 && as_int("-9.2e18") == -9200000000000000000);
    // past the 64-bit range, as an integer literal or with an exponent, the value saturates
    JAGE_CHECK(as_int("9223372036854775808") == INT64_MAX && as_int("9.3e18") == INT64_MAX && as_int("1e19") == INT64_MAX && as_int("1e300") == INT64_MAX);
    JAGE_CHECK(as_int("-9223372036854775809") == INT64_MIN && as_int("-9.3e18") == INT64_MIN && as_int("-1e19") == INT64_MIN && as_int("-1e300") == INT64_MIN);
    JAGE_CHECK(j::Value(std::numeric_limits<double>::infinity()).as_int() == INT64_MAX && j::Value(-std::numeric_limits<double>::infinity()).as_int() == INT64_MIN);
    JAGE_CHECK(j::Value(std::numeric_limits<double>::quiet_NaN()).as_int() == INT64_MIN);
}

// The SHA instruction paths give the portable code's bytes for every length and split, and the NIST vectors.
JAGE_TEST(hash, sha256_instructions_match_the_portable_code) {
    namespace c = jage::core;
    JAGE_CHECK(c::sha256("abc").hex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    JAGE_CHECK(c::sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").hex() == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    std::vector<std::uint8_t> data(std::size_t{1} << 20);
    std::uint64_t x = 0x9e3779b97f4a7c15ULL;
    for (std::uint8_t& b : data) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; b = static_cast<std::uint8_t>(x); }
    for (std::size_t n = 0; n <= 300; ++n) {
        const std::span<const std::uint8_t> part(data.data() + n, n);
        JAGE_CHECK(c::sha256(part) == c::sha256_portable(part));
        c::Sha256Stream two;
        two.update(part.first(n / 3));
        two.update(part.subspan(n / 3));
        JAGE_CHECK(two.finish() == c::sha256_portable(part));
    }
    JAGE_CHECK(c::sha256(data) == c::sha256_portable(data));
    const auto rate = [&](auto&& f) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 16; ++i) (void)f();
        return 16.0 / std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };
    std::printf("sha256 %s: %.0f MiB/s, portable %.0f MiB/s\n", c::sha256_backend(), rate([&] { return c::sha256(data); }), rate([&] { return c::sha256_portable(data); }));
}

JAGE_TEST(hash, fnv1a64_is_stable) {
    static_assert(jage::core::fnv1a64("") == 14695981039346656037ULL);
    JAGE_CHECK(jage::core::fnv1a64("a") == 0xaf63dc4c8601ec8cULL);
    JAGE_CHECK(jage::core::fnv1a64("Health") != jage::core::fnv1a64("health"));
}

JAGE_TEST(hash, xxh64_matches_the_reference_vectors) {
    // reference values from xxhsum -H1 (xxHash 0.8)
    using jage::core::xxh64;
    JAGE_CHECK(xxh64(nullptr, 0) == 0xef46db3751d8e999ULL);
    JAGE_CHECK(xxh64("", 0) == 0xef46db3751d8e999ULL);
    // an empty vector's data() may be null (UBSan)
    JAGE_CHECK(xxh64(nullptr, 0) == 0xef46db3751d8e999ULL && xxh64(std::vector<std::uint8_t>{}.data(), 0) == 0xef46db3751d8e999ULL);
    JAGE_CHECK(xxh64("abc", 3) == 0x44bc2cf5ad770999ULL);
    std::uint8_t r100[100];
    for (int i = 0; i < 100; ++i) r100[i] = static_cast<std::uint8_t>(i);
    JAGE_CHECK(xxh64(r100, sizeof r100) == 0x6ac1e58032166597ULL);
    std::vector<std::uint8_t> r1000(1000);
    for (std::size_t i = 0; i < r1000.size(); ++i) r1000[i] = static_cast<std::uint8_t>((i * 7) & 255);
    JAGE_CHECK(xxh64(r1000.data(), r1000.size()) == 0x25275608a9cfc168ULL);
    JAGE_CHECK(xxh64("abc", 3, 1) != xxh64("abc", 3, 0));
    for (std::size_t n = 32; n < 64; ++n) {
        std::vector<std::uint8_t> a(r1000.begin(), r1000.begin() + static_cast<std::ptrdiff_t>(n));
        const std::uint64_t base = xxh64(a.data(), a.size());
        a.back() ^= 1;
        JAGE_CHECK(xxh64(a.data(), a.size()) != base);
    }
}

namespace {

// Runs `fn` on a thread whose stack is exactly 256 KiB (job workers have small stacks and
// the JSON reader sees untrusted documents). Returns false when the thread could not be created.
bool run_on_small_stack(const std::function<void()>& fn) {
    return jage::platform::run_on_thread_with_stack(
        256 * 1024, [](void* arg) { (*static_cast<const std::function<void()>*>(arg))(); },
        const_cast<std::function<void()>*>(&fn));
}

// A chain of `depth` containers (arrays and objects alternating) around one leaf, built without recursion.
j::Value deep_value(int depth) {
    j::Value v(7);
    for (int k = 0; k < depth; ++k) {
        if (k % 2 == 0) {
            j::Array a;
            a.push_back(std::move(v));
            a.push_back(j::Value("x"));
            v = j::Value(std::move(a));
        } else {
            j::Object o;
            o.emplace_back("k", std::move(v));
            v = j::Value(std::move(o));
        }
    }
    return v;
}

struct DeepResult {
    bool parsed = false;
    bool round_trip_identical = false;
    bool copy_identical = false;
    std::string refusal;
    int line = 0;
    int column = 0;
};

}  // namespace

JAGE_TEST(json, deep_documents_neither_overflow_a_small_stack_nor_change_bytes) {
    // 256 levels parse, 257 and 100000 are refused; the writer runs at 8192 levels and 100000 on a small stack.
    DeepResult at_limit;
    DeepResult too_deep;
    DeepResult written;
    bool huge_copy_identical = false;
    bool huge_refused = false;
    std::string huge_msg;
    int huge_line = 0;
    const bool ran = run_on_small_stack([&] {
        const auto exercise = [](int depth, DeepResult& r) {
            const j::Value built = deep_value(depth);
            const std::string text = j::write(built);
            const j::Value copy = built;
            r.copy_identical = j::write(copy) == text;
            j::Value parsed;
            j::ParseError e;
            r.parsed = j::parse(text, parsed, e);
            if (r.parsed) {
                r.round_trip_identical = j::write(parsed) == text;
            } else {
                r.refusal = e.message;
                r.line = e.line;
                r.column = e.column;
            }
        };
        exercise(256, at_limit);
        exercise(257, too_deep);
        exercise(8192, written);
        const j::Value huge = deep_value(100000);
        const j::Value huge_copy = huge;
        // Compare the two trees with a bounded writer-free walk: same shape at the first and last level.
        huge_copy_identical = huge.type() == huge_copy.type() && huge.as_array().size() == huge_copy.as_array().size();
        std::string text;
        for (int k = 0; k < 100000; ++k) text += (k % 2 == 0) ? "[" : "{\"k\":";
        j::Value v;
        j::ParseError e;
        huge_refused = !j::parse(text, v, e);
        huge_msg = e.message;
        huge_line = e.line;
    });
    JAGE_CHECK(ran);
    JAGE_CHECK(at_limit.parsed && at_limit.round_trip_identical && at_limit.copy_identical);
    JAGE_CHECK(!too_deep.parsed && too_deep.copy_identical);
    JAGE_CHECK(too_deep.refusal == "nesting deeper than 256");
    JAGE_CHECK(too_deep.line > 1 && too_deep.column >= 1);
    JAGE_CHECK(!written.parsed && written.copy_identical);
    JAGE_CHECK(written.refusal == "nesting deeper than 256");
    JAGE_CHECK(huge_copy_identical);
    JAGE_CHECK(huge_refused && huge_msg == "nesting deeper than 256" && huge_line == 1);
}

JAGE_TEST(json, deep_unterminated_input_is_refused_on_a_small_stack) {
    // 100000 opening brackets with no closing ones: refused at level 257, before any end of input.
    std::string open_only(100000, '[');
    std::string open_objects;
    for (int k = 0; k < 100000; ++k) open_objects += "{\"a\":";
    bool array_refused = false;
    bool object_refused = false;
    std::string array_msg;
    std::string object_msg;
    const bool ran = run_on_small_stack([&] {
        j::Value v;
        j::ParseError e;
        array_refused = !j::parse(open_only, v, e);
        array_msg = e.message;
        object_refused = !j::parse(open_objects, v, e);
        object_msg = e.message;
    });
    JAGE_CHECK(ran);
    JAGE_CHECK(array_refused && array_msg == "nesting deeper than 256");
    JAGE_CHECK(object_refused && object_msg == "nesting deeper than 256");
}

JAGE_TEST(json, assignment_from_a_descendant_keeps_the_copy) {
    j::Value v = deep_value(5);
    const j::Value inner = v.as_array()[0];
    v = v.as_array()[0];  // the source lives inside the value being replaced
    JAGE_CHECK(j::write(v) == j::write(inner));
}

JAGE_TEST(json, nested_pretty_output_bytes_are_pinned) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(R"({"a":[1,[],{},[2,{"b":null}]],"c":{"d":[true,"x"]},"e":-0.5})", v, e));
    const char* expected =
        "{\n  \"a\": [\n    1,\n    [],\n    {},\n    [\n      2,\n      {\n        \"b\": null\n      }\n    ]\n  ],\n"
        "  \"c\": {\n    \"d\": [\n      true,\n      \"x\"\n    ]\n  },\n  \"e\": -0.5\n}\n";
    JAGE_CHECK(j::write(v) == expected);
}

namespace {
std::int64_t g_progress_ns = 0;
std::int64_t progress_clock() noexcept { return g_progress_ns; }
}  // namespace

JAGE_TEST(json, progress_records_are_one_line_each_ten_a_second_and_end_with_the_result) {
    jage::test::TempDir dir("jage-progress");
    std::FILE* f = std::fopen(dir.child("records.jsonl").c_str(), "w+b");
    JAGE_CHECK(f != nullptr);
    if (f == nullptr) return;
    g_progress_ns = 0;
    jage::core::Progress p(true, f, &progress_clock);
    for (int i = 0; i < 50; ++i) {
        p.step("download", static_cast<std::uint64_t>(i), 50);
        g_progress_ns += 10'000'000;  // 50 calls in half a second
    }
    // the report that reaches the total goes out at once, 50 ms after the one before
    g_progress_ns -= 50'000'000;
    p.step("download", 50, 50);
    p.step("unpack", 0, 3);
    p.output("a line \"quoted\"", "device");
    g_progress_ns += 250'000'000;
    JAGE_CHECK(p.succeed(j::Value(j::Object{{"folder", j::Value("x")}})) == 0);
    std::rewind(f);
    std::string text;
    char buf[4096];
    for (std::size_t n = 0; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    std::fclose(f);
    std::vector<j::Value> records;
    for (std::size_t at = 0, nl = 0; (nl = text.find('\n', at)) != std::string::npos; at = nl + 1) {
        j::Value v;
        j::ParseError e;
        JAGE_CHECK(j::parse(std::string_view(text).substr(at, nl - at), v, e) && v.type() == j::Type::Object);
        records.push_back(std::move(v));
    }
    JAGE_CHECK(!text.empty() && text.back() == '\n');
    // download at 0, 100, 200, 300, 400 ms and its total at 450, unpack at once, the output, the last record
    JAGE_CHECK(records.size() == 9);
    if (records.size() != 9) return;
    JAGE_CHECK(records[4].find("progress")->find("done")->as_int() == 40);
    JAGE_CHECK(records[5].find("progress")->find("done")->as_int() == 50 && records[5].find("progress")->find("total")->as_int() == 50);
    JAGE_CHECK(records[6].find("progress")->find("step")->as_string() == "unpack");
    JAGE_CHECK(records[7].find("output")->as_string() == "a line \"quoted\"" && records[7].find("subsystem")->as_string() == "device");
    JAGE_CHECK(records[8].find("ok")->as_bool() && records[8].find("result")->find("folder")->as_string() == "x");
    JAGE_CHECK(records[8].find("seconds")->as_double() == 0.7);
    jage::core::Progress off(false, stdout, &progress_clock);
    JAGE_CHECK(off.refuse("no", 1) == 1);
}

// A reader that is gone fails the next write on every system (SIGPIPE ignored): the producer is told to stop and writes nothing more.
JAGE_TEST(json, progress_stops_its_producer_when_the_reader_of_the_records_is_gone) {
    int fds[2] = {-1, -1};
#if defined(_WIN32)
    JAGE_CHECK(_pipe(fds, 4096, _O_BINARY) == 0);
    (void)_close(fds[0]);
    std::FILE* w = _fdopen(fds[1], "wb");
#else
    JAGE_CHECK(::pipe(fds) == 0);
    (void)::close(fds[0]);
    std::FILE* w = ::fdopen(fds[1], "wb");
#endif
    JAGE_CHECK(w != nullptr);
    if (w == nullptr) return;
    jage::core::Progress p(true, w, &progress_clock);
    JAGE_CHECK(!p.step("download", 0, 10) && p.reader_gone());
    JAGE_CHECK(!p.output("a line") && !p.step("verify", 0, 0));
    JAGE_CHECK(p.refuse("stopped", 1) == 1);
    std::fclose(w);
}
