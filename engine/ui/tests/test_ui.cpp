#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/command.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/markup.hpp"

namespace ui = jage::ui;
namespace j = jage::core::json;

namespace {
bool near(float a, float b, float eps = 0.5f) { return std::fabs(a - b) <= eps; }
bool rect_is(const ui::Element* e, float x, float y, float w, float h) { if (e == nullptr) { std::printf("    (element missing)\n"); return false; } const ui::Rect& r = e->box().world; const bool ok = near(r.x, x) && near(r.y, y) && near(r.width, w) && near(r.height, h); if (!ok) std::printf("    %s#%s is [%g %g %g %g], expected [%g %g %g %g]\n", std::string(e->type()).c_str(), e->name().c_str(), static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.width), static_cast<double>(r.height), static_cast<double>(x), static_cast<double>(y), static_cast<double>(w), static_cast<double>(h)); return ok; }
}  // namespace

JAGE_TEST(markup, parses_attributes_text_templates_and_round_trips) {
    ui::MarkupDocument md;
    const char* src = R"(<?xml version="1.0"?>
<UI>
  <Style src="theme.uss"/>
  <!-- a comment -->
  <Template name="Row"><VisualElement class="row"><Label name="l" text="in template"/></VisualElement></Template>
  <VisualElement name="root" class="panel wide" style="width: 100px; height: 50px">
    <Label name="title">Hello &amp; &lt;world&gt; &#x2764;</Label>
    <Button name="ok" text="OK" enabled="false"/>
    <Instance template="Row" name="row1"/>
    <Unknown name="u"/>
  </VisualElement>
</UI>)";
    JAGE_CHECK(ui::parse_markup(src, md, "test"));
    JAGE_CHECK(md.stylesheets.size() == 1 && md.stylesheets[0] == "theme.uss");
    const ui::Element* root = md.root->find("root");
    JAGE_CHECK(root != nullptr && root->has_class("panel") && root->has_class("wide") && root->inline_style().size() == 2);
    JAGE_CHECK(md.root->find("title")->text() == "Hello & <world> ❤");
    JAGE_CHECK(md.root->find("ok")->text() == "OK" && !md.root->find("ok")->enabled());
    const ui::Element* row = md.root->find("row1");
    JAGE_CHECK(row != nullptr && row->child_count() == 1 && row->child(0)->has_class("row") && row->child(0)->child(0)->text() == "in template");
    JAGE_CHECK(md.root->find("u") != nullptr && md.root->find("u")->type() == "VisualElement" && md.issues.size() == 1);
    // errors
    ui::MarkupDocument bad;
    JAGE_CHECK(!ui::parse_markup("<UI><VisualElement></Label></UI>", bad) && !bad.issues.empty());
    JAGE_CHECK(!ui::parse_markup("<UI><VisualElement name=x/></UI>", bad));
    // round trip
    const std::string text = ui::serialize_markup(*md.root, md.stylesheets);
    ui::MarkupDocument again;
    JAGE_CHECK(ui::parse_markup(text, again) && ui::serialize_markup(*again.root, again.stylesheets) == text);
    JAGE_CHECK(text.find("<Label name=\"title\">Hello &amp; &lt;world&gt;") != std::string::npos);
}

// Bug: "&#;" read past the end of the entity.
JAGE_TEST(markup, a_character_reference_that_names_no_character_stays_text) {
    const auto text_of = [](std::string_view written) {
        ui::MarkupDocument doc, again;
        const std::string source = "<UXML><Label text=\"" + std::string(written) + "\"/></UXML>";
        JAGE_CHECK(ui::parse_markup(source, doc, "references.uxml") && doc.root && doc.root->child_count() == 1);
        if (!doc.root || doc.root->child_count() != 1) return std::string("no label");
        const std::string text = doc.root->child(0)->text();
        JAGE_CHECK(ui::parse_markup(ui::serialize_markup(*doc.root, doc.stylesheets), again, "again.uxml") && again.root && again.root->child_count() == 1 &&
                   again.root->child(0)->text() == text);
        return text;
    };
    for (const std::string_view none : {"&#;", "&#x;", "&#-1;", "&#+65;", "&# 65;", "&#65 ;", "&#0;", "&#X41;", "&#x0x41;", "&#xD800;", "&#x110000;", "&#99999999999999999999;"}) JAGE_CHECK(text_of(none) == none);
    JAGE_CHECK(text_of("&#65;&#x42;&#x20ac;&#x1F600;") == "AB\xE2\x82\xAC\xF0\x9F\x98\x80");
    ui::MarkupDocument bare;
    (void)ui::parse_markup("&#;", bare, "bare.uxml");
}

// A selector reads what follows a dot as a class, so an element named with one is out of Find's reach.
JAGE_TEST(markup, a_name_with_a_dot_is_named_as_out_of_reach) {
    ui::MarkupDocument md;
    JAGE_CHECK(ui::parse_markup("<UI>\n  <Template name=\"Row.Wide\"><Label name=\"cell\"/></Template>\n  <Label name=\"score.total\"/>\n  <Label name=\"score-total\" class=\"total\"/>\n</UI>", md));
    JAGE_CHECK(md.issues.size() == 1 && md.issues[0].line == 3 && md.issues[0].message.find("the name \"score.total\"") != std::string::npos);
    std::vector<ui::Element*> hit;
    md.root->query("#score.total", hit);
    JAGE_CHECK(hit.empty());
    md.root->query("#score-total.total", hit);
    JAGE_CHECK(hit.size() == 1);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><Label name=\"a.b\"/></UI>", "ui/hud.xml") && doc.issues().size() == 1 && doc.issues()[0].source == "ui/hud.xml");
}

// A Label's own default is no picking and an explicit picking attribute is a choice; a template instance keeps which one its source had.
JAGE_TEST(markup, a_labels_picking_is_a_default_a_pointer_handler_turns_on_and_an_explicit_choice_it_keeps) {
    ui::MarkupDocument md;
    JAGE_CHECK(ui::parse_markup(R"(<UI><Template name="T"><Label name="t_default"/><Label name="t_off" picking="ignore"/></Template><Label name="a"/><Label name="b" picking="position"/><Label name="c" picking="ignore"/><VisualElement name="d"/><Instance template="T" name="inst"/></UI>)", md));
    ui::Element* a = md.root->find("a");
    ui::Element* c = md.root->find("c");
    JAGE_CHECK(!a->picking() && md.root->find("b")->picking() && !c->picking() && md.root->find("d")->picking());
    JAGE_CHECK(!a->picking_explicit() && md.root->find("b")->picking_explicit() && c->picking_explicit() && !md.root->find("d")->picking_explicit());
    const ui::Element* inst = md.root->find("inst");
    JAGE_CHECK(inst != nullptr && inst->child_count() == 2);
    if (inst == nullptr || inst->child_count() != 2) return;
    JAGE_CHECK(!inst->child(0)->picking() && !inst->child(0)->picking_explicit() && !inst->child(1)->picking() && inst->child(1)->picking_explicit());
    a->set_pointer_listened(true);
    c->set_pointer_listened(true);
    inst->child(0)->set_pointer_listened(true);
    JAGE_CHECK(a->picking() && !c->picking() && inst->child(0)->picking());
}

// Template instancing preserves composite controls' skin classes and control state on cloned children.
JAGE_TEST(markup, template_instance_keeps_composite_control_skin_classes) {
    const char* src = R"(<UI>
  <Template name="Controls">
    <Toggle name="t" text="Mute" checked="true"/>
    <Slider name="s" value="0.5"/>
    <Dropdown name="d" choices="A,B"/>
    <InputPrompt name="p" text="Jump" glyph="key/e"/>
    <ProgressBar name="pb" value="0.25"/>
    <ScrollView name="sv"><Label name="row" text="Item"/></ScrollView>
  </Template>
  <Instance template="Controls" name="inst"/>
</UI>)";
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(src));
    doc.set_size(400, 300);
    (void)doc.update(0.016f);
    const ui::Element* inst = doc.find("inst");
    JAGE_CHECK(inst != nullptr);
    if (inst == nullptr) return;
    const auto has_part = [](const ui::Element* el, std::string_view cls) -> const ui::Element* {
        if (el == nullptr) return nullptr;
        for (const ui::ElementPtr& c : el->children()) if (c->has_class(cls)) return c.get();
        return nullptr;
    };
    const ui::Element* toggle = inst->find("t");
    JAGE_CHECK(toggle != nullptr && toggle->checked() && has_part(toggle, "jage-toggle__checkmark") != nullptr);
    const ui::Element* toggle_label = has_part(toggle, "jage-toggle__label");
    JAGE_CHECK(toggle_label != nullptr && toggle_label->text() == "Mute");
    const ui::Element* slider = inst->find("s");
    JAGE_CHECK(slider != nullptr && has_part(slider, "jage-slider__track") != nullptr &&
               has_part(slider, "jage-slider__fill") != nullptr && has_part(slider, "jage-slider__thumb") != nullptr);
    const ui::Element* dropdown = inst->find("d");
    const ui::Element* dropdown_label = has_part(dropdown, "jage-dropdown__label");
    JAGE_CHECK(dropdown != nullptr && dropdown_label != nullptr && dropdown_label->text() == "A" &&
               has_part(dropdown, "jage-dropdown__arrow") != nullptr);
    const ui::Element* prompt = inst->find("p");
    const ui::Element* prompt_glyph = has_part(prompt, "jage-prompt__glyph");
    const ui::Element* prompt_label = has_part(prompt, "jage-prompt__label");
    JAGE_CHECK(prompt != nullptr && prompt_glyph != nullptr && prompt_glyph->attribute("glyph") == "key/e" &&
               prompt_label != nullptr && prompt_label->text() == "Jump");
    const ui::Element* pb = inst->find("pb");
    JAGE_CHECK(pb != nullptr && has_part(pb, "jage-progress__fill") != nullptr);
    const ui::Element* sv = inst->find("sv");
    const ui::Element* sv_content = has_part(sv, "jage-scroll__content");
    JAGE_CHECK(sv != nullptr && sv_content != nullptr && sv_content->find("row") != nullptr &&
               has_part(sv, "jage-scroller--vertical") != nullptr && has_part(sv, "jage-scroller--horizontal") != nullptr);
}

JAGE_TEST(stylesheet, selectors_specificity_variables_and_errors) {
    ui::Stylesheet s;
    std::vector<ui::StyleIssue> issues;
    JAGE_CHECK(s.parse(R"(
:root { --accent: #ff0000; --pad: 4px; }
/* comment */
Button, .big { padding: var(--pad); background-color: var(--accent); }
#main > Label.title:hover { color: #00ff00; font-size: 20px; }
VisualElement Label { color: var(--missing, blue); transition: color 200ms ease-in, opacity 1s; }
)", issues, "test") && issues.empty());
    JAGE_CHECK(s.rules().size() == 3 && s.variables().at("--accent") == "#ff0000");
    const ui::Rule& r0 = s.rules()[0];
    JAGE_CHECK(r0.selectors.size() == 2 && r0.declarations.size() == 2 && r0.declarations[0].value == "4px" && r0.declarations[1].value == "#ff0000");
    const ui::Selector& sel = s.rules()[1].selectors[0];
    JAGE_CHECK(sel.parts.size() == 2 && sel.child_combinator[0] && sel.parts[1].type == "Label" && sel.parts[1].classes[0] == "title" && (sel.parts[1].pseudo & static_cast<std::uint8_t>(ui::Pseudo::Hover)));
    JAGE_CHECK(sel.specificity() == ((1u << 16) | (2u << 8) | 1u) && sel.text() == "#main > Label.title:hover");
    JAGE_CHECK(s.rules()[2].declarations[0].value == "blue");
    ui::ComputedStyle cs, parent;
    JAGE_CHECK(ui::apply_declaration(cs, "transition", s.rules()[2].declarations[1].value, parent) && cs.transitions.size() == 2 && near(cs.transitions[0].duration, 0.2f, 0.001f) && cs.transitions[0].easing == ui::Easing::EaseIn && cs.transitions[1].duration == 1);
    JAGE_CHECK(ui::apply_declaration(cs, "flex", "1 0 auto", parent) && cs.flex_grow == 1 && cs.flex_shrink == 0 && cs.flex_basis.is_auto());
    JAGE_CHECK(ui::apply_declaration(cs, "margin", "1px 2px", parent) && cs.margin[0] == ui::Length::px(1) && cs.margin[3] == ui::Length::px(2));
    JAGE_CHECK(ui::apply_declaration(cs, "width", "50%", parent) && cs.width.unit == ui::LengthUnit::Percent && cs.width.value == 50);
    JAGE_CHECK(!ui::apply_declaration(cs, "nope", "1", parent) && !ui::apply_declaration(cs, "width", "wide", parent));
    ui::Color c;
    JAGE_CHECK(ui::parse_color("#f00", c) && c.r == 1 && c.g == 0 && ui::parse_color("rgba(0, 255, 0, 0.5)", c) && c.g == 1 && c.a == 0.5f && ui::parse_color("transparent", c) && c.a == 0 && !ui::parse_color("#12", c));
    JAGE_CHECK(ui::color_text(ui::Color::rgba(1, 0, 0, 1)) == "#ff0000" && ui::color_text(ui::Color::rgba(0, 0, 1, 0.5f)) == "#0000ff80");
    ui::Stylesheet bad;
    issues.clear();
    JAGE_CHECK(!bad.parse("Button { color: red", issues) && !issues.empty());
    issues.clear();
    JAGE_CHECK(!bad.parse("Button:nope { color: red; }", issues) && issues[0].message.find("pseudo") != std::string::npos);
    JAGE_CHECK(s.text().find("#main > Label.title:hover {") != std::string::npos);
}

// Every property of a shorthand reads its own part of it, and the last declaration that sets a property is the one in force.
JAGE_TEST(stylesheet, a_property_reads_its_part_of_a_shorthand_and_the_last_declaration_wins) {
    const auto read = [](std::string_view declarations, std::string_view property) {
        std::vector<ui::StyleIssue> issues;
        const std::vector<ui::Declaration> list = ui::parse_declarations(declarations, {}, issues);
        const std::string_view value = ui::declared_value(list, property);
        return value.data() == nullptr ? std::string("(none)") : std::string(value);
    };
    struct Case { const char *declarations, *property, *value; };
    constexpr Case kCases[] = {
        {"margin: 1px", "margin-left", "1px"}, {"margin: 1px 2px", "margin-bottom", "1px"}, {"margin: 1px 2px", "margin-left", "2px"}, {"margin: 1px auto 3px", "margin-left", "auto"},
        {"margin: 1px 2px 3px 4%", "margin-left", "4%"}, {"padding: 5px 6px", "padding-right", "6px"}, {"border-width: 1 2 3 4", "border-bottom-width", "3"},
        {"border-radius: 1 2 3 4", "border-bottom-right-radius", "3"}, {"border-radius: 1 2 3 4", "border-bottom-left-radius", "4"},
        {"border-color: red rgb(1, 2, 3)", "border-right-color", "rgb(1, 2, 3)"}, {"border-color: red rgb(1, 2, 3)", "border-bottom-color", "red"},
        {"flex: 2", "flex-grow", "2"}, {"flex: 2", "flex-shrink", "1"}, {"flex: 2", "flex-basis", "0"}, {"flex: 2 3", "flex-shrink", "3"}, {"flex: 2 3", "flex-basis", "auto"},
        {"flex: 2 40%", "flex-shrink", "1"}, {"flex: 2 40%", "flex-basis", "40%"}, {"flex: 2 3 10px", "flex-basis", "10px"}, {"flex: none", "flex-grow", "0"}, {"flex: auto", "flex-basis", "auto"},
        {"margin: 1px; margin-top: 8px", "margin-top", "8px"}, {"margin-top: 8px; margin: 1px", "margin-top", "1px"}, {"margin-top: 8px; margin: wide", "margin-top", "8px"},
        {"color: red; color: blue", "color", "blue"}, {"color: var(--ink, red)", "color", "var(--ink, red)"}, {"margin: var(--gap)", "margin-top", "var(--gap)"},
        {"margin: 1px", "padding-top", "(none)"}, {"margin-top: 1px", "margin", "(none)"},
    };
    for (const Case& c : kCases) {
        const std::string value = read(c.declarations, c.property);
        if (value != c.value) std::printf("    %s of \"%s\" reads %s, not %s\n", c.property, c.declarations, value.c_str(), c.value);
        JAGE_CHECK(value == c.value);
    }
}

JAGE_TEST(cascade, specificity_order_inline_inheritance_and_pseudo_states) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
#root { color: #111111; font-size: 20px; }
Label { color: #222222; }
.title { color: #333333; }
#root > Label.title { color: #444444; }
Label.title { color: #555555; }
Button:hover { background-color: #00ff00; }
.a { width: 10px; } .b { width: 20px; }
)", "test"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="root"><Label name="t" class="title"/><Label name="plain"/><VisualElement name="box" class="b a"><Label name="deep" style="color: #666666"/></VisualElement><Button name="btn"/></VisualElement></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(ui::color_text(doc.find("t")->style().color) == "#444444");           // highest specificity
    JAGE_CHECK(ui::color_text(doc.find("plain")->style().color) == "#222222");       // type rule
    JAGE_CHECK(doc.find("plain")->style().font_size == 20);                           // inherited
    JAGE_CHECK(ui::color_text(doc.find("deep")->style().color) == "#666666");        // inline wins
    JAGE_CHECK(doc.find("box")->style().width == ui::Length::px(20));                 // later rule wins at equal specificity
    JAGE_CHECK(ui::color_text(doc.find("btn")->style().background_color) != "#00ff00");
    doc.find("btn")->set_pseudo(ui::Pseudo::Hover, true);
    JAGE_CHECK(doc.update(1.0f) && ui::color_text(doc.find("btn")->style().background_color) == "#00ff00");
    // transitions blend towards the target over time
    JAGE_CHECK(doc.add_stylesheet(".fade { background-color: #000000; transition: background-color 1s linear; } .fade.on { background-color: #ffffff; }"));
    ui::Element& fade = doc.root().add(ui::make_element("VisualElement"));
    fade.add_class("fade");
    JAGE_CHECK(doc.update());
    fade.add_class("on");
    JAGE_CHECK(doc.update(0.0f) && doc.has_active_transitions() && fade.style().background_color.r < 0.01f);
    JAGE_CHECK(doc.update(0.5f) && near(fade.style().background_color.r, 0.5f, 0.02f));
    JAGE_CHECK(doc.update(0.6f) && !doc.has_active_transitions() && fade.style().background_color.r == 1);
    JAGE_CHECK(doc.query("Label.title").size() == 1 && doc.query("#root Label").size() == 3);
}

// An element removed, cleared away or reloaded while its transition runs stops counting, so the window host can idle.
JAGE_TEST(cascade, removing_an_element_mid_transition_leaves_no_active_transition) {
    ui::Document doc;
    doc.set_size(200, 200);
    JAGE_CHECK(doc.add_stylesheet(".fade { background-color: #000000; transition: background-color 1s linear; } .fade.on { background-color: #ffffff; }"));
    const auto start = [&](ui::Element& parent) -> ui::Element& {
        ui::Element& box = parent.add(ui::make_element("VisualElement"));
        ui::Element& fade = box.add(ui::make_element("VisualElement"));
        fade.add_class("fade");
        (void)doc.update();
        fade.add_class("on");
        (void)doc.update(0.1f);
        return box;
    };
    ui::Element& removed = start(doc.root());
    JAGE_CHECK(doc.has_active_transitions());
    ui::ElementPtr kept = doc.root().remove(&removed);
    JAGE_CHECK(!doc.has_active_transitions());
    ui::Element& back = doc.root().add(std::move(kept));
    JAGE_CHECK(doc.update(0.1f) && !doc.has_active_transitions());
    back.child(0)->remove_class("on");
    JAGE_CHECK(doc.update(0.1f) && doc.has_active_transitions());
    JAGE_CHECK(doc.update(1.0f) && !doc.has_active_transitions());
    (void)start(doc.root());
    JAGE_CHECK(doc.has_active_transitions());
    doc.root().clear_children();
    JAGE_CHECK(!doc.has_active_transitions());
    (void)start(doc.root());
    JAGE_CHECK(doc.has_active_transitions());
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="fresh"/></UI>)"));
    JAGE_CHECK(doc.update(0.1f) && !doc.has_active_transitions());
}

// The voxel port's menus: a project sheet restyles the engine's default Button, and its rules win in every state of the button
// (the default sheet's `Button:focus` drew a blue border over `.menu`, `Button:hover` its grey over the sheet's background)
JAGE_TEST(cascade, a_project_sheet_restyles_the_default_button_in_every_state) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".menu { background-color: #112233; border-color: #445566; color: #ddeeff; font-size: 21px; } Button.plain:disabled { color: #aa0000; }", "project"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="menu" class="menu" text="PLAY"/><Button name="plain" class="plain" text="OPTIONS"/><Button name="engine" text="QUIT"/></UI>)"));
    doc.set_size(300, 200);
    JAGE_CHECK(doc.update());
    ui::Element* menu = doc.find("menu");
    ui::Element* plain = doc.find("plain");
    ui::Element* engine = doc.find("engine");
    for (const ui::Pseudo state : {ui::Pseudo::Hover, ui::Pseudo::Active, ui::Pseudo::Focus}) {
        menu->set_pseudo(state, true);
        JAGE_CHECK(doc.update(1.0f));
        JAGE_CHECK(ui::color_text(menu->style().background_color) == "#112233" && ui::color_text(menu->style().border_color[0]) == "#445566" && ui::color_text(menu->style().color) == "#ddeeff" && menu->style().font_size == 21);
        menu->set_pseudo(state, false);
    }
    plain->set_pseudo(ui::Pseudo::Disabled, true);
    JAGE_CHECK(doc.update(1.0f) && ui::color_text(plain->style().color) == "#aa0000");
    // a button the project says nothing about keeps the engine's states
    (void)doc.update(1.0f);
    JAGE_CHECK(ui::color_text(engine->style().border_color[0]) == "#1e1e1e");
    engine->set_pseudo(ui::Pseudo::Focus, true);
    JAGE_CHECK(doc.update(1.0f) && ui::color_text(engine->style().border_color[0]) == "#4c8bf5");
    engine->set_pseudo(ui::Pseudo::Hover, true);
    JAGE_CHECK(doc.update(1.0f) && ui::color_text(engine->style().background_color) == "#585858");
    // the project's own state rule still beats its own plain rule by specificity, as any two sheets of the project do
    JAGE_CHECK(doc.add_stylesheet(".menu:hover { background-color: #778899; }", "project-states"));
    menu->set_pseudo(ui::Pseudo::Hover, true);
    JAGE_CHECK(doc.update(1.0f) && ui::color_text(menu->style().background_color) == "#778899");
}

// color inherits (CSS Color 4, 3.2): the default colour sits on the root, a container's reaches its label. The background and text
// properties of imported panels parse.
JAGE_TEST(cascade, a_label_inherits_its_colour_and_background_and_overflow_properties_parse) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".ink { color: #3b2816; }", "test"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="ink"><Label name="value"/></VisualElement><Label name="free"/></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(ui::color_text(doc.find("value")->style().color) == "#3b2816" && ui::color_text(doc.find("free")->style().color) == "#e6e6e6");
    ui::ComputedStyle cs, parent;
    JAGE_CHECK(ui::apply_declaration(cs, "background-slice-scale", "0.5px", parent) && cs.background_slice_scale == 0.5f);
    JAGE_CHECK(ui::apply_declaration(cs, "background-size", "256px 128px", parent) && cs.background_size[0] == 256 && cs.background_size[1] == 128);
    JAGE_CHECK(ui::apply_declaration(cs, "background-repeat", "repeat-x", parent) && cs.background_repeat[0] && !cs.background_repeat[1]);
    JAGE_CHECK(ui::apply_declaration(cs, "text-overflow", "ellipsis", parent) && cs.text_overflow == ui::TextOverflow::Ellipsis && !ui::apply_declaration(cs, "text-overflow", "fade", parent));
}

// The coast game's start window: `.lr-window.tp-start { max-height: none }` lifts `.lr-window`'s 96 %, which kept JAGE's window 39 px short
JAGE_TEST(cascade, inline_shorthand_and_side_last_write_wins_and_repeat_skips_restyle) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        R"(<UI>)"
        R"(<VisualElement name="box" style="width: 80px; height: 40px"/>)"
        R"(<VisualElement name="uxml" style="margin-top: 4px; margin: 12px; width: 40px; height: 20px"/>)"
        R"(<VisualElement name="dup" style="color: #ff0000; color: #00ff00"/>)"
        R"(</UI>)"));
    doc.set_size(200, 120);
    JAGE_CHECK(doc.update());

    ui::Element* box = doc.find("box");
    ui::Element* uxml = doc.find("uxml");
    ui::Element* dup = doc.find("dup");
    JAGE_CHECK(box != nullptr && uxml != nullptr && dup != nullptr);
    if (!box || !uxml || !dup) return;

    ui::Color red{}, grey{}, blue{}, green{};
    JAGE_CHECK(ui::parse_color("#ff0000", red) && ui::parse_color("#808080", grey) &&
               ui::parse_color("#0000ff", blue) && ui::parse_color("#00aa00", green));

    // border-color: side -> shorthand -> side (different and identical value) -> shorthand (same value)
    box->set_inline_property("border-top-color", "#ff0000");
    box->set_inline_property("border-color", "#808080");
    JAGE_CHECK(doc.update());
    for (int i = 0; i < 4; ++i) JAGE_CHECK(box->style().border_color[i] == grey);

    box->set_inline_property("border-top-color", "#0000ff");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(box->style().border_color[0] == blue && box->style().border_color[1] == grey &&
               box->style().border_color[2] == grey && box->style().border_color[3] == grey);

    // Repeating the same single write or the same shorthand+side sequence in the next frame restyles nothing.
    box->set_inline_property("border-top-color", "#0000ff");
    JAGE_CHECK(!doc.update() && doc.last_style().elements == 0);

    box->set_inline_property("border-color", "#808080");
    box->set_inline_property("border-top-color", "#0000ff");
    JAGE_CHECK(!doc.update() && doc.last_style().elements == 0);

    box->set_inline_property("border-top-color", "#ff0000");
    box->set_inline_property("border-color", "#808080");
    box->set_inline_property("border-top-color", "#0000ff");
    JAGE_CHECK(!doc.update() && doc.last_style().elements == 0);

    // Writing the shorthand again without re-writing the side overrides the side behind it.
    box->set_inline_property("border-color", "#808080");
    JAGE_CHECK(doc.update() && doc.last_style().elements >= 1);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(box->style().border_color[i] == grey);

    // Writing the side with its earlier value overrides the shorthand.
    box->set_inline_property("border-top-color", "#ff0000");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(box->style().border_color[0] == red && box->style().border_color[1] == grey);
    box->set_inline_property("border-color", "#00aa00");
    JAGE_CHECK(doc.update());
    for (int i = 0; i < 4; ++i) JAGE_CHECK(box->style().border_color[i] == green);

    // Removing the shorthand does not resurrect an earlier shadowed side.
    box->remove_inline_property("border-color");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(box->style().border_color[0] == ui::Color::transparent());

    // margin: starting from a UXML style attribute with side before shorthand, both directions work.
    for (int i = 0; i < 4; ++i) JAGE_CHECK(uxml->style().margin[i] == ui::Length::px(12));
    uxml->set_inline_property("margin-top", "20px");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(uxml->style().margin[0] == ui::Length::px(20) && uxml->style().margin[1] == ui::Length::px(12) &&
               uxml->style().margin[2] == ui::Length::px(12) && uxml->style().margin[3] == ui::Length::px(12));
    // Repeating margin + margin-top next frame restyles nothing.
    uxml->set_inline_property("margin", "12px");
    uxml->set_inline_property("margin-top", "20px");
    JAGE_CHECK(!doc.update() && doc.last_style().elements == 0);
    // Writing margin alone overrides margin-top back to 12px.
    uxml->set_inline_property("margin", "12px");
    JAGE_CHECK(doc.update() && doc.last_style().elements >= 1);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(uxml->style().margin[i] == ui::Length::px(12));

    // Remaining shorthand families: padding, border-width, border-radius and flex.
    box->set_inline_property("padding-left", "2px");
    box->set_inline_property("padding", "8px");
    box->set_inline_property("padding-left", "16px");
    box->set_inline_property("border-top-width", "1px");
    box->set_inline_property("border-width", "4px");
    box->set_inline_property("border-top-width", "2px");
    box->set_inline_property("border-top-left-radius", "2px");
    box->set_inline_property("border-radius", "6px");
    box->set_inline_property("border-top-left-radius", "10px");
    box->set_inline_property("flex-grow", "3");
    box->set_inline_property("flex", "1 0 20px");
    box->set_inline_property("flex-grow", "5");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(box->style().padding[3] == 16 && box->style().padding[0] == 8);
    JAGE_CHECK(box->style().border_width[0] == 2 && box->style().border_width[1] == 4);
    JAGE_CHECK(box->style().border_radius[0] == 10 && box->style().border_radius[1] == 6);
    JAGE_CHECK(box->style().flex_grow == 5 && box->style().flex_shrink == 0 && box->style().flex_basis == ui::Length::px(20));

    box->set_inline_property("padding", "8px");
    box->set_inline_property("border-width", "4px");
    box->set_inline_property("border-radius", "6px");
    box->set_inline_property("flex", "1 0 20px");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(box->style().padding[3] == 8 && box->style().border_width[0] == 4 &&
               box->style().border_radius[0] == 6 && box->style().flex_grow == 1);

    // remove_inline_property drops every declaration of the named property, not only the first.
    dup->remove_inline_property("color");
    JAGE_CHECK(dup->inline_style().empty() && doc.update());
}

JAGE_TEST(cascade, max_height_none_lifts_an_earlier_cap) {
    ui::Document doc;
    doc.set_size(400, 200);
    JAGE_CHECK(doc.add_stylesheet(".w { max-height: 50%; max-width: 50%; } .w.start { max-height: none; max-width: none; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="win" class="w start" style="width: 300px; height: 150px"/></UI>)"));
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("win")->style().max_height.is_auto() && doc.find("win")->style().max_width.is_auto() && doc.issues().empty());
    JAGE_CHECK(rect_is(doc.find("win"), 0, 0, 300, 150));
}

// The coast game's Set sail: an author's :disabled opacity is the opacity, where the dimming multiplied it again (0.85 drew at 0.51)
JAGE_TEST(cascade, a_disabled_rules_opacity_replaces_the_default_dimming) {
    ui::Document doc;
    doc.set_size(300, 200);
    JAGE_CHECK(doc.add_stylesheet(".sail:disabled { opacity: 0.85; } .dot { opacity: 0.9; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="sail" class="sail" text="Set sail"/><Button name="plain" text="Plain"/><Label name="dot" class="dot" text="."/><VisualElement name="box"/></UI>)"));
    for (const char* n : {"sail", "plain", "dot", "box"}) doc.find(n)->set_enabled(false);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("sail")->style().opacity == 0.85f && doc.find("plain")->style().opacity == 0.6f);
    JAGE_CHECK(doc.find("dot")->style().opacity == 0.9f && doc.find("box")->style().opacity == 1.0f);
    doc.find("sail")->set_enabled(true);
    JAGE_CHECK(doc.update() && doc.find("sail")->style().opacity == 1.0f);
}

// A pixel grid puts every edge on a pixel of the target: the nearest one, text and pictures ceiled to it first so nothing is cut
JAGE_TEST(flexbox, a_pixel_grid_rounds_edges_and_ceils_measured_text) {
    ui::Document doc;
    doc.set_size(300, 200);
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="flag" style="position: absolute; left: 3px; top: 5px; width: 7px; height: 9px; border-width: 2px"><VisualElement name="bar" style="position: absolute; left: -0.4px; top: 1.2px; width: 3.3px; height: 1px"/></VisualElement><Label name="l" text="abc" style="position: absolute; left: 0; top: 50px; padding: 0; margin: 0"/></UI>)"));
    doc.set_measure([](const ui::MeasureRequest&) { return ui::MeasureResult{20.3f, 13.1f, 10}; });
    JAGE_CHECK(doc.update());
    JAGE_CHECK(rect_is(doc.find("flag"), 3, 5, 7, 9) && doc.find("l")->box().rect.height == 13.1f);  // off: the layout's own values
    doc.set_pixel_grid(0.5f);  // two points a pixel
    JAGE_CHECK(doc.update());
    // left 3 -> 4, top 5 -> 6, the right edge 10 and the bottom 14 stay: 6 x 8; the bar inside rounds against the flag's unrounded edges
    const ui::Rect f = doc.find("flag")->box().world, b = doc.find("bar")->box().world, l = doc.find("l")->box().world;
    JAGE_CHECK(f.x == 4 && f.y == 6 && f.width == 6 && f.height == 8);
    JAGE_CHECK(b.x == 4 + 2 && b.y == 6 + 4 && b.width == 4 && b.height == 2);
    JAGE_CHECK(l.width == 22 && l.height == 14);  // the measured 20.3 x 13.1 ceiled to the grid before the layout
}

// On a pixel grid paddings, borders and pixel margins are whole pixels, round(v * grid) / grid: at 1.5 points a pixel 14 is 9 pixels,
// 13.5 points, 4 is 3 pixels, 4.5 points, and 1 is one pixel, 1.5 points; so the row is 1.5 + 4.5 + 39 + 1.5 + 1.5 + 1.5 = 49.5 high
JAGE_TEST(flexbox, a_pixel_grid_resolves_padding_borders_and_margins_to_whole_pixels) {
    ui::Document doc;
    doc.set_size(600, 400);
    JAGE_CHECK(doc.add_stylesheet("#row { flex-direction: row; align-items: center; padding: 1px 6px; border-bottom-width: 1px; } "
                                  "#cell { height: 39px; width: 80px; margin: 4px 4px 2px 2px; } #pad { padding: 14px 18px 16px 18px; margin-left: 10%; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="row"><VisualElement name="cell"/></VisualElement><VisualElement name="pad"/></UI>)"));
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("row")->box().rect.height == 48);  // off the grid: 1 + 4 + 39 + 2 + 1 + 1
    doc.set_pixel_grid(1 / 1.5f);
    JAGE_CHECK(doc.update());
    const ui::ComputedStyle& c = doc.find("cell")->style();
    const ui::ComputedStyle& p = doc.find("pad")->style();
    JAGE_CHECK(c.margin[0].value == 4.5f && c.margin[1].value == 4.5f && c.margin[2].value == 1.5f && c.margin[3].value == 1.5f);
    JAGE_CHECK(p.padding[0] == 13.5f && p.padding[1] == 18 && p.padding[2] == 16.5f && p.margin[3].unit == ui::LengthUnit::Percent && p.margin[3].value == 10);
    JAGE_CHECK(doc.find("row")->style().border_width[2] == 1.5f && doc.find("cell")->box().rect.width == 79.5f);  // a width is not snapped, its edges are
    JAGE_CHECK(doc.find("row")->box().rect.height == 49.5f);
}

// Custom properties inherit (CSS Custom Properties 1, section 2): a sheet uses a variable another sheet
// declares on an ancestor's class, and a nearer declaration wins.
JAGE_TEST(cascade, a_variable_from_another_sheet_resolves_in_the_scope_that_declares_it) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".theme { --gold: rgb(255, 212, 96); --line: #705436; } .dark { --gold: #000000; }", "vars"));
    JAGE_CHECK(doc.add_stylesheet(".pick.selected { color: var(--gold); } .box { border-width: 2px; border-color: var(--line); }", "uses"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="theme"><Button name="a" class="pick selected"/><VisualElement class="dark"><Button name="b" class="pick selected"/></VisualElement><VisualElement name="c" class="box"/></VisualElement></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(ui::color_text(doc.find("a")->style().color) == "#ffd460");
    JAGE_CHECK(ui::color_text(doc.find("b")->style().color) == "#000000");
    JAGE_CHECK(ui::color_text(doc.find("c")->style().border_color[0]) == "#705436");
}

// A wrapping label is as high as its text wraps at its painted width, its content box inside margins, padding and border (the tablet game's kiosk hint)
JAGE_TEST(flexbox, a_wrapping_label_is_measured_for_its_height_inside_its_margins_padding_and_border) {
    static const std::string text = "aaaa bbbb cccc dddd";
    // 10 units a character, 20 a line, wrapped at spaces: one line needs 190
    const auto wrap = [](float avail, bool definite) {
        float longest = 0, line = 0;
        int lines = 1;
        for (std::size_t i = 0; i <= text.size();) {
            const std::size_t end = std::min(text.find(' ', i), text.size());
            const float word = 10.0f * static_cast<float>(end - i);
            if (line > 0 && definite && line + 10 + word > avail) { longest = std::max(longest, line); line = word; ++lines; }
            else line += (line > 0 ? 10.0f : 0.0f) + word;
            i = end + 1;
        }
        return ui::MeasureResult{std::max(longest, line), 20.0f * static_cast<float>(lines), 16.0f};
    };
    int failures = 0;
    for (const char* margin : {"0", "4px 4px 2px 2px"}) {
        for (int width = 188; width <= 216; ++width) {
            ui::Document doc;
            doc.set_size(1280, 800);
            JAGE_CHECK(doc.add_stylesheet(".texts { width: " + std::to_string(width) + "px; align-items: flex-start; } .card { padding: 2px 3px; margin: " + margin +
                                          "; } .hint { white-space: normal; padding: 4px 2px 4px 1px; border-width: 1px; margin: " + margin + "; }"));
            JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="texts"><Label name="hint" class="hint" text=")" + text + R"("/><VisualElement name="card" class="card"><Label name="inner" class="hint" text=")" + text + R"("/></VisualElement></VisualElement></UI>)"));
            doc.set_measure([&](const ui::MeasureRequest& r) { return wrap(r.available_width, r.width_definite); });
            JAGE_CHECK(doc.update());
            for (const char* n : {"hint", "inner"}) {
                const ui::Element& e = *doc.find(n);
                const ui::Rect& r = e.box().rect;
                const float content_w = r.width - e.style().horizontal_padding_border(), content_h = r.height - e.style().vertical_padding_border();
                if (near(content_h, wrap(content_w, true).height, 0.001f)) continue;
                std::printf("    margin %s width %d: %s content %g x %g, wraps to %g at that width\n", margin, width, n, static_cast<double>(content_w), static_cast<double>(content_h), static_cast<double>(wrap(content_w, true).height));
                ++failures;
            }
            const ui::Element& card = *doc.find("card");
            const ui::Element& inner = *doc.find("inner");
            const float inner_outer = inner.box().rect.height + inner.box().margin[0] + inner.box().margin[2];
            if (!near(card.box().rect.height, inner_outer + card.style().vertical_padding_border(), 0.001f)) {
                std::printf("    margin %s width %d: card %g high for a label of %g\n", margin, width, static_cast<double>(card.box().rect.height), static_cast<double>(inner_outer));
                ++failures;
            }
        }
    }
    JAGE_CHECK(failures == 0);
}

// A single line of a definite cross size is as high as its container (CSS Flexbox 1, 9.4 step 8), and a taller item that is centred
// overflows both edges equally (8.3): (58 - 82) / 2 = -12, (58 - 32) / 2 = 13
JAGE_TEST(flexbox, a_taller_item_centres_past_the_edges_of_a_single_line_row) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet("#row { flex-direction: row; align-items: center; height: 58px; } #tall { width: 20px; height: 82px; } #flag { width: 48px; height: 32px; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="row"><VisualElement name="flag"/><VisualElement name="tall"/></VisualElement></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("tall")->box().rect.y == -12 && doc.find("flag")->box().rect.y == 13);
}

// CSS fit-content: a column item that is not stretched is as wide as its content however its own children are aligned; a HUD's
// panel (a column under align-items: center, holding two centred labels) was 835 units wide against 390, and a row item's height is the mirror
JAGE_TEST(flexbox, an_unstretched_column_item_is_as_wide_as_its_content_whatever_its_children_align) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(.root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }
.box { position: absolute; padding: 8px 18px; border-width: 2px; }
.band { position: absolute; left: 0; right: 0; align-items: center; }
.inline { position: relative; left: auto; top: auto; min-width: 360px; align-items: center; }
#row { position: absolute; left: 0; top: 500px; width: 600px; height: 200px; flex-direction: row; align-items: center; }
#tall { justify-content: center; } .a { width: 50px; height: 40px; } .b { width: 50px; height: 20px; })"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="root">
<VisualElement name="levelBox" class="band" style="top: 22px"><VisualElement name="levelPanel" class="box inline"><Label name="levelName" text="Level 5: Summit Run"/><Label name="cpLabel" text="Checkpoint 1/3"/></VisualElement></VisualElement>
<VisualElement name="endBox" class="band" style="top: 150px; align-items: flex-end"><VisualElement name="endPanel" class="box inline" style="min-width: 0"><Label text="Level 5: Summit Run"/><Label text="Checkpoint 1/3"/></VisualElement></VisualElement>
<VisualElement name="plainBox" class="band" style="top: 300px"><VisualElement name="plain" style="padding: 4px"><Label text="Short"/></VisualElement></VisualElement>
<VisualElement name="row"><VisualElement name="tall"><VisualElement class="a"/><VisualElement class="b"/></VisualElement></VisualElement>
</VisualElement></UI>)"));
    doc.set_size(1280, 720);
    doc.set_measure([](const ui::MeasureRequest& r) { return ui::MeasureResult{18.0f * static_cast<float>(r.element->text().size()), 24.0f, 18.0f}; });
    JAGE_CHECK(doc.update());
    const auto at = [&](const char* n) { const ui::Rect& r = doc.find(n)->box().world; std::printf("    %s x %g width %g\n", n, static_cast<double>(r.x), static_cast<double>(r.width)); return r; };
    // two labels of 342 and 252 units plus their 8 units of padding, the panel's 36 of padding and 4 of border
    JAGE_CHECK(near(at("levelPanel").width, 390) && near(at("levelPanel").x, 445) && near(at("levelBox").width, 1280));
    JAGE_CHECK(near(at("endPanel").width, 390) && near(at("endPanel").x, 890));
    // a column that stretches its own children is as wide as the widest of them, not as the space it was offered
    JAGE_CHECK(near(at("plain").width, 106) && near(at("plain").x, 587));
    // the mirror: a row item's height is its content's, centred in the row
    JAGE_CHECK(near(doc.find("tall")->box().world.height, 60) && near(doc.find("tall")->box().world.y, 570));
}

// CSS Sizing 3 (5.2.1): a cyclic percentage max-width sets no limit during an undefined fit-content probe, then caps at the container's definite width.
JAGE_TEST(flexbox, max_width_percent_inside_unstretched_column_keeps_content_width) {
    const auto measure = [](const ui::MeasureRequest& r) {
        return ui::MeasureResult{18.0f * static_cast<float>(r.element->text().size()), 24.0f, 18.0f};
    };

    // Short label: max-width: 100% keeps the 90-unit text width centred at x = 595.
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(".root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; align-items: center; } .words { max-width: 100%; } Label { padding: 0; margin: 0; }"));
        JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="root"><VisualElement name="box"><Label name="words" class="words" text="Short"/></VisualElement></VisualElement></UI>)"));
        doc.set_size(1280, 720);
        doc.set_measure(measure);
        JAGE_CHECK(doc.update());
        const ui::Rect& box = doc.find("box")->box().world;
        const ui::Rect& words = doc.find("words")->box().world;
        JAGE_CHECK(near(box.width, 90) && near(box.x, 595));
        JAGE_CHECK(near(words.width, 90) && near(words.x, 595));
    }

    // Text wider than the 1280-unit document caps both container and label to 1280 at x = 0.
    {
        ui::Document doc;
        const std::string wide(100, 'W');
        JAGE_CHECK(doc.add_stylesheet(".root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; align-items: center; } .words { max-width: 100%; } Label { padding: 0; margin: 0; }"));
        JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="root"><VisualElement name="box"><Label name="words" class="words" text=")" + wide + R"("/></VisualElement></VisualElement></UI>)"));
        doc.set_size(1280, 720);
        doc.set_measure(measure);
        JAGE_CHECK(doc.update());
        const ui::Rect& box = doc.find("box")->box().world;
        const ui::Rect& words = doc.find("words")->box().world;
        JAGE_CHECK(near(box.width, 1280) && near(box.x, 0));
        JAGE_CHECK(near(words.width, 1280) && near(words.x, 0));
    }

    // Nested containers all carrying max-width: 100% under an unstretched column keep their content width when short and cap at 1280 when wide.
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(".root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; align-items: center; } .room, .col, .caption { max-width: 100%; } Label { padding: 0; margin: 0; }"));
        JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="root"><VisualElement name="room" class="room"><VisualElement name="col" class="col"><Label name="caption" class="caption" text="Short"/></VisualElement></VisualElement></VisualElement></UI>)"));
        doc.set_size(1280, 720);
        doc.set_measure(measure);
        JAGE_CHECK(doc.update());
        JAGE_CHECK(near(doc.find("room")->box().world.width, 90) && near(doc.find("room")->box().world.x, 595));
        JAGE_CHECK(near(doc.find("col")->box().world.width, 90) && near(doc.find("col")->box().world.x, 595));
        JAGE_CHECK(near(doc.find("caption")->box().world.width, 90) && near(doc.find("caption")->box().world.x, 595));

        doc.find("caption")->set_text(std::string(100, 'W'));
        JAGE_CHECK(doc.update());
        JAGE_CHECK(near(doc.find("room")->box().world.width, 1280) && near(doc.find("room")->box().world.x, 0));
        JAGE_CHECK(near(doc.find("col")->box().world.width, 1280) && near(doc.find("col")->box().world.x, 0));
        JAGE_CHECK(near(doc.find("caption")->box().world.width, 1280) && near(doc.find("caption")->box().world.x, 0));
    }
}

// A column item is as high as its content at the width it is laid out at, its fit-content or set width within min-width and max-width:
// The coast game's confirm dialog (min-width 640, max-width 760, a centred overlay) took the height of one line of a question that wrapped
JAGE_TEST(flexbox, a_column_item_clamped_by_its_max_width_is_as_high_as_its_content_at_the_clamped_width) {
    // 10 units a character, 20 a line, wrapped at spaces when the width is definite
    const auto wrap = [](const std::string& text, float avail, bool definite) {
        float longest = 0, line = 0;
        int lines = 1;
        for (std::size_t i = 0; i <= text.size();) {
            const std::size_t end = std::min(text.find(' ', i), text.size());
            const float word = 10.0f * static_cast<float>(end - i);
            if (line > 0 && definite && line + 10 + word > avail) { longest = std::max(longest, line); line = word; ++lines; }
            else line += (line > 0 ? 10.0f : 0.0f) + word;
            i = end + 1;
        }
        return ui::MeasureResult{std::max(longest, line), 20.0f * static_cast<float>(lines), 16.0f};
    };
    int failures = 0;
    for (const char* align : {"center", "flex-start", "flex-end", "stretch"}) {
        for (const char* sizing : {"", "width: 92%;"}) {
            for (const int words : {1, 6, 16, 28, 60}) {
                std::string question;
                for (int w = 0; w < words; ++w) question += w == 0 ? "word" : " word";
                ui::Document doc;
                doc.set_size(1920, 1080);
                JAGE_CHECK(doc.add_stylesheet(std::string(".overlay { position: absolute; left: 0; top: 0; right: 0; bottom: 0; justify-content: center; align-items: ") + align +
                                              "; } .panel { min-width: 640px; max-width: 760px; padding: 24px 28px; " + sizing +
                                              " } Label { padding: 0; margin: 0; white-space: normal; } .answers { flex-direction: row; } .answer { width: 200px; height: 54px; }"));
                JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="overlay"><VisualElement name="panel" class="panel"><Label name="question" text=")" + question +
                                           R"("/><VisualElement name="answers" class="answers"><VisualElement class="answer"/><VisualElement class="answer"/></VisualElement></VisualElement>)"
                                           R"(<Label name="note" text=")" + question + R"(" style="max-width: 300px"/></VisualElement></UI>)"));
                doc.set_measure([&](const ui::MeasureRequest& r) { return wrap(r.element->text(), r.available_width, r.width_definite); });
                JAGE_CHECK(doc.update());
                // the panel: 50 units a word with its space, so 14 words a line in its 704 of content at 760
                const float panel_w = std::string_view(align) == "stretch" || *sizing != '\0' ? 760.0f : std::clamp(50.0f * static_cast<float>(words) - 10 + 56, 640.0f, 760.0f);
                const int lines = (words + 13) / 14;
                const float panel_h = 48.0f + 20.0f * static_cast<float>(lines) + 54.0f;
                const float x = std::string_view(align) == "center" ? (1920 - panel_w) / 2 : std::string_view(align) == "flex-end" ? 1920 - panel_w : 0;
                const ui::Rect& panel = doc.find("panel")->box().world;
                const ui::Rect& answers = doc.find("answers")->box().world;
                const bool fits = answers.y + answers.height <= panel.y + panel.height - 24 + 0.001f;
                if (!fits || !near(panel.width, panel_w, 0.001f) || !near(panel.height, panel_h, 0.001f) || !near(panel.x, x, 0.001f)) {
                    std::printf("    %s %s %d words: panel [%g %g %g %g], answers end at %g; expected %g x %g at x %g\n", align, sizing, words, static_cast<double>(panel.x), static_cast<double>(panel.y),
                                static_cast<double>(panel.width), static_cast<double>(panel.height), static_cast<double>(answers.y + answers.height), static_cast<double>(panel_w), static_cast<double>(panel_h), static_cast<double>(x));
                    ++failures;
                }
                // a label of its own under the overlay: 6 words a line in 300
                const ui::Rect& note = doc.find("note")->box().world;
                const float note_h = 20.0f * static_cast<float>((words + 5) / 6);
                if (!near(note.height, note_h, 0.001f) || note.width > 300.001f) {
                    std::printf("    %s %s %d words: note %g x %g, expected %g high\n", align, sizing, words, static_cast<double>(note.width), static_cast<double>(note.height), static_cast<double>(note_h));
                    ++failures;
                }
            }
        }
    }
    JAGE_CHECK(failures == 0);
}

// A Button whose content is a Label, a picture or both is as wide as an element with the same box and children, centred by its column or by itself
JAGE_TEST(flexbox, a_button_with_a_label_or_picture_child_in_a_centred_column_is_as_wide_as_its_content) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(.host { position: absolute; left: 0; top: 0; width: 1280px; height: 800px; }
#centred { align-items: center; } .self { align-self: center; flex-direction: row; } .pill { padding: 2px 8px; border-width: 1px; margin: 2px; }
.pic { width: 64px; height: 64px; })"));
    const char* kinds[][2] = {{"label", R"(<Label text="Abbrechen"/>)"}, {"picture", R"(<VisualElement class="pic"/>)"}, {"both", R"(<VisualElement class="pic"/><Label text="Abbrechen"/>)"}};
    std::string markup = R"(<UI>)";
    for (const char* host : {"centred", "selfHost"}) {
        const std::string self = std::string(host) == "selfHost" ? " self" : "";
        markup += std::string(R"(<VisualElement class="host" name=")") + host + R"(">)";
        for (const auto& k : kinds) {
            markup += std::string(R"(<Button name=")") + host + "-button-" + k[0] + R"(" class="pill)" + self + R"(">)" + k[1] + "</Button>";
            markup += std::string(R"(<VisualElement name=")") + host + "-plain-" + k[0] + R"(" class="pill)" + self + R"(">)" + k[1] + "</VisualElement>";
        }
        markup += R"(</VisualElement>)";
    }
    JAGE_CHECK(doc.load_markup(markup + R"(<VisualElement class="host"><Button name="text" class="pill" text="Abbrechen" style="align-self: center"/></VisualElement></UI>)"));
    doc.set_size(1280, 800);
    doc.set_measure([](const ui::MeasureRequest& r) { return ui::MeasureResult{18.0f * static_cast<float>(r.element->text().size()), 24.0f, 18.0f}; });
    JAGE_CHECK(doc.update());
    const auto width = [&](const std::string& n) { const float w = doc.find(n)->box().world.width; std::printf("    %s width %g\n", n.c_str(), static_cast<double>(w)); return w; };
    // the pill's 18 units of padding and border around 170 of label (162 of text, 8 of padding), 64 of picture, or both stacked or in a row
    const float content[2][3] = {{188, 82, 188}, {188, 82, 252}};
    for (int h = 0; h < 2; ++h)
        for (int k = 0; k < 3; ++k) {
            const std::string prefix = std::string(h == 0 ? "centred" : "selfHost") + "-";
            JAGE_CHECK(near(width(prefix + "plain-" + kinds[k][0]), content[h][k]) && near(width(prefix + "button-" + kinds[k][0]), content[h][k]));
        }
    JAGE_CHECK(near(width("text"), 180));
}

// Negative free space overflows both edges equally under justify-content: center and the start under flex-end (CSS Flexbox 1, 8.2):
// (100 - 140) / 2 = -20 and 100 - 140 = -40
JAGE_TEST(flexbox, centred_items_wider_than_the_line_overflow_both_edges) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet("#row, #end { flex-direction: row; justify-content: center; width: 100px; height: 20px; } #end { justify-content: flex-end; } "
                                  ".item { width: 70px; height: 10px; flex-shrink: 0; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="row"><VisualElement name="a" class="item"/><VisualElement class="item"/></VisualElement><VisualElement name="end"><VisualElement name="b" class="item"/><VisualElement class="item"/></VisualElement></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("a")->box().rect.x == -20 && doc.find("b")->box().rect.x == -40);
}

// A scroller shows for `auto` where its axis overflows, for `always` on an axis the mode scrolls, and takes its 24 from the view's 200 x 100;
// the content is as wide or high as what is left on an axis the mode does not scroll and as its rows (60 high, the middle one 250 wide) on one it does
JAGE_TEST(events, a_scroll_view_shows_its_scrollers_by_mode_and_visibility) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".jage-scroller { width: 24px; } .jage-scroller--horizontal { width: auto; height: 24px; } "
                                  ".jage-scroller__low-button, .jage-scroller__high-button { display: flex; height: 24px; } "
                                  ".jage-scroller--horizontal > .jage-scroller__low-button, .jage-scroller--horizontal > .jage-scroller__high-button { width: 24px; height: auto; } "
                                  "ScrollView { position: absolute; left: 10px; top: 10px; width: 200px; height: 100px; } .row { height: 60px; width: 150px; flex-shrink: 0; } .wide { width: 250px; }"));
    const auto view = [](const char* name, const char* mode, const char* h, const char* v, int rows) {
        std::string m = std::string("<ScrollView name=\"") + name + "\" mode=\"" + mode + "\" horizontal-scrollbar=\"" + h + "\" vertical-scrollbar=\"" + v + "\">";
        for (int i = 0; i < rows; ++i) m += i == 1 ? "<VisualElement class=\"row wide\"/>" : "<VisualElement class=\"row\"/>";
        return m + "</ScrollView>";
    };
    JAGE_CHECK(doc.load_markup("<UI>" + view("v-auto", "vertical", "auto", "auto", 3) + view("h-auto", "horizontal", "auto", "auto", 3) + view("vh-auto", "both", "auto", "auto", 3) +
                               view("v-always", "vertical", "always", "always", 3) + view("h-always", "horizontal", "always", "always", 1) +
                               view("vh-hidden", "both", "hidden", "hidden", 3) + view("v-fits", "vertical", "auto", "auto", 1) + "</UI>"));
    doc.set_size(1920, 1080);
    doc.set_pixel_grid(1 / 1.5f);
    for (int i = 0; i < 4; ++i) (void)doc.update(0.016f);
    struct Parts { ui::Element* content = nullptr; ui::Element* v = nullptr; ui::Element* h = nullptr; };
    const auto parts = [&](const char* name) {
        Parts p;
        for (const ui::ElementPtr& c : doc.find(name)->children()) {
            if (c->has_class("jage-scroll__content")) p.content = c.get();
            if (c->has_class("jage-scroller--vertical")) p.v = c.get();
            if (c->has_class("jage-scroller--horizontal")) p.h = c.get();
        }
        return p;
    };
    const auto shown = [](const ui::Element* bar) { return bar->style().display != ui::Display::None; };
    // each of a box's two edges rounds by at most half a pixel, so a size is within a pixel (1.5 points) of the exact one
    constexpr float pixel = 1.5f, bar = 24, view_w = 200, view_h = 100, left_w = view_w - bar, left_h = view_h - bar, rows_h = 3 * 60, rows_w = 150 + 250 + 150, widest = 250;
    const auto size_is = [](const ui::Element* e, float w, float h) { return std::abs(e->box().rect.width - w) <= pixel && std::abs(e->box().rect.height - h) <= pixel; };
    Parts p = parts("v-auto");
    JAGE_CHECK(size_is(p.content, left_w, rows_h) && shown(p.v) && shown(p.h) && size_is(p.v, bar, left_h) && size_is(p.h, left_w, bar) && std::abs(p.h->box().rect.y - left_h) <= pixel);
    p = parts("h-auto");
    JAGE_CHECK(size_is(p.content, rows_w, left_h) && !shown(p.v) && shown(p.h) && size_is(p.h, view_w, bar));
    p = parts("vh-auto");
    JAGE_CHECK(size_is(p.content, widest, rows_h) && shown(p.v) && shown(p.h));
    p = parts("v-always");
    JAGE_CHECK(size_is(p.content, left_w, rows_h) && shown(p.v) && !shown(p.h) && size_is(p.v, bar, view_h));
    p = parts("h-always");
    JAGE_CHECK(size_is(p.content, view_w, left_h) && !shown(p.v) && shown(p.h) && !p.h->enabled());
    p = parts("vh-hidden");
    JAGE_CHECK(size_is(p.content, widest, rows_h) && !shown(p.v) && !shown(p.h));
    p = parts("v-fits");
    JAGE_CHECK(size_is(p.content, view_w, 60) && !shown(p.v) && !shown(p.h));
}

// Touch scrolling: a finger drags the content along the view's mode, clamped at the ends by default; elastic past them,
// ever more slowly, springing back within Elasticity seconds once let go; unrestricted wherever it goes. A mouse never drags it.
JAGE_TEST(events, a_touch_drags_a_scroll_views_content_clamped_elastic_or_unrestricted) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".jage-scroller { width: 0; } ScrollView { width: 100px; height: 100px; } .row { height: 100px; flex-shrink: 0; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><ScrollView name="view" scroll-deceleration-rate="0"><VisualElement class="row"/><VisualElement class="row"/><VisualElement class="row"/></ScrollView></UI>)"));
    doc.set_size(300, 300);
    (void)doc.update(0.016f);
    ui::Element& view = *doc.find("view");
    const auto drag = [&](float from, float to, bool touch) {
        ui::PointerEvent p{};
        p.x = 50;
        p.y = from;
        p.button = ui::PointerButton::Left;
        p.touch = touch;
        doc.pointer_down(p);
        p.y = to;
        doc.pointer_move(p);
        doc.pointer_up(p);
    };
    drag(90, 10, false);
    JAGE_CHECK(view.box().scroll_y == 0);  // a mouse
    drag(90, 10, true);
    JAGE_CHECK(view.box().scroll_y == 80);
    drag(90, 5, true);
    JAGE_CHECK(view.box().scroll_y == 165);
    drag(90, 10, true);
    JAGE_CHECK(view.box().scroll_y == 200);  // clamped at the end, 300 - 100
    view.set_attribute("touch-scroll-type", "elastic");
    drag(90, 40, true);
    // 50 past the end of a 100 viewport: offset 200 + 50 / (50 + 100) * 100
    JAGE_CHECK(std::abs(view.box().scroll_y - (200 + 100.0f / 3.0f)) < 0.01f);
    for (int i = 0; i < 120; ++i) (void)doc.update(0.016f);
    JAGE_CHECK(view.box().scroll_y == 200);  // sprung back
    view.set_attribute("touch-scroll-type", "unrestricted");
    drag(90, 40, true);
    for (int i = 0; i < 10; ++i) (void)doc.update(0.016f);
    JAGE_CHECK(view.box().scroll_y == 250);

    // JAGE's own touch constants (manual 13): a fresh view of 30 rows, 2900 pixels to scroll
    const auto fresh = [](ui::Document& d, const std::string& attributes) -> ui::Element& {
        (void)d.add_stylesheet(".jage-scroller { width: 0; } ScrollView { width: 100px; height: 100px; } .row { height: 100px; flex-shrink: 0; }");
        std::string rows;
        for (int i = 0; i < 30; ++i) rows += "<VisualElement class=\"row\"/>";
        (void)d.load_markup("<UI><ScrollView name=\"view\" " + attributes + ">" + rows + "</ScrollView></UI>");
        d.set_size(300, 300);
        (void)d.update(0.016f);
        return *d.find("view");
    };
    const auto touch = [](ui::Document& d, int phase, float y) {
        ui::PointerEvent p{};
        p.x = 50;
        p.y = y;
        p.button = ui::PointerButton::Left;
        p.touch = true;
        if (phase == 0) d.pointer_down(p); else if (phase == 1) d.pointer_move(p); else d.pointer_up(p);
    };
    // a flick of six 60 Hz moves of 10 pixels each, 600 pixels a second
    const auto flick = [&](ui::Document& d) {
        touch(d, 0, 90);
        for (int i = 1; i <= 6; ++i) { (void)d.update(1.0f / 60); touch(d, 1, 90 - 10.0f * static_cast<float>(i)); }
    };
    {
        // the dead zone of 8 pixels: 7 pixels stay a tap, 9 drag the content the whole travel
        ui::Document d;
        ui::Element& v = fresh(d, "scroll-deceleration-rate=\"0\"");
        touch(d, 0, 90); touch(d, 1, 83); touch(d, 2, 83);
        const float tapped = v.box().scroll_y;
        touch(d, 0, 90); touch(d, 1, 81); touch(d, 2, 81);
        JAGE_CHECK(tapped == 0 && v.box().scroll_y == 9);
    }
    {
        // the glide is the same at any frame rate: one release, 3 seconds at 60 Hz and at 24 Hz, within half a pixel
        ui::Document a, b;
        ui::Element& va = fresh(a, "");
        ui::Element& vb = fresh(b, "");
        flick(a); touch(a, 2, 30);
        flick(b); touch(b, 2, 30);
        for (int i = 0; i < 180; ++i) (void)a.update(1.0f / 60);
        for (int i = 0; i < 72; ++i) (void)b.update(1.0f / 24);
        JAGE_CHECK(va.box().scroll_y > 160 && std::abs(va.box().scroll_y - vb.box().scroll_y) < 0.5f);
    }
    {
        // the release point is the last move: the content follows a lift past the last move, and a finger that rested 100 ms does not fling
        ui::Document d;
        ui::Element& v = fresh(d, "");
        touch(d, 0, 90); touch(d, 1, 50); touch(d, 2, 30);
        const float lifted = v.box().scroll_y;
        ui::Document r;
        ui::Element& vr = fresh(r, "");
        flick(r);
        for (int i = 0; i < 6; ++i) (void)r.update(1.0f / 60);
        touch(r, 2, 30);
        for (int i = 0; i < 60; ++i) (void)r.update(1.0f / 60);
        JAGE_CHECK(lifted == 60 && std::abs(vr.box().scroll_y - 60) < 1.0f);
    }
}

// A scroll view taller in content than in view shows its scroller (here 24-pixel arrows, the tracker, a dragger as long
// as the view's share), takes its width from the content, and the arrows and the dragger scroll it.
JAGE_TEST(events, a_scroll_view_shows_its_scroller_and_the_scroller_scrolls_it) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".jage-scroller { width: 24px; } .jage-scroller__low-button, .jage-scroller__high-button { display: flex; height: 24px; } .row { height: 30px; }"));
    std::string rows;
    for (int i = 0; i < 10; ++i) rows += "<VisualElement class=\"row\"/>";
    JAGE_CHECK(doc.load_markup("<UI><ScrollView name=\"view\" style=\"width: 200px; height: 100px\">" + rows + "</ScrollView></UI>"));
    doc.set_size(400, 400);
    JAGE_CHECK(doc.update(0.016f));
    ui::Element& view = *doc.find("view");
    ui::Element* content = nullptr;
    ui::Element* dragger = nullptr;
    ui::Element* high = nullptr;
    // the vertical scroller's parts: the first of each in tree order
    view.visit([&](ui::Element& e) { if (e.has_class("jage-scroll__content")) content = &e; if (e.has_class("jage-scroller__dragger") && dragger == nullptr) dragger = &e; if (e.has_class("jage-scroller__high-button") && high == nullptr) high = &e; });
    JAGE_CHECK(content != nullptr && dragger != nullptr && high != nullptr);
    JAGE_CHECK(content->box().rect.width == 176 && content->box().rect.height == 300);  // 200 less the scroller's 24
    // the tracker is 100 - 2 x 24 = 52 long; the view shows a third of the content
    JAGE_CHECK(std::abs(dragger->box().rect.height - 52.0f / 3.0f) < 0.01f && dragger->box().rect.y == 0);
    const ui::Rect hb = high->box().world;
    ui::PointerEvent press{};
    press.x = hb.x + hb.width / 2;
    press.y = hb.y + hb.height / 2;
    doc.pointer_down(press);
    doc.pointer_up(press);
    JAGE_CHECK(doc.update(0.016f) && view.box().scroll_y == 18);  // one arrow's step, `wheel-step`'s default
    const ui::Rect db = dragger->box().world;
    press.x = db.x + db.width / 2;
    press.y = db.y + 2;
    doc.pointer_down(press);
    ui::PointerEvent move = press;
    move.y += 1000;
    doc.pointer_move(move);
    doc.pointer_up(move);
    JAGE_CHECK(doc.update(0.016f) && view.box().scroll_y == 200);  // dragged to the end: the content's 300 less the view's 100
    JAGE_CHECK(std::abs(dragger->box().rect.y - (52.0f - 52.0f / 3.0f)) < 0.01f);
}

// A ScrollView scrolls what is in its content element: a row added, inserted or removed through the view lands in and leaves that
// element, clear_children keeps the content and the scrollers, so no caller puts a row beside the content where it never scrolls.
JAGE_TEST(events, a_row_added_to_a_scroll_view_goes_into_its_content_and_scrolls) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><ScrollView name="view" style="width: 200px; height: 100px"/></UI>)"));
    doc.set_size(400, 400);
    ui::Element& view = *doc.find("view");
    const auto row = [](const char* name) {
        ui::ElementPtr e = ui::make_element("VisualElement");
        e->set_name(name);
        e->set_inline_property("height", "30px");
        return e;
    };
    ui::Element& content = view.content_container();
    JAGE_CHECK(&content != &view && content.has_class("jage-scroll__content") && view.child_count() == 3 && &doc.root().content_container() == &doc.root());
    for (int i = 0; i < 8; ++i) (void)view.add(row(("r" + std::to_string(i)).c_str()));
    ui::Element& first = view.insert(0, row("first"));
    JAGE_CHECK(view.child_count() == 3 && content.child_count() == 9 && first.parent() == &content && content.child(0) == &first);
    (void)doc.update(0.016f);
    JAGE_CHECK(content.box().rect.height == 270);
    ui::PointerEvent wheel{};
    wheel.x = view.box().world.x + 50;
    wheel.y = view.box().world.y + 50;
    wheel.wheel_y = -4000;
    doc.pointer_wheel(wheel);
    (void)doc.update(0.016f);
    JAGE_CHECK(view.box().scroll_y == 170 && doc.find("r7")->box().world.y + 30 == view.box().world.y + 100);  // the last row ends at the view's bottom edge
    JAGE_CHECK(view.remove(doc.find("r3")) != nullptr && content.child_count() == 8 && doc.find("r3") == nullptr);
    view.clear_children();
    JAGE_CHECK(content.child_count() == 0 && view.child_count() == 3);
    JAGE_CHECK(view.add(row("again")).parent() == &content);
    std::unordered_map<const ui::Element*, ui::Element*> copies;
    ui::ElementPtr copy = view.clone(copies);
    JAGE_CHECK(copy->add(row("copied")).parent() == &copy->content_container() && copy->child_count() == 3 && copy->content_container().child_count() == 2);
}

// A wheel over a row with a raw pointer handler scrolls the view above it; only an element that takes the wheel keeps it.
JAGE_TEST(events, a_wheel_over_an_element_with_a_pointer_handler_scrolls_its_view_unless_the_element_takes_it) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><ScrollView name="view" style="width: 200px; height: 100px"/></UI>)"));
    doc.set_size(400, 400);
    ui::Element& view = *doc.find("view");
    int seen = 0;
    for (int i = 0; i < 8; ++i) {
        ui::ElementPtr row = ui::make_element("VisualElement");
        row->set_name("r" + std::to_string(i));
        row->set_inline_property("height", "30px");
        row->on_pointer = [&seen](ui::Element&, const ui::PointerEventRef& ev) { if (ev.kind == "wheel") ++seen; };
        (void)view.add(std::move(row));
    }
    (void)doc.update(0.016f);
    ui::PointerEvent wheel{};
    wheel.x = view.box().world.x + 50;
    wheel.y = view.box().world.y + 15;
    wheel.wheel_y = -4000;
    doc.pointer_wheel(wheel);
    JAGE_CHECK(seen == 1 && view.box().scroll_y == 140);
    view.box().scroll_y = 0;
    view.mark_layout_dirty();
    (void)doc.update(0.016f);
    doc.find("r0")->set_takes_wheel(true);
    doc.pointer_wheel(wheel);
    JAGE_CHECK(seen == 2 && view.box().scroll_y == 0);
}

// Under overlay scrollers a tall ScrollView's content keeps the whole width: content as wide as the view has nothing sideways to scroll;
// a classic view's is 8 px narrower and shows its horizontal scroller from a row 4 px past the viewport.
JAGE_TEST(events, an_overlay_scroll_view_takes_no_width_for_its_vertical_scroller_and_a_classic_one_does) {
    struct View {
        ui::Document doc;
        ui::Element* view = nullptr;
        ui::Element* content = nullptr;
        ui::Element* vbar = nullptr;
        ui::Element* hbar = nullptr;
        float swipe_sideways() {
            ui::PointerEvent swipe{};
            swipe.x = view->box().world.x + 50;
            swipe.y = view->box().world.y + 50;
            swipe.wheel_x = -400;
            doc.pointer_wheel(swipe);
            (void)doc.update(0.016f);
            return view->box().scroll_x;
        }
    };
    const auto build = [](View& v, bool overlay, const char* row_style) {
        const std::string theme = overlay ? ":root { --jage-scroller-mode: overlay; } " : "";
        JAGE_CHECK(v.doc.add_stylesheet(theme + "ScrollView { position: absolute; left: 10px; top: 10px; width: 200px; height: 100px; } .row { height: 60px; flex-shrink: 0; }"));
        const std::string row = std::string("<VisualElement class=\"row\" style=\"") + row_style + "\"/>";
        JAGE_CHECK(v.doc.load_markup("<UI><ScrollView name=\"view\">" + row + row + row + "</ScrollView></UI>"));
        v.doc.set_size(400, 400);
        for (int i = 0; i < 3; ++i) (void)v.doc.update(0.016f);
        v.view = v.doc.find("view");
        for (const ui::ElementPtr& c : v.view->children()) {
            if (c->has_class("jage-scroll__content")) v.content = c.get();
            if (c->has_class("jage-scroller--vertical")) v.vbar = c.get();
            if (c->has_class("jage-scroller--horizontal")) v.hbar = c.get();
        }
        JAGE_CHECK(v.content != nullptr && v.vbar != nullptr && v.hbar != nullptr);
    };
    const auto shown = [](const ui::Element* bar) { return bar->style().display != ui::Display::None; };
    // content exactly as wide as the view
    View overlay_fit, classic_fit;
    build(overlay_fit, true, "");
    build(classic_fit, false, "");
    JAGE_CHECK(overlay_fit.content->box().rect.width == 200 && shown(overlay_fit.vbar) && !shown(overlay_fit.hbar) && !overlay_fit.hbar->enabled());
    JAGE_CHECK(overlay_fit.swipe_sideways() == 0);  // scroll_range's max_x is 0
    JAGE_CHECK(classic_fit.content->box().rect.width == 192 && shown(classic_fit.vbar) && !shown(classic_fit.hbar));
    JAGE_CHECK(classic_fit.swipe_sideways() == 0);
    // rows 4 px wider than the viewport a classic vertical scroller leaves, 4 px narrower than the view
    View overlay_wide, classic_wide;
    build(overlay_wide, true, "width: 196px");
    build(classic_wide, false, "width: 196px");
    JAGE_CHECK(!shown(overlay_wide.hbar) && overlay_wide.swipe_sideways() == 0);
    JAGE_CHECK(shown(classic_wide.hbar) && classic_wide.hbar->enabled() && classic_wide.swipe_sideways() == 4);
}

// The bottom 8 px of a tall overlay ScrollView belong to what is under them: no horizontal scroller lies there to take the click
// (a window test clicked a Fix button on the view's last row and hit the scroller's dragger).
JAGE_TEST(events, a_click_in_the_bottom_pixels_of_a_tall_overlay_scroll_view_reaches_the_element_under_it) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { --jage-scroller-mode: overlay; } ScrollView { position: absolute; left: 10px; top: 10px; width: 200px; height: 100px; } .row { height: 60px; flex-shrink: 0; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><ScrollView name="view"><Button name="first" class="row"/><Button name="second" class="row"/><Button name="third" class="row"/></ScrollView></UI>)"));
    doc.set_size(400, 400);
    for (int i = 0; i < 3; ++i) (void)doc.update(0.016f);
    std::vector<std::string> clicks;
    doc.on_event = [&](ui::Element& e, std::string_view ev) { if (ev == "click") clicks.push_back(e.name()); };
    const ui::Rect view = doc.find("view")->box().world;
    // 4 px above the view's bottom edge, over the second row (which spans 60 to 120 of the content)
    ui::PointerEvent at{view.x + 100, view.y + view.height - 4, ui::PointerButton::Left};
    doc.pointer_move(at);
    JAGE_CHECK(doc.hovered() == doc.find("second"));
    doc.pointer_down(at);
    doc.pointer_up(at);
    JAGE_CHECK(clicks.size() == 1 && clicks[0] == "second");
}

JAGE_TEST(flexbox, rows_columns_grow_shrink_wrap_align_absolute_and_percent) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
#row { flex-direction: row; width: 300px; height: 100px; padding: 10px; }
#a { width: 50px; } #b { flex-grow: 1; } #c { flex-grow: 2; margin: 5px; min-width: 20px; }
#col { flex-direction: column; width: 100px; height: 300px; align-items: center; }
#d { width: 40px; height: 50px; } #e { height: 50px; align-self: stretch; } #f { height: 50px; margin-top: auto; width: 10px; }
#shrink { flex-direction: row; width: 100px; }
#s1 { width: 80px; } #s2 { width: 80px; flex-shrink: 3; }
#wrap { flex-direction: row; flex-wrap: wrap; width: 100px; justify-content: space-between; align-content: flex-start; }
.w { width: 40px; height: 10px; }
#abs { width: 200px; height: 100px; }
#p { position: absolute; left: 10px; top: 20px; right: 30px; height: 25px; }
#q { position: absolute; right: 0; bottom: 0; width: 50%; height: 50%; }
#pc { width: 200px; height: 100px; flex-direction: row; }
#half { width: 50%; height: 100%; } #rest { flex-grow: 1; max-width: 30px; }
#center { width: 100px; height: 100px; justify-content: center; align-items: center; }
#dot { width: 10px; height: 10px; }
#txt { width: 100px; }
)"));
    JAGE_CHECK(doc.load_markup(R"(<UI>
<VisualElement name="row"><VisualElement name="a"/><VisualElement name="b"/><VisualElement name="c"/></VisualElement>
<VisualElement name="col"><VisualElement name="d"/><VisualElement name="e"/><VisualElement name="f"/></VisualElement>
<VisualElement name="shrink"><VisualElement name="s1"/><VisualElement name="s2"/></VisualElement>
<VisualElement name="wrap"><VisualElement class="w" name="w1"/><VisualElement class="w" name="w2"/><VisualElement class="w" name="w3"/></VisualElement>
<VisualElement name="abs"><VisualElement name="p"/><VisualElement name="q"/></VisualElement>
<VisualElement name="pc"><VisualElement name="half"/><VisualElement name="rest"/></VisualElement>
<VisualElement name="center"><VisualElement name="dot"/></VisualElement>
<Label name="txt">one two three four five six seven</Label>
</UI>)"));
    doc.set_size(400, 2000);
    JAGE_CHECK(doc.update());
    // row: a 50, free = 280 - 50 - 10 (c margins) = 220 split 1:2 -> b 73.33, c 146.67
    JAGE_CHECK(rect_is(doc.find("a"), 10, 10, 50, 80));
    JAGE_CHECK(rect_is(doc.find("b"), 60, 10, 73.33f, 80));
    JAGE_CHECK(rect_is(doc.find("c"), 138.33f, 15, 146.67f, 70));
    // column: d centred, e stretched, f pushed to the bottom by margin-top auto
    JAGE_CHECK(rect_is(doc.find("d"), 30, 100, 40, 50));
    JAGE_CHECK(rect_is(doc.find("e"), 0, 150, 100, 50));
    JAGE_CHECK(rect_is(doc.find("f"), 45, 350, 10, 50));
    // shrink: 160 in 100, overflow 60 distributed by shrink * base: s1 1*80, s2 3*80 -> s1 -15, s2 -45
    JAGE_CHECK(rect_is(doc.find("s1"), 0, 400, 65, 0) || rect_is(doc.find("s1"), 0, 400, 65, doc.find("s1")->box().world.height));
    JAGE_CHECK(near(doc.find("s2")->box().world.width, 35));
    // wrap: two per line with space-between, third on the second line
    JAGE_CHECK(rect_is(doc.find("w1"), 0, 400, 40, 10) && rect_is(doc.find("w2"), 60, 400, 40, 10) && rect_is(doc.find("w3"), 0, 410, 40, 10));
    // absolute
    const ui::Rect ar = doc.find("abs")->box().world;
    JAGE_CHECK(rect_is(doc.find("p"), ar.x + 10, ar.y + 20, 160, 25) && rect_is(doc.find("q"), ar.x + 100, ar.y + 50, 100, 50));
    // percent and max-width
    const ui::Rect pr = doc.find("pc")->box().world;
    JAGE_CHECK(rect_is(doc.find("half"), pr.x, pr.y, 100, 100) && rect_is(doc.find("rest"), pr.x + 100, pr.y, 30, 100));
    // centring
    const ui::Rect cr = doc.find("center")->box().world;
    JAGE_CHECK(rect_is(doc.find("dot"), cr.x + 45, cr.y + 45, 10, 10));
    // text wraps inside its width with the default metrics (8.4 px per char at 14 px): 100 px holds 11 characters
    const ui::Element* txt = doc.find("txt");
    JAGE_CHECK(txt->box().world.width == 100 && txt->box().world.height > 17.5f * 3);
    // pick
    JAGE_CHECK(ui::pick(doc.root(), cr.x + 50, cr.y + 50) == doc.find("dot") && ui::pick(doc.root(), cr.x + 1, cr.y + 1) == doc.find("center"));
    const std::string dump = doc.dump();
    JAGE_CHECK(dump.find("VisualElement#row [0 0 300 100]") != std::string::npos);
}

JAGE_TEST(flexbox, an_absolute_child_resolves_against_the_parents_padding_box) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
#parent { width: 200px; height: 100px; padding: 10px; border-width: 2px; }
#cover { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }
#part { position: absolute; left: 10%; top: 50%; width: 50%; height: 25%; }
#stays { position: absolute; width: 20px; height: 20px; }
#slider { width: 200px; padding: 6px; }
)"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="parent"><VisualElement name="cover"/><VisualElement name="part"/><VisualElement name="stays"/></VisualElement><Slider name="slider"/></UI>)"));
    doc.set_size(400, 400);
    JAGE_CHECK(doc.update());
    const ui::Rect pr = doc.find("parent")->box().world;
    const ui::Rect cover = doc.find("cover")->box().world;
    std::printf("    cover at (%g, %g) size %g x %g\n", static_cast<double>(cover.x - pr.x), static_cast<double>(cover.y - pr.y), static_cast<double>(cover.width), static_cast<double>(cover.height));
    JAGE_CHECK(rect_is(doc.find("cover"), pr.x + 2, pr.y + 2, 196, 96));
    // percentages of the 196 x 96 padding box
    JAGE_CHECK(rect_is(doc.find("part"), pr.x + 2 + 19.6f, pr.y + 2 + 48, 98, 24));
    // without offsets the child keeps its place at the start of the content box
    JAGE_CHECK(rect_is(doc.find("stays"), pr.x + 12, pr.y + 12, 20, 20));
    // a control's own parts stay inside its padding
    const ui::Element* slider = doc.find("slider");
    const ui::Rect sr = slider->box().world;
    const std::vector<ui::Element*> track = doc.query(".jage-slider__track");
    JAGE_CHECK(track.size() == 1 && rect_is(track[0], sr.x + 6, sr.y + 6 + 9, 188, 4));
}

JAGE_TEST(flexbox, nested_containers_ask_the_measure_once_per_distinct_leaf_request) {
    // equal measure requests of one pass share one answer: nested containers lay out children several times
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet("VisualElement { flex-direction: row; } Label { padding: 0; margin: 0; font-size: 14px; }"));
    std::string markup = "<UI>";
    constexpr int kDepth = 8;
    for (int d = 0; d < kDepth; ++d) markup += "<VisualElement name=\"c" + std::to_string(d) + "\"><Label name=\"l" + std::to_string(d) + "\">Label number " + std::to_string(d) + "</Label>";
    for (int d = 0; d < kDepth; ++d) markup += "</VisualElement>";
    markup += "</UI>";
    JAGE_CHECK(doc.load_markup(markup));
    std::uint32_t calls = 0;
    const ui::MeasureFunction counting = [&](const ui::MeasureRequest& r) {
        ++calls;
        const float size = r.element->style().font_size;
        ui::MeasureResult m;
        m.width = size * 0.6f * static_cast<float>(r.element->text().size());
        m.height = size * 1.25f;
        m.baseline = size;
        return m;
    };
    doc.set_size(800, 600);
    JAGE_CHECK(doc.update());  // resolves the styles
    const ui::LayoutStats stats = ui::layout(doc.root(), 800, 600, counting);
    JAGE_CHECK(calls == stats.evaluations && stats.measures > stats.evaluations);
    // four distinct requests per leaf (base, min-content probe, cross, final); a container's virtual layout runs once per
    // available box and pass, so the requests grow with the depth (5 per level) instead of multiplying (over 1000 before)
    JAGE_CHECK(stats.evaluations == static_cast<std::uint32_t>(kDepth) * 4 && stats.measures <= static_cast<std::uint32_t>(kDepth) * 20);
    // each label sits right of the previous one: the nesting did not change the geometry
    float x = 0;
    bool in_row = true;
    for (int d = 0; d < kDepth; ++d) { const ui::Element* l = doc.find("l" + std::to_string(d)); in_row = in_row && l != nullptr && near(l->box().world.x, x) && near(l->box().world.width, 8.4f * static_cast<float>(l->text().size())); if (l != nullptr) x += l->box().world.width; }
    JAGE_CHECK(in_row);
}

JAGE_TEST(flexbox, auto_min_size_keeps_items_at_their_min_content_like_css) {
    // CSS Flexbox 4.5: min-width auto is the content-based minimum for items that neither scroll nor clip
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
Label { padding: 0; margin: 0; font-size: 14px; }
#row { flex-direction: row; width: 60px; }
#clip { overflow: hidden; }
#fixed { min-width: 10px; }
#basis { flex-direction: row; width: 300px; }
#zero { flex: 1 1 0; } #wide { flex: 1 1 0; }
)"));
    JAGE_CHECK(doc.load_markup(R"(<UI>
<VisualElement name="row"><Label name="h">Hierarchy</Label><Label name="f">Focus here</Label><Label name="clip">Clipped</Label><Label name="fixed">Explicit</Label></VisualElement>
<VisualElement name="basis"><Label name="zero">x</Label><Label name="wide">Supercalifragilisticexpialidocious</Label></VisualElement>
</UI>)"));
    doc.set_size(400, 400);
    JAGE_CHECK(doc.update());
    // the default metrics measure 8.4 px per character at 14 px: "Hierarchy" 75.6, the longest word of "Focus here" 42
    JAGE_CHECK(near(doc.find("h")->box().world.width, 75.6f) && near(doc.find("f")->box().world.width, 42));
    // overflow hidden and an explicit min-width opt out of the content minimum and shrink further
    JAGE_CHECK(doc.find("clip")->box().world.width < 58.8f && doc.find("fixed")->box().world.width < 67.2f);
    JAGE_CHECK(doc.find("clip")->box().world.width >= 0 && doc.find("fixed")->box().world.width >= 10);
    // flex: 1 1 0 shares the row equally (150 each) but never below the min-content of the long word (34 characters, 285.6)
    JAGE_CHECK(near(doc.find("wide")->box().world.width, 285.6f) && near(doc.find("zero")->box().world.width, 14.4f));
}

JAGE_TEST(events, hover_click_focus_keyboard_and_control_behaviours) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI>
<Button name="btn" text="Go" style="width: 100px; height: 30px"/>
<Toggle name="tog" text="Flag" style="width: 100px; height: 20px"/>
<Slider name="sld" low="0" high="10" value="5" style="width: 114px; height: 22px"/>
<TextField name="tf" style="width: 100px; height: 22px" max-length="8"/>
<ListView name="lv" style="width: 100px; height: 100px"/>
<Dropdown name="dd" choices="One,Two,Three" style="width: 100px; height: 22px"/>
<ScrollView name="sv" style="width: 100px; height: 50px"><VisualElement style="height: 300px"/></ScrollView>
</UI>)"));
    doc.set_size(300, 600);
    JAGE_CHECK(doc.update());
    std::vector<std::string> events;
    doc.on_event = [&](ui::Element& e, std::string_view ev) { events.push_back(e.name() + ":" + std::string(ev)); };
    int clicks = 0;
    doc.find("btn")->on_click = [&](ui::Element&) { ++clicks; };
    const ui::Rect b = doc.find("btn")->box().world;
    doc.pointer_move(ui::PointerEvent{b.x + 5, b.y + 5});
    JAGE_CHECK(doc.hovered() == doc.find("btn") && doc.find("btn")->has_pseudo(ui::Pseudo::Hover));
    doc.pointer_down(ui::PointerEvent{b.x + 5, b.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(doc.find("btn")->has_pseudo(ui::Pseudo::Active) && doc.focused() == doc.find("btn"));
    doc.pointer_up(ui::PointerEvent{b.x + 5, b.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(clicks == 1 && !doc.find("btn")->has_pseudo(ui::Pseudo::Active));
    // a release outside is not a click
    doc.pointer_down(ui::PointerEvent{b.x + 5, b.y + 5, ui::PointerButton::Left});
    doc.pointer_up(ui::PointerEvent{b.x + 500, b.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(clicks == 1);
    // toggle
    const ui::Rect t = doc.find("tog")->box().world;
    doc.pointer_down(ui::PointerEvent{t.x + 5, t.y + 5, ui::PointerButton::Left}); doc.pointer_up(ui::PointerEvent{t.x + 5, t.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(doc.find("tog")->checked());
    doc.key_down(ui::KeyEvent{ui::Key::Space});
    JAGE_CHECK(!doc.find("tog")->checked());
    // slider drag: thumb travels width - 14; x at 7 + 100 * 0.3 -> 3
    const ui::Rect s = doc.find("sld")->box().world;
    doc.pointer_down(ui::PointerEvent{s.x + 7 + 30, s.y + 10, ui::PointerButton::Left});
    JAGE_CHECK(near(static_cast<float>(doc.find("sld")->value()), 3.0f, 0.05f));
    doc.pointer_move(ui::PointerEvent{s.x + 7 + 100, s.y + 10});
    doc.pointer_up(ui::PointerEvent{s.x + 7 + 100, s.y + 10, ui::PointerButton::Left});
    JAGE_CHECK(near(static_cast<float>(doc.find("sld")->value()), 10.0f, 0.05f));
    doc.key_down(ui::KeyEvent{ui::Key::Left});
    JAGE_CHECK(near(static_cast<float>(doc.find("sld")->value()), 9.5f, 0.05f));
    // text field typing, caret, backspace, max length
    doc.focus(doc.find("tf"));
    doc.text_input("hello");
    doc.key_down(ui::KeyEvent{ui::Key::Left});
    doc.text_input("X");
    JAGE_CHECK(doc.find("tf")->text() == "hellXo" && doc.find("tf")->caret() == 5);
    doc.key_down(ui::KeyEvent{ui::Key::Backspace});
    JAGE_CHECK(doc.find("tf")->text() == "hello");
    doc.key_down(ui::KeyEvent{ui::Key::End});
    doc.text_input("wörld!");
    JAGE_CHECK(doc.find("tf")->text() == "hellowör");  // max-length 8 in code points
    // tab order over the focusable controls
    doc.focus(doc.find("btn"));
    doc.key_down(ui::KeyEvent{ui::Key::Tab});
    JAGE_CHECK(doc.focused() == doc.find("tog"));
    doc.key_down(ui::KeyEvent{ui::Key::Tab, true});
    JAGE_CHECK(doc.focused() == doc.find("btn"));
    // dropdown opens a popup and selects
    const ui::Rect d = doc.find("dd")->box().world;
    doc.pointer_down(ui::PointerEvent{d.x + 5, d.y + 5, ui::PointerButton::Left}); doc.pointer_up(ui::PointerEvent{d.x + 5, d.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(doc.update());
    std::vector<ui::Element*> items = doc.query(".jage-dropdown__item");
    JAGE_CHECK(items.size() == 3);
    const ui::Rect it = items[2]->box().world;
    doc.pointer_down(ui::PointerEvent{it.x + 2, it.y + 2, ui::PointerButton::Left}); doc.pointer_up(ui::PointerEvent{it.x + 2, it.y + 2, ui::PointerButton::Left});
    JAGE_CHECK(doc.update() && doc.find("dd")->selected_index() == 2 && doc.query(".jage-dropdown__item").empty() && doc.find("dd")->child(0)->text() == "Three");
    // scroll by wheel, clamped to the content
    const ui::Rect sv = doc.find("sv")->box().world;
    doc.pointer_wheel(ui::PointerEvent{sv.x + 5, sv.y + 5, ui::PointerButton::None, 0, -40});
    JAGE_CHECK(near(doc.find("sv")->box().scroll_y, 40) && doc.update());
    doc.pointer_wheel(ui::PointerEvent{sv.x + 5, sv.y + 5, ui::PointerButton::None, 0, -1000});
    JAGE_CHECK(near(doc.find("sv")->box().scroll_y, 250));
    JAGE_CHECK(std::find(events.begin(), events.end(), "btn:click") != events.end() && std::find(events.begin(), events.end(), "tog:change") != events.end() && std::find(events.begin(), events.end(), "dd:open") != events.end());
    // disabled controls ignore input
    doc.find("btn")->set_enabled(false);
    JAGE_CHECK(doc.update());
    doc.pointer_down(ui::PointerEvent{b.x + 5, b.y + 5, ui::PointerButton::Left}); doc.pointer_up(ui::PointerEvent{b.x + 5, b.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(clicks == 1);
}

JAGE_TEST(binding, a_bound_number_reads_back_whole_and_a_bar_fills_smoothly) {
    // %.6g showed 1234.56789012 as 1234.57 and a bar filled in whole percents
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI>
<TextField name="wide" bind="v.wide" style="width: 100px"/>
<TextField name="narrow" bind="v.narrow" style="width: 100px"/>
<TextField name="large" bind="v.large" style="width: 100px"/>
<TextField name="small" bind="v.small" style="width: 100px"/>
<ProgressBar name="bar" value="33.375" style="width: 400px"/>
</UI>)"));
    j::Object v;
    v.emplace_back("wide", j::Value(1234.56789012345));
    v.emplace_back("narrow", j::Value(static_cast<double>(16384.123f)));
    v.emplace_back("large", j::Value(100000.0));
    v.emplace_back("small", j::Value(0.0001));
    j::Object root;
    root.emplace_back("v", j::Value(std::move(v)));
    doc.set_data_source(std::make_shared<ui::JsonSource>(j::Value(std::move(root))));
    doc.set_size(500, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(std::strtod(doc.find("wide")->text().c_str(), nullptr) == 1234.56789012345);
    JAGE_CHECK(doc.find("narrow")->text() == "16384.123");
    JAGE_CHECK(doc.find("large")->text() == "100000" && doc.find("small")->text() == "0.0001");  // positional, not 1e+05 and 1e-04
    std::string fill;
    for (const auto& c : doc.find("bar")->children()) if (c->has_class("jage-progress__fill")) fill = c->attribute("data-w");
    JAGE_CHECK(fill == "33.375%");
}

// bug: an integer text above INT64_MAX wrote 0, a label showed a large integer as 1.23457e+18, and a comma locale cut "2.5" to 2
JAGE_TEST(binding, large_integers_keep_their_digits_and_numbers_read_alike_in_any_locale) {
    const char* comma = nullptr;
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "fr_FR.UTF-8"})
        if (std::setlocale(LC_NUMERIC, name) != nullptr) { comma = name; break; }
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI>
<TextField name="u" bind="v.u" style="width: 300px"/>
<Label name="l" bind="v.l"/>
<VisualElement name="p" value="2.5"/>
</UI>)"));
    const double attribute = doc.find("p")->value();
    std::setlocale(LC_NUMERIC, "C");
    j::Value root;
    j::ParseError err;
    JAGE_CHECK(j::parse(R"({"v": {"u": 1, "l": 1234567890123456789}})", root, err));
    auto source = std::make_shared<ui::JsonSource>(root);
    doc.set_data_source(source);
    doc.set_size(500, 200);
    JAGE_CHECK(doc.update());
    doc.focus(doc.find("u"));
    doc.key_down(ui::KeyEvent{ui::Key::End});
    doc.key_down(ui::KeyEvent{ui::Key::Backspace});
    doc.text_input("18446744073709551615");
    const j::Value* u = source->root().find("v")->find("u");
    std::printf("    label %s, typed above INT64_MAX: %s, value=\"2.5\" under %s: %g\n", doc.find("l")->text().c_str(), j::write(*u).c_str(), comma != nullptr ? comma : "no comma locale", attribute);
    JAGE_CHECK(doc.find("l")->text() == "1234567890123456789");
    JAGE_CHECK(u->type() == j::Type::Int && u->as_uint() == 18446744073709551615ull);
    JAGE_CHECK(attribute == 2.5);
}

JAGE_TEST(binding, a_bound_number_keeps_its_value_and_kind_through_its_text) {
    // 2^53 showed as float text (9.007199e+15), an integer above 2^53 through a double, and typing turned a number into a string
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI>
<TextField name="big" bind="v.big" style="width: 200px"/>
<TextField name="id" bind="v.id" style="width: 200px"/>
<TextField name="count" bind="v.count" style="width: 200px"/>
</UI>)"));
    j::Value root;
    j::ParseError err;
    JAGE_CHECK(j::parse(R"({"v": {"big": 9007199254740992.0, "id": 9007199254740993, "count": 7}})", root, err));
    auto source = std::make_shared<ui::JsonSource>(root);
    doc.set_data_source(source);
    doc.set_size(500, 200);
    JAGE_CHECK(doc.update());
    std::printf("bound texts: %s, %s\n", doc.find("big")->text().c_str(), doc.find("id")->text().c_str());
    double big = 0;
    JAGE_CHECK(j::read_number(doc.find("big")->text(), big) && big == 9007199254740992.0 && doc.find("id")->text() == "9007199254740993");
    doc.focus(doc.find("count"));
    doc.key_down(ui::KeyEvent{ui::Key::End});
    doc.text_input("5");
    const j::Value* count = source->root().find("v")->find("count");
    std::printf("typed into a bound integer: %s\n", j::write(*count).c_str());
    JAGE_CHECK(count->type() == j::Type::Int && count->as_int() == 75);
    // a NaN or infinite style value is no number: the property keeps its value, and a NaN colour packs to 0
    ui::ComputedStyle st, parent;
    JAGE_CHECK(!ui::apply_declaration(st, "opacity", "nan", parent) && !ui::apply_declaration(st, "font-weight", "inf", parent) && !ui::apply_declaration(st, "rotate", "nan", parent));
    JAGE_CHECK(ui::apply_declaration(st, "font-weight", "1e30", parent) && st.font_weight == 1000 && ui::apply_declaration(st, "rotate", "0.5turn", parent) && st.rotate == 180.0f);
    const ui::Color nan_red{std::numeric_limits<float>::quiet_NaN(), 0, 0, 1};
    JAGE_CHECK(nan_red.packed() == 0xff000000u);
}

// A password field writes nothing to its data source, so no bound label, dump or data snapshot shows what is typed
JAGE_TEST(binding, a_password_field_writes_nothing_to_its_binding) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="pw" bind="login.pw" password="true" style="width: 200px"/><Label name="echo" bind="login.pw"/></UI>)"));
    j::Value root;
    j::ParseError err;
    JAGE_CHECK(j::parse(R"({"login": {"pw": ""}})", root, err));
    auto source = std::make_shared<ui::JsonSource>(root);
    doc.set_data_source(source);
    doc.set_size(500, 200);
    JAGE_CHECK(doc.update());
    doc.focus(doc.find("pw"));
    doc.text_input("s3cr3t");
    JAGE_CHECK(doc.update());
    const std::string data = j::write(source->root());
    std::printf("    data %s, label \"%s\"\n", data.c_str(), doc.find("echo")->text().c_str());
    JAGE_CHECK(doc.find("pw")->text() == "s3cr3t" && data.find("s3cr") == std::string::npos && doc.find("echo")->text().empty());
}

namespace {
void collect_binding_diagnostic(const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }
}  // namespace

// A password mask that would merge into its neighbour or show nothing is refused: a sheet names it as an issue
JAGE_TEST(stylesheet, a_password_mask_refuses_a_glyph_that_shows_nothing) {
    ui::ComputedStyle cs;
    const ui::ComputedStyle parent;
    int accepted = 0;
    for (const char* bad : {"\xCC\x81", "\xE2\x80\x8D", "\xE2\x80\x8B", "\xC2\xAD", "\xE2\x80\xAE", "\xEF\xBB\xBF", "\xC2\x85", "\x7F", "\xED\xA0\x80", "\xE1\x84\x80", "\xF0\x9F\x87\xA9", " ", "\xE3\x80\x80"})
        accepted += ui::apply_declaration(cs, "password-mask", std::string("'") + bad + "'", parent) ? 1 : 0;
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><TextField class=\"pw\" password=\"true\"/></UI>"));
    JAGE_CHECK(doc.add_stylesheet(".pw { password-mask: '\xE2\x80\x8B'; }", "mask.uss"));
    doc.set_size(200, 100);
    (void)doc.update();
    std::printf("    refused values accepted: %d, issues %zu\n", accepted, doc.issues().size());
    JAGE_CHECK(accepted == 0 && doc.issues().size() == 1);  // a Hangul leading consonant, a regional indicator and the spaces among them
    JAGE_CHECK(ui::apply_declaration(cs, "password-mask", "'\xE2\x97\x8F'", parent) && ui::apply_declaration(cs, "password-mask", "'\xEA\xB0\x80'", parent));  // a black circle, a Hangul syllable
}

// A bound password field takes part in no binding: another bound field's write keeps its text, and one diagnostic names it
JAGE_TEST(binding, a_bound_password_field_keeps_its_text_when_the_source_changes) {
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink(&collect_binding_diagnostic, &messages);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="user" bind="login.user" style="width: 200px"/><TextField name="pw" bind="login.pw" password="true" style="width: 200px"/></UI>)"));
    j::Value root;
    j::ParseError err;
    JAGE_CHECK(j::parse(R"({"login": {"user": "", "pw": ""}})", root, err));
    auto source = std::make_shared<ui::JsonSource>(root);
    doc.set_data_source(source);
    doc.set_size(500, 200);
    JAGE_CHECK(doc.update());
    doc.focus(doc.find("pw"));
    doc.text_input("s3cr3t");
    doc.focus(doc.find("user"));
    doc.text_input("a");
    for (int i = 0; i < 3; ++i) (void)doc.update();
    jage::core::replace_diagnostic_sink(old, old_user);
    std::size_t naming = 0;
    for (std::size_t at = messages.find("'pw'"); at != std::string::npos; at = messages.find("'pw'", at + 1)) ++naming;
    std::printf("    password text kept %d, diagnostics naming the field %zu: %s", doc.find("pw")->text() == "s3cr3t", naming, messages.c_str());
    JAGE_CHECK(doc.find("pw")->text() == "s3cr3t" && naming == 1 && messages.find("s3cr") == std::string::npos && messages.find("login.") == std::string::npos);  // attribute names only
}

JAGE_TEST(binding, two_way_bindings_to_a_json_source) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI>
<Label name="name" bind="player.name"/>
<Label name="score" bind="player.score"/>
<TextField name="edit" bind="player.name" style="width: 100px"/>
<Toggle name="flag" bind="settings.sound"/>
<Slider name="vol" bind="settings.volume" low="0" high="100" style="width: 114px; height: 22px"/>
<ListView name="list" bind="items" bind-selected="selection" style="width: 100px; height: 100px"/>
<Dropdown name="mode" bind="settings.mode" choices="Easy,Normal,Hard"/>
</UI>)"));
    j::Value root;
    j::ParseError err;
    JAGE_CHECK(j::parse(R"({"player": {"name": "Dana", "score": 42}, "settings": {"sound": true, "volume": 30, "mode": "Hard"}, "items": ["Sword", {"name": "Shield"}, "Potion"]})", root, err));
    auto source = std::make_shared<ui::JsonSource>(root);
    doc.set_data_source(source);
    doc.set_size(300, 400);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("name")->text() == "Dana" && doc.find("score")->text() == "42" && doc.find("edit")->text() == "Dana");
    JAGE_CHECK(doc.find("flag")->checked() && doc.find("vol")->value() == 30 && doc.find("mode")->selected_index() == 2);
    JAGE_CHECK(doc.find("list")->child_count() == 3 && doc.find("list")->child(1)->text() == "Shield");
    // source -> elements on change
    JAGE_CHECK(source->set("player.score", j::Value(std::int64_t{43})) && doc.update() && doc.find("score")->text() == "43");
    // element -> source: typing into the field, toggling, sliding
    doc.focus(doc.find("edit"));
    doc.key_down(ui::KeyEvent{ui::Key::End});
    doc.text_input("!");
    JAGE_CHECK(source->root().find("player")->find("name")->as_string() == "Dana!");
    JAGE_CHECK(doc.update() && doc.find("name")->text() == "Dana!");  // the label follows
    const ui::Rect t = doc.find("flag")->box().world;
    doc.pointer_down(ui::PointerEvent{t.x + 5, t.y + 5, ui::PointerButton::Left}); doc.pointer_up(ui::PointerEvent{t.x + 5, t.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(!source->root().find("settings")->find("sound")->as_bool());
    doc.focus(doc.find("vol"));
    doc.key_down(ui::KeyEvent{ui::Key::End});
    JAGE_CHECK(source->root().find("settings")->find("volume")->as_double() == 100);
    // list selection writes the index
    const ui::Rect item = doc.find("list")->child(2)->box().world;
    doc.pointer_down(ui::PointerEvent{item.x + 2, item.y + 2, ui::PointerButton::Left}); doc.pointer_up(ui::PointerEvent{item.x + 2, item.y + 2, ui::PointerButton::Left});
    JAGE_CHECK(doc.find("list")->selected_index() == 2 && source->root().find("selection")->as_double() == 2);
    std::vector<std::string> changed;
    source->on_changed = [&](std::string_view p) { changed.emplace_back(p); };
    doc.key_down(ui::KeyEvent{ui::Key::Up});
    JAGE_CHECK(doc.find("list")->selected_index() == 1 && changed.size() == 1 && changed[0] == "selection");
    JAGE_CHECK(source->set("selection", j::Value(std::int64_t{0})) && doc.update() && doc.find("list")->selected_index() == 0 && doc.find("list")->child(0)->has_pseudo(ui::Pseudo::Selected));
    // the item list shrinks and grows with the source
    j::Value fewer;
    JAGE_CHECK(j::parse(R"(["A"])", fewer, err) && source->set("items", fewer) && doc.update() && doc.find("list")->child_count() == 1);
}

JAGE_TEST(cascade, media_conditions_select_rules_by_profile_platform_size_locale_and_direction) {
    ui::Document fresh;
    JAGE_CHECK(fresh.media_context().profile == "desktop" && !fresh.media_context().platform.empty());  // the platform adapter's profile
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
:root { --h: 22px; }
.row { height: var(--h); padding: 2px; width: 100px; }
@media (profile: handheld) { :root { --h: 40px; } .row { width: 200px; } }
@media (profile: console), (platform: android) { .row { width: 300px; } }
@media (size: compact) and (dir: rtl) { .row { padding: 9px; } }
@media (locale: ja) { .row { font-size: 21px; } }
@media not (profile: kids) { .row { opacity: 0.5; } }
@media (min-width: 500) and (max-width: 700) { .row { left: 7px; } }
)", "test"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="root"><VisualElement name="r" class="row"/></VisualElement></UI>)"));
    doc.set_ui_profile("desktop");
    doc.set_media_platform("macos");
    doc.set_size(800, 600);
    JAGE_CHECK(doc.update());
    const ui::Element& r = *doc.find("r");
    JAGE_CHECK(r.style().height == ui::Length::px(22) && r.style().width == ui::Length::px(100) && r.style().padding[0] == 2 && r.style().opacity == 0.5f && r.style().left.is_auto() && r.style().font_size == 14);
    // a profile switch restyles: the handheld profile overrides the variable and the width
    doc.set_ui_profile("handheld");
    JAGE_CHECK(doc.update() && r.style().height == ui::Length::px(40) && r.style().width == ui::Length::px(200));
    doc.set_ui_profile("console");
    JAGE_CHECK(doc.update() && r.style().height == ui::Length::px(22) && r.style().width == ui::Length::px(300));
    doc.set_ui_profile("kids");
    doc.set_media_platform("android");
    JAGE_CHECK(doc.update() && r.style().width == ui::Length::px(300) && r.style().opacity == 1.0f);  // the platform alternative, and `not` no longer holds
    // the size class, the text direction and the locale
    doc.set_size(550, 400);
    JAGE_CHECK(doc.update() && r.style().left == ui::Length::px(7) && r.style().padding[0] == 2);
    doc.root().set_inline_property("direction", "rtl");
    JAGE_CHECK(doc.update() && doc.update() && doc.media_context().right_to_left && r.style().padding[0] == 9);
    doc.set_size(800, 600);
    doc.set_media_locale("ja-JP");
    JAGE_CHECK(doc.update() && r.style().font_size == 21 && r.style().left.is_auto() && r.style().padding[0] == 2);
    // a condition that does not parse is an issue of its sheet
    JAGE_CHECK(!doc.add_stylesheet("@media (colour: blue) { .x { width: 1px; } }", "bad") && !doc.issues().empty());
}

// USS scale: one factor or x and y (a percentage; a third value, the z factor, is dropped), picked where it draws about the centre, and it
// transitions like rotate and translate.
JAGE_TEST(events, a_scaled_element_is_picked_where_it_draws_and_its_scale_transitions) {
    ui::Document doc;
    doc.set_size(400, 400);
    JAGE_CHECK(doc.add_stylesheet(".s { position: absolute; left: 100px; top: 100px; width: 100px; height: 100px; scale: 2 50% 1; transition: scale 1s linear; } .s.big { scale: 3; }"));
    ui::Element& b = doc.root().add(ui::make_element("VisualElement"));
    b.add_class("s");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(b.style().scale_x == 2 && b.style().scale_y == 0.5f);
    JAGE_CHECK(ui::pick(doc.root(), 60, 150) == &b);   // x spans 50..250 about the centre 150
    JAGE_CHECK(ui::pick(doc.root(), 150, 110) != &b);  // y spans 125..175
    JAGE_CHECK(ui::pick(doc.root(), 150, 130) == &b);
    b.add_class("big");
    JAGE_CHECK(doc.update(0.0f) && doc.has_active_transitions());
    JAGE_CHECK(doc.update(0.5f) && near(b.style().scale_x, 2.5f, 0.02f) && near(b.style().scale_y, 1.75f, 0.02f));
    ui::ComputedStyle cs;
    const ui::ComputedStyle parent;
    JAGE_CHECK(!ui::apply_declaration(cs, "scale", "2 x", parent) && ui::apply_declaration(cs, "scale", "none", parent) && cs.scale_x == 1);
}

// Arrow keys trickle down from the root and bubble back; StopPropagation ends the walk, PreventDefault keeps the focus.
JAGE_TEST(events, navigation_events_trickle_down_then_bubble_and_stop_or_prevent_their_default) {
    ui::Document doc;
    doc.set_size(300, 300);
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="panel"><Button name="a" text="A"/><Button name="b" text="B"/></VisualElement></UI>)"));
    JAGE_CHECK(doc.update());
    ui::Element* panel = doc.find("panel");
    ui::Element* a = doc.find("a");
    ui::Element* b = doc.find("b");
    std::vector<std::string> order;
    auto record = [&order](std::string name) { return [&order, name](ui::Element&, ui::NavigationEvent& n) { order.push_back(name + (n.trickle_down ? "-trickle" : "")); }; };
    doc.root().on_navigation_trickle = record("root");
    panel->on_navigation_trickle = record("panel");
    a->on_navigation_trickle = record("a");
    a->on_navigation = record("a");
    panel->on_navigation = record("panel");
    doc.root().on_navigation = record("document");
    doc.focus(a);
    doc.key_down(ui::KeyEvent{ui::Key::Down});
    JAGE_CHECK((order == std::vector<std::string>{"root-trickle", "panel-trickle", "a-trickle", "a", "panel", "document"}));
    JAGE_CHECK(doc.focused() == b);
    // StopPropagation in the trickle-down phase: no further handler, the focus still moves
    order.clear();
    panel->on_navigation_trickle = [&](ui::Element&, ui::NavigationEvent& n) { order.emplace_back("panel-trickle"); n.stopped = true; };
    doc.key_down(ui::KeyEvent{ui::Key::Up});
    JAGE_CHECK((order == std::vector<std::string>{"root-trickle", "panel-trickle"}) && doc.focused() == a);
    // PreventDefault: every handler hears it, the focus stays
    order.clear();
    panel->on_navigation_trickle = [&](ui::Element&, ui::NavigationEvent& n) { order.emplace_back("panel-trickle"); n.prevented = true; };
    doc.key_down(ui::KeyEvent{ui::Key::Down});
    JAGE_CHECK(order.size() == 6 && doc.focused() == a);
    // a direction without a neighbour keeps the focus; a move sent to an element starts from it
    panel->on_navigation_trickle = nullptr;
    JAGE_CHECK(!doc.navigate(*a, ui::NavigationDirection::Up) && doc.focused() == a);
    JAGE_CHECK(doc.navigate(*a, ui::NavigationDirection::Down) && doc.focused() == b);
    JAGE_CHECK(doc.navigate(*b, ui::NavigationDirection::Up) && doc.focused() == a);
    // without a focus the root is the target and a move focuses the first navigable element
    doc.focus(nullptr);
    order.clear();
    doc.key_down(ui::KeyEvent{ui::Key::Right});
    JAGE_CHECK(doc.focused() == a && (order == std::vector<std::string>{"root-trickle", "document"}));
}

// A move's default: the nearest navigable element past the focused edge, cross-axis overlap first.
JAGE_TEST(events, a_navigation_move_focuses_the_spatial_neighbour_in_its_direction) {
    ui::Document doc;
    doc.set_size(400, 400);
    JAGE_CHECK(doc.add_stylesheet("Button { position: absolute; margin: 0; padding: 0; min-height: 0; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI>
        <Button name="c" style="left: 100px; top: 100px; width: 50px; height: 50px"/>
        <Button name="d" style="left: 100px; top: 200px; width: 50px; height: 30px"/>
        <Button name="dl" style="left: 0px; top: 160px; width: 40px; height: 30px"/>
        <Button name="r1" style="left: 200px; top: 120px; width: 50px; height: 30px"/>
        <Button name="r2" style="left: 160px; top: 0px; width: 30px; height: 30px"/>
        <VisualElement name="plain" style="position: absolute; left: 100px; top: 160px; width: 50px; height: 30px"/>
        <Button name="gone" style="left: 100px; top: 155px; width: 50px; height: 30px; display: none"/>
    </UI>)"));
    JAGE_CHECK(doc.update());
    ui::Element* c = doc.find("c");
    JAGE_CHECK(doc.navigation_neighbour(*c, ui::NavigationDirection::Down) == doc.find("d"));    // overlapping before the nearer dl
    JAGE_CHECK(doc.navigation_neighbour(*c, ui::NavigationDirection::Right) == doc.find("r1"));  // overlapping before the nearer r2
    JAGE_CHECK(doc.navigation_neighbour(*c, ui::NavigationDirection::Left) == doc.find("dl"));   // the only one past the left edge
    JAGE_CHECK(doc.navigation_neighbour(*c, ui::NavigationDirection::Up) == doc.find("r2"));
    JAGE_CHECK(doc.navigation_neighbour(*c, ui::NavigationDirection::None) == nullptr);
    doc.focus(c);
    doc.key_down(ui::KeyEvent{ui::Key::Down});
    JAGE_CHECK(doc.focused() == doc.find("d"));
    // a disabled element is no neighbour
    doc.find("d")->set_enabled(false);
    (void)doc.update();
    doc.focus(c);
    doc.key_down(ui::KeyEvent{ui::Key::Down});
    JAGE_CHECK(doc.focused() == doc.find("dl"));
}

// Keys a control takes stay its own; Enter and Space submit, and the submit's default clicks unless prevented.
JAGE_TEST(events, controls_keep_their_keys_and_a_submit_clicks_unless_prevented) {
    ui::Document doc;
    doc.set_size(300, 300);
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="tf" text="ab"/><Slider name="sld" low="0" high="10"/><Button name="ok" text="OK"/><Toggle name="tog" text="T"/></UI>)"));
    JAGE_CHECK(doc.update());
    ui::Element* tf = doc.find("tf");
    ui::Element* sld = doc.find("sld");
    ui::Element* ok = doc.find("ok");
    int moves = 0;
    doc.root().on_navigation = [&](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Move) ++moves; };
    doc.focus(tf);
    tf->set_caret(2);
    doc.key_down(ui::KeyEvent{ui::Key::Left});
    JAGE_CHECK(doc.focused() == tf && tf->caret() == 1 && moves == 0);
    doc.key_down(ui::KeyEvent{ui::Key::Down});
    JAGE_CHECK(doc.focused() == sld && moves == 1);
    doc.key_down(ui::KeyEvent{ui::Key::Right});
    JAGE_CHECK(doc.focused() == sld && sld->value() > 0 && moves == 1);
    doc.key_down(ui::KeyEvent{ui::Key::Down});
    JAGE_CHECK(doc.focused() == ok && moves == 2);
    int clicks = 0;
    ok->on_click = [&](ui::Element&) { ++clicks; };
    doc.key_down(ui::KeyEvent{ui::Key::Enter});
    JAGE_CHECK(clicks == 1);
    doc.root().on_navigation_trickle = [&](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Submit) n.prevented = true; };
    doc.key_down(ui::KeyEvent{ui::Key::Space});
    JAGE_CHECK(clicks == 1 && !doc.submit(*ok));
    doc.root().on_navigation_trickle = nullptr;
    JAGE_CHECK(doc.submit(*ok) && clicks == 2);
    JAGE_CHECK(doc.submit(*doc.find("tog")) && doc.find("tog")->checked());
    JAGE_CHECK(!doc.submit(*tf));  // a text field has no click
}

// Escape is a cancel once no overlay or text field took it: the pad first, then a text field's blur, then the event from the focus.
JAGE_TEST(events, cancel_trickles_down_and_bubbles_and_escape_reaches_it_last) {
    ui::Document doc;
    doc.set_size(320, 480);
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="menu"><Button name="a" text="A"/><TextField name="tf" text="x"/><NumberField name="n" value="3"/></VisualElement></UI>)"));
    JAGE_CHECK(doc.update());
    ui::Element* menu = doc.find("menu");
    ui::Element* a = doc.find("a");
    std::vector<std::string> order;
    auto record = [&order](std::string name) { return [&order, name](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Cancel) order.push_back(name + (n.trickle_down ? "-trickle" : "")); }; };
    doc.root().on_navigation_trickle = record("root");
    menu->on_navigation_trickle = record("menu");
    a->on_navigation_trickle = record("a");
    a->on_navigation = record("a");
    menu->on_navigation = record("menu");
    doc.root().on_navigation = record("root");
    doc.focus(a);
    doc.key_down(ui::KeyEvent{ui::Key::Escape});
    JAGE_CHECK((order == std::vector<std::string>{"root-trickle", "menu-trickle", "a-trickle", "a", "menu", "root"}));
    JAGE_CHECK(doc.focused() == a);  // no default: the focus stays
    // nobody stopped or prevented it: not taken; a handler that prevents it takes it and the rest still hear it
    order.clear();
    JAGE_CHECK(!doc.cancel(*a) && order.size() == 6);
    menu->on_navigation = [&](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Cancel) { order.emplace_back("menu"); n.prevented = true; } };
    order.clear();
    JAGE_CHECK(doc.cancel(*a) && order.size() == 6);
    // StopPropagation ends the walk and takes it
    menu->on_navigation_trickle = [&](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Cancel) { order.emplace_back("menu-trickle"); n.stopped = true; } };
    order.clear();
    JAGE_CHECK(doc.cancel(*a) && (order == std::vector<std::string>{"root-trickle", "menu-trickle"}));
    menu->on_navigation_trickle = record("menu");
    menu->on_navigation = record("menu");
    // a focused text field takes Escape as its blur; the next Escape is a cancel from the root
    doc.focus(doc.find("tf"));
    order.clear();
    doc.key_down(ui::KeyEvent{ui::Key::Escape});
    JAGE_CHECK(doc.focused() == nullptr && order.empty());
    doc.key_down(ui::KeyEvent{ui::Key::Escape});
    JAGE_CHECK((order == std::vector<std::string>{"root-trickle", "root"}));
    // an open number pad takes Escape and a cancel sent from anywhere first, and closes without a change
    ui::Element* n = doc.find("n");
    doc.focus(n);
    (void)doc.update();
    JAGE_CHECK(doc.query(".jage-number-pad").size() == 1);
    order.clear();
    doc.key_down(ui::KeyEvent{ui::Key::Escape});
    JAGE_CHECK(doc.query(".jage-number-pad").empty() && order.empty() && n->value() == 3 && doc.focused() == n);
    doc.focus(nullptr);
    doc.focus(n);
    (void)doc.update();
    JAGE_CHECK(doc.query(".jage-number-pad").size() == 1);
    JAGE_CHECK(doc.cancel(*a) && doc.query(".jage-number-pad").empty() && order.empty());
    // with the pad closed, Escape in the number field is a text field's blur
    doc.key_down(ui::KeyEvent{ui::Key::Escape});
    JAGE_CHECK(doc.focused() == nullptr && order.empty());
}

// A held Escape acts nowhere: no pad closes, nothing blurs, no cancel goes out; the key callbacks still hear it.
JAGE_TEST(events, a_held_escape_acts_nowhere) {
    ui::Document doc;
    doc.set_size(320, 480);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="a" text="A"/><TextField name="tf" text="x"/><NumberField name="n" value="3"/></UI>)"));
    JAGE_CHECK(doc.update());
    int cancels = 0, repeats = 0;
    doc.root().on_navigation = [&](ui::Element&, ui::NavigationEvent& e) { if (e.kind == ui::NavigationEvent::Kind::Cancel) ++cancels; };
    doc.root().on_key = [&](ui::Element&, ui::KeyboardEvent& k) { if (k.repeat) ++repeats; };
    ui::KeyEvent held{ui::Key::Escape};
    held.repeat = true;
    // the pad closes on the first Escape; the repeat that follows (a long Android Back press) leaves the field focused
    ui::Element* n = doc.find("n");
    doc.focus(n);
    (void)doc.update();
    JAGE_CHECK(doc.query(".jage-number-pad").size() == 1);
    doc.key_down(ui::KeyEvent{ui::Key::Escape});
    doc.key_down(held);
    JAGE_CHECK(doc.query(".jage-number-pad").empty() && doc.focused() == n && cancels == 0);
    // a repeat with the pad open closes nothing
    doc.focus(nullptr);
    doc.focus(n);
    (void)doc.update();
    doc.key_down(held);
    JAGE_CHECK(doc.query(".jage-number-pad").size() == 1 && doc.focused() == n);
    // a text field keeps the focus; a button sends no cancel
    doc.focus(doc.find("tf"));
    doc.key_down(held);
    JAGE_CHECK(doc.focused() == doc.find("tf"));
    doc.focus(doc.find("a"));
    doc.key_down(held);
    JAGE_CHECK(doc.focused() == doc.find("a") && cancels == 0 && repeats == 4);
}

// The dump shows a margin as declared: a percentage with its sign and auto by name, where it printed 5 for 5%.
JAGE_TEST(events, the_dump_shows_a_margins_declared_unit) {
    ui::Document doc;
    doc.set_size(256, 200);
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="card" style="height: 20px; margin: 0 auto 5% 2px"/></UI>)"));
    (void)doc.update();
    const std::string dump = doc.dump();
    std::printf("    %s", dump.c_str());
    JAGE_CHECK(dump.find("#card [") != std::string::npos && dump.find("mar 0/auto/5%/2 ") != std::string::npos);
}

// A percentage padding resolves against the containing block's width on every side, as a margin does; a restyle keeps it.
JAGE_TEST(events, a_percentage_padding_resolves_against_the_columns_width) {
    ui::Document doc;
    doc.set_size(400, 300);
    JAGE_CHECK(doc.add_stylesheet(".card { padding: 10% 0 5% 2px; } .card.lit { background-color: #ffffff; } .tail { padding-left: 25%; height: 4px; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="column" style="width: 256px"><VisualElement name="card" class="card"><VisualElement name="inner" style="height: 20px"/></VisualElement><VisualElement name="tail" class="tail"><VisualElement name="dot" style="height: 4px"/></VisualElement></VisualElement></UI>)"));
    (void)doc.update();
    for (const ui::DocumentIssue& i : doc.issues()) std::printf("    issue: %s\n", i.message.c_str());
    JAGE_CHECK(doc.issues().empty());
    const ui::Rect card = doc.find("card")->box().world, inner = doc.find("inner")->box().world, dot = doc.find("dot")->box().world;
    std::printf("    card %g %g %g %g, inner %g %g %g, dot %g\n", static_cast<double>(card.x), static_cast<double>(card.y), static_cast<double>(card.width), static_cast<double>(card.height),
                static_cast<double>(inner.x), static_cast<double>(inner.y), static_cast<double>(inner.width), static_cast<double>(dot.x));
    // 10% and 5% of the 256 px column are 25.6 and 12.8, top and bottom alike; 25% of it is 64
    JAGE_CHECK(std::fabs(inner.y - card.y - 25.6f) < 0.01f && std::fabs(card.height - (25.6f + 20 + 12.8f)) < 0.01f && inner.x - card.x == 2 && inner.width == 254);
    JAGE_CHECK(dot.x - card.x == 64);
    const std::string dump = doc.dump();
    JAGE_CHECK(dump.find("#card.card [") != std::string::npos && dump.find("pad 10%/0/5%/2 ") != std::string::npos);
    // a narrower column resolves them again: 12.8, 6.4 and 32 at 128 px
    doc.find("column")->set_inline_property("width", "128px");
    (void)doc.update();
    const ui::Rect card2 = doc.find("card")->box().world, inner2 = doc.find("inner")->box().world, dot2 = doc.find("dot")->box().world;
    const ui::ComputedStyle& cs = doc.find("card")->style();
    std::printf("    at 128 px: padding %g/%g, inner at %g, dot at %g\n", static_cast<double>(cs.padding[0]), static_cast<double>(cs.padding[2]), static_cast<double>(inner2.y - card2.y),
                static_cast<double>(dot2.x - card2.x));
    JAGE_CHECK(std::fabs(cs.padding[0] - 12.8f) < 0.01f && std::fabs(cs.padding[2] - 6.4f) < 0.01f && std::fabs(inner2.y - card2.y - 12.8f) < 0.01f && dot2.x - card2.x == 32);
    // on a pixel grid a percentage padding lands on whole pixels as a pixel padding does: 12.8 is 13, 6.4 is 6
    doc.set_pixel_grid(1);
    (void)doc.update();
    JAGE_CHECK(doc.find("card")->style().padding[0] == 13 && doc.find("card")->style().padding[2] == 6 && doc.find("inner")->box().world.y - doc.find("card")->box().world.y == 13);
}

// A cascade that no layout follows (the end of an update with a hovered element) keeps a percentage padding's pixels.
JAGE_TEST(events, a_restyle_without_a_layout_keeps_a_percentage_padding) {
    ui::Document doc;
    doc.set_size(400, 300);
    JAGE_CHECK(doc.add_stylesheet(".card { padding: 10% 0 5% 0; height: 60px; } .card.lit { background-color: #ffffff; } .jig { height: 4px; }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="column" style="width: 256px"><VisualElement name="card" class="card"/><VisualElement name="jig" class="jig"/></VisualElement></UI>)"));
    (void)doc.update();
    ui::PointerEvent p{};
    p.x = 100;
    p.y = 30;
    doc.pointer_move(p);
    (void)doc.update();
    ui::Element& card = *doc.find("card");
    ui::Element& jig = *doc.find("jig");
    JAGE_CHECK(std::fabs(card.style().padding[0] - 25.6f) < 0.01f);
    // a handler that moves its element in every round reaches the round cap; its last call restyles the card's colour only
    int calls = 0;
    jig.on_geometry_changed = [&](ui::Element& e, const ui::Rect&, const ui::Rect&) {
        ++calls;
        e.set_inline_property("width", calls % 2 == 0 ? "10px" : "11px");
        card.toggle_class("lit", calls % 2 == 1);
    };
    jig.set_inline_property("width", "12px");
    (void)doc.update();
    std::printf("    %d geometry calls, card lit %d, padding %g/%g\n", calls, card.has_class("lit") ? 1 : 0, static_cast<double>(card.style().padding[0]), static_cast<double>(card.style().padding[2]));
    JAGE_CHECK(calls == ui::Document::kLayoutRounds && std::fabs(card.style().padding[0] - 25.6f) < 0.01f && std::fabs(card.style().padding[2] - 12.8f) < 0.01f);
}

// The dump names the safe rectangle under the root while insets are set; `jage ui layout|render --safe-insets` sets them.
JAGE_TEST(events, the_dump_names_the_safe_rectangle) {
    ui::Document doc;
    doc.set_size(320, 480);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="a" text="A"/></UI>)"));
    (void)doc.update();
    JAGE_CHECK(doc.dump().find("safe ") == std::string::npos);
    doc.set_safe_insets({40, 20, 40, 10});
    (void)doc.update();
    const std::string dump = doc.dump();
    const std::size_t first = dump.find('\n');
    JAGE_CHECK(first != std::string::npos && dump.compare(first + 1, 23, "safe 10 40 290 400\n  Bu") == 0);
    doc.set_safe_insets({});
    JAGE_CHECK(doc.dump().find("safe ") == std::string::npos);
    const jage::core::Command* ui_command = jage::core::find_command("ui");
    JAGE_CHECK(ui_command != nullptr);
    if (ui_command == nullptr) return;
    const std::string fixture = std::string(JAGE_UI_FIXTURES) + "/layout.uxml";
    const std::string_view good[] = {"layout", fixture, "--size", "320x240", "--safe-insets", "10,0,10,20"};
    const std::string_view short_list[] = {"layout", fixture, "--safe-insets", "10,0,10"};
    const std::string_view not_number[] = {"layout", fixture, "--safe-insets", "10,0,x,4"};
    const std::string_view hex[] = {"layout", fixture, "--safe-insets", "0x10,0,0,0"};
    const std::string_view missing[] = {"layout", fixture, "--safe-insets"};
    const std::string_view render_bad[] = {"render", fixture, "--out", "unused.png", "--safe-insets", "1,2,3,inf"};
    JAGE_CHECK(ui_command->fn(good) == 0);
    JAGE_CHECK(ui_command->fn(short_list) == 2 && ui_command->fn(not_number) == 2 && ui_command->fn(hex) == 2 && ui_command->fn(missing) == 2 && ui_command->fn(render_bad) == 2);
}

// Geometry changes carry the old and new rect; a handler that relayouts gets rounds up to Document::kLayoutRounds.
JAGE_TEST(events, geometry_changes_report_the_old_and_new_rect_and_relayouts_stop_at_the_cap) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& box = doc.root().add(ui::make_element("VisualElement"));
    box.set_inline_property("width", "50px");
    box.set_inline_property("height", "20px");
    std::vector<std::pair<ui::Rect, ui::Rect>> seen;
    box.on_geometry_changed = [&](ui::Element&, const ui::Rect& from, const ui::Rect& to) { seen.emplace_back(from, to); };
    JAGE_CHECK(doc.update());
    JAGE_CHECK(seen.size() == 1 && seen[0].first.width == 0 && seen[0].second.width == 50 && seen[0].second.height == 20);
    seen.clear();
    (void)doc.update();
    JAGE_CHECK(seen.empty());
    box.set_inline_property("width", "80px");
    JAGE_CHECK(doc.update() && seen.size() == 1 && seen[0].first.width == 50 && seen[0].second.width == 80);
    int rounds = 0;
    box.on_geometry_changed = [&](ui::Element& e, const ui::Rect&, const ui::Rect& to) { ++rounds; e.set_inline_property("width", std::to_string(static_cast<int>(to.width) + 1) + "px"); };
    const std::uint64_t warnings = jage::core::diagnostic_counts().warning;
    box.set_inline_property("width", "90px");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(rounds == ui::Document::kLayoutRounds && box.box().rect.width == 94 && jage::core::diagnostic_counts().warning == warnings + 1);
    // a handler that settles costs one round more
    rounds = 0;
    box.on_geometry_changed = [&](ui::Element& e, const ui::Rect&, const ui::Rect& to) { ++rounds; if (to.width < 100) e.set_inline_property("width", "100px"); };
    JAGE_CHECK(doc.update() && rounds == 2 && box.box().rect.width == 100);
}

// The used margins after layout: percentages of the containing width and the space an auto margin takes.
JAGE_TEST(flexbox, the_used_margins_resolve_percentages_and_auto) {
    ui::Document doc;
    doc.set_size(400, 300);
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="o" style="padding: 5px 20px 15px 10px"><VisualElement name="w" style="width: 200px; height: 100px; margin-left: 10%; margin-top: 4px; margin-right: auto"/></VisualElement></UI>)"));
    JAGE_CHECK(doc.update());
    const ui::LayoutBox& w = doc.find("w")->box();
    JAGE_CHECK(near(w.margin[0], 4, 0.01f) && near(w.margin[1], 133, 0.01f) && near(w.margin[2], 0, 0.01f) && near(w.margin[3], 37, 0.01f));
    JAGE_CHECK(near(w.rect.x, 47, 0.01f) && near(w.rect.y, 9, 0.01f));
}

// A sheet with an active @media block of variables derives them when the active set changes, not on every update.
JAGE_TEST(events, an_active_media_variables_block_allocates_nothing_while_steady) {
    ui::Document doc;
    doc.set_size(320, 240);
    JAGE_CHECK(doc.add_stylesheet(":root { --a: 1px; --b: 2px; --c: 3px; } @media (min-width: 10px) { :root { --h: 40px; } } .box { height: var(--h); }"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="b" class="box"/></UI>)"));
    for (int i = 0; i < 10; ++i) (void)doc.update(1.0f / 60);
    JAGE_CHECK(doc.find("b")->box().rect.height == 40);
    jage::test_alloc::count = 0;
    jage::test_alloc::watch = true;
    for (int i = 0; i < 100; ++i) (void)doc.update(1.0f / 60);
    jage::test_alloc::watch = false;
    JAGE_CHECK(!jage::test_alloc::counts() || jage::test_alloc::count.load() == 0);
    doc.set_size(5, 240);
    (void)doc.update();
    JAGE_CHECK(doc.find("b")->box().rect.height != 40);
}

namespace {
// every element's layout rect and world rect in tree order
std::vector<ui::Rect> boxes(const ui::Element& root) {
    std::vector<ui::Rect> out;
    root.visit([&](const ui::Element& e) { out.push_back(e.box().rect); out.push_back(e.box().world); });
    return out;
}
bool same_boxes(const std::vector<ui::Rect>& a, const std::vector<ui::Rect>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].x != b[i].x || a[i].y != b[i].y || a[i].width != b[i].width || a[i].height != b[i].height) return false;
    return true;
}
}  // namespace

// The design's acceptance: the controls fixture relaid out 120 times with one scratch after a warm-up allocates nothing.
JAGE_TEST(flexbox, a_reused_layout_scratch_relays_out_the_controls_fixture_without_allocating) {
    ui::Document doc;
    std::string markup;
    const std::string dir = std::string(JAGE_UI_FIXTURES);
    JAGE_CHECK(jage::platform::read_text(dir + "/controls.uxml", markup));
    const ui::FileResolver files = [&](std::string_view path, std::string& out) { return jage::platform::read_text(dir + "/" + std::string(path), out); };
    JAGE_CHECK(doc.load_markup(markup, "controls.uxml", files));
    doc.set_size(320, 240);
    (void)doc.update();
    ui::LayoutScratch scratch;
    for (int i = 0; i < 10; ++i) (void)ui::layout(doc.root(), 320, 240, nullptr, 0, scratch);
    jage::test_alloc::count = 0;
    jage::test_alloc::watch = true;
    for (int i = 0; i < 120; ++i) (void)ui::layout(doc.root(), 320, 240, nullptr, 0, scratch);
    jage::test_alloc::watch = false;
    JAGE_CHECK(!jage::test_alloc::counts() || jage::test_alloc::count.load() == 0);
    JAGE_CHECK(scratch.bytes() > 0 && scratch.cache_lookups() > 0);
}

// One scratch across layouts of a changing tree gives every box a fresh scratch gives: no stale cache entry or frame survives.
JAGE_TEST(flexbox, a_reused_scratch_lays_out_like_a_fresh_one_while_the_tree_changes) {
    ui::Document doc;
    doc.set_size(300, 400);
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="row" style="flex-direction: row; flex-wrap: wrap; width: 200px">
        <Label name="a" text="alpha beta" style="width: 70px"/><Label name="b" text="gamma"/><VisualElement name="c" style="width: 90px; height: 20px"/>
        <VisualElement name="d" style="flex-grow: 1; height: 10px"><Label text="delta epsilon zeta"/></VisualElement></VisualElement>
        <ScrollView name="sv" style="height: 120px"><Label text="one"/><Label text="two two"/></ScrollView></UI>)"));
    ui::Element& row = *doc.find("row");
    struct { ui::ElementPtr element; } held;
    const auto check = [&](const char* step) {
        (void)doc.update();
        const std::vector<ui::Rect> reused = boxes(doc.root());
        (void)ui::layout(doc.root(), doc.width(), doc.height(), nullptr, 0);
        const bool same = same_boxes(reused, boxes(doc.root()));
        if (!same) std::printf("    differs after: %s\n", step);
        JAGE_CHECK(same);
    };
    check("load");
    held.element = row.remove(doc.find("b"));
    check("remove a child");
    row.insert(0, std::move(held.element));
    check("re-add it first");
    doc.find("a")->set_inline_property("width", "150px");
    check("widen a child");
    row.set_inline_property("flex-wrap", "wrap-reverse");
    check("wrap-reverse");
    row.set_inline_property("flex-wrap", "nowrap");
    check("no wrap");
    doc.find("c")->set_inline_property("width", "30px");
    row.set_inline_property("flex-wrap", "wrap");
    check("narrow and wrap");
    doc.set_size(180, 400);
    check("a narrower panel");
    doc.find("sv")->add(ui::make_element("Label")).set_text("three three three");
    check("a child in the scroll view");
}

// The layout caches stay under 2.5 probes a lookup for 16-byte aligned elements with round widths (no low-bit indexing).
JAGE_TEST(flexbox, the_layout_caches_probe_little_for_aligned_elements_with_round_widths) {
    ui::Document doc;
    doc.set_size(2000, 2000);
    std::string markup = "<UI><VisualElement style=\"flex-direction: row; flex-wrap: wrap\">";
    for (int i = 0; i < 600; ++i) markup += "<Label text=\"x\" style=\"width: " + std::to_string(32 * (1 + i % 4)) + "px\"/>";
    markup += "</VisualElement></UI>";
    JAGE_CHECK(doc.load_markup(markup));
    (void)doc.update();
    const double lookups = static_cast<double>(doc.layout_scratch().cache_lookups()), probes = static_cast<double>(doc.layout_scratch().cache_probes());
    std::printf("    %.0f lookups, %.2f probes each\n", lookups, lookups > 0 ? probes / lookups : 0.0);
    JAGE_CHECK(lookups > 600 && probes / lookups < 2.5);  // linear probing at load 0.5: about 1.5 for a hit, 2.5 for a miss
}

// The dragger's box is rounded from the tracker's absolute edge on the pixel grid, also from a fractional origin.
JAGE_TEST(events, the_dragger_is_rounded_on_the_pixel_grid_from_a_fractional_origin) {
    ui::Document doc;
    doc.set_pixel_grid(1.5f);
    JAGE_CHECK(doc.add_stylesheet(".jage-scroller { width: 24px; } .row { height: 30px; }"));
    std::string rows;
    for (int i = 0; i < 10; ++i) rows += "<VisualElement class=\"row\"/>";
    JAGE_CHECK(doc.load_markup("<UI><ScrollView name=\"view\" style=\"position: absolute; left: 10.3px; top: 7.7px; width: 200px; height: 100.4px\">" + rows + "</ScrollView></UI>"));
    doc.set_size(400, 400);
    (void)doc.update();
    ui::Element& view = *doc.find("view");
    ui::Element* dragger = nullptr;
    view.visit([&](ui::Element& e) { if (e.has_class("jage-scroller__dragger") && dragger == nullptr) dragger = &e; });
    JAGE_CHECK(dragger != nullptr);
    if (dragger == nullptr) return;
    const auto on_grid = [](float v) { return std::fabs(v * 1.5f - std::round(v * 1.5f)) < 0.001f; };
    for (float offset : {0.0f, 37.3f, 200.0f}) {
        view.box().scroll_y = offset;
        view.mark_layout_dirty();
        (void)doc.update();
        const ui::Rect w = dragger->box().world;
        JAGE_CHECK(on_grid(w.y) && on_grid(w.y + w.height) && w.height > 0);
    }
}

// A horizontal scroller's dragger drags the view to its end.
JAGE_TEST(events, a_horizontal_dragger_drags_the_view) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".jage-scroller--horizontal { height: 20px; } .cell { width: 100px; height: 20px; flex-shrink: 0; }"));
    std::string cells;
    for (int i = 0; i < 6; ++i) cells += "<VisualElement class=\"cell\"/>";
    JAGE_CHECK(doc.load_markup("<UI><ScrollView name=\"view\" mode=\"horizontal\" style=\"width: 200px; height: 80px\">" + cells + "</ScrollView></UI>"));
    doc.set_size(400, 400);
    (void)doc.update(0.016f);
    (void)doc.update(0.016f);
    ui::Element& view = *doc.find("view");
    ui::Element* dragger = nullptr;
    view.visit([&](ui::Element& e) { if (e.has_class("jage-scroller__dragger") && e.parent() != nullptr && e.parent()->parent() != nullptr && e.parent()->parent()->has_class("jage-scroller--horizontal")) dragger = &e; });
    JAGE_CHECK(dragger != nullptr);
    if (dragger == nullptr) return;
    const ui::Rect db = dragger->box().world;
    JAGE_CHECK(db.width > 0 && std::fabs(db.width - 200.0f / 3.0f) < 1.0f);
    ui::PointerEvent press{};
    press.x = db.x + 2;
    press.y = db.y + db.height / 2;
    doc.pointer_down(press);
    ui::PointerEvent move = press;
    move.x += 1000;
    doc.pointer_move(move);
    doc.pointer_up(move);
    (void)doc.update(0.016f);
    JAGE_CHECK(view.box().scroll_x == 400 && std::fabs(dragger->box().world.x + dragger->box().world.width - (view.box().world.x + 200)) < 1.0f);
}

// A password field's text is never written to markup: neither its typed text nor the authored text attribute
JAGE_TEST(markup, a_password_field_never_serializes_its_text) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><TextField name=\"pw\" text=\"initial\" password=\"true\"/><TextField name=\"plain\" text=\"shown\"/></UI>"));
    ui::Element* pw = doc.find("pw");
    JAGE_CHECK(pw != nullptr);
    if (pw == nullptr) return;
    pw->set_text("s3cr3t");
    const std::string out = ui::serialize_markup(doc.root());
    std::printf("    markup: %s", out.c_str());
    JAGE_CHECK(out.find("initial") == std::string::npos && out.find("s3cr3t") == std::string::npos && out.find("password=\"true\"") != std::string::npos && out.find("shown") != std::string::npos);
}

// The wrapper of a labelled password field writes no text to markup; its caption does
JAGE_TEST(markup, a_password_fields_wrapper_never_serializes_its_text) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"w\" class=\"jage-text-field\" text=\"q29-authored-secret\" label=\"q29-label-secret\"><Label text=\"Password\"/><TextField password=\"true\"/></VisualElement></UI>"));
    const std::string unmarked = ui::serialize_markup(doc.root());  // a hand-built wrapper with the class is no labelled field: unprotected
    if (ui::Element* w = doc.find("w")) { w->mark_field_wrapper(); w->remove_class("jage-text-field"); }
    const std::string out = ui::serialize_markup(doc.root());
    std::printf("    markup: %s", out.c_str());
    JAGE_CHECK(unmarked.find("q29-authored-secret") != std::string::npos && out.find("q29-") == std::string::npos && out.find("Password") != std::string::npos);
}

namespace {
void collect_diagnostic(const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }
}  // namespace

// No diagnostic carries a password field's text: typing, paste, keys over the length limit, a refused mask and the dump
JAGE_TEST(events, no_diagnostic_carries_a_password_fields_text) {
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink(&collect_diagnostic, &messages);
    {
        ui::Document doc;
        doc.set_size(200, 100);
        doc.on_clipboard_read = [](std::string& out) { out = "q7w"; return true; };
        JAGE_CHECK(doc.load_markup("<UI><TextField name=\"pw\" password=\"true\" max-length=\"6\" style=\"width: 120px; height: 24px; password-mask: 'ab'\"/></UI>"));
        ui::Element* pw = doc.find("pw");
        if (pw != nullptr) {
            (void)doc.update();
            doc.focus(pw);
            doc.text_input("s3cr3tXX");
            pw->set_selection(6, 0);
            doc.key_down({ui::Key::V, false, true});
            doc.key_down({ui::Key::C, false, true});
            doc.key_down({ui::Key::Backspace});
            (void)doc.update();
            (void)doc.dump();
            (void)ui::serialize_markup(doc.root());
        }
    }
    jage::core::replace_diagnostic_sink(old, old_user);
    std::printf("    %zu bytes of diagnostics\n", messages.size());
    JAGE_CHECK(messages.find("s3cr") == std::string::npos && messages.find("q7w") == std::string::npos);
}

// A wrapping row of several lines stretches each item to its own line, and align-content stretches the lines as in CSS.
JAGE_TEST(flexbox, a_wrapped_line_stretches_its_items_to_the_line_not_the_container) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".grid { flex-direction: row; flex-wrap: wrap; } .tall { height: 300px; } .card { width: 228px; margin: 6px; } .pic { width: 84px; height: 84px; }", "probe"));
    std::string cards;
    for (int i = 0; i < 10; ++i) cards += "<VisualElement class=\"card\" name=\"c" + std::to_string(i) + "\"><VisualElement class=\"pic\"/></VisualElement>";
    JAGE_CHECK(doc.load_markup("<UI><VisualElement class=\"grid\" name=\"grid\">" + cards + "</VisualElement><VisualElement class=\"grid tall\" name=\"tall\">" + cards + "</VisualElement></UI>"));
    doc.set_size(1280, 800);
    JAGE_CHECK(doc.update(0.016f));
    const ui::Element* grid = doc.find("grid");
    JAGE_CHECK(grid != nullptr && near(grid->box().rect.height, 192));
    if (grid == nullptr) return;
    JAGE_CHECK(rect_is(grid->children()[0].get(), 6, 6, 228, 84));
    JAGE_CHECK(rect_is(grid->children()[5].get(), 6, 102, 228, 84));
    // a definite cross size: the two lines share the free 108 pixels, each 150 high
    const ui::Element* tall = doc.find("tall");
    JAGE_CHECK(tall != nullptr && near(tall->box().rect.height, 300));
    if (tall == nullptr) return;
    JAGE_CHECK(rect_is(tall->children()[0].get(), 6, 198, 228, 138));
    JAGE_CHECK(rect_is(tall->children()[5].get(), 6, 348, 228, 138));
}

// background-scale takes three names (CSS Images 3's object-fit: fill, contain and cover); any other value is an unknown declaration.
JAGE_TEST(cascade, background_scale_takes_its_three_names) {
    ui::Document doc;
    (void)doc.add_stylesheet("#a { background-scale: stretch-to-fill; } #b { background-scale: scale-to-fit; } #c { background-scale: scale-and-crop; } #d { background-scale: fit; }", "scale.uss");
    JAGE_CHECK(doc.load_markup(R"(<UI><Image name="a"/><Image name="b"/><Image name="c"/><Image name="d"/></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update(0.016f));
    JAGE_CHECK(doc.find("a")->style().background_scale == ui::ScaleMode::StretchToFill);
    JAGE_CHECK(doc.find("b")->style().background_scale == ui::ScaleMode::ScaleToFit);
    JAGE_CHECK(doc.find("c")->style().background_scale == ui::ScaleMode::ScaleAndCrop);
    JAGE_CHECK(doc.find("d")->style().background_scale == ui::ScaleMode::StretchToFill);
    JAGE_CHECK(doc.issues().size() == 1 && doc.issues()[0].message == "unknown declaration background-scale: fit");
}

// A negative background-slice is 0 and one issue naming the sheet and the line it stands on, also when a variable gives it.
JAGE_TEST(stylesheet, a_negative_background_slice_is_zero_and_an_issue_naming_sheet_and_line) {
    ui::ComputedStyle cs;
    const ui::ComputedStyle parent;
    JAGE_CHECK(ui::apply_declaration(cs, "background-slice", "-8 12 -4 6", parent));
    JAGE_CHECK(cs.background_slice[0] == 0 && cs.background_slice[1] == 12 && cs.background_slice[2] == 0 && cs.background_slice[3] == 6 && cs.background_slice_set);
    const char* sheet = ".base { background-slice: 5 5 5 5; }\n.card {\n    width: 100px;\n    background-slice: -8 12 -4 6;\n}\n";
    ui::Stylesheet parsed;
    std::vector<ui::StyleIssue> issues;
    JAGE_CHECK(parsed.parse(sheet, issues, "panel.uss"));
    for (const ui::StyleIssue& i : issues) std::printf("    panel.uss:%d: %s\n", i.line, i.message.c_str());
    JAGE_CHECK(issues.size() == 1 && issues[0].line == 4 && issues[0].message == "negative background-slice treated as 0: -8 12 -4 6");
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"c\" class=\"base card\"/></UI>"));
    JAGE_CHECK(doc.add_stylesheet(sheet, "panel.uss"));
    doc.set_size(200, 100);
    (void)doc.update();
    const ui::Element* card = doc.find("c");
    JAGE_CHECK(card != nullptr && card->style().background_slice[0] == 0 && card->style().background_slice[1] == 12 && card->style().background_slice[2] == 0 && card->style().background_slice[3] == 6);
    JAGE_CHECK(doc.issues().size() == 1 && doc.issues()[0].source == "panel.uss" && doc.issues()[0].line == 4);
    // through a variable the value is known at the cascade: the same issue, once however often the element restyles
    ui::Document var_doc;
    JAGE_CHECK(var_doc.load_markup("<UI><VisualElement name=\"v\" class=\"varcard\"/></UI>"));
    JAGE_CHECK(var_doc.add_stylesheet(":root { --neg: -6; }\n.varcard {\n    background-slice: var(--neg) 9;\n}\n", "vars.uss"));
    var_doc.set_size(200, 100);
    (void)var_doc.update();
    var_doc.root().mark_style_dirty();
    (void)var_doc.update();
    const ui::Element* vc = var_doc.find("v");
    for (const ui::DocumentIssue& i : var_doc.issues()) std::printf("    %s:%d: %s\n", i.source.c_str(), i.line, i.message.c_str());
    JAGE_CHECK(vc != nullptr && vc->style().background_slice[0] == 0 && vc->style().background_slice[1] == 9 && vc->style().background_slice[2] == 0 && vc->style().background_slice[3] == 9);
    JAGE_CHECK(var_doc.issues().size() == 1 && var_doc.issues()[0].source == "vars.uss" && var_doc.issues()[0].line == 3 && var_doc.issues()[0].message == "negative background-slice treated as 0: -6 9");
}

// Every document issue is one ui warning, once per source and declaration, so a run's --fail-on warning sees it.
JAGE_TEST(stylesheet, each_document_issue_is_one_ui_warning) {
    struct Capture {
        std::vector<std::string> lines;
        static void listen(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "ui") static_cast<Capture*>(user)->lines.emplace_back(d.message);
        }
        Capture() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
        ~Capture() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    } cap;
    ui::Document doc;
    (void)doc.add_stylesheet(".pic {\n  width: 84px;\n  background-scale: fit;\n}\n.x { colr: red; }", "theme.uss");
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="pic x"/></UI>)", "theme.uxml"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update(0.016f));
    doc.root().mark_style_dirty();
    JAGE_CHECK(doc.update(0.016f));
    (void)doc.add_stylesheet(".pic {\n  width: 84px;\n  background-scale: fit;\n}\n.x { colr: red; }", "theme.uss");
    for (const std::string& l : cap.lines) std::printf("    warning: %s\n", l.c_str());
    JAGE_CHECK(cap.lines.size() == 2);
    JAGE_CHECK(cap.lines.size() == 2 && cap.lines[0] == "theme.uss:3: unknown declaration background-scale: fit" && cap.lines[1].starts_with("theme.uss:5: unknown declaration colr"));
}

JAGE_TEST(stylesheet, a_replaced_sheet_restyles_in_place_and_one_that_does_not_parse_keeps_the_old) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".box { width: 40px; height: 10px; }", "theme.uss"));
    JAGE_CHECK(doc.add_stylesheet(".box { height: 20px; }", "hud.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="b" class="box"/></UI>)", "hud.xml"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update(0.016f));
    ui::Element* b = doc.root().find("b");
    JAGE_CHECK(b != nullptr);
    if (b == nullptr) return;
    doc.focus(b);
    const std::uint64_t tree = doc.tree_revision();
    // in place: the element, its focus and the sheets' order stay; the later sheet still wins its height
    JAGE_CHECK(doc.replace_stylesheet("theme.uss", ".box { width: 70px; height: 30px; }"));
    JAGE_CHECK(doc.update(0.016f));
    std::printf("    after the replace: %g x %g, %zu sheets\n", static_cast<double>(b->box().rect.width), static_cast<double>(b->box().rect.height), doc.stylesheets().size());
    JAGE_CHECK(doc.root().find("b") == b && doc.focused() == b && doc.tree_revision() == tree);
    JAGE_CHECK(b->box().rect.width == 70 && b->box().rect.height < 25 && doc.stylesheets().size() == 3);
    // a sheet that does not parse keeps the old one and names its line
    const std::size_t issues = doc.issues().size();
    JAGE_CHECK(!doc.replace_stylesheet("theme.uss", ".box { width: 90px; }\n.open {"));
    (void)doc.update(0.016f);
    JAGE_CHECK(b->box().rect.width == 70 && doc.issues().size() == issues + 1 && doc.issues().back().source == "theme.uss" && doc.issues().back().line == 2);
    // a name no sheet has is appended; removing takes every sheet of a name, the default never
    JAGE_CHECK(doc.replace_stylesheet("late.uss", ".box { width: 12px; }"));
    JAGE_CHECK(doc.update(0.016f));
    JAGE_CHECK(b->box().rect.width == 12 && doc.stylesheets().size() == 4);
    JAGE_CHECK(doc.remove_stylesheet("late.uss") == 1 && doc.remove_stylesheet("jage-default") == 0);
    JAGE_CHECK(doc.update(0.016f));
    JAGE_CHECK(b->box().rect.width == 70 && doc.stylesheets().size() == 3 && doc.focused() == b);
    // a small error beside good rules applies as a load applies it: the good rules take, the error is reported
    JAGE_CHECK(doc.replace_stylesheet("theme.uss", "@font-face { font-family: x; }\n.box { width: 75px; }"));
    JAGE_CHECK(doc.update(0.016f));
    JAGE_CHECK(b->box().rect.width == 75 && doc.issues().back().line == 1);
}

// Every kind of fault stands between two good rules of one sheet: both apply, and the fault is named once with its line.
JAGE_TEST(stylesheet, a_fault_in_a_sheet_costs_itself_alone) {
    struct Case { const char* what; const char* text; const char* message; };
    const Case cases[]{
        {"an unknown declaration", ".box { text-glow: 3px; margin-left: 5px; }", "unknown declaration text-glow: 3px"},
        {"an unknown value", ".box { padding-left: wide; margin-left: 5px; }", "unknown declaration padding-left: wide"},
        {"a declaration without a colon", ".box { glow; margin-left: 5px; }", "declaration without ':' : glow"},
        {"an unknown state in a list", ".box:glowing, .box { margin-left: 5px; }", "selector: unknown pseudo-class :glowing"},
        {"an at-rule with a block", "@supports (glow: 1) { .box { width: 1px; } } .box { margin-left: 5px; }", "at-rules are not supported: @supports (glow: 1)"},
        {"an at-rule without a block", "@import \"more.uss\"; .box { margin-left: 5px; }", "at-rules are not supported: @import \"more.uss\""},
        {"an unknown media feature", "@media (glow: yes) { .box { width: 1px; } } .box { margin-left: 5px; }", "@media: "},
        {"a brace too many", "} .box { margin-left: 5px; }", "a '}' closes no block"},
        {"a semicolon after a rule", ".box { margin-left: 5px; };", "text outside a rule: "},
        {"a declaration outside a rule", "width: 1px; .box { margin-left: 5px; }", "text outside a rule: width: 1px"},
    };
    for (const Case& c : cases) {
        std::printf("  %s\n", c.what);
        ui::Document doc;
        (void)doc.add_stylesheet(std::string(".box { width: 40px; }\n") + c.text + "\n.box { height: 20px; }", "theme.uss");
        JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="b" class="box"/></UI>)", "hud.xml"));
        doc.set_size(200, 200);
        JAGE_CHECK(doc.update(0.016f));
        for (const ui::DocumentIssue& i : doc.issues()) std::printf("    %s:%d: %s\n", i.source.c_str(), i.line, i.message.c_str());
        const ui::Element* b = doc.find("b");
        JAGE_CHECK(b != nullptr);
        if (b == nullptr) return;
        JAGE_CHECK(b->box().rect.width == 40 && b->box().rect.height == 20 && b->style().margin[3].value == 5);
        JAGE_CHECK(doc.issues().size() == 1);
        JAGE_CHECK(!doc.issues().empty() && doc.issues().front().line == 2 && doc.issues().front().message.starts_with(c.message));
    }
    // what never ends takes the rest of the file, the rules before it stay, and an open document keeps its sheet
    for (const char* rest : {"/* .box { width: 1px; }", ".box { width: 1px;"}) {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(".box { width: 30px; }", "theme.uss"));
        JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="b" class="box"/></UI>)", "hud.xml"));
        doc.set_size(200, 200);
        const std::string text = std::string(".box { width: 40px; }\n") + rest;
        JAGE_CHECK(!doc.replace_stylesheet("theme.uss", text));
        JAGE_CHECK(doc.update(0.016f) && doc.find("b")->box().rect.width == 30);
        JAGE_CHECK(!doc.add_stylesheet(text, "late.uss"));
        JAGE_CHECK(doc.update(0.016f) && doc.find("b")->box().rect.width == 40);
        JAGE_CHECK(!doc.issues().empty() && doc.issues().back().source == "late.uss" && doc.issues().back().line == 2 && doc.issues().back().message.starts_with("unterminated "));
    }
}

JAGE_TEST(stylesheet, a_fault_is_one_warning_and_one_issue_for_every_element_frame_and_document) {
    struct Capture {
        std::vector<std::string> lines;
        static void listen(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "ui") static_cast<Capture*>(user)->lines.emplace_back(d.message);
        }
        Capture() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
        ~Capture() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    } cap;
    const std::string faulty = ":root { --wide: far; }\n.box { width: var(--wide); height: 20px; }\n.box { text-glow: 3px; }";
    const auto warned = std::make_shared<std::unordered_set<std::string>>();
    ui::Document first, second;
    for (ui::Document* doc : {&first, &second}) {
        doc->share_warned_issues(warned);
        (void)doc->add_stylesheet(faulty, "theme.uss");
        JAGE_CHECK(doc->load_markup(R"(<UI><VisualElement class="box"/><VisualElement class="box"/><VisualElement class="box"/></UI>)", "hud.xml"));
        doc->set_size(200, 200);
        for (int frame = 0; frame < 5; ++frame) {
            doc->restyle_all();
            (void)doc->update(0.016f);
        }
        for (const ui::DocumentIssue& i : doc->issues()) std::printf("    %s:%d: %s\n", i.source.c_str(), i.line, i.message.c_str());
        JAGE_CHECK(doc->issues().size() == 2);
    }
    for (const std::string& l : cap.lines) std::printf("    warning: %s\n", l.c_str());
    JAGE_CHECK(cap.lines.size() == 2);
    // a fault that was cured and comes back is warned about again
    JAGE_CHECK(first.replace_stylesheet("theme.uss", ".box { width: 10px; }"));
    JAGE_CHECK(first.replace_stylesheet("theme.uss", faulty));
    JAGE_CHECK(cap.lines.size() == 3 && cap.lines.back() == "theme.uss:3: unknown declaration text-glow: 3px");
}

// Bug: the import kept a sheet and a markup file without a word, so a line the engine does not know was found when a screen used it.
JAGE_TEST(stylesheet, the_import_of_a_ui_file_names_each_line_that_has_no_effect) {
    const jage::test::TempDir dir("ui-import");
    const auto file = [&](std::string_view path) { return jage::platform::join(dir.path(), path); };
    JAGE_CHECK(jage::platform::write_text(file("project.json"), R"({"format":"jage-project","version":1,"name":"ui-import"})") && jage::platform::create_directories(file("assets/ui")));
    const auto write = [&](std::string_view path, std::string_view text) { JAGE_CHECK(jage::platform::write_text(file(path), std::string(text))); };
    const auto said = [&] {
        std::vector<std::string> out;
        jage::assets::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        for (const jage::assets::Issue& i : db.issues()) out.push_back(i.path + ": " + i.reason);
        for (const jage::assets::AssetRecord& r : db.records()) JAGE_CHECK(r.imported && r.error.empty());
        JAGE_CHECK(db.records().size() == 5 && db.save());
        std::sort(out.begin(), out.end());
        for (const std::string& s : out) std::printf("    %s\n", s.c_str());
        return out;
    };
    write("assets/ui/good.uss", ".title { font-size: 20px; }\n");
    write("assets/ui/hud.uss", ".title { font-size: 20px; }\n.score {\n    text-glow: 3px;\n    width: 40px;\n}\n");
    write("assets/ui/menu.uxml", "<UXML>\n<Lable text=\"x\"/>\n</UXML>\n");
    write("assets/ui/hud.xml", "<UI>\n<Label text=\"x\"/>\n<Lable text=\"y\"/>\n</UI>\n");
    write("assets/ui/data.xml", "<table><row></table>\n");
    const std::vector<std::string> faults{"ui/hud.uss: line 3: unknown declaration text-glow: 3px", "ui/hud.xml: line 3: unknown element type Lable (kept as VisualElement)",
                                          "ui/menu.uxml: line 2: unknown element type Lable (kept as VisualElement)"};
    JAGE_CHECK(said() == faults);
    JAGE_CHECK(said() == faults);  // from the index, without another import
    write("assets/ui/hud.uss", ".title { font-size: 20px; }\n");
    write("assets/ui/hud.xml", "<UI>\n<Label text=\"x\"/>\n</UI>\n");
    write("assets/ui/menu.uxml", "<UXML>\n<Label></UXML>\n");
    const std::vector<std::string> broken = said();
    JAGE_CHECK(broken.size() == 1 && broken[0].starts_with("ui/menu.uxml: line 2: closing tag") && broken[0].ends_with("the document does not open"));
}

// A default Label ignores the pointer so clicks pass to its parent row; explicit picking makes the Label take them.
JAGE_TEST(events, a_default_label_passes_clicks_to_its_parent_row_and_picking_position_takes_them) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        R"(<UI><VisualElement name="row" style="position: absolute; left: 0px; top: 0px; width: 200px; height: 40px;">)"
        R"(<Label name="arrow" text=">" style="position: absolute; left: 140px; top: 0px; width: 40px; height: 40px;"/>)"
        R"(</VisualElement></UI>)", "row.xml"));
    doc.set_size(300, 100);
    JAGE_CHECK(doc.update(0.016f));
    ui::Element* row = doc.root().find("row");
    ui::Element* arrow = doc.root().find("arrow");
    JAGE_CHECK(row != nullptr && arrow != nullptr);
    if (row == nullptr || arrow == nullptr) return;
    JAGE_CHECK(row->picking() && !arrow->picking());
    int row_clicks = 0, arrow_clicks = 0;
    row->on_click = [&](ui::Element&) { ++row_clicks; };
    const auto tap = [&](float x, float y) {
        doc.pointer_down({x, y, ui::PointerButton::Left, 0, 0, 1});
        doc.pointer_up({x, y, ui::PointerButton::Left, 0, 0, 1});
    };
    tap(160, 20);
    JAGE_CHECK(row_clicks == 1 && arrow_clicks == 0);
    arrow->set_picking(true);
    arrow->on_click = [&](ui::Element&) { ++arrow_clicks; };
    tap(160, 20);
    JAGE_CHECK(row_clicks == 1 && arrow_clicks == 1);
}

// on_hover enter/leave fire only on the hit element while :hover stays set on its ancestors.
JAGE_TEST(events, hover_enter_and_leave_reach_only_the_hit_element_while_hover_pseudo_keeps_ancestors) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        R"(<UI><VisualElement name="row" style="position: absolute; left: 0px; top: 0px; width: 200px; height: 40px;">)"
        R"(<Label name="arrow" picking="position" text=">" style="position: absolute; left: 140px; top: 0px; width: 40px; height: 40px;"/>)"
        R"(</VisualElement></UI>)", "hover.xml"));
    doc.set_size(300, 100);
    JAGE_CHECK(doc.update(0.016f));
    ui::Element* row = doc.root().find("row");
    ui::Element* arrow = doc.root().find("arrow");
    JAGE_CHECK(row != nullptr && arrow != nullptr);
    if (row == nullptr || arrow == nullptr) return;
    int row_enter = 0, row_leave = 0, arrow_enter = 0, arrow_leave = 0;
    row->on_hover = [&](ui::Element&, bool in) { (in ? row_enter : row_leave) += 1; };
    arrow->on_hover = [&](ui::Element&, bool in) { (in ? arrow_enter : arrow_leave) += 1; };
    doc.pointer_move({40, 20});
    JAGE_CHECK(row_enter == 1 && row_leave == 0 && arrow_enter == 0 && arrow_leave == 0);
    JAGE_CHECK(row->has_pseudo(ui::Pseudo::Hover) && !arrow->has_pseudo(ui::Pseudo::Hover));
    doc.pointer_move({160, 20});
    JAGE_CHECK(row_enter == 1 && row_leave == 1 && arrow_enter == 1 && arrow_leave == 0);
    JAGE_CHECK(row->has_pseudo(ui::Pseudo::Hover) && arrow->has_pseudo(ui::Pseudo::Hover));
    doc.pointer_move({40, 20});
    JAGE_CHECK(row_enter == 2 && row_leave == 1 && arrow_enter == 1 && arrow_leave == 1);
    JAGE_CHECK(row->has_pseudo(ui::Pseudo::Hover) && !arrow->has_pseudo(ui::Pseudo::Hover));
    doc.pointer_move({260, 80});
    JAGE_CHECK(row_enter == 2 && row_leave == 2 && arrow_enter == 1 && arrow_leave == 1);
    JAGE_CHECK(!row->has_pseudo(ui::Pseudo::Hover) && !arrow->has_pseudo(ui::Pseudo::Hover));
}

JAGE_TEST(events, panel_lifecycle_covers_subtrees_moves_reload_and_mutating_callbacks) {
    ui::Document first, second;
    std::vector<std::pair<std::string, const ui::Document*>> calls;
    auto listen = [&](ui::Element& element, std::string name) {
        element.on_attach_to_panel = [&, name](ui::Element&, ui::Document& panel) { calls.emplace_back(name + "+", &panel); };
        element.on_detach_from_panel = [&, name](ui::Element&, ui::Document& panel) { calls.emplace_back(name + "-", &panel); };
    };

    ui::ElementPtr left = ui::make_element("VisualElement"), right = ui::make_element("VisualElement");
    ui::Element* left_raw = left.get();
    ui::Element* right_raw = right.get();
    first.root().add(std::move(left));
    first.root().add(std::move(right));
    ui::ElementPtr branch = ui::make_element("VisualElement");
    ui::Element* branch_raw = branch.get();
    ui::Element& leaf = branch->add(ui::make_element("Label"));
    listen(*branch_raw, "branch");
    listen(leaf, "leaf");
    left_raw->add(std::move(branch));
    JAGE_CHECK(calls.size() == 2 && std::ranges::all_of(calls, [&](const auto& call) { return call.second == &first && call.first.ends_with('+'); }));

    calls.clear();
    JAGE_CHECK(right_raw->move(0, *branch_raw));
    JAGE_CHECK(calls.empty() && branch_raw->parent() == right_raw && branch_raw->document() == &first);

    ui::Element& state_left = first.root().add(ui::make_element("VisualElement"));
    ui::Element& state_right = first.root().add(ui::make_element("VisualElement"));
    state_left.set_inline_style("position: absolute; left: 0px; top: 0px; width: 40px; height: 40px;");
    state_right.set_inline_style("position: absolute; left: 80px; top: 0px; width: 40px; height: 40px;");
    ui::Element& state_child = state_left.add(ui::make_element("VisualElement"));
    state_child.set_inline_style("position: absolute; left: 0px; top: 0px; width: 30px; height: 30px;");
    state_child.set_picking(true);
    state_child.set_focusable(true);
    first.set_size(160, 80);
    JAGE_CHECK(first.update(0.0f));
    first.pointer_move({10, 10});
    first.focus(&state_child);
    JAGE_CHECK(first.capture_pointer(state_child, 7));
    JAGE_CHECK(first.hovered() == &state_child && state_left.has_pseudo(ui::Pseudo::Hover) && !state_right.has_pseudo(ui::Pseudo::Hover));
    JAGE_CHECK(state_right.move(0, state_child));
    JAGE_CHECK(first.hovered() == &state_child && first.focused() == &state_child && first.captured(7) == &state_child);
    JAGE_CHECK(!state_left.has_pseudo(ui::Pseudo::Hover) && state_right.has_pseudo(ui::Pseudo::Hover) && state_child.has_pseudo(ui::Pseudo::Hover));

    JAGE_CHECK(second.root().move(0, *branch_raw));
    JAGE_CHECK(calls.size() == 4);
    std::size_t first_attach = calls.size(), last_detach = 0;
    for (std::size_t i = 0; i < calls.size(); ++i) {
        if (calls[i].first.ends_with('+') && first_attach == calls.size()) first_attach = i;
        if (calls[i].first.ends_with('-')) last_detach = i;
    }
    JAGE_CHECK(first_attach < calls.size() && first_attach > last_detach);
    JAGE_CHECK(std::ranges::all_of(calls, [&](const auto& call) { return call.second == (call.first.ends_with('-') ? &first : &second); }));

    calls.clear();
    ui::ElementPtr removed = second.root().remove(branch_raw);
    JAGE_CHECK(removed != nullptr && calls.size() == 2 && std::ranges::all_of(calls, [](const auto& call) { return call.first.ends_with('-'); }));
    second.root().add(std::move(removed));
    calls.clear();
    second.root().clear_children();
    JAGE_CHECK(calls.size() == 2 && std::ranges::all_of(calls, [](const auto& call) { return call.first.ends_with('-'); }));

    int reload_detaches = 0;
    first.root().on_detach_from_panel = [&](ui::Element&, ui::Document& panel) { if (&panel == &first) ++reload_detaches; };
    JAGE_CHECK(first.load_markup("<UI><Label name=\"fresh\"/></UI>") && reload_detaches == 1);

    ui::ElementPtr self_kept;
    ui::ElementPtr self = ui::make_element("VisualElement");
    ui::Element* self_raw = self.get();
    int self_attaches = 0, self_detaches = 0;
    self->on_attach_to_panel = [&](ui::Element& element, ui::Document&) {
        ++self_attaches;
        self_kept = element.parent()->remove(&element);
    };
    self->on_detach_from_panel = [&](ui::Element&, ui::Document&) { ++self_detaches; };
    first.root().add(std::move(self));
    JAGE_CHECK(self_kept.get() == self_raw && self_raw->parent() == nullptr && self_raw->document() == nullptr);
    JAGE_CHECK(self_attaches == 1 && self_detaches == 1);

    int discarded_attaches = 0, discarded_detaches = 0;
    ui::ElementPtr discarded = ui::make_element("VisualElement");
    discarded->on_attach_to_panel = [&](ui::Element& element, ui::Document&) {
        ++discarded_attaches;
        (void)element.parent()->remove(&element);
    };
    discarded->on_detach_from_panel = [&](ui::Element&, ui::Document&) { ++discarded_detaches; };
    ui::Element& discarded_result = first.root().add(std::move(discarded));
    JAGE_CHECK(discarded_attaches == 1 && discarded_detaches == 1);
    JAGE_CHECK(&discarded_result == &first.root());

    ui::ElementPtr removed_descendant;
    ui::ElementPtr mutating_parent = ui::make_element("VisualElement");
    ui::Element* mutating_parent_raw = mutating_parent.get();
    ui::Element& descendant = mutating_parent->add(ui::make_element("VisualElement"));
    int descendant_attaches = 0, descendant_detaches = 0;
    descendant.on_attach_to_panel = [&](ui::Element&, ui::Document&) { ++descendant_attaches; };
    descendant.on_detach_from_panel = [&](ui::Element&, ui::Document&) { ++descendant_detaches; };
    mutating_parent->on_attach_to_panel = [&](ui::Element& element, ui::Document&) { removed_descendant = element.remove(&descendant); };
    first.root().add(std::move(mutating_parent));
    JAGE_CHECK(mutating_parent_raw->document() == &first && removed_descendant.get() == &descendant);
    JAGE_CHECK(descendant_attaches == 1 && descendant_detaches == 1 && descendant.document() == nullptr);

    ui::ElementPtr moving = ui::make_element("VisualElement");
    ui::Element* moving_raw = moving.get();
    first.root().add(std::move(moving));
    ui::Element& a = first.root().add(ui::make_element("VisualElement"));
    ui::Element& b = first.root().add(ui::make_element("VisualElement"));
    JAGE_CHECK(a.move(0, *moving_raw));
    const auto started = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < 10'000; ++i) JAGE_CHECK((i % 2 == 0 ? b : a).move(0, *moving_raw));
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count();
    std::printf("    same-panel reparent: %.1f ns\n", static_cast<double>(elapsed) / 10'000.0);

    std::vector<ui::ElementPtr> leaves;
    leaves.reserve(10'000);
    std::size_t leaf_attaches = 0;
    for (std::size_t i = 0; i < 10'000; ++i) {
        ui::ElementPtr leaf_element = ui::make_element("VisualElement");
        leaf_element->on_attach_to_panel = [&](ui::Element&, ui::Document&) { ++leaf_attaches; };
        leaves.push_back(std::move(leaf_element));
    }
    ui::Element& live_parent = first.root().add(ui::make_element("VisualElement"));
    const auto add_started = std::chrono::steady_clock::now();
    for (ui::ElementPtr& leaf_element : leaves) live_parent.add(std::move(leaf_element));
    const auto add_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - add_started).count();
    std::printf("    live-panel leaf add: %.1f ns\n", static_cast<double>(add_elapsed) / 10'000.0);
    JAGE_CHECK(leaf_attaches == 10'000);
}

JAGE_TEST(events, an_attach_reload_stops_pending_callbacks_and_returns_the_live_root) {
    ui::Document document;
    ui::ElementPtr parent = ui::make_element("VisualElement");
    ui::Element& child = parent->add(ui::make_element("VisualElement"));
    int parent_attaches = 0, child_attaches = 0;
    parent->on_attach_to_panel = [&](ui::Element&, ui::Document&) { ++parent_attaches; };
    child.on_attach_to_panel = [&](ui::Element&, ui::Document& panel) {
        ++child_attaches;
        JAGE_CHECK(panel.load_markup("<UI><Label name=\"fresh\"/></UI>"));
    };
    ui::Element& returned = document.root().add(std::move(parent));
    JAGE_CHECK(child_attaches == 1 && parent_attaches == 0);
    JAGE_CHECK(&returned == &document.root() && document.root().find("fresh") != nullptr);
}

JAGE_TEST(events, an_attach_callback_may_discard_a_pending_sibling) {
    ui::Document document;
    ui::ElementPtr parent = ui::make_element("VisualElement");
    ui::Element* parent_raw = parent.get();
    ui::Element& trigger = parent->add(ui::make_element("VisualElement"));
    ui::Element& pending = parent->add(ui::make_element("VisualElement"));
    ui::Element* pending_raw = &pending;
    int pending_attaches = 0;
    pending.on_attach_to_panel = [&](ui::Element&, ui::Document&) { ++pending_attaches; };
    trigger.on_attach_to_panel = [&](ui::Element&, ui::Document&) { (void)parent_raw->remove(pending_raw); };
    document.root().add(std::move(parent));
    JAGE_CHECK(pending_attaches == 0 && parent_raw->children().size() == 1);
}

JAGE_TEST(events, nested_detach_mutations_balance_siblings_before_a_new_attach) {
    ui::Document first, second;
    ui::ElementPtr departing = ui::make_element("VisualElement");
    ui::Element* departing_raw = departing.get();
    ui::Element& trigger = departing->add(ui::make_element("VisualElement"));
    ui::Element& removed = departing->add(ui::make_element("VisualElement"));
    ui::Element& moving = departing->add(ui::make_element("VisualElement"));
    ui::ElementPtr kept;
    std::string calls;
    removed.on_detach_from_panel = [&](ui::Element&, ui::Document& panel) { if (&panel == &first) calls += "R-"; };
    moving.on_detach_from_panel = [&](ui::Element&, ui::Document& panel) { if (&panel == &first) calls += "M-"; };
    moving.on_attach_to_panel = [&](ui::Element&, ui::Document& panel) { if (&panel == &second) calls += "M+"; };
    trigger.on_detach_from_panel = [&](ui::Element&, ui::Document&) {
        kept = departing_raw->remove(&removed);
        JAGE_CHECK(second.root().move(0, moving));
    };
    first.root().add(std::move(departing));
    calls.clear();
    ui::ElementPtr departing_kept = first.root().remove(departing_raw);
    JAGE_CHECK(departing_kept != nullptr && kept.get() == &removed && moving.document() == &second);
    JAGE_CHECK(calls == "R-M-M+");
    removed.on_detach_from_panel = {};
    moving.on_detach_from_panel = {};
    moving.on_attach_to_panel = {};
    trigger.on_detach_from_panel = {};
}

JAGE_TEST(markup, ui_validate_counts_hidden_elements) {
    const jage::test::TempDir dir("ui-validate-hidden");
    const std::string uxml = jage::platform::join(dir.path(), "doc.uxml");
    const std::string hide_uss = jage::platform::join(dir.path(), "hide.uss");
    const std::string bad_uss = jage::platform::join(dir.path(), "bad.uss");
    JAGE_CHECK(jage::platform::write_text(uxml, R"(<UI><VisualElement name="root"><Label name="vis" text="hi"/><Label name="hid" text="bye" style="display: none"/><VisualElement name="hid_box" style="display: none"><Label name="hid_child" text="nested"/></VisualElement></VisualElement></UI>)"));
    JAGE_CHECK(jage::platform::write_text(hide_uss, "#vis { display: none; }\n"));
    JAGE_CHECK(jage::platform::write_text(bad_uss, "#vis { not-a-property: 1; }\n"));
    jage::platform::ProcessResult r;
    const std::string_view plain[] = {"ui", "validate", uxml};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, plain, r, 0) && r.stdout_text == "6 elements, 0 issues\n");
    const std::string_view styled[] = {"ui", "validate", uxml, "--style", hide_uss};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, styled, r, 0) && r.stdout_text == "6 elements, 0 issues\n");
    const std::string_view broken[] = {"ui", "validate", uxml, "--style", bad_uss};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, broken, r, 1) && r.stdout_text.find("6 elements, 1 issues\n") != std::string::npos);
}

JAGE_TEST(stylesheet, background_slice_repeat_parses_one_and_two_values_and_rejects_invalid) {
    const auto known = ui::known_properties();
    JAGE_CHECK(std::ranges::find(known, "background-slice-repeat") != known.end());
    ui::Document doc;
    (void)doc.add_stylesheet(
        "#def { background-slice: 8 8 8 8; }"
        "#rep { background-slice-repeat: repeat; }"
        "#rnd { background-slice-repeat: round; }"
        "#mix1 { background-slice-repeat: repeat stretch; }"
        "#mix2 { background-slice-repeat: stretch round; }"
        "#mix3 { background-slice-repeat: round repeat; }"
        "#bad1 { background-slice-repeat: space; }"
        "#bad2 { background-slice-repeat: repeat round stretch; }",
        "slice-repeat.uss");
    JAGE_CHECK(doc.load_markup(
        R"(<UI><VisualElement name="def"/><VisualElement name="rep"/><VisualElement name="rnd"/>)"
        R"(<VisualElement name="mix1"/><VisualElement name="mix2"/><VisualElement name="mix3"/>)"
        R"(<VisualElement name="bad1"/><VisualElement name="bad2"/></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    const auto rep_of = [&](std::string_view id) {
        const ui::Element* e = doc.find(id);
        JAGE_CHECK(e != nullptr);
        return std::pair<ui::SliceRepeat, ui::SliceRepeat>{
            e ? e->style().background_slice_repeat[0] : ui::SliceRepeat::Stretch,
            e ? e->style().background_slice_repeat[1] : ui::SliceRepeat::Stretch,
        };
    };
    JAGE_CHECK((rep_of("def") == std::pair{ui::SliceRepeat::Stretch, ui::SliceRepeat::Stretch}));
    JAGE_CHECK((rep_of("rep") == std::pair{ui::SliceRepeat::Repeat, ui::SliceRepeat::Repeat}));
    JAGE_CHECK((rep_of("rnd") == std::pair{ui::SliceRepeat::Round, ui::SliceRepeat::Round}));
    JAGE_CHECK((rep_of("mix1") == std::pair{ui::SliceRepeat::Repeat, ui::SliceRepeat::Stretch}));
    JAGE_CHECK((rep_of("mix2") == std::pair{ui::SliceRepeat::Stretch, ui::SliceRepeat::Round}));
    JAGE_CHECK((rep_of("mix3") == std::pair{ui::SliceRepeat::Round, ui::SliceRepeat::Repeat}));
    JAGE_CHECK((rep_of("bad1") == std::pair{ui::SliceRepeat::Stretch, ui::SliceRepeat::Stretch}));
    JAGE_CHECK((rep_of("bad2") == std::pair{ui::SliceRepeat::Stretch, ui::SliceRepeat::Stretch}));
    JAGE_CHECK(doc.issues().size() == 2);

    const jage::test::TempDir dir("ui-validate-slice-repeat");
    const std::string uxml = jage::platform::join(dir.path(), "panel.uxml");
    const std::string good_uss = jage::platform::join(dir.path(), "good.uss");
    const std::string bad_uss = jage::platform::join(dir.path(), "bad.uss");
    JAGE_CHECK(jage::platform::write_text(uxml, R"(<UI><VisualElement name="p"/></UI>)"));
    JAGE_CHECK(jage::platform::write_text(good_uss, "#p { background-slice: 16 16 16 16; background-slice-scale: 0.6; background-slice-repeat: repeat round; }\n"));
    JAGE_CHECK(jage::platform::write_text(bad_uss, "#p { background-slice-repeat: space; }\n"));
    jage::platform::ProcessResult r;
    const std::string_view ok_args[] = {"ui", "validate", uxml, "--style", good_uss};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, ok_args, r, 0) && r.stdout_text == "2 elements, 0 issues\n");
    const std::string_view err_args[] = {"ui", "validate", uxml, "--style", bad_uss};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, err_args, r, 1) && r.stdout_text.find("2 elements, 1 issues\n") != std::string::npos);
}

JAGE_TEST(events, custom_style_resolved_covers_cascade_overrides_fallback_reload_and_no_spurious_updates) {
    ui::Document doc;
    doc.set_size(400, 300);
    JAGE_CHECK(doc.add_stylesheet(
        ":root { --accent: #112233; --pad: 12px; --count: 4; --enabled: true; --alias: var(--accent); --with-fallback: var(--absent, 7px); --cyc-a: var(--cyc-b, 1px); --cyc-b: var(--cyc-a, 2px); }\n"
        ".theme { --accent: rgb(10, 20, 30); --pad: 24px; --extra: inherited; }\n"
        ".local { --accent: red; --count: 9; --enabled: false; }\n"
        ".sibling { --secret: leaked; }\n"
        ".shadowed { --accent: #445566; }\n"
        ".size-only { opacity: 0.5; }\n",
        "theme.uss"));
    JAGE_CHECK(doc.load_markup(
        R"(<UI>)"
        R"(<VisualElement name="host"><VisualElement name="mid"><VisualElement name="leaf"/></VisualElement></VisualElement>)"
        R"(<VisualElement name="other" class="sibling"/>)"
        R"(<VisualElement name="shadow" class="shadowed"/>)"
        R"(</UI>)"));
    ui::Element* host = doc.find("host");
    ui::Element* leaf = doc.find("leaf");
    ui::Element* shadow = doc.find("shadow");
    JAGE_CHECK(host != nullptr && leaf != nullptr && shadow != nullptr);

    int leaf_calls = 0;
    std::string last_accent, last_alias, last_extra;
    float last_pad = -1.0f, last_fallback = -1.0f;
    int last_count = -1;
    bool last_enabled = false, saw_secret = false, saw_missing = false, saw_non_custom = false, saw_cycle = false;
    ui::Color last_color{};
    ui::Length last_length{};
    leaf->on_custom_style_resolved = [&](ui::Element& el, const ui::CustomStyle& cs) {
        ++leaf_calls;
        last_accent.clear();
        last_alias.clear();
        last_extra.clear();
        (void)cs.try_get("--accent", last_accent);
        (void)cs.try_get("--alias", last_alias);
        (void)cs.try_get("--extra", last_extra);
        last_pad = -1.0f;
        (void)cs.try_get("--pad", last_pad);
        last_fallback = -1.0f;
        (void)cs.try_get("--with-fallback", last_fallback);
        last_count = -1;
        (void)cs.try_get("--count", last_count);
        (void)cs.try_get("--enabled", last_enabled);
        last_color = ui::Color::transparent();
        (void)cs.try_get("--accent", last_color);
        last_length = ui::Length{};
        (void)cs.try_get("--pad", last_length);
        saw_secret = cs.has("--secret");
        saw_missing = cs.has("--does-not-exist");
        saw_non_custom = cs.has("color") || cs.has("--");
        saw_cycle = cs.has("--cyc-a") || cs.has("--cyc-b");
        float pad_now = 0.0f;
        if (cs.try_get("--pad", pad_now)) el.set_inline_property("width", std::to_string(static_cast<int>(pad_now)) + "px");
    };
    int shadow_calls = 0;
    shadow->on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle&) { ++shadow_calls; };

    // First cascade: inherited :root values, var() indirection/fallback, cycle rejection, missing/sibling isolation, same-frame layout effect.
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 1 && shadow_calls == 1);
    JAGE_CHECK(last_accent == "#112233" && last_alias == "#112233" && last_extra.empty());
    JAGE_CHECK(near(last_pad, 12.0f, 0.01f) && near(last_fallback, 7.0f, 0.01f) && last_count == 4 && last_enabled);
    JAGE_CHECK(ui::color_text(last_color) == "#112233" && last_length.unit == ui::LengthUnit::Px && near(last_length.value, 12.0f, 0.01f));
    JAGE_CHECK(!saw_secret && !saw_missing && !saw_non_custom && !saw_cycle);
    JAGE_CHECK(near(leaf->box().rect.width, 12.0f, 0.01f));

    // Unchanged update and non-custom style updates fire no spurious notifications.
    (void)doc.update();
    JAGE_CHECK(leaf_calls == 1);
    leaf->set_inline_property("opacity", "0.75");
    (void)doc.update();
    JAGE_CHECK(leaf_calls == 1);
    leaf->add_class("size-only");
    (void)doc.update();
    JAGE_CHECK(leaf_calls == 1);

    // Inherited override passes through plain middle element without forcing it to restyle, and notifies the listening leaf.
    host->add_class("theme");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 2 && shadow_calls == 1);
    JAGE_CHECK(last_accent == "rgb(10, 20, 30)" && last_extra == "inherited" && near(last_pad, 24.0f, 0.01f));
    JAGE_CHECK(ui::color_text(last_color) == "#0a141e" && near(leaf->box().rect.width, 24.0f, 0.01f));

    // Local class override and inline custom property override (including inline var() indirection).
    leaf->add_class("local");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 3 && last_accent == "red" && ui::color_text(last_color) == "#ff0000" && last_count == 9 && !last_enabled);
    leaf->set_inline_style("--accent: var(--extra); --inline-only: 55px");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 4 && last_accent == "inherited");
    int inline_px = 0;
    JAGE_CHECK(leaf->custom_style().try_get("--inline-only", inline_px) && inline_px == 55);

    // Setting the same resolved value fires nothing; removing inline and local overrides falls back step by step.
    leaf->set_inline_property("--inline-only", "55px");
    (void)doc.update();
    JAGE_CHECK(leaf_calls == 4);
    leaf->remove_inline_property("--accent");
    leaf->remove_inline_property("--inline-only");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 5 && last_accent == "red" && !leaf->custom_style().has("--inline-only"));
    leaf->remove_class("local");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 6 && last_accent == "rgb(10, 20, 30)" && last_count == 4 && last_enabled);
    host->remove_class("theme");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 7 && last_accent == "#112233" && last_extra.empty() && near(last_pad, 12.0f, 0.01f));

    // Sheet reload: changing custom properties notifies once; shadowed element stays silent when only :root changes its shadowed key.
    JAGE_CHECK(doc.replace_stylesheet("theme.uss",
        ":root { --accent: #778899; --pad: 12px; --count: 4; --enabled: true; --alias: #112233; --with-fallback: 7px; }\n"
        ".shadowed { --accent: #445566; }\n"));
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 8 && shadow_calls == 1 && last_accent == "#778899");

    // Sheet reload with identical custom properties and only non-custom rule changes fires no spurious notifications.
    JAGE_CHECK(doc.replace_stylesheet("theme.uss",
        ":root { --accent: #778899; --pad: 12px; --count: 4; --enabled: true; --alias: #112233; --with-fallback: 7px; }\n"
        ".shadowed { --accent: #445566; }\n"
        ".size-only { opacity: 0.25; }\n"));
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 8 && shadow_calls == 1);

    // Invalid reload keeps the old sheet and fires nothing; removing the sheet notifies fallback to missing.
    JAGE_CHECK(!doc.replace_stylesheet("theme.uss", ":root { --accent: #000000;"));
    (void)doc.update();
    JAGE_CHECK(leaf_calls == 8);
    JAGE_CHECK(doc.remove_stylesheet("theme.uss") == 1);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(leaf_calls == 9 && last_accent.empty() && !leaf->custom_style().has("--accent"));

    // Cross-panel move fires first cascade in the destination panel; same-panel move between identical parents fires nothing.
    ui::Document other_doc;
    other_doc.set_size(200, 100);
    JAGE_CHECK(other_doc.add_stylesheet(":root { --panel-tag: second; }", "other.uss"));
    ui::ElementPtr mover = ui::make_element("VisualElement");
    ui::Element* mover_raw = mover.get();
    int mover_calls = 0;
    std::string mover_tag;
    mover->on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle& cs) {
        ++mover_calls;
        mover_tag.clear();
        (void)cs.try_get("--panel-tag", mover_tag);
    };
    ui::Element& p1 = doc.root().add(ui::make_element("VisualElement"));
    ui::Element& p2 = doc.root().add(ui::make_element("VisualElement"));
    p1.add(std::move(mover));
    JAGE_CHECK(doc.update());
    JAGE_CHECK(mover_calls == 1 && mover_tag.empty());
    JAGE_CHECK(p2.move(0, *mover_raw));
    (void)doc.update();
    JAGE_CHECK(mover_calls == 1);
    JAGE_CHECK(other_doc.root().move(0, *mover_raw));
    JAGE_CHECK(other_doc.update());
    JAGE_CHECK(mover_calls == 2 && mover_tag == "second");

    // Measure steady unchanged updates and inherited custom-property callback deliveries.
    ui::Document bench;
    bench.set_size(200, 100);
    JAGE_CHECK(bench.add_stylesheet(".a { --v: 1; } .b { --v: 2; }", "bench.uss"));
    ui::Element& b_host = bench.root().add(ui::make_element("VisualElement"));
    ui::Element& b_leaf = b_host.add(ui::make_element("VisualElement"));
    int bench_calls = 0, bench_sum = 0;
    b_leaf.on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle& cs) {
        ++bench_calls;
        int v = 0;
        if (cs.try_get("--v", v)) bench_sum += v;
    };
    b_host.add_class("a");
    JAGE_CHECK(bench.update());
    constexpr int kBenchIterations = 10000;
    const auto steady_start = std::chrono::steady_clock::now();
    for (int i = 0; i < kBenchIterations; ++i) (void)bench.update();
    const auto steady_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - steady_start).count();
    JAGE_CHECK(bench_calls == 1);
    const auto change_start = std::chrono::steady_clock::now();
    for (int i = 0; i < kBenchIterations; ++i) {
        if ((i & 1) == 0) { b_host.remove_class("a"); b_host.add_class("b"); }
        else { b_host.remove_class("b"); b_host.add_class("a"); }
        (void)bench.update();
    }
    const auto change_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - change_start).count();
    JAGE_CHECK(bench_calls == kBenchIterations + 1 && bench_sum == 1 + (kBenchIterations / 2) * 3);
    std::printf("    custom style 10k steady updates: %.1f ns/update; 10k inherited deliveries: %.1f ns/delivery\n",
                static_cast<double>(steady_ns) / kBenchIterations, static_cast<double>(change_ns) / kBenchIterations);
}

JAGE_TEST(events, custom_style_handler_removal_and_tree_mutations_are_safe) {
    ui::Document doc;
    doc.set_size(300, 200);
    JAGE_CHECK(doc.add_stylesheet(":root { --v: 1; }", "s.uss"));
    ui::Element& first = doc.root().add(ui::make_element("VisualElement"));
    ui::Element& doomed = doc.root().add(ui::make_element("VisualElement"));
    ui::Element& survivor = doc.root().add(ui::make_element("VisualElement"));

    // Large capture forces heap-allocated std::function target so self-clearing without a local copy would trigger UAF.
    std::array<std::uint64_t, 16> payload{};
    payload.fill(0x55aa55aa55aa55aaull);
    int first_calls = 0, doomed_calls = 0, survivor_calls = 0;
    ui::Element* doomed_ptr = &doomed;
    first.on_custom_style_resolved = [&, payload](ui::Element& el, const ui::CustomStyle& cs) {
        ++first_calls;
        int v = 0;
        JAGE_CHECK(cs.try_get("--v", v) && v == 1 && payload[15] == 0x55aa55aa55aa55aaull);
        el.on_custom_style_resolved = nullptr;
        (void)doc.root().remove(doomed_ptr);
    };
    doomed.on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle&) { ++doomed_calls; };
    survivor.on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle& cs) {
        ++survivor_calls;
        int v = 0;
        JAGE_CHECK(cs.try_get("--v", v) && v == 1);
    };

    JAGE_CHECK(doc.update());
    JAGE_CHECK(first_calls == 1 && doomed_calls == 0 && survivor_calls == 1);

    // Subsequent change must not invoke the removed handler while still notifying the surviving sibling.
    JAGE_CHECK(doc.replace_stylesheet("s.uss", ":root { --v: 2; }"));
    survivor.on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle& cs) {
        ++survivor_calls;
        int v = 0;
        JAGE_CHECK(cs.try_get("--v", v) && v == 2);
    };
    JAGE_CHECK(doc.update());
    JAGE_CHECK(first_calls == 1 && survivor_calls == 2);

    // Destroying the Document inside a callback exits update() safely without touching freed state.
    auto owned = std::make_unique<ui::Document>();
    owned->set_size(100, 100);
    JAGE_CHECK(owned->add_stylesheet(":root { --die: 1; }", "d.uss"));
    int destroyed_calls = 0;
    ui::Element& killer = owned->root().add(ui::make_element("VisualElement"));
    killer.on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle&) {
        ++destroyed_calls;
        owned.reset();
    };
    JAGE_CHECK(owned->update());
    JAGE_CHECK(destroyed_calls == 1 && owned == nullptr);

    // Oscillating callback stops cleanly at the round cap and emits one warning.
    int warnings = 0;
    struct WarnCap {
        int* count;
        static void listen(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "ui" && d.message.find("custom style handlers") != std::string::npos)
                ++(*static_cast<WarnCap*>(user)->count);
        }
        explicit WarnCap(int* c) : count(c) { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
        ~WarnCap() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    } cap(&warnings);
    ui::Document loop_doc;
    loop_doc.set_size(100, 100);
    ui::Element& looper = loop_doc.root().add(ui::make_element("VisualElement"));
    int flip = 0;
    looper.on_custom_style_resolved = [&](ui::Element& el, const ui::CustomStyle&) {
        el.set_inline_property("--flip", (++flip % 2 == 0) ? "a" : "b");
    };
    JAGE_CHECK(loop_doc.update());
    JAGE_CHECK(flip == ui::Document::kLayoutRounds + 1 && warnings == 1);
}
