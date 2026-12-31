struct InspectorGraph {
    using Object = jage::core::json::Object;
    jage::test::TempDir root{"editor-vfx-inspector", false};
    jage::editor::Session session;
    std::unique_ptr<jage::editor::Panel> inspector = jage::editor::make_panel("inspector");
    std::uint64_t asset = 0;
    std::string file, size_row;

    ~InspectorGraph() {
        session.stop();
        if (asset) jage::vfx::unbind_graph(asset);
    }

    bool open() {
        std::string error;
        session.autosave_enabled = false;
        if (!jage::scene::Project::create(root.path(), "Graph", error) || !session.open_project(root.path(), error)) return false;
        const char* path = "vfx/Sparks.vfxgraph.json";
        if (!new_test_effect(session, path, "test-sparks")) return false;
        const auto record = session.assets()->find_path(path);
        if (!record) return false;
        asset = record->id.value;
        file = session.assets()->checked_file(path);
        if (!session.active() && !session.run("scene.new", Value(Object{{"name", Value("sparks")}})).ok) return false;
        const auto created = session.run("entity.create", Value(Object{{"name", Value("Sparks")}}));
        if (!created.ok) return false;
        const auto id = *created.value.find("created");
        for (const auto* type : {"Transform", "ParticleGraph"})
            if (!session.run("component.add", Value(Object{{"id", id}, {"type", Value(type)}})).ok) return false;
        if (!session.run("property.set", Value(Object{{"id", id}, {"type", Value("ParticleGraph")},
                {"field", Value("asset")}, {"value", Value(record->id.str())}})).ok) return false;
        if (!jage::vfx::bind_database_graph(*session.assets(), asset, error)) return false;
        const auto bound = jage::vfx::bound_graph(asset);
        const auto* size = bound && bound->ok ? bound->graph.find_property("Size") : nullptr;
        if (!size) return false;
        size_row = "field-ParticleGraph-vfx-override-" + size->id;
        return true;
    }

    jage::ui::Element* build(jage::ui::Document& doc) {
        inspector->build(session, doc.root());
        return doc.root().find(size_row);
    }

    std::string size_text() {
        jage::ui::Document doc;
        const auto* row = build(doc);
        return row && row->child(1) ? row->child(1)->text() : "";
    }

    bool set(const char* property, double number) {
        vg::PortValue v;
        v.numbers = {number};
        return session.run("vfxgraph.set_override", Value(Object{{"property", Value(property)},
            {"value", vg::port_value_json(v)}, {"merge", Value(true)}})).ok;
    }
};

JAGE_TEST(panels, vfx_inspector_scrub_undo_restores_the_asset_value) {
    InspectorGraph f;
    JAGE_CHECK(f.open());
    if (f.size_row.empty()) return;
    jage::ui::Document doc;
    auto* row = f.build(doc);
    auto* label = row ? row->child(0) : nullptr;
    JAGE_CHECK(label && label->on_pointer);
    if (!label || !label->on_pointer) return;
    const auto mark = f.session.undo_mark();
    label->on_pointer(*label, {"down", 0, 0, 1});
    for (float x : {5.0f, 10.0f, 15.0f, 20.0f}) label->on_pointer(*label, {"move", x, 0, 1});
    label->on_pointer(*label, {"up", 20, 0, 1});
    JAGE_CHECK(f.session.undo_mark() == mark + 1 && f.size_text() == "3");
    JAGE_CHECK(f.session.run("edit.undo").ok && f.size_text() == "1");
    JAGE_CHECK(f.session.run("edit.redo").ok && f.size_text() == "3");
}

JAGE_TEST(panels, vfx_override_merge_keeps_different_properties_separate) {
    InspectorGraph f;
    JAGE_CHECK(f.open());
    if (f.size_row.empty()) return;
    JAGE_CHECK(f.set("Strength", 2));
    const auto mark = f.session.undo_mark();
    JAGE_CHECK(f.set("Size", 2) && f.set("Size", 3) && f.set("Size", 4));
    JAGE_CHECK(f.session.undo_mark() == mark + 1 && f.size_text() == "4");
    JAGE_CHECK(f.session.run("edit.undo").ok && f.size_text() == "1");
    const auto* entity = f.session.active()->doc->find(f.session.primary());
    const auto* overrides = entity ? entity->components.at("ParticleGraph").find("overrides") : nullptr;
    JAGE_CHECK(overrides && overrides->as_array().size() == 1);
}

JAGE_TEST(panels, vfx_inspector_and_override_keep_the_bound_graph_during_play) {
    InspectorGraph f;
    JAGE_CHECK(f.open());
    if (f.size_row.empty()) return;
    std::string error;
    JAGE_CHECK(f.session.play(error));
    if (!f.session.playing()) return;
    const auto before = jage::vfx::bound_graph(f.asset);
    JAGE_CHECK(before && before->graph.find_property("Size"));
    if (!before || !before->graph.find_property("Size")) return;
    auto changed = before->graph;
    changed.find_property("Size")->value.numbers = {2};
    JAGE_CHECK(jage::platform::write_text(f.file, changed.write()));
    JAGE_CHECK(f.size_text() == "1");
    JAGE_CHECK(jage::vfx::bound_graph(f.asset) == before);
    JAGE_CHECK(f.set("Size", 3));
    JAGE_CHECK(jage::vfx::bound_graph(f.asset) == before);
    f.session.stop();
    JAGE_CHECK(f.size_text() == "2" && jage::vfx::bound_graph(f.asset) != before);
}
