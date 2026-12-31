#include "jage/editor/asset_files.hpp"
#include "jage/editor/held_read.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/annotate.hpp"

namespace jage::editor {
namespace {

namespace ann = jage::player::annotate;
using core::json::Object;
using core::json::Value;

Value make_obj(std::initializer_list<std::pair<const char*, Value>> kv) {
    Object o;
    for (const auto& [k, v] : kv) o.emplace_back(k, v);
    return Value(std::move(o));
}

bool icontains(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    auto lower = [](unsigned char c) { return static_cast<char>(std::tolower(c)); };
    std::string h, n;
    h.reserve(hay.size());
    n.reserve(needle.size());
    for (char c : hay) h.push_back(lower(static_cast<unsigned char>(c)));
    for (char c : needle) n.push_back(lower(static_cast<unsigned char>(c)));
    return h.find(n) != std::string::npos;
}

std::string format_camera_meta(const ann::CameraPose& c) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "cam (%.2f, %.2f, %.2f) fwd (%.2f, %.2f, %.2f) fov %.1f",
                  static_cast<double>(c.eye[0]), static_cast<double>(c.eye[1]), static_cast<double>(c.eye[2]),
                  static_cast<double>(c.forward[0]), static_cast<double>(c.forward[1]), static_cast<double>(c.forward[2]),
                  static_cast<double>(c.vfov));
    return buf;
}

void stroke_notes(ui::Element& parent, const std::vector<ann::Stroke>& strokes) {
    for (std::size_t i = 0; i < strokes.size(); ++i) {
        const ann::Stroke& stroke = strokes[i];
        if (!stroke.note.empty())
            add_child(parent, "Label", "", "jage-selectable", stroke.kind + " #" + std::to_string(i + 1) + " " + stroke.note);
    }
}

class AnnotationsPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "annotations"; }

    void tick(Session& s, ui::Element&, float) override {
        if (s.has_project() && looks_.due(s) && turn_of(s) != listed_turn_) dirty = true;
    }
    void build(Session& s, ui::Element& root) override {
        if (!s.has_project()) {
            add_child(root, "Label", "ann-empty", "jage-hint", "Open a project to inspect development annotations.");
            return;
        }

        if (std::string id = std::exchange(viewport_annotate_state(s).show_id, {}); !id.empty()) {
            view_items_ = false;
            status_filter_ = "all";
            category_filter_.clear();
            search_.clear();
            selected_id_ = std::move(id);
        }
        listed_folders_ = folders_of(s);
        listed_turn_ = turn_of(s);
        const Listed* const listed = listed_.now(s, category_filter_, listed_turn_, [folder = s.project_folder(), category = category_filter_] {
            Listed l;
            l.inbox = ann::list_inbox(folder, "all", category, &l.packaged_refused);
            l.items = ann::list_items(folder, "all", category);
            return l;
        }, [this] { dirty = true; });
        static const Listed kNone;
        const std::string& packaged_refused = (listed != nullptr ? listed : &kNone)->packaged_refused;
        const std::vector<ann::InboxEntry>& all_inbox = (listed != nullptr ? listed : &kNone)->inbox;
        const std::vector<ann::Item>& all_items = (listed != nullptr ? listed : &kNone)->items;

        std::size_t packaged_count = 0;
        std::vector<ann::InboxEntry> filtered_inbox;
        for (const ann::InboxEntry& e : all_inbox) {
            if (e.origin == "packaged") ++packaged_count;
            if (status_filter_ != "all" && e.annotation.status != status_filter_) continue;
            if (!search_.empty() && !icontains(e.annotation.id, search_) && !icontains(e.annotation.summary, search_)) continue;
            filtered_inbox.push_back(e);
        }
        std::vector<ann::Item> filtered_items;
        for (const ann::Item& it : all_items) {
            if (status_filter_ != "all" && it.status != status_filter_) continue;
            if (!search_.empty() && !icontains(it.id, search_) && !icontains(it.title, search_) && !icontains(it.external_id, search_)) continue;
            filtered_items.push_back(it);
        }

        // Top panel bar.
        ui::Element& bar = add_child(root, "VisualElement", "ann-bar", "jage-panelbar");
        ui::Element& tabs = add_child(bar, "VisualElement", "ann-tabs", "jage-segment");
        ui::Element& inbox_btn = add_child(tabs, "Button", "ann-tab-inbox",
                                           view_items_ ? "jage-seg" : "jage-seg jage-seg--on",
                                           "Inbox (" + std::to_string(all_inbox.size()) + ")");
        inbox_btn.on_click = [this, &s](ui::Element&) { view_items_ = false; selected_id_.clear(); dirty = true; s.touch(); };
        ui::Element& items_btn = add_child(tabs, "Button", "ann-tab-items",
                                           view_items_ ? "jage-seg jage-seg--on" : "jage-seg",
                                           "Items (" + std::to_string(all_items.size()) + ")");
        items_btn.on_click = [this, &s](ui::Element&) { view_items_ = true; selected_id_.clear(); dirty = true; s.touch(); };
        segment_ends(tabs);

        ui::Element& cat_dd = add_child(bar, "Dropdown", "ann-filter-category");
        cat_dd.set_attribute("choices", "All categories,look,ui,physics,audio,performance,gameplay");
        const std::vector<std::string> cats = {"", "look", "ui", "physics", "audio", "performance", "gameplay"};
        for (std::size_t i = 0; i < cats.size(); ++i) if (cats[i] == category_filter_) cat_dd.set_selected_index(i);
        cat_dd.on_change = [this, &s, cats](ui::Element& e) {
            const std::size_t idx = e.selected_index();
            category_filter_ = idx < cats.size() ? cats[idx] : std::string{};
            dirty = true;
            s.touch();
        };

        ui::Element& st_dd = add_child(bar, "Dropdown", "ann-filter-status");
        const std::vector<std::string> statuses = view_items_
            ? std::vector<std::string>{"all", "open", "resolved"}
            : std::vector<std::string>{"all", "inbox", "attached", "promoted"};
        st_dd.set_attribute("choices", view_items_ ? "all,open,resolved" : "all,inbox,attached,promoted");
        std::size_t st_idx = 0;
        for (std::size_t i = 0; i < statuses.size(); ++i) if (statuses[i] == status_filter_) st_idx = i;
        st_dd.set_selected_index(st_idx);
        st_dd.on_change = [this, &s, statuses](ui::Element& e) {
            const std::size_t idx = e.selected_index();
            status_filter_ = idx < statuses.size() ? statuses[idx] : std::string("all");
            dirty = true;
            s.touch();
        };

        ui::Element& search = add_child(bar, "TextField", "ann-search", "jage-grow", search_);
        search.set_attribute("placeholder", "Filter annotations");
        search.on_change = [this, &s](ui::Element& e) { search_ = e.text(); dirty = true; s.touch(); };

        if (packaged_count > 0) {
            ui::Element& imp = add_child(bar, "Button", "ann-import-packaged", "", "Import (" + std::to_string(packaged_count) + ")");
            imp.on_click = [&s](ui::Element&) { (void)s.run("annotate.import", make_obj({{"packaged", Value(true)}})); };
        }
        ui::Element& cap = add_icon_text_button(bar, "ann-new-capture", Icon::Annotate, "New Capture", command_tooltip("annotate.open"));
        cap.on_click = [&s](ui::Element&) { (void)s.run("annotate.open"); };
        ui::Element& ref = add_icon_button(bar, "ann-refresh", Icon::Refresh, "Refresh annotations");
        ref.on_click = [this, &s](ui::Element&) { ++asked_; dirty = true; s.touch(); };

        if (!packaged_refused.empty() && platform::confinement() == nullptr) add_child(root, "Label", "ann-packaged-refused", "jage-hint", packaged_refused);

        // Body: left list + right detail.
        ui::Element& body = add_child(root, "VisualElement", "ann-body", "jage-browser jage-grow");
        ui::Element& list = add_child(body, "ScrollView", "ann-list", "jage-annotate-list");
        ui::Element& detail = add_child(body, "ScrollView", "ann-detail", "jage-annotate-detail");

        if (!view_items_) {
            if (filtered_inbox.empty()) {
                add_child(list, "Label", "ann-list-empty", "jage-hint", "No inbox captures.");
                add_child(detail, "Label", "ann-detail-empty", "jage-hint", "Press F9 in the Viewport or Play Mode to capture an annotation.");
                return;
            }
            const ann::InboxEntry* selected = &filtered_inbox.front();
            for (const ann::InboxEntry& e : filtered_inbox) {
                if (e.annotation.id == selected_id_) { selected = &e; break; }
            }
            selected_id_ = selected->annotation.id;

            for (const ann::InboxEntry& e : filtered_inbox) {
                const bool is_sel = e.annotation.id == selected_id_;
                ui::Element& row = add_child(list, "VisualElement", "ann-row-" + e.annotation.id,
                                             is_sel ? "jage-row jage-row--selected" : "jage-row");
                row.set_picking(true);
                const std::string thumb_prefix = e.origin == "packaged" ? "annotation-packaged:" : "annotation:";
                const std::string thumb_file = e.annotation.files.annotated.empty() ? "annotated.png" : e.annotation.files.annotated;
                ui::Element& thumb = add_child(row, "Image", "ann-thumb-" + e.annotation.id, "jage-annotate-thumb");
                thumb.set_attribute("source", thumb_prefix + "inbox/" + e.annotation.id + "/" + thumb_file);
                ui::Element& meta = add_child(row, "VisualElement", "", "jage-grow");
                add_child(meta, "Label", "", "jage-row__name", e.annotation.summary.empty() ? e.annotation.id : e.annotation.summary);
                ui::Element& badges = add_child(meta, "VisualElement", "", "jage-row");
                add_child(badges, "Label", "", "jage-annotate-badge", e.origin);
                add_child(badges, "Label", "", "jage-annotate-badge", e.annotation.category);
                add_child(badges, "Label", "", "jage-meta", e.annotation.status + " (" + std::to_string(e.annotation.pins.size()) + " pins)");
                const std::string eid = e.annotation.id;
                row.on_click = [this, &s, eid](ui::Element&) { selected_id_ = eid; dirty = true; s.touch(); };
            }
            build_inbox_detail(s, detail, *selected, all_items);
        } else {
            if (filtered_items.empty()) {
                add_child(list, "Label", "ann-list-empty", "jage-hint", "No tracked items.");
                add_child(detail, "Label", "ann-detail-empty", "jage-hint", "Promote an inbox capture to create a tracked item.");
                return;
            }
            const ann::Item* selected = &filtered_items.front();
            for (const ann::Item& it : filtered_items) {
                if (it.id == selected_id_) { selected = &it; break; }
            }
            selected_id_ = selected->id;

            for (const ann::Item& it : filtered_items) {
                const bool is_sel = it.id == selected_id_;
                ui::Element& row = add_child(list, "VisualElement", "ann-row-" + it.id,
                                             is_sel ? "jage-row jage-row--selected" : "jage-row");
                row.set_picking(true);
                if (!it.evidence.empty() && !it.evidence.front().annotated.empty()) {
                    ui::Element& thumb = add_child(row, "Image", "ann-thumb-" + it.id, "jage-annotate-thumb");
                    thumb.set_attribute("source", "annotation:" + it.evidence.front().annotated);
                }
                ui::Element& meta = add_child(row, "VisualElement", "", "jage-grow");
                add_child(meta, "Label", "", "jage-row__name", it.title.empty() ? it.id : it.title);
                ui::Element& badges = add_child(meta, "VisualElement", "", "jage-row");
                add_child(badges, "Label", "", "jage-annotate-badge", it.status);
                add_child(badges, "Label", "", "jage-annotate-badge", it.category);
                add_child(badges, "Label", "", "jage-meta", std::to_string(it.evidence.size()) + " captures");
                const std::string iid = it.id;
                row.on_click = [this, &s, iid](ui::Element&) { selected_id_ = iid; dirty = true; s.touch(); };
            }
            build_item_detail(s, detail, *selected);
        }
    }

private:
    // A captured figure's last seconds in their window; `file` below the annotations folder, or the packaged build's.
    static void animation_button(Session& s, ui::Element& parent, const std::string& name, const std::string& file) {
        if (file.empty()) return;
        ui::Element& show = add_child(parent, "Button", name, "", "Show Animation");
        show.set_attribute("tooltip", "Opens the figure's last seconds before the capture in the Animation Rewind window");
        show.on_click = [&s, file](ui::Element&) {
            (void)s.run("anim.rewind.open", make_obj({{"path", Value(file)}}));
            (void)s.run("window.show", make_obj({{"panel", Value("animrewind")}}));
        };
    }
    void build_inbox_detail(Session& s, ui::Element& detail, const ann::InboxEntry& entry, const std::vector<ann::Item>& all_items) {
        const ann::Annotation& a = entry.annotation;
        add_child(detail, "Label", "ann-detail-title", "jage-title", a.id + " (" + entry.origin + " / " + a.category + ")");
        if (!a.summary.empty()) add_child(detail, "Label", "ann-detail-summary", "jage-selectable", a.summary);

        // Preview mode switcher + image.
        ui::Element& mode_bar = add_child(detail, "VisualElement", "ann-preview-modes", "jage-segment");
        for (const char* mode : {"annotated", "raw", "after"}) {
            if (std::string_view(mode) == "after" && a.files.after.empty()) continue;
            ui::Element& mb = add_child(mode_bar, "Button", std::string("ann-mode-") + mode,
                                        preview_mode_ == mode ? "jage-seg jage-seg--on" : "jage-seg", mode);
            const std::string m = mode;
            mb.on_click = [this, &s, m](ui::Element&) { preview_mode_ = m; dirty = true; s.touch(); };
        }
        segment_ends(mode_bar);

        const std::string prefix = entry.origin == "packaged" ? "annotation-packaged:" : "annotation:";
        std::string file = a.files.annotated.empty() ? "annotated.png" : a.files.annotated;
        if (preview_mode_ == "raw" && !a.files.raw.empty()) file = a.files.raw;
        else if (preview_mode_ == "after" && !a.files.after.empty()) file = a.files.after;
        ui::Element& preview = add_child(detail, "Image", "ann-preview", "jage-annotate-preview");
        preview.set_attribute("source", prefix + "inbox/" + a.id + "/" + file);

        // Actions row.
        ui::Element& actions = add_child(detail, "VisualElement", "ann-actions", "jage-toolbar");
        const std::string ann_id = a.id;
        ui::Element& jump_btn = add_child(actions, "Button", "ann-jump-camera", "", "Jump to Camera");
        jump_btn.on_click = [&s, ann_id](ui::Element&) { (void)s.run("annotate.jump_camera", make_obj({{"id", Value(ann_id)}})); };
        ui::Element& recap_btn = add_child(actions, "Button", "ann-recapture", "", "Recapture");
        recap_btn.on_click = [&s, ann_id](ui::Element&) { (void)s.run("annotate.recapture", make_obj({{"id", Value(ann_id)}})); };
        ui::Element& share_btn = add_child(actions, "Button", "ann-share", "", "Share with Agent");
        share_btn.on_click = [&s, ann_id](ui::Element&) { (void)s.run("annotate.share", make_obj({{"id", Value(ann_id)}})); };
        if (!a.files.animation.empty()) animation_button(s, actions, "ann-animation", platform::join(entry.package_dir, a.files.animation));
        if (entry.origin == "packaged") {
            const std::string pkg_dir = entry.package_dir;
            ui::Element& imp_btn = add_child(actions, "Button", "ann-import-btn", "", "Import");
            imp_btn.on_click = [&s, pkg_dir](ui::Element&) { (void)s.run("annotate.import", make_obj({{"dir", Value(pkg_dir)}})); };
        }

        // Metadata.
        add_child(detail, "Label", "", "jage-meta", format_camera_meta(a.camera));
        add_child(detail, "Label", "", "jage-meta",
                  "engine " + a.environment.engine_commit + " | project " + a.environment.project_commit + (a.environment.project_dirty.value_or(false) ? " (dirty)" : "")
                      + " | tier " + a.environment.quality_tier + " | backend " + a.environment.backend);
        if (!a.telemetry.pass_times_us.empty() || !a.telemetry.diagnostics.empty()) {
            add_child(detail, "Label", "", "jage-meta",
                      "telemetry: " + std::to_string(a.telemetry.pass_times_us.size()) + " passes, "
                          + std::to_string(a.telemetry.diagnostics.size()) + " diagnostics");
        }

        stroke_notes(detail, a.strokes);
        if (!a.files.clip.empty()) add_child(detail, "Label", "", "jage-meta", "Clip: " + a.files.clip);

        // Pins.
        if (!a.pins.empty()) {
            add_child(detail, "Label", "", "jage-title", "Pins (" + std::to_string(a.pins.size()) + ")");
            for (const ann::Pin& p : a.pins) {
                ui::Element& row = add_child(detail, "VisualElement", "", "jage-annotate-pin");
                add_child(row, "Label", "", "jage-selectable", "#" + std::to_string(p.number) + " " + p.note);
                if (p.pick_3d.has_value() && p.pick_3d->hit) {
                    add_child(row, "Label", "", "jage-meta",
                              "3D [" + p.pick_3d->source + "] " + p.pick_3d->entity_name + " (" + p.pick_3d->entity_stable_id + ") " + p.pick_3d->asset_path);
                }
                if (p.pick_ui.has_value() && p.pick_ui->hit) {
                    add_child(row, "Label", "", "jage-meta", "UI [" + p.pick_ui->document + "] " + p.pick_ui->selector);
                }
            }
        }

        // Match suggestions.
        const ann::MatchResult match = ann::match_inbox(a, all_items, 5, false);
        add_child(detail, "Label", "", "jage-title", "Match Suggestions (" + match.recommendation + ")");
        for (const ann::MatchCandidate& c : match.candidates) {
            ui::Element& card = add_child(detail, "VisualElement", "ann-match-" + c.item_id, "jage-annotate-match");
            ui::Element& top = add_child(card, "VisualElement", "", "jage-row");
            add_child(top, "Label", "", "jage-annotate-badge", std::to_string(c.score_bp / 10) + "%");
            add_child(top, "Label", "", "jage-grow", c.title + " (" + c.item_id + ")");
            const std::string cid = c.item_id;
            ui::Element& att = add_child(top, "Button", "ann-attach-" + cid, "", "Attach");
            att.on_click = [&s, ann_id, cid](ui::Element&) {
                (void)s.run("annotate.attach", make_obj({{"id", Value(ann_id)}, {"item", Value(cid)}}));
            };
            std::string reasons;
            for (std::size_t i = 0; i < c.reasons.size(); ++i) {
                if (i > 0) reasons += ", ";
                reasons += c.reasons[i];
            }
            if (!reasons.empty()) add_child(card, "Label", "", "jage-meta", reasons);
        }

        // Promote controls.
        add_child(detail, "Label", "", "jage-title", "Promote to Tracked Item");
        if (promote_for_id_ != ann_id) {
            promote_for_id_ = ann_id;
            promote_title_ = a.summary.empty() ? a.id : a.summary;
            promote_ext_.clear();
        }
        ui::Element& title_field = add_child(detail, "TextField", "ann-promote-title", "", promote_title_);
        title_field.on_change = [this](ui::Element& e) { promote_title_ = e.text(); };
        ui::Element& ext_field = add_child(detail, "TextField", "ann-promote-ext", "", promote_ext_);
        ext_field.set_attribute("placeholder", "Optional external_id");
        ext_field.on_change = [this](ui::Element& e) { promote_ext_ = e.text(); };
        ui::Element& prom_btn = add_child(detail, "Button", "ann-promote-btn", "", "Promote to Item");
        prom_btn.on_click = [this, &s, ann_id](ui::Element&) {
            when_answered(s, s.run("annotate.promote", make_obj({{"id", Value(ann_id)}, {"title", Value(promote_title_)}, {"external_id", Value(promote_ext_)}})), [this](Session&, const CommandResult& r) {
                if (!r.ok) return;
                if (const Value* idv = r.value.find("id"); idv != nullptr && idv->type() == core::json::Type::String) {
                    view_items_ = true;
                    selected_id_ = idv->as_string();
                }
                dirty = true;
            });
        };
    }

    void build_item_detail(Session& s, ui::Element& detail, const ann::Item& item) {
        add_child(detail, "Label", "ann-detail-title", "jage-title", item.title.empty() ? item.id : item.title);
        ui::Element& badges = add_child(detail, "VisualElement", "", "jage-row");
        add_child(badges, "Label", "", "jage-annotate-badge", item.id);
        add_child(badges, "Label", "", "jage-annotate-badge", item.status);
        add_child(badges, "Label", "", "jage-annotate-badge", item.category);

        if (item_ext_for_id_ != item.id) {
            item_ext_for_id_ = item.id;
            item_ext_ = item.external_id;
        }
        ui::Element& ext_row = add_child(detail, "VisualElement", "", "jage-toolbar");
        ui::Element& ext_field = add_child(ext_row, "TextField", "ann-item-ext", "jage-grow", item_ext_);
        ext_field.set_attribute("placeholder", "external_id");
        ext_field.on_change = [this](ui::Element& e) { item_ext_ = e.text(); };
        const std::string item_id = item.id;
        const bool is_resolved = item.status == "resolved";
        ui::Element& res_btn = add_child(ext_row, "Button", "ann-resolve-btn", "", is_resolved ? "Reopen" : "Resolve");
        res_btn.on_click = [this, &s, item_id, is_resolved](ui::Element&) {
            (void)s.run("annotate.resolve", make_obj({
                {"id", Value(item_id)}, {"reopen", Value(is_resolved)}, {"external_id", Value(item_ext_)},
            }));
        };

        for (const ann::ItemEvidence& ev : item.evidence) {
            ui::Element& card = add_child(detail, "VisualElement", "ann-ev-" + ev.annotation_id, "jage-annotate-match");
            add_child(card, "Label", "", "jage-title", ev.annotation_id + " (" + ev.category + ")");
            if (!ev.summary.empty()) add_child(card, "Label", "", "jage-selectable", ev.summary);
            if (!ev.annotated.empty()) {
                ui::Element& img = add_child(card, "Image", "ann-ev-img-" + ev.annotation_id, "jage-annotate-preview");
                img.set_attribute("source", "annotation:" + ev.annotated);
            }
            stroke_notes(card, ev.strokes);
            if (!ev.clip.empty()) {
                add_child(card, "Label", "", "jage-meta", "clip (not committed): " + ev.clip);
            }
            std::string film, refused;
            if (!ev.animation.empty() && !project_path(s, "animation", platform::join("annotations", ev.animation), film, refused)) film.clear();
            animation_button(s, card, "ann-ev-animation-" + ev.annotation_id, film);
            add_child(card, "Label", "", "jage-meta", format_camera_meta(ev.camera));
            ui::Element& ev_bar = add_child(card, "VisualElement", "", "jage-toolbar");
            const std::string ev_id = ev.annotation_id;
            ui::Element& jump = add_child(ev_bar, "Button", "ann-ev-jump-" + ev_id, "", "Jump to Camera");
            jump.on_click = [&s, item_id, ev_id](ui::Element&) {
                (void)s.run("annotate.jump_camera", make_obj({{"id", Value(item_id)}, {"evidence_id", Value(ev_id)}}));
            };
            ui::Element& recap = add_child(ev_bar, "Button", "ann-ev-recap-" + ev_id, "", "Recapture");
            recap.on_click = [&s, item_id](ui::Element&) {
                (void)s.run("annotate.recapture", make_obj({{"id", Value(item_id)}}));
            };
        }
    }

    struct Listed { std::vector<ann::InboxEntry> inbox; std::vector<ann::Item> items; std::string packaged_refused; };
    static std::vector<std::string> folders_of(const Session& s) {
        const std::string root = ann::project_root(s.project_folder()), packaged = ann::packaged_root_for_project(s.project_folder());
        std::vector<std::string> out{platform::join(root, "inbox"), platform::join(root, "items")};
        if (!packaged.empty()) out.push_back(platform::join(packaged, "inbox"));
        return out;
    }
    // Changes with a command's work and with a package or an item that came or went by another program.
    std::string turn_of(const Session& s) const {
        std::string out = std::to_string(s.annotations_revision()) + " " + std::to_string(asked_);
        for (const std::string& folder : listed_folders_)
            if (platform::FileInfo info; platform::stat(folder, info)) out += " " + std::to_string(info.modified_ns);
        return out;
    }

    HeldRead<Listed> listed_;
    std::vector<std::string> listed_folders_;  // as the last build found them
    std::string listed_turn_;
    FileLooks looks_;
    std::uint64_t asked_ = 0;
    bool view_items_ = false;
    std::string category_filter_;
    std::string status_filter_ = "all";
    std::string search_;
    std::string selected_id_;
    std::string preview_mode_ = "annotated";
    std::string promote_for_id_;
    std::string promote_title_;
    std::string promote_ext_;
    std::string item_ext_for_id_;
    std::string item_ext_;
};

}  // namespace

std::unique_ptr<Panel> make_annotations_panel() { return std::make_unique<AnnotationsPanel>(); }

}  // namespace jage::editor
