#pragma once
// The helpers the bench's sources share: one strict member reader, one file reader and writer, one list join.
#include <span>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"

namespace jage::core::bench_detail {

// Only this scene owns its table and keeps it outside the process inventory.
struct RegistrySample final : Registry<std::string_view> {
    RegistrySample() noexcept;
    ~RegistrySample();
};

enum class Kind : std::uint8_t { Text, Integer, Number, Bool, Object, Array, Any, ObjectOrNull };

struct Member {
    std::string_view name;
    Kind kind;
    bool optional = false;
    std::span<const std::string_view> texts = {};  // a text member's allowed values; empty: any text
};

// The object at `path` has exactly the members of `schema`, each of its kind; false with "unknown member <path>.<name>",
// "<path>.<name> is missing", "<path>.<name> has the wrong type" or "<path>.<name> is <value>, not one of <list>".
[[nodiscard]] bool members(const json::Value& v, std::string_view path, std::span<const Member> schema, std::string& error);
// Every member of the object at `path` is of `kind`.
[[nodiscard]] bool all_values(const json::Value& v, std::string_view path, Kind kind, std::string& error);
// "<path>[<index>]": the one path form of an array element.
[[nodiscard]] std::string element(std::string_view path, std::size_t index);

[[nodiscard]] bool read_json_file(const std::string& path, json::Value& out, std::string& error);
[[nodiscard]] bool file_exists(const std::string& path);
[[nodiscard]] bool write_json_file(const std::string& path, const json::Value& document);
[[nodiscard]] std::string joined(std::span<const std::string_view> list);

}  // namespace jage::core::bench_detail
