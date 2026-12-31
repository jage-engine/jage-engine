#include <array>

#include "edit_fixture.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace j = jage::core::json;

namespace {
j::Value parse(std::string_view text) {
    j::Value value;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, value, error));
    return value;
}
void entity(const terrain_test::World& world) {
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(world.tile(0, 0), issues));
    doc.create("crate", {}, sc::LocalId{1}, sc::kFirstStableRef + 1);
    JAGE_CHECK(sc::apply(doc, sc::cmd_set_component(sc::LocalId{1}, "Transform", parse(R"({"position":[-96,40,288]})"))).ok);
    JAGE_CHECK(doc.save());
}
void open(ed::Session& session, const terrain_test::World& world) {
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(world.folder, error));
    JAGE_CHECK(session.open_scene("world", error) != nullptr);
}
struct Call { const char* name; const char* json; };
constexpr Call kCalls[] = {
    {"terrain.raise", R"({"x":4,"z":4,"radius":16,"strength":2,"falloff":"constant"})"},
    {"terrain.paint", R"({"x":8,"z":8,"radius":16,"layer":0,"falloff":"constant","seed":123})"},
    {"terrain.hole", R"({"x":8,"z":4,"radius":16,"cut":true,"falloff":"constant"})"},
    {"terrain.hole", R"({"x":8,"z":4,"radius":16,"cut":false,"falloff":"constant"})"},
    {"terrain.layer.add", R"({"name":"sand"})"},
    {"terrain.layer.rename", R"({"index":2,"name":"clay"})"},
    {"terrain.layer.reorder", R"({"order":[2,0,1]})"},
    {"terrain.layer.remove", R"({"index":0})"},
    {"terrain.drop", R"({"objects":[{"chunk":"000_000","id":"aaaaab"}]})"},
};
}

JAGE_TEST(terrain_surface, surface_actions_are_single_undo_steps_with_byte_exact_session_and_cli_replay) {
    terrain_test::World world("editor-surface-record"), replay("editor-surface-replay"), cli("editor-surface-cli-replay");
    entity(world); entity(replay); entity(cli);
    ed::Session session, second;
    open(session, world); open(second, replay);
    const auto before = world.hash();
    JAGE_CHECK(replay.hash() == before && cli.hash() == before);
    const std::string log = p::join(world.folder, "surface.jsonl");
    session.set_command_log(log);
    std::vector<jage::core::Sha256> states{before};
    std::string error;
    for (const auto& call : kCalls) {
        const auto edits = session.edit_count();
        const auto result = session.run(call.name, parse(call.json));
        JAGE_CHECK(result.ok && session.edit_count() == edits + 1);
        const auto hash = world.hash();
        JAGE_CHECK(session.save_all(error) && world.hash() == hash);
        states.push_back(hash);
    }
    const auto applied = session.run("terrain.apply", parse(R"({"threshold":1})"));
    JAGE_CHECK(applied.ok);
    const auto* objects = applied.value.find("objects"), *stale = applied.value.find("stale");
    JAGE_CHECK(objects != nullptr && objects->as_array().size() == 1 && stale != nullptr && stale->as_array().size() == 4);
    if (objects != nullptr && objects->as_array().size() == 1) {
        const auto& object = objects->as_array()[0];
        JAGE_CHECK(object.find("id")->as_string() == "aaaaab" && object.find("before")->as_double() == 10 && object.find("after")->as_double() == 12);
    }
    session.set_command_log({});
    const auto after = world.hash();
    std::size_t count = 0;
    JAGE_CHECK(second.replay(log, count, error) && count == std::size(kCalls) + 1 && second.save_all(error) && replay.hash() == after);
    const std::array<std::string_view, 7> args{"edit", "replay", log, "--project", cli.folder, "--scene", "world"};
    p::ProcessResult process;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, process) && cli.hash() == after);
    for (std::size_t i = std::size(kCalls); i > 0; --i) {
        const auto result = session.undo();
        JAGE_CHECK(result.ok && result.warning.empty() && world.hash() == states[i - 1]);
        JAGE_CHECK(session.save_all(error) && world.hash() == states[i - 1]);
    }
    const auto undone = session.run("terrain.apply");
    JAGE_CHECK(undone.ok && undone.value.find("objects")->as_array().empty() && undone.value.find("stale")->as_array().empty());
    // the baseline reads a chunk's terrain alone: an object file beside it changes nothing
    const std::string beside = p::join(world.tile(0, 0), "objects/note.txt");
    JAGE_CHECK(p::write_text(beside, "x") && session.run("terrain.apply").value.find("stale")->as_array().empty() && p::remove_file(beside));
    for (std::size_t i = 0; i < std::size(kCalls); ++i) {
        const auto result = session.redo();
        JAGE_CHECK(result.ok && result.warning.empty() && world.hash() == states[i + 1]);
    }
    const auto edits = session.edit_count();
    JAGE_CHECK(!session.run("terrain.layer.remove", parse(R"({"index":1})")).ok);
    JAGE_CHECK(!session.run("terrain.layer.reorder", parse(R"({"order":[1,1]})")).ok);
    JAGE_CHECK(!session.run("terrain.hole", parse(R"({"x":8,"z":8,"radius":8,"cut":2})")).ok);
    JAGE_CHECK(!session.run("terrain.drop", parse(R"({"objects":[{"chunk":"../world","id":"aaaaab"}]})")).ok);
    JAGE_CHECK(session.edit_count() == edits && world.hash() == after);
}

JAGE_TEST(terrain_surface, every_surface_action_has_help_and_cli_mcp_result_and_file_equality) {
    terrain_test::World cli("editor-surface-cli"), mcp("editor-surface-mcp");
    entity(cli); entity(mcp);
    for (auto* w : {&cli, &mcp}) {
        std::string error;
        w->project.settings().set("streaming", parse(R"({"client":{"terrain_layers":"assets/layers.json"}})"));
        JAGE_CHECK(w->project.save(error));
        JAGE_CHECK(p::write_text(p::join(w->folder, "assets/layers.json"), R"({"layers":[{"index":1,"albedo":"rock.png","mask":"rock-mask.png"}]})"));
    }
    ed::Session session;
    open(session, mcp);
    ed::McpServer server(session);
    const std::string listed = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    const auto compare = [&](const Call& call, ed::McpServer& peer) {
        JAGE_CHECK(ed::find_editor_command(call.name) != nullptr);
        JAGE_CHECK(listed.find(std::string("\"name\":\"") + call.name + "\"") != std::string::npos);
        const std::array<std::string_view, 3> help_args{"edit", "help", call.name};
        p::ProcessResult help;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, help_args, help));
        JAGE_CHECK(help.stdout_text.find(std::string("usage: jage edit ") + call.name) != std::string::npos);
        std::vector<std::string> args{"edit", call.name, "--project", cli.folder, "--scene", "world"};
        const j::Value params = parse(call.json);
        for (const auto& [key, value] : params.as_object()) {
            std::string text = j::write_line(value); text.pop_back();
            args.push_back(key + "=" + text);
        }
        const std::vector<std::string_view> views(args.begin(), args.end());
        p::ProcessResult process;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, views, process));
        const std::string reply = peer.handle(std::string(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":")") + call.name + R"(","arguments":)" + call.json + "}}");
        const j::Value response = parse(reply);
        const auto* result = response.find("result");
        const auto* content = result != nullptr ? result->find("content") : nullptr;
        JAGE_CHECK(content != nullptr && reply.find("\"isError\":false") != std::string::npos);
        if (content != nullptr && !content->as_array().empty()) {
            const auto* text = content->as_array()[0].find("text");
            JAGE_CHECK(text != nullptr && j::write(parse(process.stdout_text)) == j::write(parse(text->as_string())));
        }
        JAGE_CHECK(cli.hash() == mcp.hash());
    };
    compare({"terrain.layer.mask", R"({"index":1,"mask":"","height_blend":0.25,"depth":0.1,"level":0.3})"}, server);
    std::string left, right;
    JAGE_CHECK(p::read_text(p::join(cli.folder, "assets/layers.json"), left) && p::read_text(p::join(mcp.folder, "assets/layers.json"), right));
    JAGE_CHECK(left == right && left.find("height_blend") != std::string::npos && left.find("\"depth\"") != std::string::npos && left.find("rock-mask.png") == std::string::npos);
    for (const auto& call : kCalls) compare(call, server);
    compare({"terrain.palette", "{}"}, server);
    ed::Session fresh;
    open(fresh, mcp);
    ed::McpServer fresh_peer(fresh);
    compare({"terrain.apply", R"({"threshold":1})"}, fresh_peer);
}

JAGE_TEST(terrain_surface, in_an_open_streamed_world_a_drop_edits_the_chunk_documents_and_strokes_keep_the_active_one) {
    terrain_test::World world("editor-surface-streamed");
    entity(world);
    ed::Session session;
    open(session, world);
    std::string error;
    (void)session.begin_world_editing("world");
    ed::OpenDocument* chunk = session.load_scene("world/000_000", false, error);
    JAGE_CHECK(chunk != nullptr);
    if (chunk == nullptr) return;
    const sc::LocalId crate{1};
    session.set_active("world/000_000");
    session.select({crate}, crate);
    const auto files = sc::directory_digest(p::join(world.tile(0, 0), "objects"));
    const std::uint64_t revision = session.document("world")->revision;
    JAGE_CHECK(session.run("terrain.raise", parse(R"({"x":4,"z":4,"radius":16,"strength":2,"falloff":"constant"})")).ok);
    JAGE_CHECK(session.active()->name == "world/000_000" && session.primary() == crate && session.document("world")->revision == revision && session.document("world")->dirty);
    const auto moved = session.run("terrain.apply", parse(R"({"threshold":1})"));
    JAGE_CHECK(moved.ok && moved.value.find("objects")->as_array().size() == 1);
    const std::uint64_t before = chunk->revision;
    JAGE_CHECK(session.run("terrain.drop", parse(R"({"objects":[{"chunk":"000_000","id":"aaaaab"}]})")).ok);
    const auto height = [&] { return chunk->doc->find(crate)->components["Transform"].find("position")->as_array()[1].as_double(); };
    // the view re-bakes the chunk by its revision; the file waits for world.save
    JAGE_CHECK(height() == 12 && chunk->revision == before + 1 && chunk->dirty && sc::directory_digest(p::join(world.tile(0, 0), "objects")) == files);
    JAGE_CHECK(session.undo().ok && height() == 40 && world.read(0, 0).heights[4 * 9 + 4] == 12);
    JAGE_CHECK(session.undo().ok && world.read(0, 0).heights[4 * 9 + 4] == 10 && session.document("world")->revision == revision);
    JAGE_CHECK(session.redo().ok && session.redo().ok && height() == 12);
    JAGE_CHECK(session.save_world(nullptr, error) && world.read(0, 0).heights[4 * 9 + 4] == 12);
    session.end_world_editing();
}
