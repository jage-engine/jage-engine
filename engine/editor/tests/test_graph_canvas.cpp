// The selection commands of the graph files.
#include <string>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;

JAGE_TEST(graph_canvas, a_selection_of_a_shader_graph_moves_copies_and_groups_in_one_undo_step_each) {
    namespace ed = jage::editor;
    jage::test::TempDir root("graph-canvas", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    if (!session.active()) JAGE_CHECK(session.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
    const std::string path = "shaders/check.shadergraph.json";
    const auto run = [&](const std::string& op, Object args = {}) {
        args.emplace_back("path", Value(path));
        return session.run("shadergraph." + op, Value(std::move(args)));
    };
    const auto bytes = [&] { std::string text; (void)jage::platform::read_text(jage::platform::join(session.assets()->assets_dir(), path), text); return text; };
    const auto count = [&] { return run("get").value.find("nodes")->as_array().size(); };
    JAGE_CHECK(run("new").ok);
    const auto property = run("add_property", {{"type", Value("float")}, {"name", Value("Wear")}, {"reference", Value("_Wear")}});
    if (!property.ok) std::printf("    %s\n", property.error.c_str());
    JAGE_CHECK(property.ok);
    if (!property.ok) return;
    const auto source = run("add_node", {{"kind", Value("Property")}, {"settings", Value(Object{{"property", *property.value.find("property")}})}});
    const auto product = run("add_node", {{"kind", Value("Multiply")}, {"x", Value(40)}});
    JAGE_CHECK(property.ok && source.ok && product.ok);
    if (!source.ok || !product.ok) return;
    const Value ids(Array{*source.value.find("node"), *product.value.find("node")});
    const auto original = bytes();
    const auto nodes = count();
    const auto undone = [&] { return bytes() != original && run("undo").ok && bytes() == original; };
    JAGE_CHECK(run("move_nodes", {{"nodes", ids}, {"dx", Value(15)}, {"dy", Value(4)}}).ok && undone());
    JAGE_CHECK(run("set_group", {{"nodes", ids}, {"group", Value("Wear")}}).ok && undone());
    JAGE_CHECK(run("remove_nodes", {{"nodes", ids}}).ok && count() == nodes - 2 && undone());
    const auto copied = run("copy_nodes", {{"nodes", ids}});
    JAGE_CHECK(copied.ok && bytes() == original);
    if (!copied.ok) return;
    const auto pasted = run("paste", {{"fragment", *copied.value.find("fragment")}, {"dy", Value(200)}});
    JAGE_CHECK(pasted.ok && pasted.value.find("ids")->as_array().size() == 2 && count() == nodes + 2 && undone());
    JAGE_CHECK(run("duplicate", {{"nodes", ids}}).ok && count() == nodes + 2 && undone());
    JAGE_CHECK(!run("move_nodes", {{"nodes", Value(Array{Value("none")})}, {"dx", Value(1)}, {"dy", Value(1)}}).ok && bytes() == original);
}
