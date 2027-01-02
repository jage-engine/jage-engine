#include "cli_args.hpp"
#include "jage/editor/mcp.hpp"

#include <algorithm>
#include <ranges>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <iterator>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>
#include <string>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/launch.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
constexpr std::string_view kProtocolVersion = "2025-06-18";

Value text_content(std::string_view text) { Object c; c.emplace_back("type", Value("text")); c.emplace_back("text", Value(std::string(text))); Array a; a.emplace_back(Value(std::move(c))); return Value(std::move(a)); }
Value error_response(const Value& id, int code, std::string_view message) { Object e; e.emplace_back("code", Value(static_cast<std::int64_t>(code))); e.emplace_back("message", Value(std::string(message))); Object r; r.emplace_back("jsonrpc", Value("2.0")); r.emplace_back("id", id); r.emplace_back("error", Value(std::move(e))); return Value(std::move(r)); }
Value result_response(const Value& id, Value result) { Object r; r.emplace_back("jsonrpc", Value("2.0")); r.emplace_back("id", id); r.emplace_back("result", std::move(result)); return Value(std::move(r)); }
std::string one_line(const Value& v) { std::string s = core::json::write(v); std::string out; out.reserve(s.size()); bool in_string = false, escape = false; for (const char c : s) { if (in_string) { out.push_back(c); if (escape) escape = false; else if (c == '\\') escape = true; else if (c == '"') in_string = false; continue; } if (c == '"') { in_string = true; out.push_back(c); continue; } if (c == '\n' || c == '\r') continue; if (c == ' ' && !out.empty() && (out.back() == ' ' || out.back() == '{' || out.back() == '[' || out.back() == ',' || out.back() == ':')) continue; if ((c == '}' || c == ']') && !out.empty() && out.back() == ' ') out.pop_back(); out.push_back(c); } return out; }

// Every editor command's class on the debug channel, sorted by name; a tool missing here is full surface.
using ChannelEntry = ChannelClassEntry;
constexpr ChannelEntry kChannelClasses[] = {
    {"ambient.trilight", ChannelClass::Checked, "", ""},
    {"anim.avatar.get", ChannelClass::Checked, "", ""},
    {"anim.avatar.new", ChannelClass::Checked, "", ""},
    {"anim.avatar.ragdoll", ChannelClass::Checked, "", ""},
    {"anim.avatar.set_slot", ChannelClass::Checked, "", ""},
    {"anim.clip.add_event", ChannelClass::Checked, "", ""},
    {"anim.clip.add_marker", ChannelClass::Checked, "", ""},
    {"anim.clip.check", ChannelClass::Checked, "", ""},
    {"anim.clip.find_contacts", ChannelClass::Checked, "", ""},
    {"anim.clip.get", ChannelClass::Checked, "", ""},
    {"anim.clip.remove_contact", ChannelClass::Checked, "", ""},
    {"anim.clip.remove_event", ChannelClass::Checked, "", ""},
    {"anim.clip.remove_warp", ChannelClass::Checked, "", ""},
    {"anim.clip.retarget", ChannelClass::Checked, "", ""},
    {"anim.clip.set_contact", ChannelClass::Checked, "", ""},
    {"anim.clip.set_warp", ChannelClass::Checked, "", ""},
    {"anim.clip.solve", ChannelClass::Checked, "", ""},
    {"anim.constraint.activate", ChannelClass::Open, "", ""},
    {"anim.constraint.zero", ChannelClass::Open, "", ""},
    {"anim.graph.add_blend_clip", ChannelClass::Checked, "", ""},
    {"anim.graph.add_layer", ChannelClass::Checked, "", ""},
    {"anim.graph.add_machine", ChannelClass::Checked, "", ""},
    {"anim.graph.add_parameter", ChannelClass::Checked, "", ""},
    {"anim.graph.add_part", ChannelClass::Checked, "", ""},
    {"anim.graph.add_state", ChannelClass::Checked, "", ""},
    {"anim.graph.add_transition", ChannelClass::Checked, "", ""},
    {"anim.graph.blend", ChannelClass::Checked, "", ""},
    {"anim.graph.discard", ChannelClass::Checked, "", ""},
    {"anim.graph.get", ChannelClass::Checked, "", ""},
    {"anim.graph.keep", ChannelClass::Checked, "", ""},
    {"anim.graph.move_layer", ChannelClass::Checked, "", ""},
    {"anim.graph.move_part", ChannelClass::Checked, "", ""},
    {"anim.graph.new", ChannelClass::Checked, "", ""},
    {"anim.graph.preview", ChannelClass::Checked, "out", "writes the file it is given wherever it names it"},
    {"anim.graph.remove_blend_clip", ChannelClass::Checked, "", ""},
    {"anim.graph.remove_layer", ChannelClass::Checked, "", ""},
    {"anim.graph.remove_machine", ChannelClass::Checked, "", ""},
    {"anim.graph.remove_parameter", ChannelClass::Checked, "", ""},
    {"anim.graph.remove_part", ChannelClass::Checked, "", ""},
    {"anim.graph.remove_state", ChannelClass::Checked, "", ""},
    {"anim.graph.remove_transition", ChannelClass::Checked, "", ""},
    {"anim.graph.set_blend", ChannelClass::Checked, "", ""},
    {"anim.graph.set_blend_clip", ChannelClass::Checked, "", ""},
    {"anim.graph.set_layer", ChannelClass::Checked, "", ""},
    {"anim.graph.set_machine", ChannelClass::Checked, "", ""},
    {"anim.graph.set_parameter", ChannelClass::Checked, "", ""},
    {"anim.graph.set_part", ChannelClass::Checked, "", ""},
    {"anim.graph.set_state", ChannelClass::Checked, "", ""},
    {"anim.graph.set_transition", ChannelClass::Checked, "", ""},
    {"anim.hands.catalog", ChannelClass::Checked, "", ""},
    {"anim.hands.import", ChannelClass::Checked, "", ""},
    {"anim.ik.bake", ChannelClass::Checked, "", ""},
    {"anim.ik.list", ChannelClass::Open, "", ""},
    {"anim.lipsync.bake", ChannelClass::Checked, "", ""},
    {"anim.live", ChannelClass::Open, "", ""},
    {"anim.modifier.add_part", ChannelClass::Checked, "", ""},
    {"anim.modifier.break_off", ChannelClass::Checked, "", ""},
    {"anim.modifier.get", ChannelClass::Checked, "", ""},
    {"anim.modifier.kinds", ChannelClass::Open, "", ""},
    {"anim.modifier.move_part", ChannelClass::Checked, "", ""},
    {"anim.modifier.new", ChannelClass::Checked, "", ""},
    {"anim.modifier.preview", ChannelClass::Checked, "out", "writes the file it is given wherever it names it"},
    {"anim.modifier.put", ChannelClass::Checked, "", ""},
    {"anim.modifier.react", ChannelClass::Checked, "", ""},
    {"anim.modifier.remove_part", ChannelClass::Checked, "", ""},
    {"anim.modifier.set", ChannelClass::Checked, "", ""},
    {"anim.modifier.set_part", ChannelClass::Checked, "", ""},
    {"anim.modifier.set_value", ChannelClass::Checked, "", ""},
    {"anim.modifier.strength", ChannelClass::Open, "", ""},
    {"anim.modifier.take", ChannelClass::Open, "", ""},
    {"anim.modifier.together", ChannelClass::Open, "", ""},
    {"anim.modifier.use", ChannelClass::Checked, "", ""},
    {"anim.modifier.uses", ChannelClass::Checked, "", ""},
    {"anim.play", ChannelClass::Open, "", ""},
    {"anim.pose", ChannelClass::Checked, "", ""},
    {"anim.posedb.add_clip", ChannelClass::Checked, "", ""},
    {"anim.posedb.build", ChannelClass::Checked, "", ""},
    {"anim.posedb.get", ChannelClass::Checked, "", ""},
    {"anim.posedb.new", ChannelClass::Checked, "", ""},
    {"anim.posedb.remove_clip", ChannelClass::Checked, "", ""},
    {"anim.posedb.set_tags", ChannelClass::Checked, "", ""},
    {"anim.ragdoll.get", ChannelClass::Checked, "", ""},
    {"anim.ragdoll.set", ChannelClass::Checked, "", ""},
    {"anim.redo", ChannelClass::Checked, "", ""},
    {"anim.rewind.back", ChannelClass::Open, "", ""},
    {"anim.rewind.cut_back", ChannelClass::Open, "", ""},
    {"anim.rewind.cut_forward", ChannelClass::Open, "", ""},
    {"anim.rewind.forward", ChannelClass::Open, "", ""},
    {"anim.rewind.get", ChannelClass::Open, "", ""},
    {"anim.rewind.live", ChannelClass::Open, "", ""},
    {"anim.rewind.open", ChannelClass::Checked, "", ""},
    {"anim.rewind.save", ChannelClass::Checked, "", ""},
    {"anim.rewind.show", ChannelClass::Open, "", ""},
    {"anim.rewind.watch", ChannelClass::Open, "", ""},
    {"anim.set", ChannelClass::Open, "", ""},
    {"anim.shape.set", ChannelClass::Checked, "", ""},
    {"anim.undo", ChannelClass::Checked, "", ""},
    {"annotate.attach", ChannelClass::Open, "", ""},
    {"annotate.capture", ChannelClass::Full, "", "starts a second jage process"},
    {"annotate.discard", ChannelClass::Open, "", ""},
    {"annotate.import", ChannelClass::Full, "", "imports packages from outside the project"},
    {"annotate.jump_camera", ChannelClass::Open, "", ""},
    {"annotate.list", ChannelClass::Open, "", ""},
    {"annotate.match", ChannelClass::Open, "", ""},
    {"annotate.open", ChannelClass::Open, "", ""},
    {"annotate.promote", ChannelClass::Open, "", ""},
    {"annotate.recapture", ChannelClass::Full, "", "starts a second jage process"},
    {"annotate.redo", ChannelClass::Open, "", ""},
    {"annotate.resolve", ChannelClass::Open, "", ""},
    {"annotate.save", ChannelClass::Open, "", ""},
    {"annotate.share", ChannelClass::Open, "", ""},
    {"annotate.show", ChannelClass::Open, "", ""},
    {"annotate.tool", ChannelClass::Open, "", ""},
    {"annotate.undo", ChannelClass::Open, "", ""},
    {"app.get", ChannelClass::Open, "", ""},
    {"app.set", ChannelClass::Checked, "", ""},
    {"ar.station.add", ChannelClass::Open, "", ""},
    {"ar.station.move", ChannelClass::Open, "", ""},
    {"ar.station.remove", ChannelClass::Open, "", ""},
    {"ar.stations", ChannelClass::Open, "", ""},
    {"asset.delete", ChannelClass::Checked, "", ""},
    {"asset.derive", ChannelClass::Checked, "", ""},
    {"asset.document.delete", ChannelClass::Checked, "", ""},
    {"asset.document.rename", ChannelClass::Checked, "", ""},
    {"asset.duplicate", ChannelClass::Checked, "", ""},
    {"asset.export", ChannelClass::Full, "", "writes copies of the project's files into a folder anywhere on disk"},
    {"asset.folder.new", ChannelClass::Checked, "", ""},
    {"asset.import", ChannelClass::Full, "", "copies the files it is given wherever they are on disk"},
    {"asset.list", ChannelClass::Open, "", ""},
    {"asset.move", ChannelClass::Checked, "", ""},
    {"asset.new_id", ChannelClass::Checked, "", ""},
    {"asset.place", ChannelClass::Checked, "", ""},
    {"asset.rename", ChannelClass::Checked, "", ""},
    {"asset.report", ChannelClass::Checked, "", ""},
    {"asset.reveal", ChannelClass::Full, "", "opens a window of the system's file manager"},
    {"asset.scan", ChannelClass::Open, "", ""},
    {"asset.scene.new", ChannelClass::Checked, "", ""},
    {"asset.settings", ChannelClass::Checked, "", ""},
    {"asset.settings.set", ChannelClass::Checked, "", ""},
    {"asset.show", ChannelClass::Open, "", ""},
    {"asset.users", ChannelClass::Open, "", ""},
    {"asset.view", ChannelClass::Open, "", ""},
    {"asset.why", ChannelClass::Open, "", ""},
    {"audio.audition", ChannelClass::Open, "", ""},
    {"audio.bus.define", ChannelClass::Checked, "", ""},
    {"audio.bus.remove", ChannelClass::Checked, "", ""},
    {"audio.bus.set", ChannelClass::Open, "", ""},
    {"audio.capture", ChannelClass::Full, "", "writes the file it is given wherever it names it"},
    {"audio.chain.save", ChannelClass::Checked, "", ""},
    {"audio.content.add", ChannelClass::Checked, "", ""},
    {"audio.effect.define", ChannelClass::Checked, "", ""},
    {"audio.effect.move", ChannelClass::Checked, "", ""},
    {"audio.effect.remove", ChannelClass::Checked, "", ""},
    {"audio.effect.set", ChannelClass::Open, "", ""},
    {"audio.environment", ChannelClass::Open, "", ""},
    {"audio.environment.overlay", ChannelClass::Open, "", ""},
    {"audio.group.new", ChannelClass::Checked, "", ""},
    {"audio.group.save", ChannelClass::Checked, "", ""},
    {"audio.ir.info", ChannelClass::Open, "", ""},
    {"audio.mixer.save", ChannelClass::Checked, "", ""},
    {"audio.music", ChannelClass::Open, "", ""},
    {"audio.parameters", ChannelClass::Open, "", ""},
    {"audio.play", ChannelClass::Open, "", ""},
    {"audio.room.resolve", ChannelClass::Open, "", ""},
    {"audio.snapshot", ChannelClass::Open, "", ""},
    {"audio.snapshot.define", ChannelClass::Checked, "", ""},
    {"audio.soundscape", ChannelClass::Open, "", ""},
    {"audio.stats", ChannelClass::Open, "", ""},
    {"audio.stop", ChannelClass::Open, "", ""},
    {"audio.surface.at", ChannelClass::Open, "", ""},
    {"audio.surface.define", ChannelClass::Checked, "", ""},
    {"audio.surface.list", ChannelClass::Open, "", ""},
    {"audio.surface.play", ChannelClass::Open, "", ""},
    {"audio.surface.remove", ChannelClass::Checked, "", ""},
    {"audio.track.save", ChannelClass::Checked, "", ""},
    {"audio.window", ChannelClass::Checked, "", ""},
    {"audio.zone.resolve", ChannelClass::Open, "", ""},
    {"blender.open", ChannelClass::Full, "", "starts Blender"},
    {"build.and-run", ChannelClass::Full, "", "starts jage build, which writes the build folder it is given and installs and starts the app on a device"},
    {"build.estimate", ChannelClass::Checked, "out shipped", "reads the build folder or shipped index it is given wherever it names it"},
    {"build.layout", ChannelClass::Checked, "out shipped", "reads the build folder or shipped index it is given wherever it names it"},
    {"build.run", ChannelClass::Full, "", "starts the build's tools and writes the build folder it is given"},
    {"build.scenes", ChannelClass::Checked, "", ""},
    {"build.ship", ChannelClass::Full, "", "writes the shipped index it is given wherever it names it"},
    {"build.textures_by_path", ChannelClass::Checked, "", ""},
    {"buoyant.add", ChannelClass::Open, "", ""},
    {"cache.clear", ChannelClass::Full, "", "deletes files of the project's cache, and no undo brings them back"},
    {"camera.preview", ChannelClass::Open, "", ""},
    {"camera.rig", ChannelClass::Checked, "", ""},
    {"character.add", ChannelClass::Checked, "", ""},
    {"character.volume", ChannelClass::Checked, "", ""},
    {"cloth.fit", ChannelClass::Checked, "", ""},
    {"cloth.new", ChannelClass::Checked, "", ""},
    {"cloth.paint", ChannelClass::Checked, "", ""},
    {"cloth.preview", ChannelClass::Checked, "", ""},
    {"cloth.set", ChannelClass::Checked, "", ""},
    {"color.eyedropper", ChannelClass::Open, "", ""},
    {"color.recent", ChannelClass::Open, "", ""},
    {"color.sample", ChannelClass::Open, "", ""},
    {"color.set", ChannelClass::Open, "", ""},
    {"component.add", ChannelClass::Checked, "", ""},
    {"component.copy", ChannelClass::Open, "", ""},
    {"component.move_down", ChannelClass::Open, "", ""},
    {"component.move_up", ChannelClass::Open, "", ""},
    {"component.paste_new", ChannelClass::Open, "", ""},
    {"component.paste_values", ChannelClass::Open, "", ""},
    {"component.remove", ChannelClass::Open, "", ""},
    {"component.reset", ChannelClass::Open, "", ""},
    {"component.types", ChannelClass::Open, "", ""},
    {"console.clear", ChannelClass::Open, "", ""},
    {"console.copy", ChannelClass::Full, "", "writes the person's clipboard"},
    {"console.list", ChannelClass::Open, "", ""},
    {"console.open", ChannelClass::Full, "", "starts the IDE"},
    {"console.select", ChannelClass::Open, "", ""},
    {"console.view", ChannelClass::Open, "", ""},
    {"crash.list", ChannelClass::Full, "", "reads the crash reports of this machine outside the project"},
    {"crash.reveal", ChannelClass::Full, "", "names a crash report of this machine outside the project"},
    {"crash.show", ChannelClass::Full, "", "reads a crash report of this machine outside the project"},
    {"csg.bake", ChannelClass::Checked, "", ""},
    {"csg.brush.create", ChannelClass::Open, "", ""},
    {"csg.brush.operation", ChannelClass::Open, "", ""},
    {"csg.brush.order", ChannelClass::Open, "", ""},
    {"csg.collider", ChannelClass::Open, "", ""},
    {"csg.combine.create", ChannelClass::Open, "", ""},
    {"csg.export", ChannelClass::Checked, "", ""},
    {"csg.info", ChannelClass::Open, "", ""},
    {"csg.rebuild", ChannelClass::Open, "", ""},
    {"csg.snap", ChannelClass::Open, "", ""},
    {"debug.targets", ChannelClass::Full, "", "connects to the user's other processes with the tokens of their discovery files"},
    {"decal.crop", ChannelClass::Open, "", ""},
    {"decal.pivot", ChannelClass::Open, "", ""},
    {"decal.scale", ChannelClass::Open, "", ""},
    {"device.list", ChannelClass::Full, "", "starts the machine's adb from the SDK folder it is given and reads a project folder wherever it names it"},
    {"diffusion.get", ChannelClass::Checked, "", ""},
    {"diffusion.new", ChannelClass::Checked, "", ""},
    {"diffusion.set", ChannelClass::Checked, "", ""},
    {"doctor.fix", ChannelClass::Full, "", "installs an export package from a feed, or a platform module's parts from their sources with a licence on record, outside the project"},
    {"doctor.run", ChannelClass::Full, "", "starts the machine's tools and reads feeds, the export home and paths outside the project"},
    {"edit.redo", ChannelClass::Open, "", ""},
    {"edit.undo", ChannelClass::Open, "", ""},
    {"edit.undo_limit", ChannelClass::Full, "", "writes the user's editor state"},
    {"editor.restart", ChannelClass::Checked, "engine", "starts the program it names"},
    {"engine.part.install", ChannelClass::Full, "", "downloads and installs parts of the engine outside the project"},
    {"engine.part.list", ChannelClass::Full, "", "reads the installed engine outside the project"},
    {"engine.part.remove", ChannelClass::Full, "", "removes files of the installed engine outside the project"},
    {"entity.copy", ChannelClass::Open, "", ""},
    {"entity.create", ChannelClass::Open, "", ""},
    {"entity.cut", ChannelClass::Open, "", ""},
    {"entity.delete", ChannelClass::Open, "", ""},
    {"entity.duplicate", ChannelClass::Open, "", ""},
    {"entity.group", ChannelClass::Open, "", ""},
    {"entity.move", ChannelClass::Open, "", ""},
    {"entity.paste", ChannelClass::Open, "", ""},
    {"entity.rename", ChannelClass::Open, "", ""},
    {"entity.reparent", ChannelClass::Open, "", ""},
    {"entity.show", ChannelClass::Open, "", ""},
    {"entity.to_scene", ChannelClass::Open, "", ""},
    {"environment.get", ChannelClass::Open, "", ""},
    {"environment.set", ChannelClass::Checked, "", ""},
    {"event.list", ChannelClass::Open, "", ""},
    {"export.install", ChannelClass::Full, "", "downloads and installs an export package outside the project with token and key files"},
    {"export.platforms", ChannelClass::Full, "", "reads export feeds over the network with token and key files"},
    {"export.remove", ChannelClass::Full, "", "removes an installed export package outside the project"},
    {"extension.disable", ChannelClass::Full, "", "stops an editor extension of the project"},
    {"extension.enable", ChannelClass::Full, "", "starts an editor extension of the project"},
    {"extension.forget", ChannelClass::Full, "", "removes an accepted editor author"},
    {"extension.install", ChannelClass::Full, "", "installs a signed editor package in the user folder"},
    {"extension.keygen", ChannelClass::Full, "", "creates an editor signing key"},
    {"extension.keys", ChannelClass::Full, "", "lists the user's editor authors"},
    {"extension.list", ChannelClass::Open, "", ""},
    {"extension.pack", ChannelClass::Full, "", "signs an editor package and writes an archive or a feed"},
    {"extension.remove", ChannelClass::Full, "", "removes a package from the user folder"},
    {"extension.required", ChannelClass::Open, "", ""},
    {"extension.trust", ChannelClass::Full, "", "changes the choice to compile and run editor extensions for this project"},
    {"game.configure", ChannelClass::Open, "", ""},
    {"game.cut_camera", ChannelClass::Open, "", ""},
    {"game.focus", ChannelClass::Open, "", ""},
    {"game.key", ChannelClass::Open, "", ""},
    {"game.pick", ChannelClass::Open, "", ""},
    {"game.pointer", ChannelClass::Open, "", ""},
    {"game.preset.add", ChannelClass::Open, "", ""},
    {"game.preset.remove", ChannelClass::Open, "", ""},
    {"game.presets", ChannelClass::Open, "", ""},
    {"game.render", ChannelClass::Checked, "", ""},
    {"game.status", ChannelClass::Open, "", ""},
    {"game.text", ChannelClass::Open, "", ""},
    {"geo.convert", ChannelClass::Open, "", ""},
    {"geo.direct", ChannelClass::Open, "", ""},
    {"geo.horizon", ChannelClass::Open, "", ""},
    {"geo.inverse", ChannelClass::Open, "", ""},
    {"geo.los", ChannelClass::Open, "", ""},
    {"geo.origin", ChannelClass::Open, "", ""},
    {"geo.place", ChannelClass::Open, "", ""},
    {"geo.tile", ChannelClass::Open, "", ""},
    {"gizmo.drag", ChannelClass::Open, "", ""},
    {"gizmo.icons", ChannelClass::Open, "", ""},
    {"gizmo.light.drag", ChannelClass::Open, "", ""},
    {"gizmo.light.pick", ChannelClass::Open, "", ""},
    {"gizmo.list", ChannelClass::Open, "", ""},
    {"gizmo.pick", ChannelClass::Open, "", ""},
    {"help.about", ChannelClass::Open, "", ""},
    {"help.commands", ChannelClass::Open, "", ""},
    {"help.licences", ChannelClass::Full, "", "opens a text of the engine outside the project in the system's viewer"},
    {"help.logs", ChannelClass::Full, "", "names the editor's log files outside the project"},
    {"help.manual", ChannelClass::Full, "", "reads the engine's manual pages outside the project and opens one in the system's browser"},
    {"hierarchy.reveal", ChannelClass::Open, "", ""},
    {"hlod.bake", ChannelClass::Checked, "", ""},
    {"impostor.bake", ChannelClass::Checked, "", ""},
    {"impostor.capture", ChannelClass::Checked, "", ""},
    {"impostor.inspect", ChannelClass::Checked, "out", "writes the folder it is given wherever it names it"},
    {"impostor.preview", ChannelClass::Checked, "", ""},
    {"impostor.switch", ChannelClass::Checked, "", ""},
    {"inspector.fold", ChannelClass::Open, "", ""},
    {"inspector.invoke", ChannelClass::Full, "", "runs a button's method in the game's loaded code"},
    {"inspector.layout", ChannelClass::Open, "", ""},
    {"inspector.lock", ChannelClass::Open, "", ""},
    {"inspector.pickers", ChannelClass::Open, "", ""},
    {"inspector.read", ChannelClass::Full, "", "builds the project's Inspector sections"},
    {"inspector.select_reference", ChannelClass::Open, "", ""},
    {"inspector.tab", ChannelClass::Open, "", ""},
    {"inspector.window", ChannelClass::Open, "", ""},
    {"inspector.windows", ChannelClass::Open, "", ""},
    {"keys.apply", ChannelClass::Checked, "scope=personal", "can read personal presets"},
    {"keys.detach", ChannelClass::Checked, "", ""},
    {"keys.export", ChannelClass::Checked, "scope=personal", "can read personal presets"},
    {"keys.favorite", ChannelClass::Full, "", "writes personal favorites"},
    {"keys.import", ChannelClass::Checked, "scope=personal", "can write personal presets"},
    {"keys.list", ChannelClass::Full, "", "reads personal presets"},
    {"keys.open", ChannelClass::Open, "", ""},
    {"keys.save", ChannelClass::Checked, "scope=personal", "can write personal presets"},
    {"launcher.open", ChannelClass::Full, "", "starts the configured launcher, a program outside the project"},
    {"layout.load", ChannelClass::Open, "", ""},
    {"layout.reset", ChannelClass::Open, "", ""},
    {"layout.save", ChannelClass::Open, "", ""},
    {"library.import", ChannelClass::Full, "", "reads a library folder or fetches from a library over the network, and writes the pack into the project"},
    {"loc.add_language", ChannelClass::Checked, "", ""},
    {"loc.create", ChannelClass::Checked, "", ""},
    {"loc.export", ChannelClass::Checked, "", ""},
    {"loc.import", ChannelClass::Checked, "", ""},
    {"loc.remove", ChannelClass::Checked, "", ""},
    {"loc.remove_language", ChannelClass::Checked, "", ""},
    {"loc.rename", ChannelClass::Checked, "", ""},
    {"loc.set", ChannelClass::Checked, "", ""},
    {"loc.status", ChannelClass::Checked, "", ""},
    {"loc.validate", ChannelClass::Checked, "", ""},
    {"loc.voice.bind", ChannelClass::Checked, "", ""},
    {"loc.voice.play", ChannelClass::Checked, "", ""},
    {"loc.voice.report", ChannelClass::Checked, "", ""},
    {"loc.voice.scan", ChannelClass::Checked, "", ""},
    {"loc.voice.track", ChannelClass::Checked, "", ""},
    {"material.assign", ChannelClass::Checked, "", ""},
    {"material.get", ChannelClass::Checked, "", ""},
    {"material.inspect", ChannelClass::Checked, "", ""},
    {"material.new", ChannelClass::Checked, "", ""},
    {"material.preview", ChannelClass::Checked, "out", "writes the file it is given wherever it names it"},
    {"material.set", ChannelClass::Checked, "", ""},
    {"material.shaders", ChannelClass::Open, "", ""},
    {"memory.show", ChannelClass::Open, "", ""},
    {"model.import", ChannelClass::Full, "", "reads the model file it is given wherever it names it and opens a file picker"},
    {"model.place", ChannelClass::Checked, "", ""},
    {"nav.agent.add", ChannelClass::Open, "", ""},
    {"nav.area.set", ChannelClass::Open, "", ""},
    {"nav.bake", ChannelClass::Open, "", ""},
    {"nav.info", ChannelClass::Open, "", ""},
    {"nav.link.add", ChannelClass::Open, "", ""},
    {"nav.link.set", ChannelClass::Open, "", ""},
    {"nav.modifier.add", ChannelClass::Open, "", ""},
    {"nav.obstacle.add", ChannelClass::Open, "", ""},
    {"nav.path", ChannelClass::Open, "", ""},
    {"nav.profile.set", ChannelClass::Open, "", ""},
    {"nav.raycast", ChannelClass::Open, "", ""},
    {"nav.sample", ChannelClass::Open, "", ""},
    {"nav.view", ChannelClass::Open, "", ""},
    {"nav.volume.add", ChannelClass::Open, "", ""},
    {"net.client", ChannelClass::Open, "", ""},
    {"net.corrections", ChannelClass::Open, "", ""},
    {"net.inspect", ChannelClass::Open, "", ""},
    {"net.play", ChannelClass::Open, "", ""},
    {"net.simulate", ChannelClass::Open, "", ""},
    {"net.status", ChannelClass::Open, "", ""},
    {"net.view", ChannelClass::Open, "", ""},
    {"object.create", ChannelClass::Checked, "", ""},
    {"object.why", ChannelClass::Open, "", ""},
    {"ocean.add", ChannelClass::Open, "", ""},
    {"operation.cancel", ChannelClass::Full, "", "ends a child the editor started, an install or a build of any project"},
    {"operation.list", ChannelClass::Full, "", "names the programs and folders of the installs and builds the editor runs"},
    {"operation.wait", ChannelClass::Full, "", "returns the result of an install or a build, its folders outside the project"},
    {"package.add", ChannelClass::Full, "", "reads feeds over the network or runs git, and writes the package store outside the project"},
    {"package.info", ChannelClass::Full, "", "reads feeds over the network, the package store and the archive or folder it is given wherever it names it"},
    {"package.link", ChannelClass::Full, "", "takes a package from the folder it is given wherever it names it"},
    {"package.list", ChannelClass::Full, "", "reads the package store and linked folders outside the project"},
    {"package.outdated", ChannelClass::Full, "", "reads feeds over the network with token and key files"},
    {"package.remove", ChannelClass::Full, "", "starts jage in a new process and reads the package store outside the project"},
    {"package.resolve", ChannelClass::Full, "", "reads feeds over the network or runs git, and writes the package store outside the project"},
    {"package.restore", ChannelClass::Full, "", "downloads packages over the network into the package store outside the project"},
    {"package.search", ChannelClass::Full, "", "reads feeds over the network with token and key files"},
    {"package.unlink", ChannelClass::Full, "", "starts jage in a new process and reads the package store outside the project"},
    {"package.update", ChannelClass::Full, "", "reads feeds over the network or runs git, and writes the package store outside the project"},
    {"package.verify", ChannelClass::Full, "", "reads the package store outside the project"},
    {"paint.again", ChannelClass::Open, "", ""},
    {"paint.erase", ChannelClass::Open, "", ""},
    {"paint.palette", ChannelClass::Checked, "", ""},
    {"paint.replace", ChannelClass::Open, "", ""},
    {"paint.stroke", ChannelClass::Open, "", ""},
    {"paint.thin", ChannelClass::Open, "", ""},
    {"panel.maximise", ChannelClass::Open, "", ""},
    {"panel.orbit", ChannelClass::Full, "", "turns the camera in a project window or Scene view overlay"},
    {"panel.read", ChannelClass::Full, "", "reads a project window or Scene view overlay"},
    {"physics.body.add", ChannelClass::Open, "", ""},
    {"physics.collider.add", ChannelClass::Open, "", ""},
    {"physics.drop", ChannelClass::Open, "", ""},
    {"physics.info", ChannelClass::Open, "", ""},
    {"physics.joint.add", ChannelClass::Open, "", ""},
    {"physics.material.at", ChannelClass::Open, "", ""},
    {"physics.material.define", ChannelClass::Checked, "", ""},
    {"physics.material.list", ChannelClass::Open, "", ""},
    {"physics.material.migrate", ChannelClass::Checked, "", ""},
    {"physics.material.remove", ChannelClass::Checked, "", ""},
    {"physics.raycast", ChannelClass::Open, "", ""},
    {"play.changes", ChannelClass::Open, "", ""},
    {"play.debug_code", ChannelClass::Open, "", ""},
    {"play.from_view", ChannelClass::Open, "", ""},
    {"play.keep", ChannelClass::Open, "", ""},
    {"play.pause", ChannelClass::Open, "", ""},
    {"play.scene", ChannelClass::Checked, "", ""},
    {"play.start", ChannelClass::Open, "", ""},
    {"play.start_anyway", ChannelClass::Open, "", ""},
    {"play.status", ChannelClass::Open, "", ""},
    {"play.step", ChannelClass::Open, "", ""},
    {"play.stop", ChannelClass::Open, "", ""},
    {"player.protocol.summary", ChannelClass::Full, "", "reads the file it is given wherever it names it"},
    {"prefab.apply", ChannelClass::Checked, "", ""},
    {"prefab.back", ChannelClass::Open, "", ""},
    {"prefab.create", ChannelClass::Checked, "", ""},
    {"prefab.instantiate", ChannelClass::Checked, "", ""},
    {"prefab.new", ChannelClass::Checked, "", ""},
    {"prefab.open", ChannelClass::Checked, "", ""},
    {"prefab.replace", ChannelClass::Checked, "", ""},
    {"prefab.revert", ChannelClass::Open, "", ""},
    {"prefab.select-instances", ChannelClass::Open, "", ""},
    {"prefab.unpack", ChannelClass::Open, "", ""},
    {"prefab.variant.new", ChannelClass::Checked, "", ""},
    {"prefs.get", ChannelClass::Open, "", ""},
    {"prefs.open", ChannelClass::Open, "", ""},
    {"prefs.pen", ChannelClass::Full, "", "writes the user's preferences outside the project"},
    {"prefs.reset_colours", ChannelClass::Full, "", "writes the user's preferences outside the project"},
    {"prefs.set", ChannelClass::Full, "", "writes the user's preferences and external tool paths outside the project"},
    {"preview.clip", ChannelClass::Checked, "", ""},
    {"preview.clips", ChannelClass::Open, "", ""},
    {"preview.pose", ChannelClass::Open, "", ""},
    {"preview.shapes", ChannelClass::Open, "", ""},
    {"preview.step", ChannelClass::Open, "", ""},
    {"preview.stop", ChannelClass::Open, "", ""},
    {"probe.capture", ChannelClass::Open, "", ""},
    {"profiler.recording", ChannelClass::Full, "", "reads and writes profiler recordings"},
    {"project.close", ChannelClass::Open, "", ""},
    {"project.new", ChannelClass::Full, "", "creates a project in any folder"},
    {"project.open", ChannelClass::Full, "", "opens a project in any folder"},
    {"project.recent", ChannelClass::Full, "", "names the folders of the user's other projects"},
    {"project.recover", ChannelClass::Open, "", ""},
    {"project.set", ChannelClass::Open, "", ""},
    {"project.settings", ChannelClass::Open, "", ""},
    {"project.status", ChannelClass::Full, "", "reads project.json of any folder it is given"},
    {"project.update", ChannelClass::Full, "", "migrates and updates a project in any folder it is given"},
    {"property.assign", ChannelClass::Checked, "", ""},
    {"property.copy", ChannelClass::Open, "", ""},
    {"property.paste", ChannelClass::Open, "", ""},
    {"property.reset", ChannelClass::Open, "", ""},
    {"property.set", ChannelClass::Checked, "", ""},
    {"rect.size", ChannelClass::Open, "", ""},
    {"region.add", ChannelClass::Open, "", ""},
    {"region.sample", ChannelClass::Open, "", ""},
    {"region.set", ChannelClass::Open, "", ""},
    {"render_layers.list", ChannelClass::Open, "", ""},
    {"render_layers.rename", ChannelClass::Checked, "", ""},
    {"renderer_features.add", ChannelClass::Checked, "", ""},
    {"renderer_features.list", ChannelClass::Open, "", ""},
    {"rendering.list", ChannelClass::Open, "", ""},
    {"rendering.set", ChannelClass::Checked, "", ""},
    {"roads.control", ChannelClass::Open, "", ""},
    {"roads.done", ChannelClass::Open, "", ""},
    {"roads.edit", ChannelClass::Checked, "", ""},
    {"roads.next", ChannelClass::Open, "", ""},
    {"roads.object", ChannelClass::Checked, "", ""},
    {"roads.open", ChannelClass::Checked, "", ""},
    {"roads.photograph", ChannelClass::Checked, "", ""},
    {"roads.tool", ChannelClass::Open, "", ""},
    {"roads.top", ChannelClass::Open, "", ""},
    {"roads.train", ChannelClass::Open, "", ""},
    {"run.finish", ChannelClass::Full, "", "writes the recording folder it is given wherever it names it"},
    {"run.input", ChannelClass::Open, "", ""},
    {"run.record", ChannelClass::Full, "", "writes the recording folder it is given wherever it names it"},
    {"run.replay", ChannelClass::Full, "", "reads the recording folder it is given wherever it names it"},
    {"run.seek", ChannelClass::Open, "", ""},
    {"run.status", ChannelClass::Open, "", ""},
    {"run.verify", ChannelClass::Full, "", "reads the recording folder it is given wherever it names it"},
    {"scene.activate", ChannelClass::Checked, "", ""},
    {"scene.close", ChannelClass::Checked, "", ""},
    {"scene.diff", ChannelClass::Checked, "ref", "runs git"},
    {"scene.empty_dead_names", ChannelClass::Open, "", ""},
    {"scene.list", ChannelClass::Open, "", ""},
    {"scene.new", ChannelClass::Checked, "", ""},
    {"scene.open", ChannelClass::Checked, "", ""},
    {"scene.reload", ChannelClass::Checked, "", ""},
    {"scene.save", ChannelClass::Checked, "", ""},
    {"scene.save-all", ChannelClass::Open, "", ""},
    {"scene.tree", ChannelClass::Open, "", ""},
    {"scene.validate", ChannelClass::Open, "", ""},
    {"script.build", ChannelClass::Full, "", "builds code with the .NET SDK in a new process"},
    {"script.ide", ChannelClass::Full, "", "reads the machine's install locations and writes the user's preferences"},
    {"script.load", ChannelClass::Full, "", "loads and runs a native library or an assembly"},
    {"script.new", ChannelClass::Full, "", "writes source code that the next build compiles and runs"},
    {"script.open", ChannelClass::Full, "", "starts the IDE"},
    {"script.reload", ChannelClass::Full, "", "loads a script unit's code again and runs it"},
    {"script.schemas", ChannelClass::Full, "", "compiles the project's C# and loads its types and inspector methods into the editor"},
    {"script.show", ChannelClass::Checked, "", ""},
    {"script.units", ChannelClass::Open, "", ""},
    {"script.unload", ChannelClass::Open, "", ""},
    {"selection.all", ChannelClass::Open, "", ""},
    {"selection.clear", ChannelClass::Open, "", ""},
    {"selection.get", ChannelClass::Open, "", ""},
    {"selection.set", ChannelClass::Open, "", ""},
    {"sequence.binding.add", ChannelClass::Checked, "", ""},
    {"sequence.binding.remove", ChannelClass::Checked, "", ""},
    {"sequence.binding.set", ChannelClass::Checked, "", ""},
    {"sequence.clip.add", ChannelClass::Checked, "", ""},
    {"sequence.clip.remove", ChannelClass::Checked, "", ""},
    {"sequence.clip.set", ChannelClass::Checked, "", ""},
    {"sequence.clip.split", ChannelClass::Checked, "", ""},
    {"sequence.director.bind", ChannelClass::Checked, "", ""},
    {"sequence.get", ChannelClass::Checked, "", ""},
    {"sequence.key.capture", ChannelClass::Checked, "", ""},
    {"sequence.key.remove", ChannelClass::Checked, "", ""},
    {"sequence.key.set", ChannelClass::Checked, "", ""},
    {"sequence.keys.set", ChannelClass::Checked, "", ""},
    {"sequence.marker.add", ChannelClass::Checked, "", ""},
    {"sequence.marker.remove", ChannelClass::Checked, "", ""},
    {"sequence.new", ChannelClass::Checked, "", ""},
    {"sequence.preview", ChannelClass::Checked, "", ""},
    {"sequence.redo", ChannelClass::Checked, "", ""},
    {"sequence.render", ChannelClass::Checked, "", ""},
    {"sequence.set", ChannelClass::Checked, "", ""},
    {"sequence.shot.from_view", ChannelClass::Checked, "", ""},
    {"sequence.status", ChannelClass::Checked, "", ""},
    {"sequence.track.add", ChannelClass::Checked, "", ""},
    {"sequence.track.move", ChannelClass::Checked, "", ""},
    {"sequence.track.remove", ChannelClass::Checked, "", ""},
    {"sequence.track.set", ChannelClass::Checked, "", ""},
    {"sequence.undo", ChannelClass::Checked, "", ""},
    {"sequence.validate", ChannelClass::Checked, "", ""},
    {"sequence.view", ChannelClass::Checked, "", ""},
    {"session.log", ChannelClass::Full, "", "writes the command log wherever it names it"},
    {"session.replay", ChannelClass::Full, "", "reads a command log wherever it names it and runs its commands"},
    {"session.status", ChannelClass::Open, "", ""},
    {"shader.cache", ChannelClass::Full, "", "reads and trims the machine's user shader cache outside the project"},
    {"shader_globals.clear", ChannelClass::Checked, "", ""},
    {"shader_globals.list", ChannelClass::Open, "", ""},
    {"shader_globals.set", ChannelClass::Checked, "", ""},
    {"shadergraph.add_block", ChannelClass::Checked, "", ""},
    {"shadergraph.add_keyword", ChannelClass::Checked, "", ""},
    {"shadergraph.add_node", ChannelClass::Checked, "kind=CustomFunction", "adds a Custom Function, whose code may include any file when it compiles"},
    {"shadergraph.add_property", ChannelClass::Checked, "", ""},
    {"shadergraph.connect", ChannelClass::Checked, "", ""},
    {"shadergraph.copy_nodes", ChannelClass::Checked, "", ""},
    {"shadergraph.disconnect", ChannelClass::Checked, "", ""},
    {"shadergraph.duplicate", ChannelClass::Checked, "", ""},
    {"shadergraph.generate", ChannelClass::Checked, "out target", "writes the file it is given wherever it names it (out) or compiles the graph's code, whose includes may name any file (target)"},
    {"shadergraph.get", ChannelClass::Checked, "", ""},
    {"shadergraph.material", ChannelClass::Checked, "", ""},
    {"shadergraph.move_node", ChannelClass::Checked, "", ""},
    {"shadergraph.move_nodes", ChannelClass::Checked, "", ""},
    {"shadergraph.new", ChannelClass::Checked, "", ""},
    {"shadergraph.nodes", ChannelClass::Open, "", ""},
    {"shadergraph.paste", ChannelClass::Checked, "fragment=CustomFunction", "adds a Custom Function, whose code may include any file when it compiles"},
    {"shadergraph.redo", ChannelClass::Checked, "", ""},
    {"shadergraph.remove_node", ChannelClass::Checked, "", ""},
    {"shadergraph.remove_nodes", ChannelClass::Checked, "", ""},
    {"shadergraph.remove_property", ChannelClass::Checked, "", ""},
    {"shadergraph.set_group", ChannelClass::Checked, "", ""},
    {"shadergraph.set_input", ChannelClass::Checked, "", ""},
    {"shadergraph.set_property", ChannelClass::Checked, "", ""},
    {"shadergraph.set_setting", ChannelClass::Checked, "key=body key=file key=source_type key=function", "sets a Custom Function's code, name or file, which may include any file when it compiles"},
    {"shadergraph.set_target", ChannelClass::Checked, "", ""},
    {"shadergraph.tidy", ChannelClass::Checked, "", ""},
    {"shadergraph.undo", ChannelClass::Checked, "", ""},
    {"shortcuts.bind", ChannelClass::Full, "", "writes the user's keyboard bindings outside the project"},
    {"shortcuts.list", ChannelClass::Open, "", ""},
    {"shortcuts.reset", ChannelClass::Full, "", "writes the user's keyboard bindings outside the project"},
    {"shortcuts.sets", ChannelClass::Open, "", ""},
    {"shortcuts.use", ChannelClass::Full, "", "writes the user's keyboard bindings outside the project"},
    {"sim.configure", ChannelClass::Open, "", ""},
    {"sim.pause", ChannelClass::Open, "", ""},
    {"sim.run", ChannelClass::Open, "", ""},
    {"sim.speed", ChannelClass::Open, "", ""},
    {"sim.status", ChannelClass::Open, "", ""},
    {"sim.step", ChannelClass::Open, "", ""},
    {"sky.set", ChannelClass::Open, "", ""},
    {"snow.set", ChannelClass::Open, "", ""},
    {"sorting_layers.add", ChannelClass::Checked, "", ""},
    {"sorting_layers.list", ChannelClass::Open, "", ""},
    {"sorting_layers.move", ChannelClass::Checked, "", ""},
    {"sorting_layers.remove", ChannelClass::Checked, "", ""},
    {"sorting_layers.rename", ChannelClass::Checked, "", ""},
    {"splash.get", ChannelClass::Checked, "", ""},
    {"splash.preview", ChannelClass::Checked, "out", "writes the file it is given wherever it names it"},
    {"splash.set", ChannelClass::Checked, "", ""},
    {"spline.add", ChannelClass::Open, "", ""},
    {"spline.array", ChannelClass::Checked, "", ""},
    {"spline.corridor.apply", ChannelClass::Checked, "", ""},
    {"spline.corridor.point", ChannelClass::Checked, "", ""},
    {"spline.corridor.preset", ChannelClass::Checked, "", ""},
    {"spline.corridor.restore", ChannelClass::Checked, "", ""},
    {"spline.drag", ChannelClass::Open, "", ""},
    {"spline.info", ChannelClass::Open, "", ""},
    {"spline.mouth", ChannelClass::Checked, "", ""},
    {"spline.point.add", ChannelClass::Open, "", ""},
    {"spline.point.drop", ChannelClass::Open, "", ""},
    {"spline.point.move", ChannelClass::Open, "", ""},
    {"spline.point.remove", ChannelClass::Open, "", ""},
    {"spline.point.roll", ChannelClass::Open, "", ""},
    {"spline.point.select", ChannelClass::Open, "", ""},
    {"spline.point.width", ChannelClass::Open, "", ""},
    {"spline.sweep", ChannelClass::Open, "", ""},
    {"sprite.atlas.create", ChannelClass::Checked, "", ""},
    {"sprite.atlas.include", ChannelClass::Checked, "", ""},
    {"sprite.mask_fit", ChannelClass::Open, "", ""},
    {"sprite.pack", ChannelClass::Checked, "", ""},
    {"sprite.rename", ChannelClass::Checked, "", ""},
    {"sprite.reset_size", ChannelClass::Open, "", ""},
    {"sprite.slice", ChannelClass::Checked, "", ""},
    {"system.list", ChannelClass::Open, "", ""},
    {"terrain.apply", ChannelClass::Open, "", ""},
    {"terrain.brush", ChannelClass::Open, "", ""},
    {"terrain.brush_narrower", ChannelClass::Open, "", ""},
    {"terrain.brush_stronger", ChannelClass::Open, "", ""},
    {"terrain.brush_weaker", ChannelClass::Open, "", ""},
    {"terrain.brush_wider", ChannelClass::Open, "", ""},
    {"terrain.changes", ChannelClass::Open, "", ""},
    {"terrain.copy", ChannelClass::Open, "", ""},
    {"terrain.copy.apply", ChannelClass::Open, "", ""},
    {"terrain.copy.mode", ChannelClass::Open, "", ""},
    {"terrain.cursor", ChannelClass::Open, "", ""},
    {"terrain.drag", ChannelClass::Open, "", ""},
    {"terrain.drop", ChannelClass::Open, "", ""},
    {"terrain.flatten", ChannelClass::Open, "", ""},
    {"terrain.hole", ChannelClass::Open, "", ""},
    {"terrain.layer.add", ChannelClass::Open, "", ""},
    {"terrain.layer.mask", ChannelClass::Open, "", ""},
    {"terrain.layer.material", ChannelClass::Open, "", ""},
    {"terrain.layer.pick", ChannelClass::Open, "", ""},
    {"terrain.layer.remove", ChannelClass::Open, "", ""},
    {"terrain.layer.rename", ChannelClass::Open, "", ""},
    {"terrain.layer.reorder", ChannelClass::Open, "", ""},
    {"terrain.locate", ChannelClass::Open, "", ""},
    {"terrain.lower", ChannelClass::Open, "", ""},
    {"terrain.noise", ChannelClass::Open, "", ""},
    {"terrain.outline", ChannelClass::Open, "", ""},
    {"terrain.outline.apply", ChannelClass::Open, "", ""},
    {"terrain.paint", ChannelClass::Open, "", ""},
    {"terrain.palette", ChannelClass::Open, "", ""},
    {"terrain.raise", ChannelClass::Open, "", ""},
    {"terrain.ramp", ChannelClass::Open, "", ""},
    {"terrain.region.export", ChannelClass::Checked, "", ""},
    {"terrain.region.import", ChannelClass::Checked, "", ""},
    {"terrain.restore", ChannelClass::Open, "", ""},
    {"terrain.smooth", ChannelClass::Open, "", ""},
    {"terrain.stamp", ChannelClass::Open, "", ""},
    {"terrain.stamp.import", ChannelClass::Checked, "", ""},
    {"terrain.survey", ChannelClass::Checked, "", ""},
    {"terrain.survey.inspect", ChannelClass::Checked, "", ""},
    {"terrain.writes.retry", ChannelClass::Open, "", ""},
    {"terrain.writes.save_copies", ChannelClass::Checked, "folder", "writes copies to the folder it is given"},
    {"texture.draw.api", ChannelClass::Open, "", ""},
    {"texture.formats", ChannelClass::Open, "", ""},
    {"texture.inspect", ChannelClass::Open, "", ""},
    {"texture.material.api", ChannelClass::Open, "", ""},
    {"textureset.import", ChannelClass::Full, "", "copies the files it is given wherever they are on disk"},
    {"textureset.script", ChannelClass::Checked, "", ""},
    {"textureset.set", ChannelClass::Checked, "", ""},
    {"textureset.show", ChannelClass::Checked, "", ""},
    {"tile.erase", ChannelClass::Open, "", ""},
    {"tile.fill", ChannelClass::Open, "", ""},
    {"tile.layer.new", ChannelClass::Open, "", ""},
    {"tile.line", ChannelClass::Open, "", ""},
    {"tile.move", ChannelClass::Open, "", ""},
    {"tile.paint", ChannelClass::Open, "", ""},
    {"tile.pick", ChannelClass::Open, "", ""},
    {"tile.rect", ChannelClass::Open, "", ""},
    {"tile.set.new", ChannelClass::Checked, "", ""},
    {"tile.stamp.save", ChannelClass::Checked, "", ""},
    {"tool.drag", ChannelClass::Open, "", ""},
    {"tool.get", ChannelClass::Open, "", ""},
    {"tool.hand", ChannelClass::Open, "", ""},
    {"tool.move", ChannelClass::Open, "", ""},
    {"tool.paint", ChannelClass::Open, "", ""},
    {"tool.preset", ChannelClass::Open, "", ""},
    {"tool.recipe", ChannelClass::Open, "", ""},
    {"tool.rect", ChannelClass::Open, "", ""},
    {"tool.rotate", ChannelClass::Open, "", ""},
    {"tool.scale", ChannelClass::Open, "", ""},
    {"tool.scene", ChannelClass::Open, "", ""},
    {"tool.select", ChannelClass::Open, "", ""},
    {"tool.spline", ChannelClass::Open, "", ""},
    {"tool.stroke", ChannelClass::Open, "", ""},
    {"tool.terrain", ChannelClass::Open, "", ""},
    {"tool.transform", ChannelClass::Open, "", ""},
    {"tools.list", ChannelClass::Full, "", "builds the project's code with the .NET SDK in a new process and loads it"},
    {"tools.menu", ChannelClass::Full, "", "builds the project's code with the .NET SDK in a new process and loads it"},
    {"tools.run", ChannelClass::Full, "", "builds and runs the project's code"},
    {"tour.back", ChannelClass::Open, "", ""},
    {"tour.next", ChannelClass::Open, "", ""},
    {"tour.skip", ChannelClass::Open, "", ""},
    {"tour.start", ChannelClass::Open, "", ""},
    {"tour.status", ChannelClass::Open, "", ""},
    {"transform.align", ChannelClass::Open, "", ""},
    {"transform.align_to_view", ChannelClass::Open, "", ""},
    {"transform.distribute", ChannelClass::Open, "", ""},
    {"transform.drop", ChannelClass::Open, "", ""},
    {"transform.move", ChannelClass::Open, "", ""},
    {"transform.rotate", ChannelClass::Open, "", ""},
    {"transform.scale", ChannelClass::Open, "", ""},
    {"transform.snap", ChannelClass::Open, "", ""},
    {"traversal.query", ChannelClass::Open, "", ""},
    {"ui.documents", ChannelClass::Open, "", ""},
    {"ui.dump", ChannelClass::Open, "", ""},
    {"ui.new", ChannelClass::Checked, "", ""},
    {"ui.open", ChannelClass::Full, "", "starts the IDE"},
    {"ui.panel.new", ChannelClass::Checked, "", ""},
    {"ui.reload", ChannelClass::Open, "", ""},
    {"ui.show", ChannelClass::Open, "", ""},
    {"ui.stylesheet.new", ChannelClass::Checked, "", ""},
    {"ui.world.list", ChannelClass::Open, "", ""},
    {"ui.world.pick", ChannelClass::Open, "", ""},
    {"ui.world.stats", ChannelClass::Open, "", ""},
    {"vegetation.get", ChannelClass::Open, "", ""},
    {"vegetation.info", ChannelClass::Open, "", ""},
    {"vegetation.levels", ChannelClass::Open, "", ""},
    {"vegetation.set", ChannelClass::Open, "", ""},
    {"vegetation.table", ChannelClass::Open, "", ""},
    {"vfx.add", ChannelClass::Open, "", ""},
    {"vfx.decals", ChannelClass::Open, "", ""},
    {"vfx.effects", ChannelClass::Open, "", ""},
    {"vfx.module", ChannelClass::Open, "", ""},
    {"vfx.preview", ChannelClass::Checked, "out", "writes the file it is given wherever it names it"},
    {"vfx.save", ChannelClass::Checked, "", ""},
    {"vfx.stats", ChannelClass::Open, "", ""},
    {"vfxgraph.add_attribute", ChannelClass::Checked, "", ""},
    {"vfxgraph.add_block", ChannelClass::Checked, "", ""},
    {"vfxgraph.add_context", ChannelClass::Checked, "", ""},
    {"vfxgraph.add_node", ChannelClass::Checked, "", ""},
    {"vfxgraph.add_property", ChannelClass::Checked, "", ""},
    {"vfxgraph.arrange", ChannelClass::Checked, "", ""},
    {"vfxgraph.batch", ChannelClass::Checked, "", ""},
    {"vfxgraph.compile", ChannelClass::Checked, "", ""},
    {"vfxgraph.connect", ChannelClass::Checked, "", ""},
    {"vfxgraph.connect_flow", ChannelClass::Checked, "", ""},
    {"vfxgraph.copy_nodes", ChannelClass::Checked, "", ""},
    {"vfxgraph.disconnect", ChannelClass::Checked, "", ""},
    {"vfxgraph.disconnect_flow", ChannelClass::Checked, "", ""},
    {"vfxgraph.duplicate", ChannelClass::Checked, "", ""},
    {"vfxgraph.fold", ChannelClass::Checked, "", ""},
    {"vfxgraph.get", ChannelClass::Checked, "", ""},
    {"vfxgraph.move_block", ChannelClass::Checked, "", ""},
    {"vfxgraph.move_node", ChannelClass::Checked, "", ""},
    {"vfxgraph.move_nodes", ChannelClass::Checked, "", ""},
    {"vfxgraph.move_property", ChannelClass::Checked, "", ""},
    {"vfxgraph.new", ChannelClass::Checked, "", ""},
    {"vfxgraph.nodes", ChannelClass::Open, "", ""},
    {"vfxgraph.paste", ChannelClass::Checked, "", ""},
    {"vfxgraph.preview", ChannelClass::Checked, "", ""},
    {"vfxgraph.record_bounds", ChannelClass::Checked, "", ""},
    {"vfxgraph.redo", ChannelClass::Checked, "", ""},
    {"vfxgraph.remove_attribute", ChannelClass::Checked, "", ""},
    {"vfxgraph.remove_node", ChannelClass::Checked, "", ""},
    {"vfxgraph.remove_property", ChannelClass::Checked, "", ""},
    {"vfxgraph.set_group", ChannelClass::Checked, "", ""},
    {"vfxgraph.set_input", ChannelClass::Checked, "", ""},
    {"vfxgraph.set_name", ChannelClass::Checked, "", ""},
    {"vfxgraph.set_override", ChannelClass::Checked, "", ""},
    {"vfxgraph.set_property", ChannelClass::Checked, "", ""},
    {"vfxgraph.set_setting", ChannelClass::Checked, "", ""},
    {"vfxgraph.set_tier", ChannelClass::Checked, "", ""},
    {"vfxgraph.tidy", ChannelClass::Checked, "", ""},
    {"vfxgraph.undo", ChannelClass::Checked, "", ""},
    {"view.2d", ChannelClass::Open, "", ""},
    {"view.animate", ChannelClass::Open, "", ""},
    {"view.axis", ChannelClass::Open, "", ""},
    {"view.back", ChannelClass::Open, "", ""},
    {"view.bottom", ChannelClass::Open, "", ""},
    {"view.brightness", ChannelClass::Open, "", ""},
    {"view.camera", ChannelClass::Open, "", ""},
    {"view.clock", ChannelClass::Open, "", ""},
    {"view.draw_mode", ChannelClass::Open, "", ""},
    {"view.effects", ChannelClass::Open, "", ""},
    {"view.exposure", ChannelClass::Open, "", ""},
    {"view.fly", ChannelClass::Open, "", ""},
    {"view.fly_speed", ChannelClass::Open, "", ""},
    {"view.focus", ChannelClass::Open, "", ""},
    {"view.frame_time", ChannelClass::Open, "", ""},
    {"view.front", ChannelClass::Open, "", ""},
    {"view.game_pixels", ChannelClass::Open, "", ""},
    {"view.helpers", ChannelClass::Open, "", ""},
    {"view.hidden", ChannelClass::Open, "", ""},
    {"view.hide", ChannelClass::Open, "", ""},
    {"view.isolate", ChannelClass::Open, "", ""},
    {"view.left", ChannelClass::Open, "", ""},
    {"view.light", ChannelClass::Open, "", ""},
    {"view.lock", ChannelClass::Open, "", ""},
    {"view.orbit", ChannelClass::Open, "", ""},
    {"view.overlays", ChannelClass::Open, "", ""},
    {"view.pivot", ChannelClass::Open, "", ""},
    {"view.projection", ChannelClass::Open, "", ""},
    {"view.refresh_lighting", ChannelClass::Open, "", ""},
    {"view.right", ChannelClass::Open, "", ""},
    {"view.scale", ChannelClass::Open, "", ""},
    {"view.screenshot", ChannelClass::Open, "", ""},
    {"view.screenshot_folder", ChannelClass::Full, "", "opens a window of the system's file manager"},
    {"view.screenshot_options", ChannelClass::Checked, "folder", "lets pictures go into the folder it is given wherever it is"},
    {"view.show_all", ChannelClass::Open, "", ""},
    {"view.snap", ChannelClass::Open, "", ""},
    {"view.space", ChannelClass::Open, "", ""},
    {"view.system", ChannelClass::Open, "", ""},
    {"view.systems", ChannelClass::Open, "", ""},
    {"view.to_selection", ChannelClass::Open, "", ""},
    {"view.top", ChannelClass::Open, "", ""},
    {"view.unlock_all", ChannelClass::Open, "", ""},
    {"viewport.aa", ChannelClass::Checked, "out", "writes the image it is given beneath the project"},
    {"viewport.clipmap", ChannelClass::Checked, "", ""},
    {"viewport.culling", ChannelClass::Open, "", ""},
    {"viewport.gi", ChannelClass::Checked, "out", "writes the image it is given wherever it names it"},
    {"viewport.local_shadows", ChannelClass::Checked, "out atlas_out", "writes the images it is given wherever they name"},
    {"viewport.pick", ChannelClass::Open, "", ""},
    {"viewport.reflections", ChannelClass::Checked, "", ""},
    {"viewport.render", ChannelClass::Checked, "", ""},
    {"viewport.shadow_cache", ChannelClass::Checked, "out", "writes the image it is given wherever it names it"},
    {"viewport.shadow_levels", ChannelClass::Open, "", ""},
    {"viewport.surface", ChannelClass::Open, "", ""},
    {"viewport.vegetation", ChannelClass::Open, "", ""},
    {"volume.effect.add", ChannelClass::Checked, "", ""},
    {"volume.effect.remove", ChannelClass::Checked, "", ""},
    {"volume.effects", ChannelClass::Open, "", ""},
    {"volume.get", ChannelClass::Checked, "", ""},
    {"volume.inspect", ChannelClass::Checked, "", ""},
    {"volume.new", ChannelClass::Checked, "", ""},
    {"volume.set", ChannelClass::Checked, "", ""},
    {"water.add", ChannelClass::Open, "", ""},
    {"water.bank", ChannelClass::Checked, "", ""},
    {"water.excluder.add", ChannelClass::Open, "", ""},
    {"water.excluder.mask", ChannelClass::Checked, "", ""},
    {"water.fall.info", ChannelClass::Open, "", ""},
    {"water.fall.point", ChannelClass::Open, "", ""},
    {"water.fall.set", ChannelClass::Open, "", ""},
    {"water.flow.bake", ChannelClass::Checked, "", ""},
    {"water.flow.paint", ChannelClass::Checked, "", ""},
    {"water.flow.write", ChannelClass::Checked, "", ""},
    {"water.info", ChannelClass::Open, "", ""},
    {"water.outline", ChannelClass::Open, "", ""},
    {"water.sample", ChannelClass::Open, "", ""},
    {"weather.sample", ChannelClass::Open, "", ""},
    {"weather.set", ChannelClass::Open, "", ""},
    {"weather.zone.add", ChannelClass::Open, "", ""},
    {"weather.zone.set", ChannelClass::Open, "", ""},
    {"wetness.set", ChannelClass::Open, "", ""},
    {"window.close", ChannelClass::Open, "", ""},
    {"window.dock", ChannelClass::Open, "", ""},
    {"window.layout", ChannelClass::Open, "", ""},
    {"window.menu", ChannelClass::Open, "", ""},
    {"window.quit", ChannelClass::Open, "", ""},
    {"window.reset-layout", ChannelClass::Open, "", ""},
    {"window.show", ChannelClass::Open, "", ""},
    {"window.undock", ChannelClass::Open, "", ""},
    {"work.cancel", ChannelClass::Open, "", ""},
    {"work.list", ChannelClass::Open, "", ""},
    {"world.audit", ChannelClass::Open, "", ""},
    {"world.audit.jump", ChannelClass::Open, "", ""},
    {"world.close", ChannelClass::Open, "", ""},
    {"world.determinism", ChannelClass::Full, "", "starts a second jage process"},
    {"world.fit_bounds", ChannelClass::Open, "", ""},
    {"world.fly", ChannelClass::Full, "", "reads and writes the files it is given wherever they name them"},
    {"world.fork", ChannelClass::Checked, "file", "reads the file it is given wherever it names it"},
    {"world.go_to", ChannelClass::Open, "", ""},
    {"world.hash", ChannelClass::Checked, "file", "reads the file it is given wherever it names it"},
    {"world.open", ChannelClass::Checked, "", ""},
    {"world.overlay", ChannelClass::Open, "", ""},
    {"world.restore", ChannelClass::Full, "", "reads the file it is given wherever it names it"},
    {"world.save", ChannelClass::Open, "", ""},
    {"world.snapshot", ChannelClass::Full, "", "writes the file it is given wherever it names it"},
    {"world.status", ChannelClass::Open, "", ""},

};
static_assert(std::ranges::is_sorted(kChannelClasses, {}, &ChannelEntry::tool), "the channel table stands in the order of tool names");
constexpr std::string_view kBoundary =
    "Paths: a tool reaches the open project, the start project and the folders the server's starter named (--allow; --allow-read and the engine's docs and templates for reads); "
    "an absolute path elsewhere, a '..' segment and a link that leads out are refused, a relative path is relative to the project, cli.* tools take paths there only and run in it, "
    "and cli.edit, cli.editor and cli.mcp are refused; a server started with --no-code refuses the tools declared to run project code, a list and no sandbox (manual 14, \"What an MCP caller reaches\"). A caller that may write project code and run it acts with the rights of the account that started the server; "
    "the path boundary keeps tools from reaching outside the project by a stray or injected path; it is no sandbox against a hostile caller.";
constexpr std::string_view kCliReason = "runs a jage command line, which starts processes and reads and writes any file";

const ChannelEntry* channel_entry(std::string_view tool) {
    const auto* it = std::lower_bound(std::begin(kChannelClasses), std::end(kChannelClasses), tool, [](const ChannelEntry& e, std::string_view t) { return e.tool < t; });
    if (it != std::end(kChannelClasses) && it->tool == tool) return it;
    return channel_class_registry.find(tool);
}
bool given(const Value* v) { return v != nullptr && !v->is_null() && !(v->type() == core::json::Type::String && v->as_string().empty()); }
// the first string at any depth, an object's keys included, that is not a path below the project
bool names_outside(const Value& v) {
    if (v.type() == core::json::Type::String) return !stays_below(v.as_string());
    if (v.type() == core::json::Type::Array) return std::any_of(v.as_array().begin(), v.as_array().end(), [](const Value& x) { return names_outside(x); });
    if (v.type() == core::json::Type::Object)
        return std::any_of(v.as_object().begin(), v.as_object().end(), [](const auto& kv) { return !stays_below(kv.first) || names_outside(kv.second); });
    return false;
}
bool holds_text(const Value& v, std::string_view text) {
    if (v.type() == core::json::Type::String) return v.as_string() == text;
    if (v.type() == core::json::Type::Array) return std::ranges::any_of(v.as_array(), [text](const Value& x) { return holds_text(x, text); });
    return v.type() == core::json::Type::Object && std::ranges::any_of(v.as_object(), [text](const auto& kv) { return holds_text(kv.second, text); });
}
bool is_container(const Value* v) { return v != nullptr && (v->type() == core::json::Type::Array || v->type() == core::json::Type::Object); }
}  // namespace

constinit core::Registry<ChannelClassEntry> channel_class_registry{"editor channel classes", "editor", [](const ChannelClassEntry& e) noexcept { return e.tool; }};

ChannelClass channel_class(std::string_view tool) noexcept {
    if (tool.starts_with("cli.")) return ChannelClass::Full;
    const ChannelEntry* e = channel_entry(tool);
    return e != nullptr ? e->cls : ChannelClass::None;
}

std::vector<std::string_view> classified_tools() {
    std::vector<std::string_view> out;
    for (const ChannelEntry& e : kChannelClasses) out.push_back(e.tool);
    for (const ChannelEntry& e : channel_class_registry.all())
        if (!std::binary_search(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(std::size(kChannelClasses)), e.tool)) out.push_back(e.tool);
    return out;
}

std::string full_surface_reason(std::string_view tool, const Value& args) {
    if (tool.starts_with("cli.")) return "it " + std::string(kCliReason);
    const ChannelEntry* e = channel_entry(tool);
    if (e == nullptr) return "it has no class on the channel, and an unclassified tool is full surface";
    if (e->cls == ChannelClass::Full) return "it " + std::string(e->reason);
    if (args.is_null()) return {};
    if (args.type() != core::json::Type::Object) return "its arguments are not an object";
    // a refused argument is `name` (refused when given) or `name=value` (refused when it is that text or holds it at any depth)
    for (std::string_view rest = e->refused; !rest.empty();) {
        const std::size_t sp = std::min(rest.find(' '), rest.size());
        const std::string_view item = rest.substr(0, sp);
        const std::size_t eq = item.find('=');
        const std::string arg(item.substr(0, eq));
        const Value* v = args.find(arg);
        if (eq == std::string_view::npos ? given(v) : v != nullptr && holds_text(*v, item.substr(eq + 1)))
            return "with " + arg + (eq == std::string_view::npos ? std::string() : " " + std::string(item.substr(eq + 1))) + " it " + std::string(e->reason);
        rest.remove_prefix(std::min(sp + 1, rest.size()));
    }
    const EditorCommand* c = find_editor_command(tool);
    if (c != nullptr)
        for (const CommandParam& p : c->params)
            if (p.type == "string" && is_container(args.find(std::string(p.name)))) return "its argument " + std::string(p.name) + " is not a text";
    for (const auto& [key, v] : args.as_object()) {
        if (!stays_below(key)) return "an argument's name is a path outside the project";
        const bool id = c != nullptr && std::any_of(c->params.begin(), c->params.end(), [&key](const CommandParam& p) { return p.names_id && p.name == key; });
        if (!id && names_outside(v)) return "its argument " + key + " names a path outside the project";
    }
    return {};
}

Value tool_input_schema(const EditorCommand& c) {
    Object props;
    Array required;
    for (const CommandParam& p : c.params) {
        if (p.name.empty()) continue;
        Object prop;
        if (p.type == "any")
            prop.emplace_back("type", Value(Array{Value("string"), Value("number"), Value("boolean"), Value("array"), Value("object"), Value("null")}));
        else prop.emplace_back("type", Value(std::string(p.type == "bool" ? "boolean" : p.type)));
        if (p.type == "integer") {
            prop.emplace_back("minimum", Value(std::numeric_limits<std::int32_t>::min()));
            prop.emplace_back("maximum", Value(std::numeric_limits<std::int32_t>::max()));
        } else if (p.single_precision) {
            prop.emplace_back("minimum", Value(-static_cast<double>(std::numeric_limits<float>::max())));
            prop.emplace_back("maximum", Value(static_cast<double>(std::numeric_limits<float>::max())));
        }
        if (!p.doc.empty()) prop.emplace_back("description", Value(std::string(p.doc)));
        if (p.type == "array") { Object items; items.emplace_back("type", Value("string")); prop.emplace_back("items", Value(std::move(items))); }
        props.emplace_back(std::string(p.name), Value(std::move(prop)));
        if (p.required) required.emplace_back(std::string(p.name));
    }
    Object schema;
    schema.emplace_back("type", Value("object"));
    schema.emplace_back("properties", Value(std::move(props)));
    if (!required.empty()) schema.emplace_back("required", Value(std::move(required)));
    if (c.extension) schema.emplace_back("additionalProperties", Value(false));
    return Value(std::move(schema));
}

namespace {
constexpr std::string_view kAtWindow = "at_window";

// Commands that change what both sides look at: the project, the open world, play and its worlds. They run at the window's document.
bool moves_everyone(std::string_view name) noexcept {
    return (name.starts_with("project.") && name != "project.set" && name != "project.settings") || name.starts_with("play.") || name.starts_with("net.") || name == "world.open" || name == "world.close" || name == "session.replay";
}
}  // namespace

void McpServer::take_seat(std::uint32_t number) {
    number_ = number;
    roots_made_ = false;
    seat_ = Seat{};
    seat_.name = "client " + std::to_string(number);
}

namespace {
std::string runs_code(core::CodeUse use) { return use == core::CodeUse::Runs ? " Runs project code: refused when the server was started with --no-code." : ""; }
}  // namespace

Value McpServer::tools() const {
    Array arr;
    const bool channel = surface_ == ToolSurface::Channel;
    for (const EditorCommand& c : editor_commands(session_)) {
        if (channel && c.extension) continue;
        if (channel && channel_class(c.name) != ChannelClass::Open && channel_class(c.name) != ChannelClass::Checked) continue;
        Object t;
        t.emplace_back("name", Value(std::string(c.name)));
        t.emplace_back("title", Value(std::string(c.title)));
        t.emplace_back("description", Value(std::string(c.doc) + " [" + std::string(c.category) + (c.shortcut.empty() ? "" : ", " + std::string(c.shortcut)) + "]" + runs_code(c.code)));
        Value schema = tool_input_schema(c);
        if (number_ != 0 && !moves_everyone(c.name))
            schema.find("properties")->as_object().emplace_back(std::string(kAtWindow), Value(Object{{"type", Value("boolean")}, {"description", Value("runs with the window's document, selection and camera instead of this client's")}}));
        t.emplace_back("inputSchema", std::move(schema));
        arr.emplace_back(Value(std::move(t)));
    }
    for (const core::Command& c : core::commands()) {
        if (channel) break;
        Object t;
        t.emplace_back("name", Value("cli." + std::string(c.name)));
        t.emplace_back("title", Value("jage " + std::string(c.name)));
        t.emplace_back("description", Value(std::string(c.summary) + " (CLI: jage " + std::string(c.name) + " " + std::string(c.usage) + ")" + runs_code(c.code)));
        Object props, args;
        args.emplace_back("type", Value("string"));
        args.emplace_back("description", Value("command line arguments as one string; --help or -h returns the usage"));
        props.emplace_back("args", Value(std::move(args)));
        Object schema;
        schema.emplace_back("type", Value("object"));
        schema.emplace_back("properties", Value(std::move(props)));
        t.emplace_back("inputSchema", Value(std::move(schema)));
        arr.emplace_back(Value(std::move(t)));
    }
    return Value(std::move(arr));
}

Value McpServer::resources() const {
    Array arr;
    for (const char* dir : {"docs/manual", "docs/api"}) {
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(platform::join(docs_root, dir), entries)) continue;
        for (const platform::FileInfo& f : entries) {
            if (f.directory || !f.name.ends_with(".md")) continue;
            Object r;
            r.emplace_back("uri", Value("jage://" + std::string(dir) + "/" + f.name));
            r.emplace_back("name", Value(f.name));
            r.emplace_back("mimeType", Value("text/markdown"));
            arr.emplace_back(Value(std::move(r)));
        }
    }
    return Value(std::move(arr));
}

namespace {
Value command_content(const CommandResult& r, bool& is_error) {
    is_error = !r.ok;
    if (!r.ok) {
        Value content = text_content(r.error);
        // a failure that still answers (a listing with a problem) gives its value as a second item
        if (!r.value.is_null()) content.as_array().push_back(text_content(core::json::write(r.value)).as_array().front());
        return content;
    }
    return text_content(core::json::write(r.value));
}
std::string base64(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t n = std::uint32_t{bytes[i]} << 16 | (i + 1 < bytes.size() ? std::uint32_t{bytes[i + 1]} << 8 : 0u) | (i + 2 < bytes.size() ? bytes[i + 2] : 0u);
        out += kDigits[(n >> 18) & 63];
        out += kDigits[(n >> 12) & 63];
        out += i + 1 < bytes.size() ? kDigits[(n >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kDigits[n & 63] : '=';
    }
    return out;
}
// A result's "images", PNG files below the project, travel as image content after its text, within a bound (manual 14, "Extensions").
void attach_images(Session& session, const CommandResult& r, Value& content) {
    const Value* images = r.ok ? r.value.find("images") : nullptr;
    if (images == nullptr || images->type() != core::json::Type::Array || session.project() == nullptr) return;
    constexpr std::uint64_t kFile = std::uint64_t{16} << 20, kAll = std::uint64_t{32} << 20;
    const std::string root(session.project()->folder());
    std::uint64_t sum = 0;
    std::string left;
    for (const Value& image : images->as_array()) {
        const std::string name = image.type() == core::json::Type::String ? image.as_string() : core::json::write_line(image);
        std::vector<std::uint8_t> bytes;
        std::string why;
        if (image.type() != core::json::Type::String || !name.ends_with(".png")) why = "no PNG file";
        else if (!platform::read_file_below(root, name, kFile, bytes) || bytes.empty()) why = "unreadable below the project or over 16 MiB";
        else if (sum + bytes.size() > kAll) why = "over the 32 MiB the images of one answer hold";
        if (!why.empty()) { left += (left.empty() ? "" : "; ") + name + ": " + why; continue; }
        sum += bytes.size();
        Object c;
        c.emplace_back("type", Value("image"));
        c.emplace_back("data", Value(base64(bytes)));
        c.emplace_back("mimeType", Value("image/png"));
        content.as_array().emplace_back(Value(std::move(c)));
    }
    if (!left.empty()) content.as_array().emplace_back(Value(Object{{"type", Value("text")}, {"text", Value("Images left out: " + left)}}));
}
constexpr std::int64_t kNoticedNs = 100'000'000;
std::string tool_response(const Value& id, Value content, bool is_error, std::int64_t held_back_ns = 0) {
    Object r;
    r.emplace_back("content", std::move(content));
    r.emplace_back("isError", Value(is_error));
    if (held_back_ns >= kNoticedNs) r.emplace_back("_meta", Value(Object{{"jage/waited_ms", Value(held_back_ns / 1'000'000)}, {"jage/waited_for", Value("a person works in this editor: calls share a few milliseconds of each frame")}}));
    return one_line(result_response(id, Value(std::move(r))));
}
// `settings ... --session` without a target asks the game running in this process, so a child has nothing to answer from.
bool asks_running_game(std::string_view command, std::span<const std::string_view> args) {
    if (command != "settings" || args.empty()) return false;
    const std::size_t operands = args[0] == "set" ? 3 : args[0] == "get" || args[0] == "reset" ? 2 : 1;
    bool session = false;
    for (std::size_t i = operands; i < args.size(); ++i) {
        if (args[i] == "--session") session = true;
        else if (args[i] != "--json") return false;
    }
    return session;
}

// `profile` writes the capture of its own process, the editor's here: its one option as an absolute path in the project.
std::vector<std::string> profile_in(const std::string& project, std::span<const std::string_view> args) {
    if (!args.empty() && args[0] == "compare") {
        std::vector<std::string> paths(args.begin(),args.end());
        for (std::size_t i = 1; i < paths.size() && i <= 2; ++i)
            if (!platform::is_absolute(paths[i])) paths[i] = platform::join(project,paths[i]);
        return paths;
    }
    std::string_view out = "profile.txt";
    if (const auto at = std::find(args.begin(), args.end(), std::string_view("--out")); at != args.end() && at + 1 != args.end()) out = *(at + 1);
    return {"--out", platform::is_absolute(out) ? std::string(out) : platform::join(project, out)};
}

// The jage command line as a child in `folder` (empty: this process's), so all it prints is in the answer and none of it on the server's own output; it ends with the server.
CliRun cli_child(const Session& s, std::string_view command, std::span<const std::string_view> args, const std::string& folder) {
    CliRun out;
    std::string program;
    if (!s.tool_program(program, out.error)) { core::emit(core::Severity::Warning, "editor", out.error); out.refused = true; return out; }
    std::vector<std::string_view> line{command};
    line.insert(line.end(), args.begin(), args.end());
    platform::ProcessResult r;
    if (!platform::run_tied(platform::ProgramClass::Engine, program, line, r, folder)) {
        out.refused = true;
        out.error = "cannot start " + program + (r.stderr_text.empty() ? std::string() : ": " + r.stderr_text);
        core::emit(core::Severity::Warning, "editor", out.error);
        return out;
    }
    out.code = r.exit_code;
    out.value.emplace_back("exit_code", Value(static_cast<std::int64_t>(r.exit_code)));
    const std::vector<std::string> named = platform::secret_variables_named(args);
    add_mcp_text(out.value, "output", command, std::move(r.stdout_text), named);
    add_mcp_text(out.value, "diagnostics", command, std::move(r.stderr_text), named);
    return out;
}
}  // namespace

CliRun run_cli_tool(const Session& s, const core::Command& command, std::vector<std::string> parts) {
    CliRun out;
    std::vector<std::string_view> views(parts.begin(), parts.end());
    if (mcp_call()) {
        if (out.error = mcp_code_refusal("cli." + std::string(command.name)); !out.error.empty()) { out.refused = true; return out; }
        const McpRoots* roots = mcp_roots();
        const bool attached = roots != nullptr && roots->attached;
        const std::shared_ptr<const platform::ResolvedRoot> root = attached ? s.resolved_root() : nullptr;
        const std::string project = root != nullptr ? root->resolved() : std::string();
        const auto refused = [&] {
            out.error = mcp_cli_refusal(s, command, views, attached ? &project : nullptr);
            out.refused = !out.error.empty();
            return out.refused;
        };
        if (refused()) return out;
        if (!core::wants_help(views)) {
            if (command.name == "profile") {
                if (attached) {
                    parts = profile_in(project, views);
                    views.assign(parts.begin(), parts.end());
                    if (refused()) return out;
                }
            } else if (!asks_running_game(command.name, views)) {
                return cli_child(s, command.name, views, project);
            }
        }
    }
    std::string help, output;  // --help and -h answer with the usage in the result, never on the protocol stream
    const core::ThreadErrorScope failed;
    out.code = core::run_command(command, views, &help, &output);
    out.value.emplace_back("exit_code", Value(static_cast<std::int64_t>(out.code)));
    if (!help.empty()) out.value.emplace_back("help", Value(std::move(help)));
    if (mcp_call()) {
        add_mcp_text(out.value, "output", command.name, std::move(output));
        if (failed.errors() != 0) add_mcp_text(out.value, "diagnostics", command.name, std::string(failed.first_subsystem()) + ": " + std::string(failed.first_error()) + "\n");
    } else if (!output.empty()) {
        out.value.emplace_back("output", Value(std::move(output)));
    }
    return out;
}

namespace {
std::string product_of(const platform::ResolvedRoot& root) {
    scene::Project p;
    std::string error;
    return p.open(root.resolved(), error) ? player::game_name(p) : std::string();
}
}  // namespace

const McpRoots& McpServer::roots() {
    if (!game_made_) {
        // the start project's name, or that of the first project of a server started without one
        if (const std::shared_ptr<const platform::ResolvedRoot> first = start_ != nullptr ? start_ : session_.resolved_root(); first != nullptr) {
            game_made_ = true;
            game_root_ = first->resolved();
            game_name_ = product_of(*first);
            game_ = {};
            (void)platform::admit_game(game_name_, game_);
            roots_made_ = false;
        }
    }
    if (roots_made_) return roots_;
    roots_made_ = true;
    roots_ = {};
    roots_.attached = number_ != 0;
    roots_.no_code = allowance_.no_code;
    roots_.game = game_;
    if (start_ != nullptr) roots_.write.push_back(start_);
    for (const std::string& f : allowance_.write) roots_.write.push_back(std::make_shared<const platform::ResolvedRoot>(f));
    for (const std::string& f : allowance_.read) roots_.read.push_back(std::make_shared<const platform::ResolvedRoot>(f));
    // the engine's own docs and templates, which hold nothing of the user
    for (const char* part : {"docs", "templates"})
        if (std::string f = docs_root.empty() ? std::string() : platform::join(docs_root, part); !f.empty() && platform::is_directory(f))
            roots_.read.push_back(std::make_shared<const platform::ResolvedRoot>(std::move(f)));
    return roots_;
}

namespace {
// a client's next edits wait for it, and it waits for them: these two log only the commands they run
bool edits(const EditorCommand* c) { return c == nullptr || c->records || c->name == "model.import" || c->name == "asset.place"; }
}  // namespace

namespace { constexpr std::string_view kNotRunText = "the editor restarts and did not run this: ask the one that answers through the same discovery file"; }

std::vector<std::string> McpServer::poll() {
    std::vector<std::string> lines;
    const McpCallScope mcp_caller;
    const McpRootsScope reach(&roots());
    const platform::ConfinementScope children(mcp_child_confinement(session_));
    const Session::Unattended nobody(session_);
    bool edit_waits = false;
    for (std::size_t i = 0; i < waiting_.size();) {
        if (!waiting_[i].held.empty()) {
            if (session_.restart != Session::Restart::None) {
                lines.push_back(one_line(error_response(waiting_[i].id, kNotRun, kNotRunText)));
                waiting_.erase(waiting_.begin() + static_cast<std::ptrdiff_t>(i));
                continue;
            }
            if (session_.saving() || edit_waits) break;
            Waiting call = std::move(waiting_[i]);
            waiting_.erase(waiting_.begin() + static_cast<std::ptrdiff_t>(i));
            Waiting answered{call.id, {}, {}, {}, false, false};
            bool is_error = false;
            Value content = call_tool(call.held, call.args, is_error, &answered);
            if (answered.later) waiting_.insert(waiting_.begin() + static_cast<std::ptrdiff_t>(i++), std::move(answered)); else lines.push_back(tool_response(call.id, std::move(content), is_error));
            break;  // one a pump: the frame's budget is asked between them
        }
        CommandResult answer;
        const SeatScope scope(session_, number_ != 0 ? &seat_ : nullptr);
        if (!waiting_[i].later(session_, answer)) {
            if (session_.restart != Session::Restart::Closing) { edit_waits = edit_waits || waiting_[i].edits; ++i; continue; }
            answer = CommandResult::fail("the editor restarted before this had ended: see what stands and call again");
        }
        if (answer.ok && waiting_[i].shared) seat_.taken = false;  // what it waited for moved the window: the client goes on from there
        bool is_error = false;
        Value content = command_content(answer, is_error);
        attach_images(session_, answer, content);
        lines.push_back(tool_response(waiting_[i].id, std::move(content), is_error));
        waiting_.erase(waiting_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    if (initialized_ && surface_ == ToolSurface::Full && commands_revision_ != session_.commands_revision()) {
        commands_revision_ = session_.commands_revision();
        lines.emplace_back(R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})");
    }
    return lines;
}

// What a caller has to know of the one game folder a server has (manual 14, "What an MCP caller reaches").
std::string McpServer::game_folder_note(std::string_view name, const Value& args) {
    if (!game_made_ || !game_.game) return {};
    if (name == "app.set") {
        const Value* field = args.find("field");
        if (field == nullptr || field->type() != core::json::Type::String || field->as_string() != "product_name") return {};
        return "the game's folders stay " + *game_.game + " for this MCP server; the new product name takes effect when the starter starts the server again";
    }
    if (name != "project.open" && name != "play.start") return {};
    const std::shared_ptr<const platform::ResolvedRoot> open = session_.resolved_root();
    if (open == nullptr) return {};
    if (open->resolved() == game_root_) return game_.game->empty() && name == "play.start" ? platform::game_folder_refusal(game_name_) : std::string();
    return game_.game->empty() ? std::string() : "this project reads and overwrites the game data in the folder of " + *game_.game + " while this MCP server runs";
}

Value McpServer::call_tool(std::string_view name, const Value& args, bool& is_error, Waiting* waiting) {
    is_error = false;
    const McpCallScope mcp_caller;  // the programs this call starts: the configured ones on project files (launch.hpp)
    const McpRootsScope reach(&roots());
    const platform::ConfinementScope children(mcp_child_confinement(session_));
    if (surface_ == ToolSurface::Channel) {
        if (const std::string reason = full_surface_reason(name, args); !reason.empty()) {
            is_error = true;
            return text_content(std::string(name) + " is refused on this channel: " + reason + "; the editor serves it over its debug channel only when it was started with --attach (manual 44)");
        }
    }
    if (name.starts_with("cli.")) {
        const core::Command* c = core::find_command(name.substr(4));
        if (c == nullptr) { is_error = true; return text_content("unknown CLI command"); }
        if (std::string why = undeclared_params(name, kCliParams, args); !why.empty()) { is_error = true; core::emit(core::Severity::Warning, "editor", why); return text_content(why); }
        CliRun r = run_cli_tool(session_, *c, split_cli_args(args));
        is_error = r.refused || r.code != 0;
        return text_content(r.refused ? r.error : core::json::write(Value(std::move(r.value))));
    }
    const Value* window = number_ != 0 ? args.find(kAtWindow) : nullptr;
    const bool shared = number_ != 0 && moves_everyone(name);
    const SeatScope scope(session_, number_ == 0 || shared || (window != nullptr && window->type() == core::json::Type::Bool && window->as_bool()) ? nullptr : &seat_);
    const Session::Unattended nobody(session_);
    Value given = args;
    if (window != nullptr) given.erase(kAtWindow);  // this call's own, declared beside the command's
    CommandResult r = session_.run(name, given);
    if (!r.ok && !r.later && !r.refused) {
        const EditorCommand* command = find_editor_command(session_, name);
        Value typed = given;
        bool changed = false;
        if (command != nullptr) for (const CommandParam& param : command->params) {
            if (param.type != "any" && param.type != "number" && param.type != "integer" && param.type != "bool") continue;
            Value* value = typed.find(param.name);
            if (value == nullptr || value->type() != core::json::Type::String) continue;
            Value parsed = typed_argument(value->as_string());
            if (parsed.type() == core::json::Type::String) continue;
            if ((param.type == "number" || param.type == "integer") && !parsed.is_number()) continue;
            if (param.type == "bool" && parsed.type() != core::json::Type::Bool) continue;
            *value = std::move(parsed);
            changed = true;
        }
        if (changed && (surface_ != ToolSurface::Channel || full_surface_reason(name, typed).empty())) {
            CommandResult result = session_.run(name, typed);
            if (result.ok || result.refused) r = std::move(result);
        }
    }
    const std::string note = r.ok ? game_folder_note(name, args) : std::string();
    if (r.ok && shared) seat_.taken = false;  // the client goes on from where the window is now
    if (r.later && waiting != nullptr) {
        const EditorCommand* command = find_editor_command(session_, name);
        waiting->later = r.later;
        waiting->edits = !r.made && (edits(command) || name == "viewport.pick");
        waiting->shared = shared;
        return Value();
    }
    Value content = command_content(r, is_error);
    attach_images(session_, r, content);
    if (!note.empty()) content.as_array().push_back(text_content(note).as_array().front());
    return content;
}

std::string McpServer::handle(std::string_view line) {
    Value req;
    core::json::ParseError perr;
    if (!core::json::parse(line, req, perr)) return one_line(error_response(Value(), -32700, "parse error: " + perr.message));
    const Value* method = req.find("method");
    const Value* idv = req.find("id");
    const Value id = idv != nullptr ? *idv : Value();
    const bool notification = idv == nullptr;
    if (method == nullptr) return notification ? std::string() : one_line(error_response(id, -32600, "invalid request"));
    const std::string m = method->as_string();
    const std::int64_t held_back = std::exchange(held_back_ns, 0);
    const Value* params = req.find("params");
    const Value empty(Object{});
    const Value& p = params != nullptr ? *params : empty;
    if (m == "initialize") {
        initialized_ = true;
        commands_revision_ = session_.commands_revision();
        platform::restart_injected_pointer();
        if (const Value* who = p.find("clientInfo"); number_ != 0 && who != nullptr && who->type() == core::json::Type::Object)
            if (const Value* n = who->find("name"); n != nullptr && n->type() == core::json::Type::String && !n->as_string().empty()) seat_.name = n->as_string().substr(0, 60) + " (client " + std::to_string(number_) + ")";
        Object caps, tools_cap, res_cap;
        tools_cap.emplace_back("listChanged", Value(surface_ == ToolSurface::Full));
        res_cap.emplace_back("listChanged", Value(false));
        caps.emplace_back("tools", Value(std::move(tools_cap)));
        caps.emplace_back("resources", Value(std::move(res_cap)));
        Object info;
        info.emplace_back("name", Value("jage"));
        info.emplace_back("version", Value(std::string(core::version_string())));
        Object r;
        r.emplace_back("protocolVersion", Value(std::string(kProtocolVersion)));
        r.emplace_back("capabilities", Value(std::move(caps)));
        r.emplace_back("serverInfo", Value(std::move(info)));
        r.emplace_back("instructions", Value(surface_ == ToolSurface::Full
            ? "JAGE Engine editor: every tool is an editor command against the open project (start the server with --project, or name folders with --allow for project.open and project.new). cli.* tools run the jage command line and answer with its exit_code, its output and, in diagnostics, why it failed; a text over 64 KiB is cut in the middle and names the file that holds it whole. " + std::string(kBoundary)
            : "JAGE Engine editor: every tool is an editor command against the open project. " + std::string(kBoundary) + " This channel serves no cli.* tool and no tool whose class is full surface (code, processes, files where an argument names them, network, keys), and string arguments only as paths below the project; the editor serves the rest only when it was started with --attach (manual 44, \"What the channel serves\")."));
        return one_line(result_response(id, Value(std::move(r))));
    }
    if (m == "notifications/initialized" || m.starts_with("notifications/")) return {};
    if (m == "ping") return one_line(result_response(id, Value(Object{})));
    if (session_.restart != Session::Restart::None) return notification ? std::string() : one_line(error_response(id, kNotRun, kNotRunText));
    if (m == "tools/list") { Object r; r.emplace_back("tools", tools()); return one_line(result_response(id, Value(std::move(r)))); }
    if (m == "tools/call") {
        const Value* name = p.find("name");
        if (name == nullptr) return one_line(error_response(id, -32602, "tools/call needs a name"));
        const Value* args = p.find("arguments");
        bool is_error = false;
        const EditorCommand* command = find_editor_command(session_, name->as_string());
        const bool behind = std::any_of(waiting_.begin(), waiting_.end(), [](const Waiting& w) { return !w.held.empty(); });
        const bool edit_waits = std::any_of(waiting_.begin(), waiting_.end(), [](const Waiting& w) { return w.edits; });
        if (!notification && (behind || ((session_.saving() || edit_waits) && edits(command)) || (edit_waits && name->as_string() == "viewport.pick"))) {
            waiting_.push_back({id, {}, name->as_string(), args != nullptr ? *args : empty, false, false});
            return {};
        }
        Waiting waiting{id, {}, {}, {}, false, false};
        Value content = call_tool(name->as_string(), args != nullptr ? *args : empty, is_error, notification ? nullptr : &waiting);
        // an answer that comes later is sent by poll() between frames
        if (waiting.later) { waiting_.push_back(std::move(waiting)); return {}; }
        return tool_response(id, std::move(content), is_error, held_back);
    }
    if (m == "resources/list") { Object r; r.emplace_back("resources", resources()); return one_line(result_response(id, Value(std::move(r)))); }
    if (m == "resources/read") {
        const Value* uri = p.find("uri");
        if (uri == nullptr || !uri->as_string().starts_with("jage://")) return one_line(error_response(id, -32602, "unknown resource"));
        const std::string rel = uri->as_string().substr(7);
        // only what resources/list names: a .md file directly in docs/manual or docs/api
        const std::string_view dir = rel.starts_with("docs/manual/") ? "docs/manual/" : rel.starts_with("docs/api/") ? "docs/api/" : "";
        const std::string_view leaf = std::string_view(rel).substr(dir.size());
        if (dir.empty() || !leaf.ends_with(".md") || leaf.find_first_of("/\\:") != std::string_view::npos || !stays_below(rel)) return one_line(error_response(id, -32602, "unknown resource"));
        std::string text;
        if (!platform::read_text(platform::join(docs_root, rel), text)) return one_line(error_response(id, -32002, "resource not found"));
        Object c;
        c.emplace_back("uri", *uri);
        c.emplace_back("mimeType", Value("text/markdown"));
        c.emplace_back("text", Value(text));
        Array contents;
        contents.emplace_back(Value(std::move(c)));
        Object r;
        r.emplace_back("contents", Value(std::move(contents)));
        return one_line(result_response(id, Value(std::move(r))));
    }
    return notification ? std::string() : one_line(error_response(id, -32601, "method not found: " + m));
}

std::string mcp_log_notification(core::Severity severity, std::string_view logger, std::string_view text) {
    const char* level = severity == core::Severity::Trace ? "debug" : severity == core::Severity::Info ? "info" : severity == core::Severity::Warning ? "warning" : severity == core::Severity::Error ? "error" : "critical";
    Object p;
    p.emplace_back("level", Value(level));
    p.emplace_back("logger", Value(std::string(logger)));
    p.emplace_back("data", Value(std::string(text)));
    Object n;
    n.emplace_back("jsonrpc", Value("2.0"));
    n.emplace_back("method", Value("notifications/message"));
    n.emplace_back("params", Value(std::move(p)));
    return one_line(Value(std::move(n)));
}

int serve_mcp_stdio(Session& session, platform::ProtocolOutput& answers, std::string_view docs_root, McpAllowance allowance) {
    McpServer server(session, ToolSurface::Full, std::move(allowance));
    server.docs_root = std::string(docs_root);
    // a thread reads stdin, so the session's thread can write a recovery copy while no request comes
    struct Lines {
        std::mutex mutex;
        std::condition_variable arrived;
        std::deque<std::string> waiting;
        bool ended = false;
    } lines;
    platform::ThreadHandle reader;
    const auto read = [](void* to) {
        auto& l = *static_cast<Lines*>(to);
        // raw reads: a std::cin read holds stdin's stream lock, which the CLR's start waits for
        std::string pending;
        std::array<char, 4096> chunk{};
        const auto take = [&](std::string line) {
            if (line.empty() || line.find_first_not_of(" \t\r") == std::string::npos) return;
            const std::lock_guard lock(l.mutex);
            l.waiting.push_back(std::move(line));
            l.arrived.notify_one();
        };
        for (;;) {
            const std::int64_t n = platform::read_standard_input(chunk);
            if (n <= 0) break;
            pending.append(chunk.data(), static_cast<std::size_t>(n));
            std::size_t start = 0;
            for (std::size_t end = pending.find('\n'); end != std::string::npos; end = pending.find('\n', start)) {
                take(pending.substr(start, end - start));
                start = end + 1;
            }
            pending.erase(0, start);
        }
        take(std::move(pending));
        const std::lock_guard lock(l.mutex);
        l.ended = true;
        l.arrived.notify_one();
    };
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{512} << 10, read, &lines, reader)) return 1;
    std::int64_t last = platform::monotonic_ns();
    for (;;) {
        std::string line;
        {
            std::unique_lock lock(lines.mutex);
            const auto ready = [&] { return !lines.waiting.empty() || lines.ended; };
            if (session.autosave_due()) (void)lines.arrived.wait_for(lock, std::chrono::milliseconds(500), ready);
            else lines.arrived.wait(lock, ready);
            if (lines.waiting.empty() && lines.ended) break;
            if (!lines.waiting.empty()) { line = std::move(lines.waiting.front()); lines.waiting.pop_front(); }
        }
        const std::int64_t now = platform::monotonic_ns();
        session.autosave_step(static_cast<float>(static_cast<double>(now - std::exchange(last, now)) / 1e9));
        if (line.empty()) continue;
        const std::string response = server.handle(line);
        last = platform::monotonic_ns();
        if (!response.empty()) (void)answers.write(response + '\n');  // a client that is gone closes standard input too
        for (const auto& note : server.poll()) (void)answers.write(note + '\n');
        std::fflush(stdout);  // what code printed during the call, which goes to the log
    }
    platform::join_thread(reader);
    return 0;
}

}  // namespace jage::editor
