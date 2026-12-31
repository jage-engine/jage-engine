#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

#include "jage/core/bounds.hpp"

// The bytes of a subsystem's snapshot section (manual 06, "Snapshot sections of subsystems"): packed values, counts and lists, read with a bound.
namespace jage::ecs {

struct SectionWriter {
    std::vector<std::uint8_t>& b;
    template <typename T> void put(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        b.insert(b.end(), p, p + sizeof(T));
    }
    void count(std::size_t n) { put(static_cast<std::uint32_t>(n)); }
    void blob(const std::vector<std::uint8_t>& x) {
        count(x.size());
        b.insert(b.end(), x.begin(), x.end());
    }
    // a count and the values, for types without padding
    template <typename T> void array(const std::vector<T>& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        count(v.size());
        const auto* p = reinterpret_cast<const std::uint8_t*>(v.data());
        b.insert(b.end(), p, p + v.size() * sizeof(T));
    }
};

// After the first read past the end every read fails. Size is the width sizes are reckoned in: a test reads as a 32-bit target does.
template <typename Size>
class BasicSectionReader {
public:
    explicit BasicSectionReader(std::span<const std::uint8_t> b) : b_(b) {}
    template <typename T> bool get(T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (!ok_ || sizeof(T) > b_.size() - at_) return fail();
        std::memcpy(&v, b_.data() + at_, sizeof(T));
        at_ += static_cast<Size>(sizeof(T));
        return true;
    }
    // a byte that is 0 or 1
    bool flag(bool& v) {
        std::uint8_t byte = 0;
        if (!get(byte) || byte > 1) return fail();
        v = byte != 0;
        return true;
    }
    // an enum of one byte up to its last value
    template <typename E> bool choice(E& v, E last) {
        static_assert(std::is_enum_v<E> && sizeof(E) == 1);
        std::uint8_t byte = 0;
        if (!get(byte) || byte > static_cast<std::uint8_t>(last)) return fail();
        v = static_cast<E>(byte);
        return true;
    }
    // a count of records of at least `each` bytes that the rest can hold
    bool count(std::uint32_t& n, Size each) { return get(n) && (core::in_bounds(static_cast<Size>(b_.size()), at_, static_cast<Size>(n), each) || fail()); }
    bool take(std::span<const std::uint8_t>& out, Size n) {
        if (!ok_ || n > b_.size() - at_) return fail();
        out = b_.subspan(at_, n);
        at_ += n;
        return true;
    }
    bool blob(std::span<const std::uint8_t>& out) {
        std::uint32_t n = 0;
        return get(n) && take(out, n);
    }
    template <typename T> bool array(std::vector<T>& out) {
        static_assert(std::is_trivially_copyable_v<T>);
        std::uint32_t n = 0;
        if (!count(n, static_cast<Size>(sizeof(T)))) return false;
        out.resize(n);
        if (n != 0) std::memcpy(out.data(), b_.data() + at_, n * sizeof(T));
        at_ += static_cast<Size>(n * sizeof(T));
        return true;
    }
    bool skip(Size n) { return (ok_ && n <= b_.size() - at_ && ((at_ += n), true)) || fail(); }
    [[nodiscard]] bool done() const noexcept { return ok_ && at_ == b_.size(); }
    [[nodiscard]] std::size_t at() const noexcept { return at_; }
private:
    bool fail() { ok_ = false; return false; }
    std::span<const std::uint8_t> b_;
    Size at_ = 0;
    bool ok_ = true;
};
using SectionReader = BasicSectionReader<std::size_t>;

}  // namespace jage::ecs
