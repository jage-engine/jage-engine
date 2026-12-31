#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/vec3d.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::schema {

// The field value types; the math library and the C# structs keep exactly these layouts.
struct Vec2 { float x = 0, y = 0; };
struct Vec3 { float x = 0, y = 0, z = 0; };
struct Vec4 { float x = 0, y = 0, z = 0, w = 0; };
struct Quat { float x = 0, y = 0, z = 0, w = 1; };
struct Color { float r = 1, g = 1, b = 1, a = 1; };
// Double precision for ECEF world positions and orientations (manual 18).
using Vec3d = core::Vec3d;
using Quatd = core::Quatd;

// An interned string: 64-bit name hash, text recoverable through the intern table for display and
// serialisation. Component fields that need text use this, never std::string, so chunks stay POD.
struct StringId {
    std::uint64_t hash = 0;
    [[nodiscard]] bool empty() const noexcept { return hash == 0; }
    friend bool operator==(StringId a, StringId b) noexcept { return a.hash == b.hash; }
};
[[nodiscard]] StringId intern(std::string_view text);  // a hash shared with other text is an Error diagnostic and the other text wins
[[nodiscard]] bool try_intern(std::string_view text, StringId& out);  // false, with nothing reported, when the hash belongs to other text
[[nodiscard]] bool intern_under(std::uint64_t hash, std::string_view text);  // the table behind intern with an explicit hash, so a test can force a collision
[[nodiscard]] std::string_view intern_text(StringId id) noexcept;  // empty when unknown
// A text another process sent under its hash, kept beside this process's own, which win over it (manual 27, "Snapshots").
enum class Learnt : std::uint8_t { Added, Known, Mismatch, Full };
inline constexpr std::size_t kMaxLearntTexts = 16384;
[[nodiscard]] Learnt learn_text(std::uint64_t hash, std::string_view text);
void set_learnt_cap(std::size_t cap) noexcept;  // a test's cap; kMaxLearntTexts by default

// A localisation term key: its 64-bit hash, the key text in the intern table; JSON holds the key.
struct LocalizedString {
    std::uint64_t term = 0;
    [[nodiscard]] bool empty() const noexcept { return term == 0; }
    friend bool operator==(LocalizedString a, LocalizedString b) noexcept { return a.term == b.term; }
};
[[nodiscard]] inline LocalizedString localized(std::string_view key) { return LocalizedString{intern(key).hash}; }
[[nodiscard]] inline std::string_view term_text(LocalizedString s) noexcept { return intern_text(StringId{s.term}); }

// References are ids; the scene document maps them to and from its text form.
struct EntityRef {
    std::uint64_t id = 0;
    friend bool operator==(EntityRef a, EntityRef b) noexcept { return a.id == b.id; }
};
template <typename AssetTag>
struct AssetRef {
    std::uint64_t id = 0;
    friend bool operator==(AssetRef a, AssetRef b) noexcept { return a.id == b.id; }
};

// A term key whose value per language is an asset of type AssetTag (texture, audio, prefab ...): the key is stored like a LocalizedString.
template <typename AssetTag>
struct LocalizedAsset {
    std::uint64_t term = 0;
    [[nodiscard]] bool empty() const noexcept { return term == 0; }
    friend bool operator==(LocalizedAsset a, LocalizedAsset b) noexcept { return a.term == b.term; }
};

// Every Buffer<T, N> starts with this header, its N inline elements follow at offset 16 (manual 03).
struct alignas(8) BufferHeader {
    void* heap = nullptr;
#if UINTPTR_MAX == 0xFFFFFFFFu
    std::uint32_t heap_high = 0;  // a 32-bit target keeps the 64-bit layout
#endif
    std::uint32_t size = 0;
    std::uint32_t capacity = 0;  // the inline capacity while inline
};
inline constexpr std::uint32_t kBufferHeaderBytes = 16;
static_assert(sizeof(BufferHeader) == kBufferHeaderBytes && alignof(BufferHeader) == 8);
inline constexpr std::uint32_t kBufferInlineBytes = 128;  // default inline storage: the elements that fit (Unity manual, "Set the capacity of a dynamic buffer")
template <typename T>
inline constexpr std::uint32_t default_inline_capacity = sizeof(T) >= kBufferInlineBytes ? 1u : static_cast<std::uint32_t>(kBufferInlineBytes / sizeof(T));

template <typename T, std::uint32_t N = default_inline_capacity<T>>
class alignas(alignof(T) > 8 ? alignof(T) : 8) Buffer {
    static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>, "buffer elements are plain values");
    static_assert(alignof(T) <= 16 && N >= 1, "buffer elements align to at most 16 bytes, the inline capacity is at least 1");
public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T*;
    using const_iterator = const T*;
    static constexpr std::uint32_t inline_capacity = N;

    Buffer() noexcept {}
    Buffer(std::initializer_list<T> init) { assign(init.begin(), init.end()); }
    Buffer(const Buffer& o) { assign(o.begin(), o.end()); }
    Buffer(Buffer&& o) noexcept { take(o); }
    Buffer& operator=(const Buffer& o) { if (this != &o) assign(o.begin(), o.end()); return *this; }
    Buffer& operator=(Buffer&& o) noexcept { if (this != &o) { release(); take(o); } return *this; }
    Buffer& operator=(std::initializer_list<T> init) { assign(init.begin(), init.end()); return *this; }
    ~Buffer() { release(); }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] bool on_heap() const noexcept { return heap_ != nullptr; }
    [[nodiscard]] T* data() noexcept JAGE_LIFETIMEBOUND { return heap_ != nullptr ? heap_ : std::launder(reinterpret_cast<T*>(inline_)); }
    [[nodiscard]] const T* data() const noexcept JAGE_LIFETIMEBOUND { return heap_ != nullptr ? heap_ : std::launder(reinterpret_cast<const T*>(inline_)); }
    [[nodiscard]] T* begin() noexcept JAGE_LIFETIMEBOUND { return data(); }
    [[nodiscard]] T* end() noexcept JAGE_LIFETIMEBOUND { return data() + size_; }
    [[nodiscard]] const T* begin() const noexcept JAGE_LIFETIMEBOUND { return data(); }
    [[nodiscard]] const T* end() const noexcept JAGE_LIFETIMEBOUND { return data() + size_; }
    [[nodiscard]] T& operator[](std::size_t i) noexcept JAGE_LIFETIMEBOUND { return data()[i]; }
    [[nodiscard]] const T& operator[](std::size_t i) const noexcept JAGE_LIFETIMEBOUND { return data()[i]; }
    [[nodiscard]] T& front() noexcept JAGE_LIFETIMEBOUND { return data()[0]; }
    [[nodiscard]] T& back() noexcept JAGE_LIFETIMEBOUND { return data()[size_ - 1]; }
    [[nodiscard]] const T& front() const noexcept JAGE_LIFETIMEBOUND { return data()[0]; }
    [[nodiscard]] const T& back() const noexcept JAGE_LIFETIMEBOUND { return data()[size_ - 1]; }

    void reserve(std::size_t n) {
        if (n <= capacity_) return;
        const std::size_t grown = n > std::size_t{capacity_} * 2 ? n : std::size_t{capacity_} * 2;
        T* block = static_cast<T*>(std::malloc(grown * sizeof(T)));
        if (block == nullptr) std::abort();  // allocation failure ends the process (manual 02, "Errors")
        if (size_ != 0) std::memcpy(static_cast<void*>(block), data(), std::size_t{size_} * sizeof(T));
        if (heap_ != nullptr) std::free(heap_);
        else std::memset(inline_, 0, sizeof inline_);
        heap_ = block;
        capacity_ = static_cast<std::uint32_t>(grown);
    }
    void resize(std::size_t n) { resize(n, T{}); }
    void resize(std::size_t n, const T& value) {
        if (n <= size_) { resize_down(n); return; }
        const T v = value;
        reserve(n);
        T* d = data();
        for (std::size_t i = size_; i < n; ++i) d[i] = v;
        size_ = static_cast<std::uint32_t>(n);
    }
    void clear() noexcept { resize_down(0); }
    void push_back(const T& value) {
        const T v = value;
        reserve(std::size_t{size_} + 1);
        data()[size_++] = v;
    }
    template <typename... A> T& emplace_back(A&&... args) JAGE_LIFETIMEBOUND { push_back(T{std::forward<A>(args)...}); return back(); }
    void pop_back() noexcept { resize_down(size_ - 1u); }
    T* erase(const T* first, const T* last) noexcept JAGE_LIFETIMEBOUND {
        T* d = data();
        const auto at = static_cast<std::size_t>(first - d), n = static_cast<std::size_t>(last - first);
        if (n != 0) {
            std::memmove(static_cast<void*>(d + at), d + at + n, (size_ - at - n) * sizeof(T));
            resize_down(size_ - n);
        }
        return data() + at;
    }
    T* erase(const T* pos) noexcept JAGE_LIFETIMEBOUND { return erase(pos, pos + 1); }
    T* insert(const T* pos, const T& value) JAGE_LIFETIMEBOUND {
        const auto at = static_cast<std::size_t>(pos - data());
        push_back(value);
        T* d = data();
        const T v = d[size_ - 1];
        std::memmove(static_cast<void*>(d + at + 1), d + at, (size_ - 1 - at) * sizeof(T));
        d[at] = v;
        return d + at;
    }
    template <typename It> void assign(It first, It last) {
        const auto n = static_cast<std::size_t>(std::distance(first, last));
        clear();
        reserve(n);
        T* d = data();
        for (std::size_t i = 0; first != last; ++first, ++i) d[i] = *first;
        size_ = static_cast<std::uint32_t>(n);
    }
    friend bool operator==(const Buffer& a, const Buffer& b) noexcept {
        if (a.size_ != b.size_) return false;
        for (std::size_t i = 0; i < a.size_; ++i) if (!(a[i] == b[i])) return false;
        return true;
    }

private:
    void resize_down(std::size_t n) noexcept {
        if (heap_ == nullptr) std::memset(inline_ + n * sizeof(T), 0, (size_ - n) * sizeof(T));
        size_ = static_cast<std::uint32_t>(n);
    }
    void take(Buffer& o) noexcept {
        heap_ = o.heap_;
        size_ = o.size_;
        capacity_ = o.capacity_;
        std::memcpy(inline_, o.inline_, sizeof inline_);
        o.heap_ = nullptr;
        o.size_ = 0;
        o.capacity_ = N;
        std::memset(o.inline_, 0, sizeof o.inline_);
    }
    void release() noexcept {
        if (heap_ == nullptr) return;  // an inline buffer writes nothing: it may sit in a read-only mapped chunk
        std::free(heap_);
        heap_ = nullptr;
    }
    T* heap_ = nullptr;
#if UINTPTR_MAX == 0xFFFFFFFFu
    std::uint32_t heap_high_ = 0;  // a 32-bit target keeps the 64-bit layout
#endif
    std::uint32_t size_ = 0;
    std::uint32_t capacity_ = N;
    alignas(T) unsigned char inline_[std::size_t{N} * sizeof(T)] = {};
};

}  // namespace jage::schema

JAGE_FP_STRICT_END
