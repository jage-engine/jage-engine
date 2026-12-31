#pragma once
#include <atomic>
#include <cstddef>
#include <new>
#include <source_location>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include "jage/core/concat.hpp"

namespace jage::core {

namespace registry_detail {

// One registration: linked into its registry's list at start, never freed.
struct Node {
    Node* next = nullptr;
    const void* value = nullptr;
    std::source_location where;
};

// The part of a registry that does not depend on the entry type (registry.cpp).
class RegistryBase {
public:
    using KeyFn = std::string_view (*)(const RegistryBase& registry, const void* value) noexcept;
    constexpr RegistryBase(std::string_view registry_name, std::string_view owner, std::size_t size, KeyFn key, KeyFn group, KeyFn refusal) noexcept
        : name_(registry_name), subsystem_(owner), size_(size), key_(key), group_(group), refusal_(refusal) {}
    RegistryBase(const RegistryBase&) = delete;
    RegistryBase& operator=(const RegistryBase&) = delete;

    void push(Node& node) noexcept;
    [[nodiscard]] const void* table(std::size_t& count) noexcept;  // builds the table on the first call
    [[nodiscard]] const void* find(std::string_view group, std::string_view key) noexcept;
    [[nodiscard]] std::size_t refused() noexcept;
    [[nodiscard]] std::string_view name() const noexcept { return name_; }
    [[nodiscard]] std::string_view subsystem() const noexcept { return subsystem_; }

private:
    friend struct Access;
    std::string_view name_, subsystem_;
    std::size_t size_;
    KeyFn key_, group_, refusal_;
    std::atomic<Node*> head_{nullptr};
    std::atomic<const void*> table_{nullptr};
    std::size_t count_ = 0;
    std::atomic<std::size_t> refused_{0};
    std::atomic<bool> listed_{false};
    RegistryBase* next_registry_ = nullptr;
};

}  // namespace registry_detail

// A static registry: static nodes linked at start, a sorted table made on the first read (manual 02, "Static registries").
template <typename T>
class Registry : public registry_detail::RegistryBase {
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>, "a registry entry is trivially copyable and destructible");
    static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__, "the table is one plain operator new");

public:
    using NameFn = std::string_view (*)(const T&) noexcept;
    // The registry's name in diagnostics, its owner as emit takes it, an entry's key, an optional group that sorts first and an optional
    // reason to refuse an entry (empty: kept).
    constexpr Registry(std::string_view registry_name, std::string_view owner, NameFn key, NameFn group = nullptr, NameFn refusal = nullptr) noexcept
        : RegistryBase(registry_name, owner, sizeof(T), &key_of, group != nullptr ? &group_of : nullptr, refusal != nullptr ? &refusal_of : nullptr),
          key_fn_(key), group_fn_(group), refusal_fn_(refusal) {}

    // Sorted by group, then key, bytewise; made on the first call, valid until the process ends.
    [[nodiscard]] std::span<const T> all() noexcept {
        std::size_t n = 0;
        const void* t = table(n);
        return n == 0 ? std::span<const T>() : std::span<const T>(static_cast<const T*>(t), n);
    }
    [[nodiscard]] const T* find(std::string_view key) noexcept { return static_cast<const T*>(RegistryBase::find({}, key)); }
    [[nodiscard]] const T* find(std::string_view group, std::string_view key) noexcept { return static_cast<const T*>(RegistryBase::find(group, key)); }
    [[nodiscard]] std::size_t refused() noexcept { return RegistryBase::refused(); }

private:
    static std::string_view key_of(const RegistryBase& r, const void* v) noexcept { return static_cast<const Registry&>(r).key_fn_(*static_cast<const T*>(v)); }
    static std::string_view group_of(const RegistryBase& r, const void* v) noexcept { return static_cast<const Registry&>(r).group_fn_(*static_cast<const T*>(v)); }
    static std::string_view refusal_of(const RegistryBase& r, const void* v) noexcept { return static_cast<const Registry&>(r).refusal_fn_(*static_cast<const T*>(v)); }
    NameFn key_fn_, group_fn_, refusal_fn_;
};

// One entry: an object of static storage duration at namespace scope, in the image that holds the registry.
template <typename T>
struct Registration {
    Registration(Registry<T>& registry, const T& value, std::source_location where = std::source_location::current()) noexcept : value_(value) {
        static_assert(std::is_trivially_destructible_v<Registration> && std::is_trivially_destructible_v<Registry<T>>, "nothing of a registry runs at exit");
        node_.value = &value_;
        node_.where = where;
        registry.push(node_);
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;

private:
    registry_detail::Node node_;
    T value_;
};

struct RegistryInfo {
    std::string_view name, subsystem;
    std::size_t entries = 0, refused = 0;
};
// Every registry with at least one registration, sorted by name; reads each one.
[[nodiscard]] std::vector<RegistryInfo> registries();
// Reads every registry and returns how many registrations were refused in all; one Error per registry that refused any. 0 in a correct program.
[[nodiscard]] std::size_t registry_problems() noexcept;

}  // namespace jage::core

// JAGE_REGISTER(registry, value): one registration. A registry's own macro expands to this and to nothing else.
#define JAGE_REGISTER(registry, ...) static const ::jage::core::Registration JAGE_CONCAT(jage_registration_, __LINE__){registry, __VA_ARGS__}
