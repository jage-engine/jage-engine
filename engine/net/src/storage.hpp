#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>

namespace jage::net {

constexpr std::size_t kCacheLine = 64, kCacheColors = 256;

// Each reservation starts at its own cache line of a 16 KB span, so the hot first entries of many connections spread over the cache sets.
inline std::size_t cache_color() noexcept {
    static std::atomic<std::uint32_t> next{0};
    return next.fetch_add(1, std::memory_order_relaxed) * 97u % kCacheColors * kCacheLine;
}

// Storage reserved at connect: its first page is faulted in there, the rest stays untouched until used.
template <class T> class Reserved {
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T> && alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    std::unique_ptr<std::byte[]> storage_;
    T* data_ = nullptr;
public:
    void reserve(std::size_t count) {
        const std::size_t color = cache_color();
        storage_ = std::make_unique_for_overwrite<std::byte[]>(count * sizeof(T) + kCacheColors * kCacheLine);
        data_ = static_cast<T*>(static_cast<void*>(storage_.get() + color));
        std::memset(storage_.get() + color, 0, std::min<std::size_t>(count * sizeof(T), 4096));
    }
    [[nodiscard]] T* get() const noexcept { return data_; }
    T& operator[](std::size_t i) const noexcept { return data_[i]; }
};

// An emptied ring starts over at its first entry, so its lines stay hot.
template <class T> class Ring {
    Reserved<T> entries_;
    std::size_t capacity_ = 0, head_ = 0, count_ = 0;
    [[nodiscard]] std::size_t wrap(std::size_t i) const noexcept { return i >= capacity_ ? i - capacity_ : i; }
public:
    void reserve(std::size_t capacity) {
        entries_.reserve(capacity);
        capacity_ = capacity;
    }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] bool full() const noexcept { return count_ == capacity_; }
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    T& front() noexcept { return entries_[head_]; }
    T& back() noexcept { return entries_[wrap(head_ + count_ - 1)]; }
    T& at(std::size_t i) noexcept { return entries_[wrap(head_ + i)]; }  // the i-th from the front
    void pop_front() noexcept { head_ = --count_ == 0 ? 0 : wrap(head_ + 1); }
    bool push_back(const T& value) noexcept {
        if (full()) return false;
        entries_[wrap(head_ + count_++)] = value;
        return true;
    }
    bool push_front(const T& value) noexcept {
        if (full()) return false;
        head_ = head_ == 0 ? capacity_ - 1 : head_ - 1;
        entries_[head_] = value;
        ++count_;
        return true;
    }
};

template <class T> class SlotArray {
    std::span<T> storage_;
    std::size_t size_ = 0;
public:
    void reset(std::span<T> storage) noexcept { storage_ = storage; size_ = 0; }
    void assign(std::size_t size, const T& value) noexcept {
        size_ = size;
        std::fill_n(storage_.begin(), size, value);
    }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    T& operator[](std::size_t i) noexcept { return storage_[i]; }
    const T& operator[](std::size_t i) const noexcept { return storage_[i]; }
};

struct Payload {
    std::uint8_t* pointer = nullptr;
    std::size_t length = 0, slot = 0;
    [[nodiscard]] std::uint8_t* data() const noexcept { return pointer; }
    [[nodiscard]] std::size_t size() const noexcept { return length; }
    [[nodiscard]] bool empty() const noexcept { return length == 0; }
    [[nodiscard]] operator std::span<const std::uint8_t>() const noexcept { return {pointer, length}; }
};

// Live payloads keep direct pointers; compaction retargets their owners only when the reserved arena wraps.
class PayloadPool {
    static constexpr std::size_t kNone = ~std::size_t{0};
    struct Record {
        Payload* owner;  // nullptr: free, and `offset` links the free list
        std::size_t offset, bytes;
    };
    Reserved<std::uint8_t> storage_;
    Reserved<Record> records_;
    std::unique_ptr<std::size_t[]> order_;
    std::size_t capacity_ = 0, slots_ = 0, end_ = 0, used_ = 0, next_ = 0, free_ = kNone, compactions_ = 0;

    void compact(std::span<const std::uint8_t>* source) noexcept {
        std::size_t live = 0;
        for (std::size_t i = 0; i < next_; ++i)
            if (records_[i].owner != nullptr) order_[live++] = i;
        std::sort(order_.get(), order_.get() + live, [this](std::size_t a, std::size_t b) { return records_[a].offset < records_[b].offset; });
        std::size_t at = 0;
        for (std::size_t k = 0; k < live; ++k) {
            Record& r = records_[order_[k]];
            if (source != nullptr) {
                const auto address = reinterpret_cast<std::uintptr_t>(source->data());
                const auto begin = reinterpret_cast<std::uintptr_t>(storage_.get() + r.offset);
                if (address >= begin && address - begin < r.bytes && source->size() <= r.bytes - (address - begin)) {
                    *source = {storage_.get() + at + (address - begin), source->size()};
                    source = nullptr;
                }
            }
            std::memmove(storage_.get() + at, storage_.get() + r.offset, r.bytes);
            r.offset = at;
            r.owner->pointer = storage_.get() + at;
            at += r.bytes;
        }
        end_ = at;
        ++compactions_;
    }
public:
    void budget(std::size_t messages, std::uint64_t bytes, std::size_t maximum) noexcept {
        slots_ += messages;
        capacity_ += static_cast<std::size_t>(std::min<std::uint64_t>(bytes, std::uint64_t{messages} * maximum)) + messages;
    }
    void reserve() {
        storage_.reserve(capacity_);
        records_.reserve(slots_);
        order_ = std::make_unique_for_overwrite<std::size_t[]>(slots_);
    }
    [[nodiscard]] bool acquire(std::size_t bytes, Payload& out, std::span<const std::uint8_t>* source = nullptr) noexcept {
        const std::size_t n = std::max<std::size_t>(bytes, 1);
        if (n > capacity_ - used_ || (free_ == kNone && next_ == slots_)) return false;
        if (n > capacity_ - end_) compact(source);
        std::size_t slot = free_;
        if (slot != kNone) free_ = records_[slot].offset;
        else slot = next_++;
        records_[slot] = {&out, end_, n};
        out = {storage_.get() + end_, bytes, slot};
        end_ += n;
        used_ += n;
        return true;
    }
    [[nodiscard]] bool copy(std::span<const std::uint8_t> source, Payload& out) noexcept {
        if (!acquire(source.size(), out, &source)) return false;
        if (!source.empty()) std::memcpy(out.data(), source.data(), source.size());
        return true;
    }
    void move(Payload& source, Payload& out) noexcept {
        out = source;
        if (out.data() != nullptr) records_[out.slot].owner = &out;
        source = {};
    }
    void release(Payload& payload) noexcept {
        if (payload.data() == nullptr) return;
        Record& r = records_[payload.slot];
        used_ -= r.bytes;
        r = {nullptr, free_, 0};
        free_ = payload.slot;
        payload = {};
        if (used_ == 0) end_ = 0;
    }
    [[nodiscard]] std::size_t reserved_bytes() const noexcept { return capacity_ + slots_ * (sizeof(Record) + sizeof(std::size_t)); }
    [[nodiscard]] std::size_t compactions() const noexcept { return compactions_; }
};

}  // namespace jage::net
