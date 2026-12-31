#include <bit>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

#include "results.hpp"
#include "jage/test/test.hpp"

namespace {

// fma(a, b, c) is -2^-54 and the rounded product plus c is +0
constexpr double kA = 1.0 + 0x1p-27;
constexpr double kB = 1.0 - 0x1p-27;
constexpr double kC = -1.0;
constexpr std::uint64_t kUnfused = 0x0000000000000000;
constexpr std::uint64_t kFused = 0xbc90000000000000;

// cl.exe compiles relaxed units like strict ones (manual 02, "Floating point")
std::uint64_t relaxed_own_expected() {
#if defined(_MSC_VER) && !defined(__clang__)
    return kUnfused;
#else
    return kFused;
#endif
}

struct Unit {
    std::string_view name;
    FpFixtureResults (*run)(double, double, double);
};
constexpr Unit kRelaxed[] = {{"relaxed -O0", &fp_relaxed_o0::run}, {"relaxed preset level", &fp_relaxed_opt::run}};
constexpr Unit kStrict[] = {{"strict -O0", &fp_strict_o0::run}, {"strict preset level", &fp_strict_opt::run}};

FpFixtureResults run(const Unit& unit) {
    volatile double a = kA, b = kB, c = kC;
    return unit.run(a, b, c);
}

void expect_bits(const Unit& unit, std::string_view what, double got, std::uint64_t want) {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(got);
    const std::string text = std::format("{} {}: 0x{:016x}, expected 0x{:016x}", unit.name, what, bits, want);
    jage::test::check(bits == want, text);
}

void expect_wrapped_unfused(const Unit& unit) {
    const FpFixtureResults r = run(unit);
    expect_bits(unit, "inline function inlined", r.inline_call, kUnfused);
    expect_bits(unit, "forced inline function inlined", r.forced_call, kUnfused);
    expect_bits(unit, "function template inlined", r.template_call, kUnfused);
    expect_bits(unit, "class template member inlined", r.member_call, kUnfused);
    expect_bits(unit, "inline function through a pointer", r.inline_pointer, kUnfused);
    expect_bits(unit, "forced inline function through a pointer", r.forced_pointer, kUnfused);
    expect_bits(unit, "function template through a pointer", r.template_pointer, kUnfused);
    expect_bits(unit, "class template member through a pointer", r.member_pointer, kUnfused);
}

}  // namespace

JAGE_TEST(fp_strict_pragma, wrapped_bodies_round_unfused_in_relaxed_and_strict_units) {
    for (const Unit& unit : kRelaxed) expect_wrapped_unfused(unit);
    for (const Unit& unit : kStrict) expect_wrapped_unfused(unit);
}

JAGE_TEST(fp_strict_pragma, the_relaxed_units_own_expression_after_the_pair_follows_its_flags) {
    for (const Unit& unit : kRelaxed) expect_bits(unit, "own a * b + c", run(unit).own, relaxed_own_expected());
}

JAGE_TEST(fp_strict_pragma, the_strict_unit_fuses_nothing) {
    for (const Unit& unit : kStrict) {
        const FpFixtureResults r = run(unit);
        expect_bits(unit, "own a * b + c", r.own, kUnfused);
        expect_bits(unit, "g1", r.g1, kUnfused);
        expect_bits(unit, "g2", r.g2, kUnfused);
    }
}

JAGE_TEST(fp_strict_pragma, one_unwrapped_inline_function_rounds_alike_in_two_relaxed_callers) {
    for (const Unit& unit : kRelaxed) {
        const FpFixtureResults r = run(unit);
        expect_bits(unit, "g2 against g1", r.g2, std::bit_cast<std::uint64_t>(r.g1));
    }
}
