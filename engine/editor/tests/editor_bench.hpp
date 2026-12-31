#pragma once
#include <cstddef>
#include <cstdio>
#include <memory>
#include <string>

#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
// A headless editor on a new project with the Console as the active tab; clicks go through the document as a mouse's do.
struct Bench {
    jage::test::TempDir dir;
    jage::editor::Session s;
    std::unique_ptr<jage::editor::EditorApp> app;
    bool ok = false;
    Bench() : dir("console", false) {
        s.autosave_enabled = false;
        std::string error;
        app = std::make_unique<jage::editor::EditorApp>(s, true);
        ok = jage::scene::Project::create(dir.path(), "console", error) && app->init(error) && app->open_project(dir.path(), error);
        if (!ok) { std::printf("    %s\n", error.c_str()); return; }
        app->set_size(1440, 900);
        ok = s.run("window.show", jage::core::json::Value(jage::core::json::Object{{"panel", jage::core::json::Value("console")}})).ok;
        s.clear_console();
        frames();
    }
    ~Bench() { app.reset(); }
    Bench(const Bench&) = delete;
    Bench& operator=(const Bench&) = delete;
    void frames(int n = 3) { for (int i = 0; i < n; ++i) JAGE_CHECK(app->frame(0.016f)); }
    jage::ui::Document& doc() { return *app->main_window().doc; }
    const jage::ui::Element* find(const std::string& name) { return doc().root().find(name); }
    std::string text(const std::string& name) { const jage::ui::Element* e = find(name); return e != nullptr ? e->text() : std::string("(none)"); }
    void click(const std::string& name) {
        const jage::ui::Element* e = find(name);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const jage::ui::Rect r = e->box().world;
        const jage::ui::PointerEvent at{r.x + r.width / 2, r.y + r.height / 2, jage::ui::PointerButton::Left};
        doc().pointer_down(at);
        doc().pointer_up(at);
        frames();
    }
    std::size_t rows() { const jage::ui::Element* e = find("console-rows"); return e != nullptr ? e->item_count() : 0; }
};
}  // namespace
