// The vegetation cells' editor commands (manual 48, "Editor"); the CLI (jage edit) and MCP reach each by its name.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "cells_view.hpp"
#include "jage/assets/level_meshes.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/vegetation/render.hpp"
#include "streamed_world.hpp"
#include "terrain_panel.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
namespace vg = vegetation;

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

// The world a command names, else the scene view's streamed world: from its open document, or read with the rest of the work on any thread.
struct AskedWorld {
    std::string name;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::optional<vg::WorldCells> held;

    // `own` is the caller's project, opened here.
    [[nodiscard]] bool read(scene::Project& own, vg::WorldCells& out, std::string& error) const {
        if (!own.open(root, error)) return false;
        if (held) out = *held;
        else if (!vg::open_world(own, name, out, error)) return false;
        if (!out.table_present) { error = "world " + name + " names no vegetation table"; return false; }
        return true;
    }
};
bool world_of(Session& s, const CommandArgs& a, AskedWorld& out, std::string& error) {
    out.name = a.str("world");
    if (out.name.empty() && s.project() != nullptr) {
        SceneView& v = scene_view(s);
        if (v.streamed() != nullptr) out.name = v.streamed()->name;
    }
    if (out.name.empty()) { error = "name the world (no streamed world is open)"; return false; }
    out.root = s.project()->resolved_root();
    const OpenDocument* const d = s.document(out.name);
    if (d == nullptr || d->doc->kind() != scene::DocumentKind::World) return true;
    vg::WorldCells w;
    if (!vg::open_world(*s.project(), out.name, *d->doc, w, error)) return false;
    if (!w.table_present) { error = "world " + out.name + " names no vegetation table"; return false; }
    out.held = std::move(w);
    return true;
}

// the cells the scene view draws, null when it draws none
vg::VegetationRenderer* drawn(Session& s) {
    SceneView& v = scene_view(s);
    return v.streamed() != nullptr && v.streamed()->cells != nullptr ? v.streamed()->cells->cells.get() : nullptr;
}

bool numbers(const Value* v, std::size_t n, std::vector<std::int64_t>& out) {
    out.clear();
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != n) return false;
    for (const Value& e : v->as_array()) {
        if (!e.is_number() || e.as_double() != static_cast<double>(static_cast<std::int64_t>(e.as_double()))) return false;
        out.push_back(static_cast<std::int64_t>(e.as_double()));
    }
    return true;
}

// One chunk's part of a rect: the chunk, the rect in its quads, the rect's offset in the world rect
struct Part { std::uint32_t cx = 0, cz = 0; vg::CellRect rect; std::uint32_t ox = 0, oz = 0; };
// `chunk` [x, z] with `rect` [x, z, w, h] in its quads, or `world_rect` [x, z, w, h] in the world's quads from the grid's origin
bool parts_of(const CommandArgs& a, const vg::WorldCells& w, std::vector<Part>& parts, std::uint32_t& width, std::uint32_t& height, std::string& error) {
    parts.clear();
    std::vector<std::int64_t> c, r;
    const std::int64_t q = w.quads, wx = static_cast<std::int64_t>(w.count_x) * q, wz = static_cast<std::int64_t>(w.count_z) * q;
    std::int64_t x0 = 0, z0 = 0, ww = 0, hh = 0;
    if (a.get("world_rect") != nullptr) {
        if (!numbers(a.get("world_rect"), 4, r)) { error = "world_rect is [x, z, width, height] in whole quads"; return false; }
        x0 = r[0]; z0 = r[1]; ww = r[2]; hh = r[3];
    } else {
        if (!numbers(a.get("chunk"), 2, c)) { error = "chunk is [x, z] of the grid, or give world_rect"; return false; }
        if (a.get("rect") != nullptr && !numbers(a.get("rect"), 4, r)) { error = "rect is [x, z, width, height] in the chunk's quads"; return false; }
        if (r.empty()) r = {0, 0, q, q};
        if (c[0] < 0 || c[1] < 0 || c[0] >= w.count_x || c[1] >= w.count_z) { error = "chunk (" + std::to_string(c[0]) + ", " + std::to_string(c[1]) + ") is outside the grid"; return false; }
        if (r[0] < 0 || r[1] < 0 || r[2] <= 0 || r[3] <= 0 || r[0] + r[2] > q || r[1] + r[3] > q) { error = "the rect leaves the chunk's " + std::to_string(q) + " quads per axis"; return false; }
        x0 = c[0] * q + r[0]; z0 = c[1] * q + r[1]; ww = r[2]; hh = r[3];
    }
    if (x0 < 0 || z0 < 0 || ww <= 0 || hh <= 0 || x0 + ww > wx || z0 + hh > wz) { error = "the rect leaves the world's " + std::to_string(wx) + " x " + std::to_string(wz) + " quads"; return false; }
    if (ww * hh > (std::int64_t{1} << 24)) { error = "a rect holds at most 16777216 cells"; return false; }
    width = static_cast<std::uint32_t>(ww);
    height = static_cast<std::uint32_t>(hh);
    for (std::int64_t cz = z0 / q; cz <= (z0 + hh - 1) / q; ++cz)
        for (std::int64_t cx = x0 / q; cx <= (x0 + ww - 1) / q; ++cx) {
            const std::int64_t lx = std::max(x0, cx * q), lz = std::max(z0, cz * q), hx = std::min(x0 + ww, (cx + 1) * q), hz = std::min(z0 + hh, (cz + 1) * q);
            Part p;
            p.cx = static_cast<std::uint32_t>(cx); p.cz = static_cast<std::uint32_t>(cz);
            p.rect = vg::CellRect{static_cast<std::uint32_t>(lx - cx * q), static_cast<std::uint32_t>(lz - cz * q), static_cast<std::uint32_t>(hx - lx), static_cast<std::uint32_t>(hz - lz)};
            p.ox = static_cast<std::uint32_t>(lx - x0); p.oz = static_cast<std::uint32_t>(lz - z0);
            parts.push_back(p);
        }
    return true;
}

// The rects of cells a set changes: read, changed and packed on any thread.
struct CellsEdit {
    struct File {
        std::int32_t x = 0, z = 0;
        std::string path, bytes;
        std::optional<core::ContentHash> read_as;
        vg::CellRect rect;
        std::vector<std::uint32_t> cells;  // of the rect
    };
    AskedWorld world;
    Value params;
    std::array<int, 4> set{-1, -1, -1, -1};  // type, density, growth, bits; -1 stays
    std::vector<File> files;
    std::uint64_t cells = 0, changed = 0;
    std::string error;

    void run() {
        scene::Project own;
        vg::WorldCells w;
        std::vector<Part> parts;
        std::uint32_t width = 0, height = 0;
        if (!world.read(own, w, error) || !parts_of(CommandArgs{params}, w, parts, width, height, error)) return;
        const auto covers = static_cast<std::uint32_t>(w.table.covers.size());
        if (set[0] > static_cast<int>(covers)) { error = "type " + std::to_string(set[0]) + " names no cover: the table has " + std::to_string(covers); return; }
        cells = static_cast<std::uint64_t>(width) * height;
        for (const Part& p : parts) {
            File f;
            f.x = static_cast<std::int32_t>(p.cx);
            f.z = static_cast<std::int32_t>(p.cz);
            f.rect = p.rect;
            const std::string chunk = w.name + "/" + w.grid.key_of(p.cx, p.cz);
            std::string full;
            if (!own.scene_path(chunk, vg::kCellsFile, full, error) || !own.scene_relative(chunk, f.path, error)) return;
            f.path += "/" + std::string(vg::kCellsFile);
            std::vector<std::uint8_t> before;
            if (platform::read_file(full, before)) f.read_as = core::content_hash(std::span<const std::uint8_t>(before));
            std::vector<std::uint32_t> all;
            bool present = false;
            if (!vg::read_chunk(own, w, p.cx, p.cz, all, present, error)) return;
            f.cells.reserve(static_cast<std::size_t>(p.rect.w) * p.rect.h);
            for (std::uint32_t z = p.rect.z; z < p.rect.z + p.rect.h; ++z)
                for (std::uint32_t x = p.rect.x; x < p.rect.x + p.rect.w; ++x) {
                    std::uint32_t& word = all[static_cast<std::size_t>(z) * w.quads + x];
                    vg::Cell c = vg::cell_of(word);
                    if (set[0] >= 0) c.type = static_cast<std::uint8_t>(set[0]);
                    if (set[1] >= 0) c.density = static_cast<std::uint8_t>(set[1]);
                    if (set[2] >= 0) c.growth = static_cast<std::uint8_t>(set[2]);
                    if (set[3] >= 0) c.bits = static_cast<std::uint8_t>(set[3]);
                    changed += vg::cell_word(c) != word ? 1u : 0u;
                    word = vg::cell_word(c);
                    f.cells.push_back(word);
                }
            if (!vg::check_cell_words(all, w.quads, covers, error)) return;
            const std::vector<std::uint8_t> packed = vg::cells_bytes(w.quads, all);
            f.bytes.assign(packed.begin(), packed.end());
            files.push_back(std::move(f));
        }
    }
};

// The cells the scene view draws follow the files: the set's rects at once, what an undo or a redo puts back read from its files.
class CellsShown final : public FileParticipant {
public:
    CellsShown(Session& s, std::shared_ptr<const CellsEdit> edit) : s_(s), edit_(std::move(edit)) {}
    std::optional<FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool, OnChange, std::string&) override {
        SceneView& v = scene_view(s_);
        vg::VegetationRenderer* const live = drawn(s_);
        if (live != nullptr && v.streamed()->name == edit_->world.name) for (const CellsEdit::File& f : edit_->files) {
            std::string why;
            if (first_ && live->resident().streamed(f.x, f.z) && live->set_cells(f.x, f.z, f.rect, f.cells, why)) continue;
            v.streamed()->cells->reload(f.x, f.z);
        }
        first_ = false;
        v.redraw();
        return true;
    }

private:
    Session& s_;
    std::shared_ptr<const CellsEdit> edit_;
    bool first_ = true;
};

CommandResult vegetation_set(Session& s, const CommandArgs& a) {
    const auto edit = std::make_shared<CellsEdit>();
    std::string error;
    if (!world_of(s, a, edit->world, error)) return CommandResult::fail(error);
    if (error = s.read_only_reason(edit->world.name); !error.empty()) return CommandResult::fail(error);
    const char* names[4] = {"type", "density", "growth", "bits"};
    for (std::size_t i = 0; i < 4; ++i) {
        const Value* v = a.get(names[i]);
        if (v == nullptr) continue;
        if (!v->is_number() || v->as_double() < 0 || v->as_double() > 255 || v->as_double() != static_cast<double>(static_cast<int>(v->as_double()))) return CommandResult::fail(std::string(names[i]) + " is a whole number from 0 to 255");
        edit->set[i] = static_cast<int>(v->as_double());
    }
    if (std::ranges::all_of(edit->set, [](int v) { return v < 0; })) return CommandResult::fail("give type, density, growth or bits");
    if (edit->set[3] > 1) return CommandResult::fail("bits sets a bit past bit 0 (still)");
    edit->params = a.params;
    return looked_first(s, "vegetation.set", a, "Set the vegetation cells of " + edit->world.name, [edit] { edit->run(); }, [edit, a](Session& to) {
        if (!edit->error.empty()) return CommandResult::fail(edit->error);
        FilePlan plan("Set the vegetation cells of " + edit->world.name);
        for (CellsEdit::File& f : edit->files) plan.write(f.path, std::move(f.bytes), f.read_as);
        plan.with(std::make_shared<CellsShown>(to, edit));
        return files_first(to, "vegetation.set", a, std::move(plan), [edit](Session& in, const scene::Result& r) {
            if (!r.ok) return CommandResult::fail(r.reason);
            const bool shown = drawn(in) != nullptr && scene_view(in).streamed()->name == edit->world.name;
            return CommandResult::success(Value(Object{{"world", Value(edit->world.name)}, {"cells", whole(edit->cells)}, {"changed", whole(edit->changed)}, {"chunks", whole(edit->files.size())}, {"drawn", Value(shown)}}));
        });
    });
}

CommandResult vegetation_get(Session& s, const CommandArgs& a) {
    AskedWorld asked;
    std::string error;
    if (!world_of(s, a, asked, error)) return CommandResult::fail(error);
    return answer_beside(s, a, "Read the vegetation cells of " + asked.name, [asked = std::move(asked), params = a.params] {
        scene::Project own;
        vg::WorldCells w;
        std::string why;
        std::vector<Part> parts;
        std::uint32_t width = 0, height = 0;
        if (!asked.read(own, w, why) || !parts_of(CommandArgs{params}, w, parts, width, height, why)) return CommandResult::fail(why);
        std::vector<std::uint32_t> all(static_cast<std::size_t>(width) * height, 0);
        for (const Part& p : parts) {
            std::vector<std::uint32_t> cells;
            bool present = false;
            if (!vg::read_chunk(own, w, p.cx, p.cz, cells, present, why)) return CommandResult::fail(why);
            for (std::uint32_t z = 0; z < p.rect.h; ++z)
                for (std::uint32_t x = 0; x < p.rect.w; ++x) all[static_cast<std::size_t>(p.oz + z) * width + p.ox + x] = cells[static_cast<std::size_t>(p.rect.z + z) * w.quads + p.rect.x + x];
        }
        Array rows;
        for (const std::uint32_t word : all) {
            const vg::Cell c = vg::cell_of(word);
            rows.emplace_back(Array{whole(c.type), whole(c.density), whole(c.growth), whole(c.bits)});
        }
        return CommandResult::success(Value(Object{{"world", Value(w.name)}, {"width", whole(width)}, {"height", whole(height)}, {"cells", Value(std::move(rows))}}));
    });
}

Value stats_json(const vg::RenderStats& v) {
    return Value(Object{{"stage", Value(v.gpu ? "gpu" : "cpu")}, {"slots", whole(v.slots)}, {"grown_slots", whole(v.grown_slots)}, {"blocks", whole(v.blocks)}, {"caster_blocks", whole(v.caster_blocks)},
                        {"instances", whole(v.instances)}, {"casters", whole(v.casters)}, {"draws", whole(v.draws)}, {"caster_draws", whole(v.caster_draws)}, {"grown_blocks", whole(v.grown_blocks)},
                        {"waiting_blocks", whole(v.waiting_blocks)}, {"pages_uploaded", whole(v.pages_uploaded)}, {"bytes_uploaded", whole(v.bytes_uploaded)}});
}

// `answer` of the world's table: at once from its open document, else after its files were read beside the frames.
CommandResult with_table(Session& s, std::string_view command, const CommandArgs& a, std::function<CommandResult(Session&, vg::WorldCells&)> answer) {
    struct Read { AskedWorld asked; vg::WorldCells world; std::string error; };
    const auto r = std::make_shared<Read>();
    if (!world_of(s, a, r->asked, r->error)) return CommandResult::fail(r->error);
    if (r->asked.held) return answer(s, *r->asked.held);
    return looked_first(s, command, a, "Read the world " + r->asked.name, [r] { scene::Project own; (void)r->asked.read(own, r->world, r->error); },
                        [r, answer = std::move(answer)](Session& to) { return r->error.empty() ? answer(to, r->world) : CommandResult::fail(r->error); });
}

CommandResult info_of(Session& s, const vg::WorldCells& w) {
    const vg::Table& t = w.table;
    Object o{{"world", Value(w.name)}, {"quads", whole(w.quads)}, {"classes", whole(t.source.classes.size())}, {"plants", whole(t.plants.size())}, {"covers", whole(t.covers.size())},
             {"keys", whole(t.keys)}, {"max_places", whole(t.max_places)}, {"greatest_reach", Value(static_cast<double>(t.greatest_reach))}};
    const vg::VegetationRenderer* live = drawn(s);
    if (live != nullptr && scene_view(s).streamed()->name == w.name) {
        o.emplace_back("drawn", stats_json(live->stats()));
        // a class whose levels lie on more than one geometry page draws one count command a page
        Array pages;
        for (std::size_t c = 0; c < live->bake().classes.size(); ++c) {
            std::vector<std::uint32_t> seen;
            for (const vg::KeyBake& k : live->bake().keys) if (k.class_row == c && std::find(seen.begin(), seen.end(), k.page) == seen.end()) seen.push_back(k.page);
            pages.push_back(whole(seen.size()));
        }
        o.emplace_back("class_pages", Value(std::move(pages)));
        Array suppressed;
        for (const SuppressedRow& r : suppressed_cells(s))
            suppressed.push_back(Value(Object{{"chunk", Value(r.chunk)}, {"cover", whole(r.type)}, {"layer", whole(r.layer)}, {"name", Value(r.layer_name)}, {"cells", whole(r.cells)}}));
        o.emplace_back("suppressed", Value(std::move(suppressed)));
    }
    return CommandResult::success(Value(std::move(o)));
}

CommandResult vegetation_info(Session& s, const CommandArgs& a) { return with_table(s, "vegetation.info", a, [](Session& to, vg::WorldCells& w) { return info_of(to, w); }); }

// One field of the table's JSON by its inspector path ("plants.3.reach"), the path's lists and objects already there
bool set_path(Value& root, std::string_view path, const Value& value, std::string& error) {
    Value* node = &root;
    for (std::size_t start = 0; start <= path.size();) {
        std::size_t dot = path.find('.', start);
        if (dot == std::string_view::npos) dot = path.size();
        const std::string key(path.substr(start, dot - start));
        const bool last = dot == path.size();
        Value* next = nullptr;
        if (node->type() == core::json::Type::Array) {
            char* end = nullptr;
            const unsigned long i = std::strtoul(key.c_str(), &end, 10);
            if (key.empty() || *end != 0 || i >= node->as_array().size()) { error = "no entry " + key + " in the table's list at " + std::string(path.substr(0, start)); return false; }
            next = &node->as_array()[i];
        } else if (node->type() == core::json::Type::Object) {
            next = node->find(key);
            if (next == nullptr) { error = "the table has no field " + key + " at " + std::string(path); return false; }
        } else {
            error = "the table's " + std::string(path.substr(0, start)) + " holds no fields";
            return false;
        }
        if (last) {
            *next = value;
            if (key == "mesh" && path.find(".own_levels.") != std::string_view::npos && value.type() == core::json::Type::String &&
                (value.as_string().empty() || value.as_string() == "0000000000000000")) *node = Value(Object{});
            return true;
        }
        node = next;
        start = dot + 1;
    }
    error = "an empty field path";
    return false;
}

class VegetationTableParticipant final : public FileParticipant {
public:
    Session* session = nullptr;
    std::string world;
    std::optional<FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool, OnChange, std::string&) override {
        SceneView& v = scene_view(*session);
        StreamedWorld* sw = v.streamed();
        if (sw != nullptr && sw->name == world) { sw->open_cells(); v.redraw(); }
        return true;
    }
};

// The world's table with `change` made, checked and written as one undo step; `w` holds it afterwards
bool write_table(Session& s, vg::WorldCells& w, const char* title, const std::function<bool(vg::VegetationTable&, std::string&)>& change, std::string& error) {
    std::string rel, prev;
    std::optional<core::ContentHash> read_as;
    if (s.resolved_root() == nullptr || !s.resolved_root()->relative_of(w.table_file, rel, error) || !read_guarded_file(s, rel, prev, read_as, error) || !read_as.has_value()) {
        if (error.empty()) error = "cannot read " + w.table_file;
        return false;
    }
    vg::VegetationTable edited = w.table.source;
    vg::Table compiled;
    if (!change(edited, error) || !vg::compile_table(edited, w.grid.cell, compiled, error)) return false;
    if (error = s.read_only_reason(w.name); !error.empty()) return false;
    const std::string text = core::json::write(vg::table_to_json(edited)) + "\n";
    auto participant = std::make_shared<VegetationTableParticipant>();
    participant->session = &s;
    participant->world = w.name;
    FilePlan plan(title);
    plan.write(rel, text, read_as);
    plan.with(std::move(participant));
    FileResult files;
    const scene::Result r = s.apply_files(plan, files);
    if (!r.ok) { error = files.problems.empty() ? r.reason : files.text(); return false; }
    w.table = std::move(compiled);
    return true;
}

CommandResult table_of(Session& s, const CommandArgs& a, vg::WorldCells& w) {
    std::string error;
    if (const std::string field = a.str("field"); !field.empty()) {
        const Value* value = a.get("value");
        if (value == nullptr) return CommandResult::fail("vegetation.table with a field needs its value");
        const auto change = [&](vg::VegetationTable& table, std::string& why) {
            Value json = vg::table_to_json(table, true);
            if (!set_path(json, field, *value, why)) return false;
            // a row given without its lean is a new plant and upright; only a file's is an old one
            if (Value* plants = json.find("plants"); plants != nullptr && plants->type() == core::json::Type::Array)
                for (Value& p : plants->as_array()) if (p.type() == core::json::Type::Object && p.find("lean") == nullptr) p.set("lean", Value(0.0));
            vg::VegetationTable edited;
            if (!vg::table_from_json(json, edited, why)) return false;
            table = std::move(edited);
            return true;
        };
        if (!write_table(s, w, "Edit Vegetation Table", change, error)) return CommandResult::fail(field + ": " + error);
    }
    Array keys;
    for (std::size_t p = 0; p < w.table.plants.size(); ++p) keys.push_back(Value(Object{{"plant", whole(p)}, {"first_key", whole(w.table.plants[p].first_key)}, {"levels", whole(w.table.plants[p].levels)}}));
    return CommandResult::success(Value(Object{{"world", Value(w.name)}, {"table", vg::table_to_json(w.table.source)}, {"keys", Value(std::move(keys))}, {"max_places", whole(w.table.max_places)}}));
}
CommandResult vegetation_table(Session& s, const CommandArgs& a) { return with_table(s, "vegetation.table", a, [a](Session& to, vg::WorldCells& w) { return table_of(to, a, w); }); }

// The meshes `model` names as levels: a mesh's id, or a path below assets/ with the set's `name` where the model holds several
bool levels_named(Session& s, const std::string& model, const std::string& name, assets::LevelMeshes& out, std::string& error) {
    const auto hold = s.asset_lock();
    assets::Database* db = s.assets();
    if (db == nullptr) { error = "the project's asset database did not open"; return false; }
    if (model.size() == 16 && model.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
        out = assets::level_meshes_of(*db, assets::AssetId::parse(model));
    } else {
        const auto record = db->find_path(model);
        if (record == nullptr) { error = "no asset at " + model + " (a path relative to assets/, or a mesh's id)"; return false; }
        std::vector<assets::LevelMeshes> sets = assets::level_meshes(*record);
        if (sets.empty()) sets.push_back(assets::level_meshes_of(*db, record->id));
        const auto it = std::find_if(sets.begin(), sets.end(), [&](const assets::LevelMeshes& l) { return !l.meshes.empty() && (name.empty() || l.name == name); });
        if (it != sets.end()) out = *it;
        if (name.empty() && sets.size() > 1) { error = model + " holds several plants, give name: " + assets::level_meshes_text(*record); return false; }
    }
    if (out.meshes.empty() || (!name.empty() && out.name != name)) { error = model + " has no meshes named " + (name.empty() ? "<name>" : name) + "_LOD0, " + (name.empty() ? "<name>" : name) + "_LOD1 and on"; return false; }
    return true;
}

// `from` and `share`: a number for each level after the first
bool level_numbers(const CommandArgs& a, const char* key, std::uint32_t levels, std::vector<float>& out, std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr) return true;
    if (v->type() != core::json::Type::Array || v->as_array().size() + 1 != levels || !std::ranges::all_of(v->as_array(), [](const Value& e) { return e.is_number(); })) {
        error = std::string(key) + " is a list of " + std::to_string(levels - 1) + " numbers, one for each level after the first";
        return false;
    }
    for (const Value& e : v->as_array()) {
        const double n = e.as_double();
        if (!std::isfinite(n) || n < 0 || n > static_cast<double>(std::numeric_limits<float>::max())) { error = std::string(key) + " needs non-negative finite numbers"; return false; }
        if (std::string_view(key) == "share" && (n < 1 || n > 256 || std::floor(n) != n)) { error = "share is one of N, a whole number from 1 to 256"; return false; }
        out.push_back(static_cast<float>(n));
    }
    return true;
}

CommandResult levels_of(Session& s, const CommandArgs& a, vg::WorldCells& w) {
    std::string error;
    const Value* at = a.get("plant");
    if (at == nullptr || !at->is_number() || !std::isfinite(at->as_double()) || at->as_double() < 0 || at->as_double() >= static_cast<double>(w.table.plants.size()) || at->as_double() != std::floor(at->as_double()))
        return CommandResult::fail("plant is a row of the table's " + std::to_string(w.table.plants.size()) + " plants, from 0");
    const auto p = static_cast<std::size_t>(at->as_double());
    const std::string model = a.str("model");
    if (!model.empty() || a.get("from") != nullptr || a.get("share") != nullptr) {
        const auto change = [&](vg::VegetationTable& table, std::string& why) {
            vg::VegetationPlant& row = table.plants[p];
            std::uint32_t levels = 1;
            while (levels < vg::kMaxLevels && !row.own_levels[levels - 1].empty()) ++levels;
            if (!model.empty()) {
                assets::LevelMeshes set;
                if (!levels_named(s, model, a.str("name"), set, why)) return false;
                if (set.meshes.size() > vg::kMaxLevels) { why = set.name + " has " + std::to_string(set.meshes.size()) + " levels, a plant takes " + std::to_string(vg::kMaxLevels); return false; }
                levels = static_cast<std::uint32_t>(set.meshes.size());
                row.mesh.id = set.meshes[0].value;
                for (std::uint32_t l = 1; l < vg::kMaxLevels; ++l) row.own_levels[l - 1] = l < levels ? vg::VegetationPlantLevel{.mesh = {set.meshes[l].value}} : vg::VegetationPlantLevel{};
            }
            if (levels == 1) { why = "the plant has no levels of its own: give model"; return false; }
            std::vector<float> from, share;
            if (!level_numbers(a, "from", levels, from, why) || !level_numbers(a, "share", levels, share, why)) return false;
            for (std::size_t l = 0; l < from.size(); ++l) row.own_levels[l].from = from[l];
            for (std::size_t l = 0; l < share.size(); ++l) row.own_levels[l].share = static_cast<std::uint16_t>(share[l]);
            return true;
        };
        if (!write_table(s, w, "Set a Plant's Levels", change, error)) return CommandResult::fail(error);
    }
    const vg::VegetationPlant& row = w.table.source.plants[p];
    const vg::CompiledPlant& compiled = w.table.plants[p];
    const vg::VegetationRenderer* live = scene_view(s).streamed() != nullptr && scene_view(s).streamed()->name == w.name ? drawn(s) : nullptr;
    const std::vector<vg::DrawnLevel> now = live != nullptr ? live->levels(p) : std::vector<vg::DrawnLevel>{};
    Array levels;
    for (std::uint32_t l = 0; l < compiled.levels; ++l) {
        const vg::KeyMesh key = w.table.key_meshes[compiled.first_key + l];
        Object o{{"mesh", Value(assets::AssetId{key.mesh}.str())}, {"step", whole(key.level)}, {"from", Value(l > 0 && compiled.own ? static_cast<double>(row.own_levels[l - 1].from) : 0.0)},
                 {"share", whole(l > 0 && compiled.own ? row.own_levels[l - 1].share : 1u)}};
        // of the frame before a change; the next one draws the new levels
        if (l < now.size() && now[l].mesh == key.mesh) {
            o.emplace_back("triangles", whole(now[l].triangles));
            o.emplace_back("drawn_from", Value(static_cast<double>(now[l].from)));
            o.emplace_back("places", whole(now[l].places));
        } else if (key.level == 0 && s.assets()) {
            const auto count = assets::mesh_triangles(*s.assets(), assets::AssetId{key.mesh});
            if (count) o.emplace_back("triangles", whole(count));
        }
        levels.push_back(Value(std::move(o)));
    }
    return CommandResult::success(Value(Object{{"world", Value(w.name)}, {"plant", whole(p)}, {"name", Value(std::string(schema::intern_text(row.name)))}, {"own", Value(compiled.own)}, {"levels", Value(std::move(levels))}}));
}
CommandResult vegetation_levels(Session& s, const CommandArgs& a) { return with_table(s, "vegetation.levels", a, [a](Session& to, vg::WorldCells& w) { return levels_of(to, a, w); }); }

CommandResult viewport_vegetation(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    int cells = v.vegetation_cells_pinned() ? (v.vegetation_cells() ? 1 : 0) : -1;
    if (const std::string text = a.str("cells"); !text.empty()) {
        if (text == "project") cells = -1;
        else if (text == "on") cells = 1;
        else if (text == "off") cells = 0;
        else return CommandResult::fail("cells is on, off or project");
    }
    int stage = v.vegetation_stage_pinned() ? static_cast<int>(v.vegetation_stage()) : -1;
    if (const std::string text = a.str("stage"); !text.empty()) {
        if (text == "project") stage = -1;
        else if (text == "auto") stage = static_cast<int>(renderer::VegetationStage::Auto);
        else if (text == "cpu") stage = static_cast<int>(renderer::VegetationStage::Cpu);
        else if (text == "gpu") stage = static_cast<int>(renderer::VegetationStage::Gpu);
        else return CommandResult::fail("stage is auto, cpu, gpu or project");
    }
    v.set_vegetation(cells, stage);
    std::string error;
    if (!v.render_now(error)) return CommandResult::fail(error);
    const renderer::VegetationStage now = v.vegetation_stage();
    Object o;
    o.emplace_back("cells", Value(std::string(v.vegetation_cells_pinned() ? "" : "project ") + (v.vegetation_cells() ? "on" : "off")));
    o.emplace_back("stage", Value(std::string(v.vegetation_stage_pinned() ? "" : "project ") + (now == renderer::VegetationStage::Gpu ? "gpu" : now == renderer::VegetationStage::Cpu ? "cpu" : "auto")));
    const vg::VegetationRenderer* live = drawn(s);
    o.emplace_back("drawn", live != nullptr ? stats_json(live->stats()) : Value(false));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kWhere[] = {{"world", "string", "the world; absent: the scene view's streamed world", false},
    {"chunk", "array", "[x, z] of the grid chunk the rect lies in", false}, {"rect", "array", "[x, z, width, height] in the chunk's terrain quads (the whole chunk)", false},
    {"world_rect", "array", "[x, z, width, height] in the world's terrain quads from the grid's origin, over chunk borders, in place of chunk and rect", false}};
constexpr CommandParam kSet[] = {{"world", "string", "the world; absent: the scene view's streamed world", false},
    {"chunk", "array", "[x, z] of the grid chunk the rect lies in", false}, {"rect", "array", "[x, z, width, height] in the chunk's terrain quads (the whole chunk)", false},
    {"world_rect", "array", "[x, z, width, height] in the world's terrain quads from the grid's origin, over chunk borders, in place of chunk and rect", false},
    {"type", "number", "the cover row, 0 none", false}, {"density", "number", "0 to 255: the share of the cover's places that hold a plant", false},
    {"growth", "number", "0 to 255: the factor on the drawn height, 0 draws nothing", false}, {"bits", "number", "0 or 1 (still: no wind)", false}};
constexpr CommandParam kWorld[] = {{"world", "string", "the world; absent: the scene view's streamed world", false}};
constexpr CommandParam kTable[] = {{"world", "string", "the world; absent: the scene view's streamed world", false},
    {"field", "string", "an inspector path into the table (plants.3.reach, covers.0.shares.1); absent reads the table", false},
    {"value", "any", "the field's new value: the edited table is checked against every limit and written, one undo step", false}};
constexpr CommandParam kLevels[] = {{"world", "string", "the world; absent: the scene view's streamed world", false},
    {"plant", "number", "the plant's row in the table, from 0", true},
    {"model", "string", "a model below assets/ whose meshes are named <name>_LOD0 to <name>_LOD3, or the id of one of them: they become the plant's levels", false},
    {"name", "string", "the <name> of a model that holds several plants", false},
    {"from", "array", "metres at which each level after the first starts; 0: where the one before draws fewer than four pixels a triangle", false},
    {"share", "array", "one of N places for each level after the first, 8 for a clump that stands for eight", false}};
constexpr CommandParam kViewport[] = {{"cells", "string", "on, off or project (the project's vegetation.cells); absent keeps the current", false},
    {"stage", "string", "auto, cpu, gpu or project (the project's vegetation.stage); absent keeps the current", false}};
}  // namespace

std::vector<SuppressedRow> suppressed_cells(Session& s) {
    std::vector<SuppressedRow> out;
    const StreamedWorld* w = scene_view(s).streamed();
    if (w == nullptr || w->cells == nullptr || w->cells->cells == nullptr) return out;
    for (const vg::SuppressedCells& c : w->cells->cells->suppressed())
        out.push_back({w->cells->world.grid.key_of(static_cast<std::uint32_t>(c.x), static_cast<std::uint32_t>(c.z)), terrain_layer_name(s, c.layer), c.type, c.layer, c.cells});
    return out;
}

std::uint64_t cells_grown(Session& s) {
    const vg::VegetationRenderer* live = drawn(s);
    return live != nullptr ? live->stats().grown_blocks + 1 : 0;
}

JAGE_EDITOR_COMMAND("vegetation.set", "Set Vegetation Cells", "Edit", "", "writes type, density, growth or bits into a chunk rect or world rect of the world's vegetation cells (its chunks' vegetation.cells); the view draws them at once; one undo step holds the rect's old cells", kSet, &vegetation_set, true, true, true, None);
JAGE_EDITOR_COMMAND("vegetation.get", "Get Vegetation Cells", "Edit", "", "the cells of a chunk rect or world rect of the world as [type, density, growth, bits] row by row", kWhere, &vegetation_get, true, false, false, None);
JAGE_EDITOR_COMMAND("vegetation.info", "Vegetation Info", "View", "", "the world's vegetation table in counts (classes, plants, keys, covers, places, the greatest reach) and, where the scene view draws its cells, the stage's statistics, each class's geometry pages and the cells whose cover does not grow on the layer painted under them", kWorld, &vegetation_info, true, false, false, None);
JAGE_EDITOR_COMMAND("vegetation.table", "Vegetation Table", "Edit", "", "the world's cover table as its JSON (classes, plants, covers) with each plant's keys and the greatest places a cell; with field and value one field edited, checked and written (one undo step), the view's cells baked again", kTable, &vegetation_table, true, false, true, None);
JAGE_EDITOR_COMMAND("vegetation.levels", "Vegetation Levels", "Edit", "", "the levels of a plant of the world's cover table with their meshes, distances and shares and, where the scene view draws its cells, the triangles of one plant and the places drawn; with model, from or share they are set, checked and written (one undo step)", kLevels, &vegetation_levels, true, false, true, None);
JAGE_EDITOR_COMMAND("viewport.vegetation", "Viewport Vegetation", "View", "", "whether the viewport draws the vegetation cells and the stage that grows and culls them (the project's unless pinned); the drawn cells' statistics", kViewport, &viewport_vegetation, true, true, false, None);

void link_vegetation_editor_commands() noexcept {}

}  // namespace jage::editor
