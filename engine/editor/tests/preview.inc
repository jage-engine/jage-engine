JAGE_TEST(viewport, a_hidden_scene_stops_the_graph_clock_and_lets_the_editor_idle) {
    namespace ed = jage::editor;
    using jage::core::json::Object;
    jage::test::TempDir root("editor-vfx-hidden", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    ed::Session session;
    session.autosave_enabled = false;
    ed::EditorApp app(session, !jage::test::windows_allowed());
    const bool opened = app.init(error) && app.open_project(root.path(), error);
    if (!opened) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(opened);
    if (!opened) return;

    const char* path = "vfx/Sparks.vfxgraph.json";
    JAGE_CHECK(new_test_effect(session, path, "test-sparks"));
    const auto asset = session.assets()->find_path(path);
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    const auto ref = asset->id.str();
    JAGE_CHECK(session.run("entity.create", Value(Object{{"name", Value("Sparks")}})).ok);
    const Value id(session.primary().str());
    for (const auto* type : {"Transform", "ParticleGraph"})
        JAGE_CHECK(session.run("component.add", Value(Object{{"id", id}, {"type", Value(type)}})).ok);
    JAGE_CHECK(session.run("property.set", Value(Object{{"id", id}, {"type", Value("ParticleGraph")},
        {"field", Value("asset")}, {"value", Value(ref)}})).ok);

    auto& scene = ed::scene_view(session);
    scene.want(320, 180);
    constexpr double step = 1.0 / 16;
    const auto frame = [&] { return app.frame(static_cast<float>(step)); };
    JAGE_CHECK(frame() && scene.wanted());
    const auto start = session.run("vfxgraph.preview", Value(Object{{"time", Value(0.25)}, {"play", Value(true)}}));
    JAGE_CHECK(start.ok);
    if (!start.ok) return;
    const auto& fx = ed::graph_preview(session);
    JAGE_CHECK(frame() && fx.time == 0.25 + step);
    const double time = fx.time;
    const auto revision = fx.revision;

    JAGE_CHECK(app.show_panel("vfxgraph") && frame() && !scene.wanted());
    JAGE_CHECK(frame() && frame());
    JAGE_CHECK(fx.enabled && fx.playing && fx.time == time && fx.revision == revision);
    JAGE_CHECK(app.idle_wait() > 0);
    JAGE_CHECK(app.show_panel("viewport") && frame() && scene.wanted());
    JAGE_CHECK(fx.time == time + step);

    JAGE_CHECK(app.show_panel("vfxgraph") && session.run("play.start").ok && frame());
    JAGE_CHECK(!scene.wanted() && session.playing() && !fx.enabled && !fx.frame);
}
