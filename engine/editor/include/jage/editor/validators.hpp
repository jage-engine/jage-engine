#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include "jage/core/hash.hpp"
#include "jage/core/registry.hpp"
#include "jage/scene/validation.hpp"

namespace jage::editor {

class Session;

struct ValidationMessage {
    const char* field;
    const char* message;
    const char* expected;
    std::uint32_t field_bytes, message_bytes, expected_bytes;
};

struct ValidationWriter {
    void* sink;
    void (*append)(void*, const ValidationMessage&);
    // Use member paths like points[2].x. The Inspector also accepts points.2.x.
    void report(std::string_view field, std::string_view message, std::string_view expected = {}) const {
        append(sink, {field.data(), message.data(), expected.data(), static_cast<std::uint32_t>(field.size()),
                      static_cast<std::uint32_t>(message.size()), static_cast<std::uint32_t>(expected.size())});
    }
};

static_assert(std::is_standard_layout_v<ValidationMessage> && std::is_trivially_copyable_v<ValidationMessage>);
static_assert(sizeof(ValidationMessage) == 40 && alignof(ValidationMessage) == 8);
static_assert(offsetof(ValidationMessage, field) == 0);
static_assert(offsetof(ValidationMessage, message) == 8);
static_assert(offsetof(ValidationMessage, expected) == 16);
static_assert(offsetof(ValidationMessage, field_bytes) == 24);
static_assert(offsetof(ValidationMessage, message_bytes) == 28);
static_assert(offsetof(ValidationMessage, expected_bytes) == 32);
static_assert(std::is_standard_layout_v<ValidationWriter> && std::is_trivially_copyable_v<ValidationWriter>);
static_assert(sizeof(ValidationWriter) == 16 && alignof(ValidationWriter) == 8);
static_assert(offsetof(ValidationWriter, sink) == 0);
static_assert(offsetof(ValidationWriter, append) == 8);

inline constexpr std::uint64_t kValidationLayout = [] {
    auto hash = core::fnv1a64("jage.editor.validation");
    constexpr std::uint64_t layout[] = {
        sizeof(ValidationMessage), alignof(ValidationMessage), offsetof(ValidationMessage, field),
        offsetof(ValidationMessage, message), offsetof(ValidationMessage, expected), offsetof(ValidationMessage, field_bytes),
        offsetof(ValidationMessage, message_bytes), offsetof(ValidationMessage, expected_bytes), sizeof(ValidationWriter),
        alignof(ValidationWriter), offsetof(ValidationWriter, sink), offsetof(ValidationWriter, append),
    };
    for (auto number : layout) hash = core::hash_combine(hash, number);
    return hash;
}();
static_assert(kValidationLayout == 0x96b8ecc69bc0a002ULL);

struct Validator {
    std::string_view name, component;
    void (*check)(const void* component, const ValidationWriter& writer, void* context);
    void* context = nullptr;
};
inline constinit core::Registry<Validator> validators("validators", "editor", [](const Validator& v) noexcept { return v.name; });

// The unit owns names and context. Replace the whole table before releasing it.
bool set_validators(Session& s, std::span<const Validator> table, std::uint64_t layout = kValidationLayout);
[[nodiscard]] std::span<const scene::SourcedIssue> validator_issues(Session& s);
using FieldDiagnostics = std::map<std::string, std::string, std::less<>>;
[[nodiscard]] FieldDiagnostics invalid_fields(Session& s, std::span<const scene::LocalId> ids, std::string_view component);
[[nodiscard]] std::string invalid_field(Session& s, std::span<const scene::LocalId> ids, std::string_view component, std::string_view path);

}  // namespace jage::editor
