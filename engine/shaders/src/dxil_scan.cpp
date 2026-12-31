#include "jage/shaders/compiler.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace jage::shaders {
namespace {

// LLVM 3.7 bitstream (the DXIL part's bitcode): fixed and VBR fields read from the low bit of little-endian bytes.
class Bits {
public:
    Bits(const std::uint8_t* data, std::size_t bytes) : data_(data), bits_(bytes * 8u) {}
    [[nodiscard]] bool ok() const { return ok_; }
    [[nodiscard]] bool at_end() const { return pos_ >= bits_; }
    [[nodiscard]] std::size_t left() const { return pos_ < bits_ ? bits_ - pos_ : 0u; }
    std::uint64_t fixed(unsigned width) {
        if (width > 64u) { ok_ = false; return 0; }
        std::uint64_t v = 0;
        for (unsigned i = 0; i < width; ++i) {
            if (pos_ >= bits_) { ok_ = false; return 0; }
            v |= static_cast<std::uint64_t>((data_[pos_ >> 3u] >> (pos_ & 7u)) & 1u) << i;
            ++pos_;
        }
        return v;
    }
    std::uint64_t vbr(unsigned width) {
        if (width < 2u || width > 32u) { ok_ = false; return 0; }
        const std::uint64_t high = 1ull << (width - 1u);
        std::uint64_t v = 0;
        for (unsigned shift = 0; ok_ && shift < 64u; shift += width - 1u) {
            const std::uint64_t chunk = fixed(width);
            v |= (chunk & (high - 1u)) << shift;
            if ((chunk & high) == 0u) return v;
        }
        ok_ = false;
        return 0;
    }
    void align32() { pos_ = (pos_ + 31u) & ~static_cast<std::size_t>(31u); if (pos_ > bits_) ok_ = false; }
    void skip(std::size_t n) { pos_ += n; if (pos_ > bits_) ok_ = false; }

private:
    const std::uint8_t* data_;
    std::size_t bits_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

struct AbbrevOp {
    enum Kind : std::uint8_t { Literal, Fixed, Vbr, Array, Char6, Blob } kind = Literal;
    std::uint64_t value = 0;  // the literal, or the width
};
using Abbrev = std::vector<AbbrevOp>;

constexpr unsigned kBlockInfo = 0, kModule = 8, kFunction = 12, kTypes = 17;
constexpr unsigned kEndBlock = 0, kEnterBlock = 1, kDefineAbbrev = 2, kUnabbreviated = 3;
constexpr std::uint64_t kInstAlloca = 19, kExplicitTypeFlag = 1ull << 6u;

bool read_abbrev(Bits& b, Abbrev& out) {
    const std::uint64_t n = b.vbr(5);
    for (std::uint64_t i = 0; b.ok() && i < n; ++i) {
        AbbrevOp op;
        if (b.fixed(1) != 0u) { op.kind = AbbrevOp::Literal; op.value = b.vbr(8); out.push_back(op); continue; }
        const std::uint64_t e = b.fixed(3);
        if (e == 1u || e == 2u) {
            op.kind = e == 1u ? AbbrevOp::Fixed : AbbrevOp::Vbr;
            op.value = b.vbr(5);
            if (op.kind == AbbrevOp::Fixed ? op.value > 64u : op.value == 1u || op.value > 32u) return false;
        }
        else if (e == 3u) op.kind = AbbrevOp::Array;
        else if (e == 4u) op.kind = AbbrevOp::Char6;
        else if (e == 5u) op.kind = AbbrevOp::Blob;
        else return false;
        out.push_back(op);
    }
    return b.ok() && !out.empty();
}

std::uint64_t read_scalar(Bits& b, const AbbrevOp& op) {
    switch (op.kind) {
        case AbbrevOp::Literal: return op.value;
        case AbbrevOp::Fixed: return op.value == 0u ? 0u : b.fixed(static_cast<unsigned>(op.value));
        case AbbrevOp::Vbr: return op.value == 0u ? 0u : b.vbr(static_cast<unsigned>(op.value));
        case AbbrevOp::Char6: return b.fixed(6);
        default: return 0;
    }
}

// One record by its abbreviation: code first, then the operands (a blob's bytes are skipped).
bool read_abbreviated(Bits& b, const Abbrev& a, std::vector<std::uint64_t>& rec) {
    for (std::size_t i = 0; b.ok() && i < a.size(); ++i) {
        const AbbrevOp& op = a[i];
        if (op.kind == AbbrevOp::Array) {
            if (i + 1u >= a.size()) return false;
            const AbbrevOp& e = a[i + 1u];
            // an element that reads no bits would let a corrupt count run without end
            const std::uint64_t width = e.kind == AbbrevOp::Char6 ? 6u : (e.kind == AbbrevOp::Fixed || e.kind == AbbrevOp::Vbr) ? e.value : 0u;
            if (width == 0u) return false;
            const std::uint64_t n = b.vbr(6);
            if (n > b.left() / width) return false;
            for (std::uint64_t k = 0; b.ok() && k < n; ++k) rec.push_back(read_scalar(b, e));
            ++i;
        } else if (op.kind == AbbrevOp::Blob) {
            const std::uint64_t n = b.vbr(6);
            if (n > b.left() / 8u) return false;
            b.align32();
            b.skip(static_cast<std::size_t>(n) * 8u);
            b.align32();
        } else {
            rec.push_back(read_scalar(b, op));
        }
    }
    return b.ok() && !rec.empty();
}

std::string type_name(const std::vector<std::vector<std::uint64_t>>& types, std::uint64_t id, int depth = 0) {
    if (id >= types.size() || depth > 8) return "?";
    const std::vector<std::uint64_t>& t = types[static_cast<std::size_t>(id)];
    switch (t[0]) {
        case 3: return "float";
        case 4: return "double";
        case 10: return "half";
        case 7: return t.size() > 1u ? "i" + std::to_string(t[1]) : "i?";
        case 11: return t.size() > 2u ? "[" + std::to_string(t[1]) + " x " + type_name(types, t[2], depth + 1) + "]" : "[?]";
        case 12: return t.size() > 2u ? "<" + std::to_string(t[1]) + " x " + type_name(types, t[2], depth + 1) + ">" : "<?>";
        case 8: return t.size() > 1u ? type_name(types, t[1], depth + 1) + "*" : "?*";
        case 18: case 20: return "struct";
        default: return "type" + std::to_string(t[0]);
    }
}

}  // namespace

// LLVM 3.7 FUNCTION_BLOCK non-instruction records: DECLAREBLOCKS (1), DEBUG_LOC_OLD (32), DEBUG_LOC_AGAIN (33), DEBUG_LOC (35), OPERAND_BUNDLE (55).
bool is_function_instruction(std::uint64_t code) noexcept {
    return code != 1u && code != 32u && code != 33u && code != 35u && code != 55u;
}

bool dxil_metrics(std::span<const std::uint8_t> code, DxilMetrics& out, std::string& error) {
    out = DxilMetrics{};
    auto u32 = [&](std::size_t at) { std::uint32_t v = 0; std::memcpy(&v, code.data() + at, 4); return v; };
    if (code.size() < 32u || std::memcmp(code.data(), "DXBC", 4) != 0) { error = "not a DXIL container"; return false; }
    const std::uint32_t parts = u32(28);
    std::size_t bitcode = 0, bitcode_bytes = 0;
    for (std::uint32_t p = 0; p < parts && 32u + 4u * (p + 1u) <= code.size(); ++p) {
        const std::size_t at = u32(32u + 4u * p);
        if (at + 8u + 24u > code.size() || std::memcmp(code.data() + at, "DXIL", 4) != 0) continue;
        const std::size_t program = at + 8u;  // ProgramVersion, SizeInUint32, then the bitcode header: magic, version, offset, size
        if (std::memcmp(code.data() + program + 8u, "DXIL", 4) != 0) continue;
        bitcode = program + 8u + u32(program + 16u);
        bitcode_bytes = u32(program + 20u);
        break;
    }
    if (bitcode == 0u || bitcode + bitcode_bytes > code.size() || bitcode_bytes < 8u ||
        std::memcmp(code.data() + bitcode, "BC\xC0\xDE", 4) != 0) { error = "the container holds no DXIL bitcode"; return false; }
    out.bytes = code.size();
    out.bitcode_bytes = bitcode_bytes;
    Bits b(code.data() + bitcode + 4u, bitcode_bytes - 4u);
    struct Scope { unsigned id; unsigned width; std::vector<Abbrev> abbrevs; };
    std::vector<Scope> stack{{~0u, 2u, {}}};
    std::vector<std::pair<unsigned, Abbrev>> info;  // BLOCKINFO's abbreviations by block id
    std::vector<std::vector<std::uint64_t>> types;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> allocas;  // type operand, align operand
    unsigned info_block = ~0u;
    std::vector<std::uint64_t> rec;
    while (b.ok() && !b.at_end() && !stack.empty()) {
        Scope& s = stack.back();
        const std::uint64_t id = b.fixed(s.width);
        if (!b.ok()) break;
        if (id == kEndBlock) {
            if (stack.size() == 1u) break;
            b.align32();
            stack.pop_back();
            continue;
        }
        if (id == kEnterBlock) {
            const unsigned block = static_cast<unsigned>(b.vbr(8));
            const unsigned width = static_cast<unsigned>(b.vbr(4));
            b.align32();
            const std::uint64_t words = b.fixed(32);
            const bool wanted = block == kBlockInfo || block == kModule || block == kFunction || block == kTypes;
            if (!wanted || width == 0u || width > 32u) { b.skip(static_cast<std::size_t>(words) * 32u); continue; }
            Scope next{block, width, {}};
            for (const auto& [bid, a] : info) if (bid == block) next.abbrevs.push_back(a);
            stack.push_back(std::move(next));
            continue;
        }
        if (id == kDefineAbbrev) {
            Abbrev a;
            if (!read_abbrev(b, a)) { error = "an abbreviation the DXIL bitcode cannot define"; return false; }
            if (s.id == kBlockInfo) info.emplace_back(info_block, std::move(a));
            else s.abbrevs.push_back(std::move(a));
            continue;
        }
        rec.clear();
        if (id == kUnabbreviated) {
            rec.push_back(b.vbr(6));
            const std::uint64_t n = b.vbr(6);
            for (std::uint64_t i = 0; b.ok() && i < n; ++i) rec.push_back(b.vbr(6));
        } else if (id - 4u < s.abbrevs.size()) {
            if (!read_abbreviated(b, s.abbrevs[static_cast<std::size_t>(id - 4u)], rec)) { error = "a record the DXIL bitcode cannot read"; return false; }
        } else {
            error = "an abbreviation the bitcode never defined";
            return false;
        }
        if (s.id == kBlockInfo && rec[0] == 1u && rec.size() > 1u) info_block = static_cast<unsigned>(rec[1]);
        else if (s.id == kTypes && rec[0] != 1u && rec[0] != 19u) types.push_back(rec);
        else if (s.id == kFunction) {
            if (is_function_instruction(rec[0])) ++out.instructions;
            if (rec[0] == kInstAlloca && rec.size() >= 5u) allocas.emplace_back(rec[1], rec[4]);
        }
    }
    if (!b.ok()) { error = "the DXIL bitcode ends inside a record"; return false; }
    if (stack.size() != 1u) { error = "the DXIL bitcode ends inside a block"; return false; }
    for (const auto& [type, align] : allocas) {
        // without the explicit-type flag the operand is the pointer's type
        std::uint64_t t = type;
        if ((align & kExplicitTypeFlag) == 0u && t < types.size() && types[static_cast<std::size_t>(t)][0] == 8u && types[static_cast<std::size_t>(t)].size() > 1u) t = types[static_cast<std::size_t>(t)][1];
        out.indexable_arrays.push_back(type_name(types, t));
    }
    error.clear();
    return true;
}

bool dxil_indexable_arrays(std::span<const std::uint8_t> code, std::vector<std::string>& arrays, std::string& error) {
    arrays.clear();
    DxilMetrics m;
    if (!dxil_metrics(code, m, error)) return false;
    arrays = std::move(m.indexable_arrays);
    return true;
}

}  // namespace jage::shaders
