#pragma once

#include <cstring>
#include <limits>
#include <span>
#include <string_view>

#include "jage/core/diagnostics.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::scripting {

struct TextOutput {
    char* buffer = nullptr;
    std::uint32_t capacity = 0;
    char** owned = nullptr;

    std::uint32_t copy(std::string_view text) const {
        constexpr auto failure = std::numeric_limits<std::uint32_t>::max();
        if (text.size() >= failure) {
            core::emit(core::Severity::Error, "script", "text snapshot exceeds the ABI length limit");
            return failure;
        }
        const auto length = static_cast<std::uint32_t>(text.size());
        if (length == 0) return 0;
        char* destination = buffer;
        if (owned != nullptr) {
            destination = static_cast<char*>(api().memory_alloc(length, alignof(char)));
            if (destination == nullptr) {
                core::emit(core::Severity::Error, "script", "text snapshot allocation failed");
                return failure;
            }
            *owned = destination;
        } else if (capacity < length) return length;
        if (destination != nullptr) std::memcpy(destination, text.data(), length);
        return length;
    }
};

template <typename T> std::uint64_t owned_array(std::span<const T> values, void** out) {
    if (out != nullptr) *out = nullptr;
    if (out == nullptr || values.empty()) return values.size();
    void* data = api().memory_alloc(values.size_bytes(), alignof(T));
    if (data == nullptr) {
        core::emit(core::Severity::Error, "script", "snapshot allocation failed");
        return 0;
    }
    std::memcpy(data, values.data(), values.size_bytes());
    *out = data;
    return values.size();
}

template <auto F> struct TextCalls;
template <typename R, typename... A, R (*F)(TextOutput, A...)> struct TextCalls<F> {
    static R copy(A... a, char* out, std::uint32_t capacity) {
        return F(TextOutput{out, capacity, nullptr}, a...);
    }
    static R snapshot(A... a, char** text) {
        if (text != nullptr) *text = nullptr;
        return F(TextOutput{nullptr, 0, text}, a...);
    }
};

}  // namespace jage::scripting
