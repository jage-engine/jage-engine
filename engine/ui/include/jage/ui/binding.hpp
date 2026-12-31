#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"

// Data binding: `bind="path"` connects an element's value to a JSON data source by dotted path, two-way for inputs.
namespace jage::ui {

class DataSource {
public:
    virtual ~DataSource() = default;
    [[nodiscard]] virtual bool get(std::string_view path, core::json::Value& out) const = 0;
    [[nodiscard]] virtual bool set(std::string_view path, const core::json::Value& value) = 0;
    [[nodiscard]] virtual std::uint64_t version() const noexcept = 0;  // increments on every change
};

// A JSON tree as a source: paths walk objects by key and arrays by index ("items.2.name").
class JsonSource : public DataSource {
public:
    JsonSource() = default;
    explicit JsonSource(core::json::Value root) : root_(std::move(root)) {}
    [[nodiscard]] bool get(std::string_view path, core::json::Value& out) const override;
    [[nodiscard]] bool set(std::string_view path, const core::json::Value& value) override;
    [[nodiscard]] std::uint64_t version() const noexcept override { return version_; }
    [[nodiscard]] core::json::Value& root() noexcept JAGE_LIFETIMEBOUND { return root_; }
    [[nodiscard]] const core::json::Value& root() const noexcept JAGE_LIFETIMEBOUND { return root_; }
    void replace(core::json::Value root) { root_ = std::move(root); ++version_; }
    std::function<void(std::string_view path)> on_changed;
private:
    core::json::Value root_;
    std::uint64_t version_ = 1;
};

[[nodiscard]] core::json::Value* json_walk(core::json::Value& v JAGE_LIFETIMEBOUND, std::string_view path, bool create);
[[nodiscard]] const core::json::Value* json_walk(const core::json::Value& v JAGE_LIFETIMEBOUND, std::string_view path);

}  // namespace jage::ui
