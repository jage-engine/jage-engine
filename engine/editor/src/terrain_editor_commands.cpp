#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>

#include "jage/assets/assets.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/terrain/region.hpp"
#include "jage/terrain/live_stroke.hpp"
#include "cells_view.hpp"
#include "jage/editor/viewport.hpp"
#include "streamed_world.hpp"
#include "terrain_edit.hpp"
#include "terrain_tool.hpp"
#include "terrain_unsaved.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/window.hpp"

namespace jage::editor {
namespace {
namespace tr = jage::terrain;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

using Subject = TerrainSubject;

class TerrainEffect final : public scene::UndoEffect, public std::enable_shared_from_this<TerrainEffect> {
public:
    TerrainEffect(Session& session, const Subject& to, bool joined = false) : root(to.root), world(to.world->doc.get()), state(to.world->terrain_changes), session_(session), name_(to.world->name), joined_(joined) {}
    tr::StrokeEdit edit;
    bool material = false;
    bool wide = false;  // its files change beside the frame
    std::shared_ptr<const platform::ResolvedRoot> root;
    scene::Document* world;
    std::shared_ptr<TerrainChangeState> state;
    bool undo(std::string& error) override { return write(false, error); }
    bool redo(std::string& error) override { return write(true, error); }
    bool begin(bool redo, std::function<void()> then) override {
        if (ahead() != Ahead::Wanted) return false;
        start_ahead(redo, [self = shared_from_this(), redo, then = std::move(then)](bool done) { if (done) { then(); self->end_ahead(redo); } });
        return true;
    }
    Ahead ahead() const noexcept override {
        if (ahead_ || pending_id_ != 0 || !session_.goes_beside({.edits = true})) return Ahead::Never;
        return wide && !(edit.tiles.empty() && edit.files.empty()) ? Ahead::Wanted : Ahead::Able;
    }
    void start_ahead(bool redo, std::function<void(bool done)> ready) override {
        write_beside(session_, redo ? "Redo" : "Undo", redo, [self = shared_from_this(), ready = std::move(ready)](Session& s, const std::string& error, bool) {
            if (!error.empty()) s.file_turn->reason = error + ", nothing was changed";
            self->ahead_ = error.empty();
            self->turned_ = false;
            ready(error.empty());
        });
    }
    void end_ahead(bool redo) override {
        ahead_ = false;
        std::string back;
        if (!turned_ && !write_files(!redo, back)) session_.log(core::Severity::Error, "editor", back);
    }
    static constexpr std::string_view kCancelled = "cancelled";
    // The files alone, beside the frame where there is one; `done` gets the reason they stay as they were, and whether the project closes.
    void write_beside(Session& s, std::string title, bool after, std::function<void(Session&, const std::string& error, bool closing)> done, bool yields = false) {
        struct Run { TerrainUnsaved::Write write; std::string error; bool ok = false; };
        const auto run = std::make_shared<Run>();
        TerrainUnsaved* const kept = terrain_unsaved(s);
        if (kept == nullptr) { done(s, "no project", false); return; }
        const auto written = [run, kept, done](Session& now, bool closing) {
            kept->end_write(run->write, run->ok);
            done(now, run->ok ? std::string() : run->error, closing);
        };
        const auto prepared = [run, kept, done, written, title](Session& now, bool cancelled) {
            if (cancelled || !run->ok) { done(now, cancelled ? std::string(kCancelled) : run->error, false); return; }
            run->ok = false;
            if (!kept->begin_write(run->write, run->error)) { done(now, run->error, false); return; }
            const auto put = [run](core::Work& work) { work.step("Writes the files"); run->ok = TerrainUnsaved::put(run->write, run->error); };
            if (!now.look_beside_frame(title, put, written, run->error, {.client = true, .edits = true, .stops = false})) written(now, false);
        };
        const auto prepare = [run, kept, after, self = shared_from_this()](core::Work& work) { work.step("Prepares the files"); run->ok = kept->prepare(self->name_, self->edit, after, run->write, run->error); };
        if (std::string why; !s.look_beside_frame(title, prepare, prepared, why, {.client = true, .edits = true, .yields = yields})) done(s, why, false);
    }
    // The files, without the session hearing of them.
    bool write_files(bool after, std::string& error) {
        TerrainUnsaved* const kept = terrain_unsaved(session_);
        if (kept == nullptr) { error = "no project"; return false; }
        return kept->write(name_, edit, after, error);
    }
    void landed() { ahead_ = true; std::string none; (void)write(true, none); ahead_ = false; }  // written beside the frame: the session hears of it
    bool leads() const noexcept override { return true; }
    bool with_drag() const noexcept override { return joined_; }  // the ground a river's own edit wrote
    std::size_t bytes() const noexcept override {
        std::size_t all = edit.tiles.capacity() * sizeof(tr::TileDiff) + edit.files.capacity() * sizeof(tr::FileDiff);
        for (const tr::TileDiff& t : edit.tiles) all += t.directory.size() + t.blocks.capacity() * sizeof(tr::BlockDiff) + t.quads.capacity() * sizeof(tr::QuadDiff);
        for (const tr::FileDiff& f : edit.files) all += f.path.size() + f.before.capacity() + f.after.capacity();
        return all;
    }

private:
    bool write(bool after, std::string& error) {
        TerrainUnsaved* kept = terrain_unsaved(session_);
        if (kept == nullptr) { error = "no project"; return false; }
        bool cancelled_pending = ahead_;
        turned_ = true;
        if (!after && pending_id_ != 0) {
            const TerrainUnsaved::UndoPending up = kept->undo_pending(pending_id_, error);
            if (up == TerrainUnsaved::UndoPending::Error) return false;
            pending_id_ = 0;
            cancelled_pending = up == TerrainUnsaved::UndoPending::Cancelled;
        }
        if (!cancelled_pending) {
            const bool late = after && kept->behind && !joined_ && edit.files.empty();
            std::uint64_t step_id = 0;
            if (!kept->write(name_, edit, after, error, late, &step_id)) return false;
            pending_id_ = after ? step_id : 0;
        }
        // write_edit compared each file with the bytes it replaced: the palette's write of scene.json is the editor's own
        const auto hash = [](bool present, const std::vector<std::uint8_t>& bytes) { return present ? scene::file_hash({reinterpret_cast<const char*>(bytes.data()), bytes.size()}) : std::uint64_t{0}; };
        for (const tr::FileDiff& f : edit.files) {
            const std::uint64_t was = hash(f.had_file, f.before), now = hash(f.has_file, f.after);
            session_.note_own_write_at(f.path, after ? was : now, after ? now : was);
            if (platform::file_name(f.path) != scene::kVegetationCellsFile) continue;
            StreamedWorld* streamed = scene_view(session_).streamed();
            std::uint32_t x = 0, z = 0;
            if (streamed == nullptr || streamed->name != name_ || streamed->cells == nullptr || !world->grid().parse_key(platform::file_name(platform::parent_path(f.path)), x, z)) continue;
            streamed->cells->reload(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z));
        }
        const bool palette = edit.palette_after.set;
        if (palette) world->set_terrain(after ? edit.palette_after : edit.palette_before);
        const scene::WorldGrid& grid = world->grid();
        std::vector<TerrainTileEdit> tiles;
        for (const tr::TileDiff& t : edit.tiles) {
            std::uint32_t x = 0, z = 0;
            if (grid.parse_key(platform::file_name(t.directory), x, z)) tiles.push_back({z * grid.count_x + x, t.region.x0, t.region.z0, t.region.x1, t.region.z1, t.layer == tr::EditLayer::Sculpt ? kTerrainSculptEdit : t.layer == tr::EditLayer::Paint || t.layer == tr::EditLayer::Blend ? kTerrainPaintEdit : kTerrainHoleEdit});
        }
        if (material) ++state->material_revision;
        session_.note_terrain_edit(tiles, !palette && !joined_);
        static constexpr const char* kLayers[] = {"sculpt", "paint", "holes", "blend"};  // by EditLayer
        for (const tr::TileDiff& tile : edit.tiles) {
            auto& layers = state->chunks[std::string(platform::file_name(tile.directory))];
            const auto it = layers.try_emplace(kLayers[static_cast<std::size_t>(tile.layer)], TerrainLayerState{tile.before_hash, tile.before_hash}).first;
            it->second.current = after ? tile.after_hash : tile.before_hash;
        }
        return true;
    }
    Session& session_;
    std::string name_;
    bool joined_;  // document commands share the step
    bool ahead_ = false, turned_ = false;  // the files went ahead beside the frame; the step came after them
    std::uint64_t pending_id_ = 0;
};

struct TerrainState final : CommandState {
    tr::GroundBaseline baseline;
};
TerrainState& terrain_state(Session& session, const Subject& at) {
    auto& state = session.command_state("terrain:" + at.directory);
    if (!state) state = std::make_unique<TerrainState>();
    return static_cast<TerrainState&>(*state);
}

// Runs `edit` with the world's document active, then gives back the active document and its selection.
template <class Edit>
scene::Result on_document(Session& session, const std::string& name, Edit&& edit) {
    const std::string active = session.active()->name;
    const std::vector<scene::LocalId> selection = session.selection();
    const scene::LocalId primary = session.primary();
    session.set_active(name);
    scene::Result r = edit();
    if (active != session.active()->name) { session.set_active(active); session.select(selection, primary); }
    return r;
}
bool commit(Session& session, const Subject& at, const std::shared_ptr<TerrainEffect>& effect, std::string& error, std::vector<scene::Command> commands = {}) {
    if (effect->edit.tiles.empty() && effect->edit.files.empty() && commands.empty()) return true;
    if (error = session.read_only_reason(at.world->name); !error.empty()) return false;
    if (error = session.edit_refusal(); !error.empty()) return false;
    if (!tr::capture_ground(at.doc(), effect->edit, terrain_state(session, at).baseline, error, at.root.get())) return false;
    if (!effect->redo(error)) return false;
    const std::string target = commands.empty() ? at.world->name : session.active()->name;
    const scene::Result applied = on_document(session, target, [&] { return session.apply(scene::cmd_batch(std::move(commands)), false, effect); });
    if (applied.ok) return true;
    error = applied.reason;
    std::string undo_error;
    if (!effect->undo(undo_error)) error += "; " + undo_error;
    return false;
}

bool number(const CommandArgs& args, const char* key, double& out, bool required, std::string& error) {
    const Value* v = args.get(key);
    if (v == nullptr && !required) return true;
    if (v == nullptr || !v->is_number() || !std::isfinite(v->as_double()) || std::abs(v->as_double()) > 1073741824.0) {
        error = std::string(key) + ": a finite number within 2^30 is required";
        return false;
    }
    out = v->as_double();
    return true;
}
bool real(const CommandArgs& args, const char* key, float& out, bool required, std::string& error) {
    double v = static_cast<double>(out);
    if (!number(args, key, v, required, error)) return false;
    out = static_cast<float>(v);
    return true;
}
bool whole(const CommandArgs& args, const char* key, std::uint32_t& out, std::uint32_t max, bool required, std::string& error) {
    const Value* v = args.get(key);
    if (v == nullptr && !required) return true;
    if (v == nullptr || !v->is_number() || !(v->as_double() >= 0) || !(v->as_double() <= static_cast<double>(max)) || std::floor(v->as_double()) != v->as_double()) {
        error = std::string(key) + ": a whole number from 0 to " + std::to_string(max) + " is required";
        return false;
    }
    out = static_cast<std::uint32_t>(v->as_double());
    return true;
}

bool parse_ring(const Value& v, std::string_view label, std::vector<tr::Point2>& out, std::string& error) {
    if (v.type() != Type::Array) { error = std::string(label) + ": array of [x, z] global sample pairs is required"; return false; }
    const Array& pts = v.as_array();
    if (pts.size() < 3 || pts.size() > tr::kMaxPolygonPoints) {
        error = std::string(label) + ": needs 3 to " + std::to_string(tr::kMaxPolygonPoints) + " points";
        return false;
    }
    out.clear();
    out.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (pts[i].type() != Type::Array || pts[i].as_array().size() != 2 || !pts[i].as_array()[0].is_number() || !pts[i].as_array()[1].is_number()) {
            error = std::string(label) + "[" + std::to_string(i) + "]: [x, z] pair of numbers is required";
            return false;
        }
        const double x = pts[i].as_array()[0].as_double(), z = pts[i].as_array()[1].as_double();
        if (!std::isfinite(x) || !std::isfinite(z) || std::abs(x) > 1073741824.0 || std::abs(z) > 1073741824.0) {
            error = std::string(label) + "[" + std::to_string(i) + "]: finite global sample coordinates within 2^30 are required";
            return false;
        }
        out.push_back(tr::Point2{x, z});
    }
    return true;
}

bool parse_region(const Value& v, tr::Polygon& out, std::string& error) {
    if (v.type() != Type::Object) { error = "region: {outline: [[x, z], ...], holes?: [...], falloff_in?: m, falloff_out?: m}"; return false; }
    for (const auto& [k, _] : v.as_object()) {
        (void)_;
        if (k != "outline" && k != "holes" && k != "falloff_in" && k != "falloff_out") {
            error = "region." + k + ": unknown key";
            return false;
        }
    }
    const CommandArgs r{v};
    const Value* outline = r.get("outline");
    if (outline == nullptr) { error = "region.outline: required"; return false; }
    if (!parse_ring(*outline, "region.outline", out.outline, error)) return false;
    const Value* holes = r.get("holes");
    if (holes != nullptr) {
        if (holes->type() != Type::Array) { error = "region.holes: array of hole outlines is required"; return false; }
        const Array& hs = holes->as_array();
        if (hs.size() > tr::kMaxPolygonHoles) { error = "region.holes: at most " + std::to_string(tr::kMaxPolygonHoles) + " holes"; return false; }
        out.holes.resize(hs.size());
        for (std::size_t i = 0; i < hs.size(); ++i)
            if (!parse_ring(hs[i], "region.holes[" + std::to_string(i) + "]", out.holes[i], error)) return false;
    }
    if (!real(r, "falloff_in", out.falloff_in, false, error)) { error = "region." + error; return false; }
    if (!real(r, "falloff_out", out.falloff_out, false, error)) { error = "region." + error; return false; }
    return true;
}

bool parse_plane(const Value& v, tr::Plane& out, std::string& error) {
    if (v.type() != Type::Object) { error = "plane: {x, z, height, slope_x, slope_z} is required"; return false; }
    for (const auto& [k, _] : v.as_object()) {
        (void)_;
        if (k != "x" && k != "z" && k != "height" && k != "slope_x" && k != "slope_z") {
            error = "plane." + k + ": unknown key";
            return false;
        }
    }
    const CommandArgs p{v};
    if (!number(p, "x", out.x, true, error) || !number(p, "z", out.z, true, error) || !real(p, "height", out.height, true, error) ||
        !real(p, "slope_x", out.slope_x, true, error) || !real(p, "slope_z", out.slope_z, true, error)) {
        error = "plane." + error;
        return false;
    }
    out.set = true;
    return true;
}

CommandResult stroke(Session& session, const CommandArgs& args, tr::Brush brush) {
    Subject at;
    std::string error;
    if (!terrain_subject(session, at, error)) return CommandResult::fail(error);
    tr::Stroke s;
    s.brush = brush;
    const Value* reg = args.get("region");
    if (reg != nullptr) {
        if (!parse_region(*reg, s.polygon, error)) return CommandResult::fail(error);
        if (brush == tr::Brush::Ramp) {
            if (args.get("radius") != nullptr) return CommandResult::fail("pass either region or radius for ramp, not both");
            if (!number(args, "x", s.x, true, error) || !number(args, "z", s.z, true, error)) return CommandResult::fail(error);
        } else if (args.get("x") != nullptr || args.get("z") != nullptr || args.get("radius") != nullptr) {
            return CommandResult::fail("pass either region or x, z and radius, not both");
        }
    } else {
        if (!number(args, "x", s.x, true, error) || !number(args, "z", s.z, true, error) || !real(args, "radius", s.radius, true, error))
            return CommandResult::fail(error);
    }
    if (!real(args, "strength", s.strength, false, error)) return CommandResult::fail(error);
    const Value* f = args.get("falloff");
    if (f != nullptr) {
        if (f->type() != Type::String) return CommandResult::fail("falloff: constant, linear or smooth");
        if (f->as_string() == "constant") s.falloff = tr::Falloff::Constant;
        else if (f->as_string() == "linear") s.falloff = tr::Falloff::Linear;
        else if (f->as_string() != "smooth") return CommandResult::fail("falloff: constant, linear or smooth");
    }
    if (brush == tr::Brush::Flatten) {
        const Value* h = args.get("height");
        const Value* pl = args.get("plane");
        if (h != nullptr && pl != nullptr) return CommandResult::fail("flatten takes either height or plane, not both");
        if (h == nullptr && pl == nullptr) return CommandResult::fail("flatten requires height or plane");
        if (h != nullptr && !real(args, "height", s.height, true, error)) return CommandResult::fail(error);
        if (pl != nullptr && !parse_plane(*pl, s.plane, error)) return CommandResult::fail(error);
        const Value* m = args.get("mode");
        if (m != nullptr) {
            if (m->type() != Type::String) return CommandResult::fail("mode: both, cut or fill");
            if (m->as_string() == "cut") s.mode = tr::FlattenMode::Cut;
            else if (m->as_string() == "fill") s.mode = tr::FlattenMode::Fill;
            else if (m->as_string() != "both") return CommandResult::fail("mode: both, cut or fill");
        }
    }
    if (brush == tr::Brush::Ramp && (!real(args, "height", s.height, true, error) || !number(args, "end_x", s.end_x, true, error) ||
                                     !number(args, "end_z", s.end_z, true, error) || !real(args, "end_height", s.end_height, true, error)))
        return CommandResult::fail(error);
    if ((brush == tr::Brush::Noise || brush == tr::Brush::Paint || brush == tr::Brush::Hole) && !whole(args, "seed", s.seed, 0xffffffffu, false, error)) return CommandResult::fail(error);
    if (brush == tr::Brush::Noise) {
        if (!real(args, "scale", s.scale, false, error)) return CommandResult::fail(error);
        if (s.scale != 0) s.octaves = 4;
        if (!whole(args, "octaves", s.octaves, 8, false, error)) return CommandResult::fail(error);
    }
    if (brush == tr::Brush::Paint && !whole(args, "layer", s.layer, 254, true, error)) return CommandResult::fail(error);
    if (brush == tr::Brush::Hole) if (const Value* cut = args.get("cut")) {
        if (cut->type() != Type::Bool) return CommandResult::fail("cut: true cuts quads, false restores them");
        s.cut = cut->as_bool();
    }
    if (brush == tr::Brush::Stamp) {
        const Value* patch = args.get("patch");
        if (patch == nullptr || patch->type() != Type::Object) return CommandResult::fail("patch: {x, z, width, depth, heights: [...]} in global samples and metres");
        const CommandArgs p{*patch};
        if (!whole(p, "x", s.stamp.x, 1073741824u, true, error) || !whole(p, "z", s.stamp.z, 1073741824u, true, error) ||
            !whole(p, "width", s.stamp.width, scene::kMaxHeightSamples, true, error) || !whole(p, "depth", s.stamp.depth, scene::kMaxHeightSamples, true, error)) return CommandResult::fail("patch." + error);
        const Value* h = p.get("heights");
        if (h == nullptr || h->type() != Type::Array || h->as_array().size() != static_cast<std::size_t>(s.stamp.width) * s.stamp.depth)
            return CommandResult::fail("patch.heights: width * depth finite heights in row order");
        for (const Value& v : h->as_array()) {
            if (!v.is_number() || !std::isfinite(v.as_double()) || std::abs(v.as_double()) > 1e9) return CommandResult::fail("patch.heights: finite metres within 1e9");
            s.stamp.heights.push_back(static_cast<float>(v.as_double()));
        }
    }
    struct Dab { double x = 0, z = 0; float width = 1; };
    std::vector<Dab> path;
    float width = 1;  // of the first dab
    if (!real(args, "width", width, false, error) || !(width > 0 && width <= 1)) return CommandResult::fail(error.empty() ? "width: above 0, at most 1" : error);
    if (const Value* p = args.get("path"); p != nullptr) {
        if (s.polygon.active()) return CommandResult::fail("pass either region or path, not both");
        if (p->type() != Type::Array || p->as_array().size() > 65536) return CommandResult::fail("path: up to 65536 [x, z] points in global samples");
        for (const Value& v : p->as_array()) {
            const bool wide = v.type() == Type::Array && v.as_array().size() == 3 && v.as_array()[2].is_number();
            if (v.type() != Type::Array || (v.as_array().size() != 2 && !wide) || !v.as_array()[0].is_number() || !v.as_array()[1].is_number()) return CommandResult::fail("path: up to 65536 [x, z] or [x, z, width] points in global samples");
            path.push_back({v.as_array()[0].as_double(), v.as_array()[1].as_double(), wide ? static_cast<float>(v.as_array()[2].as_double()) : 1.0f});
            if (!(path.back().width > 0 && path.back().width <= 1)) return CommandResult::fail("path: a point's width is a share of the radius, above 0 and at most 1");
        }
    }
    std::uint64_t passes = 1;
    if (!args.whole("passes", 1, 1, 256, passes, error)) return CommandResult::fail(error);
    tr::StrokeEdit edit;
    if (std::optional<std::pair<std::string, tr::StrokeEdit>>& drag = terrain_brush(session).finished; drag && drag->first == core::json::write_line(args.params)) {
        edit = std::move(drag->second);
        drag.reset();
    } else if (path.empty() && passes == 1) {
        s.radius *= width;
        if (!tr::prepare_stroke(at.directory, at.doc().terrain(), at.doc().grid(), s, edit, error, at.root.get())) return CommandResult::fail(error);
    } else {
        path.insert(path.begin(), Dab{s.x, s.z, width});
        const float radius = s.radius;
        const auto dabs = [&](auto& live) {
            for (std::uint64_t pass = 0; pass < passes; ++pass)
                for (const Dab& d : path) {
                    s.x = d.x; s.z = d.z;
                    s.radius = radius * d.width;
                    if (!live.add(s, error)) return false;
                }
            return live.finish(edit, error);
        };
        tr::LiveStroke heights(at.directory, at.doc().terrain(), at.doc().grid(), at.root);
        tr::LiveQuads quads(at.directory, at.doc().terrain(), at.doc().grid(), at.root);
        if (!(terrain_quad_brush(brush) ? dabs(quads) : dabs(heights))) return CommandResult::fail(error);
    }
    return apply_terrain_edit(session, at, std::move(edit));
}
CommandResult raise(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Raise); }
CommandResult lower(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Lower); }
CommandResult smooth(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Smooth); }
CommandResult flatten(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Flatten); }
CommandResult ramp(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Ramp); }
CommandResult noise(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Noise); }
CommandResult stamp(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Stamp); }
CommandResult restore(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Restore); }

CommandResult paint(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Paint); }
CommandResult hole(Session& s, const CommandArgs& a) { return stroke(s, a, tr::Brush::Hole); }

Value palette_value(const scene::WorldTerrain& terrain) {
    Array names, materials;
    for (const auto& name : terrain.layers) names.emplace_back(name);
    for (std::size_t i = 0; i < terrain.layers.size(); ++i) {
        char text[17] = {};
        if (const std::uint64_t m = i < terrain.layer_materials.size() ? terrain.layer_materials[i] : 0; m != 0) std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(m));
        materials.emplace_back(std::string(text));
    }
    return Value(Object{{"layers", Value(std::move(names))}, {"layer_materials", Value(std::move(materials))}});
}
CommandResult palette_info(Session& session, const CommandArgs&) {
    Subject at;
    std::string error;
    if (!terrain_subject(session, at, error)) return CommandResult::fail(error);
    return CommandResult::success(palette_value(at.doc().terrain()));
}
CommandResult layer_mask(Session& session, const CommandArgs& args) {
    Subject at;
    std::string error;
    std::uint32_t index = 0;
    if (!terrain_subject(session, at, error) || !whole(args, "index", index, 254, true, error)) return CommandResult::fail(error);
    if (index >= at.doc().terrain().layers.size()) return CommandResult::fail("index outside the terrain palette");
    std::vector<std::string> tables;
    if (!terrain_layer_tables(*session.project(), tables, error)) return CommandResult::fail(error);
    if (tables.empty()) return CommandResult::fail("Set streaming.client.terrain_layers to a layer table first");
    const Value* table = args.get("table");
    std::string path = tables.front();
    if (table && (table->type() != Type::String || !at.root->inside(table->as_string(), path, error) ||
                  std::find(tables.begin(), tables.end(), path) == tables.end())) return CommandResult::fail("table must name a configured terrain layer table");
    std::string relative;
    if (!at.root->relative_of(path, relative, error)) return CommandResult::fail(error);
    std::optional<std::string_view> mask;
    std::optional<double> blend, depth, level;
    if (const Value* v = args.get("mask")) {
        if (v->type() != Type::String) return CommandResult::fail("mask must name an image or be empty");
        mask = v->as_string();
    }
    if (const Value* v = args.get("height_blend")) {
        if (!v->is_number()) return CommandResult::fail("height_blend must be a number");
        blend = v->as_double();
    }
    if (const Value* v = args.get("depth")) {
        if (!v->is_number()) return CommandResult::fail("depth must be a number of metres");
        depth = v->as_double();
    }
    if (const Value* v = args.get("level")) {
        if (!v->is_number()) return CommandResult::fail("level must be a mask height from 0 to 1, or below 0 for the image's mean");
        level = v->as_double();
    }
    tr::LayerMaskSettings settings;
    auto effect = std::make_shared<TerrainEffect>(session, at);
    effect->material = true;
    if (!tr::prepare_layer_mask(path, index, mask, blend, depth, level, settings, effect->edit, error) || !commit(session, at, effect, error)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"index", Value(static_cast<std::int64_t>(index))}, {"table", Value(relative)},
                                               {"mask", Value(settings.mask)}, {"height_blend", Value(settings.height_blend)}, {"depth", Value(settings.depth)}, {"level", Value(settings.level)}}));
}
CommandResult palette_edit(Session& session, const CommandArgs& args, tr::PaletteAction action) {
    Subject at;
    std::string error;
    if (!terrain_subject(session, at, error)) return CommandResult::fail(error);
    tr::PaletteEdit palette;
    palette.action = action;
    if ((action == tr::PaletteAction::Remove || action == tr::PaletteAction::Rename || action == tr::PaletteAction::Material) && !whole(args, "index", palette.index, 254, true, error)) return CommandResult::fail(error);
    if (action == tr::PaletteAction::Material) {
        // an asset id, a path under the project, or empty for none
        const Value* m = args.get("material");
        if (m == nullptr || m->type() != Type::String) return CommandResult::fail("material: a physics material's asset id or path (assets/.../<name>.physicsmaterial.json), empty for none");
        const std::string text = m->as_string();
        if (text.ends_with(".physicsmaterial.json")) {
            const auto rec = session.assets() != nullptr ? session.assets()->find_path(text.starts_with("assets/") ? text.substr(7) : text) : nullptr;
            if (rec == nullptr) return CommandResult::fail("no physics material " + text + " in the project's assets");
            palette.material = rec->id.value;
        } else if (!text.empty()) {
            if (text.size() > 16 || text.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return CommandResult::fail("material: 16 hex digits or a .physicsmaterial.json path");
            palette.material = std::strtoull(text.c_str(), nullptr, 16);
        }
    }
    if (action == tr::PaletteAction::Add || action == tr::PaletteAction::Rename) {
        const Value* name = args.get("name");
        if (name == nullptr || name->type() != Type::String || name->as_string().empty()) return CommandResult::fail("name: a nonempty layer name is required");
        palette.name = name->as_string();
    }
    if (action == tr::PaletteAction::Reorder) {
        const Value* order = args.get("order");
        if (order == nullptr || order->type() != Type::Array) return CommandResult::fail("order: old layer indices in the new order");
        for (const auto& index : order->as_array()) {
            if (!index.is_number() || !(index.as_double() >= 0) || !(index.as_double() <= 254) || std::floor(index.as_double()) != index.as_double())
                return CommandResult::fail("order: whole layer indices from 0 to 254");
            palette.order.push_back(static_cast<std::uint32_t>(index.as_double()));
        }
    }
    std::vector<std::string> tables;
    const std::vector<std::string>& layers = at.doc().terrain().layers;
    std::vector<scene::Command> renamed;
    const std::string was = action == tr::PaletteAction::Rename && palette.index < layers.size() ? layers[palette.index] : std::string();
    if (!was.empty() && session.active() != nullptr) renamed = rename_corridor_layer(*session.active()->doc, was, palette.name);
    auto effect = std::make_shared<TerrainEffect>(session, at, !renamed.empty());
    if (!terrain_layer_tables(*session.project(), tables, error) || !tr::prepare_palette(at.doc(), palette, effect->edit, error, at.root.get(), tables)) return CommandResult::fail(error);
    if (action == tr::PaletteAction::Remove || action == tr::PaletteAction::Reorder) {
        std::vector<std::uint32_t> remap(layers.size());
        for (std::uint32_t i = 0; i < remap.size(); ++i) {
            if (action == tr::PaletteAction::Reorder) remap[palette.order[i]] = i;
            else remap[i] = i > palette.index ? i - 1 : i;
        }
        if (!remap_corridors(at, remap, action == tr::PaletteAction::Remove ? static_cast<int>(palette.index) : -1, effect->edit, error)) return CommandResult::fail(error);
    }
    const Session::EditMark began = session.edit_mark();
    if (!commit(session, at, effect, error, std::move(renamed))) return CommandResult::fail(error);
    if (!was.empty()) rename_corridor_layer_elsewhere(session, at, was, palette.name, began);
    return CommandResult::success(palette_value(at.doc().terrain()));
}
CommandResult layer_add(Session& s, const CommandArgs& a) { return palette_edit(s, a, tr::PaletteAction::Add); }
CommandResult layer_remove(Session& s, const CommandArgs& a) { return palette_edit(s, a, tr::PaletteAction::Remove); }
CommandResult layer_reorder(Session& s, const CommandArgs& a) { return palette_edit(s, a, tr::PaletteAction::Reorder); }
CommandResult layer_rename(Session& s, const CommandArgs& a) { return palette_edit(s, a, tr::PaletteAction::Rename); }
CommandResult layer_material(Session& s, const CommandArgs& a) { return palette_edit(s, a, tr::PaletteAction::Material); }

tr::OpenChunk open_chunks(Session& session) {
    return [&session](const std::string& directory) -> const scene::Document* {
        for (const auto& d : session.documents()) if (d->doc->directory() == directory) return d->doc.get();
        return nullptr;
    };
}
CommandResult apply_changes(Session& session, const CommandArgs& args) {
    Subject at;
    std::string error;
    if (!terrain_subject(session, at, error)) return CommandResult::fail(error);
    float threshold = 0.01f;
    if (!real(args, "threshold", threshold, false, error) || threshold < 0) return CommandResult::fail(error.empty() ? "threshold must be nonnegative metres" : error);
    const auto& world = at.doc();
    tr::ValidateReport report;
    tr::validate_tiles(at.directory, at.world->name, world.terrain(), world.grid(), 0, report, at.root.get());
    if (!report.ok()) return CommandResult::fail(tr::summary(report));
    const auto& baseline = terrain_state(session, at).baseline;
    std::vector<tr::GroundObject> moved;
    if (!tr::moved_objects(world, baseline, threshold, moved, error, at.root, open_chunks(session))) return CommandResult::fail(error);
    Array objects, stale;
    for (const auto& object : moved) {
        objects.emplace_back(Value(Object{{"chunk", Value(object.chunk)}, {"id", Value(object.id.str())}, {"stable", Value(scene::stable_ref_text(object.stable))},
            {"name", Value(object.name)}, {"before", object.had_ground ? Value(static_cast<double>(object.before)) : Value()},
            {"after", object.has_ground ? Value(static_cast<double>(object.after)) : Value()}}));
    }
    std::vector<std::string> changed;
    if (!tr::changed_tiles(world, baseline, changed, error, at.root.get())) return CommandResult::fail(error);
    for (const std::string& directory : changed) stale.emplace_back(std::string(platform::file_name(directory)));
    return CommandResult::success(Value(Object{{"objects", Value(std::move(objects))}, {"stale", Value(std::move(stale))}}));
}

// In an open streamed world the drop edits the chunks' documents: one step of the world's history, shown by their re-bake.
CommandResult drop_open(Session& session, const Subject& at, const std::vector<tr::ObjectSelection>& selected) {
    std::map<std::string, std::vector<scene::LocalId>> chunks;
    for (const auto& object : selected) chunks[object.chunk].push_back(object.id);
    struct Step { OpenDocument* d; scene::Command batch; };
    std::vector<Step> steps;
    std::uint64_t changed = 0;
    for (const auto& [chunk, ids] : chunks) {
        std::string error;
        std::uint32_t x = 0, z = 0;
        if (!at.doc().grid().parse_key(std::string_view(chunk).substr(0, chunk.find('@')), x, z)) return CommandResult::fail("selection needs a grid chunk key and a local entity id");
        OpenDocument* d = session.load_scene(at.world->name + "/" + chunk, false, error);
        if (d == nullptr) return CommandResult::fail(error);
        std::vector<scene::Command> commands;
        if (!tr::drop_commands(at.doc(), chunk, *d->doc, ids, commands, error, at.root.get())) return CommandResult::fail(error);
        changed += commands.size();
        if (!commands.empty()) steps.push_back({d, scene::cmd_batch(std::move(commands))});
    }
    if (!steps.empty()) {
        const scene::Result r = on_document(session, steps.front().d->name, [&] {
            scene::Result one = session.apply(steps.front().batch, false);
            for (std::size_t i = 1; i < steps.size() && one.ok; ++i) one = session.apply_joined(*steps[i].d, steps[i].batch);
            return one;
        });
        if (!r.ok) return CommandResult::fail(r.reason);
    }
    return CommandResult::success(Value(Object{{"changed", Value(static_cast<std::int64_t>(changed))}}));
}

CommandResult drop(Session& session, const CommandArgs& args) {
    Subject at;
    std::string error;
    if (!terrain_subject(session, at, error)) return CommandResult::fail(error);
    const Value* objects = args.get("objects");
    if (objects == nullptr || objects->type() != Type::Array) return CommandResult::fail("objects: selected {chunk, id} entries from terrain.apply");
    std::vector<tr::ObjectSelection> selected;
    for (const auto& object : objects->as_array()) {
        const Value* chunk = object.find("chunk"), *id = object.find("id");
        if (chunk == nullptr || id == nullptr || chunk->type() != Type::String || id->type() != Type::String) return CommandResult::fail("objects: each entry needs chunk and id strings");
        selected.push_back({chunk->as_string(), scene::LocalId::parse(id->as_string())});
    }
    if (session.world_editing() != nullptr) return drop_open(session, at, selected);
    for (const auto& object : selected)
        for (const auto& open : session.documents())
            if (open->name == at.world->name + "/" + object.chunk) return CommandResult::fail("close chunk document " + open->name + " before dropping its disk entities");
    auto effect = std::make_shared<TerrainEffect>(session, at);
    if (!tr::prepare_drop(at.doc(), selected, effect->edit, error, at.root) || !commit(session, at, effect, error)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"changed", Value(static_cast<std::int64_t>(effect->edit.changed))}}));
}

bool region_args(const CommandArgs& args, tr::Region& r, bool required, std::string& error) {
    return whole(args, "x", r.x, 1073741824u, required, error) && whole(args, "z", r.z, 1073741824u, required, error) &&
        whole(args, "width", r.width, 1073741824u, required, error) && whole(args, "depth", r.depth, 1073741824u, required, error);
}
bool heightmap_args(Session& session, const CommandArgs& args, Reach reach, Subject& at, std::string& file, tr::TileFormat& format, std::string& error) {
    if (!terrain_subject(session, at, error)) return false;
    const Value* path = args.get("path");
    if (path == nullptr || path->type() != Type::String || path->as_string().empty()) { error = "path must name a heightmap file"; return false; }
    file = path->as_string();
    const bool absolute = file.starts_with("/") || (file.size() > 2 && file[1] == ':');
    if (std::string full; !absolute) { if (!at.root->inside(file, full, error)) return false; file = full; }
    else if (const std::string given = file; !caller_path(session, "path", given, reach, file, error)) return false;
    const std::string name = args.str("format", "png16");
    if (name == "raw") format = tr::TileFormat::Raw;
    else if (name == "png16") format = tr::TileFormat::Png16;
    else { error = "format must be raw or png16"; return false; }
    if (args.get("format") != nullptr && args.get("format")->type() != Type::String) { error = "format must be raw or png16"; return false; }
    return true;
}
CommandResult region_export(Session& session, const CommandArgs& args) {
    Subject at;
    std::string file, error;
    tr::TileFormat format{};
    tr::Region r;
    if (!heightmap_args(session, args, Reach::Write, at, file, format, error) || !region_args(args, r, true, error)) return CommandResult::fail(error);
    const auto& doc = at.doc();
    std::uint64_t off_grid = 0;
    if (!tr::export_region(at.directory, doc.terrain(), doc.grid(), r, file, format, off_grid, error, at.root.get())) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"path", Value(args.str("path"))}, {"off_grid", Value(off_grid)}}));
}
CommandResult region_import(Session& session, const CommandArgs& args) {
    Subject at;
    std::string file, error;
    tr::TileFormat format{};
    tr::Heightmap map;
    if (!heightmap_args(session, args, Reach::Read, at, file, format, error) || !tr::read_heightmap(file, format, map, error)) return CommandResult::fail(error);
    tr::Region expected = map.region;
    if (!region_args(args, expected, false, error)) return CommandResult::fail(error);
    const auto& doc = at.doc();
    tr::StrokeEdit edit;
    if (!tr::prepare_import(at.directory, doc.terrain(), doc.grid(), expected, map, edit, error, at.root.get())) return CommandResult::fail(error);
    return apply_terrain_edit(session, at, std::move(edit));
}
CommandResult stamp_import(Session& session, const CommandArgs& args) {
    Subject at;
    std::string file, error;
    tr::TileFormat format{};
    tr::Heightmap map;
    tr::StampTransform t;
    if (!heightmap_args(session, args, Reach::Read, at, file, format, error) || !tr::read_heightmap(file, format, map, error) ||
        !whole(args, "x", t.x, 1073741824u, true, error) || !whole(args, "z", t.z, 1073741824u, true, error) ||
        !whole(args, "rotation", t.rotation, 270, false, error) || !number(args, "scale", t.scale, false, error) ||
        !real(args, "strength", t.strength, false, error)) return CommandResult::fail(error);
    const std::string mode = args.str("blend", "replace");
    if (mode == "add") t.blend = tr::StampBlend::Add;
    else if (mode == "min") t.blend = tr::StampBlend::Min;
    else if (mode == "max") t.blend = tr::StampBlend::Max;
    else if (mode != "replace") return CommandResult::fail("blend: replace, add, min or max");
    if (args.get("blend") != nullptr && args.get("blend")->type() != Type::String) return CommandResult::fail("blend: replace, add, min or max");
    tr::Stamp patch;
    tr::StrokeEdit edit;
    const auto& doc = at.doc();
    if (!tr::heightmap_stamp(map, t, patch, error) ||
        !tr::prepare_patch(at.directory, doc.terrain(), doc.grid(), patch, t.blend, t.strength, edit, error, at.root.get())) return CommandResult::fail(error);
    return apply_terrain_edit(session, at, std::move(edit));
}
CommandResult changes(Session& session, const CommandArgs&) {
    Subject at;
    std::string error;
    if (!terrain_subject(session, at, error)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"terrain", terrain_changes(*at.world)}}));
}

constexpr CommandParam kRegionExport[] = {
    {"path", "string", "output heightmap file, relative to the project or absolute; sidecar is <path>.json", true},
    {"format", "string", "png16 (default) or raw little-endian u16"},
    {"x", "number", "first x in global samples", true}, {"z", "number", "first z in global samples", true},
    {"width", "number", "number of samples along x", true}, {"depth", "number", "number of samples along z", true},
};
constexpr CommandParam kRegionImport[] = {
    {"path", "string", "input heightmap and <path>.json, relative to the project or absolute", true}, kRegionExport[1],
    {"x", "number", "expected origin x in global samples; defaults to sidecar"},
    {"z", "number", "expected origin z in global samples; defaults to sidecar"},
    {"width", "number", "expected sample width; defaults to sidecar"},
    {"depth", "number", "expected sample depth; defaults to sidecar"},
};
constexpr CommandParam kStampImport[] = {
    kRegionImport[0], kRegionExport[1], kRegionExport[2], kRegionExport[3],
    {"rotation", "number", "0 (default), 90, 180 or 270 degrees from +x toward +z"},
    {"scale", "number", "positive horizontal scale, default 1; bilinear sampling"},
    {"blend", "string", "replace (default), add (height above source base), min or max"},
    {"strength", "number", "blend amount in [0, 1], default 1"},
};
constexpr CommandParam kChanges[] = {{"", "", "", false}};

constexpr CommandParam kBrush[] = {
    {"x", "number", "centre x in global samples from the world grid origin; required without region"},
    {"z", "number", "centre z in global samples from the world grid origin; required without region"},
    {"radius", "number", "positive brush radius in metres; required without region"},
    {"region", "object", "{outline: [[x, z], ...], holes?: [[[x, z], ...]], falloff_in?: m, falloff_out?: m} in global samples and metres"},
    {"strength", "number", "default 1; metres for raise, lower and noise; [0, 1] blend for smooth, flatten, ramp and stamp; restore clears where positive"},
    {"falloff", "string", "constant, linear or smooth (default); restore clears samples with positive falloff"},
    {"path", "array", "further dabs of the stroke, [[x, z], ...] in global samples, each over the heights the one before it left; a third number is the dab's share of the radius, as a pen pressed it; one undo step"},
    {"width", "number", "the first dab's share of the radius, above 0 and at most 1, default 1"},
};
constexpr CommandParam kFlatten[] = {
    kBrush[0], kBrush[1], kBrush[2], kBrush[3], kBrush[4], kBrush[5], kBrush[6],
    {"height", "number", "target height in metres; required without plane"},
    {"plane", "object", "{x, z, height, slope_x, slope_z} target plane in global samples, metres and metres per metre; alternative to height"},
    {"mode", "string", "both (default), cut (lower only) or fill (raise only)"},
};
constexpr CommandParam kRamp[] = {
    {"x", "number", "start x in global samples from the world grid origin", true},
    {"z", "number", "start z in global samples from the world grid origin", true},
    {"radius", "number", "positive capsule radius in metres; required without region"},
    kBrush[3], kBrush[4], kBrush[5],
    {"height", "number", "start height in metres", true},
    {"end_x", "number", "endpoint x in global samples", true},
    {"end_z", "number", "endpoint z in global samples", true},
    {"end_height", "number", "endpoint height in metres", true},
};
constexpr CommandParam kNoise[] = {
    kBrush[0], kBrush[1], kBrush[2], kBrush[3], kBrush[4], kBrush[5], kBrush[6],
    {"seed", "number", "integer seed in [0, 4294967295], default 0"},
    {"scale", "number", "metres between the noise's hills; without it white noise, one value a sample"},
    {"octaves", "number", "layers of noise with a scale, 1 to 8, each half as wide and half as high as the one before; default 4"},
};
constexpr CommandParam kSmooth[] = {
    kBrush[0], kBrush[1], kBrush[2], kBrush[3], kBrush[4], kBrush[5], kBrush[6],
    {"passes", "number", "how often the stroke runs over the ground, 1 to 256, default 1"},
};
constexpr CommandParam kStamp[] = {
    {"x", "number", "centre x in global samples from the world grid origin", true},
    {"z", "number", "centre z in global samples from the world grid origin", true},
    {"radius", "number", "positive brush radius in metres", true},
    kBrush[4], kBrush[5],
    {"patch", "object", "{x, z, width, depth, heights: [...]} at integer global samples, heights in row order in metres", true},
};
constexpr CommandParam kPaint[] = {
    kStamp[0], kStamp[1], kStamp[2],
    {"strength", "number", "the layer's share under the brush in [0, 1], default 1; the falloff lessens it towards the edge"},
    kBrush[5], kNoise[7], kBrush[6],
    {"layer", "number", "world terrain layer index from 0 to 254", true},
};
constexpr CommandParam kHole[] = {
    kPaint[0], kPaint[1], kPaint[2], kPaint[3], kPaint[4], kPaint[5], kPaint[6],
    {"cut", "bool", "true cuts quads (default), false restores them"},
};
constexpr CommandParam kName[] = {{"name", "string", "nonempty terrain layer name", true}};
constexpr CommandParam kIndex[] = {{"index", "number", "world terrain layer index from 0 to 254", true}};
constexpr CommandParam kLayerMask[] = {
    kIndex[0], {"table", "string", "project-relative configured layer table, default the first"},
    {"mask", "string", "8-bit image below the table folder, empty to use layer constants"},
    {"height_blend", "number", "material blend depth from 0 to 1, zero for bilinear weights"},
    {"depth", "number", "metres between the mask's lowest and highest height, 0 to 1: the layer's relief near the camera, zero for a flat layer"},
    {"level", "number", "the mask height from 0 to 1 that lies on the terrain's own surface, where physics stands; below 0 for the image's mean, which sinks trodden earth a little under brighter stones"}};
constexpr CommandParam kLayerMaterial[] = {{"index", "number", "world terrain layer index from 0 to 254", true},
                                           {"material", "string", "the layer's physics material: asset id or path (assets/.../<name>.physicsmaterial.json); empty: none, the terrain's own friction and restitution", true}};
constexpr CommandParam kRename[] = {kIndex[0], kName[0]};
constexpr CommandParam kOrder[] = {{"order", "array", "each old layer index exactly once, in the new order", true}};
constexpr CommandParam kApply[] = {{"threshold", "number", "ground height change in metres, strictly exceeded; default 0.01; measured from the first edit of each tile in this session"}};
constexpr CommandParam kDrop[] = {{"objects", "array", "selected {chunk, id} entries; places each Transform pivot on uncut terrain as one undo step", true}};
constexpr std::array<CommandParam, 0> kNone{};

}
// The texture tables the project and its profiles draw the world's layers with (streaming.client.terrain_layers).
bool terrain_layer_tables(const scene::Project& project, std::vector<std::string>& out, std::string& error) {
    const auto add = [&](const Value& settings) {
        const Value* v = settings.find("streaming");
        for (const char* key : {"client", "terrain_layers"}) v = v != nullptr && v->type() == Type::Object ? v->find(key) : nullptr;
        std::string file;
        if (v == nullptr || v->type() != Type::String || v->as_string().empty()) return true;
        if (!project.resolved_root()->inside(v->as_string(), file, error)) { error = "streaming.client.terrain_layers: " + error; return false; }
        if (std::find(out.begin(), out.end(), file) == out.end()) out.push_back(std::move(file));
        return true;
    };
    if (!add(project.settings())) return false;
    for (const scene::Profile& profile : project.profiles()) if (!add(profile.settings)) return false;
    return true;
}

bool terrain_subject(Session& session, TerrainSubject& out, std::string& error) {
    if (session.playing()) { error = "terrain edits write chunk files: stop play first"; return false; }
    out.world = session.world_editing() != nullptr ? session.document(session.world_editing()->world) : session.active();
    if (out.world == nullptr || out.world->doc->kind() != scene::DocumentKind::World) { error = "terrain edits need the world document: world.open, scene.open or --scene <world>"; return false; }
    if (!out.world->doc->terrain().set) { error = "the world has no terrain block"; return false; }
    out.root = session.project()->resolved_root();
    return session.project()->scene_path(out.world->name, "", out.directory, error);
}

bool parse_terrain_region(const Value& v, tr::Polygon& out, std::string& error) { return parse_region(v, out, error); }
bool parse_terrain_rect(const Value& v, tr::Region& out, std::string& error) {
    error.clear();
    if (v.type() == Type::Object) for (const auto& [key, value] : v.as_object()) if (key != "x" && key != "z" && key != "width" && key != "depth") error = "unknown key " + key;
    if (error.empty() && v.type() == Type::Object && region_args(CommandArgs{v}, out, true, error)) return true;
    error = "rect: {x, z, width, depth} in global samples" + (error.empty() ? std::string() : "; " + error);
    return false;
}
const tr::GroundBaseline& ground_baseline(Session& session, const TerrainSubject& at) { return terrain_state(session, at).baseline; }

void apply_wide_edit(Session& session, const TerrainSubject& at, std::string title, tr::StrokeEdit edit, tr::GroundBaseline ground, std::vector<ChunkEdit> chunks,
                     std::function<void(Session&, const std::string&)> done) {
    struct Landing { std::shared_ptr<TerrainEffect> effect; std::string world; tr::GroundBaseline ground; std::vector<ChunkEdit> chunks; };
    const auto run = std::make_shared<Landing>();
    run->effect = std::make_shared<TerrainEffect>(session, at);
    run->effect->edit = std::move(edit);
    run->effect->wide = true;
    run->world = at.world->name;
    run->ground = std::move(ground);
    run->chunks = std::move(chunks);
    const bool beside = session.goes_beside({.client = true, .edits = true});  // else the command that runs calls the hooks
    const auto land = [run, done, beside](Session& s, const std::string& stopped, bool closing) {
        if (!stopped.empty()) { done(s, stopped); return; }
        TerrainSubject here;
        std::string error;
        std::vector<OpenDocument*> documents;
        if (closing) error = TerrainEffect::kCancelled;
        else if (terrain_subject(s, here, error) && here.world->doc.get() != run->effect->world) error = "the world was opened again meanwhile";
        else if (error.empty()) error = s.read_only_reason(run->world);
        for (ChunkEdit& c : run->chunks) {
            if (!error.empty()) break;
            if (c.read != nullptr) s.keep_read(c.document, std::move(c.read), std::move(c.issues));
            OpenDocument* const d = s.load_scene(c.document, true, error);
            if (d != nullptr) documents.push_back(d);
        }
        if (!error.empty()) {
            if (std::string back; !run->effect->write_files(false, back)) error += "; " + back;
            done(s, error);
            return;
        }
        if (beside) for (const SessionHook& h : session_hook_registry.all()) if (h.before_edit != nullptr) h.before_edit(s);
        const Session::EditMark began = s.edit_mark();
        terrain_state(s, here).baseline.merge(run->ground);
        run->effect->landed();
        bool stands = false;
        const scene::Result r = on_document(s, run->world, [&] {
            scene::Result one = s.apply(scene::cmd_batch({}), false, run->effect);
            stands = one.ok;
            for (std::size_t i = 0; i < documents.size() && one.ok; ++i) one = s.apply_joined(*documents[i], run->chunks[i].command, true);
            return one;
        });
        if (!r.ok) {
            run->effect->wide = false;
            error = r.reason;
            if (stands) { if (const scene::Result back = on_document(s, run->world, [&] { return s.undo(); }); !back.ok) error += "; " + back.reason; }
            else if (std::string back; !run->effect->undo(back)) error += "; " + back;
            done(s, error);
            return;
        }
        if (beside) for (const SessionHook& h : session_hook_registry.all()) if (h.after_edit != nullptr) h.after_edit(s, "terrain.copy", began);
        done(s, {});
    };
    if (run->effect->edit.tiles.empty() && run->effect->edit.files.empty()) { land(session, {}, false); return; }
    run->effect->write_beside(session, std::move(title), true, land, true);
}

CommandResult apply_terrain_edit(Session& session, const TerrainSubject& at, tr::StrokeEdit edit, std::vector<scene::Command> commands, Object extra) {
    auto effect = std::make_shared<TerrainEffect>(session, at, !commands.empty());
    effect->edit = std::move(edit);
    Array regions;
    for (const tr::TileDiff& tile : effect->edit.tiles) {
        const tr::SampleRect& r = tile.region;
        regions.emplace_back(Value(Object{{"chunk", Value(std::string(platform::file_name(tile.directory)))},
            {"region", Value(Array{Value(static_cast<std::int64_t>(r.x0)), Value(static_cast<std::int64_t>(r.z0)), Value(static_cast<std::int64_t>(r.x1)), Value(static_cast<std::int64_t>(r.z1))})}}));
    }
    std::string error;
    if (!commit(session, at, effect, error, std::move(commands))) return CommandResult::fail(error);
    extra.emplace_back("changed", Value(static_cast<std::int64_t>(effect->edit.changed)));
    extra.emplace_back("tiles", Value(std::move(regions)));
    return CommandResult::success(Value(std::move(extra)));
}

Value terrain_changes(const OpenDocument& document) {
    Array chunks;
    for (const auto& [chunk, states] : document.terrain_changes->chunks) {
        Array layers;
        for (const auto& [layer, state] : states) if (state.saved != state.current) layers.emplace_back(layer);
        if (!layers.empty()) chunks.emplace_back(Value(Object{{"chunk", Value(chunk)}, {"layers", Value(std::move(layers))}}));
    }
    return Value(std::move(chunks));
}

std::shared_ptr<MovedCheck> check_moved_objects(Session& session, std::string& error) {
    Subject at;
    if (!terrain_subject(session, at, error)) return nullptr;
    const auto ground = std::make_shared<tr::GroundCheck>();
    if (!ground->prepare(at.doc(), terrain_state(session, at).baseline, 0.01f, error, at.root, open_chunks(session))) return nullptr;
    const auto check = std::make_shared<MovedCheck>();
    const auto look = [ground, check] {
        core::Work work("Looking for objects whose ground moved", true);
        (void)ground->run(check->objects, check->error, [&](std::uint64_t done, std::uint64_t total) {
            if (check->of.exchange(total) != total || done == 0) work.step("Objects", done, total);
            check->looked = done;
            work.advance(done);
            platform::wake_events();
            return !check->cancel && !work.cancelled();
        });
        check->finished.store(true, std::memory_order_release);
        platform::wake_events();  // an editor without events sleeps
    };
    if (!jobs::started()) { look(); return check; }
    jobs::JobDesc job;
    job.name = "editor.terrain.moved";
    job.subsystem = "editor";
    job.background = true;
    job.fn = look;
    jobs::run(std::move(job));
    return check;
}

CommandResult writes_retry(Session& s, const CommandArgs& a) {
    TerrainUnsaved* kept = terrain_unsaved(s);
    if (kept == nullptr) return CommandResult::fail("no project");
    bool overwrite = a.flag("overwrite");
    const std::string scope = a.str("world");
    const std::vector<std::string> outside = kept->pending_outside(scope);
    if (!outside.empty() && !overwrite) {
        std::string names;
        for (std::size_t i = 0; i < outside.size() && i < 4; ++i) names += (i == 0 ? "" : ", ") + outside[i];
        if (outside.size() > 4) names += ", ... (" + std::to_string(outside.size()) + " files)";
        if (s.ask_overwrite && !s.asks_nobody()) {
            if (!s.ask_overwrite("Another program changed " + names + " since the last stroke. Keep the foreign files and write your strokes over them?"))
                return CommandResult::fail(std::string(kUnsavedCancelled));
            overwrite = true;
        }
    }
    FileTransactionHost host = s.file_host();
    host.refusal = nullptr;
    std::string error;
    if (!kept->retry(scope, host, overwrite, error)) return CommandResult::fail(error);
    const std::string kept_id = kept->take_kept();
    if (!kept_id.empty()) s.log(core::Severity::Info, "editor", "the replaced foreign terrain files are kept as " + kept_id + ": project.recover from=" + kept_id + " puts them back");
    s.touch("terrain-panel");
    Object out{{"retried", Value(true)}};
    if (!kept_id.empty()) out.emplace_back("kept", Value(kept_id));
    return CommandResult::success(Value(std::move(out)));
}

CommandResult writes_save_copies(Session& s, const CommandArgs& a) {
    TerrainUnsaved* kept = terrain_unsaved(s);
    if (kept == nullptr) return CommandResult::fail("no project");
    std::string folder_arg = a.str("folder");
    if (!folder_arg.empty()) {
        const bool absolute = folder_arg.starts_with("/") || folder_arg.starts_with("\\") || (folder_arg.size() > 2 && folder_arg[1] == ':');
        if (!absolute) {
            if (s.project() == nullptr) return CommandResult::fail("no project");
            std::string full, rel_error;
            if (!s.project()->resolved_root()->inside(folder_arg, full, rel_error)) return CommandResult::fail(rel_error);
            folder_arg = std::move(full);
        } else if (std::string error; !caller_path(s, "folder", std::string(folder_arg), Reach::Write, folder_arg, error)) {
            return CommandResult::fail(error);
        }
    }
    FileTransactionHost host = s.file_host();
    host.refusal = nullptr;
    std::string id, folder, error;
    std::vector<std::string> files;
    if (!kept->save_pending_copies(a.str("world"), host, folder_arg, id, folder, files, error)) return CommandResult::fail(error);
    s.log(core::Severity::Info, "editor", "pending terrain strokes saved as copies in " + folder + (id.empty() ? std::string() : " (kept " + id + ")"));
    Array list;
    for (const std::string& f : files) list.emplace_back(f);
    Object out{{"folder", Value(folder)}, {"count", Value(static_cast<std::int64_t>(files.size()))}, {"files", Value(std::move(list))}};
    if (!id.empty()) out.emplace_back("id", Value(id));
    return CommandResult::success(Value(std::move(out)));
}

constexpr CommandParam kWritesRetry[] = {
    {"world", "string", "world name to retry, empty for all worlds"},
    {"overwrite", "bool", "keep foreign on-disk files in kept storage and write pending strokes over them"},
};
constexpr CommandParam kWritesSaveCopies[] = {
    {"world", "string", "world name to copy, empty for all worlds"},
    {"folder", "string", "destination folder for the copies, relative to the project or absolute; defaults to a kept entry in the project cache"},
};

void link_terrain_editor_commands() noexcept {}
}

JAGE_EDITOR_COMMAND("terrain.raise", "Raise Terrain", "Terrain", "", "adds sculpt metres across global samples as one undo step", jage::editor::kBrush, &jage::editor::raise, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.lower", "Lower Terrain", "Terrain", "", "subtracts sculpt metres across global samples as one undo step", jage::editor::kBrush, &jage::editor::lower, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.smooth", "Smooth Terrain", "Terrain", "", "blends towards the immutable 3 x 3 global sample mean", jage::editor::kSmooth, &jage::editor::smooth, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.flatten", "Flatten Terrain", "Terrain", "", "blends terrain towards height or a plane in metres (both, cut or fill)", jage::editor::kFlatten, &jage::editor::flatten, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.ramp", "Ramp Terrain", "Terrain", "", "blends terrain to the segment between two global sample positions and heights", jage::editor::kRamp, &jage::editor::ramp, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.noise", "Noise Terrain", "Terrain", "", "adds deterministic integer-hashed noise in metres", jage::editor::kNoise, &jage::editor::noise, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.stamp", "Stamp Terrain", "Terrain", "", "blends terrain to a height patch addressed in global samples", jage::editor::kStamp, &jage::editor::stamp, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.restore", "Restore Terrain", "Terrain", "", "clears the sculpt layer inside the brush region", jage::editor::kBrush, &jage::editor::restore, true, true, true, None);

JAGE_EDITOR_COMMAND("terrain.paint", "Paint Terrain", "Terrain", "", "lays a world layer over the quads under the brush by its weight, soft at the edge", jage::editor::kPaint, &jage::editor::paint, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.hole", "Cut or Restore Terrain Holes", "Terrain", "", "cuts or restores per-quad holes across chunk borders", jage::editor::kHole, &jage::editor::hole, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.palette", "Terrain Palette", "Terrain", "", "lists the world's terrain layer names in index order", jage::editor::kNone, &jage::editor::palette_info, true, true, false, None);
JAGE_EDITOR_COMMAND("terrain.layer.add", "Add Terrain Layer", "Terrain", "", "appends a named layer to the world's terrain palette, up to 255 entries", jage::editor::kName, &jage::editor::layer_add, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.layer.remove", "Remove Terrain Layer", "Terrain", "", "refuses a used index with quad and tile counts; remaps indices above an unused entry", jage::editor::kIndex, &jage::editor::layer_remove, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.layer.reorder", "Reorder Terrain Palette", "Terrain", "", "remaps every tile's paint and the palette together as one undo step", jage::editor::kOrder, &jage::editor::layer_reorder, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.layer.mask", "Terrain Layer Mask", "Terrain", "", "reads or edits a layer's mask, its relief's depth and the table's height blend in one undo step", jage::editor::kLayerMask, &jage::editor::layer_mask, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.layer.material", "Set Terrain Layer Material", "Terrain", "", "sets the physics material a world terrain layer's painted quads collide and sound with, one undo step", jage::editor::kLayerMaterial, &jage::editor::layer_material, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.layer.rename", "Rename Terrain Layer", "Terrain", "", "renames a terrain palette entry in the world block, one undo step", jage::editor::kRename, &jage::editor::layer_rename, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.apply", "Apply Terrain Changes", "Terrain", "", "validates terrain, lists changed chunk derivations and entities whose ground moved in this session", jage::editor::kApply, &jage::editor::apply_changes, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.drop", "Drop to Terrain", "Terrain", "", "places selected entities from chunk documents on the authored surface as one undo step", jage::editor::kDrop, &jage::editor::drop, true, true, true, None);

JAGE_EDITOR_COMMAND("terrain.region.export", "Export Terrain Region", "Terrain", "", "exports a rectangle of global samples to a heightmap and its sidecar", jage::editor::kRegionExport, &jage::editor::region_export, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.region.import", "Import Terrain Region", "Terrain", "", "imports a checked heightmap into sculpt as one undo step", jage::editor::kRegionImport, &jage::editor::region_import, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.stamp.import", "Import Terrain Stamp", "Terrain", "", "stamps a heightmap with position, quarter-turn rotation, scale and blend as one undo step", jage::editor::kStampImport, &jage::editor::stamp_import, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.changes", "Terrain Changes", "Terrain", "", "lists chunks with terrain edits since open or save, by layer", jage::editor::kChanges, &jage::editor::changes, true, true, false, None);
JAGE_EDITOR_COMMAND("terrain.writes.retry", "Retry Terrain Writes", "Terrain", "", "retries pending terrain disk writes that failed; with overwrite keeps foreign edits first", jage::editor::kWritesRetry, &jage::editor::writes_retry, true, false, false, None);
JAGE_EDITOR_COMMAND("terrain.writes.save_copies", "Save Pending Terrain Strokes as Copies", "Terrain", "", "writes pending or failed terrain stroke files to a kept entry or folder", jage::editor::kWritesSaveCopies, &jage::editor::writes_save_copies, true, false, false, None);
