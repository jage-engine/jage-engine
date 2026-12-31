#include <array>
#include <cstdio>
#include <string>

#include "edit_fixture.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace tr = jage::terrain;

namespace {
j::Value parse(std::string_view text) {
    j::Value value;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, value, error));
    return value;
}
struct Call { const char* name; const char* json; };
constexpr Call kCalls[] = {
    {"terrain.raise", R"({"x":8,"z":8,"radius":16,"strength":2,"falloff":"constant"})"},
    {"terrain.lower", R"({"x":8,"z":8,"radius":8,"strength":1,"falloff":"constant"})"},
    {"terrain.smooth", R"({"x":8,"z":8,"radius":8,"strength":0.5,"falloff":"constant"})"},
    {"terrain.flatten", R"({"x":8,"z":8,"radius":8,"strength":0.5,"height":14,"falloff":"constant"})"},
    {"terrain.ramp", R"({"x":8,"z":8,"radius":8,"strength":0.5,"height":14,"end_x":10,"end_z":8,"end_height":18,"falloff":"constant"})"},
    {"terrain.noise", R"({"x":8,"z":8,"radius":16,"strength":0.5,"seed":123,"falloff":"constant"})"},
    {"terrain.stamp", R"({"x":8,"z":8,"radius":16,"strength":0.5,"falloff":"constant","patch":{"x":8,"z":8,"width":2,"depth":1,"heights":[16,20]}})"},
    {"terrain.restore", R"({"x":8,"z":8,"radius":1,"falloff":"constant"})"},
};
void open(ed::Session& session, const terrain_test::World& world) {
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(world.folder, error));
    JAGE_CHECK(session.open_scene("world", error) != nullptr);
}
jage::core::Sha256 sculpt_hash(const terrain_test::World& world) {
    std::vector<std::uint8_t> all;
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(world.tile(x, z), tr::kSculptFile), bytes));
            all.insert(all.end(), bytes.begin(), bytes.end());
        }
    return jage::core::sha256(all);
}
}

JAGE_TEST(terrain, commands_are_single_undo_steps_and_recorded_replay_has_identical_files) {
    terrain_test::World world("editor-terrain-record"), replay("editor-terrain-replay"), cli_replay("editor-terrain-cli-replay");
    ed::Session session, second;
    open(session, world); open(second, replay);
    const auto before = world.hash();
    JAGE_CHECK(replay.hash() == before);
    const std::string log = p::join(world.folder, "terrain.jsonl");
    session.set_command_log(log);
    std::vector<jage::core::Sha256> states{before};
    const std::uint64_t revision = session.active()->revision;
    for (const Call& call : kCalls) {
        const auto edits = session.edit_count();
        const auto result = session.run(call.name, parse(call.json));
        JAGE_CHECK(result.ok && session.edit_count() == edits + 1 && session.active()->revision == revision && session.active()->dirty);
        const auto touched = session.take_terrain_edits();
        JAGE_CHECK(!touched.empty() && touched.front().x1 > touched.front().x0 && session.take_terrain_edits().empty());
        states.push_back(world.hash());
    }
    session.set_command_log({});
    const auto after = world.hash();
    std::string error;
    JAGE_CHECK(session.save_all(error) && world.hash() == after);
    std::size_t applied = 0;
    JAGE_CHECK(second.replay(log, applied, error) && applied == std::size(kCalls));
    JAGE_CHECK(second.save_all(error) && replay.hash() == after);
    const std::array<std::string_view, 7> replay_args{"edit", "replay", log, "--project", cli_replay.folder, "--scene", "world"};
    p::ProcessResult replay_result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, replay_args, replay_result));
    JAGE_CHECK(cli_replay.hash() == after);
    JAGE_CHECK(sculpt_hash(world).hex() == "d950a52a06a2c6d47f46163b039834fbee50c33da641d009343f5497ee90b93d");
    for (std::size_t i = std::size(kCalls); i > 0; --i) {
        const auto result = session.undo();
        JAGE_CHECK(result.ok && result.warning.empty() && world.hash() == states[i - 1] && !session.take_terrain_edits().empty() && session.active()->revision == revision);
    }
    for (std::size_t i = 0; i < std::size(kCalls); ++i) {
        const auto result = session.redo();
        JAGE_CHECK(result.ok && result.warning.empty() && world.hash() == states[i + 1]);
    }
    tr::ValidateReport report;
    JAGE_CHECK(tr::validate_world(world.project, "world", 1, report, error) && report.ok());
    const auto edits = session.edit_count();
    JAGE_CHECK(!session.run("terrain.raise", parse(R"({"x":8,"z":8,"radius":0})")).ok);
    JAGE_CHECK(!session.run("terrain.flatten", parse(R"({"x":8,"z":8,"radius":8})")).ok);
    JAGE_CHECK(!session.run("terrain.ramp", parse(R"({"x":8,"z":8,"radius":8,"height":10})")).ok);
    JAGE_CHECK(!session.run("terrain.noise", parse(R"({"x":8,"z":8,"radius":8,"seed":1.5})")).ok);
    JAGE_CHECK(!session.run("terrain.stamp", parse(R"({"x":8,"z":8,"radius":8,"patch":{"x":8,"z":8,"width":2,"depth":1,"heights":[3]}})")).ok);
    JAGE_CHECK(session.run("terrain.raise", parse(R"({"x":8,"z":8,"radius":8,"strength":0})")).ok);
    JAGE_CHECK(session.edit_count() == edits && world.hash() == after);
}

// A stroke's step counts the blocks it keeps before and after, so strokes reach the history's limit in bytes and the oldest go.
JAGE_TEST(terrain, a_stroke_counts_the_blocks_it_keeps_against_the_undo_limit) {
    terrain_test::World world("editor-terrain-undo-bytes");
    ed::Session session;
    open(session, world);
    const jage::scene::UndoStack& undo = *session.active()->undo;
    for (int i = 0; i < 6; ++i) {
        const std::size_t before = undo.undo_bytes();
        const std::string stroke = "{\"x\":" + std::to_string(6 + i) + ",\"z\":8,\"radius\":8,\"strength\":1,\"falloff\":\"constant\"}";
        JAGE_CHECK(session.run("terrain.raise", parse(stroke)).ok);
        std::printf("    stroke %d: %zu bytes in the step\n", i, undo.undo_bytes() - before);
        JAGE_CHECK(undo.undo_bytes() >= before + 2 * sizeof(tr::SculptBlock));
    }
    const std::size_t held = undo.undo_bytes();
    JAGE_CHECK(session.undo().ok && undo.undo_bytes() + 2 * sizeof(tr::SculptBlock) <= held && undo.redo_bytes() >= 2 * sizeof(tr::SculptBlock));
}

JAGE_TEST(terrain, every_brush_has_cli_help_and_matching_cli_and_mcp_files) {
    terrain_test::World cli("editor-terrain-cli"), mcp("editor-terrain-mcp");
    ed::Session session;
    open(session, mcp);
    ed::McpServer server(session);
    const std::string listed = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const Call& call : kCalls) {
        const ed::EditorCommand* command = ed::find_editor_command(call.name);
        JAGE_CHECK(command != nullptr && command->records && command->needs_scene && command->params.size() >= 5);
        JAGE_CHECK(listed.find(std::string("\"name\":\"") + call.name + "\"") != std::string::npos);
        p::ProcessResult help;
        const std::array<std::string_view, 3> help_args{"edit", "help", call.name};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, help_args, help));
        JAGE_CHECK(help.stdout_text.find(std::string("usage: jage edit ") + call.name) != std::string::npos);
        JAGE_CHECK(help.stdout_text.find("global samples") != std::string::npos && help.stdout_text.find("radius (number") != std::string::npos);
        if (std::string_view(call.name) != "terrain.stamp") JAGE_CHECK(help.stdout_text.find("region (object)") != std::string::npos);
        const j::Value params = parse(call.json);
        std::vector<std::string> args{"edit", call.name, "--project", cli.folder, "--scene", "world"};
        for (const auto& [key, value] : params.as_object()) {
            std::string text = j::write_line(value);
            text.pop_back();
            args.push_back(key + "=" + text);
        }
        const std::vector<std::string_view> views(args.begin(), args.end());
        p::ProcessResult result;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, views, result));
        const std::string reply = server.handle(std::string(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":")") + call.name + R"(","arguments":)" + call.json + "}}");
        const j::Value response = parse(reply);
        const j::Value* content = response.find("result") != nullptr ? response.find("result")->find("content") : nullptr;
        JAGE_CHECK(content != nullptr && reply.find("\"isError\":false") != std::string::npos);
        if (content != nullptr && !content->as_array().empty()) {
            const auto cli_value = parse(result.stdout_text);
            const auto mcp_value = parse(content->as_array()[0].find("text")->as_string());
            JAGE_CHECK(j::write(cli_value) == j::write(mcp_value));
        }
        JAGE_CHECK(cli.hash() == mcp.hash());
    }
    JAGE_CHECK(sculpt_hash(cli).hex() == "d950a52a06a2c6d47f46163b039834fbee50c33da641d009343f5497ee90b93d");
    const std::array<std::string_view, 5> invalid{"edit", "terrain.raise", "--project", cli.folder, "--scene"};
    p::ProcessResult refused;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, invalid, refused, 2));  // --scene without its value
}

JAGE_TEST(terrain, region_and_flatten_plane_commands_match_across_cli_mcp_and_replay) {
    terrain_test::World cli("editor-terrain-region-cli", 17), mcp("editor-terrain-region-mcp", 17), replay("editor-terrain-region-replay", 17);
    const std::array<Call, 7> calls{{
        {"terrain.raise", R"({"region":{"outline":[[6,6],[26,6],[26,26],[6,26]],"holes":[[[12,12],[20,12],[20,20],[12,20]]],"falloff_in":4,"falloff_out":4},"strength":4,"falloff":"smooth"})"},
        {"terrain.flatten", R"({"region":{"outline":[[6,6],[26,6],[26,26],[6,26]],"holes":[[[12,12],[20,12],[20,20],[12,20]]],"falloff_in":4,"falloff_out":4},"height":12,"mode":"cut","strength":1,"falloff":"smooth"})"},
        {"terrain.flatten", R"({"region":{"outline":[[6,6],[26,6],[26,26],[6,26]],"holes":[[[12,12],[20,12],[20,20],[12,20]]],"falloff_in":4,"falloff_out":4},"plane":{"x":16,"z":16,"height":13,"slope_x":0.05,"slope_z":-0.05},"mode":"fill","strength":0.5,"falloff":"linear"})"},
        {"terrain.lower", R"({"region":{"outline":[[8,8],[24,8],[24,24],[8,24]]},"strength":0.5,"falloff":"constant"})"},
        {"terrain.smooth", R"({"region":{"outline":[[8,8],[24,8],[24,24],[8,24]]},"strength":0.5,"falloff":"smooth"})"},
        {"terrain.ramp", R"({"x":8,"z":8,"height":11,"end_x":24,"end_z":24,"end_height":15,"region":{"outline":[[8,8],[24,8],[24,24],[8,24]],"falloff_in":4},"strength":0.5,"falloff":"linear"})"},
        {"terrain.noise", R"({"region":{"outline":[[8,8],[24,8],[24,24],[8,24]]},"strength":0.25,"seed":7,"falloff":"constant"})"},
    }};
    ed::Session session;
    open(session, mcp);
    const auto before = mcp.hash();
    const std::string log = p::join(mcp.folder, "region.jsonl");
    session.set_command_log(log);
    ed::McpServer server(session);
    std::vector<jage::core::Sha256> states{before};
    for (const Call& call : calls) {
        const auto edits = session.edit_count();
        const j::Value params = parse(call.json);
        std::vector<std::string> args{"edit", call.name, "--project", cli.folder, "--scene", "world"};
        for (const auto& [key, value] : params.as_object()) {
            std::string text = j::write_line(value);
            text.pop_back();
            args.push_back(key + "=" + text);
        }
        const std::vector<std::string_view> views(args.begin(), args.end());
        p::ProcessResult result;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, views, result));
        const std::string reply = server.handle(std::string(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":")") + call.name + R"(","arguments":)" + call.json + "}}");
        JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos);
        JAGE_CHECK(session.edit_count() == edits + 1);
        JAGE_CHECK(cli.hash() == mcp.hash());
        states.push_back(mcp.hash());
    }
    session.set_command_log({});
    const auto after = mcp.hash();
    const std::array<std::string_view, 7> replay_args{"edit", "replay", log, "--project", replay.folder, "--scene", "world"};
    p::ProcessResult replay_result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, replay_args, replay_result));
    JAGE_CHECK(replay.hash() == after);
    for (std::size_t i = calls.size(); i > 0; --i) {
        const auto u = session.undo();
        JAGE_CHECK(u.ok && u.warning.empty() && mcp.hash() == states[i - 1]);
    }
    for (std::size_t i = 0; i < calls.size(); ++i) {
        const auto r = session.redo();
        JAGE_CHECK(r.ok && r.warning.empty() && mcp.hash() == states[i + 1]);
    }
    tr::ValidateReport report;
    std::string error;
    JAGE_CHECK(tr::validate_world(mcp.project, "world", 1, report, error) && report.ok());
    // refusals: mutually exclusive params, bad mode, bad polygon, unknown key, paint/hole with region
    JAGE_CHECK(!session.run("terrain.flatten", parse(R"({"x":16,"z":16,"radius":8,"height":12,"plane":{"x":16,"z":16,"height":12,"slope_x":0,"slope_z":0}})")).ok);
    JAGE_CHECK(!session.run("terrain.flatten", parse(R"({"x":16,"z":16,"radius":8})")).ok);
    JAGE_CHECK(!session.run("terrain.flatten", parse(R"({"x":16,"z":16,"radius":8,"height":12,"mode":"clip"})")).ok);
    JAGE_CHECK(!session.run("terrain.raise", parse(R"({"x":16,"z":16,"radius":8,"region":{"outline":[[6,6],[26,6],[26,26]]}})")).ok);
    JAGE_CHECK(!session.run("terrain.ramp", parse(R"({"x":8,"z":8,"height":10,"end_x":20,"end_z":20,"end_height":15,"radius":8,"region":{"outline":[[6,6],[26,6],[26,26]]}})")).ok);
    JAGE_CHECK(!session.run("terrain.stamp", parse(R"({"x":16,"z":16,"radius":8,"region":{"outline":[[6,6],[26,6],[26,26]]},"patch":{"x":16,"z":16,"width":1,"depth":1,"heights":[12]}})")).ok);
    JAGE_CHECK(!session.run("terrain.paint", parse(R"({"region":{"outline":[[6,6],[26,6],[26,26]]},"layer":0})")).ok);
    JAGE_CHECK(!session.run("terrain.hole", parse(R"({"region":{"outline":[[6,6],[26,6],[26,26]]}})")).ok);
    const auto crossed = session.run("terrain.raise", parse(R"({"region":{"outline":[[6,6],[26,6],[6,26],[26,26]]}})"));
    JAGE_CHECK(!crossed.ok && crossed.error.find("edges 1 and 3") != std::string::npos);
    JAGE_CHECK(!session.run("terrain.raise", parse(R"({"region":{"outline":[[6,6],[26,6],[26,26]],"extra":1}})")).ok);
    JAGE_CHECK(!session.run("terrain.raise", parse(R"({"x":16,"z":16,"radius":8,"mode":"cut"})")).ok);
    JAGE_CHECK(!session.run("terrain.flatten", parse(R"({"x":16,"z":16,"radius":8,"plane":{"x":16,"z":16,"height":12,"slope_x":0,"slope_z":0,"bad":1}})")).ok);
}
