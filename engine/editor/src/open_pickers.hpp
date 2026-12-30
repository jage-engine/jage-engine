// The pickers open in a panel: its next build opens them again as they were, for the same object, field and value (manual 14, "Pickers").
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/ui/element.hpp"

namespace jage::editor {

// What a picker lists and what was done in it.
struct FieldPicker {
    ui::Element* popup = nullptr;
    PickerItems items;
    std::uint64_t revision = 0;  // of what the items were read from
    std::vector<std::size_t> shown;
    std::size_t active = 0;
    std::optional<std::string> chosen;  // the value of the row the arrow keys lit; None's is empty
    bool reveal = false;                // the lit row is to come into view with the next layout
    std::string typed;
    bool open = false;
};

struct OpenPickers {
    struct One { std::string field, value; std::shared_ptr<FieldPicker> picker; };
    std::string subject;
    std::vector<One> open;
};

// Stands over one build of a panel; `subject` names what its fields write to, beside the project, the scene and Play.
class PickerScope {
public:
    PickerScope(Panel& of, const Session& session, std::string_view subject);
    ~PickerScope();  // opens the pickers again, once every row stands
    PickerScope(const PickerScope&) = delete;
    PickerScope& operator=(const PickerScope&) = delete;
    [[nodiscard]] static PickerScope* current() noexcept;

    const std::shared_ptr<OpenPickers> pickers;
    const std::string panel;  // its id: two panels can show the same field
    std::string card;         // the asset whose card is being built inside the panel
    std::vector<OpenPickers::One> before;      // open until this build
    std::vector<std::function<void()>> again;  // those whose field came back
    const core::json::Value* list = nullptr;   // the outermost list whose entries are being built
    std::shared_ptr<const core::json::Value> entries;  // its copy for the pickers in it, made for the first of them

private:
    PickerScope* outer_;
};

// The part of a panel that shows an asset of the object, named by it: its place can come to show another asset.
struct PickerCard {
    explicit PickerCard(const std::string& asset) : scope(PickerScope::current()), outer(scope != nullptr ? std::exchange(scope->card, asset) : std::string()) {}
    ~PickerCard() { if (scope != nullptr) scope->card = outer; }
    PickerCard(const PickerCard&) = delete;
    PickerCard& operator=(const PickerCard&) = delete;
    PickerScope* scope;
    std::string outer;
};

}  // namespace jage::editor
