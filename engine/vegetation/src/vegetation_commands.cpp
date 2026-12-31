// The CLI twin `jage vegetation` (MCP `cli.vegetation`) and the probe vegetation/cells (manual 48).
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/scene/project.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace jage::vegetation {

namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

RenderCommand g_render_command = nullptr;

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool has_flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}
std::vector<std::string> positional(std::span<const std::string_view> args) {
    std::vector<std::string> out;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--json") continue;
        if (args[i].starts_with("--")) { ++i; continue; }
        out.emplace_back(args[i]);
    }
    return out;
}
// "a,b,..." of `n` whole numbers
bool numbers(const std::string& text, std::size_t n, std::vector<std::uint32_t>& out) {
    out.clear();
    std::size_t at = 0;
    while (at <= text.size() && out.size() < n) {
        const std::size_t comma = text.find(',', at);
        const std::string part = text.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        char* end = nullptr;
        const unsigned long v = std::strtoul(part.c_str(), &end, 10);
        if (part.empty() || *end != 0 || v > 0xFFFFFFFFul) return false;
        out.push_back(static_cast<std::uint32_t>(v));
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return out.size() == n;
}

Value report_json(const ValidateReport& r) {
    Array errors, per;
    for (const std::string& e : r.errors) errors.emplace_back(e);
    for (const std::uint64_t c : r.per_cover) per.push_back(whole(c));
    return Value(Object{{"ok", Value(r.ok())}, {"chunks", whole(r.chunks)}, {"with_cells", whole(r.with_cells)}, {"cells", whole(r.cells)}, {"covered", whole(r.covered)}, {"still", whole(r.still)},
                        {"per_cover", Value(std::move(per))}, {"errors", Value(std::move(errors))}});
}

Value table_json(const WorldCells& w) {
    const Table& t = w.table;
    return Value(Object{{"world", Value(w.name)}, {"table", Value(w.table_present)}, {"quads", whole(w.quads)}, {"classes", whole(t.source.classes.size())}, {"plants", whole(t.plants.size())},
                        {"covers", whole(t.covers.size())}, {"keys", whole(t.keys)}, {"max_places", whole(t.max_places)}, {"greatest_reach", Value(static_cast<double>(t.greatest_reach))}});
}

int cmd_vegetation(std::span<const std::string_view> args) {
    const std::string_view sub = args.empty() ? std::string_view{} : args[0];
    if (sub == "render" || sub == "bench") {
        if (g_render_command != nullptr) return g_render_command(args);
        std::printf("jage vegetation %.*s draws through the renderer, which this profile does not have\n", static_cast<int>(sub.size()), sub.data());
        return 2;
    }
    const bool json = has_flag(args, "--json");
    const std::vector<std::string> pos = positional(args);
    scene::Project project;
    std::string error;
    if (pos.size() < 2) { std::printf("name the project and the world\n"); return 2; }
    if (!project.open(pos[0], error)) { std::printf("%s\n", error.c_str()); return 2; }
    if (sub == "validate") {
        ValidateReport r;
        if (!validate_cells(project, pos[1], r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) std::printf("%s\n", core::json::write(report_json(r)).c_str());
        else {
            std::printf("vegetation %s: %u of %u chunks with cells, %llu cells (%llu growing, %llu still)\n", r.ok() ? "valid" : "invalid", r.with_cells, r.chunks, static_cast<unsigned long long>(r.cells),
                        static_cast<unsigned long long>(r.covered), static_cast<unsigned long long>(r.still));
            for (std::size_t i = 0; i < r.errors.size() && i < 20; ++i) std::printf("  %s\n", r.errors[i].c_str());
        }
        return r.ok() ? 0 : 1;
    }
    WorldCells world;
    if (!open_world(project, pos[1], world, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (sub == "info") {
        if (json) { std::printf("%s\n", core::json::write(table_json(world)).c_str()); return 0; }
        if (!world.table_present) { std::printf("world %s has no vegetation block\n", world.name.c_str()); return 0; }
        std::printf("world %s vegetation: %zu classes, %zu plants with %u keys, %zu covers of at most %u places, the greatest reach %.9g m, %u quads per chunk axis\n", world.name.c_str(), world.table.source.classes.size(),
                    world.table.plants.size(), world.table.keys, world.table.covers.size(), world.table.max_places, static_cast<double>(world.table.greatest_reach), world.quads);
        return 0;
    }
    if ((sub == "import" || sub == "set") && !platform::check_project_engine_pin(pos[0], "vegetation " + std::string(sub), error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (sub == "import") {
        if (pos.size() < 3) { std::printf("name the project, the world and the folder of raw cell grids\n"); return 2; }
        ImportReport r;
        if (!import_cells(project, pos[1], pos[2], option(args, "--ext", ""), r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) std::printf("%s\n", core::json::write(Value(Object{{"grids", whole(r.grids)}, {"absent", whole(r.absent)}, {"bytes", whole(r.bytes)}})).c_str());
        else std::printf("imported %u cell grids (%u chunks without one), %llu bytes\n", r.grids, r.absent, static_cast<unsigned long long>(r.bytes));
        return 0;
    }
    if (sub == "get" || sub == "set") {
        std::vector<std::uint32_t> chunk, rect;
        if (!numbers(option(args, "--chunk", ""), 2, chunk)) { std::printf("--chunk x,z names the grid chunk\n"); return 2; }
        if (!numbers(option(args, "--rect", "0,0,1,1"), 4, rect)) { std::printf("--rect x,z,w,h is four whole numbers\n"); return 2; }
        if (world.quads == 0 || rect[2] == 0 || rect[3] == 0 || rect[0] + rect[2] > world.quads || rect[1] + rect[3] > world.quads) { std::printf("the rect leaves the chunk's %u quads per axis\n", world.quads); return 2; }
        std::vector<std::uint32_t> cells;
        bool present = false;
        if (!read_chunk(project, world, chunk[0], chunk[1], cells, present, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (sub == "set") {
            const auto byte = [&](std::string_view name, int fallback) { const std::string v = option(args, name, ""); return v.empty() ? fallback : static_cast<int>(std::strtol(v.c_str(), nullptr, 10)); };
            const int t = byte("--type", -1), d = byte("--density", -1), g = byte("--growth", -1), b = byte("--bits", -1);
            for (const int v : {t, d, g, b}) if (v < -1 || v > 255) { std::printf("--type, --density, --growth and --bits are 0 to 255\n"); return 2; }
            for (std::uint32_t z = rect[1]; z < rect[1] + rect[3]; ++z)
                for (std::uint32_t x = rect[0]; x < rect[0] + rect[2]; ++x) {
                    Cell c = cell_of(cells[static_cast<std::size_t>(z) * world.quads + x]);
                    if (t >= 0) c.type = static_cast<std::uint8_t>(t);
                    if (d >= 0) c.density = static_cast<std::uint8_t>(d);
                    if (g >= 0) c.growth = static_cast<std::uint8_t>(g);
                    if (b >= 0) c.bits = static_cast<std::uint8_t>(b);
                    cells[static_cast<std::size_t>(z) * world.quads + x] = cell_word(c);
                }
            if (!write_chunk(project, world, chunk[0], chunk[1], cells, error)) { std::printf("%s\n", error.c_str()); return 1; }
            std::printf("set %u cells of chunk (%u, %u)\n", rect[2] * rect[3], chunk[0], chunk[1]);
            return 0;
        }
        Array rows;
        for (std::uint32_t z = rect[1]; z < rect[1] + rect[3]; ++z)
            for (std::uint32_t x = rect[0]; x < rect[0] + rect[2]; ++x) {
                const Cell c = cell_of(cells[static_cast<std::size_t>(z) * world.quads + x]);
                rows.emplace_back(Array{whole(c.type), whole(c.density), whole(c.growth), whole(c.bits)});
            }
        if (json) std::printf("%s\n", core::json::write(Value(Object{{"present", Value(present)}, {"cells", Value(std::move(rows))}})).c_str());
        else for (const Value& r : rows) std::printf("type %lld density %lld growth %lld bits %lld\n", static_cast<long long>(r.as_array()[0].as_int()), static_cast<long long>(r.as_array()[1].as_int()),
                                                      static_cast<long long>(r.as_array()[2].as_int()), static_cast<long long>(r.as_array()[3].as_int()));
        return 0;
    }
    std::printf("unknown vegetation command %.*s: validate, info, import, get, set, render or bench\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// a table of one class, two plants and two covers at the large-world game's spacing
VegetationTable probe_table() {
    VegetationTable t;
    VegetationClass k;
    k.material.id = 1;
    t.classes = {k};
    VegetationPlant a, b;
    a.mesh.id = 2;
    b.mesh.id = 3;
    b.levels = 2;
    t.plants = {a, b};
    VegetationCover c;
    c.places = 3;
    c.plants[0] = 0;
    c.shares[0] = 0.75f;
    c.plants[1] = 1;
    c.shares[1] = 0.25f;
    t.covers = {c, c};
    return t;
}

// vegetation/cells: a file reads back word for word; a bad head, size, type and bit are refused by name; the limits hold; a set cell marks its page
bool probe_cells() {
    std::string error;
    std::vector<std::uint32_t> cells(64 * 64), back;
    for (std::size_t i = 0; i < cells.size(); ++i) cells[i] = cell_word(Cell{static_cast<std::uint8_t>(i % 3), static_cast<std::uint8_t>(i * 7), static_cast<std::uint8_t>(255 - i % 200), static_cast<std::uint8_t>(i % 2)});
    std::vector<std::uint8_t> bytes = cells_bytes(64, cells);
    bool ok = check_cells(bytes, 64, 2, back, error) && back == cells;
    ok = ok && !check_cells(bytes, 32, 2, back, error) && error.find("64 quads per axis") != std::string::npos;
    ok = ok && !check_cells(bytes, 64, 1, back, error) && error.find("names cover 2") != std::string::npos;
    std::vector<std::uint32_t> bad = cells;
    bad[65] |= 1u << 27;
    ok = ok && !check_cells(cells_bytes(64, bad), 64, 2, back, error) && error.find("cell 65 (x 1, z 1) sets bit 3") != std::string::npos;
    Table table;
    VegetationTable t = probe_table();
    ok = ok && compile_table(t, 512, table, error) && table.keys == 3 && table.max_places == 3 && table.covers[0].cumulative[1] == 65535;
    t.plants[1].reach = 490;
    ok = ok && !compile_table(t, 512, table, error) && error.find("15/16") != std::string::npos;
    Resident r;
    r.configure(64, 2, 2, 2);
    std::vector<std::uint32_t> pages;
    const std::uint32_t one = cell_word(Cell{1, 255, 255, 0});
    ok = ok && r.admit(1, 1, deflate_cells(cells), error) && r.centre(1, 1, error) && r.slot_of(1, 1) >= 0;
    if (ok) r.take_dirty(static_cast<std::uint32_t>(r.slot_of(1, 1)), pages);
    ok = ok && pages.size() == 16 && r.set_cells(1, 1, CellRect{17, 33, 1, 1}, std::span(&one, 1), error);
    if (ok) r.take_dirty(static_cast<std::uint32_t>(r.slot_of(1, 1)), pages);
    ok = ok && pages.size() == 1 && pages[0] == 2 * 4 + 1;
    if (!ok) core::emit(core::Severity::Error, "vegetation", "vegetation/cells: " + error);
    return ok;
}

}  // namespace

void set_render_command(RenderCommand command) noexcept { g_render_command = command; }

}  // namespace jage::vegetation

JAGE_COMMAND("vegetation", "vegetation", "vegetation cells: validate the cover table and every chunk's cells, print the table, import raw cell grids, get and set cells of a chunk, render and bench them",
             "validate <project> <world> [--json] | info <project> <world> [--json] | import <project> <world> <folder> [--ext <suffix>] [--json] | get <project> <world> --chunk <x,z> [--rect <x,z,w,h>] [--json] | "
             "set <project> <world> --chunk <x,z> [--rect <x,z,w,h>] [--type <0..255>] [--density <0..255>] [--growth <0..255>] [--bits <0|1>] | "
             "render <project> <world> [--size <WxH>] [--frames <n>] [--eye <x,y,z>] [--target <x,y,z>] [--stage auto|cpu|gpu] [--tint surface|layer_mean] [--reach <m>] [--layers <table>] [--no-shadows] [--out <png>] [--json] | "
             "bench <project> <world> [--reach <m,...>] [--tint surface,layer_mean] [--stage auto|cpu|gpu] [--size <WxH>] [--frames <n>] [--eye <x,y,z>] [--target <x,y,z>] [--layers <table>] [--wind <m/s>] [--gustiness <0..1>] [--still] [--no-shadows] [--no-casters] [--no-prepass] [--json]",
             &jage::vegetation::cmd_vegetation, None,
             {.values = "ext chunk rect type density growth bits size frames eye target stage tint reach wind gustiness",
              .paths = "layers out",
              .flags = "json still no-shadows no-casters no-prepass"});
JAGE_TEST_SCENE_PROBE("cells", "vegetation", &jage::vegetation::probe_cells);
