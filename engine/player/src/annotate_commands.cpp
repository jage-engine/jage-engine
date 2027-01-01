#include "jage/player/annotate.hpp"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::player::annotate {
namespace {

bool parse_size_arg(std::string_view text, std::uint32_t& w, std::uint32_t& h) {
    const std::size_t x = text.find_first_of("xX");
    if (x == std::string_view::npos) return false;
    const std::string_view ws = text.substr(0, x);
    const std::string_view hs = text.substr(x + 1);
    std::uint32_t pw = 0, ph = 0;
    const auto r1 = std::from_chars(ws.data(), ws.data() + ws.size(), pw);
    const auto r2 = std::from_chars(hs.data(), hs.data() + hs.size(), ph);
    if (r1.ec != std::errc() || r1.ptr != ws.data() + ws.size() || r2.ec != std::errc() || r2.ptr != hs.data() + hs.size()) return false;
    if (pw < 16 || ph < 16 || pw > 8192 || ph > 8192) return false;
    w = pw;
    h = ph;
    return true;
}

bool parse_camera_arg(std::string_view text, CameraPose& out) {
    std::vector<float> vals;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t comma = text.find(',', pos);
        const std::string_view seg = text.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
        if (seg.empty()) return false;
        std::string s(seg);
        char* end = nullptr;
        const double v = std::strtod(s.c_str(), &end);
        if (end == s.c_str() || *end != '\0') return false;
        vals.push_back(static_cast<float>(clean_number(v)));
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    if (vals.size() != 10) return false;
    out = {};
    out.eye = {vals[0], vals[1], vals[2]};
    out.forward = {vals[3], vals[4], vals[5]};
    out.up = {vals[6], vals[7], vals[8]};
    out.vfov = vals[9];
    return true;
}

bool parse_pins_json(std::string_view json_text, std::vector<Pin>& out, std::string& error) {
    CaptureRequest req;
    const std::string wrapped = "{\"category\":\"look\",\"pins\":" + std::string(json_text) + "}";
    if (!parse_capture_request_json(wrapped, 0, req, error)) return false;
    out = std::move(req.pins);
    return true;
}

bool parse_strokes_json(std::string_view json_text, std::vector<Stroke>& out, std::string& error) {
    CaptureRequest req;
    const std::string wrapped = "{\"category\":\"look\",\"strokes\":" + std::string(json_text) + "}";
    if (!parse_capture_request_json(wrapped, 0, req, error)) return false;
    out = std::move(req.strokes);
    return true;
}

std::string now_utc() {
    char buf[21];
    platform::format_utc(platform::wall_ns(), buf);
    return buf;
}

int cmd_list(std::span<const std::string_view> args) {
    std::string project = ".";
    std::string kind = "inbox";
    std::string origin = "all";
    std::string status = "all";
    std::string category;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (a == "--kind" && i + 1 < args.size()) kind = std::string(args[++i]);
        else if (a == "--origin" && i + 1 < args.size()) origin = std::string(args[++i]);
        else if (a == "--status" && i + 1 < args.size()) status = std::string(args[++i]);
        else if (a == "--category" && i + 1 < args.size()) category = std::string(args[++i]);
        else if (a == "--json") json = true;
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (kind != "inbox" && kind != "items" && kind != "all") {
        core::emit(core::Severity::Error, "annotate", "--kind takes inbox, items or all");
        return 2;
    }
    if (origin != "all" && origin != "project" && origin != "packaged") {
        core::emit(core::Severity::Error, "annotate", "--origin takes all, project or packaged");
        return 2;
    }
    if (!category.empty() && !valid_category(category)) {
        core::emit(core::Severity::Error, "annotate", "unknown category " + category);
        return 2;
    }

    std::vector<InboxEntry> entries;
    std::string packaged_refused;
    if (kind == "inbox" || kind == "all") {
        for (InboxEntry& e : list_inbox(project, origin, category, &packaged_refused)) {
            if (status == "all" || e.annotation.status == status) entries.push_back(std::move(e));
        }
    }
    if (!packaged_refused.empty() && origin == "packaged") { core::emit(core::Severity::Error, "annotate", packaged_refused); return 1; }
    std::vector<Item> items;
    if (kind == "items" || kind == "all") {
        items = list_items(project, status, category);
    }

    if (json) {
        core::json::Array inbox_arr;
        for (const InboxEntry& e : entries) {
            core::json::Object o;
            o.emplace_back("id", core::json::Value(e.annotation.id));
            o.emplace_back("origin", core::json::Value(e.origin));
            o.emplace_back("root", core::json::Value(e.root));
            o.emplace_back("package_dir", core::json::Value(e.package_dir));
            o.emplace_back("category", core::json::Value(e.annotation.category));
            o.emplace_back("status", core::json::Value(e.annotation.status));
            o.emplace_back("item_id", core::json::Value(e.annotation.item_id));
            o.emplace_back("summary", core::json::Value(e.annotation.summary));
            o.emplace_back("created_utc", core::json::Value(e.annotation.created_utc));
            o.emplace_back("project_commit", core::json::Value(e.annotation.environment.project_commit));
            if (e.annotation.environment.project_dirty) o.emplace_back("project_dirty", core::json::Value(*e.annotation.environment.project_dirty));
            o.emplace_back("pins", core::json::Value(static_cast<std::int64_t>(e.annotation.pins.size())));
            inbox_arr.emplace_back(std::move(o));
        }
        core::json::Array items_arr;
        for (const Item& it : items) {
            core::json::Object o;
            o.emplace_back("id", core::json::Value(it.id));
            o.emplace_back("status", core::json::Value(it.status));
            o.emplace_back("category", core::json::Value(it.category));
            o.emplace_back("title", core::json::Value(it.title));
            o.emplace_back("external_id", core::json::Value(it.external_id));
            o.emplace_back("primary_annotation_id", core::json::Value(it.primary_annotation_id));
            o.emplace_back("evidence", core::json::Value(static_cast<std::int64_t>(it.evidence.size())));
            o.emplace_back("updated_utc", core::json::Value(it.updated_utc));
            items_arr.emplace_back(std::move(o));
        }
        core::json::Object root;
        root.emplace_back("inbox", core::json::Value(std::move(inbox_arr)));
        if (!packaged_refused.empty()) root.emplace_back("packaged_refused", core::json::Value(packaged_refused));
        if (kind == "items" || kind == "all") root.emplace_back("items", core::json::Value(std::move(items_arr)));
        std::printf("%s\n", core::json::write(core::json::Value(std::move(root))).c_str());
    } else {
        if (!packaged_refused.empty()) core::emit(core::Severity::Warning, "annotate", packaged_refused);
        for (const InboxEntry& e : entries) {
            const auto& env = e.annotation.environment;
            std::printf("%s\t%s\t%s\t%s\t%s%s\n", e.annotation.id.c_str(), e.origin.c_str(), e.annotation.category.c_str(), e.annotation.summary.c_str(),
                        env.project_commit.c_str(), env.project_dirty.value_or(false) ? " (dirty)" : "");
        }
        for (const Item& it : items) {
            std::printf("%s\titem\t%s\t%s\n", it.id.c_str(), it.status.c_str(), it.title.c_str());
        }
    }
    return 0;
}

int cmd_import(std::span<const std::string_view> args) {
    std::string project = ".";
    std::string dir;
    bool packaged = false;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (a == "--packaged") packaged = true;
        else if (a == "--json") json = true;
        else if (!a.starts_with('-') && dir.empty()) dir = std::string(a);
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (packaged) {
        if (!dir.empty()) {
            core::emit(core::Severity::Error, "annotate", "pass either <dir> or --packaged, not both");
            return 2;
        }
        std::string refused;
        dir = packaged_root_for_project(project, &refused);
        if (dir.empty()) { core::emit(core::Severity::Error, "annotate", refused); return 1; }
    }
    if (dir.empty()) {
        core::emit(core::Severity::Error, "annotate", "import requires <dir> or --packaged");
        return 2;
    }
    ImportResult res;
    std::string error;
    if (!import_directory(project, dir, res, error)) {
        core::emit(core::Severity::Error, "annotate", error);
        return 1;
    }
    if (json) {
        core::json::Array imported;
        for (const ImportedPackage& p : res.imported) {
            core::json::Object o;
            o.emplace_back("source_id", core::json::Value(p.source_id));
            o.emplace_back("id", core::json::Value(p.id));
            o.emplace_back("package_dir", core::json::Value(p.package_dir));
            o.emplace_back("source_kept", core::json::Value(p.source_kept));
            imported.emplace_back(std::move(o));
        }
        core::json::Array skipped;
        for (const SkippedPackage& s : res.skipped) {
            core::json::Object o;
            o.emplace_back("path", core::json::Value(s.path));
            o.emplace_back("reason", core::json::Value(s.reason));
            skipped.emplace_back(std::move(o));
        }
        core::json::Object root;
        root.emplace_back("imported", core::json::Value(std::move(imported)));
        root.emplace_back("skipped", core::json::Value(std::move(skipped)));
        std::printf("%s\n", core::json::write(core::json::Value(std::move(root))).c_str());
    } else {
        std::printf("imported %zu, skipped %zu\n", res.imported.size(), res.skipped.size());
    }
    return 0;
}

int cmd_show(std::span<const std::string_view> args) {
    std::string project = ".";
    std::string id;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (a == "--json") json = true;
        else if (!a.starts_with('-') && id.empty()) id = std::string(a);
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (id.empty()) {
        core::emit(core::Severity::Error, "annotate", "show requires <id>");
        return 2;
    }
    const std::string root = project_root(project);
    Item item;
    std::string err;
    if (read_item(root, id, item, err)) {
        if (json) std::printf("%s\n", core::json::write(to_json(item)).c_str());
        else std::printf("%s\t%s\t%s\t%s\n", item.id.c_str(), item.status.c_str(), item.category.c_str(), item.title.c_str());
        return 0;
    }
    InboxEntry inbox;
    if (find_inbox_package(project, id, inbox, err)) {
        if (json) std::printf("%s\n", core::json::write(to_json(inbox.annotation)).c_str());
        else std::printf("%s\t%s\t%s\t%s\n", inbox.annotation.id.c_str(), inbox.origin.c_str(), inbox.annotation.category.c_str(), inbox.annotation.summary.c_str());
        return 0;
    }
    core::emit(core::Severity::Error, "annotate", err);
    return 1;
}

int cmd_capture(std::span<const std::string_view> args) {
    CapturePoseRequest req;
    req.project_folder = ".";
    bool json = false;
    std::string pins_text, pins_file, strokes_text, strokes_file;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) req.project_folder = std::string(args[++i]);
        else if (a == "--scene" && i + 1 < args.size()) req.scene = std::string(args[++i]);
        else if (a == "--stream" && i + 1 < args.size()) req.stream_world = std::string(args[++i]);
        else if (a == "--tier" && i + 1 < args.size()) req.tier = std::string(args[++i]);
        else if (a == "--size" && i + 1 < args.size()) {
            if (!parse_size_arg(args[++i], req.width, req.height)) {
                core::emit(core::Severity::Error, "annotate", "invalid --size (expected WxH)");
                return 2;
            }
        } else if (a == "--camera" && i + 1 < args.size()) {
            CameraPose cam;
            if (!parse_camera_arg(args[++i], cam)) {
                core::emit(core::Severity::Error, "annotate", "invalid --camera (expected 10 comma-separated numbers)");
                return 2;
            }
            req.camera = cam;
        } else if (a == "--category" && i + 1 < args.size()) req.category = std::string(args[++i]);
        else if (a == "--summary" && i + 1 < args.size()) req.summary = std::string(args[++i]);
        else if (a == "--pins" && i + 1 < args.size()) pins_text = std::string(args[++i]);
        else if (a == "--pins-file" && i + 1 < args.size()) pins_file = std::string(args[++i]);
        else if (a == "--strokes" && i + 1 < args.size()) strokes_text = std::string(args[++i]);
        else if (a == "--strokes-file" && i + 1 < args.size()) strokes_file = std::string(args[++i]);
        else if (a == "--id" && i + 1 < args.size()) req.explicit_id = std::string(args[++i]);
        else if (a == "--share") req.share = true;
        else if (a == "--with-telemetry") req.with_telemetry = true;
        else if (a == "--json") json = true;
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    std::string err;
    if (!pins_file.empty()) {
        if (!platform::read_text(pins_file, pins_text)) { core::emit(core::Severity::Error, "annotate", "cannot read " + pins_file); return 1; }
    }
    if (!pins_text.empty() && !parse_pins_json(pins_text, req.pins, err)) {
        core::emit(core::Severity::Error, "annotate", "invalid pins: " + err);
        return 2;
    }
    if (!strokes_file.empty()) {
        if (!platform::read_text(strokes_file, strokes_text)) { core::emit(core::Severity::Error, "annotate", "cannot read " + strokes_file); return 1; }
    }
    if (!strokes_text.empty() && !parse_strokes_json(strokes_text, req.strokes, err)) {
        core::emit(core::Severity::Error, "annotate", "invalid strokes: " + err);
        return 2;
    }

    CapturePoseResult res;
    if (!render_camera_pose(req, res, err)) {
        core::emit(core::Severity::Error, "annotate", err);
        return 1;
    }
    if (json) {
        core::json::Object o;
        o.emplace_back("id", core::json::Value(res.annotation.id));
        o.emplace_back("package_dir", core::json::Value(res.package_dir));
        o.emplace_back("shared", core::json::Value(res.shared));
        o.emplace_back("annotation", to_json(res.annotation));
        std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
    } else {
        std::printf("%s\t%s\n", res.annotation.id.c_str(), res.package_dir.c_str());
    }
    return 0;
}

int cmd_match(std::span<const std::string_view> args) {
    std::string project = ".";
    std::string id;
    std::size_t limit = 5;
    bool include_resolved = false;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (a == "--limit" && i + 1 < args.size()) {
            const std::string_view n = args[++i];
            std::size_t v = 0;
            const auto r = std::from_chars(n.data(), n.data() + n.size(), v);
            if (r.ec != std::errc() || r.ptr != n.data() + n.size()) { core::emit(core::Severity::Error, "annotate", "invalid --limit"); return 2; }
            limit = v;
        } else if (a == "--include-resolved") include_resolved = true;
        else if (a == "--json") json = true;
        else if (!a.starts_with('-') && id.empty()) id = std::string(a);
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (id.empty()) { core::emit(core::Severity::Error, "annotate", "match requires <annotation-id>"); return 2; }
    InboxEntry inbox;
    std::string err;
    if (!find_inbox_package(project, id, inbox, err)) { core::emit(core::Severity::Error, "annotate", err); return 1; }
    const std::vector<Item> items = list_items(project, "all");
    const MatchResult res = match_inbox(inbox.annotation, items, limit, include_resolved);
    if (json) {
        std::printf("%s\n", core::json::write(to_json(res)).c_str());
    } else {
        std::printf("recommendation: %s (%zu candidates)\n", res.recommendation.c_str(), res.candidates.size());
        for (const MatchCandidate& c : res.candidates) {
            std::printf("  %s\t%u\t%s\n", c.item_id.c_str(), c.score_bp, c.title.c_str());
        }
    }
    return 0;
}

int cmd_attach(std::span<const std::string_view> args) {
    std::string project = ".";
    std::string ann_id, item_id;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (a == "--json") json = true;
        else if (!a.starts_with('-') && ann_id.empty()) ann_id = std::string(a);
        else if (!a.starts_with('-') && item_id.empty()) item_id = std::string(a);
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (ann_id.empty() || item_id.empty()) {
        core::emit(core::Severity::Error, "annotate", "attach requires <annotation-id> <item-id>");
        return 2;
    }
    Item item;
    std::string err;
    if (!attach_annotation(project, ann_id, item_id, now_utc(), item, err)) {
        core::emit(core::Severity::Error, "annotate", err);
        return 1;
    }
    if (json) std::printf("%s\n", core::json::write(to_json(item)).c_str());
    else std::printf("attached %s to %s\n", ann_id.c_str(), item.id.c_str());
    return 0;
}

int cmd_promote(std::span<const std::string_view> args) {
    std::string project = ".";
    std::string ann_id, title, external_id, explicit_id;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (a == "--title" && i + 1 < args.size()) title = std::string(args[++i]);
        else if (a == "--external-id" && i + 1 < args.size()) external_id = std::string(args[++i]);
        else if (a == "--id" && i + 1 < args.size()) explicit_id = std::string(args[++i]);
        else if (a == "--json") json = true;
        else if (!a.starts_with('-') && ann_id.empty()) ann_id = std::string(a);
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (ann_id.empty()) { core::emit(core::Severity::Error, "annotate", "promote requires <annotation-id>"); return 2; }
    Item item;
    std::string err;
    if (!promote_annotation(project, ann_id, title, external_id, explicit_id, now_utc(), item, err)) {
        core::emit(core::Severity::Error, "annotate", err);
        return 1;
    }
    if (json) std::printf("%s\n", core::json::write(to_json(item)).c_str());
    else std::printf("promoted %s -> %s\n", ann_id.c_str(), item.id.c_str());
    return 0;
}

int cmd_resolve(std::span<const std::string_view> args) {
    std::string project = ".";
    std::string item_id, note, external_id;
    bool has_external_id = false;
    bool reopen = false;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (a == "--reopen") reopen = true;
        else if (a == "--note" && i + 1 < args.size()) note = std::string(args[++i]);
        else if (a == "--external-id" && i + 1 < args.size()) { external_id = std::string(args[++i]); has_external_id = true; }
        else if (a == "--json") json = true;
        else if (!a.starts_with('-') && item_id.empty()) item_id = std::string(a);
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (item_id.empty()) { core::emit(core::Severity::Error, "annotate", "resolve requires <item-id>"); return 2; }
    Item item;
    std::string err;
    const std::optional<std::string_view> ext = has_external_id ? std::optional<std::string_view>(external_id) : std::nullopt;
    if (!resolve_item(project, item_id, reopen, note, ext, now_utc(), item, err)) {
        core::emit(core::Severity::Error, "annotate", err);
        return 1;
    }
    if (json) std::printf("%s\n", core::json::write(to_json(item)).c_str());
    else std::printf("%s\t%s\n", item.id.c_str(), item.status.c_str());
    return 0;
}

int cmd_recapture(std::span<const std::string_view> args) {
    RecaptureRequest req;
    req.project_folder = ".";
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--project" && i + 1 < args.size()) req.project_folder = std::string(args[++i]);
        else if (a == "--out" && i + 1 < args.size()) req.out_path = std::string(args[++i]);
        else if (a == "--size" && i + 1 < args.size()) {
            if (!parse_size_arg(args[++i], req.width, req.height)) {
                core::emit(core::Severity::Error, "annotate", "invalid --size (expected WxH)");
                return 2;
            }
        } else if (a == "--json") json = true;
        else if (!a.starts_with('-') && req.id.empty()) req.id = std::string(a);
        else {
            core::emit(core::Severity::Error, "annotate", "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (req.id.empty()) { core::emit(core::Severity::Error, "annotate", "recapture requires <id>"); return 2; }
    RecaptureResult res;
    std::string err;
    if (!recapture_annotation(req, res, err)) {
        core::emit(core::Severity::Error, "annotate", err);
        return 1;
    }
    if (json) {
        core::json::Object o;
        o.emplace_back("annotation_id", core::json::Value(res.annotation_id));
        o.emplace_back("item_id", core::json::Value(res.item_id));
        o.emplace_back("out", core::json::Value(res.out_path));
        o.emplace_back("width", core::json::Value(static_cast<std::int64_t>(res.width)));
        o.emplace_back("height", core::json::Value(static_cast<std::int64_t>(res.height)));
        o.emplace_back("mean_diff", core::json::Value(clean_number(res.mean_diff)));
        o.emplace_back("max_diff", core::json::Value(static_cast<std::int64_t>(res.max_diff)));
        o.emplace_back("over_8", core::json::Value(static_cast<std::int64_t>(res.over_8)));
        o.emplace_back("settle_frames", core::json::Value(static_cast<std::int64_t>(res.settle_frames)));
        std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
    } else {
        std::printf("%s\t%s\tmean=%.3f\tmax=%u\tover8=%llu\n", res.annotation_id.c_str(), res.out_path.c_str(),
                    res.mean_diff, res.max_diff, static_cast<unsigned long long>(res.over_8));
    }
    return 0;
}

int cmd_annotate(std::span<const std::string_view> args) {
    if (args.empty()) {
        core::emit(core::Severity::Error, "annotate", "requires a subcommand: list, show, import, capture, match, attach, promote, resolve or recapture");
        return 2;
    }
    const std::string_view sub = args.front();
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "list") return cmd_list(rest);
    if (sub == "show") return cmd_show(rest);
    if (sub == "import") return cmd_import(rest);
    if (sub == "capture") return cmd_capture(rest);
    if (sub == "match") return cmd_match(rest);
    if (sub == "attach") return cmd_attach(rest);
    if (sub == "promote") return cmd_promote(rest);
    if (sub == "resolve") return cmd_resolve(rest);
    if (sub == "recapture") return cmd_recapture(rest);
    core::emit(core::Severity::Error, "annotate", "unknown subcommand " + std::string(sub));
    return 2;
}

}  // namespace
}  // namespace jage::player::annotate

JAGE_COMMAND("annotate", "player", "inspect, triage, capture and recapture development annotations",
             "list [--project <dir>] [--kind <inbox|items|all>] [--origin <all|project|packaged>] [--status <status>] [--category <cat>] [--json] | show <id> [--project <dir>] [--json] | import [<dir>] [--project <dir>] [--packaged] [--json] | capture [--project <dir>] [--scene <name>] [--stream <world>] [--tier low|deck|medium|high|<one of the project's>] [--size <WxH>] [--camera <spec>] [--category <cat>] [--summary <text>] [--pins <json>] [--pins-file <file>] [--strokes <json>] [--strokes-file <file>] [--id <id>] [--share] [--with-telemetry] [--json] | match <annotation-id> [--project <dir>] [--limit <n>] [--include-resolved] [--json] | attach <annotation-id> <item-id> [--project <dir>] [--json] | promote <annotation-id> [--project <dir>] [--title <text>] [--external-id <str>] [--id <item-id>] [--json] | resolve <item-id> [--project <dir>] [--reopen] [--note <text>] [--external-id <str>] [--json] | recapture <id> [--project <dir>] [--out <file>] [--size <WxH>] [--json]",
             &jage::player::annotate::cmd_annotate, None,
             {.values = "kind origin status category scene stream tier size camera summary pins strokes id limit title external-id note",
              .paths = "project pins-file strokes-file out",
              .flags = "json packaged share with-telemetry include-resolved reopen"});
