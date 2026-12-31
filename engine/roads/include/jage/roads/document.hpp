#pragma once
#include <functional>
#include <optional>

#include "jage/roads/kind.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

struct XZ {
    double x = 0, z = 0;
};

struct Place {
    std::string point;
    double offset = 0;
};

[[nodiscard]] std::optional<Place> parse_place(std::string_view text);
[[nodiscard]] std::string write_place(const Place& place);

struct Point {
    std::string id;
    XZ at;
    // dir is degrees from +z toward +x, not a compass bearing.
    std::optional<double> y, lift, dir, l, r;
    core::json::Object extra;
};

struct Way {
    std::string id, name, kind;
    core::json::Value from, to;
    std::vector<Point> points;
    core::json::Object extra;
};

struct Document {
    std::vector<std::string> base;
    std::vector<Way> ways;
    core::json::Array nodes, stretches, things, fields, areas, edits, crossings;
    core::json::Object extra;
    [[nodiscard]] std::uint64_t held_bytes() const;
};

[[nodiscard]] std::string hand_id(char letter);
[[nodiscard]] std::string survey_id(char letter, std::string_view source, std::uint64_t number, std::uint32_t part);
bool read(std::string_view text, Document& out, Problems& problems, Kinds kinds = {});
[[nodiscard]] std::string write(const Document& document);
using ModelLookup = std::function<bool(std::string_view model, std::string_view edge)>;
bool check(const Document& document, Problems& problems, Kinds kinds = {}, const ModelLookup& present = {});

// Returns the combined document and retires matching overrides in hand.
Document reconcile(Document& hand, std::span<const Document> surveys, Problems& problems, Kinds kinds = {});
bool edit(Document& document, const core::json::Value& operation, Problems& problems, Kinds kinds = {},
          std::span<const Document> surveys = {});

}  // namespace jage::roads
JAGE_FP_STRICT_END
