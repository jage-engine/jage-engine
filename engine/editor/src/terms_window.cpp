#include "terms_window.hpp"

#include <algorithm>
#include <array>
#include <utility>

#include "jage/framework/accessibility.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/panels.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::editor {
namespace {

constexpr std::uint32_t kWidth = 640, kHeight = 480;  // points

struct Words {
    std::string_view title, lead, brief;
    std::array<std::string_view, 5> points;
    std::string_view warranty, texts, agree, accept, quit, other_language, button, unopened;
};

constexpr Words kEnglish{
    "Files by Microsoft",
    "The Windows version of JAGE contains files by Microsoft. Microsoft's licence terms apply to them.",
    "In short:",
    {"Use these files only on Windows, and only with JAGE or a game made with it.",
     "Do not pass them on by themselves.",
     "Do not remove Microsoft's notices.",
     "Do not take the files apart unless the law allows it.",
     "Do not use them for anything illegal, and keep to the export rules."},
    "Microsoft gives no warranty and no support for these files and is liable only as far as the licence texts say. According to these texts the files may send data about you and "
    "their use to Microsoft. More about this: https://aka.ms/privacy",
    "The full texts (the English version applies):",
    "By choosing Accept you agree to these texts, also for the benefit of Microsoft.",
    "Accept", "Quit", "Deutsch", "button",
    "The text did not open. It lies here: "};

constexpr Words kGerman{
    "Dateien von Microsoft",
    "Die Windows-Fassung von JAGE enthält Dateien von Microsoft. Für sie gelten die Lizenztexte von Microsoft.",
    "Kurz gesagt:",
    {"Nutze diese Dateien nur unter Windows und nur mit JAGE oder einem Spiel daraus.",
     "Gib sie nicht einzeln weiter.",
     "Entferne keine Hinweise von Microsoft.",
     "Zerlege die Dateien nicht, soweit das Gesetz es nicht erlaubt.",
     "Nutze sie für nichts Verbotenes und halte die Exportregeln ein."},
    "Microsoft gibt für diese Dateien keine Garantie und keine Hilfe und haftet nur so weit, wie es in den Lizenztexten steht. Nach diesen Texten können die Dateien Daten über dich "
    "und ihre Nutzung an Microsoft senden. Mehr dazu: https://aka.ms/privacy",
    "Die vollständigen Texte (es gilt die englische Fassung):",
    "Mit Zustimmen stimmst du diesen Texten zu, auch zugunsten von Microsoft.",
    "Zustimmen", "Beenden", "English", "Schaltfläche",
    "Der Text ließ sich nicht öffnen. Er liegt hier: "};

ui::WindowHostDesc terms_host_desc(bool headless) {
    ui::WindowHostDesc d;
    d.subsystem = "editor";
    d.device_name = "jage-terms";
    d.title = std::string(core::kProductName);
    d.width = kWidth;
    d.height = kHeight;
    if (std::string theme = editor_theme_path(); !theme.empty()) d.stylesheets.push_back(std::move(theme));
    d.installed_font_fallback = true;
    d.headless = headless;
    // the buttons stay on a low display: the text above them scrolls
    if (!headless && platform::init())
        for (const platform::DisplayInfo& shown : platform::displays()) {
            if (shown.primary && shown.scale > 0) d.height = std::clamp(static_cast<std::uint32_t>(static_cast<float>(shown.height) / shown.scale * 0.9f), 240u, kHeight);
        }
    return d;
}

}  // namespace

TermsWindow::TermsWindow(platform::AgreedTerms terms, bool german, bool headless) : terms_(std::move(terms)), host_(terms_host_desc(headless)), german_(german) {}

bool TermsWindow::init(std::string& error) {
    if (!host_.init(error)) return false;
    ui::WindowHostHooks hooks;
    hooks.shortcut = [this](const ui::Shortcut& s) {
        if (s.key != "escape") return false;
        answer(false);
        return true;
    };
    host_.set_hooks(std::move(hooks));
    if (host_.headless()) host_.set_size(kWidth, kHeight);
    build();
    ui::Document& doc = *host_.main_window().doc;
    (void)doc.update();
    doc.focus(doc.root().find("terms-accept"));
    return true;
}

void TermsWindow::answer(bool agrees) {
    accepted_ = agrees;
    answered_ = true;
}

void TermsWindow::open(const platform::AgreedText& text) {
    const std::string path = platform::join(terms_.folder, text.file);
    platform::TextOpened by;
    std::string error;
    unopened_ = platform::open_text_file(path, by, error) ? std::string() : path;
    rebuild_ = true;
}

void TermsWindow::build() {
    const Words& w = german_ ? kGerman : kEnglish;
    ui::HostWindow& window = host_.main_window();
    ui::Document& doc = *window.doc;
    doc.rebuild(doc.root(), [&](ui::Element& root) {
        root.set_attribute("class", "jage-editor");
        ui::Element& page = add_child(root, "ScrollView", "terms", "jage-terms jage-grow");
        add_child(page, "Label", "terms-title", "jage-terms__title", w.title);
        add_child(page, "Label", "terms-lead", "jage-terms__text", w.lead);
        add_child(page, "Label", "terms-brief", "jage-terms__text", w.brief);
        for (std::size_t i = 0; i < w.points.size(); ++i) {
            ui::Element& row = add_child(page, "VisualElement", "", "jage-terms__point");
            add_child(row, "Label", "", "jage-terms__number", std::to_string(i + 1) + ".");
            add_child(row, "Label", "terms-point-" + std::to_string(i + 1), "jage-terms__line", w.points[i]);
        }
        add_child(page, "Label", "terms-warranty", "jage-terms__text jage-terms__text--after", w.warranty);
        add_child(page, "Label", "terms-texts", "jage-terms__text", w.texts);
        for (std::size_t i = 0; i < terms_.texts.size(); ++i)
            add_child(page, "Button", "terms-text-" + std::to_string(i + 1), "jage-terms__link", platform::shown_title(terms_.texts[i])).on_click = [this, i](ui::Element&) { open(terms_.texts[i]); };
        if (!unopened_.empty()) add_child(page, "Label", "terms-unopened", "jage-terms__text", std::string(w.unopened) + unopened_);
        add_child(page, "Label", "terms-agree", "jage-terms__text jage-terms__text--strong", w.agree);
        ui::Element& foot = add_child(root, "VisualElement", "terms-foot", "jage-terms__foot");
        add_child(foot, "Button", "terms-language", "", w.other_language).on_click = [this](ui::Element&) {
            german_ = !german_;
            rebuild_ = whole_ = true;
        };
        add_child(foot, "VisualElement", "", "jage-grow");
        add_child(foot, "Button", "terms-accept", "jage-terms__accept", w.accept).on_click = [this](ui::Element&) { answer(true); };
        add_child(foot, "Button", "terms-quit", "jage-terms__quit", w.quit).on_click = [this](ui::Element&) { answer(false); };
    });
    window.dirty = true;
}

void TermsWindow::read_aloud() {
    ui::HostWindow& window = host_.main_window();
    const ui::Element* at = window.doc->focused();
    const std::string name = at != nullptr ? at->name() : std::string();
    if (!whole_ && name == focus_) return;
    if (!speak && (!platform::window_focused(window.window) || !jage::framework::reader_running())) return;
    const Words& w = german_ ? kGerman : kEnglish;
    std::string line;
    const auto add = [&line](std::string_view part) { line += (line.empty() ? "" : " ") + std::string(part); };
    if (whole_) {
        add(std::string(w.title) + ".");
        add(w.lead);
        add(w.brief);
        for (const std::string_view point : w.points) add(point);
        add(std::string(w.warranty) + ".");
        add(w.agree);
    }
    if (at != nullptr) add(std::string(at->text()) + ", " + std::string(w.button));
    whole_ = false;
    focus_ = name;
    if (speak) speak(line);
    else jage::framework::announce(line);
}

bool TermsWindow::frame(float dt) {
    if (std::exchange(rebuild_, false)) build();
    const bool up = host_.frame(dt);
    if (up && !answered_ && !rebuild_) read_aloud();
    return up && !answered_;
}

void TermsWindow::run() {
    double last = static_cast<double>(platform::monotonic_ns()) / 1e9;
    double now = last;
    while (frame(static_cast<float>(std::min(1.0, now - last)))) {
        if (const double wait = rebuild_ ? 0 : host_.idle_wait(0.5); wait > 0) platform::wait_events(wait);
        last = now;
        now = static_cast<double>(platform::monotonic_ns()) / 1e9;
    }
}

bool terms_in_window(std::span<const std::string_view> editor_args) { return editor_persons_run(editor_args) && !platform::batch_mode(); }

TermsEnd ask_terms(bool window) {
    platform::AgreedTerms terms;
    if (!window) {
        platform::say_terms();
        return TermsEnd::NotAsked;
    }
    if (!platform::terms_wait(platform::TermsAnswer::Accepted, terms)) return TermsEnd::NotAsked;
    TermsWindow asked(terms, system_speaks_german(), false);
    if (std::string error; !asked.init(error)) {
        core::emit(core::Severity::Warning, "editor", "the window about Microsoft's files did not open: " + error);
        platform::say_terms();
        return TermsEnd::NotAsked;
    }
    asked.run();
    if (!asked.accepted()) return TermsEnd::Quit;
    if (!platform::keep_terms_answer(terms, platform::TermsAnswer::Accepted))
        core::emit(core::Severity::Warning, "editor", "the answer about Microsoft's files could not be stored: JAGE asks again at the next start");
    return TermsEnd::Accepted;
}

}  // namespace jage::editor
