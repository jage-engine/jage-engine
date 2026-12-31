#pragma once
#include "jage/framework/menu_stack.hpp"
#include "jage/framework/settings.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage;
using namespace jage::framework;

struct Game {
    PauseRequests pause;
    Settings registry;
    std::map<std::uint64_t, std::unique_ptr<ui::Document>> docs;
    std::map<std::string, std::string, std::less<>> files;
    std::shared_ptr<text::LocalizationManager> language = std::make_shared<text::LocalizationManager>();
    std::uint64_t next = 0;
    MenuStack stack;

    explicit Game(std::string profile = "desktop") : registry(std::move(profile)), stack(pause, host()) {
        files["main.xml"] = R"(<UI><Button name="a"/><Button name="b" sound-click="none"/></UI>)";
        ScreenDesc main;
        main.id = "main";
        main.markup = "main.xml";
        main.pauses = true;
        JAGE_CHECK(stack.register_screen(main));
    }

    MenuHost host() {
        MenuHost result;
        result.read = [this](std::string_view path, std::string& data) {
            const auto it = files.find(path);
            if (it == files.end()) return false;
            data = it->second;
            return true;
        };
        result.open = [this, read = result.read](const ScreenDesc& screen, int) {
            auto doc = std::make_unique<ui::Document>();
            doc->set_size(800, 480);
            doc->set_localization(language);
            std::string error;
            if (!load_screen(screen, {}, read, *doc, error)) return ScreenView{};
            auto* view = doc.get();
            docs.emplace(++next, std::move(doc));
            return ScreenView{view, next};
        };
        result.close = [this](ScreenView view) { docs.erase(view.handle); };
        return result;
    }

    ui::Document& doc() { return *stack.view().document; }
    void frame(float dt = 0.016f) {
        for (auto& [id, document] : docs) (void)document->update(dt);
        stack.update(dt);
    }
    void click(std::string_view name) {
        auto* button = doc().find(name);
        JAGE_CHECK(button && doc().submit(*button));
        frame();
    }
};
}  // namespace
