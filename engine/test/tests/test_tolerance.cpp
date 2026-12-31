#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"
#include "jage/test/tolerance.hpp"

namespace p = jage::platform;
namespace t = jage::test;

namespace {

constexpr float kInf = std::numeric_limits<float>::infinity();
const std::vector<float> kValues = {1.0f, -2.5f, 1e-3f, 4096.0f};

struct Env {
    std::string name, old;
    bool had = false;
    Env(const char* n, const char* value) : name(n), had(p::get_env(n, old)) { if (value != nullptr) (void)p::set_env(name, value); else (void)p::unset_env(name); }
    Env(const Env&) = delete;
    Env& operator=(const Env&) = delete;
    ~Env() { if (had) (void)p::set_env(name, old); else (void)p::unset_env(name); }
};

// Runs the child test below on a reference file private to this process.
struct Child {
    t::TempDir dir_owner{"tolerance-test", false};
    std::string file = p::join(p::join(dir_owner.path(), "ref"), "values-" + std::to_string(p::current_process_id()) + ".f32");
    p::ProcessResult result;
    int run(const char* write_switch, const char* scale = nullptr) {
        const Env a("JAGE_WRITE_REFERENCES", write_switch), b("CI", nullptr), c("JAGE_TOLERANCE_CHILD", file.c_str()), d("JAGE_TOLERANCE_SCALE", scale);
        const std::string_view args[] = {"child.compares_values_with_the_reference_in_the_environment"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, result));
        return result.exit_code;
    }
};

}  // namespace

// The child of the tests below: kValues, each scaled by JAGE_TOLERANCE_SCALE, against the file named in JAGE_TOLERANCE_CHILD within 4 ulps.
JAGE_TEST(child, compares_values_with_the_reference_in_the_environment) {
    std::string file, scale;
    if (!p::get_env("JAGE_TOLERANCE_CHILD", file)) return;
    std::vector<float> values = kValues;
    if (p::get_env("JAGE_TOLERANCE_SCALE", scale) && !scale.empty()) for (float& v : values) v *= std::stof(scale);
    if (t::check_within_reference(file, values, t::Tolerance{0, 0, 4})) std::printf("    within the reference\n");
}

// Each bound alone lets a value pass: absolute, relative and ulps; with none set only equal values pass.
JAGE_TEST(tolerance, a_value_passes_when_any_bound_holds) {
    const std::vector<double> ref = {100.0}, off = {100.5};
    JAGE_CHECK(t::compare_within(off, ref, t::Tolerance{}).count == 1);
    JAGE_CHECK(t::compare_within(off, ref, t::Tolerance{0.5, 0, 0}).count == 0 && t::compare_within(off, ref, t::Tolerance{0.49, 0, 0}).count == 1);
    JAGE_CHECK(t::compare_within(off, ref, t::Tolerance{0, 0.005, 0}).count == 0 && t::compare_within(off, ref, t::Tolerance{0, 0.004, 0}).count == 1);
    const std::vector<float> one = {1.0f}, next = {std::nextafter(std::nextafter(1.0f, 2.0f), 2.0f)};
    JAGE_CHECK(t::compare_within(next, one, t::Tolerance{0, 0, 2}).count == 0 && t::compare_within(next, one, t::Tolerance{0, 0, 1}).count == 1);
    JAGE_CHECK(t::compare_within(next, one, t::Tolerance{1e-9, 1e-9, 1}).count == 1 && t::compare_within(next, one, t::Tolerance{1, 0, 1}).count == 0);
}

// Lists of two lengths miss in every element of the longer one.
JAGE_TEST(tolerance, a_size_difference_counts_as_a_mismatch_of_every_element) {
    const std::vector<float> three = {1, 2, 3}, two = {1, 2};
    JAGE_CHECK(t::compare_within(three, two, t::Tolerance{1e9, 1, 100}).count == 3);
    JAGE_CHECK(t::compare_within(two, three, t::Tolerance{1e9, 1, 100}).count == 3);
    JAGE_CHECK(t::compare_within(std::span<const float>(), three, t::Tolerance{}).count == 3);
}

// NaN matches only NaN, and an infinity only the same infinity, however wide the bounds.
JAGE_TEST(tolerance, nan_matches_only_nan_and_an_infinity_only_the_same_infinity) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const t::Tolerance wide{1e30, 1, 0xFFFFFFFFu};
    JAGE_CHECK(t::compare_within(std::vector<float>{nan}, std::vector<float>{nan}, t::Tolerance{}).count == 0);
    JAGE_CHECK(t::compare_within(std::vector<float>{nan}, std::vector<float>{1.0f}, wide).count == 1);
    JAGE_CHECK(t::compare_within(std::vector<float>{1.0f}, std::vector<float>{nan}, wide).count == 1);
    JAGE_CHECK(t::compare_within(std::vector<float>{kInf}, std::vector<float>{kInf}, t::Tolerance{}).count == 0);
    JAGE_CHECK(t::compare_within(std::vector<float>{kInf}, std::vector<float>{-kInf}, wide).count == 1);
    JAGE_CHECK(t::compare_within(std::vector<float>{kInf}, std::vector<float>{std::numeric_limits<float>::max()}, wide).count == 1);
    JAGE_CHECK(t::compare_within(std::vector<double>{-std::numeric_limits<double>::infinity()}, std::vector<double>{-1e308}, t::Tolerance{1e300, 1, 0xFFFFFFFFu}).count == 1);
}

// Ulps are counted on one ordered integer line: -0 and +0 are 0 apart, the smallest denormals on either side of zero 2.
JAGE_TEST(tolerance, ulp_distance_runs_on_one_ordered_line_through_zero) {
    JAGE_CHECK(t::compare_within(std::vector<float>{-0.0f}, std::vector<float>{0.0f}, t::Tolerance{}).count == 0);
    JAGE_CHECK(t::compare_within(std::vector<double>{-0.0}, std::vector<double>{0.0}, t::Tolerance{}).count == 0);
    const float tiny = std::numeric_limits<float>::denorm_min();
    const t::Mismatch m = t::compare_within(std::vector<float>{-tiny}, std::vector<float>{tiny}, t::Tolerance{0, 0, 1});
    JAGE_CHECK(m.count == 1 && m.worst_error == 2.0);
    JAGE_CHECK(t::compare_within(std::vector<float>{-tiny}, std::vector<float>{tiny}, t::Tolerance{0, 0, 2}).count == 0);
    const double dtiny = std::numeric_limits<double>::denorm_min();
    JAGE_CHECK(t::compare_within(std::vector<double>{-dtiny}, std::vector<double>{dtiny}, t::Tolerance{0, 0, 2}).count == 0);
    const t::Mismatch far = t::compare_within(std::vector<double>{-1e300}, std::vector<double>{1e300}, t::Tolerance{});
    JAGE_CHECK(far.count == 1 && far.worst_error > 9e18);
}

// The relative bound is measured against the larger magnitude of the two values.
JAGE_TEST(tolerance, relative_is_measured_against_the_larger_magnitude) {
    // 1 apart: 1/10 of 10 but 1/9 of 9, so 0.1 passes either order
    JAGE_CHECK(t::compare_within(std::vector<double>{9}, std::vector<double>{10}, t::Tolerance{0, 0.1, 0}).count == 0);
    JAGE_CHECK(t::compare_within(std::vector<double>{10}, std::vector<double>{9}, t::Tolerance{0, 0.1, 0}).count == 0);
    JAGE_CHECK(t::compare_within(std::vector<double>{10}, std::vector<double>{9}, t::Tolerance{0, 0.099, 0}).count == 1);
    JAGE_CHECK(t::compare_within(std::vector<double>{0}, std::vector<double>{1e-30}, t::Tolerance{0, 1, 0}).count == 0);
}

// `allowed` elements may miss; one more fails the check; the worst element is the one farthest apart in ulps.
JAGE_TEST(tolerance, allowed_elements_may_miss_and_the_worst_is_named) {
    const std::vector<float> ref = {1, 2, 3, 4}, got = {1, 2.5f, 3, 8};
    const t::Mismatch m = t::compare_within(got, ref, t::Tolerance{});
    JAGE_CHECK(m.count == 2 && m.worst == 3 && m.actual == 8.0 && m.reference == 4.0 && m.worst_error > 0);
    JAGE_CHECK(t::check_within("two may miss", got, ref, t::Tolerance{}, 2));
    JAGE_CHECK(t::compare_within(got, ref, t::Tolerance{0.5, 0, 0}).count == 1);
}

// The switch writes the reference little-endian, the next run compares within the bound, and a run off it fails with count, index, values and ulps.
JAGE_TEST(tolerance, the_switch_writes_a_little_endian_file_and_a_run_off_it_fails_naming_the_worst_value) {
    Child child;
    JAGE_CHECK(child.run(nullptr) == 1);  // no file: fails and names it
    JAGE_CHECK(child.result.stdout_text.find(child.file) != std::string::npos && !p::exists(child.file));
    JAGE_CHECK(child.run("1") == 0 && child.result.stdout_text.find("wrote the reference " + child.file) != std::string::npos);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(child.file, bytes) && bytes.size() == kValues.size() * 4);
    if (bytes.size() == kValues.size() * 4) {
        const std::uint32_t first = std::bit_cast<std::uint32_t>(kValues[0]);
        JAGE_CHECK(bytes[0] == (first & 0xFFu) && bytes[3] == (first >> 24));  // 1.0f is 00 00 80 3f
    }
    JAGE_CHECK(child.run(nullptr) == 0 && child.result.stdout_text.find("within the reference") != std::string::npos);
    JAGE_CHECK(child.run(nullptr, "1.0000002") == 0);  // a couple of ulps off
    JAGE_CHECK(child.run(nullptr, "1.001") == 1);
    const std::string& out = child.result.stdout_text;
    JAGE_CHECK(out.find("4 of 4 values") != std::string::npos && out.find("worst at 1") != std::string::npos && out.find("ulps") != std::string::npos);
    std::vector<float> back;
    JAGE_CHECK(t::read_f32_reference(child.file, std::span<const float>(), back) && back == kValues);
    std::vector<std::uint32_t> words;
    JAGE_CHECK(t::read_u32_reference(child.file, words) && words.size() == 4 && words[0] == std::bit_cast<std::uint32_t>(1.0f));
}

// A file whose length is not a whole number of values fails and says so.
JAGE_TEST(tolerance, a_file_of_partial_values_fails_and_says_so) {
    const t::TempDir dir("tolerance-partial", false);
    const std::string_view args[] = {"child.compares_values_with_the_reference_in_the_environment"};
    const Env c("JAGE_TOLERANCE_CHILD", p::join(dir.path(), "partial.f32").c_str());
    JAGE_CHECK(p::create_directories(dir.path()) && p::write_file(p::join(dir.path(), "partial.f32"), std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6}));
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r) && r.exit_code == 1 && r.stdout_text.find("not a whole number of values") != std::string::npos);
}

namespace {
const std::vector<std::uint16_t> kWords = {0x0102, 0xA0B0, 7, 65535};
}  // namespace

// The child of the integer tests: kWords, the last lowered by JAGE_TOLERANCE_OFF, against the .u16 file in JAGE_TOLERANCE_WORDS within 1.
JAGE_TEST(child, compares_words_with_the_reference_in_the_environment) {
    std::string file, off;
    if (!p::get_env("JAGE_TOLERANCE_WORDS", file)) return;
    std::vector<std::uint16_t> words = kWords;
    if (p::get_env("JAGE_TOLERANCE_OFF", off) && !off.empty()) words.back() = static_cast<std::uint16_t>(words.back() - std::stoi(off));
    if (t::check_within_reference(file, words, 1)) std::printf("    words within the reference\n");
}

// Integer values pass within their step, never beyond it; a size difference misses every element; the worst is the farthest apart.
JAGE_TEST(tolerance, integers_pass_within_their_step_in_every_width) {
    const std::vector<std::uint8_t> a8 = {0, 10, 255}, b8 = {2, 10, 253};
    JAGE_CHECK(t::compare_within(a8, b8, 2).count == 0 && t::compare_within(a8, b8, 1).count == 2);
    const t::Mismatch m = t::compare_within(a8, b8, 0);
    JAGE_CHECK(m.count == 2 && m.worst == 0 && m.worst_error == 2.0 && m.actual == 0.0 && m.reference == 2.0);
    const std::vector<std::uint16_t> a16 = {0, 65535}, b16 = {65535, 0};
    JAGE_CHECK(t::compare_within(a16, b16, 65534).count == 2 && t::compare_within(a16, b16, 65535).count == 0);
    const std::vector<std::uint32_t> a32 = {0xFFFFFFFFu, 1}, b32 = {0xFFFFFFFEu, 1};
    JAGE_CHECK(t::compare_within(a32, b32, 0).count == 1 && t::compare_within(a32, b32, 1).count == 0);
    JAGE_CHECK(t::compare_within(std::vector<std::uint8_t>{1, 2, 3}, std::vector<std::uint8_t>{1, 2}, 255).count == 3);
    JAGE_CHECK(t::check_within("one may miss", a8, b8, 1, 2));
}

// The switch writes a .u16 file little-endian, a run within the step passes, one beyond it fails naming the worst word; .u8 reads back.
JAGE_TEST(tolerance, u16_and_u8_files_are_written_little_endian_and_compared_within_the_step) {
    const t::TempDir dir("tolerance-words", false);
    const std::string file = p::join(p::join(dir.path(), "ref"), "words.u16");
    const auto run = [&](const char* write_switch, const char* off, p::ProcessResult& r) {
        const Env a("JAGE_WRITE_REFERENCES", write_switch), b("CI", nullptr), c("JAGE_TOLERANCE_WORDS", file.c_str()), d("JAGE_TOLERANCE_OFF", off);
        const std::string_view args[] = {"child.compares_words_with_the_reference_in_the_environment"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r));
        return r.exit_code;
    };
    p::ProcessResult r;
    JAGE_CHECK(run(nullptr, nullptr, r) == 1 && r.stdout_text.find(file) != std::string::npos);
    JAGE_CHECK(run("1", nullptr, r) == 0 && r.stdout_text.find("wrote the reference " + file) != std::string::npos);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(file, bytes) && bytes == (std::vector<std::uint8_t>{0x02, 0x01, 0xB0, 0xA0, 7, 0, 0xFF, 0xFF}));
    JAGE_CHECK(run(nullptr, "1", r) == 0 && r.stdout_text.find("words within the reference") != std::string::npos);
    JAGE_CHECK(run(nullptr, "3", r) == 1);
    JAGE_CHECK(r.stdout_text.find("1 of 4 values") != std::string::npos && r.stdout_text.find("worst at 3: 65532 against 65535, 3 apart") != std::string::npos);
    std::vector<std::uint16_t> words;
    JAGE_CHECK(t::read_u16_reference(file, std::span<const std::uint16_t>(), words) && words == kWords);
    std::vector<std::uint8_t> eight;
    JAGE_CHECK(t::read_u8_reference(file, std::span<const std::uint8_t>(), eight) && eight == bytes);
}
