JAGE_TEST(panels, particle_fields_name_the_colour_space_of_their_values) {
    const auto documents = [](const char* type, const char* field, std::string_view space) {
        const auto* t = jage::schema::find_type(type);
        return t && std::any_of(t->fields.begin(), t->fields.end(), [&](const auto& f) {
            return f.name == field && f.doc.find(space) != std::string_view::npos;
        });
    };
    JAGE_CHECK(documents("ParticleEmitter", "start_color", "sRGB"));
    JAGE_CHECK(documents("ParticleColorOverLifetime", "color", "sRGB"));
    JAGE_CHECK(documents("ParticleColorBySpeed", "color", "sRGB"));
    JAGE_CHECK(documents("ParticleGradient", "color", "sRGB") && documents("ParticleGradient", "color_min", "sRGB"));
    JAGE_CHECK(documents("ParticleGradient", "gradient", "sRGB") && documents("ParticleGradient", "gradient_min", "sRGB"));
    JAGE_CHECK(documents("ParticleGradientKeys", "alphas", "linear"));
    JAGE_CHECK(documents("ParticleGraphOverride", "value", "linear RGB"));
    JAGE_CHECK(documents("ParticleGraphGradientOverride", "gradient", "linear RGB"));
}

JAGE_TEST(panels, particle_and_graph_gradient_previews_show_the_same_srgb_mid_tone) {
    using namespace jage;
    for (const bool module : {false, true}) {
        vg::PortValue value;
        value.form = vg::ValueForm::Gradient;
        const float gray = module ? 128.0f / 255 : 0.2158605f;
        value.gradient.colors = {{0, {gray, gray, gray, 1}}};
        value.gradient.alphas = {{0, 1}};
        ui::Document doc;
        editor::build_key_editor(doc.root(), "tint", value, module, [](const vg::PortValue&) {});
        auto* plot = doc.root().find("tint-plot");
        JAGE_CHECK(plot && plot->on_paint);
        if (!plot || !plot->on_paint) return;
        plot->box().world = {0, 0, 100, 40};
        ui::DrawList out;
        plot->on_paint(*plot, out, plot->box().world);
        JAGE_CHECK(std::any_of(out.vertices().begin(), out.vertices().end(),
            [](const auto& vertex) { return vertex.color == 0xff808080u && vertex.x == 50; }));
    }
}

namespace {
void pick_particle_colour(jage::ui::Document& doc, const char* swatch) {
    auto* button = doc.root().find(swatch);
    JAGE_CHECK(button && button->on_click && button->child(0));
    if (!button || !button->on_click || !button->child(0)) return;
    const auto& style = button->child(0)->inline_style();
    JAGE_CHECK(std::any_of(style.begin(), style.end(), [](const auto& d) { return d.property == "background-color" && d.value == "#808080"; }));
    button->on_click(*button);
    auto* hex = doc.root().find("color-hex");
    JAGE_CHECK(hex && hex->on_change && hex->text() == "#808080");
    if (!hex || !hex->on_change) return;
    hex->set_text("#6D81C6");
    hex->on_change(*hex);
}

bool picked_graph(FlowGraph& project, jage::vfx::ParticleGraph& graph) {
    using namespace jage;
    vfx::test_graphs::Builder b("Colour", R"({"capacity": 4, "path": "cpu"})");
    b.input(b.burst, "count", R"({"value": [1]})");
    b.lifetime(R"({"value": [5]})");
    b.input(b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value", R"({"value": [1]})");
    std::string error;
    JAGE_CHECK(vg::set_setting(b.g, b.outputs[0], "material", Value("0000000000000003"), error));
    vg::Property tint;
    tint.id = "p0";
    tint.name = "Tint";
    tint.type = vg::PropertyType::Color;
    tint.value.numbers = {0.2158605, 0.2158605, 0.2158605, 0.375};
    b.g.properties.push_back(tint);
    b.wire(b.node("Property", R"({"property": "p0"})"), "value", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
    const char* path = "vfx/Jet.vfxgraph.json";
    if (!platform::write_text(project.s.assets()->checked_file(path), b.g.write()) || !project.s.run("asset.scan").ok || !project.place(path)) return false;
    const auto id = scene::LocalId::parse(project.entity.as_string());
    ui::Document doc;
    editor::graph_inspector(project.s, doc.root(), id);
    pick_particle_colour(doc, "color-swatch-ParticleGraph-vfx-override-p0");
    const auto* e = project.s.active()->doc->find(id);
    std::vector<schema::Issue> issues;
    return e && schema::from_json(*schema::find_type("ParticleGraph"), e->components.at("ParticleGraph"), &graph, issues, scene::scene_ref_codec()) &&
           graph.overrides.size() == 1 && graph.overrides[0].value.w == 0.375f;
}
}  // namespace

JAGE_TEST(panels, the_srgb_picker_colour_on_an_emitter_and_a_graph_matches_a_linear_surface) {
    using namespace jage;
    namespace rn = jage::renderer;
    const auto* type = schema::find_type("ParticleEmitter");
    JAGE_CHECK(type);
    if (!type) return;
    vfx::ParticleEmitter emitter;
    const float gray = 128.0f / 255;
    emitter.start_color.color = {gray, gray, gray, 1};
    ui::Document doc;
    editor::build_component_widgets(doc.root(), *type, "ParticleEmitter", schema::to_json(*type, &emitter), nullptr,
        [&](const editor::FieldRef& field, const Value& value, bool) {
            JAGE_CHECK(field.path == "start_color.color");
            const auto& c = value.as_array();
            emitter.start_color.color = {static_cast<float>(c[0].as_double()), static_cast<float>(c[1].as_double()), static_cast<float>(c[2].as_double()), static_cast<float>(c[3].as_double())};
        });
    pick_particle_colour(doc, "color-swatch-ParticleEmitter-start_color.color");
    FlowGraph project("particle-colour");
    vfx::ParticleGraph graph;
    const bool ready = picked_graph(project, graph);
    JAGE_CHECK(ready);
    if (!ready) return;
    auto dev = test::create_native_device("particle-colours", true, "particle and surface colours");
    if (!dev) return;
    const bool start = !jobs::started();
    if (start) jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    vfx::attach_renderer(renderer);
    ecs::World world;
    const auto cam = world.create<scene::Transform, rn::Camera>();
    world.get<scene::Transform>(cam)->position = {0, 0, 3};
    auto& camera = *world.get<rn::Camera>(cam);
    camera.orthographic = true;
    camera.ortho_size = 1;
    camera.clear_flags = rn::CameraClearFlags::SolidColor;
    camera.clear_color = {0, 0, 0, 1};
    camera.msaa = 1;

    // Left to right, the CPU emitter, the unlit surface and the graph on a black background.
    const auto left = world.create<scene::Transform, vfx::ParticleEmitter>();
    world.get<scene::Transform>(left)->position = {-2, 0, 0};
    emitter.path = vfx::ParticlePath::Cpu;
    emitter.start_speed = vfx::flat(0);
    emitter.emission_rate = vfx::flat(0);
    emitter.bursts.push_back(vfx::ParticleBurst{0, 1, 1, 1, 0.01f, 1});
    *world.get<vfx::ParticleEmitter>(left) = emitter;
    world.get<vfx::ParticleShape>(left)->enabled = false;
    world.get<vfx::ParticleRenderer>(left)->material.id = 3;
    const auto right = world.create<scene::Transform, vfx::ParticleGraph>();
    world.get<scene::Transform>(right)->position = {2, 0, 0};
    *world.get<vfx::ParticleGraph>(right) = graph;
    const auto middle = world.create<scene::Transform, rn::MeshRenderer>();
    auto& surface = *world.get<rn::MeshRenderer>(middle);
    surface.mesh.id = 1;
    surface.material.id = 2;
    const float uv[] = {0, 0, 1, 1}, white[] = {1, 1, 1, 1};
    const auto quad = rn::make_particle_quad({}, 1, 1, uv, uv, 0, white);
    renderer.bind_mesh(surface.mesh.id, renderer.meshes().add_vertices("surface", quad.vertices, quad.indices));
    rn::MaterialAsset material;
    material.shader = "Unlit";
    // #6D81C6 decoded to linear RGB at the particle record's 8-bit precision.
    material.surface.base_color = {39.0f / 255, 56.0f / 255, 144.0f / 255, 1};
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none = [](const std::string&, assets::Image&) { return false; };
    renderer.bind_material(surface.material.id, rn::add_material_asset(renderer.materials(), renderer.textures(), "colour", material, none, issues));
    rn::MaterialAsset particle;
    particle.shader = "ParticlesUnlit";
    particle.particle.cull = rn::RenderFace::Both;
    particle.particle.surface = rn::SurfaceType::Transparent;
    particle.particle.blend = rn::BlendMode::Alpha;
    renderer.bind_material(3, rn::add_material_asset(renderer.materials(), renderer.textures(), "plain", particle, none, issues));
    JAGE_CHECK(issues.empty());
    rn::RenderSettings settings;
    settings.width = 129;
    settings.height = 43;
    settings.msaa = 1;
    settings.shadows = false;
    auto& sys = vfx::system_for(world);
    sys.set_gpu(false);
    scene::TransformSystem transforms;
    std::vector<std::uint8_t> image;
    for (int i = 0; i < 3; ++i) {
        (void)transforms.update(world);
        sys.update(1.0f / 60, 1);
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
    }
    JAGE_CHECK(image.size() == 129 * 43 * 4);
    if (image.size() == 129 * 43 * 4) {
        const auto rgb = [&](std::size_t x) {
            const auto off = (21 * 129 + x) * 4;
            return std::array<int, 3>{image[off], image[off + 1], image[off + 2]};
        };
        const auto a = rgb(21), b = rgb(64), c = rgb(107);
        std::printf("    sRGB #6D81C6 emitter %d %d %d, surface %d %d %d, graph %d %d %d\n", a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2]);
        JAGE_CHECK(std::abs(b[0] - 109) <= 1 && std::abs(b[1] - 129) <= 1 && std::abs(b[2] - 198) <= 1);
        JAGE_CHECK(a == b);
        JAGE_CHECK(c == b);
    }
    vfx::release_system(world);
    vfx::detach_renderer(renderer);
    vfx::unbind_graph(project.asset);
    if (start) jobs::stop();
}
