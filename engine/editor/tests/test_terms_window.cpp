#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "package_fixture.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "terms_window.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;

namespace {

p::AgreedTerms windows_texts(std::string folder) {
    return {std::move(folder), "one", {{"DirectX 12", "directx-12.txt", {"D3D12Core.dll"}}, {".NET", "dotnet.txt", {"dotnet/"}}, {"Windows SDK", "windows-sdk.txt", {"dxcompiler.dll", "dxil.dll"}}}, {}, {}};
}

// The window without a display, its keys and what a screen reader hears.
struct Asked {
    explicit Asked(bool german, std::string folder = "/engine/share/jage/licences") : window(windows_texts(std::move(folder)), german, true) {
        std::string error;
        window.speak = [this](std::string_view line) { heard.emplace_back(line); };
        JAGE_CHECK(window.init(error) && error.empty());
        open = window.frame(0.016f);
    }
    void press(p::Key key, bool shift = false) {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.key = key;
        e.mods.shift = shift;
        window.host().handle_event(e);
        e.type = p::EventType::KeyUp;
        window.host().handle_event(e);
        open = window.frame(0.016f);
    }
    [[nodiscard]] std::string focus() {
        const jage::ui::Element* at = window.host().main_window().doc->focused();
        return at != nullptr ? at->name() : std::string();
    }
    ed::TermsWindow window;
    std::vector<std::string> heard;
    bool open = false;
};

}  // namespace

JAGE_TEST(terms, the_keyboard_reaches_every_control_and_a_screen_reader_hears_the_whole_text) {
    Asked asked(false);
    JAGE_CHECK(asked.open && asked.focus() == "terms-accept" && asked.heard.size() == 1);
    const std::string& all = asked.heard.at(0);
    for (const std::string_view said : {"The Windows version of JAGE contains files by Microsoft.", "only on Windows", "by themselves", "Microsoft's notices", "take the files apart", "export rules", "no warranty", "for the benefit of Microsoft", "Accept, button"})
        JAGE_CHECK(all.contains(said));

    std::vector<std::string> reached;
    for (int i = 0; i < 6; ++i) { asked.press(p::Key::Tab); reached.push_back(asked.focus()); }
    std::ranges::sort(reached);
    JAGE_CHECK(reached == std::vector<std::string>({"terms-accept", "terms-language", "terms-quit", "terms-text-1", "terms-text-2", "terms-text-3"}));
    JAGE_CHECK(asked.focus() == "terms-accept" && asked.heard.size() == 7 && asked.heard.back() == "Accept, button");

    asked.press(p::Key::Enter);
    JAGE_CHECK(!asked.open && asked.window.accepted());
}

JAGE_TEST(terms, escape_quits_and_a_link_opens_the_engines_own_text) {
    const p::ScopedTempDir dir("terms");
    const std::string text = p::join(dir.path(), "dotnet.txt");
    JAGE_CHECK(p::write_text(text, "a licence"));
    Asked asked(false, dir.path());
    std::vector<std::string> opened;
    bool opens = true;
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    p::set_text_opener([&](const std::string& path, bool, std::string&) { opened.push_back(path); return opens; });
    while (asked.focus() != "terms-text-2") asked.press(p::Key::Tab);
    asked.press(p::Key::Space);
    JAGE_CHECK(asked.open && opened == std::vector<std::string>({text}));
    jage::ui::Document& doc = *asked.window.host().main_window().doc;
    JAGE_CHECK(asked.window.frame(0.016f) && doc.root().find("terms-unopened") == nullptr);
    // no program opens it, neither the default one nor a text editor: the window says where the text lies
    opens = false;
    asked.press(p::Key::Space);
    JAGE_CHECK(asked.window.frame(0.016f) && doc.root().find("terms-unopened") != nullptr && doc.root().find("terms-unopened")->text().ends_with("/dotnet.txt"));
    p::set_text_opener(nullptr);
    p::set_batch_mode(batch);

    asked.press(p::Key::Escape);
    JAGE_CHECK(!asked.open && !asked.window.accepted());
}

JAGE_TEST(terms, the_language_button_changes_the_whole_window_and_the_spoken_text) {
    Asked asked(true);
    const auto text = [&](std::string_view name) {
        const jage::ui::Element* e = asked.window.host().main_window().doc->root().find(name);
        return e != nullptr ? std::string(e->text()) : std::string();
    };
    JAGE_CHECK(text("terms-title") == "Dateien von Microsoft" && text("terms-accept") == "Zustimmen" && text("terms-quit") == "Beenden" && text("terms-language") == "English");
    JAGE_CHECK(asked.heard.at(0).contains("Die Windows-Fassung von JAGE") && asked.heard.at(0).ends_with("Zustimmen, Schaltfläche"));
    while (asked.focus() != "terms-language") asked.press(p::Key::Tab);
    asked.press(p::Key::Enter);
    (void)asked.window.frame(0.016f);
    JAGE_CHECK(text("terms-title") == "Files by Microsoft" && text("terms-point-5").starts_with("Do not use them") && text("terms-language") == "Deutsch" && asked.focus() == "terms-language");
    JAGE_CHECK(asked.heard.back().starts_with("Files by Microsoft.") && asked.heard.back().ends_with("Deutsch, button"));
}

JAGE_TEST(terms, a_batch_run_and_a_run_without_a_person_never_meet_the_window) {
    const package_fixture::EnvVar person("JAGE_BATCH", "0");
    const bool batch = p::batch_mode();
    const auto shows = [](std::vector<std::string_view> args) { return ed::terms_in_window(args); };
    p::set_batch_mode(false);
    JAGE_CHECK(shows({}) && shows({"--project", "/game"}));
    JAGE_CHECK(!shows({"--headless"}) && !shows({"--screenshot", "/shot.png"}) && !shows({"--frames", "2"}) && !shows({"--headless", "--attach"}));
    p::set_batch_mode(true);
    JAGE_CHECK(!shows({}));
    p::set_batch_mode(false);
    const package_fixture::EnvVar machine("JAGE_BATCH", "1");
    JAGE_CHECK(!shows({}));
    p::set_batch_mode(batch);
}
