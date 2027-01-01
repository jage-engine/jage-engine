#include "jage/framework/accessibility.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/speech.hpp"

namespace jage::framework {
namespace {
using namespace jage::ui;
std::string local(Document& doc, std::string_view term) {
    auto* language = doc.localization();
    return language && language->has_term(term) ? language->localize(term) : std::string(term);
}
void append(std::string& line, std::string_view part) {
    if (part.empty()) return;
    if (!line.empty()) line += ", ";
    line += part;
}
std::string choice_label(const Element& e) {
    const auto choices = e.attribute("choices");
    std::string scratch;
    std::string_view rest = choices;
    std::size_t index = 0;
    for (std::string_view text; next_choice(rest, text, scratch); ++index)
        if (index == e.selected_index()) return std::string(text);
    return {};
}

void collect(Document& doc, const Settings* settings, const Element& e, bool disabled, std::vector<ReaderNode>& nodes) {
    if (e.style().display == Display::None || e.style().visibility == Visibility::Hidden || e.attribute("role") == "presentation") return;
    ReaderNode node;
    node.id = e.name();
    node.focused = doc.focused() == &e;
    node.disabled = disabled || !e.enabled();
    const auto role = e.attribute("role");
    node.role = role;
    const auto alt = e.attribute("alt");
    if (!alt.empty()) node.name = local(doc, alt);
    else if (!e.password_protected()) node.name = e.text();
    if (role.empty()) {
        if (e.has_class("jage-menu__heading") || e.name() == "title") node.role = "heading";
        else if (e.type() == "Image" && !alt.empty()) node.role = "image";
        else if (e.type() == "Slider") node.role = "slider";
        else if (e.type() == "Toggle") node.role = "toggle";
        else if (e.type() == "Dropdown") node.role = "choice";
        else if (e.text_field()) node.role = "field";
        else if (e.attribute("navigation") == "tab") node.role = "tab";
        else if (e.type() == "Button" || e.focusable()) node.role = "button";
        else if (e.name() == "hint" || e.name() == "countdown" || e.name().contains("status") || e.name().contains("notice")) node.role = "notice";
        else if (e.type() == "Label" && !e.name().starts_with("label.") && !e.name().starts_with("value.")) node.role = "text";
    }
    if (e.has_class("jage-slot") && e.parent()) {
        node.role = "binding";
        node.value = e.tooltip().empty() ? node.name : e.tooltip();
        for (const auto& sibling : e.parent()->children())
            if (sibling->has_class("jage-action")) node.name = sibling->text();
    }
    const auto* row = settings ? settings->find(e.attribute("data-jage-setting")) : nullptr;
    if (row && !e.password_protected()) {
        node.name = local(doc, row->desc.label);
        const auto hint = setting_hint(*row);
        if (hint != row->desc.key + ".hint" || (doc.localization() && doc.localization()->has_term(hint))) node.hint = local(doc, hint);
        if (row->desc.kind == SettingKind::Binding) node.role = "binding";
        if (row->desc.kind == SettingKind::Range || row->desc.kind == SettingKind::Binding || row->desc.kind == SettingKind::Text)
            node.value = e.type() == "Button" && !e.tooltip().empty() ? e.tooltip() : setting_text(row->desc, row->value) + row->desc.unit;
        if (row->desc.key.starts_with("audio.volume.")) {
            const auto* muted = settings->get("audio.mute." + row->desc.key.substr(13));
            if (muted && std::get_if<bool>(muted) && std::get<bool>(*muted)) append(node.value, local(doc, "jage.reader.muted"));
        }
    }
    if (e.type() == "Toggle") node.value = local(doc, e.checked() ? "jage.settings.on" : "jage.settings.off");
    if (e.type() == "Dropdown") node.value = choice_label(e);
    if (e.type() == "Slider" && !row) node.value = jage::core::json::shortest_number(e.value());
    if (node.name.empty() && (e.focusable() || node.focused)) node.name = e.name();
    if (!node.name.empty() && !node.role.empty()) nodes.push_back(std::move(node));
    if (!e.password_protected()) for (const auto& child : e.children()) collect(doc, settings, *child, disabled || !e.enabled(), nodes);
}
}  // namespace

std::vector<ReaderNode> reader_tree(Document& doc, const Settings* settings) {
    std::vector<ReaderNode> nodes;
    collect(doc, settings, doc.root(), false, nodes);
    return nodes;
}

void read_aloud(std::string_view text, std::string_view language) {
    if (text.empty()) return;
    jage::platform::speech::Utterance line;
    line.text = text;
    line.language = language;
    line.interrupt = true;
    (void)jage::platform::speech::speak(line);
}

void ScreenReader::update(Document& doc, const Settings* settings, std::string_view title, bool entered) {
    if (!speak && !reader_running()) {
        context_.clear();
        focus_.clear();
        notice_.clear();
        return;
    }
    JAGE_PROFILE_ZONE("framework.reader", "framework");
    std::string context, focus, notice, id;
    for (const auto& n : reader_tree(doc, settings)) {
        if (n.role == "heading" || n.role == "image" || n.role == "text") append(context, n.name);
        if (n.role == "notice") append(notice, n.name);
        if (!n.focused || n.role == "document") continue;  // a page's lines are the screen's text above
        id = n.id;
        append(focus, n.name);
        append(focus, local(doc, "jage.reader." + n.role));
        append(focus, n.value);
        if (n.disabled) append(focus, local(doc, "jage.reader.disabled"));
        append(focus, n.hint);
    }
    if (context.empty()) context = title;
    const auto signature = id + "/" + focus;
    std::string line;
    if (entered || context != context_) append(line, context);
    if (entered || !line.empty() || signature != focus_) append(line, focus);
    if ((entered || notice != notice_) && !focus.contains(notice)) append(line, notice);
    context_ = std::move(context);
    focus_ = signature;
    notice_ = std::move(notice);
    if (line.empty()) return;
    if (speak) speak(line);
    else announce(line);
}
}  // namespace jage::framework
