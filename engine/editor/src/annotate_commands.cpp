#include "jage/editor/commands.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/annotate_draft.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/window_host.hpp"

namespace jage::editor {
namespace {

namespace ann = jage::player::annotate;
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::mutex g_cli_bin_mutex;
std::string g_cli_bin_override;

std::string now_utc() {
    char buf[21];
    platform::format_utc(platform::wall_ns(), buf);
    return buf;
}

bool run_cli_json(const std::vector<std::string>& arg_storage, Value& out_json, std::string& error) {
    std::vector<std::string_view> views;
    views.reserve(arg_storage.size());
    for (const std::string& s : arg_storage) views.emplace_back(s);
    const std::string program = annotate_cli_binary();
    if (program.empty()) { error = "cannot determine jage executable path"; return false; }
    const std::pair<std::string, std::string> env[] = {{"JAGE_BATCH", "1"}};
    platform::ProcessResult res;
    if (!platform::run_process(platform::ProgramClass::Engine, program, views, res, {}, env)) {
        error = "failed to start " + program;
        return false;
    }
    if (res.exit_code != 0) {
        error = !res.stderr_text.empty() ? res.stderr_text : ("jage annotate exited with code " + std::to_string(res.exit_code));
        return false;
    }
    core::json::ParseError perr;
    if (!core::json::parse(res.stdout_text, out_json, perr)) {
        error = "invalid JSON from child jage annotate: " + perr.message;
        return false;
    }
    return true;
}

schema::Quat quat_from_basis(const std::array<double, 3>& r, const std::array<double, 3>& u, const std::array<double, 3>& b) {
    // Column-major rotation matrix [r, u, b] (where b = -forward) -> unit quaternion (x, y, z, w).
    const double m00 = r[0], m01 = u[0], m02 = b[0];
    const double m10 = r[1], m11 = u[1], m12 = b[1];
    const double m20 = r[2], m21 = u[2], m22 = b[2];
    const double tr = m00 + m11 + m22;
    double x = 0, y = 0, z = 0, w = 1;
    if (tr > 0.0) {
        const double s = std::sqrt(tr + 1.0) * 2.0;
        w = 0.25 * s;
        x = (m21 - m12) / s;
        y = (m02 - m20) / s;
        z = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        const double s = std::sqrt(1.0 + m00 - m11 - m22) * 2.0;
        w = (m21 - m12) / s;
        x = 0.25 * s;
        y = (m01 + m10) / s;
        z = (m02 + m20) / s;
    } else if (m11 > m22) {
        const double s = std::sqrt(1.0 + m11 - m00 - m22) * 2.0;
        w = (m02 - m20) / s;
        x = (m01 + m10) / s;
        y = 0.25 * s;
        z = (m12 + m21) / s;
    } else {
        const double s = std::sqrt(1.0 + m22 - m00 - m11) * 2.0;
        w = (m10 - m01) / s;
        x = (m02 + m20) / s;
        y = (m12 + m21) / s;
        z = 0.25 * s;
    }
    const double len = std::sqrt(x * x + y * y + z * z + w * w);
    if (len > 1e-12) { x /= len; y /= len; z /= len; w /= len; }
    return {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z), static_cast<float>(w)};
}

void apply_camera_to_play_world(Session& s, const ann::CameraPose& pose) {
    if (!s.playing() || s.world() == nullptr) return;
    ecs::World& w = *s.world();
    const std::vector<renderer::CameraEntry> cams = renderer::cameras_in_render_order(w);
    for (auto it = cams.rbegin(); it != cams.rend(); ++it) {
        if (it->camera.target_texture.id != 0) continue;
        auto norm3 = [](double x, double y, double z, double fx, double fy, double fz) {
            const double len = std::sqrt(x * x + y * y + z * z);
            return len > 1e-9 ? std::array<double, 3>{x / len, y / len, z / len} : std::array<double, 3>{fx, fy, fz};
        };
        const auto fwd = norm3(static_cast<double>(pose.forward[0]), static_cast<double>(pose.forward[1]), static_cast<double>(pose.forward[2]), 0.0, 0.0, -1.0);
        const auto up_h = norm3(static_cast<double>(pose.up[0]), static_cast<double>(pose.up[1]), static_cast<double>(pose.up[2]), 0.0, 1.0, 0.0);
        double rx = fwd[1] * up_h[2] - fwd[2] * up_h[1];
        double ry = fwd[2] * up_h[0] - fwd[0] * up_h[2];
        double rz = fwd[0] * up_h[1] - fwd[1] * up_h[0];
        if (rx * rx + ry * ry + rz * rz <= 1e-12) {
            const std::array<double, 3> alt = std::fabs(fwd[1]) < 0.9 ? std::array<double, 3>{0.0, 1.0, 0.0} : std::array<double, 3>{1.0, 0.0, 0.0};
            rx = fwd[1] * alt[2] - fwd[2] * alt[1];
            ry = fwd[2] * alt[0] - fwd[0] * alt[2];
            rz = fwd[0] * alt[1] - fwd[1] * alt[0];
        }
        const auto right = norm3(rx, ry, rz, 1.0, 0.0, 0.0);
        const auto ortho_up = norm3(right[1] * fwd[2] - right[2] * fwd[1],
                                    right[2] * fwd[0] - right[0] * fwd[2],
                                    right[0] * fwd[1] - right[1] * fwd[0], 0.0, 1.0, 0.0);
        const std::array<double, 3> back = {-fwd[0], -fwd[1], -fwd[2]};
        if (scene::Transform* tr = w.get<scene::Transform>(it->entity)) {
            tr->position = {pose.eye[0], pose.eye[1], pose.eye[2]};
            tr->rotation = quat_from_basis(right, ortho_up, back);
        }
        if (renderer::Camera* cam = w.get<renderer::Camera>(it->entity)) {
            if (pose.vfov > 1.0f) cam->fov = pose.vfov;
        }
        break;
    }
}

void apply_camera_to_editor_session(Session& s, const ann::CameraPose& pose, const std::vector<ann::Pin>& pins) {
    const double fx = static_cast<double>(pose.forward[0]);
    const double fy = static_cast<double>(pose.forward[1]);
    const double fz = static_cast<double>(pose.forward[2]);
    const double flen = std::sqrt(fx * fx + fy * fy + fz * fz);
    const double nfx = flen > 1e-9 ? fx / flen : 0.0;
    const double nfy = flen > 1e-9 ? fy / flen : 0.0;
    const double nfz = flen > 1e-9 ? fz / flen : -1.0;

    const double pitch = std::clamp(std::asin(std::clamp(nfy, -1.0, 1.0)), -1.55, 1.55);
    double yaw = 0.0;
    if (std::cos(pitch) > 1e-4) {
        yaw = std::atan2(nfx, -nfz);
    } else {
        const double ux = static_cast<double>(pose.up[0]);
        const double uz = static_cast<double>(pose.up[2]);
        yaw = std::atan2(ux, -uz);
    }

    float focus = 6.0f;
    for (const ann::Pin& p : pins) {
        if (p.pick_3d.has_value() && p.pick_3d->hit) {
            const double dx = static_cast<double>(p.pick_3d->world_pos[0]) - static_cast<double>(pose.eye[0]);
            const double dy = static_cast<double>(p.pick_3d->world_pos[1]) - static_cast<double>(pose.eye[1]);
            const double dz = static_cast<double>(p.pick_3d->world_pos[2]) - static_cast<double>(pose.eye[2]);
            focus = static_cast<float>(std::clamp(std::sqrt(dx * dx + dy * dy + dz * dz), 0.5, 500.0));
            break;
        }
    }

    if (s.camera.mode_2d && (std::fabs(yaw) > 1e-4 || std::fabs(pitch) > 1e-4)) set_camera_2d(s, false);
    s.camera.x = pose.eye[0];
    s.camera.y = pose.eye[1];
    s.camera.z = pose.eye[2];
    s.camera.yaw = s.camera.mode_2d ? 0.0f : static_cast<float>(yaw);
    s.camera.pitch = s.camera.mode_2d ? 0.0f : static_cast<float>(pitch);
    if (pose.vfov > 1.0f) s.camera.fov = pose.vfov;
    s.camera.focus = focus;
    s.camera_moved();
}

// ---- Editor command handlers ----------------------------------------------------------------

// Reads or writes the packages and items: on a job in a window, one after another.
CommandResult on_files(Session& s, const CommandArgs& args, const char* title, bool writes, std::function<CommandResult(const std::string& project)> work, std::function<void(Session&)> then = {}) {
    return answer_beside(s, args, title, [project = s.project_folder(), work = std::move(work)] {
        static std::mutex one_at_a_time;
        const std::lock_guard lock(one_at_a_time);
        return work(project);
    }, [writes, then = std::move(then)](Session& to, CommandResult r) {
        if (r.ok && then) then(to);
        if (r.ok && writes) to.touch("annotate");
        return r;
    });
}

CommandResult ed_annotate_list(Session& s, const CommandArgs& args) {
    const std::string kind = args.str("kind", "all");
    const std::string origin = args.str("origin", "all");
    const std::string status = args.str("status", "all");
    const std::string category = args.str("category");
    if (kind != "inbox" && kind != "items" && kind != "all") return CommandResult::fail("kind must be inbox, items or all");
    if (origin != "all" && origin != "project" && origin != "packaged") return CommandResult::fail("origin must be all, project or packaged");
    if (!category.empty() && !ann::valid_category(category)) return CommandResult::fail("unknown category: " + category);
    return on_files(s, args, "List the annotations", false, [kind, origin, status, category](const std::string& project) {
        Array inbox_arr;
        std::string packaged_refused;
        if (kind == "inbox" || kind == "all") {
            for (const ann::InboxEntry& e : ann::list_inbox(project, origin, category, &packaged_refused)) {
                if (status != "all" && e.annotation.status != status) continue;
                Object o;
                o.emplace_back("id", Value(e.annotation.id));
                o.emplace_back("origin", Value(e.origin));
                o.emplace_back("package_dir", Value(e.package_dir));
                o.emplace_back("category", Value(e.annotation.category));
                o.emplace_back("status", Value(e.annotation.status));
                o.emplace_back("item_id", Value(e.annotation.item_id));
                o.emplace_back("summary", Value(e.annotation.summary));
                o.emplace_back("created_utc", Value(e.annotation.created_utc));
                o.emplace_back("project_commit", Value(e.annotation.environment.project_commit));
                if (e.annotation.environment.project_dirty) o.emplace_back("project_dirty", Value(*e.annotation.environment.project_dirty));
                o.emplace_back("pins", Value(static_cast<std::int64_t>(e.annotation.pins.size())));
                inbox_arr.emplace_back(std::move(o));
            }
            if (!packaged_refused.empty() && origin == "packaged") return CommandResult::fail(packaged_refused);
        }
        Array items_arr;
        if (kind == "items" || kind == "all") {
            for (const ann::Item& it : ann::list_items(project, status, category)) {
                Object o;
                o.emplace_back("id", Value(it.id));
                o.emplace_back("status", Value(it.status));
                o.emplace_back("category", Value(it.category));
                o.emplace_back("title", Value(it.title));
                o.emplace_back("external_id", Value(it.external_id));
                o.emplace_back("primary_annotation_id", Value(it.primary_annotation_id));
                o.emplace_back("evidence", Value(static_cast<std::int64_t>(it.evidence.size())));
                o.emplace_back("updated_utc", Value(it.updated_utc));
                items_arr.emplace_back(std::move(o));
            }
        }
        Object out;
        out.emplace_back("inbox", Value(std::move(inbox_arr)));
        out.emplace_back("items", Value(std::move(items_arr)));
        if (!packaged_refused.empty()) out.emplace_back("packaged_refused", Value(packaged_refused));
        return CommandResult::success(Value(std::move(out)));
    });
}

CommandResult ed_annotate_show(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    if (id.empty()) return CommandResult::fail("id is required");
    return on_files(s, args, "Read an annotation", false, [id](const std::string& project) {
        ann::Item item;
        std::string err;
        if (ann::read_item(ann::project_root(project), id, item, err)) return CommandResult::success(ann::to_json(item));
        ann::InboxEntry inbox;
        if (ann::find_inbox_package(project, id, inbox, err)) return CommandResult::success(ann::to_json(inbox.annotation));
        return CommandResult::fail(err);
    });
}

CommandResult ed_annotate_open(Session& s, const CommandArgs&) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    if (st.active) {
        viewport_annotate_close(s);
        Object o;
        o.emplace_back("open", Value(false));
        o.emplace_back("draft", Value(!st.desk.draft.empty()));
        return CommandResult::success(Value(std::move(o)));
    }
    std::string err;
    if (!viewport_annotate_open(s, err)) return CommandResult::fail(err);
    Object o;
    o.emplace_back("open", Value(true));
    o.emplace_back("draft", Value(!st.desk.draft.empty()));
    o.emplace_back("width", Value(static_cast<std::int64_t>(st.desk.draft.info.image.width)));
    o.emplace_back("height", Value(static_cast<std::int64_t>(st.desk.draft.info.image.height)));
    return CommandResult::success(Value(std::move(o)));
}

constexpr std::string_view kNotOpen = "no annotation is open; annotate.open begins one";

CommandResult marks_result(Session& s) {
    const ann::Draft& d = viewport_annotate_state(s).desk.draft;
    Object o;
    o.emplace_back("pins", Value(static_cast<std::int64_t>(d.marks.pins().size())));
    o.emplace_back("strokes", Value(static_cast<std::int64_t>(d.marks.strokes().size())));
    o.emplace_back("tool", Value(std::string(ann::tool_name(d.marks.tool))));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult ed_annotate_save(Session& s, const CommandArgs& args) {
    const bool share = args.flag("share");
    struct Answer { bool over = false; CommandResult r; };
    const auto answer = std::make_shared<Answer>();
    viewport_annotate_save(s, share, [answer, share](Session& to, const std::string& folder, const std::string& error) {
        answer->over = true;
        if (!error.empty()) { answer->r = CommandResult::fail(error); return; }
        answer->r = CommandResult::success(Value(Object{{"id", Value(viewport_annotate_state(to).saved_id)}, {"package", Value(folder)}, {"shared", Value(share)}}));
    });
    if (answer->over) return answer->r;
    CommandResult r;
    r.later = [answer](Session&, CommandResult& out) { if (answer->over) out = answer->r; return answer->over; };
    return r;
}

CommandResult ed_annotate_discard(Session& s, const CommandArgs& args) {
    const std::string view = args.str("view");
    if (!view.empty() && view != "scene" && view != "game") return CommandResult::fail("view is scene or game");
    const bool scene = view != "game" && viewport_annotate_discard(s);
    if (!scene && (view == "scene" || !discard_game_view_draft(s))) return CommandResult::fail(view.empty() ? "there is no annotation draft to discard" : "there is no annotation draft to discard in the " + std::string(view == "game" ? "Game" : "Scene") + " view");
    // what was dropped holds nothing now, whatever stands in the other view
    CommandResult r = scene ? marks_result(s) : CommandResult::success(Value(Object{{"pins", Value(static_cast<std::int64_t>(0))}, {"strokes", Value(static_cast<std::int64_t>(0))}}));
    r.value.set("view", Value(scene ? "scene" : "game"));
    return r;
}

CommandResult step_marks(Session& s, bool redo) {
    if (!viewport_annotate_state(s).active) return CommandResult::fail(std::string(kNotOpen));
    if (!viewport_annotate_step(s, redo)) return CommandResult::fail(redo ? "the annotation has no step to do again" : "the annotation has no step to take back");
    return marks_result(s);
}
CommandResult ed_annotate_undo(Session& s, const CommandArgs&) { return step_marks(s, false); }
CommandResult ed_annotate_redo(Session& s, const CommandArgs&) { return step_marks(s, true); }

CommandResult ed_annotate_tool(Session& s, const CommandArgs& args) {
    const std::optional<ann::Tool> tool = ann::tool_named(args.str("tool"));
    if (!tool.has_value()) return CommandResult::fail("tool is pin, arrow, rect or freehand");
    viewport_annotate_state(s).desk.draft.marks.tool = *tool;
    return marks_result(s);
}

CommandResult ed_annotate_match(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    if (id.empty()) return CommandResult::fail("id is required");
    std::uint64_t limit = 5;
    std::string err;
    if (!args.whole("limit", 5, 1, 100, limit, err)) return CommandResult::fail(err);
    const bool include_resolved = args.flag("include_resolved", false);
    return on_files(s, args, "Match an annotation", false, [id, limit, include_resolved](const std::string& project) {
        std::string why;
        ann::InboxEntry inbox;
        if (!ann::find_inbox_package(project, id, inbox, why)) return CommandResult::fail(why);
        const std::vector<ann::Item> items = ann::list_items(project, "all");
        const ann::MatchResult res = ann::match_inbox(inbox.annotation, items, static_cast<std::size_t>(limit), include_resolved);
        return CommandResult::success(ann::to_json(res));
    });
}

CommandResult ed_annotate_promote(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    if (id.empty()) return CommandResult::fail("id is required");
    const std::string title = args.str("title");
    const std::string external_id = args.str("external_id");
    const std::string item_id = args.str("item_id");
    return on_files(s, args, "Promote an annotation", true, [id, title, external_id, item_id](const std::string& project) {
        ann::Item item;
        std::string err;
        return ann::promote_annotation(project, id, title, external_id, item_id, now_utc(), item, err) ? CommandResult::success(ann::to_json(item)) : CommandResult::fail(err);
    });
}

CommandResult ed_annotate_attach(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    const std::string item_id = args.str("item");
    if (id.empty() || item_id.empty()) return CommandResult::fail("id and item are required");
    return on_files(s, args, "Attach an annotation", true, [id, item_id](const std::string& project) {
        ann::Item item;
        std::string err;
        return ann::attach_annotation(project, id, item_id, now_utc(), item, err) ? CommandResult::success(ann::to_json(item)) : CommandResult::fail(err);
    });
}

CommandResult ed_annotate_resolve(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    if (id.empty()) return CommandResult::fail("id is required");
    const bool reopen = args.flag("reopen", false);
    const std::string note = args.str("note");
    const std::optional<std::string> external = args.get("external_id") != nullptr ? std::optional(args.str("external_id")) : std::nullopt;
    return on_files(s, args, "Resolve an annotation item", true, [id, reopen, note, external](const std::string& project) {
        ann::Item item;
        std::string err;
        const std::optional<std::string_view> ext = external ? std::optional<std::string_view>(*external) : std::nullopt;
        return ann::resolve_item(project, id, reopen, note, ext, now_utc(), item, err) ? CommandResult::success(ann::to_json(item)) : CommandResult::fail(err);
    });
}

CommandResult ed_annotate_share(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    if (id.empty()) return CommandResult::fail("id is required");
    const auto folder = std::make_shared<std::string>();
    return on_files(s, args, "Share an annotation", false, [id, folder](const std::string& project) {
        ann::InboxEntry inbox;
        std::string err;
        if (!ann::find_inbox_package(project, id, inbox, err)) return CommandResult::fail(err);
        const std::string root = ann::project_root(project), latest = platform::join(root, "latest.json");
        if (!platform::confinement_admits_write(latest, err) || !ann::write_latest(root, inbox.annotation, now_utc(), err)) return CommandResult::fail(err);
        *folder = inbox.package_dir;
        return CommandResult::success(Value(Object{{"id", Value(inbox.annotation.id)}, {"package_dir", Value(inbox.package_dir)}, {"latest", Value(latest)}}));
    }, [folder](Session&) { platform::set_clipboard_text(*folder); });
}

CommandResult ed_annotate_jump_camera(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    if (id.empty()) return CommandResult::fail("id is required");
    const std::string evidence_id = args.str("evidence_id");
    const std::string target = args.str("target", "auto");
    if (target != "auto" && target != "viewport" && target != "play")
        return CommandResult::fail("target must be auto, viewport or play");

    struct Found { ann::CameraPose pose; std::vector<ann::Pin> pins; };
    const auto found = std::make_shared<Found>();
    return answer_beside(s, args, "Read an annotation", [project = s.project_folder(), id, evidence_id, found] {
        ann::Item item;
        std::string err;
        if (ann::read_item(ann::project_root(project), id, item, err)) {
            if (item.evidence.empty()) return CommandResult::fail("item has no evidence");
            const ann::ItemEvidence* chosen = &item.evidence.front();
            const std::string want = !evidence_id.empty() ? evidence_id : item.primary_annotation_id;
            for (const ann::ItemEvidence& ev : item.evidence) {
                if (ev.annotation_id == want) { chosen = &ev; break; }
            }
            *found = {chosen->camera, chosen->pins};
            return CommandResult::success();
        }
        ann::InboxEntry inbox;
        if (!ann::find_inbox_package(project, id, inbox, err)) return CommandResult::fail(err);
        *found = {inbox.annotation.camera, inbox.annotation.pins};
        return CommandResult::success();
    }, [id, target, found](Session& to, CommandResult read) {
        if (!read.ok) return read;
        if (target == "auto" || target == "viewport") apply_camera_to_editor_session(to, found->pose, found->pins);
        if ((target == "auto" || target == "play") && to.playing()) apply_camera_to_play_world(to, found->pose);
        Object o;
        o.emplace_back("id", Value(id));
        o.emplace_back("x", Value(static_cast<double>(to.camera.x)));
        o.emplace_back("y", Value(static_cast<double>(to.camera.y)));
        o.emplace_back("z", Value(static_cast<double>(to.camera.z)));
        o.emplace_back("yaw", Value(static_cast<double>(to.camera.yaw)));
        o.emplace_back("pitch", Value(static_cast<double>(to.camera.pitch)));
        o.emplace_back("fov", Value(static_cast<double>(to.camera.fov)));
        return CommandResult::success(Value(std::move(o)));
    });
}

CommandResult ed_annotate_import(Session& s, const CommandArgs& args) {
    const std::string dir_arg = args.str("dir");
    const bool packaged = args.flag("packaged", false);
    if (packaged && !dir_arg.empty()) return CommandResult::fail("pass either dir or packaged, not both");
    std::string err, source_dir = packaged ? ann::packaged_root_for_project(s.project_folder(), &err) : std::string();
    if (packaged && source_dir.empty()) return CommandResult::fail(err);
    if (!dir_arg.empty() && !caller_path(s, "dir", dir_arg, Reach::Read, source_dir, err)) return CommandResult::fail(err);
    if (source_dir.empty()) return CommandResult::fail("dir or packaged is required");
    return on_files(s, args, "Import annotations", true, [source_dir](const std::string& project) {
        ann::ImportResult res;
        std::string why;
        if (!ann::import_directory(project, source_dir, res, why)) return CommandResult::fail(why);
        Array imp;
        for (const ann::ImportedPackage& p : res.imported) {
            Object o;
            o.emplace_back("source_id", Value(p.source_id));
            o.emplace_back("id", Value(p.id));
            o.emplace_back("package_dir", Value(p.package_dir));
            o.emplace_back("source_kept", Value(p.source_kept));
            imp.emplace_back(std::move(o));
        }
        Array skp;
        for (const ann::SkippedPackage& k : res.skipped) {
            Object o;
            o.emplace_back("path", Value(k.path));
            o.emplace_back("reason", Value(k.reason));
            skp.emplace_back(std::move(o));
        }
        Object out;
        out.emplace_back("imported", Value(std::move(imp)));
        out.emplace_back("skipped", Value(std::move(skp)));
        return CommandResult::success(Value(std::move(out)));
    });
}

// The capture is a run of the engine that reads the saved project: it waits for a save that runs, and a window goes on meanwhile.
CommandResult captured(Session& s, const CommandArgs& args, const char* title, std::vector<std::string> argv) {
    return saved_first(s, args.command, args, SaveRequest{}, false, [args, title, argv = std::move(argv)](Session& to) {
        return answer_beside(to, args, title, [argv] {
            Value out;
            std::string err;
            return run_cli_json(argv, out, err) ? CommandResult::success(std::move(out)) : CommandResult::fail(err);
        }, [](Session& in, CommandResult r) {
            if (r.ok) in.touch("annotate");
            return r;
        });
    });
}

CommandResult ed_annotate_recapture(Session& s, const CommandArgs& args) {
    const std::string id = args.str("id");
    if (id.empty()) return CommandResult::fail("id is required");
    std::vector<std::string> argv = {"annotate", "recapture", id, "--project", s.project_folder()};
    std::string err;
    if (const std::string given = args.str("out"); !given.empty()) {
        std::string out;
        if (!caller_path(s, "out", given, Reach::Write, out, err)) return CommandResult::fail(err);
        argv.emplace_back("--out");
        argv.push_back(std::move(out));
    }
    if (const std::string sz = args.str("size"); !sz.empty()) { argv.emplace_back("--size"); argv.push_back(sz); }
    argv.emplace_back("--json");
    return captured(s, args, "Recapture an annotation", std::move(argv));
}

CommandResult ed_annotate_capture(Session& s, const CommandArgs& args) {
    std::vector<std::string> argv = {"annotate", "capture", "--project", s.project_folder()};
    std::string err;
    bool refused = false;
    auto add_opt = [&](const char* key, const char* flag, bool is_file = false) {
        std::string v = args.str(key);
        if (refused || v.empty()) return;
        if (const std::string given = v; is_file && !caller_path(s, key, given, Reach::Read, v, err)) { refused = true; return; }
        argv.emplace_back(flag);
        argv.push_back(std::move(v));
    };
    add_opt("scene", "--scene");
    add_opt("stream", "--stream");
    add_opt("tier", "--tier");
    add_opt("size", "--size");
    add_opt("camera", "--camera");
    add_opt("category", "--category");
    add_opt("summary", "--summary");
    add_opt("pins", "--pins");
    add_opt("pins_file", "--pins-file", true);
    add_opt("strokes", "--strokes");
    add_opt("strokes_file", "--strokes-file", true);
    add_opt("id", "--id");
    if (refused) return CommandResult::fail(err);
    if (args.flag("share", false)) argv.emplace_back("--share");
    if (args.flag("with_telemetry", false)) argv.emplace_back("--with-telemetry");
    argv.emplace_back("--json");
    return captured(s, args, "Capture an annotation", std::move(argv));
}

constexpr CommandParam kAttachParams[] = {
    {"id", "string", "inbox annotation id", true},
    {"item", "string", "target item id", true},
};
constexpr CommandParam kCaptureParams[] = {
    {"scene", "string", "scene document name", false},
    {"stream", "string", "streamed world name", false},
    {"tier", "string", "quality tier", false},
    {"size", "string", "frame size WxH", false},
    {"camera", "string", "camera pose eye,forward,up,vfov (10 floats)", false},
    {"category", "string", "annotation category", false},
    {"summary", "string", "annotation summary text", false},
    {"pins", "string", "pins JSON array", false},
    {"pins_file", "string", "file holding pins JSON array", false},
    {"strokes", "string", "strokes JSON array", false},
    {"strokes_file", "string", "file holding strokes JSON array", false},
    {"id", "string", "explicit annotation id", false},
    {"share", "bool", "write latest.json pointer", false},
    {"with_telemetry", "bool", "collect GPU pass times and diagnostics", false},
};
constexpr CommandParam kImportParams[] = {
    {"dir", "string", "source inbox directory or package path", false},
    {"packaged", "bool", "import from the project's packaged user-data inbox", false},
};
constexpr CommandParam kJumpParams[] = {
    {"id", "string", "annotation or item id", true},
    {"evidence_id", "string", "specific annotation id within an item", false},
    {"target", "string", "camera target: auto, viewport or play", false},
};
constexpr CommandParam kListParams[] = {
    {"kind", "string", "inbox, items or all", false},
    {"origin", "string", "all, project or packaged", false},
    {"status", "string", "status filter", false},
    {"category", "string", "category filter", false},
};
constexpr CommandParam kMatchParams[] = {
    {"id", "string", "inbox annotation id", true},
    {"limit", "number", "maximum candidates returned (default 5)", false},
    {"include_resolved", "bool", "include resolved items", false},
};
constexpr std::span<const CommandParam> kOpenParams{};
constexpr CommandParam kSaveParams[] = {{"share", "bool", "also names it in annotations/latest.json and copies its path to the clipboard", false}};
constexpr CommandParam kDiscardParams[] = {{"view", "string", "scene or game: the marks of this view alone (default: the Scene view's, and the Game view's when the Scene view has none)", false}};
constexpr CommandParam kToolParams[] = {{"tool", "string", "pin, arrow, rect or freehand", true}};
constexpr CommandParam kPromoteParams[] = {
    {"id", "string", "inbox annotation id", true},
    {"title", "string", "item title (defaults to summary)", false},
    {"external_id", "string", "optional external reference string", false},
    {"item_id", "string", "explicit item id", false},
};
constexpr CommandParam kRecaptureParams[] = {
    {"id", "string", "annotation or item id", true},
    {"out", "string", "optional output PNG path", false},
    {"size", "string", "optional frame size WxH", false},
};
constexpr CommandParam kResolveParams[] = {
    {"id", "string", "item id", true},
    {"reopen", "bool", "reopen a resolved item", false},
    {"note", "string", "resolution note", false},
    {"external_id", "string", "optional external reference string", false},
};
constexpr CommandParam kIdOnlyParams[] = {
    {"id", "string", "annotation or item id", true},
};

bool probe_annotate() {
    // Exercise deterministic CPU compositor + matcher + store without needing a GPU device or temp repo writes.
    ann::Annotation a;
    a.id = "ann-probe0000001";
    a.project_id = "probe";
    a.category = "look";
    a.summary = "Cliff rock seam check";
    ann::Pin p;
    p.number = 1;
    p.position = {0.5f, 0.5f};
    p.pixel = {32, 32};
    ann::Pick3D p3;
    p3.hit = true;
    p3.source = "mesh";
    p3.entity_stable_id = "0000000000000042";
    p3.world_pos = {1.0f, 2.0f, 3.0f};
    p.pick_3d = p3;
    a.pins.push_back(p);

    ann::Item item;
    item.id = "item-probe000001";
    item.status = "open";
    item.category = "look";
    item.title = "Cliff rock seam";
    ann::ItemEvidence ev;
    ev.annotation_id = a.id;
    ev.category = a.category;
    ev.summary = a.summary;
    ev.pins = a.pins;
    item.evidence.push_back(ev);
    ann::recompute_anchors(item);

    const ann::MatchResult m = ann::match_inbox(a, std::span<const ann::Item>(&item, 1), 5, false);
    if (m.recommendation != "attach" || m.candidates.empty() || m.candidates.front().score_bp < 450u) {
        core::emit(core::Severity::Error, "annotate", "annotate probe: matcher did not recommend attach");
        return false;
    }
    std::vector<std::uint8_t> raw(64u * 64u * 4u, 32u), out;
    ann::composite_rgba8(raw, 64, 64, 1.0f, {}, a.pins, out);
    if (out.size() != raw.size() || out == raw) {
        core::emit(core::Severity::Error, "annotate", "annotate probe: compositor did not draw pin");
        return false;
    }
    return true;
}

}  // namespace

std::string annotate_cli_binary() {
    const std::lock_guard lock(g_cli_bin_mutex);
    if (!g_cli_bin_override.empty()) return g_cli_bin_override;
    return platform::executable_path();
}

void set_annotate_cli_binary(std::string path) {
    const std::lock_guard lock(g_cli_bin_mutex);
    g_cli_bin_override = std::move(path);
}

ViewportAnnotateState& viewport_annotate_state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("annotate.viewport");
    if (!slot) slot = std::make_unique<ViewportAnnotateState>();
    return *static_cast<ViewportAnnotateState*>(slot.get());
}

ViewportAnnotateState::ViewportAnnotateState() = default;
ViewportAnnotateState::~ViewportAnnotateState() = default;

namespace {
constexpr float kNoticeSeconds = 10;

void tell(ViewportAnnotateState& st, std::string text, std::string saved = {}) {
    st.notice = std::move(text);
    st.saved_id = std::move(saved);
    st.notice_left = kNoticeSeconds;
}

std::string marks_text(const ann::Draft& d) {
    const std::size_t n = d.marks.count();
    return n == 0 ? std::string("summary") : std::to_string(n) + (n == 1 ? " mark" : " marks");
}

Value camera_json(const Camera& c) {
    Object o;
    for (const auto& [name, value] : {std::pair<const char*, float>{"x", c.x}, {"y", c.y}, {"z", c.z}, {"yaw", c.yaw}, {"pitch", c.pitch}, {"fov", c.fov}, {"focus", c.focus}, {"ortho_size", c.ortho_size}})
        o.emplace_back(name, Value(static_cast<double>(value)));
    o.emplace_back("orthographic", Value(c.orthographic));
    return Value(std::move(o));
}

void read_camera(const Value& v, Camera& c) {
    for (const auto& [name, to] : {std::pair<const char*, float*>{"x", &c.x}, {"y", &c.y}, {"z", &c.z}, {"yaw", &c.yaw}, {"pitch", &c.pitch}, {"fov", &c.fov}, {"focus", &c.focus}, {"ortho_size", &c.ortho_size}})
        if (const Value* n = v.find(name); n != nullptr && n->is_number()) *to = static_cast<float>(n->as_double());
    if (const Value* ortho = v.find("orthographic"); ortho != nullptr && ortho->type() == core::json::Type::Bool) c.orthographic = ortho->as_bool();
}

ann::DraftCopy* draft_copy(Session& s, ViewportAnnotateState& st) {
    if (st.copy == nullptr) {
        std::string root, error;
        if (!s.cache_file("recovery/annotation", root, error)) {
            if (std::exchange(st.copy_error, error) != error) s.log(core::Severity::Warning, "annotate", "the annotation's draft has no copy on the disk: " + error);
            return nullptr;
        }
        st.copy_error.clear();
        st.copy = std::make_unique<ann::DraftCopy>(root);
    }
    return st.copy.get();
}

// What the Scene view shows: the active scene, or the streamed world whichever of its chunks is active. No other open scene, so a recapture draws the same.
ann::WorldInfo shown_world(Session& s) {
    ann::WorldInfo w;
    const OpenDocument* const active = s.active();
    if (s.world_editing() != nullptr && (active == nullptr || s.in_edited_world(active->name))) w.scene = w.streamed_world = s.world_editing()->world;
    else if (active != nullptr) w.scene = active->name;
    if (!w.scene.empty()) w.scenes.push_back(w.scene);
    return w;
}

bool shows(Session& s, const ann::WorldInfo& of) {
    const ann::WorldInfo now = shown_world(s);
    return now.scene == of.scene && now.streamed_world == of.streamed_world;
}

// The scene a draft was drawn in comes to the front; false when it is not open or a Play has the view.
bool bring_to_front(Session& s, const ann::WorldInfo& of) {
    if (shows(s, of)) return true;
    if (s.playing() || s.document(of.scene) == nullptr) return false;
    s.set_active(of.scene);
    return shows(s, of);
}

std::string back_text(Session& s, const ann::Draft& d) {
    const ann::WorldInfo& of = d.info.world;
    return marks_text(d) + (of.scene.empty() || shows(s, of) ? std::string() : " in " + of.scene + ", which the view does not show");
}

// A fresh picture of what the Scene view shows, and what it was taken of.
void take_picture(Session& s, ViewportAnnotateState& st) {
    SceneView& view = scene_view(s);
    ann::Draft& d = st.desk.draft;
    std::vector<std::uint8_t> rgba;
    std::string error;
    std::uint32_t width = 640, height = 360;
    const bool shown = view.available() && view.read_display(rgba, error);
    if (view.available()) {
        width = std::max(1u, view.width());
        height = std::max(1u, view.height());
    }
    st.pictured = shown && rgba.size() == static_cast<std::size_t>(width) * height * 4u;
    if (!st.pictured) rgba.assign(static_cast<std::size_t>(width) * height * 4u, 28u);
    d.picture = std::make_shared<const std::vector<std::uint8_t>>(std::move(rgba));
    d.marks.set_picture(width, height);
    st.camera = s.camera;

    ann::Annotation& a = d.info;
    a = {};
    a.project_id = ann::project_id_slug(s.project()->name());
    a.source = "editor";
    a.status = "inbox";
    a.created_utc = now_utc();
    a.image.width = width;
    a.image.height = height;
    a.image.dpi_scale = view.scale();

    float rt[3], up[3], fw[3];
    camera_axes(s.camera, rt, up, fw);
    a.camera.eye = {s.camera.x, s.camera.y, s.camera.z};
    a.camera.forward = {fw[0], fw[1], fw[2]};
    a.camera.up = {up[0], up[1], up[2]};
    a.camera.vfov = s.camera.fov;
    a.camera.near_plane = 0.1f;
    a.camera.far_plane = 1000.0f;
    a.camera.aspect = static_cast<float>(width) / static_cast<float>(height);

    a.world = shown_world(s);

    a.environment.engine_version = std::string(core::version_string());
    a.environment.engine_commit = std::string(core::build_commit());
    a.environment.project_commit = ann::read_project_git_commit(s.project_folder());
    a.environment.profile = "desktop";
    a.environment.quality_tier = "high";
    a.environment.backend = "editor";
}

void show_draft_view(Session& s, const ViewportAnnotateState& st) {
    (void)bring_to_front(s, st.desk.draft.info.world);
    const Camera now = s.camera;
    s.camera = st.camera;
    s.camera.exposure = now.exposure;
    s.camera.ev100 = now.ev100;
    s.camera.post = now.post;
    s.camera_moved();
}

void keep_copy(Session& s, ViewportAnnotateState& st) {
    if (st.desk.draft.empty() && st.copy == nullptr) return;
    if (ann::DraftCopy* copy = draft_copy(s, st)) copy->follow(st.desk, [&st] { return camera_json(st.camera); });
}

// The draft lies in the inbox now: a fresh one takes its place, in a mode that closes.
void drop_saved(Session& s, ViewportAnnotateState& st) {
    ann::Draft next;
    next.marks.tool = st.desk.draft.marks.tool;
    next.marks.color = st.desk.draft.marks.color;
    next.category = st.desk.draft.category;
    st.desk = {};
    st.desk.draft = std::move(next);
    viewport_annotate_close(s);
}

bool picture_fits(const SceneView& view, const ann::Draft& d) { return !view.available() || (d.info.image.width == view.width() && d.info.image.height == view.height()); }
}  // namespace

bool viewport_annotate_open(Session& s, std::string& error) {
    if (!s.has_project()) { error = "no project is open"; return false; }
    ViewportAnnotateState& st = viewport_annotate_state(s);
    if (st.active) return true;
    st.error.clear();
    st.notice.clear();
    st.saved_id.clear();
    st.placed = false;
    if (!st.desk.draft.empty()) {
        show_draft_view(s, st);
        tell(st, "The draft is back: " + back_text(s, st.desk.draft));
    } else {
        take_picture(s, st);
        if (ann::DraftCopy* copy = draft_copy(s, st)) copy->look();
    }

    st.paused_play = false;
    if (s.playing()) {
        st.prev_play_paused = s.paused();
        if (!st.prev_play_paused) {
            (void)s.run("play.pause");
            st.paused_play = true;
        }
    }
    st.active = true;
    s.touch("annotate");
    return true;
}

// The mode stays until its pictures and marks lie in the inbox, and with marks that came meanwhile or could not be written it stays after that.
void viewport_annotate_save(Session& s, bool share, std::function<void(Session&, const std::string& package_dir, const std::string& error)> then) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    if (!st.active) return then(s, {}, std::string(kNotOpen));
    if (st.saving) return then(s, {}, "the annotation is being saved");
    struct Made { ann::Annotation a; std::string folder, error, late; };
    const auto made = std::make_shared<Made>();
    ann::Draft& d = st.desk.draft;
    (void)d.marks.cancel_drag();
    ann::Annotation& a = made->a;
    a = d.info;
    a.category = ann::valid_category(d.category) ? d.category : std::string("look");
    a.summary = d.summary;
    a.strokes = d.marks.strokes();
    a.pins = d.marks.pins();
    st.saving = true;
    st.error.clear();
    s.touch("annotate");
    const auto work = [made, share, raw = d.picture, project = s.project_folder()] {
        const ann::ImageInfo& image = made->a.image;
        assets::Image picture;
        picture.width = image.width;
        picture.height = image.height;
        picture.format = assets::PixelFormat::RGBA8;
        picture.pixels = *raw;
        const std::vector<std::uint8_t> raw_png = assets::encode_png(picture);
        ann::composite_rgba8(*raw, image.width, image.height, image.dpi_scale, made->a.strokes, made->a.pins, picture.pixels);
        const std::vector<std::uint8_t> ann_png = assets::encode_png(picture);
        const std::string root = ann::project_root(project);
        std::string& error = made->error;
        if (!platform::confinement_admits_write(platform::join(root, "inbox"), error)) return;
        if (share && !platform::confinement_admits_write(platform::join(root, "latest.json"), error)) return;
        if (!ann::write_annotation(root, made->a, raw_png, ann_png, made->folder, error)) return;
        error.clear();
        if (share && ann::write_latest(root, made->a, now_utc(), made->late)) made->late.clear();
    };
    const auto end = [made, share, key = ann::desk_key(st.desk), project = " the project " + s.project()->title(), then = std::move(then)](Session& to) {
        ViewportAnnotateState& now = viewport_annotate_state(to);
        now.saving = false;
        to.touch("annotate");
        if (!made->error.empty()) {
            if (now.active) now.error = "Not saved: " + made->error;
            to.log(core::Severity::Warning, "annotate", "the annotation was not saved in" + project + ", its marks stay: " + made->error);
            return then(to, made->folder, made->error);
        }
        std::string how;
        if (share) {
            platform::set_clipboard_text(made->folder);
            how = ", its path is on the clipboard";
            if (!made->late.empty()) how += "; annotations/latest.json does not name it: " + made->late;
        }
        if (ann::desk_key(now.desk) == key) drop_saved(to, now);
        else how += "; what changed meanwhile waits for the next save";
        const std::string name = made->a.summary.empty() ? made->a.id : made->a.summary + " (" + made->a.id + ")";
        tell(now, "Saved " + name + (share ? std::string() : " to the inbox") + how, made->a.id);
        to.log(core::Severity::Info, "annotate", "saved the annotation " + name + " to the inbox of" + project + how);
        then(to, made->folder, {});
    };
    std::string error;
    if (!s.saves_beside() || !s.start_background("annotate.save", "Save an annotation", work, end, error)) { work(); end(s); }
}

void viewport_annotate_close(Session& s) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    if (!st.active) return;
    st.active = false;
    st.error.clear();
    st.notice.clear();
    st.placed = false;
    (void)st.desk.draft.marks.cancel_drag();
    if (st.desk.draft.empty()) {
        st.desk.draft.picture.reset();
    } else {
        const EditorCommand* open = find_editor_command("annotate.open");
        const std::string key = open != nullptr && !open->shortcut.empty() ? " (" + std::string(open->shortcut) + ")" : std::string();
        s.log(core::Severity::Info, "annotate", "the annotation stays as a draft with " + marks_text(st.desk.draft) + "; Annotate" + key + " opens it again");
    }
    keep_copy(s, st);
    if (st.paused_play && s.playing() && s.paused() && !st.prev_play_paused && !s.run("play.pause").ok) s.pause(false);  // back as the mode found it, also for a caller who may resume no play
    st.paused_play = false;
    s.touch("annotate");
}

bool viewport_annotate_discard(Session& s) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    if (!st.desk.discard()) return false;
    st.discarded_camera = st.camera;
    st.error.clear();
    if (st.active) {
        take_picture(s, st);
        tell(st, "Discarded. Undo brings it back");
    } else {
        st.desk.draft.picture.reset();
        s.log(core::Severity::Info, "annotate", "the annotation's draft is discarded; Undo in the next one brings it back");
    }
    keep_copy(s, st);
    s.touch("annotate");
    return true;
}

bool viewport_annotate_step(Session& s, bool redo) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    const bool had = st.desk.discarded.has_value();
    if (redo ? st.desk.redo() : st.desk.undo()) {
        if (had && !st.desk.discarded.has_value()) {
            st.camera = st.discarded_camera;
            st.pictured = true;
            show_draft_view(s, st);
            tell(st, "The discarded draft is back: " + marks_text(st.desk.draft));
            s.touch("annotate");
        }
        return true;
    }
    s.note_in_view(std::string(redo ? "Redo" : "Undo") + " did nothing: the annotation has no step to " + (redo ? "do again" : "take back") + "; the scene's own steps wait until it closes");
    return false;
}

bool viewport_annotate_shows_picture(Session& s) {
    const ViewportAnnotateState& st = viewport_annotate_state(s);
    const ann::DraftDesk& desk = st.desk;
    return st.pictured && desk.draft.picture != nullptr && (!desk.draft.empty() || desk.draft.marks.live() != nullptr || picture_fits(scene_view(s), desk.draft));
}

void viewport_annotate_tick(Session& s, float dt) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    if (st.notice_left > 0 && (st.notice_left -= dt) <= 0) st.notice.clear();
    if (!s.has_project()) return;
    if (st.active && st.copy != nullptr && st.desk.draft.empty() && !st.desk.draft.marks.dragging()) {
        if (std::unique_ptr<ann::DraftCopy::Left> left = st.copy->take_left()) {
            left->draft.marks.tool = st.desk.draft.marks.tool;
            left->draft.marks.color = st.desk.draft.marks.color;
            st.desk.draft = std::move(left->draft);
            st.desk.changed();
            st.pictured = true;
            st.camera = s.camera;
            read_camera(left->view, st.camera);
            show_draft_view(s, st);
            tell(st, "The draft of the last session is back: " + back_text(s, st.desk.draft));
            s.touch("annotate");
        }
    }
    if (st.active && st.desk.draft.empty() && !st.desk.draft.marks.dragging()) {
        const SceneView& view = scene_view(s);
        const bool other = !shows(s, st.desk.draft.info.world), whole = st.half_shown && !view.stale();
        if (other || whole || !picture_fits(view, st.desk.draft) || (!st.pictured && view.available())) take_picture(s, st);
        if (other || whole) st.half_shown = other && view.stale();
    }
    keep_copy(s, st);
}

ann::Marks::Pick viewport_annotate_pick(Session& s) {
    return [&s](float u, float v, std::optional<ann::Pick3D>& p3d, std::optional<ann::PickUI>&) {
        SceneView& view = scene_view(s);
        if (!view.available()) return;
        const ViewportAnnotateState& st = viewport_annotate_state(s);
        const ann::Annotation& of = st.desk.draft.info;
        if (!bring_to_front(s, of.world)) return;
        const ann::ImageInfo& image = of.image;
        const Camera now = std::exchange(s.camera, st.camera);  // the pin belongs to the picture, wherever the camera went
        ann::Pick3D hit;
        std::string error;
        if (view.pick_part(u, v, static_cast<float>(image.width) / static_cast<float>(std::max(1u, image.height)), hit, error) && hit.hit) p3d = std::move(hit);
        s.camera = now;
    };
}

AnnotationDrafts annotation_drafts(Session& s) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    keep_copy(s, st);
    std::uint64_t scene_state = 0, game_state = 0;
    std::function<std::string()> scene, game = game_view_draft_keeper(s, game_state);
    if (!st.desk.draft.empty()) {
        if (st.copy != nullptr) scene = st.copy->keeper(scene_state);
        else scene = [why = st.copy_error] { return why; };
    }
    AnnotationDrafts out;
    if (!scene && !game) return out;
    out.state = scene_state * 0x100000001b3ULL ^ game_state;
    out.keep = [scene = std::move(scene), game = std::move(game)] {
        const auto lost = [](const char* view, const std::string& missing, const char* leave) {
            return missing.empty() ? missing : "the annotation in the " + std::string(view) + " view would be lost with its marks: " + missing + ". " + leave + ", or make room, and try again";
        };
        std::string why = scene ? lost("Scene", scene(), "Save or discard it (annotate.discard)") : std::string();
        if (why.empty() && game) why = lost("Game", game(), "Save it in Play Mode or discard it (annotate.discard with the view game)");
        return why;
    };
    return out;
}

bool annotation_drafts_kept(Session& s, std::string& why) {
    const AnnotationDrafts drafts = annotation_drafts(s);
    why = drafts.keep ? drafts.keep() : std::string();
    return why.empty();
}

void release_viewport_annotate(Session& s) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    st.paused_play = false;  // its Play Mode ends with the project, also under a save that ends here
    s.finish_background_job("annotate.save");  // into the project it was asked in
    viewport_annotate_close(s);
    keep_copy(s, st);
    s.command_state("annotate.viewport").reset();
}

bool viewport_annotate_key(Session& s, ui::Document& doc, const platform::Event& e) {
    ViewportAnnotateState& st = viewport_annotate_state(s);
    const ui::Element* bar = st.active ? doc.root().find("viewport-annotate-bar") : nullptr;
    if (bar == nullptr) return false;
    ann::Marks& marks = st.desk.draft.marks;
    ui::Element* const field = doc.focused() != nullptr && doc.focused()->text_field() ? doc.focused() : nullptr;
    const bool ours = field == nullptr || field->name() == "vp-ann-note" || field->name() == "vp-ann-summary";
    const bool accel = e.mods.control || e.mods.super;
    if (!ours) return false;
    if (e.key == platform::Key::Escape) {
        if (!marks.cancel_drag()) viewport_annotate_close(s);
        return true;
    }
    if (accel && (e.key == platform::Key::Enter || e.key == platform::Key::KpEnter)) {
        viewport_annotate_save(s, e.mods.shift, [](Session&, const std::string&, const std::string&) {});  // it tells its end itself
        return true;
    }
    // the mode's own key leaves it from its fields too, where a shortcut else waits
    ui::Shortcut pressed, own;
    if (const EditorCommand* open = find_editor_command("annotate.open"); field != nullptr && open != nullptr && ui::shortcut_of(e, pressed) && ui::parse_shortcut(open->shortcut, own) && pressed == own) {
        viewport_annotate_close(s);
        return true;
    }
    if (field != nullptr) return false;
    if (e.key == platform::Key::Backspace || e.key == platform::Key::Delete) {
        (void)marks.erase_selected();
        return true;
    }
    if (accel || e.mods.alt) return false;
    const std::optional<ann::Tool> tool = ann::tool_of_key(e.key);
    if (tool.has_value()) marks.tool = *tool;
    return tool.has_value();
}

void link_annotate_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("annotate.attach", "Attach Annotation", "Annotate", "", "attaches an inbox annotation to an existing tracked item, copying its PNG stills", kAttachParams, &ed_annotate_attach, true, false, true, None);
JAGE_EDITOR_COMMAND("annotate.capture", "Capture Annotation Pose", "Annotate", "", "captures a headless camera pose into the project annotation inbox in an isolated child process", kCaptureParams, &ed_annotate_capture, true, false, true, None);
JAGE_EDITOR_COMMAND("annotate.discard", "Discard Annotation Draft", "Annotate", "", "throws away the marks of the Scene view's annotation, which annotate.undo brings back until a new one begins, or the Game view's marks when the Scene view has none", kDiscardParams, &ed_annotate_discard, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.import", "Import Annotations", "Annotate", "", "imports annotation packages from a packaged development build inbox into the project inbox", kImportParams, &ed_annotate_import, true, false, true, None);
JAGE_EDITOR_COMMAND("annotate.jump_camera", "Jump to Annotation Camera", "Annotate", "", "moves the viewport or play camera to an annotation or item's recorded camera pose", kJumpParams, &ed_annotate_jump_camera, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.list", "List Annotations", "Annotate", "", "lists inbox annotations across project and packaged inboxes and tracked items", kListParams, &ed_annotate_list, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.match", "Match Annotation", "Annotate", "", "ranks existing tracked items matching an inbox annotation by deterministic anchor score", kMatchParams, &ed_annotate_match, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.open", "Annotate Viewport", "Annotate", "F9", "opens the annotation mode of the Scene view, or closes it and keeps the marks as a draft", kOpenParams, &ed_annotate_open, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.promote", "Promote Annotation", "Annotate", "", "promotes an inbox annotation into a committed tracked item under annotations/items/", kPromoteParams, &ed_annotate_promote, true, false, true, None);
JAGE_EDITOR_COMMAND("annotate.recapture", "Recapture Annotation", "Annotate", "", "renders an annotation or tracked item's saved camera pose in an isolated child process and writes after.png", kRecaptureParams, &ed_annotate_recapture, true, false, true, None);
JAGE_EDITOR_COMMAND("annotate.redo", "Redo Annotation Mark", "Annotate", "", "does the last undone step of the open annotation's marks again", kOpenParams, &ed_annotate_redo, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.resolve", "Resolve Annotation Item", "Annotate", "", "marks a tracked annotation item resolved or reopens it", kResolveParams, &ed_annotate_resolve, true, false, true, None);
JAGE_EDITOR_COMMAND("annotate.save", "Save Annotation", "Annotate", "", "writes the open annotation of the Scene view into the project inbox", kSaveParams, &ed_annotate_save, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.share", "Share Annotation with Agent", "Annotate", "", "writes annotations/latest.json pointing to an inbox package and copies its path to the clipboard", kIdOnlyParams, &ed_annotate_share, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.show", "Show Annotation", "Annotate", "", "returns the full JSON of an inbox annotation or tracked item", kIdOnlyParams, &ed_annotate_show, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.tool", "Annotation Tool", "Annotate", "", "chooses what the pointer draws in the Scene view's annotation: pin, arrow, rect or freehand", kToolParams, &ed_annotate_tool, true, false, false, None);
JAGE_EDITOR_COMMAND("annotate.undo", "Undo Annotation Mark", "Annotate", "", "takes back the last step of the open annotation's marks, or brings a discarded draft back; the scene stays as it is", kOpenParams, &ed_annotate_undo, true, false, false, None);

JAGE_TEST_SCENE_PROBE("annotate", "editor", &jage::editor::probe_annotate);
