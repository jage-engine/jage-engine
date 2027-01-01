struct GraphControls {
    jage::test::TempDir root{"graph-controls", false};
    jage::editor::Session session;
    std::unique_ptr<jage::editor::Panel> window;
    jage::ui::Document doc;
    std::string kind, path, error;

    bool open(std::string name = "vfxgraph") {
        kind = std::move(name);
        path = kind == "vfxgraph" ? "vfx/Keys.vfxgraph.json" : "shaders/Keys.shadergraph.json";
        session.autosave_enabled = false;
        window = jage::editor::make_panel(kind);
        doc.set_size(1400, 800);
        std::string theme;
        return window && jage::platform::read_text(jage::editor::editor_theme_path(), theme) &&
               doc.add_stylesheet(theme, "editor") && jage::scene::Project::create(root.path(), "Keys", error) &&
               session.open_project(root.path(), error) &&
               (session.active() || session.run("scene.new", Value(jage::core::json::Object{{"name", Value("Keys")}})).ok) &&
               run("new").ok;
    }

    jage::editor::CommandResult run(const std::string& op, jage::core::json::Object args = {}) {
        args.emplace_back("path", Value(path));
        return session.run(kind + "." + op, Value(std::move(args)));
    }

    std::string bytes() {
        std::string text;
        JAGE_CHECK(jage::platform::read_text(session.assets()->checked_file(path), text));
        return text;
    }

    void build() {
        doc.rebuild(doc.root(), [&](auto& into) { window->build(session, into); });
        (void)doc.update();
    }

    jage::ui::PointerEvent point(const std::string& name) {
        const auto* el = doc.root().find(name);
        JAGE_CHECK(el && el->box().world.width > 0 && el->box().world.height > 0);
        if (!el) return {};
        const auto r = el->box().world;
        return {r.x + r.width / 2, r.y + r.height / 2, jage::ui::PointerButton::Left};
    }

    void click(const std::string& name) {
        const auto at = point(name);
        doc.pointer_down(at);
        doc.pointer_up(at);
        JAGE_CHECK(doc.focused() && doc.focused() == doc.root().find(kind + "-canvas"));
    }
};

JAGE_TEST(panels, vfx_graph_keys_edit_nodes_and_leave_the_selected_entity_alone) {
    using jage::ui::Key;
    GraphControls g;
    if (!g.open()) { JAGE_CHECK(false); return; }
    const auto added = g.run("add_node", {{"kind", Value("Pi")}, {"x", Value(320)}, {"y", Value(30)}});
    if (!added.ok || !added.value.find("id")) { JAGE_CHECK(false); return; }
    const auto id = added.value.find("id")->as_string();
    const auto before = g.bytes();
    auto& s = g.session;
    if (!s.run("entity.create", Value(jage::core::json::Object{{"name", Value("Effect")}})).ok) { JAGE_CHECK(false); return; }
    const auto entity = s.primary();
    const auto count = s.active()->doc->entity_count();
    JAGE_CHECK(entity.valid());
    g.build();
    g.click("vfx-head-" + id);
    g.build();
    JAGE_CHECK(!g.doc.offer_key({Key::F, false, true}));
    JAGE_CHECK(g.doc.offer_key({Key::Delete}));
    vg::Graph read;
    JAGE_CHECK(vg::read_graph(g.bytes(), read, g.error) && read.nodes.empty());
    JAGE_CHECK(s.primary() == entity && s.active()->doc->entity_count() == count);
    g.build();
    JAGE_CHECK(g.doc.offer_key({Key::Delete}) && g.doc.offer_key({Key::Z, false, true}) && g.bytes() == before);
    g.build();
    JAGE_CHECK(g.doc.offer_key({Key::Z, true, true}) && vg::read_graph(g.bytes(), read, g.error) && read.nodes.empty());
    JAGE_CHECK(s.primary() == entity && s.active()->doc->entity_count() == count);
#ifdef __APPLE__
    // Command with the delete key of a Mac keyboard
    g.build();
    JAGE_CHECK(g.doc.offer_key({Key::Z, false, true}) && g.bytes() == before);
    g.build();
    g.click("vfx-head-" + id);
    g.build();
    JAGE_CHECK(g.doc.offer_key({Key::Backspace, false, true}) && vg::read_graph(g.bytes(), read, g.error) && read.nodes.empty());
    JAGE_CHECK(s.active()->doc->entity_count() == count);
#endif
}

JAGE_TEST(panels, vfx_graph_shortcuts_copy_duplicate_and_remove_a_selection_in_one_step) {
    using jage::ui::Key;
    GraphControls g;
    if (!g.open()) { JAGE_CHECK(false); return; }
    const auto spawn = g.run("add_context", {{"kind", Value("Spawn")}, {"x", Value(20)}, {"y", Value(20)}});
    if (!spawn.ok || !spawn.value.find("id")) { JAGE_CHECK(false); return; }
    const auto id = *spawn.value.find("id");
    JAGE_CHECK(g.run("add_block", {{"kind", Value("ConstantRate")}, {"context", id}}).ok);
    JAGE_CHECK(g.run("add_node", {{"kind", Value("Pi")}, {"x", Value(330)}}).ok);
    g.build();
    g.click("vfx-head-" + id.as_string());
    const auto original = g.bytes();
    const auto chord = [&](Key key) {
        JAGE_CHECK(g.doc.offer_key({key, false, true}));
        g.build();
    };
    chord(Key::A);
    chord(Key::C);
    JAGE_CHECK(g.bytes() == original);
    chord(Key::V);
    vg::Graph read;
    JAGE_CHECK(vg::read_graph(g.bytes(), read, g.error) && read.nodes.size() == 6 && read.contexts.size() == 2);
    chord(Key::D);
    JAGE_CHECK(vg::read_graph(g.bytes(), read, g.error) && read.nodes.size() == 9);
    const auto duplicated = g.bytes();
    JAGE_CHECK(g.doc.offer_key({Key::Backspace}));
    JAGE_CHECK(vg::read_graph(g.bytes(), read, g.error) && read.nodes.size() == 6);
    chord(Key::Z);
    JAGE_CHECK(g.bytes() == duplicated);
}

JAGE_TEST(panels, vfx_graph_escape_cancels_node_drags_and_pending_connections) {
    using jage::ui::Key;
    GraphControls g;
    if (!g.open()) { JAGE_CHECK(false); return; }
    const auto spawn = g.run("add_context", {{"kind", Value("Spawn")}, {"x", Value(20)}, {"y", Value(20)}});
    const auto init = g.run("add_context", {{"kind", Value("Initialize")}, {"x", Value(330)}, {"y", Value(20)}});
    if (!spawn.ok || !init.ok || !spawn.value.find("id") || !init.value.find("id")) { JAGE_CHECK(false); return; }
    const auto from = spawn.value.find("id")->as_string(), to = init.value.find("id")->as_string();
    const auto before = g.bytes();
    g.build();
    auto drag = g.point("vfx-head-" + from);
    g.doc.pointer_down(drag);
    drag.x += 50;
    g.doc.pointer_move(drag);
    JAGE_CHECK(g.window->holds_pointer(g.session) && g.doc.offer_key({Key::Escape}));
    JAGE_CHECK(!g.window->holds_pointer(g.session));
    g.doc.pointer_up(drag);
    const auto input = g.point("vfx-flow-in-" + to + "-0");
    g.doc.pointer_down(g.point("vfx-flow-out-" + from + "-0"));
    g.doc.pointer_move(input);
    JAGE_CHECK(g.window->holds_pointer(g.session) && g.doc.offer_key({Key::Escape}));
    g.doc.pointer_up(input);
    g.click("vfx-flow-out-" + from + "-0");
    JAGE_CHECK(g.doc.offer_key({Key::Escape}));
    g.click("vfx-flow-in-" + to + "-0");
    JAGE_CHECK(g.bytes() == before);
}

JAGE_TEST(panels, shader_graph_keys_remove_undo_and_redo_without_scene_shortcuts) {
    using jage::ui::Key;
    GraphControls g;
    if (!g.open("shadergraph")) { JAGE_CHECK(false); return; }
    const auto added = g.run("add_node", {{"kind", Value("Multiply")}, {"x", Value(320)}, {"y", Value(30)}});
    if (!added.ok || !added.value.find("node")) { JAGE_CHECK(false); return; }
    const auto id = added.value.find("node")->as_string();
    const auto before = g.bytes();
    g.build();
    g.click("sg-head-" + id);
    JAGE_CHECK(g.doc.offer_key({Key::C, false, true}) && g.bytes() == before);
    for (const auto key : {Key::V, Key::D}) {
        JAGE_CHECK(g.doc.offer_key({key, false, true}) && g.bytes() != before);
        g.build();
        JAGE_CHECK(g.doc.offer_key({Key::Z, false, true}) && g.bytes() == before);
        g.build();
        g.click("sg-head-" + id);
    }
    JAGE_CHECK(g.doc.offer_key({Key::Backspace}));
    g.build();
    const auto removed = g.bytes();
    JAGE_CHECK(removed != before && !g.doc.root().find("sg-head-" + id));
    JAGE_CHECK(g.doc.offer_key({Key::Z, false, true}) && g.bytes() == before);
    JAGE_CHECK(g.doc.offer_key({Key::Z, true, true}) && g.bytes() == removed);
}

JAGE_TEST(panels, vfx_graph_typing_commits_once_and_escape_discards_a_rename) {
    using jage::ui::Key;
    GraphControls g;
    if (!g.open()) { JAGE_CHECK(false); return; }
    const auto added = g.run("add_property", {{"type", Value("float")}, {"name", Value("Rate")}});
    if (!added.ok || !added.value.find("id")) { JAGE_CHECK(false); return; }
    const auto id = added.value.find("id")->as_string();
    const auto before = g.bytes();
    g.build();
    auto* number = g.doc.root().find("vfx-default-" + id);
    auto* name = g.doc.root().find("vfx-name-" + id);
    if (!number || !name) { JAGE_CHECK(false); return; }
    g.doc.focus(name);
    name->set_selection(name->text().size(), 0);
    g.doc.text_input("Speed");
    JAGE_CHECK(g.doc.key_down({Key::Escape}) && name->text() == "Rate" && g.bytes() == before);
    g.doc.focus(number);
    number->set_selection(number->text().size(), 0);
    g.window->dirty = false;
    for (const auto* part : {"2", ".", "5"}) {
        g.doc.text_input(part);
        JAGE_CHECK(!g.window->dirty && g.bytes() == before);
    }
    JAGE_CHECK(number->text() == "2.5" && g.doc.commit_text() && !g.doc.commit_text());
    vg::Graph read;
    JAGE_CHECK(vg::read_graph(g.bytes(), read, g.error) && read.properties.size() == 1 &&
               read.properties.front().value.numbers == std::vector<double>{2.5});
    JAGE_CHECK(g.run("undo").ok && g.bytes() == before);
}
