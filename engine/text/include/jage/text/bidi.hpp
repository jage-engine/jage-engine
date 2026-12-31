#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/text/unicode.hpp"

namespace jage::text {

// UAX #9 for one paragraph plus the per-line rules L1 and L2; ported 1:1 from SilentFuture's localisation library BidiResolver.
class BidiResolver {
public:
    static constexpr int kMaxDepth = 125;

    // forced_level 0, 1 or -1 (P2/P3); empty code_points: no paired brackets; X9-removed characters take the previous level
    void resolve(std::span<const char32_t> code_points, std::span<const BidiClass> classes, int forced_level);

    [[nodiscard]] std::uint8_t paragraph_level() const noexcept { return paragraph_level_; }
    [[nodiscard]] std::span<const std::uint8_t> levels() const noexcept JAGE_LIFETIMEBOUND { return {levels_.data(), static_cast<std::size_t>(count_)}; }
    [[nodiscard]] std::span<const BidiClass> resolved_types() const noexcept JAGE_LIFETIMEBOUND { return {types_.data(), static_cast<std::size_t>(count_)}; }

    // Rule L1 on a copy of the levels for the line [start, end).
    void line_levels(int start, int end, std::uint8_t* line_levels) const;

    [[nodiscard]] static bool is_removed(BidiClass type) noexcept {
        return type == BidiClass::BN || type == BidiClass::LRE || type == BidiClass::RLE || type == BidiClass::LRO || type == BidiClass::RLO || type == BidiClass::PDF;
    }
    // Rule L2: visual order of the positions in line_levels[0, length); `order` receives indexes relative to the line.
    static void reorder(const std::uint8_t* line_levels, int length, int* order);

    // The capacity its arrays hold, and the release of what is above a paragraph of `code_points` code points.
    [[nodiscard]] std::size_t bytes() const noexcept;
    void shrink_to(std::size_t code_points) noexcept;

private:
    static constexpr int kMaxBracketStack = 63;
    static bool is_whitespace_for_l1(BidiClass t) noexcept { return t == BidiClass::WS || t == BidiClass::LRI || t == BidiClass::RLI || t == BidiClass::FSI || t == BidiClass::PDI; }
    static bool is_isolate_initiator(BidiClass t) noexcept { return t == BidiClass::LRI || t == BidiClass::RLI || t == BidiClass::FSI; }
    static bool is_neutral_or_isolate(BidiClass t) noexcept { return t == BidiClass::B || t == BidiClass::S || t == BidiClass::WS || t == BidiClass::ON || t == BidiClass::LRI || t == BidiClass::RLI || t == BidiClass::FSI || t == BidiClass::PDI; }
    static BidiClass level_direction(int level) noexcept { return (level & 1) != 0 ? BidiClass::R : BidiClass::L; }
    static BidiClass strong_for_neutrals(BidiClass t) noexcept { return t == BidiClass::L ? BidiClass::L : (t == BidiClass::R || t == BidiClass::EN || t == BidiClass::AN) ? BidiClass::R : t; }
    static BidiClass strong_for_brackets(BidiClass t) noexcept { return t == BidiClass::L ? BidiClass::L : (t == BidiClass::R || t == BidiClass::AL || t == BidiClass::EN || t == BidiClass::AN) ? BidiClass::R : BidiClass::ON; }
    static char32_t canonical_bracket(char32_t cp) noexcept { return cp == 0x2329 ? 0x3008 : cp == 0x232A ? 0x3009 : cp; }

    void match_isolates();
    int first_strong(int start, int end, bool stop_at_pdi) const;
    void resolve_explicit();
    void resolve_retained();
    void resolve_sequences();
    void resolve_sequence(int length, int first_retained_index, int last_retained_index);
    void resolve_brackets(int length, BidiClass sos, BidiClass embedding);
    void assign_removed_levels();

    int count_ = 0;
    const char32_t* code_points_ = nullptr;
    const BidiClass* initial_ = nullptr;
    std::vector<BidiClass> types_;
    std::vector<std::uint8_t> levels_, explicit_levels_;
    std::vector<int> matching_pdi_, matching_initiator_, retained_;
    int retained_count_ = 0;
    std::uint8_t paragraph_level_ = 0;
    std::uint8_t stack_level_[kMaxDepth + 2] = {};
    BidiClass stack_override_[kMaxDepth + 2] = {};
    bool stack_isolate_[kMaxDepth + 2] = {};
    std::vector<int> run_start_, run_end_, run_of_position_, sequence_;
    std::vector<BidiClass> sequence_types_;
    int bracket_stack_position_[kMaxBracketStack] = {};
    char32_t bracket_stack_closer_[kMaxBracketStack] = {};
    std::vector<int> pair_open_, pair_close_;
    std::vector<std::size_t> pair_order_;
};

}  // namespace jage::text
