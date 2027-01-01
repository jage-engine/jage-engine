JAGE_TEST(panels, vfx_arrange_places_data_sources_left_of_every_test_effect_consumer) {
    using jage::core::json::Object;
    jage::test::TempDir root("vfx-arrange", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    jage::editor::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    for (const auto name : vg::test_effects()) {
        const auto path = "vfx/" + std::string(name) + ".vfxgraph.json";
        JAGE_CHECK(new_test_effect(session, path, name));
        vg::Graph graph;
        JAGE_CHECK(vg::load_graph(session.assets()->checked_file(path), graph, error) && !graph.edges.empty());
        const auto doc = panel::project(graph, {});
        std::map<std::string, const view::Node*> cards;
        for (const auto& card : doc.nodes) {
            cards.emplace(card.id, &card);
            for (const auto& block : card.blocks) cards.emplace(block.id, &card);
        }
        for (const auto& edge : graph.edges) {
            const auto* from = cards[edge.from.node];
            const auto* to = cards[edge.to.node];
            JAGE_CHECK(from && to && from->x + from->width <= to->x);
        }
    }
}

JAGE_TEST(panels, backward_data_wires_clear_both_cards_including_the_block_owner) {
    namespace ui = jage::ui;
    view::Document model;
    auto& source = model.nodes.emplace_back();
    source.id = "value";
    source.ports = {{0, "Out", true}};
    auto& target = model.nodes.emplace_back();
    target.id = "spawn";
    auto& block = target.blocks.emplace_back();
    block.id = "rate";
    block.ports = {{0, "In"}};
    model.edges.push_back({{"value", 0}, {"rate", 0}});
    view::Canvas canvas;
    ui::Document doc;
    auto& surface = doc.root();
    canvas.build(surface, model, "wire-", {});
    surface.box().world = {0, 0, 800, 600};
    auto* a = surface.find("wire-node-value");
    auto* b = surface.find("wire-node-spawn");
    auto* output = surface.find("wire-port-value-0");
    auto* input = surface.find("wire-port-rate-0");
    JAGE_CHECK(a && b && output && input && surface.on_paint);
    if (!a || !b || !output || !input || !surface.on_paint) return;
    const auto check = [&](ui::Rect from, ui::Rect to) {
        a->box().world = from;
        b->box().world = to;
        output->box().world = {from.x + 1, from.y + 32, from.width - 2, 20};
        input->box().world = {to.x + 6, to.y + 90, to.width - 12, 20};
        ui::DrawList out;
        surface.on_paint(surface, out, surface.box().world);
        const auto& routes = canvas.router().routes();
        JAGE_CHECK(routes.size() == 1 && routes[0].form == view::Route::Form::Around && routes[0].points.size() >= 8);
        if (routes.size() != 1) return;
        const auto& way = routes[0].points;
        // the first and the last stretch lie under the cards, up to their pins
        JAGE_CHECK(way[1] == way[3] && way[way.size() - 1] == way[way.size() - 3]);
        for (std::size_t i = 2; i + 5 < way.size(); i += 2)
            for (const auto r : {from, to})
                JAGE_CHECK(std::max(way[i], way[i + 2]) <= r.x || std::min(way[i], way[i + 2]) >= r.x + r.width ||
                           std::max(way[i + 1], way[i + 3]) <= r.y || std::min(way[i + 1], way[i + 3]) >= r.y + r.height);
    };
    check({40, 310, 190, 80}, {40, 30, 224, 240});
    check({330, 30, 190, 80}, {40, 30, 224, 240});
    check({90, 30, 190, 80}, {40, 150, 224, 240});
    surface.box().world = {0, 270, 800, 40};
    check({330, 30, 190, 80}, {40, 30, 224, 240});
}

JAGE_TEST(panels, panning_a_300_node_graph_keeps_layout_and_moves_visible_wires) {
    namespace ed = jage::editor;
    namespace ui = jage::ui;
    view::Document model;
    for (int i = 0; i < 300; ++i) {
        auto& node = model.nodes.emplace_back();
        node.id = std::to_string(i);
        node.title = "Value";
        node.x = 20 + 280 * static_cast<float>(i);
        node.y = 30;
        node.ports = {{0, "Input"}, {1, "Output", true}};
        if (i % 2) std::swap(node.ports[0], node.ports[1]);
        if (i) model.edges.push_back({{std::to_string(i - 1), 1}, {node.id, 0}});
    }
    view::Canvas canvas;
    ui::Document doc;
    std::string theme;
    JAGE_CHECK(jage::platform::read_text(ed::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor"));
    doc.set_size(540, 360);
    auto& surface = ed::add_child(doc.root(), "VisualElement", "graph", "jage-grow jage-graph-canvas");
    canvas.build(surface, model, "pan-", {});
    (void)doc.update();
    auto* pin = surface.find("pan-port-1-1");
    JAGE_CHECK(pin && surface.on_paint && surface.on_pointer);
    if (!pin || !surface.on_paint || !surface.on_pointer) return;
    const auto before = pin->box().world;
    surface.on_pointer(surface, {"down", 450, 260, 1});
    (void)doc.update();
    int laid = 0;
    for (const auto& child : surface.children().front()->children()) child->on_geometry_changed = [&](ui::Element&, const ui::Rect&, const ui::Rect&) { ++laid; };
    surface.on_pointer(surface, {"move", 170, 270, 1});
    (void)doc.update();
    JAGE_CHECK(laid == 0);
    JAGE_CHECK(pin->box().world.x == before.x - 280 && pin->box().world.y == before.y + 10);
    surface.mark_layout_dirty();
    (void)doc.update();
    JAGE_CHECK(pin->box().world.x == before.x - 280 && pin->box().world.y == before.y + 10);
    ui::DrawList out;
    surface.on_paint(surface, out, surface.box().world);
    // One whole wire and a part of one on each side: the other 296 draw nothing.
    JAGE_CHECK(out.vertices().size() < 1000);
    JAGE_CHECK(std::any_of(out.vertices().begin(), out.vertices().end(), [&](const auto& v) {
        return (v.color >> 24) == 255 && v.x > 210 && v.x < 300 && v.y > pin->box().world.y;
    }));
    surface.on_pointer(surface, {"cancel", 170, 270, 1});
    (void)doc.update();
    JAGE_CHECK(pin->box().world.x == before.x && pin->box().world.y == before.y);
    surface.on_pointer(surface, {"down", 450, 260, 2});
    JAGE_CHECK(!canvas.dragging());
    surface.on_pointer(surface, {"wheel", 450, 260, 0, 40, -20});
    JAGE_CHECK(pin->box().world.x == before.x - 40 && pin->box().world.y == before.y + 20);
}
