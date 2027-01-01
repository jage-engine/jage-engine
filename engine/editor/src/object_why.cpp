#include "why_fields.hpp"
#include "why_frame.hpp"

#include <algorithm>
#include <array>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/menu.hpp"

namespace jage::editor {
using namespace why;

constinit core::Registry<ObjectCheck> object_check_registry("object checks", "editor",
    [](const ObjectCheck& c) noexcept { return c.id; },
    [](const ObjectCheck& c) noexcept { return c.question; });

std::string WhyQuery::name() const { return object.name.empty() ? object.id.str() : object.name; }

Value WhyQuery::component(const scene::Entity& owner, const std::string& type) const {
    if (session.playing() && session.world()) {
        const auto live = session.play_entity(owner.id);
        if (live.valid() && session.world()->alive(live)) {
            if (const auto* t = schema::find_type(type)) {
                if (const void* row = session.world()->get_read(live, t->hash)) return schema::to_json(*t, row, scene::scene_ref_codec());
                return {};
            }
        }
    }
    std::map<std::string, Value> room;
    const auto& fields = placed_components(session, owner, room);
    auto it = fields.find(type);
    return it == fields.end() ? Value{} : it->second;
}

WhyQuery::Asset WhyQuery::asset(std::string_view value) const {
    const auto id = assets::AssetId::parse(value);
    if (!id.valid()) return Asset::Missing;
    auto* db = session.assets();
    if (!db) return Asset::Loading;
    std::shared_ptr<const assets::AssetRecord> record;
    if (!db->try_published(id, record)) return Asset::Loading;
    if (!record) return Asset::Missing;
    if (record->in_flight) return Asset::Loading;
    if (!record->error.empty()) return Asset::Failed;
    return record->imported || record->modified_ns == -1 ? Asset::Ready : Asset::Missing;
}

void WhyQuery::cause(std::string id, std::string field, std::string sentence, std::string button, std::string command, Value params, bool waiting) {
    using Severity = core::Finding::Severity;
    core::Finding finding{std::move(id), waiting ? Severity::Warning : Severity::Error, std::move(sentence), field, std::move(button), !command.empty()};
    Value v = core::finding_json(finding);
    v.set("state", Value(waiting ? "pending" : "cause"));
    v.set("field", Value(field));
    v.set("command", Value(command));
    v.set("params", std::move(params));
    findings.push_back(std::move(v));
}

void WhyQuery::pending(std::string id, std::string field, std::string sentence) {
    cause(std::move(id), std::move(field), std::move(sentence), {}, {}, Value(Object{}), true);
}

void WhyQuery::change(std::string id, std::string type, std::string field, Value value, std::string sentence, std::string button, scene::LocalId owner) {
    cause(std::move(id), readable_label(field), std::move(sentence), std::move(button), "property.set",
          Value(Object{{"id", Value((owner.valid() ? owner : object.id).str())}, {"type", Value(type)}, {"field", Value(field)}, {"value", std::move(value)}}));
}

namespace {
void enabled(WhyQuery& q) {
    auto& s = q.session;
    for (const auto* e = &q.object; e; e = q.doc.find(e->parent)) {
        const bool self = e == &q.object;
        const auto subject = self ? q.name() : e->name + ", the parent of " + q.name() + ",";
        const auto enabled_value = q.component(*e, "Enabled");
        if (!flag(enabled_value, "value", true))
            q.cause(self ? "object.off" : "parent.off", "Enabled", subject + " has Enabled turned off.", "Enable " + e->name, "component.add",
                    Value(Object{{"id", Value(e->id.str())}, {"type", Value("Enabled")}, {"value", Value(Object{{"value", Value(true)}})}}));
        if (q.question != "visible") continue;
        if (q.view == "scene" && !s.playing() && s.edit_marks.hidden.contains(e->stable))
            q.cause("view.hidden", "Eye", "The editor hides " + e->name + " behind its closed eye in the Hierarchy.", "Show " + e->name, "view.hide",
                    Value(Object{{"id", Value(e->id.str())}, {"on", Value(false)}}));
        if (self && q.view == "scene" && !s.playing() && all_slots_hidden(s.edit_marks, *e))
            q.cause("view.hidden_slots", "Material Slots", "The editor hides every material slot of " + e->name + ".", "Show slot 0 of " + e->name, "view.hide",
                    Value(Object{{"id", Value(e->id.str())}, {"slot", Value(0)}, {"on", Value(false)}}));
        const auto transform = q.component(*e, "Transform");
        const auto* scale = transform.find("scale");
        if (scale && scale->type() == Type::Array && scale->as_array().size() == 3) {
            auto values = scale->as_array();
            bool flat = false;
            for (auto& v : values) if (v.is_number() && v.as_double() == 0) { v = Value(1.0); flat = true; }
            if (flat) q.change("transform.scale", "Transform", "scale", Value(std::move(values)), subject + " has a zero in Scale.", "Set Zero Axes to 1", e->id);
        }
    }
    if (s.playing() && q.findings.empty() && !s.world()->enabled(s.play_entity(q.object.id)))
        q.cause("object.off", "Enabled", q.name() + " is switched off in the running game. Check Enabled.");
}

JAGE_REGISTER(object_check_registry, ObjectCheck{"visible", "10.enabled", &enabled});
JAGE_REGISTER(object_check_registry, ObjectCheck{"move", "00.enabled", &enabled});
JAGE_REGISTER(object_check_registry, ObjectCheck{"sound", "00.enabled", &enabled});
JAGE_REGISTER(object_check_registry, ObjectCheck{"click", "00.enabled", &enabled});
JAGE_REGISTER(object_check_registry, ObjectCheck{"collide", "00.enabled", &enabled});

struct Question { const char* key; const char* title; };
constexpr std::array<Question, 5> questions{{
    {"visible", "Why is it not visible?"}, {"move", "Why does it not move?"}, {"collide", "Why does it not collide?"},
    {"sound", "Why do I hear nothing?"}, {"click", "Why does it take no click?"}
}};

struct Card final : CommandState {
    std::string scene;
    std::uint64_t project = 0, stable = 0, revision = 0;
    std::uint64_t assets = 0, camera = 0, world = 0;
    bool paused = false;
    CommandArgs request;
    Value answer;
    bool refresh = false;
};
bool changed(Session& s, Card& c) {
    const auto world = s.world() ? s.world()->id() : 0;
    const auto camera = text(c.answer, "question") == "visible" && text(c.answer, "view") == "scene" ? s.camera_revision() : 0;
    const bool dirty = s.active()->revision != c.revision || c.world != world || c.camera != camera ||
                       c.assets != s.assets_revision() || c.paused != s.paused();
    c.assets = s.assets_revision();
    c.revision = s.active()->revision;
    c.world = world;
    c.camera = camera;
    c.paused = s.paused();
    return dirty;
}
Card& card(Session& s) {
    auto& p = s.command_state("object.why");
    if (!p) p = std::make_unique<Card>();
    return static_cast<Card&>(*p);
}

CommandResult inspect(Session& s, const CommandArgs& a) {
    JAGE_PROFILE_ZONE("editor.object.why", "editor");
    const auto* doc = s.inspected_document();
    const auto key = a.str("id", "primary");
    const auto id = key == "primary" ? s.primary() : scene::LocalId::parse(key);
    const auto* e = doc && id.valid() ? doc->find(id) : nullptr;
    if (!e) return CommandResult::fail("Select an object in the open scene.");
    const auto question = a.str("question");
    const auto view = a.str("view", s.playing() ? "game" : "scene");
    if (view != "game" && view != "scene") return CommandResult::fail("Choose scene or game.");
    if (!question.empty() && std::ranges::none_of(questions, [&](Question item) { return item.key == question; }))
        return CommandResult::fail("Choose visible, move, collide, sound or click.");
    const auto other = a.str("other");
    const auto* partner = other.empty() ? nullptr : doc->find(scene::LocalId::parse(other));
    if (!other.empty() && (!partner || partner == e)) return CommandResult::fail("Choose another object in this scene.");
    WhyQuery q{s, *doc, *e, question, a.str("element"), view, partner, {}, {}, {}};
    if (!question.empty()) {
        const auto hold = scripting::bindings::try_lock_services();
        if (!hold.owns_lock() || (s.playing() && (!s.world() || !s.play_entity(id).valid() || !s.world()->alive(s.play_entity(id)))))
            q.pending("world", "Play", q.name() + " has no finished game step to inspect yet.");
        else for (const auto& c : object_check_registry.all()) if (c.question == question) c.inspect(q);
        if (q.findings.empty() && q.observed.empty()) q.pending("observation", "Play", "There is no observation of " + q.name() + " yet.");
        std::stable_partition(q.findings.begin(), q.findings.end(), [](const Value& v) { return text(v, "state") == "cause"; });
    }
    const std::string state = question.empty() ? "choose" : q.findings.empty() ? "ok" : text(q.findings.front(), "state");
    const std::string summary = question.empty() ? "Ask about " + q.name() : q.findings.empty() ? q.observed : text(q.findings.front(), "summary");
    return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"name", Value(q.name())}, {"question", Value(question)},
        {"view", Value(view)}, {"state", Value(state)}, {"summary", Value(summary)}, {"findings", Value(std::move(q.findings))}, {"proof", std::move(q.proof)}}));
}

void ask(Session& s, scene::LocalId id, const std::string& question, const std::string& element = {}, const std::string& view = {}, const std::string& other = {}) {
    Object args{{"id", Value(id.str())}, {"question", Value(question)}, {"show", Value(true)}, {"element", Value(element)}};
    if (!view.empty()) args.emplace_back("view", Value(view));
    if (!other.empty()) args.emplace_back("other", Value(other));
    else if (question == "collide" && s.selection().size() == 2 && std::ranges::find(s.selection(), id) != s.selection().end()) {
        for (auto partner : s.selection()) if (partner != id) args.emplace_back("other", Value(partner.str()));
    }
    (void)s.run("object.why", Value(std::move(args)));
}

bool current(Session& s, const Card& c, scene::LocalId id) {
    const auto* doc = s.inspected_document();
    if (!s.active() || s.project_revision() != c.project || s.active()->name != c.scene || !doc || text(c.answer, "id") != id.str()) return false;
    const auto* e = doc->find(id);
    return e && e->stable == c.stable;
}

void apply(Session& s, scene::LocalId id, const Value& row) {
    Card& c = card(s);
    if (!current(s, c, id)) return;
    const auto result = inspect(s, c.request);
    const auto* rows = result.value.find("findings");
    if (!rows || std::ranges::none_of(rows->as_array(), [&](const Value& v) { return core::json::write_line(v) == core::json::write_line(row); })) {
        c.refresh = true;
        return;
    }
    const auto command = text(row, "command");
    if (command.empty()) return;
    c.refresh = true;
    if (command == "view.focus" && (s.selection().size() != 1 || s.primary() != id)) s.select({id}, id);
    const auto done = s.run(command, *row.find("params"));
    if (!done.ok) s.log(core::Severity::Warning, "editor", done.error);
    if (done.ok && command == "view.focus") {
        const auto select = text(row, "select");
        if (!select.empty()) (void)s.run("selection.set", Value(Object{{"ids", Value(Array{Value(select)})}, {"primary", Value(select)}}));
        (void)s.run("window.show", Value(Object{{"panel", Value("viewport")}}));
    }
}
}  // namespace

CommandResult object_why(Session& s, const CommandArgs& a) {
    const auto topic = a.str("question");
    if (topic == "visible") why_asked(s);
    if ((topic == "visible" || topic == "sound") && !s.frame_loop && !core::on_frame_thread() && s.assets()) s.assets()->ensure_indexed();
    CommandResult result = inspect(s, a);
    // A one-shot editor has no presenter. Give it frames only while it needs a picture, outside the services hold.
    if (!s.frame_loop && !core::on_frame_thread() && result.ok && text(result.value, "state") == "pending") {
        const auto question = a.str("question");
        const bool game = question == "click" || text(result.value, "view") == "game";
        for (int step = 0; step < 16 && (question == "visible" || question == "click"); ++step) {
            const auto* rows = result.value.find("findings");
            if (!rows || rows->as_array().empty()) break;
            const auto cause = text(rows->as_array().front(), "id");
            if (cause != "frame.pending" && cause != "click.loading" && cause != "pipeline.loading" && cause != "mesh.loading") break;
            std::string error;
            if (!(game ? game_view(s).render_now(error) : scene_view(s).render_now(error))) break;
            result = inspect(s, a);
            if (!result.ok || text(result.value, "state") != "pending") break;
        }
    }
    if (result.ok && (a.flag("show") || a.str("question").empty())) {
        const auto id = scene::LocalId::parse(text(result.value, "id"));
        auto& c = card(s);
        c.scene = s.active()->name;
        c.project = s.project_revision();
        c.stable = s.inspected_document()->find(id)->stable;
        c.request = a;
        c.request.params.set("id", Value(id.str()));
        c.answer = result.value;
        (void)changed(s, c);
        c.refresh = false;
        s.touch("inspector");
        if (s.in_window()) {
            if (text(c.answer, "state") == "pending" && (a.str("question") == "visible" || a.str("question") == "click")) {
                const bool game = a.str("question") == "click" || text(c.answer, "view") == "game";
                (void)s.run("window.show", Value(Object{{"panel", Value(game ? "game" : "viewport")}}));
            }
            (void)s.run("window.show", Value(Object{{"panel", Value("inspector")}}));
        }
    }
    return result;
}

bool why_refresh(Session& s) {
    if (!s.find_command_state("object.why")) return false;
    Card& c = card(s);
    if (!current(s, c, s.primary())) return false;
    const auto* rows = c.answer.find("findings");
    const bool waiting = rows && std::ranges::any_of(rows->as_array(), [](const Value& row) { return text(row, "state") == "pending"; });
    const auto dirty = changed(s, c);
    if (!std::exchange(c.refresh, false) && !dirty && !waiting) return false;
    auto r = inspect(s, c.request);
    if (!r.ok || core::json::write_line(r.value) == core::json::write_line(c.answer)) return false;
    c.answer = std::move(r.value);
    return true;
}

void why_inspector(Session& s, scene::LocalId id, ui::Element& head, ui::Element& body) {
    auto& button = add_child(head, "Button", "inspector-why", "", "?");
    button.set_attribute("tooltip", "Why?");
    button.on_click = [&s, id](ui::Element&) { ask(s, id, {}); };
    if (!s.find_command_state("object.why") || !current(s, card(s), id)) return;
    const auto& answer = card(s).answer;
    auto& box = add_child(body, "VisualElement", "why-answer", "jage-component");
    const auto question = text(answer, "question");
    for (const auto& item : questions) {
        if (!question.empty() && question != item.key) continue;
        auto& b = add_child(box, "Button", "why-" + std::string(item.key), "", item.title);
        b.on_click = [&s, id, item](ui::Element&) { ask(s, id, item.key); };
    }
    if (!question.empty()) {
        const auto& rows = answer.find("findings")->as_array();
        if (rows.empty()) add_child(box, "Label", "why-proof", "jage-hint jage-selectable", text(answer, "summary"));
        std::size_t n = 0;
        for (const auto& row : rows) {
            const std::string index = std::to_string(++n);
            add_child(box, "Label", "why-answer-" + index, "jage-hint jage-selectable", (rows.size() > 1 ? index + ". " : "") + text(row, "summary"));
            if (flag(row, "runnable")) {
                auto& b = add_child(box, "Button", "why-fix-" + index, "", text(row, "fix"));
                b.on_click = [&s, id, row](ui::Element&) { apply(s, id, row); };
            }
        }
        if (question == "visible") {
            std::string opposite = text(answer, "view") == "game" ? "scene" : "game";
            add_child(box, "Button", "why-view", "", opposite == "game" ? "Check Game View" : "Check Scene View").on_click =
                [&s, id, opposite](ui::Element&) { ask(s, id, "visible", {}, opposite); };
        }
        if (question == "collide") {
            add_child(box, "Label", "why-pair-label", "jage-hint", "Other object (local ID)");
            auto& field = add_child(box, "TextField", "why-other", "", card(s).request.str("other"));
            field.set_attribute("tooltip", "Local ID of the other object");
            field.set_attribute("is-delayed", "true");
            field.on_change = [&s, id](ui::Element& t) { ask(s, id, "collide", {}, {}, t.text()); };
        }
        if (question == "click") {
            add_child(box, "Label", "why-element-label", "jage-hint", "Element name");
            auto& field = add_child(box, "TextField", "why-element", "", card(s).request.str("element"));
            field.set_attribute("tooltip", "Name of the button or other element to check");
            field.set_attribute("is-delayed", "true");
            field.on_change = [&s, id](ui::Element& t) { ask(s, id, "click", t.text()); };
        }
    }
    add_child(box, "Button", "why-close", "", "Close").on_click = [&s](ui::Element&) { card(s).answer = {}; s.touch("inspector"); };
}

namespace {
constexpr CommandParam params[] = {
    {"id", "string", "object in the open scene, by default the primary selection", false},
    {"question", "string", "visible, move, collide, sound or click. Omit for the Inspector choices", false},
    {"other", "string", "second object for a collision pair", false},
    {"element", "string", "element name in a UI document", false},
    {"view", "string", "scene or game. Play uses game by default", false},
    {"show", "bool", "show the answer in the Inspector", false}};
JAGE_EDITOR_COMMAND("object.why", "Why?", "Entity", "", "explains what stops the object and offers ordinary editor commands", params, &object_why, true, true, false, None);
}  // namespace
}  // namespace jage::editor
