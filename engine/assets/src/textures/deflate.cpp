// The deflate of archives (manual 28, "Export packages"): lazy LZ77 over hash chains, dynamic Huffman blocks cut where the symbols' statistics change.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "deflate_tables.hpp"
#include "jage/assets/image.hpp"

namespace jage::assets {
namespace {

constexpr std::size_t kWindow = 32768, kMinMatch = 3, kMaxMatch = 258, kChain = 4096, kGoodMatch = 32, kFarThree = 4096, kPieceTokens = 8192;
constexpr std::size_t kLiterals = 286, kDistances = 30, kEndOfBlock = 256;
constexpr std::uint32_t kHashBits = 15;

constexpr std::array<std::uint8_t, kMaxMatch + 1> kLengthCode = [] {
    std::array<std::uint8_t, kMaxMatch + 1> t{};
    for (std::size_t len = kMinMatch, code = 0; len <= kMaxMatch; ++len) {
        while (code + 1 < 29 && kLenBase[code + 1] <= len) ++code;
        t[len] = static_cast<std::uint8_t>(code);
    }
    return t;
}();

std::uint32_t distance_code(std::uint32_t distance) noexcept {
    const std::uint32_t d = distance - 1;
    if (d < 4) return d;
    const std::uint32_t top = 31u - static_cast<std::uint32_t>(std::countl_zero(d));
    return 2 * top + ((d >> (top - 1)) & 1u);
}

struct Token {
    std::uint16_t length;  // 0: a literal
    std::uint16_t value;   // the literal, or the distance
};

struct Histogram {
    std::array<std::uint32_t, kLiterals> literal{};
    std::array<std::uint32_t, kDistances> distance{};
    std::uint64_t extra_bits = 0;
    void add(const Token& t) noexcept {
        if (t.length == 0) { ++literal[t.value]; return; }
        const std::uint32_t lc = kLengthCode[t.length], dc = distance_code(t.value);
        ++literal[257 + lc];
        ++distance[dc];
        extra_bits += kLenExtra[lc] + kDistExtra[dc];
    }
    void add(const Histogram& o) noexcept {
        for (std::size_t i = 0; i < kLiterals; ++i) literal[i] += o.literal[i];
        for (std::size_t i = 0; i < kDistances; ++i) distance[i] += o.distance[i];
        extra_bits += o.extra_bits;
    }
};

// Huffman code lengths of at most `limit` bits; ties go by symbol, so the same counts give the same code everywhere.
void code_lengths(std::span<const std::uint32_t> counts, std::uint32_t limit, std::span<std::uint8_t> lengths) {
    std::fill(lengths.begin(), lengths.end(), std::uint8_t{0});
    struct Leaf { std::uint32_t count; std::uint32_t symbol; };
    std::array<Leaf, kLiterals> leaves;
    std::size_t n = 0;
    for (std::size_t i = 0; i < counts.size(); ++i) if (counts[i] != 0) leaves[n++] = Leaf{counts[i], static_cast<std::uint32_t>(i)};
    if (n == 0) return;
    if (n == 1) { lengths[leaves[0].symbol] = 1; return; }
    std::sort(leaves.begin(), leaves.begin() + static_cast<std::ptrdiff_t>(n), [](const Leaf& a, const Leaf& b) { return a.count != b.count ? a.count < b.count : a.symbol < b.symbol; });
    // two sorted queues: the leaves and the nodes made from them
    std::array<std::uint64_t, 2 * kLiterals> weight;
    std::array<std::uint32_t, 2 * kLiterals> parent, depth;
    for (std::size_t i = 0; i < n; ++i) weight[i] = leaves[i].count;
    std::size_t leaf = 0, node = n;
    for (std::size_t made = n; made < 2 * n - 1; ++made) {
        const auto lightest = [&] { return leaf < n && (node == made || weight[leaf] <= weight[node]) ? leaf++ : node++; };
        const std::size_t a = lightest(), b = lightest();
        weight[made] = weight[a] + weight[b];
        parent[a] = parent[b] = static_cast<std::uint32_t>(made);
    }
    std::array<std::uint32_t, kLiterals> of_length{};
    depth[2 * n - 2] = 0;
    for (std::size_t i = 2 * n - 2; i-- > 0;) {
        depth[i] = depth[parent[i]] + 1;
        if (i < n) ++of_length[std::min(depth[i], limit)];
    }
    // a code cut to the limit is over full: a longest leaf goes and a shorter one splits until it fits
    std::uint64_t full = 0;
    for (std::uint32_t l = 1; l <= limit; ++l) full += static_cast<std::uint64_t>(of_length[l]) << (limit - l);
    while (full > (std::uint64_t{1} << limit)) {
        --of_length[limit];
        for (std::uint32_t l = limit - 1; l > 0; --l)
            if (of_length[l] != 0) { --of_length[l]; of_length[l + 1] += 2; break; }
        --full;
    }
    std::size_t next = 0;
    for (std::uint32_t l = limit; l > 0; --l)
        for (std::uint32_t k = 0; k < of_length[l]; ++k) lengths[leaves[next++].symbol] = static_cast<std::uint8_t>(l);
}

// The code of a set of lengths, bits already in the order they are written.
void codes_of(std::span<const std::uint8_t> lengths, std::span<std::uint16_t> codes) {
    std::array<std::uint32_t, 17> of_length{}, next{};
    for (const std::uint8_t l : lengths) if (l != 0) ++of_length[l];
    for (std::size_t l = 1; l < next.size(); ++l) next[l] = (next[l - 1] + of_length[l - 1]) << 1;
    for (std::size_t i = 0; i < lengths.size(); ++i) {
        codes[i] = 0;
        if (lengths[i] == 0) continue;
        const std::uint32_t code = next[lengths[i]]++;
        std::uint32_t reversed = 0;
        for (std::uint32_t b = 0; b < lengths[i]; ++b) reversed |= ((code >> b) & 1u) << (lengths[i] - 1u - b);
        codes[i] = static_cast<std::uint16_t>(reversed);
    }
}

struct Bits {
    std::vector<std::uint8_t> out;
    std::uint64_t acc = 0;
    std::uint32_t held = 0;
    void put(std::uint32_t value, std::uint32_t count) {
        acc |= static_cast<std::uint64_t>(value) << held;
        held += count;
        while (held >= 8) { out.push_back(static_cast<std::uint8_t>(acc)); acc >>= 8; held -= 8; }
    }
    void finish() { if (held > 0) { out.push_back(static_cast<std::uint8_t>(acc)); acc = 0; held = 0; } }
};

struct CodeLengthSymbol { std::uint8_t symbol, extra_bits, extra; };

// A block's two codes and its header, with the size the block takes in bits.
struct BlockCode {
    std::array<std::uint8_t, 288> literal{};
    std::array<std::uint8_t, kDistances> distance{};
    std::vector<CodeLengthSymbol> header;
    std::array<std::uint8_t, 19> header_lengths{};
    std::uint32_t literals = 0, distances = 0, header_codes = 0;
    std::uint64_t bits = 0;
    bool fixed = false;
};

constexpr std::uint8_t kHeaderOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

std::uint64_t symbol_bits(const Histogram& h, const BlockCode& c) {
    std::uint64_t bits = h.extra_bits;
    for (std::size_t i = 0; i < kLiterals; ++i) bits += static_cast<std::uint64_t>(h.literal[i]) * c.literal[i];
    for (std::size_t i = 0; i < kDistances; ++i) bits += static_cast<std::uint64_t>(h.distance[i]) * c.distance[i];
    return bits;
}

BlockCode block_code(const Histogram& counted) {
    Histogram h = counted;
    h.literal[kEndOfBlock] = 1;
    BlockCode c;
    code_lengths(h.literal, 15, std::span<std::uint8_t>(c.literal).first(kLiterals));
    code_lengths(h.distance, 15, c.distance);
    if (std::all_of(c.distance.begin(), c.distance.end(), [](std::uint8_t l) { return l == 0; })) c.distance[0] = 1;  // a reader may want one distance code
    c.literals = kLiterals;
    while (c.literals > 257 && c.literal[c.literals - 1] == 0) --c.literals;
    c.distances = kDistances;
    while (c.distances > 1 && c.distance[c.distances - 1] == 0) --c.distances;
    std::vector<std::uint8_t> all(c.literal.data(), c.literal.data() + c.literals);
    all.insert(all.end(), c.distance.data(), c.distance.data() + c.distances);
    for (std::size_t i = 0; i < all.size();) {
        std::size_t run = 1;
        while (i + run < all.size() && all[i + run] == all[i]) ++run;
        std::size_t left = run;
        if (all[i] == 0) {
            while (left >= 11) { const std::size_t k = std::min<std::size_t>(left, 138); c.header.push_back({18, 7, static_cast<std::uint8_t>(k - 11)}); left -= k; }
            if (left >= 3) { c.header.push_back({17, 3, static_cast<std::uint8_t>(left - 3)}); left = 0; }
        } else {
            c.header.push_back({all[i], 0, 0});
            --left;
            while (left >= 3) { const std::size_t k = std::min<std::size_t>(left, 6); c.header.push_back({16, 2, static_cast<std::uint8_t>(k - 3)}); left -= k; }
        }
        for (; left > 0; --left) c.header.push_back({all[i], 0, 0});
        i += run;
    }
    std::array<std::uint32_t, 19> counts{};
    for (const CodeLengthSymbol& s : c.header) ++counts[s.symbol];
    code_lengths(counts, 7, c.header_lengths);
    c.header_codes = 19;
    while (c.header_codes > 4 && c.header_lengths[kHeaderOrder[c.header_codes - 1]] == 0) --c.header_codes;
    c.bits = 3 + 14 + 3 * c.header_codes + symbol_bits(h, c);
    for (const CodeLengthSymbol& s : c.header) c.bits += c.header_lengths[s.symbol] + s.extra_bits;
    BlockCode plain;
    for (std::size_t i = 0; i < plain.literal.size(); ++i) plain.literal[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    plain.distance.fill(5);
    plain.fixed = true;
    plain.bits = 3 + symbol_bits(h, plain);
    return plain.bits <= c.bits ? plain : c;
}

void write_block(Bits& w, std::span<const Token> tokens, const BlockCode& c, bool last) {
    std::array<std::uint16_t, 288> literal{};
    std::array<std::uint16_t, kDistances> distance{};
    codes_of(c.literal, literal);
    codes_of(c.distance, distance);
    w.put(last ? 1 : 0, 1);
    w.put(c.fixed ? 1 : 2, 2);
    if (!c.fixed) {
        std::array<std::uint16_t, 19> header{};
        codes_of(c.header_lengths, header);
        w.put(c.literals - 257, 5);
        w.put(c.distances - 1, 5);
        w.put(c.header_codes - 4, 4);
        for (std::uint32_t i = 0; i < c.header_codes; ++i) w.put(c.header_lengths[kHeaderOrder[i]], 3);
        for (const CodeLengthSymbol& s : c.header) {
            w.put(header[s.symbol], c.header_lengths[s.symbol]);
            if (s.extra_bits != 0) w.put(s.extra, s.extra_bits);
        }
    }
    for (const Token& t : tokens) {
        if (t.length == 0) { w.put(literal[t.value], c.literal[t.value]); continue; }
        const std::uint32_t lc = kLengthCode[t.length], dc = distance_code(t.value);
        w.put(literal[257 + lc], c.literal[257 + lc]);
        if (kLenExtra[lc] != 0) w.put(static_cast<std::uint32_t>(t.length) - kLenBase[lc], kLenExtra[lc]);
        w.put(distance[dc], c.distance[dc]);
        if (kDistExtra[dc] != 0) w.put(static_cast<std::uint32_t>(t.value) - kDistBase[dc], kDistExtra[dc]);
    }
    w.put(literal[kEndOfBlock], c.literal[kEndOfBlock]);
}

// Collects tokens into blocks: a piece joins the open block while one code for both is no larger than a code for each.
class Blocks {
public:
    void add(Token t) {
        piece_.add(t);
        tokens_.push_back(t);
        if (tokens_.size() - open_ == kPieceTokens) close_piece();
    }
    std::vector<std::uint8_t> finish() {
        if (tokens_.size() > open_ || open_ == 0) close_piece();
        write_block(w_, tokens_, code_, true);
        w_.finish();
        return std::move(w_.out);
    }

private:
    void close_piece() {
        if (open_ > 0) {
            Histogram both = block_;
            both.add(piece_);
            BlockCode joined = block_code(both), own = block_code(piece_);
            if (joined.bits <= code_.bits + own.bits) {
                block_ = both;
                code_ = std::move(joined);
            } else {
                write_block(w_, std::span<const Token>(tokens_).first(open_), code_, false);
                tokens_.erase(tokens_.begin(), tokens_.begin() + static_cast<std::ptrdiff_t>(open_));
                block_ = piece_;
                code_ = std::move(own);
            }
        } else {
            block_ = piece_;
            code_ = block_code(block_);
        }
        open_ = tokens_.size();
        piece_ = Histogram{};
    }

    Bits w_;
    std::vector<Token> tokens_;  // the open block's, then the piece's
    std::size_t open_ = 0;       // tokens of the open block
    Histogram block_, piece_;
    BlockCode code_;
};

struct Match { std::size_t length = 0, distance = 0; };

class Matcher {
public:
    explicit Matcher(std::span<const std::uint8_t> data) : data_(data), head_(std::size_t{1} << kHashBits, 0), previous_(kWindow, 0) {}
    void insert(std::size_t at) {
        if (at + kMinMatch > data_.size()) return;
        std::uint32_t& head = head_[hash(at)];
        previous_[at & (kWindow - 1)] = head;
        head = static_cast<std::uint32_t>(at + 1);
    }
    // the longest match longer than `beat`, the nearest of equal ones
    [[nodiscard]] Match longest(std::size_t at, std::size_t beat, std::size_t chain) const {
        Match best;
        const std::size_t most = std::min(kMaxMatch, data_.size() - at);
        std::size_t length = std::max(beat, kMinMatch - 1);
        if (most <= length) return best;
        const std::uint8_t* here = data_.data() + at;
        for (std::uint32_t next = head_[hash(at)]; next != 0 && chain > 0; --chain) {
            const std::size_t from = next - 1;
            if (from >= at || at - from > kWindow) break;
            const std::uint8_t* there = data_.data() + from;
            if (there[length] == here[length] && there[0] == here[0]) {
                const std::size_t same = equal_bytes(there, here, most);
                if (same > length) {
                    length = same;
                    best = Match{same, at - from};
                    if (same == most) break;
                }
            }
            const std::uint32_t older = previous_[from & (kWindow - 1)];
            if (older >= next) break;
            next = older;
        }
        if (best.length == kMinMatch && best.distance > kFarThree) best = Match{};
        return best;
    }

private:
    [[nodiscard]] std::size_t hash(std::size_t at) const noexcept {
        const std::uint32_t v = data_[at] | (static_cast<std::uint32_t>(data_[at + 1]) << 8) | (static_cast<std::uint32_t>(data_[at + 2]) << 16);
        return (v * 0x9E3779B1u) >> (32 - kHashBits);
    }
    static std::size_t equal_bytes(const std::uint8_t* a, const std::uint8_t* b, std::size_t most) noexcept {
        std::size_t n = 0;
        while (n + 8 <= most) {
            std::uint64_t x = 0, y = 0;
            std::memcpy(&x, a + n, 8);
            std::memcpy(&y, b + n, 8);
            if (x != y) break;
            n += 8;
        }
        while (n < most && a[n] == b[n]) ++n;
        return n;
    }

    std::span<const std::uint8_t> data_;
    std::vector<std::uint32_t> head_, previous_;  // positions plus one, 0 for none
};

}  // namespace

std::vector<std::uint8_t> deflate_small(std::span<const std::uint8_t> data) {
    Blocks blocks;
    Matcher matcher(data);
    Match held;  // the match at the byte before, whose literal waits until this byte's match is known
    bool waiting = false;
    std::size_t at = 0;
    while (at < data.size()) {
        Match found;
        if (held.length < kMaxMatch) found = matcher.longest(at, held.length, held.length >= kGoodMatch ? kChain / 4 : kChain);
        matcher.insert(at);
        if (held.length >= kMinMatch && found.length <= held.length) {
            blocks.add(Token{static_cast<std::uint16_t>(held.length), static_cast<std::uint16_t>(held.distance)});
            const std::size_t end = at - 1 + held.length;
            for (std::size_t i = at + 1; i < end; ++i) matcher.insert(i);
            at = end;
            held = Match{};
            waiting = false;
            continue;
        }
        if (waiting) blocks.add(Token{0, data[at - 1]});
        waiting = true;
        held = found;
        ++at;
    }
    if (waiting) blocks.add(Token{0, data[data.size() - 1]});
    return blocks.finish();
}

}  // namespace jage::assets
