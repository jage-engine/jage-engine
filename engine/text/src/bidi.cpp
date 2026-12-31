#include "jage/text/bidi.hpp"

#include <algorithm>
#include <numeric>

namespace jage::text {

void BidiResolver::resolve(std::span<const char32_t> code_points, std::span<const BidiClass> classes, int forced_level) {
    code_points_ = code_points.empty() ? nullptr : code_points.data();
    initial_ = classes.data();
    count_ = static_cast<int>(classes.size());
    const std::size_t n = static_cast<std::size_t>(count_);
    types_.assign(classes.begin(), classes.end());
    levels_.assign(n, 0);
    explicit_levels_.assign(n, 0);
    matching_pdi_.assign(n, -1);
    matching_initiator_.assign(n, -1);
    retained_.assign(n, 0);
    run_of_position_.assign(n, 0);
    sequence_.assign(n, 0);
    sequence_types_.assign(n, BidiClass::L);

    match_isolates();
    paragraph_level_ = forced_level >= 0 ? static_cast<std::uint8_t>(forced_level) : static_cast<std::uint8_t>(std::max(0, first_strong(0, count_, false)));
    resolve_explicit();
    explicit_levels_ = levels_;
    resolve_retained();
    resolve_sequences();
    assign_removed_levels();
}

void BidiResolver::line_levels(int start, int end, std::uint8_t* out) const {
    for (int i = start; i < end; ++i) out[i - start] = levels_[static_cast<std::size_t>(i)];
    bool trailing = true;
    for (int i = end - 1; i >= start; --i) {
        const BidiClass original = initial_[i];
        if (original == BidiClass::B || original == BidiClass::S) { out[i - start] = paragraph_level_; trailing = true; }
        else if (trailing && (is_whitespace_for_l1(original) || is_removed(original))) out[i - start] = paragraph_level_;
        else trailing = false;
    }
}

// BD9: matching PDI of each isolate initiator (and back).
void BidiResolver::match_isolates() {
    std::vector<int>& stack = run_of_position_;  // scratch; resolve_sequences fills it again
    int depth = 0;
    for (int i = 0; i < count_; ++i) {
        const BidiClass type = initial_[i];
        if (is_isolate_initiator(type)) stack[static_cast<std::size_t>(depth++)] = i;
        else if (type == BidiClass::PDI && depth > 0) { const int opener = stack[static_cast<std::size_t>(--depth)]; matching_pdi_[static_cast<std::size_t>(opener)] = i; matching_initiator_[static_cast<std::size_t>(i)] = opener; }
        else if (type == BidiClass::B) depth = 0;
    }
}

// P2/P3 over [start, end): 0 for L, 1 for R/AL, -1 without a strong character; isolates skipped (stop_at_pdi: FSI).
int BidiResolver::first_strong(int start, int end, bool stop_at_pdi) const {
    int depth = 0;
    for (int i = start; i < end; ++i) {
        const BidiClass type = initial_[i];
        if (is_isolate_initiator(type)) { ++depth; continue; }
        if (type == BidiClass::PDI) { if (depth > 0) --depth; else if (stop_at_pdi) return -1; continue; }
        if (type == BidiClass::B) return -1;
        if (depth > 0) continue;
        if (type == BidiClass::L) return 0;
        if (type == BidiClass::R || type == BidiClass::AL) return 1;
    }
    return -1;
}

// X1-X8.
void BidiResolver::resolve_explicit() {
    int top = 0;
    stack_level_[0] = paragraph_level_;
    stack_override_[0] = BidiClass::ON;
    stack_isolate_[0] = false;
    int overflow_isolates = 0, overflow_embeddings = 0, valid_isolates = 0;
    for (int i = 0; i < count_; ++i) {
        const std::size_t ui = static_cast<std::size_t>(i);
        const BidiClass type = initial_[i];
        switch (type) {
            case BidiClass::RLE: case BidiClass::LRE: case BidiClass::RLO: case BidiClass::LRO: {
                const bool rtl = type == BidiClass::RLE || type == BidiClass::RLO;
                const int current = stack_level_[top];
                const int next = rtl ? (current + 1) | 1 : (current + 2) & ~1;
                levels_[ui] = static_cast<std::uint8_t>(current);
                if (next <= kMaxDepth && overflow_isolates == 0 && overflow_embeddings == 0) {
                    ++top;
                    stack_level_[top] = static_cast<std::uint8_t>(next);
                    stack_override_[top] = type == BidiClass::RLO ? BidiClass::R : type == BidiClass::LRO ? BidiClass::L : BidiClass::ON;
                    stack_isolate_[top] = false;
                } else if (overflow_isolates == 0) {
                    ++overflow_embeddings;
                }
                break;
            }
            case BidiClass::RLI: case BidiClass::LRI: case BidiClass::FSI: {
                levels_[ui] = stack_level_[top];
                if (stack_override_[top] != BidiClass::ON) types_[ui] = stack_override_[top];
                bool rtl = type == BidiClass::RLI;
                if (type == BidiClass::FSI) {
                    const int end = matching_pdi_[ui] >= 0 ? matching_pdi_[ui] : count_;
                    rtl = first_strong(i + 1, end, true) == 1;
                }
                const int current = stack_level_[top];
                const int next = rtl ? (current + 1) | 1 : (current + 2) & ~1;
                if (next <= kMaxDepth && overflow_isolates == 0 && overflow_embeddings == 0) {
                    ++valid_isolates;
                    ++top;
                    stack_level_[top] = static_cast<std::uint8_t>(next);
                    stack_override_[top] = BidiClass::ON;
                    stack_isolate_[top] = true;
                } else {
                    ++overflow_isolates;
                }
                break;
            }
            case BidiClass::PDI: {
                if (overflow_isolates > 0) --overflow_isolates;
                else if (valid_isolates > 0) {
                    overflow_embeddings = 0;
                    while (!stack_isolate_[top]) --top;
                    --top;
                    --valid_isolates;
                }
                levels_[ui] = stack_level_[top];
                if (stack_override_[top] != BidiClass::ON) types_[ui] = stack_override_[top];
                break;
            }
            case BidiClass::PDF: {
                if (overflow_isolates > 0) {}
                else if (overflow_embeddings > 0) --overflow_embeddings;
                else if (!stack_isolate_[top] && top > 0) --top;
                levels_[ui] = stack_level_[top];
                break;
            }
            case BidiClass::B: levels_[ui] = paragraph_level_; break;
            case BidiClass::BN: levels_[ui] = stack_level_[top]; break;
            default:
                levels_[ui] = stack_level_[top];
                if (stack_override_[top] != BidiClass::ON) types_[ui] = stack_override_[top];
                break;
        }
    }
}

// X9: the positions that take part in the remaining rules.
void BidiResolver::resolve_retained() {
    retained_count_ = 0;
    for (int i = 0; i < count_; ++i) if (!is_removed(initial_[i])) retained_[static_cast<std::size_t>(retained_count_++)] = i;
}

// X10 and W1-I2 per isolating run sequence.
void BidiResolver::resolve_sequences() {
    if (retained_count_ == 0) return;
    run_start_.clear();
    run_end_.clear();
    int start = 0;
    for (int k = 1; k <= retained_count_; ++k) {
        if (k == retained_count_ || levels_[static_cast<std::size_t>(retained_[static_cast<std::size_t>(k)])] != levels_[static_cast<std::size_t>(retained_[static_cast<std::size_t>(k - 1)])]) {
            const int run = static_cast<int>(run_start_.size());
            run_start_.push_back(start);
            run_end_.push_back(k);
            for (int j = start; j < k; ++j) run_of_position_[static_cast<std::size_t>(retained_[static_cast<std::size_t>(j)])] = run;
            start = k;
        }
    }
    const int runs = static_cast<int>(run_start_.size());
    int last_run = 0;
    for (int r = 0; r < runs; ++r) {
        const int first = retained_[static_cast<std::size_t>(run_start_[static_cast<std::size_t>(r)])];
        if (initial_[first] == BidiClass::PDI && matching_initiator_[static_cast<std::size_t>(first)] >= 0) continue;  // continues the sequence of its initiator
        int length = 0;
        int run = r;
        while (true) {
            for (int k = run_start_[static_cast<std::size_t>(run)]; k < run_end_[static_cast<std::size_t>(run)]; ++k) sequence_[static_cast<std::size_t>(length++)] = retained_[static_cast<std::size_t>(k)];
            last_run = run;
            const int last = retained_[static_cast<std::size_t>(run_end_[static_cast<std::size_t>(run)] - 1)];
            if (is_isolate_initiator(initial_[last]) && matching_pdi_[static_cast<std::size_t>(last)] >= 0) {
                const int pdi = matching_pdi_[static_cast<std::size_t>(last)];
                if (is_removed(initial_[pdi])) break;
                const int next = run_of_position_[static_cast<std::size_t>(pdi)];
                if (retained_[static_cast<std::size_t>(run_start_[static_cast<std::size_t>(next)])] != pdi) break;
                run = next;
                continue;
            }
            break;
        }
        resolve_sequence(length, run_start_[static_cast<std::size_t>(r)], run_end_[static_cast<std::size_t>(last_run)] - 1);
    }
}

void BidiResolver::resolve_sequence(int length, int first_retained_index, int last_retained_index) {
    const int first_pos = sequence_[0];
    const int last_pos = sequence_[static_cast<std::size_t>(length - 1)];
    const std::uint8_t level = explicit_levels_[static_cast<std::size_t>(first_pos)];

    // sos / eos (embedding levels from the explicit rules).
    const int before = first_retained_index > 0 ? explicit_levels_[static_cast<std::size_t>(retained_[static_cast<std::size_t>(first_retained_index - 1)])] : paragraph_level_;
    const BidiClass sos = level_direction(std::max<int>(level, before));
    int after = paragraph_level_;
    if (!is_isolate_initiator(initial_[last_pos]) && last_retained_index + 1 < retained_count_) after = explicit_levels_[static_cast<std::size_t>(retained_[static_cast<std::size_t>(last_retained_index + 1)])];
    const BidiClass eos = level_direction(std::max<int>(level, after));

    BidiClass* t = sequence_types_.data();
    for (int k = 0; k < length; ++k) t[k] = types_[static_cast<std::size_t>(sequence_[static_cast<std::size_t>(k)])];

    // W1.
    for (int k = 0; k < length; ++k) {
        if (t[k] != BidiClass::NSM) continue;
        if (k == 0) t[k] = sos;
        else { const BidiClass previous = t[k - 1]; t[k] = is_isolate_initiator(previous) || previous == BidiClass::PDI ? BidiClass::ON : previous; }
    }
    // W2, W3.
    BidiClass last_strong = sos;
    for (int k = 0; k < length; ++k) {
        const BidiClass type = t[k];
        if (type == BidiClass::L || type == BidiClass::R || type == BidiClass::AL) last_strong = type;
        else if (type == BidiClass::EN && last_strong == BidiClass::AL) t[k] = BidiClass::AN;
    }
    for (int k = 0; k < length; ++k) if (t[k] == BidiClass::AL) t[k] = BidiClass::R;
    // W4.
    for (int k = 1; k < length - 1; ++k) {
        const BidiClass type = t[k];
        if (type != BidiClass::ES && type != BidiClass::CS) continue;
        const BidiClass previous = t[k - 1], next = t[k + 1];
        if (previous == BidiClass::EN && next == BidiClass::EN) t[k] = BidiClass::EN;
        else if (type == BidiClass::CS && previous == BidiClass::AN && next == BidiClass::AN) t[k] = BidiClass::AN;
    }
    // W5.
    for (int k = 0; k < length; ++k) {
        if (t[k] != BidiClass::ET) continue;
        int end = k;
        while (end < length && t[end] == BidiClass::ET) ++end;
        const bool adjacent = (k > 0 && t[k - 1] == BidiClass::EN) || (end < length && t[end] == BidiClass::EN);
        if (adjacent) for (int j = k; j < end; ++j) t[j] = BidiClass::EN;
        k = end - 1;
    }
    // W6.
    for (int k = 0; k < length; ++k) { const BidiClass type = t[k]; if (type == BidiClass::ES || type == BidiClass::ET || type == BidiClass::CS) t[k] = BidiClass::ON; }
    // W7.
    last_strong = sos;
    for (int k = 0; k < length; ++k) {
        const BidiClass type = t[k];
        if (type == BidiClass::L || type == BidiClass::R) last_strong = type;
        else if (type == BidiClass::EN && last_strong == BidiClass::L) t[k] = BidiClass::L;
    }
    const BidiClass embedding = level_direction(level);
    // N0.
    if (code_points_ != nullptr) resolve_brackets(length, sos, embedding);
    // N1, N2.
    for (int k = 0; k < length; ++k) {
        if (!is_neutral_or_isolate(t[k])) continue;
        int end = k;
        while (end < length && is_neutral_or_isolate(t[end])) ++end;
        const BidiClass leading = k == 0 ? sos : strong_for_neutrals(t[k - 1]);
        const BidiClass trailing = end == length ? eos : strong_for_neutrals(t[end]);
        const BidiClass resolved = leading == trailing ? leading : embedding;
        for (int j = k; j < end; ++j) t[j] = resolved;
        k = end - 1;
    }
    // I1, I2.
    for (int k = 0; k < length; ++k) {
        const std::size_t position = static_cast<std::size_t>(sequence_[static_cast<std::size_t>(k)]);
        const BidiClass type = t[k];
        types_[position] = type;
        if ((level & 1) == 0) {
            if (type == BidiClass::R) levels_[position] = static_cast<std::uint8_t>(level + 1);
            else if (type == BidiClass::AN || type == BidiClass::EN) levels_[position] = static_cast<std::uint8_t>(level + 2);
            else levels_[position] = level;
        } else {
            levels_[position] = type == BidiClass::L || type == BidiClass::EN || type == BidiClass::AN ? static_cast<std::uint8_t>(level + 1) : level;
        }
    }
}

// BD16 + N0 on the current sequence (sequence_types_).
void BidiResolver::resolve_brackets(int length, BidiClass sos, BidiClass embedding) {
    BidiClass* t = sequence_types_.data();
    int depth = 0;
    pair_open_.clear();
    pair_close_.clear();
    for (int k = 0; k < length; ++k) {
        if (t[k] != BidiClass::ON) continue;
        const char32_t cp = code_points_[sequence_[static_cast<std::size_t>(k)]];
        char32_t pair = 0;
        const int kind = paired_bracket(cp, pair);
        if (kind == 1) {
            if (depth == kMaxBracketStack) break;
            bracket_stack_position_[depth] = k;
            bracket_stack_closer_[depth] = canonical_bracket(pair);
            ++depth;
        } else if (kind == 2) {
            const char32_t closer = canonical_bracket(cp);
            for (int s = depth - 1; s >= 0; --s) {
                if (bracket_stack_closer_[s] != closer) continue;
                pair_open_.push_back(bracket_stack_position_[s]);
                pair_close_.push_back(k);
                depth = s;
                break;
            }
        }
    }
    const std::size_t pairs = pair_open_.size();
    if (pairs == 0) return;
    std::vector<std::size_t>& idx = pair_order_;
    idx.resize(pairs);
    std::iota(idx.begin(), idx.end(), 0);
    std::sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return pair_open_[a] < pair_open_[b]; });
    const BidiClass opposite = embedding == BidiClass::L ? BidiClass::R : BidiClass::L;
    for (const std::size_t p : idx) {
        const int open = pair_open_[p], close = pair_close_[p];
        bool found_embedding = false, found_opposite = false;
        for (int k = open + 1; k < close; ++k) {
            const BidiClass strong = strong_for_brackets(t[k]);
            if (strong == embedding) { found_embedding = true; break; }
            if (strong == opposite) found_opposite = true;
        }
        BidiClass resolved;
        if (found_embedding) resolved = embedding;
        else if (found_opposite) {
            BidiClass context = sos;
            for (int k = open - 1; k >= 0; --k) { const BidiClass strong = strong_for_brackets(t[k]); if (strong == BidiClass::L || strong == BidiClass::R) { context = strong; break; } }
            resolved = context == opposite ? opposite : embedding;
        } else continue;
        t[open] = resolved;
        t[close] = resolved;
        for (int k = open + 1; k < length && initial_[sequence_[static_cast<std::size_t>(k)]] == BidiClass::NSM; ++k) t[k] = resolved;
        for (int k = close + 1; k < length && initial_[sequence_[static_cast<std::size_t>(k)]] == BidiClass::NSM; ++k) t[k] = resolved;
    }
}

namespace {
template <class T> std::size_t held(const std::vector<T>& v) noexcept { return v.capacity() * sizeof(T); }
template <class T> void cap(std::vector<T>& v, std::size_t limit) {
    if (v.capacity() <= limit) return;
    std::vector<T> kept;
    kept.reserve(limit);
    v.swap(kept);
}
}  // namespace

std::size_t BidiResolver::bytes() const noexcept {
    return held(types_) + held(levels_) + held(explicit_levels_) + held(matching_pdi_) + held(matching_initiator_) + held(retained_) + held(run_start_) + held(run_end_) +
           held(run_of_position_) + held(sequence_) + held(sequence_types_) + held(pair_open_) + held(pair_close_) + held(pair_order_);
}

void BidiResolver::shrink_to(std::size_t code_points) noexcept {
    const std::size_t limit = code_points + 1;
    cap(types_, limit); cap(levels_, limit); cap(explicit_levels_, limit); cap(matching_pdi_, limit); cap(matching_initiator_, limit); cap(retained_, limit);
    cap(run_start_, limit); cap(run_end_, limit); cap(run_of_position_, limit); cap(sequence_, limit); cap(sequence_types_, limit);
    cap(pair_open_, limit); cap(pair_close_, limit); cap(pair_order_, limit);
}

void BidiResolver::assign_removed_levels() {
    std::uint8_t previous = paragraph_level_;
    for (int i = 0; i < count_; ++i) {
        if (is_removed(initial_[i])) levels_[static_cast<std::size_t>(i)] = previous;
        else previous = levels_[static_cast<std::size_t>(i)];
    }
}

void BidiResolver::reorder(const std::uint8_t* line_levels, int length, int* order) {
    std::uint8_t highest = 0, lowest_odd = 0xFF;
    for (int i = 0; i < length; ++i) {
        order[i] = i;
        const std::uint8_t level = line_levels[i];
        if (level > highest) highest = level;
        if ((level & 1) != 0 && level < lowest_odd) lowest_odd = level;
    }
    for (int level = highest; level >= lowest_odd && level > 0; --level) {
        for (int i = 0; i < length; ++i) {
            if (line_levels[order[i]] < level) continue;
            int end = i;
            while (end < length && line_levels[order[end]] >= level) ++end;
            std::reverse(order + i, order + end);
            i = end;
        }
    }
}

}  // namespace jage::text
