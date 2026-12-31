#pragma once
// Stores that copies share block by block: a copy costs a pointer a block, a change clones the block it touches.
#include <algorithm>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/memory.hpp"

namespace jage::assets {

// The heap of every manifest, record and index of the process (the memory pool "asset-index").
[[nodiscard]] std::atomic<std::uint64_t>& asset_index_bytes() noexcept;
// What an element of a SharedList holds on the heap beside itself; a type that holds something specialises it.
template <class T> struct SharedListHeap { [[nodiscard]] static std::uint64_t of(const T&) noexcept { return 0; } };

// One value several copies hold. A copy may live on any thread; own() is for the thread that changes its holder.
template <class T> class SharedBlock {
public:
    SharedBlock() noexcept = default;
    explicit SharedBlock(T value) : held_(new Held{std::move(value), {1}}) { holds(0); }
    SharedBlock(const SharedBlock& o) noexcept : held_(o.held_) { if (held_ != nullptr) held_->users.fetch_add(1, std::memory_order_relaxed); }
    SharedBlock(SharedBlock&& o) noexcept : held_(std::exchange(o.held_, nullptr)) {}
    SharedBlock& operator=(SharedBlock o) noexcept { std::swap(held_, o.held_); return *this; }
    ~SharedBlock() { if (held_ != nullptr && held_->users.fetch_sub(1, std::memory_order_acq_rel) == 1) delete held_; }
    [[nodiscard]] const T* get() const noexcept { return held_ != nullptr ? &held_->value : nullptr; }
    // The value for a change, cloned first while another copy holds it.
    [[nodiscard]] T& own() {
        if (held_ == nullptr) *this = SharedBlock(T{});
        else if (held_->users.load(std::memory_order_acquire) != 1) {
            SharedBlock clone(held_->value);
            clone.holds(held());
            *this = std::move(clone);
        }
        return held_->value;
    }
    // The heap below the value, as its holder counts it: in the pool once, however many copies share the block.
    void holds(std::uint64_t bytes) noexcept { held_->bytes.set(sizeof(Held) + bytes); }
    [[nodiscard]] std::uint64_t held() const noexcept { return held_ != nullptr ? held_->bytes.bytes() - sizeof(Held) : 0; }

private:
    struct Held { T value; std::atomic<std::uint32_t> users; core::MemoryShare bytes = core::MemoryShare(asset_index_bytes()); };
    Held* held_ = nullptr;
};

// A list in blocks of N. References and iterators hold until the list changes.
template <class T, std::size_t N> class SharedList {
public:
    class iterator {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = const T*;
        using reference = const T&;
        iterator() noexcept = default;
        iterator(const SharedList* of, std::size_t at) noexcept : of_(of), at_(at) {}
        reference operator*() const noexcept { return (*of_)[at_]; }
        pointer operator->() const noexcept { return &(*of_)[at_]; }
        reference operator[](difference_type n) const noexcept { return *(*this + n); }
        iterator& operator++() noexcept { ++at_; return *this; }
        iterator operator++(int) noexcept { iterator was = *this; ++at_; return was; }
        iterator& operator--() noexcept { --at_; return *this; }
        iterator operator--(int) noexcept { iterator was = *this; --at_; return was; }
        iterator& operator+=(difference_type n) noexcept { at_ = static_cast<std::size_t>(static_cast<difference_type>(at_) + n); return *this; }
        iterator& operator-=(difference_type n) noexcept { return *this += -n; }
        friend iterator operator+(iterator i, difference_type n) noexcept { return i += n; }
        friend iterator operator+(difference_type n, iterator i) noexcept { return i += n; }
        friend iterator operator-(iterator i, difference_type n) noexcept { return i -= n; }
        friend difference_type operator-(const iterator& a, const iterator& b) noexcept { return static_cast<difference_type>(a.at_) - static_cast<difference_type>(b.at_); }
        friend bool operator==(const iterator& a, const iterator& b) noexcept { return a.at_ == b.at_; }
        friend auto operator<=>(const iterator& a, const iterator& b) noexcept { return a.at_ <=> b.at_; }

    private:
        const SharedList* of_ = nullptr;
        std::size_t at_ = 0;
    };
    using const_iterator = iterator;
    using value_type = T;

    SharedList() = default;
    explicit SharedList(std::vector<T> all) { for (T& v : all) push_back(std::move(v)); }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] const T& operator[](std::size_t i) const noexcept JAGE_LIFETIMEBOUND { return (*blocks_[i / N].get())[i % N]; }
    [[nodiscard]] const T& front() const noexcept JAGE_LIFETIMEBOUND { return (*this)[0]; }
    [[nodiscard]] const T& back() const noexcept JAGE_LIFETIMEBOUND { return (*this)[size_ - 1]; }
    [[nodiscard]] iterator begin() const noexcept JAGE_LIFETIMEBOUND { return {this, 0}; }
    [[nodiscard]] iterator end() const noexcept JAGE_LIFETIMEBOUND { return {this, size_}; }
    // The element for a change; references taken before to it and its neighbours no longer show this list.
    [[nodiscard]] T& edit(std::size_t i) JAGE_LIFETIMEBOUND { return blocks_[i / N].own()[i % N]; }
    // For a value of this list too: edit() may free the block a reference to it lies in.
    void set(std::size_t i, T value) { edit(i) = std::move(value); }
    void push_back(T value) {
        if (size_ == blocks_.size() * N) {
            blocks_.emplace_back(std::vector<T>{});
            blocks_.back().own().reserve(N);
            blocks_.back().holds(N * sizeof(T));
        }
        const std::uint64_t more = SharedListHeap<T>::of(value);
        SharedBlock<std::vector<T>>& block = blocks_[size_ / N];
        block.own().push_back(std::move(value));
        if (more != 0) block.holds(block.held() + more);
        ++size_;
    }
    void pop_back() {
        --size_;
        if (size_ % N == 0) blocks_.pop_back();
        else {
            SharedBlock<std::vector<T>>& block = blocks_[size_ / N];
            std::vector<T>& own = block.own();  // before the count: a copy that shares the block keeps its own
            if (const std::uint64_t less = SharedListHeap<T>::of(own.back()); less != 0) block.holds(block.held() - std::min(less, block.held()));
            own.pop_back();
        }
    }
    void clear() noexcept { blocks_.clear(); size_ = 0; }
    // Whether neither was changed since one was copied from the other.
    [[nodiscard]] bool shares(const SharedList& o) const noexcept {
        if (size_ != o.size_) return false;
        for (std::size_t i = 0; i < blocks_.size(); ++i) if (blocks_[i].get() != o.blocks_[i].get()) return false;
        return true;
    }

private:
    std::vector<SharedBlock<std::vector<T>>> blocks_;
    std::size_t size_ = 0;
};

// Positions in a list by a 64-bit key; several may carry one key. No step costs more than one shard, however many it holds.
class SharedIndex {
public:
    void add(std::uint64_t key, std::size_t at) {
        if (shards_.empty()) shards_.resize(kShards);
        SharedBlock<std::vector<Slot>>& block = shards_[shard(key)];
        std::vector<Slot>& slots = block.own();
        slots.push_back({key, static_cast<std::uint32_t>(at)});
        block.holds(core::held_bytes(slots));
    }
    void remove(std::uint64_t key, std::size_t at) {
        if (shards_.empty()) return;
        std::vector<Slot>& slots = shards_[shard(key)].own();
        for (std::size_t i = 0; i < slots.size(); ++i)
            if (slots[i].key == key && slots[i].at == at) { slots[i] = slots.back(); slots.pop_back(); return; }
    }
    // The smallest position under `key` that `is` accepts; npos when none does.
    template <class Is> [[nodiscard]] std::size_t find(std::uint64_t key, Is&& is) const {
        std::size_t best = npos;
        if (shards_.empty()) return best;
        if (const std::vector<Slot>* slots = shards_[shard(key)].get(); slots != nullptr)
            for (const Slot& s : *slots) if (s.key == key && s.at < best && is(static_cast<std::size_t>(s.at))) best = s.at;
        return best;
    }
    // Every position under `key`.
    template <class Take> void each(std::uint64_t key, Take&& take) const { (void)find(key, [&](std::size_t at) { take(at); return false; }); }
    [[nodiscard]] bool contains(std::uint64_t key) const { return find(key, [](std::size_t) { return true; }) != npos; }
    void clear() noexcept { shards_.clear(); }
    static constexpr std::size_t npos = ~std::size_t{0};

private:
    struct Slot { std::uint64_t key; std::uint32_t at; };
    static constexpr std::size_t kShards = 2048;
    static std::size_t shard(std::uint64_t key) noexcept { return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> 53u); }
    std::vector<SharedBlock<std::vector<Slot>>> shards_;
};

[[nodiscard]] inline std::uint64_t path_key(std::string_view path) noexcept { return static_cast<std::uint64_t>(std::hash<std::string_view>{}(path)); }

}  // namespace jage::assets
