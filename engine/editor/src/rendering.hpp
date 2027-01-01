#pragma once

#include <cstdint>
#include <string>

#include "jage/core/json.hpp"

namespace jage::ui { class Element; }

namespace jage::editor {
class Panel;
class Session;

class RenderingPage {
public:
    void build(Session& s, ui::Element& root, Panel& panel);
    void tick(Session& s, ui::Element& root);

private:
    core::json::Value data_;
    std::string folder_, tier_, error_;
    std::size_t group_ = 0;
    std::uint64_t revision_ = 0, generation_ = 0;
    bool playing_ = false;
    void submit(Session& s, Panel& panel, core::json::Object args);
};
}  // namespace jage::editor
