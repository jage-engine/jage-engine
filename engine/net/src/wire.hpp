#pragma once
#include <cstdint>
#include <cstring>
#include <span>

// Bounds-checked little-endian and QUIC varint (RFC 9000 section 16) reading and writing.
namespace jage::net::wire {

class Writer {
public:
    explicit Writer(std::span<std::uint8_t> out) noexcept : out_(out) {}
    bool u8(std::uint8_t v) noexcept { if (left() < 1) return fail(); out_[at_++] = v; return true; }
    bool u16(std::uint16_t v) noexcept { return le(v, 2); }
    bool u32(std::uint32_t v) noexcept { return le(v, 4); }
    bool u64(std::uint64_t v) noexcept { return le(v, 8); }
    bool le(std::uint64_t v, std::size_t n) noexcept {
        if (left() < n) return fail();
        for (std::size_t i = 0; i < n; ++i) out_[at_++] = static_cast<std::uint8_t>(v >> (8 * i));
        return true;
    }
    bool be(std::uint64_t v, std::size_t n) noexcept {
        if (left() < n) return fail();
        for (std::size_t i = 0; i < n; ++i) out_[at_++] = static_cast<std::uint8_t>(v >> (8 * (n - 1 - i)));
        return true;
    }
    bool varint(std::uint64_t v) noexcept {
        if (v < (1ull << 6)) return be(v, 1);
        if (v < (1ull << 14)) return be(v | (1ull << 14), 2);
        if (v < (1ull << 30)) return be(v | (2ull << 30), 4);
        if (v < (1ull << 62)) return be(v | (3ull << 62), 8);
        return fail();
    }
    bool bytes(std::span<const std::uint8_t> b) noexcept {
        if (left() < b.size()) return fail();
        if (!b.empty()) std::memcpy(out_.data() + at_, b.data(), b.size());
        at_ += b.size();
        return true;
    }
    bool zeros(std::size_t n) noexcept {
        if (left() < n) return fail();
        std::memset(out_.data() + at_, 0, n);
        at_ += n;
        return true;
    }
    [[nodiscard]] std::size_t size() const noexcept { return at_; }
    [[nodiscard]] std::size_t left() const noexcept { return out_.size() - at_; }
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::uint8_t* data() noexcept { return out_.data(); }
    void rewind(std::size_t to) noexcept { at_ = to; ok_ = true; }
private:
    bool fail() noexcept { ok_ = false; return false; }
    std::span<std::uint8_t> out_;
    std::size_t at_ = 0;
    bool ok_ = true;
};

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> in) noexcept : in_(in) {}
    bool u8(std::uint8_t& v) noexcept { if (left() < 1) return fail(); v = in_[at_++]; return true; }
    bool u16(std::uint16_t& v) noexcept { std::uint64_t x = 0; if (!le(x, 2)) return false; v = static_cast<std::uint16_t>(x); return true; }
    bool u32(std::uint32_t& v) noexcept { std::uint64_t x = 0; if (!le(x, 4)) return false; v = static_cast<std::uint32_t>(x); return true; }
    bool u64(std::uint64_t& v) noexcept { return le(v, 8); }
    bool le(std::uint64_t& v, std::size_t n) noexcept {
        if (left() < n) return fail();
        v = 0;
        for (std::size_t i = 0; i < n; ++i) v |= std::uint64_t{in_[at_++]} << (8 * i);
        return true;
    }
    bool be(std::uint64_t& v, std::size_t n) noexcept {
        if (left() < n) return fail();
        v = 0;
        for (std::size_t i = 0; i < n; ++i) v = (v << 8) | in_[at_++];
        return true;
    }
    bool varint(std::uint64_t& v) noexcept {
        if (left() < 1) return fail();
        const std::size_t n = std::size_t{1} << (in_[at_] >> 6);
        if (!be(v, n)) return false;
        v &= (n == 8) ? 0x3fffffffffffffffull : ((1ull << (8 * n - 2)) - 1);
        return true;
    }
    bool bytes(std::span<const std::uint8_t>& out, std::size_t n) noexcept {
        if (left() < n) return fail();
        out = in_.subspan(at_, n);
        at_ += n;
        return true;
    }
    bool copy(std::span<std::uint8_t> out) noexcept {
        if (left() < out.size()) return fail();
        if (!out.empty()) std::memcpy(out.data(), in_.data() + at_, out.size());
        at_ += out.size();
        return true;
    }
    bool skip(std::size_t n) noexcept { if (left() < n) return fail(); at_ += n; return true; }
    [[nodiscard]] std::size_t left() const noexcept { return in_.size() - at_; }
    [[nodiscard]] std::size_t offset() const noexcept { return at_; }
    [[nodiscard]] bool ok() const noexcept { return ok_; }
private:
    bool fail() noexcept { ok_ = false; return false; }
    std::span<const std::uint8_t> in_;
    std::size_t at_ = 0;
    bool ok_ = true;
};

[[nodiscard]] constexpr std::size_t varint_size(std::uint64_t v) noexcept { return v < (1ull << 6) ? 1 : v < (1ull << 14) ? 2 : v < (1ull << 30) ? 4 : 8; }

inline void store_le32(std::uint8_t* p, std::uint32_t v) noexcept { for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i)); }
inline void store_le64(std::uint8_t* p, std::uint64_t v) noexcept { for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i)); }
[[nodiscard]] inline std::uint32_t load_le32(const std::uint8_t* p) noexcept { return std::uint32_t{p[0]} | std::uint32_t{p[1]} << 8 | std::uint32_t{p[2]} << 16 | std::uint32_t{p[3]} << 24; }

}  // namespace jage::net::wire
