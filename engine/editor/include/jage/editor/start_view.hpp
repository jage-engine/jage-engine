#pragma once
// The editor without a project in a person's run: a new project, an existing one, the ones opened last (manual 14, "The start view").
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/tour.hpp"

namespace jage::platform { struct Event; }
namespace jage::ui { class Document; class Element; }

namespace jage::editor {

class Session;

// The projects this user opened, newest first; one whose project.json is not there now is left out and stays in the file.
[[nodiscard]] std::vector<UserState::Recent> recent_projects(Session& s);
// Puts the open project first in the user's list.
void remember_project(Session& s);
// Where the start view makes a project: the folder the last one was made in, else "JAGE Projects" in the user's home.
[[nodiscard]] std::string projects_folder();
// `base`, or `base` with the first number from 2 that names no entry of `folder`.
[[nodiscard]] std::string free_project_name(std::string_view folder, std::string_view base);

class StartView {
public:
    void build(Session& s, ui::Element& root);
    [[nodiscard]] bool key(ui::Document& doc, const platform::Event& event);
    // Dialogs open and projects start between two frames, never inside the click that asks.
    void run_request(Session& s, std::uint64_t parent_window);
    [[nodiscard]] bool wants_rebuild() noexcept;

private:
    enum class Request : std::uint8_t { None, Create, ChooseFolder, OpenFolder, OpenRecent };
    struct Making;  // the project the last click makes, until it is open or says why it is not
    void show_place(ui::Element& root);
    void take_made();
    std::string template_ = "game", name_, folder_, error_, recent_;
    Request request_ = Request::None;
    std::shared_ptr<Making> making_;
    bool rebuild_ = false;
};

}  // namespace jage::editor
