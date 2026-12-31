#pragma once

#include <string>
#include <string_view>

#include "jage/core/doctor.hpp"
#include "jage/editor/commands.hpp"
#include "jage/scene/document.hpp"

namespace jage::ui { class Element; }

namespace jage::editor {

// A check adds nothing, a cause, or a pending observation. The order of the checks is the order of the answer.
struct WhyQuery {
    using Value = core::json::Value;
    Session& session;
    const scene::Document& doc;
    const scene::Entity& object;
    std::string question, element, view;
    const scene::Entity* other = nullptr;
    core::json::Array findings;
    Value proof;
    std::string observed;

    [[nodiscard]] Value component(const scene::Entity& owner, const std::string& type) const;
    [[nodiscard]] Value component(const std::string& type) const { return component(object, type); }
    [[nodiscard]] std::string name() const;
    void cause(std::string id, std::string field, std::string sentence, std::string button = {}, std::string command = {},
               Value params = Value(core::json::Object{}), bool pending = false);
    void pending(std::string id, std::string field, std::string sentence);
    void change(std::string id, std::string type, std::string field, Value value, std::string sentence, std::string button,
                scene::LocalId owner = {});
    enum class Asset { Ready, Loading, Missing, Failed };
    [[nodiscard]] Asset asset(std::string_view text) const;
};

struct ObjectCheck {
    std::string_view question, id;
    void (*inspect)(WhyQuery&);
};
extern core::Registry<ObjectCheck> object_check_registry;
[[nodiscard]] CommandResult object_why(Session& s, const CommandArgs& args);
void why_inspector(Session& s, scene::LocalId id, ui::Element& head, ui::Element& body);
[[nodiscard]] bool why_refresh(Session& s);

}  // namespace jage::editor
