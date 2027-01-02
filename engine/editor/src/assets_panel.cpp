// Asset browser, shared library and project settings panels.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <set>
#include <tuple>
#include <utility>

#include "asset_file_steps.hpp"
#include "impostor_switch.hpp"
#include "open_pickers.hpp"
#include "rendering.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/library.hpp"
#include "jage/build/app.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/renderer_features.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/sorting_layers.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/sim/sim.hpp"
#include "jage/splash/splash.hpp"
#include "jage/text/natural.hpp"
#include "jage/ui/choices.hpp"

namespace jage::editor {
namespace {
using core::json::Value;

// Import Model: a file is chosen, then model.import; a model folder holding other content asks to replace, copy or keep it
void import_picked_model(Session& s, const std::string& file);
void pick_model(Session& s) {
    static constexpr platform::FileFilter kFilters[] = {{"3D models (FBX, glTF, OBJ)", "fbx,glb,gltf,obj"}};
    platform::FileDialogDesc desc;
    desc.title = "Import Model";
    desc.filters = kFilters;
    ask_files(s, platform::FileDialogKind::Open, desc, [](Session& to, const std::vector<std::string>& chosen) { import_picked_model(to, chosen.front()); });
}
void import_picked_model(Session& s, const std::string& file) {
    const core::json::Object args{{"file", Value(file)}};
    when_answered(s, s.run("model.import", Value(args)), [args](Session& in, const CommandResult& first) {
        const Value* clash = first.ok ? nullptr : first.value.find("clash");
        if (clash == nullptr || clash->type() != core::json::Type::Array) return;
        std::string list;
        for (const Value& c : clash->as_array()) list += "\n  " + c.as_string();
        const std::string text = "The model's folder already holds other files of these names:" + list + "\n\nYes replaces them, No imports a copy into a numbered folder, Cancel keeps them and imports nothing.";
        platform::MessageBoxDesc box;
        box.title = "Import Model";
        box.text = text;
        box.kind = platform::MessageKind::Question;
        box.buttons = platform::MessageButtons::YesNoCancel;
        const platform::MessageResult answer = platform::message_box(box);
        if (answer != platform::MessageResult::Yes && answer != platform::MessageResult::No) {
            in.log(core::Severity::Info, "editor", "Import Model kept the existing files; nothing imported");
            return;
        }
        core::json::Object again = args;
        again.emplace_back(answer == platform::MessageResult::Yes ? "overwrite" : "rename", Value(true));
        (void)in.run("model.import", Value(std::move(again)));
    });
}

// Import Files: every extension an importer lists, then the way of files dragged in from outside, into the open folder
void pick_files(Session& s, bool set = false) {
    std::string endings;
    for (const assets::Importer& i : assets::importers())
        for (const std::string& e : i.extensions) endings += (endings.empty() ? "" : ",") + e.substr(1);
    const platform::FileFilter filters[] = {{"Files the project imports", endings}};
    platform::FileDialogDesc desc;
    desc.title = set ? "Bring In Texture Set" : "Import Files";
    desc.filters = filters;
    desc.multiple = true;
    if (set) { ask_files(s, platform::FileDialogKind::Open, desc, [](Session& to, const std::vector<std::string>& chosen) { bring_in_on(to, chosen, {}, 0); }); return; }
    std::string folder = asset_view(s).folder;
    if (asset_index(s).folder(folder) == AssetIndex::kNone) folder.clear();  // All Assets, Scripts and Prefabs are no folders
    ask_files(s, platform::FileDialogKind::Open, desc, [folder](Session& to, const std::vector<std::string>& chosen) { ask_and_import(to, chosen, folder); });
}
std::string import_refusal(Session& s) {
    const EditorCommand* c = find_editor_command("asset.import");
    return c != nullptr ? command_refusal(s, *c) : std::string();
}

class AssetsPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "assets"; }
    bool shows_values() const noexcept override { return false; }
    void tick(Session& s, ui::Element& root, float dt) override {
        if (schema::registration_revision() != built_schema_revision_) dirty = true;
        fit_pictures(root);
        // the folders Scripts and Prefabs are read from disk alone: another program's file moves nothing else a panel watches
        if (special() && filter_.empty() && s.assets() != nullptr && looks_.due(s) && moved(view_.folder == kScripts ? script_read_ : prefab_read_)) dirty = true;
        // the size the wheel chose goes to the preferences once the wheel rests
        if (zoom_rests_ > 0 && (zoom_rests_ -= dt) <= 0) store_asset_view(s, view_);
    }
    void build(Session& s, ui::Element& root) override {
        built_schema_revision_ = schema::registration_revision();
        view_ = asset_view(s);
        assets::Database* db = s.assets();
        sources_left_ = db != nullptr ? db->sources_left() : 0;
        build_bar(s, root);
        if (create_menu_) build_create_menu(s, root);
        if (db == nullptr) { add_child(root, "Label", "", "jage-hint", "No project"); return; }
        index_ = &index_for(s);
        built_index_ = index_->rebuilds();
        built_project_ = s.project_revision();
        rows_moved_ = false;
        if (prompt_.active()) prompt_.build(s, root, [this] { dirty = true; }, [this, &s](const std::string& path) { go(s, kScripts); script_made_ = path; select_only(path); });
        if (ui_prompt_.active()) ui_prompt_.build(s, root, [this] { dirty = true; }, [this, &s](const std::string& path) {
            go(s, std::string(platform::parent_path(path)));
            select_only(path);
            s.asset_selection = path;
        });
        if (asset_prompt_.active()) asset_prompt_.build(s, root, [this] { dirty = true; }, [this, &s](const std::string& path) {
            index_ = &asset_index(s);
            go(s, std::string(platform::parent_path(path)));
            select_only(path);
            tell(s);
        });
        // an import, a command or another view selected an asset, or asset.show asked for it: the tree unfolds to it and the list scrolls to it
        if (s.asset_selection != seen_selection_ || s.asset_reveals != reveals_) {
            const bool asked = s.asset_reveals != reveals_;
            seen_selection_ = s.asset_selection;
            reveals_ = s.asset_reveals;
            if (index_->item(seen_selection_) != AssetIndex::kNone && (asked || seen_selection_ != primary_)) {
                if (asked) filter_.clear();
                if (asked || !searching()) {
                    view_.folder = std::string(platform::parent_path(seen_selection_));
                    view_.reveal(view_.folder);
                    store_asset_view(s, view_);
                }
                kind_.clear();
                select_only(seen_selection_);
                list_reveal_ = tree_reveal_ = true;
            }
        }
        if (view_.folder != "*" && !special()) view_.folder = index_->folders()[index_->nearest_folder(view_.folder)].path;
        collect_entries(s);
        clashes_ = index_->clashes();
        build_same_id(s, root);
        build_crumbs(s, root);
        ui::Element& body = add_child(root, "VisualElement", "assets-body", "jage-browser jage-grow");
        build_tree(s, body);
        build_splitter(s, body);
        ui::Element& content = add_child(body, "VisualElement", "", "jage-browser__content jage-grow");
        if (!view_.thumbnails) {
            body.add_class("jage-browser--list");
            build_columns(s, content);
        }
        build_list(s, content);
        const auto record = shown_record(*db);
        detail_ = record;
        detail_settings_ = settings_of(*db, record.get());
        if (!new_id_.empty() && (index_->item(new_id_) == AssetIndex::kNone || index_->items()[index_->item(new_id_)].same_id.empty())) new_id_.clear();
        PickerScope pickers(*this, s, record != nullptr ? record->path : std::string());
        if (record == nullptr && users_of_.empty() && new_id_.empty()) return;
        ui::Element& detail = add_child(body, "ScrollView", "assets-detail", "jage-browser__detail");
        if (!new_id_.empty()) build_new_id(s, detail);
        if (!users_of_.empty()) build_users(s, detail);
        if (record != nullptr) build_detail(s, db, record, detail);
    }
    void restored(Session& s, ui::Element& root) override {
        ui::Element* list = root.find("assets-list");
        if (std::exchange(to_top_, false) && list != nullptr && list->box().scroll_y != 0) { list->box().scroll_y = 0; list->mark_layout_dirty(); }
        if (std::exchange(list_reveal_, false) && list != nullptr) if (const std::size_t at = entry_of(primary_); at != kNowhere)
            if (ui::Element* rows = root.find("assets-rows")) rows->scroll_to_index(view_.thumbnails ? at / columns_ : at);
        if (focus_name_ && root.document() != nullptr) {
            (void)root.document()->update();  // the list binds the row that holds the field
            if (ui::Element* field = root.find("assets-rename")) {
                focus_name_ = false;
                root.document()->focus(field);
                const std::size_t dot = renaming_.ends_with('/') || doc_for_key(s, renaming_) != nullptr ? std::string::npos : new_name_.find('.');
                field->set_selection(std::min(dot, new_name_.size()), 0);
            }
        }
        if (std::exchange(focus_search_, false)) if (ui::Element* search = root.find("assets-filter"); search != nullptr && root.document() != nullptr) root.document()->focus(search);
        if (std::exchange(tree_reveal_, false)) if (const std::size_t at = tree_row_of(view_.folder); at != kNowhere)
            if (ui::Element* rows = root.find("assets-tree")) rows->scroll_to_index(at);
    }

private:
    static constexpr const char* kScripts = "#scripts";
    static constexpr const char* kPrefabs = "#prefabs";
    static constexpr std::size_t kNowhere = static_cast<std::size_t>(-1);
    static constexpr float kRow = 22;  // --row-h
    struct Entry { enum Kind : std::uint8_t { Folder, Asset, Script, Prefab } kind; std::uint32_t at; };
    struct TreeRow { std::string path, name; int depth; bool parent, open; };

    // ---- what is shown ----
    // a folder's selection key ends in a slash, so it never reads as an asset's path
    std::string key_of(const Entry& e) const {
        if (e.kind == Entry::Folder) return index_->folders()[e.at].path + "/";
        return e.kind == Entry::Asset ? index_->items()[e.at].path : e.kind == Entry::Prefab ? prefabs_[e.at] : scripts_[e.at];
    }
    std::string_view name_of(const Entry& e) const {
        if (e.kind == Entry::Folder) return index_->folders()[e.at].name;
        if (e.kind == Entry::Asset) return index_->items()[e.at].name;
        const std::string_view path = e.kind == Entry::Prefab ? prefabs_[e.at] : scripts_[e.at];
        return path.substr(path.rfind('/') + 1);
    }
    // the folders that are no folders of assets/
    bool special() const { return view_.folder == kScripts || view_.folder == kPrefabs; }
    bool listed(const std::string& key) const { return std::find(scripts_.begin(), scripts_.end(), key) != scripts_.end() || std::find(prefabs_.begin(), prefabs_.end(), key) != prefabs_.end(); }
    bool is_script_key(const std::string& key) const { return std::find(scripts_.begin(), scripts_.end(), key) != scripts_.end(); }
    const scene::DocumentEntry* doc_for_key(Session& s, std::string_view key) const {
        if (!s.has_project() || key.empty()) return nullptr;
        if (const scene::DocumentEntry* d = s.project()->document_by_path(key)) return d;
        if (key.ends_with('/')) {
            const std::string p = "assets/" + std::string(key.substr(0, key.size() - 1));
            return s.project()->document_by_path(p);
        }
        return nullptr;
    }
    bool doc_folder(Session& s, std::string_view rel_folder) const {
        return s.has_project() && !rel_folder.empty() && s.project()->document_by_path("assets/" + std::string(rel_folder)) != nullptr;
    }
    std::string selected_prefab_path(Session& s) const {
        if (primary_.empty()) return {};
        const scene::DocumentEntry* d = doc_for_key(s, primary_);
        return d != nullptr && d->kind == "prefab" ? d->path : std::string();
    }
    // Files found below a folder and the folders that were looked into: another entry in one of these changes its time.
    struct Listing {
        std::vector<std::string> files;
        std::vector<std::pair<std::string, std::int64_t>> folders;
        // The entries of a folder, noted with the time from before they were read.
        bool look(const std::string& dir, std::vector<platform::FileInfo>& entries) {
            platform::FileInfo at;
            if (!platform::stat(dir, at)) { folders.emplace_back(dir, 0); return false; }
            folders.emplace_back(dir, at.modified_ns);
            return platform::list_directory(dir, entries);
        }
        [[nodiscard]] bool moved() const {
            return std::ranges::any_of(folders, [](const auto& f) { platform::FileInfo now; return (platform::stat(f.first, now) ? now.modified_ns : 0) != f.second; });
        }
    };
    static bool moved(const HeldRead<Listing>& held) { return held.shown() != nullptr && !held.reading() && held.shown()->moved(); }
    // What a listing says now; null while a window reads the first one.
    const Listing* listing(Session& s, HeldRead<Listing>& held, int& turn, const std::string& of, std::function<Listing()> read) {
        if (!s.saves_beside() || moved(held)) ++turn;
        return held.now(s, of, std::to_string(turn), std::move(read), [this] { dirty = true; });
    }
    static Listing prefab_folders(const std::string& project) {
        Listing out;
        const std::function<void(const std::string&, const std::string&, int)> walk = [&](const std::string& dir, const std::string& rel, int depth) {
            std::vector<platform::FileInfo> entries;
            if (depth > 4 || !out.look(dir, entries)) return;
            const bool has_scene = std::ranges::any_of(entries, [](const platform::FileInfo& e) { return !e.directory && e.name == "scene.json"; });
            if (has_scene && !rel.empty()) { out.folders.pop_back(); out.files.push_back(rel); return; }
            for (const platform::FileInfo& e : entries) {
                if (!e.directory || e.name.starts_with('.') || e.name == "objects") continue;
                walk(platform::join(dir, e.name), rel.empty() ? "prefabs/" + e.name : rel + "/" + e.name, depth + 1);
            }
        };
        walk(platform::join(project, "prefabs"), {}, 0);
        return out;
    }
    void list_prefabs(Session& s) {
        std::set<std::string> seen;
        std::vector<std::pair<std::string, std::string>> found;
        const auto add = [&](const std::string& rel) {
            if (seen.insert(rel).second) found.emplace_back(text::natural_path_key(rel), rel);
        };
        for (const scene::DocumentEntry& d : s.project()->documents()) if (d.kind == "prefab") add(d.path);
        if (const Listing* const l = listing(s, prefab_read_, prefab_turn_, "prefabs", [project = s.project_folder()] { return prefab_folders(project); })) for (const std::string& rel : l->files) add(rel);
        std::sort(found.begin(), found.end());
        prefabs_.clear();
        for (auto& [key, path] : found) prefabs_.push_back(std::move(path));
    }
    bool searching() const { return !filter_.empty() || view_.folder == "*"; }
    // The index as last built; one of this moment only for a folder or a chosen asset that one does not know.
    const AssetIndex& index_for(Session& s) const {
        const AssetIndex& shown = asset_index_shown(s);
        const bool folder = view_.folder == "*" || special() || shown.folder(view_.folder) != AssetIndex::kNone;
        const bool asset = s.asset_selection.empty() || s.asset_selection == seen_selection_ || shown.item(s.asset_selection) != AssetIndex::kNone;
        return folder && asset ? shown : asset_index(s);
    }
    std::string left_text() const { return std::to_string(sources_left_) + (sources_left_ == 1 ? " source not read yet" : " sources not read yet"); }
    std::string count_text() const { return (selection_.size() > 1 ? std::to_string(selection_.size()) + " of " : std::string()) + std::to_string(entries_.size()) + (entries_.size() == 1 ? " entry" : " entries") + (sources_left_ != 0 ? ", " + left_text() : std::string()); }
    // The session moved on and only the assets changed: the rows in view take their new entries in place, nothing is built again.
    bool follow(Session& s, ui::Element& root) override {
        if (s.assets() == nullptr || index_ == nullptr || special() || s.asset_selection != seen_selection_ || s.asset_reveals != reveals_ || s.project_revision() != built_project_ || prompt_.active() || ui_prompt_.active() || asset_prompt_.active() || !renaming_.empty() || !users_of_.empty() || create_menu_) return false;
        const AssetView now = asset_view(s);
        if (now.folder != view_.folder || now.unfolded != view_.unfolded || now.sort != view_.sort || now.descending != view_.descending || now.thumbnails != view_.thumbnails || now.thumb != view_.thumb || now.tree_width != view_.tree_width) return false;
        // the details beside the list show the record they were built from
        if (const auto record = shown_record(*s.assets()); record != detail_ || settings_of(*s.assets(), record.get()) != detail_settings_) return false;
        ui::Element* tree = root.find("assets-tree");
        ui::Element* rows = root.find("assets-rows");
        if (tree == nullptr) return false;
        const std::uint64_t was = built_index_;
        index_ = &index_for(s);
        built_index_ = index_->rebuilds();
        const std::size_t left = std::exchange(sources_left_, s.assets()->sources_left());
        if (built_index_ == was && !rows_moved_ && left == sources_left_) return true;
        rows_moved_ = false;
        if (index_->clashes() != clashes_) return false;
        if (view_.folder != "*" && index_->folder(view_.folder) == AssetIndex::kNone) return false;
        collect_entries(s);
        if ((rows == nullptr) != entries_.empty()) return false;
        collect_tree(s);
        (void)tree->configure_list(tree_.size(), kRow);
        if (rows != nullptr) (void)(view_.thumbnails ? rows->configure_list((entries_.size() + columns_ - 1) / columns_, view_.thumb + 40) : rows->configure_list(entries_.size(), kRow));
        if (ui::Element* count = root.find("assets-count")) count->set_text(count_text());
        return true;
    }
    void collect_entries(Session& s) {
        const std::string want = std::to_string(index_->rebuilds()) + "|" + std::to_string(s.project_revision()) + "|" + view_.folder + "|" + filter_ + "|" + kind_ + "|" + std::string(asset_sort_name(view_.sort)) + (view_.descending ? "|down" : "|up");
        if (view_.folder == kScripts && filter_.empty()) list_scripts(s);
        else if (view_.folder == kPrefabs && filter_.empty()) list_prefabs(s);
        else if (want == entries_key_) return;
        entries_key_ = want;
        entries_.clear();
        if (searching()) for (const std::uint32_t i : index_->search(filter_, kind_, view_.sort, view_.descending)) entries_.push_back({Entry::Asset, i});
        else if (view_.folder == kScripts) for (std::uint32_t i = 0; i < scripts_.size(); ++i) entries_.push_back({Entry::Script, i});
        else if (view_.folder == kPrefabs) for (std::uint32_t i = 0; i < prefabs_.size(); ++i) entries_.push_back({Entry::Prefab, i});
        else {
            const AssetFolder& f = index_->folders()[index_->folder(view_.folder)];
            std::vector<std::uint32_t> folders = f.folders, assets = f.assets;
            if (view_.sort == AssetSort::Name && view_.descending) std::reverse(folders.begin(), folders.end());
            if (view_.sort != AssetSort::Name || view_.descending) index_->sort(assets, view_.sort, view_.descending);
            for (const std::uint32_t i : folders) entries_.push_back({Entry::Folder, i});
            for (const std::uint32_t i : assets) if (kind_.empty() || assets::kind_name(index_->items()[i].kind) == kind_) entries_.push_back({Entry::Asset, i});
        }
        // what went from the list goes from the selection
        std::erase_if(selection_, [&](const std::string& k) { return k.ends_with('/') ? index_->folder(std::string_view(k).substr(0, k.size() - 1)) == AssetIndex::kNone : index_->item(k) == AssetIndex::kNone && !listed(k); });
        if (!selection_.contains(primary_)) primary_.clear();
    }
    // the project's scripts below source/, as a folder of the browser
    static Listing scripts_below(const std::string& source) {
        Listing out;
        std::vector<std::pair<std::string, std::string>> files;
        const std::function<void(const std::string&, int)> walk = [&](const std::string& dir, int depth) {
            std::vector<platform::FileInfo> found;
            if (depth > 4 || !out.look(dir, found)) return;
            for (const platform::FileInfo& e : found) {
                const std::string full = platform::join(dir, e.name);
                if (e.directory) { if (e.name != "bin" && e.name != "obj" && !e.name.starts_with('.')) walk(full, depth + 1); continue; }
                for (const std::string_view ext : {".cs", ".cpp", ".hpp", ".h", ".graph.json"}) if (e.name.ends_with(ext)) { files.emplace_back(text::natural_path_key(full), full); break; }
            }
        };
        walk(source, 0);
        std::sort(files.begin(), files.end());
        for (auto& [key, file] : files) out.files.push_back(std::move(file));
        return out;
    }
    void list_scripts(Session& s) {
        const Listing* const l = listing(s, script_read_, script_turn_, "scripts", [source = platform::join(s.project_folder(), "source")] { return scripts_below(source); });
        // the one just made stands in the list before the folders are read again
        std::string made = std::exchange(script_made_, {});
        scripts_ = l != nullptr ? l->files : std::vector<std::string>();
        if (made.empty() || std::ranges::find(scripts_, made) != scripts_.end()) return;
        scripts_.push_back(made);
        script_made_ = std::move(made);
    }
    // What a model's settings and report hang on: its import, its entry's settings and the settings of its folder, which move the index.
    static std::string model_turn(const assets::Database& db, const assets::AssetRecord& r) { return std::to_string(db.revision()) + r.intermediate_dir + settings_of(db, &r); }
    static std::string settings_of(const assets::Database& db, const assets::AssetRecord* r) {
        if (r == nullptr) return {};
        const auto manifest = db.manifest_snapshot();
        const assets::ManifestEntry* const e = manifest->find(r->id);
        return e != nullptr ? core::json::write(e->settings) : std::string();
    }
    std::shared_ptr<const assets::AssetRecord> shown_record(const assets::Database& db) const { return selection_.size() == 1 ? db.find_path(primary_) : nullptr; }
    std::string script_label(Session& s, std::uint32_t at) const { return scripts_[at].substr(platform::join(s.project_folder(), "source").size() + 1); }
    // the index moved on since this panel was built: its entries mean nothing until the next build
    bool stale() const { return index_ == nullptr || index_->rebuilds() != built_index_; }
    std::size_t entry_of(const std::string& key) const {
        for (std::size_t i = 0; i < entries_.size(); ++i) if (key_of(entries_[i]) == key) return i;
        return kNowhere;
    }
    std::size_t tree_row_of(std::string_view path) const {
        for (std::size_t i = 0; i < tree_.size(); ++i) if (tree_[i].path == path) return i;
        return kNowhere;
    }

    // ---- changes of the view ----
    void keep(Session& s) { store_asset_view(s, view_); dirty = true; }
    void go(Session& s, const std::string& folder) {
        if (folder == view_.folder && filter_.empty()) return;
        view_.folder = folder;
        view_.reveal(folder);
        filter_.clear();
        to_top_ = tree_reveal_ = true;
        keep(s);
    }
    void fold(Session& s, const std::string& folder, bool open, bool below) {
        view_.set_open(folder, open);
        if (below) for (const AssetFolder& f : index_->folders()) if (f.path.starts_with(folder + "/")) view_.set_open(f.path, open && !f.folders.empty());
        // a closed folder takes the place of what it hid
        if (!open && view_.folder.starts_with(folder + "/")) view_.folder = folder;
        keep(s);
    }
    void select_only(const std::string& key) { selection_ = {key}; primary_ = anchor_ = key; dirty = true; }
    void tell(Session& s) {
        tell_rows(s);
        // an asset chosen takes the Inspector from a library's document
        if (!selection_.empty() && !s.inspected_content.empty()) { s.inspected_content.clear(); s.touch("selection"); }
        // editable materials show in the Inspector, one or several; another asset leaves it
        s.asset_selections.clear();
        core::json::Array materials;
        bool all_materials = !selection_.empty();
        for (const std::string& key : selection_) {
            if (key.ends_with('/')) { all_materials = false; continue; }
            s.asset_selections.push_back(key);
            if (key.ends_with(".material.json") && !(s.assets() != nullptr && s.assets()->package_asset(key))) materials.emplace_back(key);
            else all_materials = false;
        }
        std::string single_volume;
        if (selection_.size() == 1 && !primary_.empty() && !primary_.ends_with('/') && primary_.ends_with(".volume.json") && !(s.assets() != nullptr && s.assets()->package_asset(primary_)))
            single_volume = primary_;
        if (!s.inspected_texture.empty()) { s.inspected_texture.clear(); s.touch("selection"); }
        if (selection_.size() == 1 && (primary_.ends_with(".rendertexture.json") || primary_.ends_with(".texture")))
            (void)s.run("texture.inspect", core::json::Value(core::json::Object{{"path", core::json::Value(primary_)}}));
        else if (all_materials && materials.size() == 1) (void)s.run("material.inspect", core::json::Value(core::json::Object{{"path", materials.front()}}));
        else if (all_materials && !materials.empty()) (void)s.run("material.inspect", core::json::Value(core::json::Object{{"paths", core::json::Value(std::move(materials))}}));
        else if (!single_volume.empty()) (void)s.run("volume.inspect", core::json::Value(core::json::Object{{"path", core::json::Value(single_volume)}}));
        else if (!s.inspected_material.empty() || !s.inspected_materials.empty() || !s.inspected_volume.empty()) { s.inspected_material.clear(); s.inspected_materials.clear(); s.inspected_volume.clear(); s.touch("selection"); }
        seen_selection_ = s.asset_selection;  // material.inspect names the first material, which keeps the rows chosen here
        dirty = true;
    }
    // the selection changed with the assets at the end of a file step: follow() rebinds the rows in view
    void tell_rows(Session& s) {
        if (!primary_.empty() && !primary_.ends_with('/') && index_->item(primary_) != AssetIndex::kNone) s.asset_selection = primary_;
        else s.asset_selection.clear();
        seen_selection_ = s.asset_selection;
        rows_moved_ = true;
    }
    void select_range(std::size_t from, std::size_t to) {
        selection_.clear();
        for (std::size_t i = std::min(from, to); i <= std::max(from, to); ++i) selection_.insert(key_of(entries_[i]));
    }
    void pick(Session& s, std::size_t i, bool shift, bool ctrl) {
        const std::string key = key_of(entries_[i]);
        const std::size_t from = shift ? entry_of(anchor_) : kNowhere;
        if (from != kNowhere) { select_range(from, i); primary_ = key; }
        else if (ctrl) {
            if (selection_.contains(key)) { selection_.erase(key); primary_ = selection_.empty() ? std::string() : *selection_.rbegin(); } else { selection_.insert(key); primary_ = key; }
            anchor_ = key;
        } else select_only(key);
        tell(s);
    }
    void clicked(Session& s, ui::Element& e, std::size_t i) {
        if (stale() || i >= entries_.size()) return;
        const ui::PointerEvent mods = e.document() != nullptr ? e.document()->last_pointer() : ui::PointerEvent{};
        const std::string key = key_of(entries_[i]);
        if (clicks_.click(key) && !mods.shift && !mods.ctrl) { open(s, i); return; }
        pick(s, i, mods.shift, mods.ctrl);
    }
    void open(Session& s, std::size_t i) {
        const Entry e = entries_[i];
        if (e.kind == Entry::Folder) {
            if (const scene::DocumentEntry* d = doc_for_key(s, key_of(e))) {
                if (d->kind == "prefab") (void)s.run("prefab.open", Value(core::json::Object{{"path", Value(d->path)}}));
                else (void)s.run("scene.open", Value(core::json::Object{{"name", Value(d->name)}}));
                return;
            }
            go(s, index_->folders()[e.at].path);
            return;
        }
        if (e.kind == Entry::Prefab) {
            for (const scene::DocumentEntry& d : s.project()->documents()) if (d.kind == "prefab" && d.path == prefabs_[e.at]) { (void)s.run("scene.open", Value(core::json::Object{{"name", Value(d.name)}})); return; }
            (void)s.run("prefab.open", Value(core::json::Object{{"path", Value(prefabs_[e.at])}}));
            return;
        }
        if (e.kind == Entry::Script) { (void)s.run("script.open", Value(core::json::Object{{"file", Value(scripts_[e.at])}})); return; }
        const AssetItem& it = index_->items()[e.at];
        if (it.kind == assets::Kind::Source || it.path.ends_with(".xml") || it.path.ends_with(".uss") || it.path.ends_with(".panel.json") || it.path.ends_with(".soundgroup.json")) { open_asset_source(s, it.path); return; }
        if (it.type == "material" || it.type == "diffusion" || it.type == "volume" || it.kind == assets::Kind::Model) return;  // edited beside the list
        std::string full, error;
        if (assets::Database* db = s.assets(); db != nullptr && assets::project_file(*db->resolved_root(), it.path, full, error)) {
            const RefusalWatch refusals;
            platform::TextOpened by;
            if (platform::batch_mode()) return;
            if (start_tool(s, ToolStart{"the system's default application", {}, ToolProgram::DefaultApp, {}, {full}}, error, &by) != 0) {
                if (by.text_editor) s.log(core::Severity::Info, "assets", opened_line(full, by));
            } else if (!refusals.shown(error)) s.log(core::Severity::Warning, "assets", error);
        } else s.log(core::Severity::Warning, "assets", error);
    }

    // ---- the bars ----
    void build_bar(Session& s, ui::Element& root) {
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-panelbar");
        ui::Element& scan = add_icon_button(bar, "assets-scan", Icon::Refresh, "Rescan the assets folder");
        scan.on_click = [&s, this](ui::Element&) { (void)s.run("asset.scan"); dirty = true; };
        ui::Element& field = add_child(bar, "VisualElement", "", "jage-search jage-grow");
        ui::Element& filter = add_child(field, "TextField", "assets-filter", "jage-search__field jage-grow");
        add_icon(field, Icon::Search, "jage-search__icon");
        filter.set_attribute("placeholder", "Search all assets");
        filter.set_attribute("tooltip", "Words in any order; *.png or props/*table* is a pattern; t:material, t:texture ... keeps one type");
        filter.set_text(filter_);
        filter.on_text_changed = [this](ui::Element& e) { filter_ = e.text(); to_top_ = true; dirty = true; };
        ui::Element& kinds = add_child(bar, "Dropdown", "assets-kind", "");
        std::string choices = "all";
        std::vector<std::string> names{""};
        std::size_t chosen = 0;
        for (int k = 1; k < 16; ++k) {
            const std::string_view n = assets::kind_name(static_cast<assets::Kind>(k));
            if (n.empty() || n == "unknown") continue;
            ui::append_choice(choices, n);
            if (n == kind_) chosen = names.size();
            names.emplace_back(n);
        }
        kinds.set_attribute("choices", choices);
        kinds.set_selected_index(chosen);
        kinds.on_change = [this, names](ui::Element& e) {
            if (e.selected_index() < names.size()) kind_ = names[e.selected_index()];
            to_top_ = true;
            dirty = true;
        };
        if (view_.thumbnails) {
            ui::Element& size = add_child(bar, "Slider", "assets-thumb-size", "jage-field__slider");
            size.set_attribute("low", std::to_string(static_cast<int>(kThumbSmallest)));
            size.set_attribute("high", std::to_string(static_cast<int>(kThumbLargest)));
            size.set_attribute("tooltip", "Picture size");
            size.set_value(static_cast<double>(view_.thumb));
            size.on_change = [this, &s](ui::Element& e) { if (e.document() != nullptr) set_picture_size(s, e.document()->root(), static_cast<float>(e.value())); };
            size.on_pointer_bubble = [this, &s](ui::Element&, ui::PointerEventRef& ev) { if (ev.kind == "up") store_asset_view(s, view_); };
        }
        ui::Element& modes = add_child(bar, "VisualElement", "", "jage-segment");
        for (const bool pictures : {false, true}) {
            ui::Element& b = add_icon_button(modes, pictures ? "assets-view-grid" : "assets-view-list", pictures ? Icon::Grid : Icon::List, pictures ? "Pictures" : "List", view_.thumbnails == pictures ? "jage-seg jage-seg--on" : "jage-seg");
            b.on_click = [this, &s, pictures](ui::Element&) { view_.thumbnails = pictures; list_reveal_ = true; keep(s); };
        }
        segment_ends(modes);
        ui::Element& create = add_icon_button(bar, "assets-create", Icon::Plus, "Create an asset or import a model");
        create.on_click = [this](ui::Element&) { create_menu_ = !create_menu_; dirty = true; };
    }
    std::string create_folder_for(std::string_view fallback) const {
        return view_.folder.empty() || view_.folder == "*" || special() ? std::string(fallback) : view_.folder;
    }
    void build_create_menu(Session& s, ui::Element& root) {
        const bool inside = !searching() && !special();
        const std::string ro_why = s.has_project() ? platform::read_only_root(s.project_folder()) : std::string("no project open");
        const bool writable = s.has_project() && !s.playing() && ro_why.empty();
        const std::string disabled_tip = s.playing() ? std::string("not available in play mode") : ro_why;
        ui::Element& menu = add_child(root, "VisualElement", "assets-create-menu", "jage-component");
        ui::Element& row1 = add_child(menu, "VisualElement", "", "jage-toolbar");
        ui::Element& b_folder = add_child(row1, "Button", "assets-new-folder", "", "Folder");
        b_folder.set_enabled(writable && inside);
        if (!writable) b_folder.set_attribute("tooltip", disabled_tip);
        else if (!inside) b_folder.set_attribute("tooltip", "open an assets folder first");
        b_folder.on_click = [&s, this](ui::Element&) { create_menu_ = false; new_folder(s); dirty = true; };
        for (const auto& [name, text, kind] : {std::tuple<const char*, const char*, AssetCreateKind>{"assets-new-material", "Material", AssetCreateKind::Material}, {"assets-new-volume-profile", "Volume Profile", AssetCreateKind::VolumeProfile}, {"assets-new-sound-group", "Sound Group", AssetCreateKind::SoundGroup}}) {
            ui::Element& entry = add_child(row1, "Button", name, "", text);
            entry.set_enabled(writable);
            if (!writable) entry.set_attribute("tooltip", disabled_tip);
            entry.on_click = [&s, this, k = kind](ui::Element&) {
                create_menu_ = false;
                if (s.has_project()) { prompt_.close(); ui_prompt_.close(); asset_prompt_.open(s, k, create_folder_for(asset_create_default_folder(k))); }
                dirty = true;
            };
        }
        ui::Element& b_scene = add_child(row1, "Button", "assets-new-scene", "", "Scene");
        b_scene.set_enabled(writable);
        if (!writable) b_scene.set_attribute("tooltip", disabled_tip);
        b_scene.on_click = [&s, this](ui::Element&) { create_menu_ = false; new_scene(s); dirty = true; };
        ui::Element& b_prefab = add_child(row1, "Button", "assets-new-prefab", "", "Prefab");
        b_prefab.set_enabled(writable);
        if (!writable) b_prefab.set_attribute("tooltip", disabled_tip);
        b_prefab.on_click = [&s, this](ui::Element&) { create_menu_ = false; new_prefab(s); dirty = true; };
        const std::string base_prefab = selected_prefab_path(s);
        ui::Element& b_var = add_child(row1, "Button", "assets-new-prefab-variant", "", "Prefab Variant");
        b_var.set_enabled(writable && !base_prefab.empty());
        if (!writable) b_var.set_attribute("tooltip", disabled_tip);
        else if (base_prefab.empty()) b_var.set_attribute("tooltip", "select a prefab first");
        b_var.on_click = [&s, this, base_prefab](ui::Element&) { create_menu_ = false; new_prefab_variant(s, base_prefab); dirty = true; };
        ui::Element& row2 = add_child(menu, "VisualElement", "", "jage-toolbar");
        ui::Element& script = add_child(row2, "Button", "assets-new-script", "", "C# Script");
        script.on_click = [&s, this](ui::Element&) { create_menu_ = false; if (s.has_project()) { ui_prompt_.close(); asset_prompt_.close(); prompt_.open(s, "cs"); } dirty = true; };
        // UI files go into the open folder, ui at the root, in All Assets and in Scripts
        for (const auto& [name, text, kind] : {std::tuple<const char*, const char*, UiFileKind>{"assets-new-ui-document", "UI Document", UiFileKind::Document}, {"assets-new-stylesheet", "Style Sheet", UiFileKind::Stylesheet}, {"assets-new-panel-settings", "Panel Settings", UiFileKind::Panel}}) {
            ui::Element& entry = add_child(row2, "Button", name, "", text);
            entry.on_click = [&s, this, k = kind](ui::Element&) {
                create_menu_ = false;
                if (s.has_project()) { prompt_.close(); asset_prompt_.close(); ui_prompt_.open(s, k, create_folder_for("ui")); }
                dirty = true;
            };
        }
        ui::Element& files = add_child(row2, "Button", "assets-import-files", "", "Import Files...");
        const std::string no_import = import_refusal(s);
        files.set_enabled(s.has_project() && no_import.empty());
        if (!no_import.empty()) files.set_attribute("tooltip", no_import);
        files.on_click = [&s, this](ui::Element&) { create_menu_ = false; if (s.has_project()) pick_files(s); dirty = true; };
    }
    void build_crumbs(Session& s, ui::Element& root) {
        ui::Element& crumbs = add_child(root, "VisualElement", "assets-breadcrumb", "jage-breadcrumb");
        const auto crumb = [&](const std::string& target, const std::string& text, bool last) {
            ui::Element& c = add_child(crumbs, "Button", "crumb-" + std::to_string(crumbs.child_count()), last ? "jage-crumb jage-crumb--current" : "jage-crumb", text);
            c.on_click = [this, &s, target](ui::Element&) { go(s, target); };
            if (!last) add_icon(crumbs, Icon::ChevronRight, "jage-crumb__sep");
        };
        if (searching()) crumb("*", filter_.empty() ? "All Assets" : "Search: " + filter_, true);
        else if (special()) crumb(view_.folder, view_.folder == kScripts ? "Scripts" : "Prefabs", true);
        else {
            crumb("", "Assets", view_.folder.empty());
            for (std::size_t slash = view_.folder.find('/'), start = 0;; slash = view_.folder.find('/', slash + 1)) {
                const std::size_t end = slash == std::string::npos ? view_.folder.size() : slash;
                if (!view_.folder.empty()) crumb(view_.folder.substr(0, end), view_.folder.substr(start, end - start), end == view_.folder.size());
                if (slash == std::string::npos) break;
                start = slash + 1;
            }
        }
        add_child(crumbs, "VisualElement", "", "jage-grow");
        add_child(crumbs, "Label", "assets-count", "jage-meta", count_text());
    }

    // ---- the folder tree ----
    void collect_tree(Session& s) {
        tree_.clear();
        tree_.push_back({"*", "All Assets", 0, false, false});
        const std::function<void(std::uint32_t)> add = [&](std::uint32_t at) {
            const AssetFolder& f = index_->folders()[at];
            if (at != 0 && doc_folder(s, f.path)) return;
            bool has_sub = false;
            if (at != 0) for (const std::uint32_t c : f.folders) if (!doc_folder(s, index_->folders()[c].path)) { has_sub = true; break; }
            const bool open = view_.open(f.path);
            tree_.push_back({f.path, f.name, f.depth, has_sub, open});
            if (open) for (const std::uint32_t c : f.folders) add(c);
        };
        add(0);
        tree_.push_back({kPrefabs, "Prefabs", 0, false, false});
        tree_.push_back({kScripts, "Scripts", 0, false, false});
    }
    void build_tree(Session& s, ui::Element& body) {
        collect_tree(s);
        ui::Element& folders = add_child(body, "ScrollView", "assets-folders", "jage-folders");
        folders.set_inline_property("width", std::to_string(view_.tree_width) + "px");
        folders.set_focusable(true);
        folders.on_key = [this, &s](ui::Element&, ui::KeyboardEvent& k) { if (tree_key(s, k)) k.prevented = true; };
        folders.on_text = [this, &s](ui::Element&, std::string_view typed) {
            find_typed(typed);
            for (std::size_t n = 0, from = tree_row_of(view_.folder); n < tree_.size(); ++n) {
                const TreeRow& r = tree_[(std::min(from, tree_.size()) + n) % tree_.size()];
                if (text::fold_for_search(r.name).starts_with(typed_)) { go(s, r.path); break; }
            }
            return true;
        };
        ui::Element& rows = add_child(folders, "ListView", "assets-tree", "jage-rows");
        rows.set_focusable(false);
        rows.on_bind_row = [this, &s](ui::Element& row, std::size_t i) { if (i < tree_.size()) bind_folder(s, row, tree_[i]); };
        (void)rows.configure_list(tree_.size(), kRow);
    }
    void bind_folder(Session& s, ui::Element& row, const TreeRow& f) {
        if (row.child_count() == 0) {
            add_icon(row, Icon::ChevronRight, "jage-tree-arrow").set_picking(true);
            add_icon(row, Icon::Folder, "jage-row__icon jage-icon--folder");
            add_child(row, "Label", "", "jage-grow jage-row__name");
        }
        row.set_attribute("class", !searching() || view_.folder == "*" ? (f.path == view_.folder ? "jage-row jage-row--selected" : "jage-row") : "jage-row");
        row.set_attribute("data-folder", f.path);
        row.set_inline_property("padding-left", std::to_string(4 + f.depth * 12));  // the row gutter and one --indent step per depth
        const std::string path = f.path;
        const bool opens = f.parent, is_open = f.open;
        row.on_click = [this, &s, path, opens, is_open](ui::Element&) {
            if (clicks_.click("tree:" + path) && opens) { fold(s, path, !is_open, false); return; }
            go(s, path);
        };
        const bool real = path != "*" && path != kScripts && path != kPrefabs;
        if (real && !path.empty()) row.on_drag_start = [this, &s, path](ui::Element&, ui::DragData& d) { if (stale()) return false; carry(s, d, {path + "/"}); return true; };
        else row.on_drag_start = nullptr;
        if (real) take_drops(s, row, path, opens && !is_open);
        else if (path == kPrefabs) take_drops(s, row, kPrefabs, false);
        else take_no_drops(row);
        if (real || path == kPrefabs) row.on_context_menu = [this, &s, path](ui::Element& r, const ui::PointerEvent& at) { go(s, path); selection_.clear(); primary_.clear(); tell(s); collect_entries(s); open_menu(s, r, at, {}); };
        else row.on_context_menu = nullptr;
        ui::Element& arrow = *row.child(0);
        arrow.set_attribute("class", f.parent ? "jage-icon jage-tree-arrow" : "jage-icon jage-tree-arrow jage-tree-arrow--leaf");
        set_icon(arrow, f.open ? Icon::ChevronDown : Icon::ChevronRight);
        if (f.parent) arrow.on_click = [this, &s, path, is_open](ui::Element& e) { fold(s, path, !is_open, e.document() != nullptr && e.document()->last_pointer().alt); };
        else arrow.on_click = nullptr;
        row.child(2)->set_text(f.name);
    }
    bool tree_key(Session& s, const ui::KeyboardEvent& k) {
        if (stale()) return false;
        if (common_key(s, k)) return true;
        const std::size_t at = tree_row_of(view_.folder);
        if (at == kNowhere) return false;
        const TreeRow row = tree_[at];
        switch (k.key) {
            case ui::Key::Up: if (at > 0) go(s, tree_[at - 1].path); return true;
            case ui::Key::Down: if (at + 1 < tree_.size()) go(s, tree_[at + 1].path); return true;
            case ui::Key::Home: go(s, tree_.front().path); return true;
            case ui::Key::End: go(s, tree_.back().path); return true;
            case ui::Key::Right:
                if (row.parent && !row.open) fold(s, row.path, true, k.alt);
                else if (row.parent) go(s, tree_[at + 1].path);
                return true;
            case ui::Key::Left:
                if (row.parent && row.open) fold(s, row.path, false, k.alt);
                else if (row.depth > 0) go(s, std::string(platform::parent_path(row.path)));
                return true;
            default: return false;
        }
    }
    void build_splitter(Session& s, ui::Element& body) {
        ui::Element& handle = add_child(body, "VisualElement", "assets-splitter", "jage-splitter jage-splitter--h");
        handle.set_picking(true);
        handle.set_pick_margin(kSplitterMargin);
        handle.on_pointer = [this, &s](ui::Element& e, const ui::PointerEventRef& ev) {
            ui::Element* folders = e.parent()->child(0);
            if (ev.kind == "move" && splitting_) {
                view_.tree_width = std::clamp(ev.x - folders->box().world.x, kTreeNarrowest, std::clamp(e.parent()->box().rect.width - 2 * kTreeNarrowest, kTreeNarrowest, kTreeWidest));
                folders->set_inline_property("width", std::to_string(view_.tree_width) + "px");
            } else if (ev.kind == "down") splitting_ = true;
            else if (ev.kind == "up" && std::exchange(splitting_, false)) store_asset_view(s, view_);
        };
    }

    // ---- the folder's content ----
    void build_columns(Session& s, ui::Element& content) {
        ui::Element& head = add_child(content, "VisualElement", "assets-columns", "jage-columns");
        head.on_geometry_changed = [&content](ui::Element& row, const ui::Rect&, const ui::Rect& now) {
            float left = now.width - content.style().min_width.value;
            const auto fit = [&](std::size_t i, const char* hidden) {
                left -= row.child(i)->style().width.value;
                content.toggle_class(hidden, left < 0);
            };
            fit(1, "jage-hide-type");
            fit(2, "jage-hide-date");
            fit(3, "jage-hide-size");
        };
        struct Column { AssetSort sort; const char* name; const char* label; const char* classes; };
        static constexpr Column kColumns[] = {{AssetSort::Name, "assets-sort-name", "Name", "jage-column jage-grow"}, {AssetSort::Type, "assets-sort-type", "Type", "jage-column jage-col-type"},
                                              {AssetSort::Date, "assets-sort-date", "Changed", "jage-column jage-col-date"}, {AssetSort::Size, "assets-sort-size", "Size", "jage-column jage-col-size"}};
        for (const Column& c : kColumns) {
            ui::Element& b = add_child(head, "VisualElement", c.name, view_.sort == c.sort ? std::string(c.classes) + " jage-column--on" : std::string(c.classes));
            b.set_picking(true);
            add_child(b, "Label", "", "", c.label).set_picking(false);
            if (view_.sort == c.sort) add_icon(b, view_.descending ? Icon::ChevronDown : Icon::ChevronUp, "jage-column__arrow");
            b.on_click = [this, &s, sort = c.sort](ui::Element&) {
                view_.descending = view_.sort == sort && !view_.descending;
                view_.sort = sort;
                keep(s);
            };
        }
    }
    std::size_t columns(float width) const { return std::max<std::size_t>(1, static_cast<std::size_t>(std::max(0.0f, width - 8) / cell_width())); }
    float cell_width() const { return view_.thumb + 16; }
    // the pictures' rows hold as many cells as the list is wide
    void fit_pictures(ui::Element& root) {
        if (!view_.thumbnails) return;
        ui::Element* list = root.find("assets-list");
        ui::Element* rows = root.find("assets-rows");
        if (list == nullptr || rows == nullptr || list->box().rect.width <= 0) return;
        const std::size_t want = columns(list->box().rect.width);
        if (want == columns_) return;
        columns_ = want;
        (void)rows->configure_list((entries_.size() + columns_ - 1) / columns_, view_.thumb + 40);
    }
    void set_picture_size(Session& s, ui::Element& root, float size) {
        view_.thumb = std::clamp(size, kThumbSmallest, kThumbLargest);
        store_asset_view(s, view_, false);
        columns_ = 0;
        fit_pictures(root);
    }
    // Cmd (Ctrl) with the wheel over the pictures: a quarter larger or smaller a notch, and the entry under the pointer stays in view.
    void zoom_pictures(Session& s, ui::Element& list, const ui::PointerEventRef& ev) {
        ui::Element* rows = list.find("assets-rows");
        if (rows == nullptr || list.document() == nullptr || columns_ == 0 || stale()) return;
        const std::size_t line = static_cast<std::size_t>(std::max(0.0f, ev.y - rows->box().world.y) / (view_.thumb + 40));
        const std::size_t column = static_cast<std::size_t>(std::max(0.0f, ev.x - rows->box().world.x) / cell_width());
        const std::size_t under = line * columns_ + std::min(column, columns_ - 1);
        set_picture_size(s, list.document()->root(), view_.thumb * std::pow(1.25f, ev.wheel_y / ui::kWheelUnitsPerNotch));
        if (ui::Element* slider = list.document()->root().find("assets-thumb-size")) slider->set_value(static_cast<double>(view_.thumb));
        if (under < entries_.size() && columns_ != 0) rows->scroll_to_index(under / columns_);
        zoom_rests_ = 0.5f;
    }
    float zoom_rests_ = 0;
    void build_list(Session& s, ui::Element& content) {
        ui::Element& list = add_child(content, "ScrollView", "assets-list", "jage-grow jage-browser__list");
        list.set_focusable(true);
        list.on_click = [this, &s](ui::Element& e) {
            if (e.document() != nullptr && (e.document()->last_pointer().shift || e.document()->last_pointer().ctrl)) return;
            selection_.clear();
            primary_.clear();
            tell(s);
        };
        if (!searching() && (!special() || view_.folder == kPrefabs)) take_drops(s, list, view_.folder, false);
        list.on_context_menu = [this, &s](ui::Element& e, const ui::PointerEvent& at) { open_menu(s, e, at, {}); };
        list.on_key = [this, &s](ui::Element& e, ui::KeyboardEvent& k) {
            const ui::Element* focused = e.document() != nullptr ? e.document()->focused() : nullptr;
            if ((focused == nullptr || !focused->text_field()) && list_key(s, k)) k.prevented = true;  // a name field keeps its own keys
        };
        if (view_.thumbnails) list.on_pointer_bubble = [this, &s](ui::Element& e, ui::PointerEventRef& ev) {
            if (ev.kind != "wheel" || !ev.ctrl) return;
            zoom_pictures(s, e, ev);
            ev.prevented = ev.stopped = true;
        };
        list.on_text = [this, &s](ui::Element&, std::string_view typed) {
            if (stale()) return true;
            find_typed(typed);
            const std::size_t from = std::min(entry_of(primary_), entries_.size());
            for (std::size_t n = 0; n < entries_.size(); ++n) {
                const std::size_t i = (from + n) % entries_.size();
                if (text::fold_for_search(name_of(entries_[i])).starts_with(typed_)) { pick(s, i, false, false); list_reveal_ = true; break; }
            }
            return true;
        };
        if (entries_.empty()) {
            add_child(list, "Label", "assets-empty", "jage-hint", view_.folder == kScripts && filter_.empty() ? std::string("no scripts in source/: + makes one") : view_.folder == kPrefabs && filter_.empty() ? std::string("No prefabs in the project") : sources_left_ != 0 ? left_text() : filter_.empty() ? std::string("This folder is empty") : std::string("No asset matches the search"));
            return;
        }
        ui::Element& rows = add_child(list, "ListView", "assets-rows", "jage-rows");
        rows.set_focusable(false);
        if (view_.thumbnails) {
            columns_ = std::max<std::size_t>(1, columns_);
            rows.on_bind_row = [this, &s](ui::Element& row, std::size_t i) { if (!stale()) bind_pictures(s, row, i); };
            (void)rows.configure_list((entries_.size() + columns_ - 1) / columns_, view_.thumb + 40);
            return;
        }
        rows.on_bind_row = [this, &s](ui::Element& row, std::size_t i) { if (!stale() && i < entries_.size()) bind_entry(s, row, i); };
        (void)rows.configure_list(entries_.size(), kRow);
    }
    // the picture of an entry: a folder's glyph, a texture/model/material/prefab image, else its type's tile
    void bind_picture(Session& s, ui::Element& glyph, ui::Element& image, const Entry& e, std::string_view size, int pixels) {
        const scene::DocumentEntry* doc = e.kind == Entry::Folder ? doc_for_key(s, key_of(e)) : nullptr;
        const bool is_prefab = e.kind == Entry::Prefab || (doc != nullptr && doc->kind == "prefab");
        const bool pictured =
            is_prefab ||
            (e.kind == Entry::Asset && (index_->items()[e.at].kind == assets::Kind::Texture ||
                                        index_->items()[e.at].kind == assets::Kind::Model ||
                                        index_->items()[e.at].type == "material"));
        const std::string kind_slug = is_prefab ? std::string("prefab")
            : std::string(e.kind == Entry::Asset ? assets::kind_name(index_->items()[e.at].kind) : "source");
        const std::string tile = e.kind == Entry::Folder ? "jage-icon jage-row__icon jage-icon--folder" : "jage-thumb jage-thumb--" + kind_slug;
        glyph.set_attribute("class", tile + std::string(size));
        if (is_prefab) glyph.set_attribute("class", "jage-icon jage-row__icon jage-icon--prefab" + std::string(size));
        else if (doc != nullptr) glyph.set_attribute("class", "jage-icon jage-row__icon" + std::string(size));
        if (is_prefab) set_icon(glyph, Icon::Prefab);
        else if (doc != nullptr) set_icon(glyph, Icon::Entity);
        else if (e.kind == Entry::Folder) set_icon(glyph, Icon::Folder);
        else glyph.on_paint = nullptr;
        glyph.set_inline_property("display", pictured ? "none" : "flex");
        image.set_inline_property("display", pictured ? "flex" : "none");
        const bool cell = !size.empty();
        const std::string img_base = cell ? "jage-cell__image" : "jage-thumb-image";
        image.set_attribute("class", pictured ? img_base + " jage-thumb-fallback jage-thumb-fallback--" + kind_slug : img_base);
        if (!pictured) {
            image.on_paint = nullptr;
        } else if (is_prefab) {
            image.on_paint = [cell](ui::Element& el, ui::DrawList& out, const ui::Rect& r) {
                const float icon_sz = std::min({cell ? 32.0f : 16.0f, r.width, r.height});
                draw_icon(out, Icon::Prefab, r, el.style().color, icon_sz);
            };
        } else {
            image.on_paint = [cell](ui::Element& el, ui::DrawList& out, const ui::Rect& r) {
                const float side = std::min({cell ? 32.0f : 16.0f, r.width, r.height});
                if (side <= 0.0f) return;
                const ui::Rect box{r.x + (r.width - side) * 0.5f, r.y + (r.height - side) * 0.5f, side, side};
                const float radii[4] = {3.0f, 3.0f, 3.0f, 3.0f}; out.rect(box, el.style().color, radii);
            };
        }
        const std::string src = !pictured ? std::string()
            : e.kind == Entry::Prefab ? "thumb:" + std::to_string(pixels) + ":prefab:" + prefabs_[e.at]
            : doc != nullptr ? "thumb:" + std::to_string(pixels) + ":prefab:" + doc->path
            : "thumb:" + std::to_string(pixels) + ":" + index_->items()[e.at].path;
        image.set_attribute("src", src);
    }
    void bind_entry(Session& s, ui::Element& row, std::size_t i) {
        if (row.child_count() == 0) {
            add_child(row, "VisualElement").set_picking(false);
            add_child(row, "Image", "", "jage-thumb-image").set_picking(false);
            add_child(row, "Label", "", "jage-grow jage-row__name");
            add_child(row, "TextField", "", "jage-rename jage-grow");
            add_child(row, "Label", "", "jage-row__state");
            add_child(row, "Label", "", "jage-meta jage-col-type");
            add_child(row, "Label", "", "jage-meta jage-col-date");
            add_child(row, "Label", "", "jage-meta jage-col-size");
        }
        const Entry e = entries_[i];
        const std::string key = key_of(e);
        row.set_attribute("class", selection_.contains(key) ? "jage-row jage-row--selected" : "jage-row");
        row.set_attribute("data-asset", key);
        row.set_name(e.kind == Entry::Script ? "assets-script-" + script_label(s, e.at) : std::string());
        row.on_click = [this, &s, i](ui::Element& r) { clicked(s, r, i); };
        row.on_drag_start = [this, &s, i](ui::Element&, ui::DragData& d) { return drag_entry(s, i, d); };
        row.on_context_menu = [this, &s, key](ui::Element& r, const ui::PointerEvent& at) { open_menu(s, r, at, key); };
        const scene::DocumentEntry* doc = e.kind == Entry::Folder ? doc_for_key(s, key) : nullptr;
        if (e.kind == Entry::Folder && doc == nullptr) take_drops(s, row, index_->folders()[e.at].path, false); else take_no_drops(row);
        bind_picture(s, *row.child(0), *row.child(1), e, "", 64);
        std::string type = doc != nullptr ? doc->kind : std::string("folder"), date, size, status;
        if (e.kind == Entry::Asset) {
            const AssetItem& it = index_->items()[e.at];
            type = it.type;
            size = size_text(it.size);
            if (it.modified_ns != 0) { char text[20]; platform::format_local(it.modified_ns, text); date = std::string(text, 16); date[10] = ' '; }
            if (!it.same_id.empty()) status = "same id as " + joined(it.same_id);
            else if (it.waits()) status = it.waits_text();
            else if (!it.error.empty()) status = it.error;
            else if (!it.imported) status = it.in_flight ? "importing" : "pending";
        } else if (e.kind != Entry::Folder) type = e.kind == Entry::Script ? "script" : "prefab";
        // a search names the folder too
        row.child(2)->set_text(e.kind == Entry::Script ? script_label(s, e.at) : searching() ? key : std::string(name_of(e)));
        bind_name_field(s, *row.child(2), *row.child(3), key == renaming_);
        row.child(4)->set_text(status);
        row.child(4)->set_inline_property("display", status.empty() ? "none" : "flex");
        row.child(5)->set_text(type);
        row.child(6)->set_text(date);
        row.child(7)->set_text(size);
    }
    void bind_pictures(Session& s, ui::Element& row, std::size_t at) {
        row.set_attribute("class", "jage-cells");
        while (row.child_count() < columns_) {
            ui::Element& cell = add_child(row, "VisualElement", "", "jage-cell");
            ui::Element& frame = add_child(cell, "VisualElement", "", "jage-cell__frame");
            frame.set_picking(false);
            add_child(frame, "VisualElement").set_picking(false);
            add_child(frame, "Image", "", "jage-cell__image").set_picking(false);
            add_child(cell, "Label", "", "jage-cell__name").set_picking(false);
            add_child(cell, "TextField", "", "jage-rename jage-cell__rename");
        }
        for (std::size_t c = 0; c < row.child_count(); ++c) {
            ui::Element& cell = *row.child(c);
            const std::size_t i = at * columns_ + c;
            const bool used = c < columns_ && i < entries_.size();
            cell.set_inline_property("display", used ? "flex" : "none");
            cell.set_inline_property("width", std::to_string(cell_width()) + "px");
            if (!used) { cell.on_click = nullptr; continue; }
            const Entry e = entries_[i];
            const std::string key = key_of(e);
            const std::string same = e.kind == Entry::Asset ? joined(index_->items()[e.at].same_id) : std::string();
            cell.set_attribute("class", std::string(selection_.contains(key) ? "jage-cell jage-cell--selected" : "jage-cell") + (same.empty() ? "" : " jage-cell--same-id"));
            cell.set_attribute("data-asset", key);
            const std::string waits = e.kind == Entry::Asset && index_->items()[e.at].waits() ? "\n" + index_->items()[e.at].waits_text() : std::string();
            cell.set_attribute("tooltip", (same.empty() ? key : key + "\nsame id as " + same) + waits);
            cell.on_click = [this, &s, i](ui::Element& r) { clicked(s, r, i); };
            cell.on_context_menu = [this, &s, key](ui::Element& r, const ui::PointerEvent& at) { open_menu(s, r, at, key); };
            cell.on_drag_start = [this, &s, i](ui::Element&, ui::DragData& d) { return drag_entry(s, i, d); };
            if (e.kind == Entry::Folder && !doc_folder(s, index_->folders()[e.at].path)) take_drops(s, cell, index_->folders()[e.at].path, false); else take_no_drops(cell);
            ui::Element& frame = *cell.child(0);
            frame.set_inline_property("height", std::to_string(view_.thumb) + "px");
            bind_picture(s, *frame.child(0), *frame.child(1), e, " jage-cell__tile", view_.thumb <= 64 ? 128 : view_.thumb <= 128 ? 256 : 384);
            cell.child(1)->set_text(name_of(e));
            bind_name_field(s, *cell.child(1), *cell.child(2), key == renaming_);
        }
    }
    static std::string size_text(std::uint64_t bytes) {
        char text[32];
        if (bytes < 1024) std::snprintf(text, sizeof text, "%u B", static_cast<unsigned>(bytes));
        else if (bytes < 1024 * 1024) std::snprintf(text, sizeof text, "%.0f KB", static_cast<double>(bytes) / 1024);
        else std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1024 * 1024));
        return text;
    }

    // ---- drag and drop ----
    static std::string folder_label(const std::string& folder) { return folder.empty() ? std::string("Assets") : folder.substr(folder.rfind('/') + 1); }
    void carry(Session& s, ui::DragData& d, std::vector<std::string> keys) const {
        d.type = "assets";
        d.items = std::move(keys);
        d.files = asset_files_on_disk(s, d.items);  // what Finder or Explorer copies when the drag leaves the window
        std::string_view one = d.items.front();
        const bool folder = one.ends_with('/');
        if (folder) one.remove_suffix(1);
        d.label = d.items.size() == 1 ? std::string(one.substr(one.rfind('/') + 1)) : std::to_string(d.items.size()) + " items";
        const std::uint32_t at = folder ? AssetIndex::kNone : index_->item(one);
        const std::string kind(at != AssetIndex::kNone ? assets::kind_name(index_->items()[at].kind) : std::string_view("other"));
        d.dress = [folder, kind](ui::Element& ghost) {
            if (folder) add_icon(ghost, Icon::Folder, "jage-row__icon jage-icon--folder");
            else add_child(ghost, "VisualElement", "", "jage-thumb jage-thumb--" + kind);
        };
    }
    bool drag_entry(Session& s, std::size_t i, ui::DragData& d) {
        if (stale() || i >= entries_.size() || entries_[i].kind == Entry::Script || key_of(entries_[i]) == renaming_) return false;
        const std::string key = key_of(entries_[i]);
        if (entries_[i].kind == Entry::Folder) {
            if (const scene::DocumentEntry* doc = doc_for_key(s, key)) {
                if (doc->kind != "prefab") return false;
                d.type = "prefabs";
                d.items = {doc->path};
                d.label = doc->name;
                d.files.clear();
                d.dress = [](ui::Element& ghost) { add_icon(ghost, Icon::Prefab, "jage-row__icon jage-icon--prefab"); };
                return true;
            }
        }
        const bool prefab = entries_[i].kind == Entry::Prefab;
        // an entry outside the selection goes alone and leaves the selection, so the Inspector keeps the field it is dropped on
        std::vector<std::string> keys;
        if (!selection_.contains(key)) keys.push_back(key);
        else for (const std::string& k : selection_) if (prefab ? std::find(prefabs_.begin(), prefabs_.end(), k) != prefabs_.end() : !listed(k)) keys.push_back(k);
        // the one under the pointer names the ghost
        std::swap(keys.front(), *std::find(keys.begin(), keys.end(), key));
        carry(s, d, std::move(keys));
        if (prefab) {
            d.type = "prefabs";
            d.files.clear();
            d.dress = [](ui::Element& ghost) { add_icon(ghost, Icon::Prefab, "jage-row__icon jage-icon--prefab"); };
        }
        return true;
    }
    // whether something of the payload would change its folder
    static bool goes_into(const ui::DragData& d, const std::string& folder) {
        if (folder == kPrefabs) return d.type == "entities" && !d.items.empty();
        if (d.type == "files" || d.type == "entities") return !d.items.empty();
        if (d.type != "assets") return false;
        bool any = false;
        for (std::string_view k : d.items) {
            const bool is_folder = k.ends_with('/');
            if (is_folder) k.remove_suffix(1);
            if (is_folder && (folder == k || (folder.size() > k.size() && folder.starts_with(k) && folder[k.size()] == '/'))) return false;
            any = any || platform::parent_path(k) != folder;
        }
        return any;
    }
    void take_drops(Session& s, ui::Element& e, const std::string& folder, bool unfolds) {
        e.on_drag_over = [this, &s, folder, unfolds](ui::Element&, ui::DragEvent& ev) {
            if (stale()) return;
            if (unfolds && ev.rest > 0.7) fold(s, folder, true, false);
            if (!goes_into(ev.data, folder)) return;
            if (ev.data.type == "entities") {
                if (s.playing() || !s.has_project() || s.active() == nullptr || ev.data.origin != s.active()->name) return;
                if (!platform::read_only_root(s.project_folder()).empty()) return;
                ev.accepted = true;
                ev.verb = "Create prefab in " + (folder == kPrefabs ? std::string("Prefabs") : folder_label(folder));
                return;
            }
            ev.accepted = true;
            ev.verb = (ev.data.type == "files" ? "Import into " : "Move to ") + folder_label(folder);
        };
        e.on_drop = [this, &s, folder](ui::Element&, ui::DragEvent& ev) {
            if (ev.data.type == "entities") {
                core::json::Array ids;
                for (const std::string& id : ev.data.items) ids.emplace_back(id);
                const std::string target = folder == kPrefabs ? std::string("prefabs") : (folder.empty() ? std::string("assets") : "assets/" + folder);
                when_answered(s, s.run("prefab.create", Value(core::json::Object{{"ids", Value(std::move(ids))}, {"folder", Value(target)}})), [this, folder](Session& in, const CommandResult& r) {
                    if (!r.ok) { in.log(core::Severity::Warning, "assets", r.error); return; }
                    if (const Value* p = r.value.find("path"); p != nullptr) reveal_created_doc(in, folder, p->as_string());
                });
                return;
            }
            if (ev.data.type == "files") { ask_and_import(s, ev.data.items, folder); dirty = true; return; }
            std::vector<std::string> paths;
            for (std::string k : ev.data.items) { if (k.ends_with('/')) k.pop_back(); paths.push_back(std::move(k)); }
            dirty = true;
            ask_and_move(s, paths, folder, [this, folder, items = ev.data.items](Session& in, bool ok) {
                if (!ok) return;
                selection_.clear();
                for (const std::string& k : items) {
                    const std::string_view path = std::string_view(k).substr(0, k.ends_with('/') ? k.size() - 1 : k.size());
                    selection_.insert((folder.empty() ? std::string() : folder + "/") + std::string(path.substr(path.rfind('/') + 1)) + (k.ends_with('/') ? "/" : ""));
                }
                primary_ = anchor_ = *selection_.begin();
                tell_rows(in);
            });
        };
    }
    static void take_no_drops(ui::Element& e) { e.on_drag_over = nullptr; e.on_drop = nullptr; }

    // ---- rename in place and the context menu ----
    void rename(const std::string& key) {
        std::string_view path = key;
        if (path.ends_with('/')) path.remove_suffix(1);
        if (path.empty() || is_script_key(key)) return;
        renaming_ = key;
        new_name_ = std::string(path.substr(path.rfind('/') + 1));
        focus_name_ = list_reveal_ = true;
        dirty = true;
    }
    // an entry's name, or the field that takes its place
    void bind_name_field(Session& s, ui::Element& label, ui::Element& name_field, bool renames) {
        ui::Element* field = &name_field;
        label.set_inline_property("display", renames ? "none" : "flex");
        field->set_inline_property("display", renames ? "flex" : "none");
        field->set_name(renames ? "assets-rename" : "");
        if (!renames) { field->on_confirm = field->on_blur = field->on_text_changed = nullptr; return; }
        field->set_text(new_name_);
        field->on_text_changed = [this](ui::Element& e) { new_name_ = e.text(); };
        const auto finish = [this, &s](ui::Element& e) {
            const std::string key = std::exchange(renaming_, {}), name = e.text();
            dirty = true;
            if (key.empty()) return;
            std::string path = key;
            if (path.ends_with('/')) path.pop_back();
            if (name.empty() || name == path.substr(path.rfind('/') + 1)) return;
            if (const scene::DocumentEntry* doc = doc_for_key(s, key)) {
                // the search and the files run beside the frame: the entry is selected under its new name when they are done
                ask_and_rename_document(s, doc->path, name, [this, key](Session& in, const std::string& now) {
                    dirty = true;
                    if (now.empty()) return;
                    if (view_.folder == kPrefabs) list_prefabs(in);
                    if (!selection_.empty() && !selection_.contains(key)) return;  // another one was chosen meanwhile
                    select_only(now.starts_with("assets/") ? now.substr(7) + "/" : now);
                    list_reveal_ = true;
                    tell(in);
                });
                return;
            }
            // the entry stays selected under its new name
            ask_and_rename(s, path, name, [this, asset = !key.ends_with('/')](Session& in, bool ok) { dirty = true; if (ok && asset) { seen_selection_.clear(); select_only(in.asset_selection); list_reveal_ = true; } });
        };
        field->on_confirm = finish;
        field->on_blur = finish;
        field->on_key_trickle = [this](ui::Element&, ui::KeyboardEvent& k) { if (k.key == ui::Key::Escape) { renaming_.clear(); dirty = true; } };
    }
    std::vector<std::string> selected_paths() const {
        std::vector<std::string> out;
        for (std::string k : selection_) { if (listed(k)) continue; if (k.ends_with('/')) k.pop_back(); out.push_back(std::move(k)); }
        return out;
    }
    void reveal_created_doc(Session& s, const std::string& view_target, const std::string& doc_path) {
        if (doc_path.starts_with("assets/")) {
            const std::string rel = doc_path.substr(7);
            const std::string parent = std::string(platform::parent_path(rel));
            if (view_.folder != parent) go(s, parent);
            const std::string key = rel + "/";
            select_only(key);
            tell(s);
            rename(key);
            return;
        }
        if (view_target == kPrefabs || doc_path.starts_with("prefabs/")) {
            if (view_.folder != kPrefabs) go(s, kPrefabs);
            list_prefabs(s);
            select_only(doc_path);
            tell(s);
            rename(doc_path);
        }
    }
    std::string doc_target_folder(const char* fallback) const {
        if (!searching() && !special()) return view_.folder.empty() ? std::string("assets") : "assets/" + view_.folder;
        return std::string(fallback);
    }
    void new_folder(Session& s) {
        when_answered(s, s.run("asset.folder.new", Value(core::json::Object{{"folder", Value(view_.folder)}})), [this](Session&, const CommandResult& r) {
            if (!r.ok) return;
            const std::string key = r.value.find("folder")->as_string() + "/";
            select_only(key);
            rename(key);
        });
    }
    void show_created(Session& s, CommandResult made) {
        when_answered(s, std::move(made), [this, folder = view_.folder](Session& to, const CommandResult& r) {
            if (const Value* path = r.ok ? r.value.find("path") : nullptr; path != nullptr) reveal_created_doc(to, folder, path->as_string());
        });
    }
    void new_scene(Session& s) {
        const std::string target = doc_target_folder("scenes");
        show_created(s, s.run("asset.scene.new", Value(core::json::Object{{"folder", Value(target)}})));
    }
    void new_prefab(Session& s) {
        const std::string target = doc_target_folder("prefabs");
        show_created(s, s.run("prefab.new", Value(core::json::Object{{"folder", Value(target)}})));
    }
    void new_prefab_variant(Session& s, const std::string& base_prefab) {
        const std::string target = doc_target_folder("prefabs");
        show_created(s, s.run("prefab.variant.new", Value(core::json::Object{{"variant_of", Value(base_prefab)}, {"folder", Value(target)}})));
    }
    void find_users(Session& s) {
        users_of_ = selected_paths();
        users_ = {};
        searching_users_ = true;
        find_asset_users(s, users_of_, true, [this](Session&, const AssetUsers& found) {
            users_ = found;
            searching_users_ = false;
            if (found.cancelled || !found.error.empty()) users_of_.clear();
            dirty = true;
        });
        dirty = true;
    }
    static ui::MenuItem item(const char* name, std::string text, const char* shortcut, bool enabled, std::function<void()> run) {
        ui::MenuItem m;
        m.name = name;
        m.text = std::move(text);
        if (Shortcut key; *shortcut != 0 && parse_shortcut(shortcut, key)) m.shortcut = ui::shortcut_label(key, kMac);
        m.enabled = enabled;
        m.run = std::move(run);
        return m;
    }
    // the entry under the pointer, or the folder when none is
    void open_menu(Session& s, ui::Element& e, const ui::PointerEvent& at, const std::string& key) {
        if (e.document() == nullptr || stale()) return;
        if (!key.empty() && !selection_.contains(key)) { select_only(key); tell(s); }
        const std::size_t i = entry_of(key);
        const bool is_doc = !key.empty() && doc_for_key(s, key) != nullptr;
        const bool asset = !key.empty() && !listed(key) && !is_doc;
        const bool one = (asset || is_doc) && selection_.size() <= 1;
        const bool inside = !searching() && !special();
        const std::string ro_why = s.has_project() ? platform::read_only_root(s.project_folder()) : std::string("no project open");
        const bool writable = s.has_project() && !s.playing() && ro_why.empty();
        const std::string disabled_tip = s.playing() ? std::string("not available in play mode") : ro_why;
        const std::string base_prefab = selected_prefab_path(s);
        std::vector<ui::MenuItem> create;
        {
            ui::MenuItem mi = item("new-folder", "Folder", "", writable && inside, [this, &s] { new_folder(s); });
            if (!writable) mi.tooltip = disabled_tip;
            else if (!inside) mi.tooltip = "open an assets folder first";
            create.push_back(std::move(mi));
        }
        {
            ui::MenuItem mi = item("new-scene", "Scene", "", writable, [this, &s] { new_scene(s); });
            if (!writable) mi.tooltip = disabled_tip;
            create.push_back(std::move(mi));
        }
        {
            ui::MenuItem mi = item("new-prefab", "Prefab", "", writable, [this, &s] { new_prefab(s); });
            if (!writable) mi.tooltip = disabled_tip;
            create.push_back(std::move(mi));
        }
        {
            ui::MenuItem mi = item("new-prefab-variant", "Prefab Variant", "", writable && !base_prefab.empty(), [this, &s, base_prefab] { new_prefab_variant(s, base_prefab); });
            if (!writable) mi.tooltip = disabled_tip;
            else if (base_prefab.empty()) mi.tooltip = "select a prefab first";
            create.push_back(std::move(mi));
        }
        create.push_back(ui::MenuItem::line());
        create.push_back(item("new-script", "C# Script", "", true, [this, &s] { ui_prompt_.close(); asset_prompt_.close(); prompt_.open(s, "cs"); dirty = true; }));
        create.push_back(ui::MenuItem::line());
        for (const auto& [name, text, kind] : {std::tuple<const char*, const char*, UiFileKind>{"new-ui-document", "UI Document", UiFileKind::Document}, {"new-stylesheet", "Style Sheet", UiFileKind::Stylesheet}, {"new-panel-settings", "Panel Settings", UiFileKind::Panel}})
            create.push_back(item(name, text, "", true, [this, &s, k = kind] { prompt_.close(); asset_prompt_.close(); ui_prompt_.open(s, k, view_.folder.empty() || searching() || special() ? std::string("ui") : view_.folder); dirty = true; }));
        create.push_back(ui::MenuItem::line());
        for (const auto& [name, text, kind] : {std::tuple<const char*, const char*, AssetCreateKind>{"new-material", "Material", AssetCreateKind::Material}, {"new-volume-profile", "Volume Profile", AssetCreateKind::VolumeProfile}, {"new-sound-group", "Sound Group", AssetCreateKind::SoundGroup}}) {
            ui::MenuItem mi = item(name, text, "", writable, [this, &s, k = kind] { prompt_.close(); ui_prompt_.close(); asset_prompt_.open(s, k, view_.folder.empty() || searching() || special() ? std::string(asset_create_default_folder(k)) : view_.folder); dirty = true; });
            if (!writable) mi.tooltip = disabled_tip;
            create.push_back(std::move(mi));
        }
        std::vector<ui::MenuItem> menu;
        ui::MenuItem made = item("create", "Create", "", true, {});
        made.items = std::move(create);
        menu.push_back(std::move(made));
        {
            const std::string no_import = import_refusal(s);
            ui::MenuItem mi = item("import-files", "Import Files...", "", s.has_project() && no_import.empty(), [this, &s] { pick_files(s); dirty = true; });
            mi.tooltip = no_import;
            menu.push_back(std::move(mi));
        }
        if (asset) {
            ui::DragData picked;
            picked.type = "assets";
            picked.items = selected_paths();
            if (const std::vector<std::string> pictures = texture_set_drop(s, picked); !pictures.empty())
                menu.push_back(item("texture-set", "Bring In Texture Set", "", true, [this, &s, pictures] { bring_in_on(s, pictures, {}, 0); dirty = true; }));
        }
        menu.push_back(ui::MenuItem::line());
        menu.push_back(item("open", "Open", kMac ? "Cmd+Down" : "Enter", i != kNowhere, [this, &s, key] { if (const std::size_t now = entry_of(key); now != kNowhere) open(s, now); }));
        if (asset && (key.ends_with(".xml") || key.ends_with(".uxml") || key.ends_with(".uss"))) {
            menu.push_back(item("open-code", "Open in Code Editor", "", one, [this, &s, key] { open_asset_source(s, key); }));
            std::string why;
            bool unsure = false;  // a document that does not stand yet: the command makes it and says what it finds
            const bool shows = one && (ui_document_using(s, key, why, unsure).valid() || unsure);
            ui::MenuItem mi = item("show-game", "Show in Game View", "", shows, [&s, key] { (void)s.run("ui.show", Value(core::json::Object{{"path", Value(key)}})); });
            if (!shows) mi.tooltip = one ? why : "select one file";
            menu.push_back(std::move(mi));
        }
        menu.push_back(item("rename", "Rename", "F2", one, [this, key] { rename(key); }));
        menu.push_back(item("duplicate", "Duplicate", "Cmd+D", asset, [this, &s] { duplicate(s); }));
        menu.push_back(item("copy", "Copy", "Cmd+C", asset, [this] { copied_ = selected_paths(); }));
        menu.push_back(item("paste", "Paste", "Cmd+V", !copied_.empty() && inside, [this, &s] { paste(s); }));
        menu.push_back(item("delete", "Delete", "Delete", asset || is_doc, [this, &s] { remove(s); }));
        menu.push_back(ui::MenuItem::line());
        menu.push_back(item("reveal", "Show in " + std::string(platform::file_manager_name()), "", asset || (key.empty() && inside), [this, &s, key] { (void)s.run("asset.reveal", Value(core::json::Object{{"path", Value(key.empty() ? view_.folder : key)}})); }));
        menu.push_back(item("copy-path", "Copy Path", "", asset, [this] {
            std::string text;
            for (const std::string& p : selected_paths()) text += (text.empty() ? "" : "\n") + ("assets/" + p);
            platform::set_clipboard_text(text);
        }));
        menu.push_back(item("references", "Find References", "", asset, [this, &s] { find_users(s); }));
        if (asset && i != kNowhere && entries_[i].kind == Entry::Asset && !index_->items()[entries_[i].at].same_id.empty()) menu.push_back(item("new-id", "New Id...", "", one && writable, [this, &s, key] { open_new_id(s, key); }));
        e.document()->menu().open_at(at.x, at.y, std::move(menu));
    }
    void duplicate(Session& s) { copy(s, selected_paths(), std::nullopt); }
    void paste(Session& s) { if (!copied_.empty() && !searching() && !special()) copy(s, copied_, view_.folder); }
    void copy(Session& s, const std::vector<std::string>& from, const std::optional<std::string>& to) {
        copy_assets(s, from, to, [this](Session& in, const std::vector<std::string>& created) {
            selection_.clear();
            for (const std::string& path : created) selection_.insert(asset_index(in).folder(path) != AssetIndex::kNone ? path + "/" : path);
            primary_ = anchor_ = *selection_.begin();
            list_reveal_ = true;
            tell(in);
        });
    }
    void remove(Session& s) {
        std::vector<std::string> documents;
        for (const std::string& key : selection_) if (const scene::DocumentEntry* d = doc_for_key(s, key)) documents.push_back(d->path);
        if (!documents.empty() && documents.size() == selection_.size()) {
            ask_and_delete_documents(s, documents, [this](Session& in) {
                selection_.clear();
                primary_.clear();
                if (view_.folder == kPrefabs) list_prefabs(in);
                tell_rows(in);
            });
            return;
        }
        const std::vector<std::string> paths = selected_paths();
        if (paths.empty()) return;
        ask_and_delete(s, paths, [this](Session& in, bool ok) {
            if (!ok) return;
            selection_.clear();
            primary_.clear();
            tell_rows(in);
        });
    }
    static std::string joined(const std::vector<std::string>& names) {
        std::string out;
        for (const std::string& n : names) out += (out.empty() ? "" : ", ") + n;
        return out;
    }
    // two files with one id: which they are and what that costs, until one of them gets a new id
    void build_same_id(Session& s, ui::Element& root) {
        if (clashes_.empty()) return;
        std::set<std::pair<std::string, std::string>> pairs;
        for (const assets::IdClash& c : clashes_) pairs.emplace(c.first, c.second);
        const auto& [first, second] = *pairs.begin();
        const std::string more = pairs.size() == 1 ? std::string() : pairs.size() == 2 ? std::string(", and so does another pair") : ", and so do " + std::to_string(pairs.size() - 1) + " other pairs";
        const std::string text = first + " and " + second + " have the same id" + more + ". New assets are not kept until one of the two gets a new id.";
        ui::Element& bar = add_child(root, "VisualElement", "assets-same-id", "jage-notice");
        add_child(bar, "Label", "assets-same-id-text", "jage-notice__text", text).set_attribute("tooltip", text);
        add_child(bar, "Button", "assets-same-id-settle", "jage-notice__button", "New Id...").on_click = [this, &s, path = second](ui::Element&) { open_new_id(s, path); };
    }
    // `path` is to get a new id: who names the old one, for the person to choose what goes along
    void open_new_id(Session& s, const std::string& path) {
        new_id_ = path;
        new_id_users_ = {};
        new_id_chosen_.clear();
        searching_new_id_ = true;
        dirty = true;
        find_shared_id_users(s, path, [this, path](Session&, const SharedIdUsers& found) {
            if (new_id_ != path) return;
            new_id_users_ = found;
            searching_new_id_ = false;
            // what names a part only this file has means this file already
            for (const SharedIdUsers::Document& d : found.documents) if (d.uses.size() == 1 && d.uses.front() == path) new_id_chosen_.insert(d.path);
            dirty = true;
        });
    }
    void build_new_id(Session& s, ui::Element& detail) {
        ui::Element& box = add_child(detail, "VisualElement", "assets-new-id", "jage-component");
        ui::Element& title = add_child(box, "VisualElement", "", "jage-component__title");
        add_child(title, "Label", "", "jage-title jage-grow", "New id");
        add_icon_button(title, "assets-new-id-close", Icon::Close, "Leave the ids as they are").on_click = [this](ui::Element&) { new_id_.clear(); dirty = true; };
        std::vector<std::string> files = index_->items()[index_->item(new_id_)].same_id;
        files.push_back(new_id_);
        std::sort(files.begin(), files.end());
        add_child(box, "Label", "", "jage-hint", "Which file gets the new id?");
        for (const std::string& f : files) {
            ui::Element& pick = add_child(box, "Toggle", "assets-new-id-file-" + f, "", f);
            pick.set_checked(f == new_id_);
            pick.on_change = [this, &s, f](ui::Element&) { open_new_id(s, f); };
        }
        if (searching_new_id_) { add_child(box, "Label", "", "jage-hint", "Searching the project..."); return; }
        if (!new_id_users_.error.empty()) { add_child(box, "Label", "assets-new-id-error", "jage-console--warning", new_id_users_.error); return; }
        const std::string keeps = joined(new_id_users_.keeps);
        add_child(box, "Label", "", "jage-hint", new_id_users_.documents.empty() ? "Nothing in the project names the old id" : "These name the old id. The ticked ones use " + new_id_ + " from now on, the others " + keeps + ".");
        for (const SharedIdUsers::Document& d : new_id_users_.documents) {
            ui::Element& t = add_child(box, "Toggle", "assets-new-id-with-" + d.path, "", d.path);
            t.set_attribute("tooltip", d.path + " uses " + joined(d.uses) + " while it is not ticked");
            t.set_checked(new_id_chosen_.contains(d.path));
            t.on_change = [this, path = d.path](ui::Element& e) { if (e.checked()) new_id_chosen_.insert(path); else new_id_chosen_.erase(path); };
        }
        for (const UncheckedFile& f : new_id_users_.unchecked) add_child(box, "Label", "", "jage-hint", f.path + " " + f.why);
        ui::Element& actions = add_child(box, "VisualElement", "", "jage-toolbar");
        if (new_id_users_.documents.size() > 1) add_child(actions, "Button", "assets-new-id-all", "", "Tick All").on_click = [this](ui::Element&) { for (const SharedIdUsers::Document& d : new_id_users_.documents) new_id_chosen_.insert(d.path); dirty = true; };
        add_child(actions, "Button", "assets-new-id-give", "", "Give New Id").on_click = [this, &s](ui::Element&) {
            const core::json::Array documents(new_id_chosen_.begin(), new_id_chosen_.end());
            const CommandResult r = s.run("asset.new_id", Value(core::json::Object{{"path", Value(new_id_)}, {"documents", Value(documents)}}));
            if (!file_steps::told("New Id", r)) return;
            new_id_.clear();
            dirty = true;
        };
    }
    // what Find References found, below the asset's details
    void build_users(Session& s, ui::Element& detail) {
        ui::Element& box = add_child(detail, "VisualElement", "assets-users", "jage-component");
        ui::Element& title = add_child(box, "VisualElement", "", "jage-component__title");
        add_child(title, "Label", "", "jage-title jage-grow", users_of_.size() == 1 ? "Used by" : "Uses of " + std::to_string(users_of_.size()) + " items");
        add_icon_button(title, "assets-users-close", Icon::Close, "Close the list").on_click = [this](ui::Element&) { users_of_.clear(); dirty = true; };
        if (searching_users_) { add_child(box, "Label", "", "jage-hint", "Searching the project..."); return; }
        if (users_.users.empty()) add_child(box, "Label", "", "jage-hint", users_.unchecked.empty() ? "Nothing in the project uses it" : "No file that could be read uses it");
        for (const UncheckedFile& f : users_.unchecked) add_child(box, "Label", "", "jage-hint", f.path + " " + f.why);
        for (const AssetUser& u : users_.users) {
            ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
            row.set_picking(true);
            row.set_attribute("tooltip", u.user + " uses " + u.asset);
            add_child(row, "Label", "", "jage-grow jage-row__name", u.user);
            const std::string user = u.user;
            row.on_click = [this, &s, user](ui::Element&) {
                if (user.starts_with("assets/")) { s.asset_selection = user.substr(7); ++s.asset_reveals; dirty = true; return; }
                for (const scene::DocumentEntry& d : s.project()->documents()) if (d.path == user) { (void)s.run("scene.open", Value(core::json::Object{{"name", Value(d.name)}})); return; }
            };
        }
    }

    // ---- keys ----
#if defined(__APPLE__)
    static constexpr bool kMac = true;
#else
    static constexpr bool kMac = false;
#endif
    void find_typed(std::string_view typed) {
        const std::int64_t now = platform::monotonic_ns();
        if (now - typed_at_ > 1'000'000'000) typed_.clear();
        typed_at_ = now;
        typed_ += text::fold_for_search(typed);
    }
    bool common_key(Session& s, const ui::KeyboardEvent& k) {
        if (k.key == ui::Key::Up && k.ctrl) {
            if (view_.folder != "*" && !special() && !view_.folder.empty()) go(s, std::string(platform::parent_path(view_.folder)));
            return true;
        }
        if (k.key == ui::Key::F && k.ctrl) { focus_search_ = true; dirty = true; return true; }
        if (k.key == ui::Key::C && k.ctrl) { if (const std::vector<std::string> now = selected_paths(); !now.empty()) copied_ = now; return true; }
        if (k.key == ui::Key::V && k.ctrl) { paste(s); return true; }
        if (k.key == ui::Key::N && k.ctrl && k.shift && !searching() && !special()) { new_folder(s); return true; }
        return k.key == ui::Key::Delete || k.key == ui::Key::Backspace;  // the scene's Delete is not for a focused Project window
    }
    bool list_key(Session& s, const ui::KeyboardEvent& k) {
        if (stale()) return false;
        const bool asset = !primary_.empty() && !listed(primary_);
        if (k.key == ui::Key::Delete || (kMac && k.key == ui::Key::Backspace)) { if (asset || doc_for_key(s, primary_) != nullptr) remove(s); return true; }
        if (k.key == ui::Key::D && k.ctrl) { if (asset) duplicate(s); return true; }
        if (asset && (k.key == ui::Key::F2 || (kMac && k.key == ui::Key::Enter && !k.repeat))) { rename(primary_); return true; }
        if (common_key(s, k)) return true;
        if (k.key == ui::Key::Escape) { if (selection_.empty()) return false; selection_.clear(); primary_.clear(); tell(s); return true; }
        if (entries_.empty()) return false;
        if (k.key == ui::Key::A && k.ctrl) { select_range(0, entries_.size() - 1); primary_ = key_of(entries_.back()); anchor_ = key_of(entries_.front()); tell(s); return true; }
        const std::size_t at = entry_of(primary_), last = entries_.size() - 1;
        if ((k.key == ui::Key::Down && k.ctrl) || (k.key == ui::Key::Enter && !k.repeat)) { if (at != kNowhere) open(s, at); return true; }
        const std::size_t line = view_.thumbnails ? columns_ : 1, page = line * 10;
        std::size_t to = at;
        switch (k.key) {
            case ui::Key::Up: to = at == kNowhere ? last : at >= line ? at - line : at; break;
            case ui::Key::Down: to = at == kNowhere ? 0 : at + line <= last ? at + line : at; break;
            case ui::Key::Left: if (!view_.thumbnails) return false; to = at == kNowhere || at == 0 ? 0 : at - 1; break;
            case ui::Key::Right: if (!view_.thumbnails) return false; to = at == kNowhere ? 0 : std::min(last, at + 1); break;
            case ui::Key::Home: to = 0; break;
            case ui::Key::End: to = last; break;
            case ui::Key::PageUp: to = at == kNowhere || at < page ? 0 : at - page; break;
            case ui::Key::PageDown: to = at == kNowhere ? 0 : std::min(last, at + page); break;
            default: return false;
        }
        if (to != at) { pick(s, to, k.shift, false); list_reveal_ = true; }
        return true;
    }

    // ---- the selected asset beside the list ----
    void build_detail(Session& s, assets::Database* db, const std::shared_ptr<const assets::AssetRecord>& r, ui::Element& detail) {
        add_child(detail, "Label", "", "jage-title", r->path);
        add_child(detail, "Label", "", "jage-dim", "id " + r->id.str() + ", " + std::to_string(r->size) + " bytes, licence " + db->licence_for(r->path));
        if (const core::json::Value* rig = r->metadata.find("rig"); rig != nullptr && rig->find("line") != nullptr && rig->find("line")->type() == core::json::Type::String) {
            // a failing body is a warning, a skinned prop's line stays dim
            const auto flag = [&](const char* k) { const core::json::Value* x = rig->find(k); return x != nullptr && x->type() == core::json::Type::Bool && x->as_bool(); };
            add_child(detail, "Label", "assets-rig", !flag("ok") && flag("body") ? "jage-console--warning" : "jage-dim", rig->find("line")->as_string());
        }
        if (assets::is_texture_set_path(r->path) && !db->package_asset(r->path)) build_texture_set_fields(s, detail, r->path, [this] { dirty = true; });
        else if (r->kind == assets::Kind::Texture && r->imported && !db->package_asset(r->path)) {
            auto& open = add_child(detail, "Button", "slice-open", "", "Slice Sprites");
            open.on_click = [&s](ui::Element&) { (void)s.run("window.show", Value(core::json::Object{{"panel", Value("slicer")}})); };
        }
        if (const std::uint32_t at = index_->item(r->path); at != AssetIndex::kNone && !index_->items()[at].same_id.empty()) {
            add_child(detail, "Label", "assets-detail-same-id", "jage-console--warning", "The same id as " + joined(index_->items()[at].same_id));
            if (new_id_.empty()) add_child(detail, "Button", "assets-detail-new-id", "", "New Id...").on_click = [this, &s, path = r->path](ui::Element&) { open_new_id(s, path); };
        }
        for (const assets::SubAsset& sub : r->subassets) add_child(detail, "Label", "", "jage-dim", "  " + sub.name + " " + sub.id.str());
        if (const auto manifest = db->manifest_snapshot(); const assets::ManifestEntry* me = manifest->find(r->id)) for (const assets::SubAssetAlias& a : me->aliases) add_child(detail, "Label", "", "jage-dim", "  " + a.name + " " + a.id.str() + ", renamed " + a.of);
        if (db->package_asset(r->path)) add_child(detail, "Label", "package-read-only", "jage-hint", "Package asset (read-only)");
        if (const core::json::Value* told = r->metadata.find("warnings"); (r->kind == assets::Kind::Audio || assets::is_material_path(r->path)) && told != nullptr && told->type() == core::json::Type::Array)
            for (const core::json::Value& x : told->as_array()) add_child(detail, "Label", "assets-import-warning", "jage-selectable jage-console--warning", x.as_string());
        if (!r->error.empty()) {
            add_child(detail, "Label", "assets-error", "jage-console--warning", r->error);
            ui::Element& retry = add_child(detail, "Button", "assets-retry", "", "Import again");
            retry.on_click = [&s, id = r->id](ui::Element&) { if (assets::Database* d = s.assets()) { const auto hold = s.asset_lock(); d->retry(id); } };
        }
        ui::Element& actions = add_child(detail, "VisualElement", "", "jage-toolbar");
        if (r->kind == assets::Kind::Model) { ui::Element& place = add_child(actions, "Button", "assets-place", "", "Place in Scene"); const std::string path = r->path; place.on_click = [&s, path](ui::Element&) { (void)s.run("model.place", core::json::Value(core::json::Object{{"path", core::json::Value(path)}})); }; }
        if (!db->package_asset(r->path) && r->kind == assets::Kind::Model && !r->path.ends_with(".vox")) { ui::Element& blender = add_child(actions, "Button", "assets-open-blender", "", "Open in Blender"); const std::string path = r->path; blender.on_click = [&s, path](ui::Element&) { (void)s.run("blender.open", Value(core::json::Object{{"path", Value(path)}})); }; }
        if (!db->package_asset(r->path) && r->kind == assets::Kind::Audio) {
            // an audio asset's role: impulse_response makes it a convolution's response (asset.settings.set)
            const auto manifest = db->manifest_snapshot();
            const assets::ManifestEntry* me = manifest != nullptr ? manifest->find(r->id) : nullptr;
            const core::json::Value* role = me != nullptr ? me->settings.find("role") : nullptr;
            const bool ir = role != nullptr && role->type() == core::json::Type::String && role->as_string() == "impulse_response";
            ui::Element& box = add_child(detail, "VisualElement", "audio-import-settings", "jage-component");
            add_child(box, "Label", "", "jage-title", "Audio import settings");
            ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-grow", "Role");
            ui::Element& dd = add_child(row, "Dropdown", "audio-import-role", "");
            dd.set_attribute("choices", "none,impulse_response");
            dd.set_selected_index(ir ? 1 : 0);
            const std::string path = r->path;
            if (!ir) {
                const auto* keep = me != nullptr ? me->settings.find("keep_in_memory") : nullptr;
                ui::Element& toggle = add_child(box, "Toggle", "audio-keep-in-memory", "", "Keep in Memory");
                toggle.set_checked(keep != nullptr && keep->type() == core::json::Type::Bool && keep->as_bool());
                toggle.on_change = [&s, path, this](ui::Element& e) {
                    (void)s.run("asset.settings.set", Value(core::json::Object{{"path", Value(path)}, {"field", Value("keep_in_memory")}, {"value", Value(e.checked())}}));
                    dirty = true;
                };
            }
            dd.on_change = [&s, path, this](ui::Element& e) {
                (void)s.run("asset.settings.set", core::json::Value(core::json::Object{{"path", core::json::Value(path)}, {"field", core::json::Value("role")}, {"value", core::json::Value(e.selected_index() == 1 ? "impulse_response" : "none")}}));
                dirty = true;
            };
        }
        if (!db->package_asset(r->path) && r->kind == assets::Kind::Model) {
            // a model's normal, tangent, unit and axis import settings (commands asset.settings, asset.settings.set)
            const CommandResult* const now = settings_read_.now(s, "asset.settings", core::json::Value(core::json::Object{{"path", core::json::Value(r->path)}}), model_turn(*db, *r), [this] { dirty = true; });
            if (now == nullptr) add_child(detail, "Label", "model-settings-reading", "jage-hint", "Reading " + r->path);
            const CommandResult ms = now != nullptr ? *now : CommandResult::fail({});
            const core::json::Value* eff = ms.ok ? ms.value.find("model") : nullptr;
            if (eff != nullptr) {
                ui::Element& box = add_child(detail, "VisualElement", "model-import-settings", "jage-component");
                add_child(box, "Label", "", "jage-title", "Model import settings");
                const std::string path = r->path;
                struct Choice { const char* key; const char* label; const char* choices; };
                static constexpr Choice kChoices[] = {{"faces", "Faces", "file,match_normals"}, {"normals", "Normals", "import,calculate,none"}, {"normal_weighting", "Normal weighting", "unweighted,area,angle,area_and_angle"},
                                                      {"smoothing", "Smoothing source", "prefer_groups,groups,angle,none"}, {"tangents", "Tangents", "import,calculate,none"},
                                                      {"unit", "File unit", "file,m,cm,mm,in,ft"}, {"axes", "Axes", "file,y_up,z_up"},
                                                      {"textures", "Material textures", "import,skip"},
                                                      {"rig", "Rig profile", "auto,humanoid,humanoid-24,quadruped,none"}, {"contacts", "Contacts", "off,find,solve"}};
                for (const Choice& c : kChoices) {
                    ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
                    add_child(row, "Label", "", "jage-grow", c.label);
                    ui::Element& dd = add_child(row, "Dropdown", std::string("model-import-") + c.key, "");
                    dd.set_attribute("choices", c.choices);
                    const std::string current = eff->find(c.key) != nullptr ? eff->find(c.key)->as_string() : std::string();
                    std::vector<std::string> names;
                    std::string scratch;
                    std::string_view rest = c.choices;
                    for (std::string_view text; ui::next_choice(rest, text, scratch);) {
                        if (text == current) dd.set_selected_index(names.size());
                        names.emplace_back(text);
                    }
                    const std::string setting = c.key;
                    dd.on_change = [&s, path, setting, names, this](ui::Element& e) {
                        if (e.selected_index() >= names.size()) return;
                        (void)s.run("asset.settings.set", core::json::Value(core::json::Object{{"path", core::json::Value(path)}, {"field", core::json::Value(setting)}, {"value", core::json::Value(names[e.selected_index()])}}));
                        dirty = true;
                    };
                }
                if (std::ranges::any_of(r->subassets, [](const assets::SubAsset& x) { return x.name.starts_with("mesh:"); }))
                    build_impostor_switch(s, detail, ImpostorPlace{path, {}}, eff->find("impostor") != nullptr && eff->find("impostor")->as_string() == "whole");
                ui::Element& levels = add_child(box, "Toggle", "model-import-generate_lods", "", "Generate LODs");
                levels.set_checked(eff->find("generate_lods") == nullptr || eff->find("generate_lods")->as_bool());
                levels.on_change = [&s, path, this](ui::Element& e) {
                    (void)s.run("asset.settings.set", Value(core::json::Object{{"path", Value(path)}, {"field", Value("generate_lods")}, {"value", Value(e.checked())}}));
                    dirty = true;
                };
                struct Number { const char* key; const char* label; const char* fallback; };
                static constexpr Number kNumbers[] = {{"smoothing_angle", "Smoothing angle", "60"}, {"scale_factor", "Scale factor", "1"}, {"sample_rate", "Sample rate (0 follows source)", "0"}};
                for (const Number& num : kNumbers) {
                    ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
                    ui::Element& lbl = add_child(row, "Label", "", "jage-grow", num.label);
                    lbl.set_picking(true);
                    ui::Element& input = add_child(row, "TextField", std::string("model-import-") + num.key, "");
                    input.set_attribute("is-delayed", "true");
                    const double cur = eff->find(num.key) != nullptr ? eff->find(num.key)->as_double() : std::strtod(num.fallback, nullptr);
                    input.set_text(eff->find(num.key) != nullptr ? core::json::write(*eff->find(num.key)) : std::string(num.fallback));
                    const std::string setting = num.key;
                    input.on_change = [&s, path, setting, cur, this](ui::Element& e) {
                        double v = 0;
                        if (!ui::eval_number_expression(e.text(), cur, v)) return;
                        (void)s.run("asset.settings.set", core::json::Value(core::json::Object{{"path", core::json::Value(path)}, {"field", core::json::Value(setting)}, {"value", core::json::Value(v)}}));
                        dirty = true;
                    };
                    struct ImportScrub { bool active = false; float last_x = 0; double value = 0; };
                    auto scrub = std::make_shared<ImportScrub>();
                    lbl.on_pointer = [&s, path, setting, cur, scrub, this](ui::Element&, const ui::PointerEventRef& ev) {
                        if (ev.kind == "down") { *scrub = {true, ev.x, cur}; return; }
                        if (ev.kind == "up" || ev.kind == "cancel") { scrub->active = false; return; }
                        if (ev.kind == "move" && scrub->active) {
                            scrub->value += static_cast<double>(ev.x - scrub->last_x) * (ev.shift ? 1.0 : 0.1);
                            scrub->last_x = ev.x;
                            (void)s.run("asset.settings.set", core::json::Value(core::json::Object{{"path", core::json::Value(path)}, {"field", core::json::Value(setting)}, {"value", core::json::Value(setting == "sample_rate" ? std::round(scrub->value) : scrub->value)}}));
                            dirty = true;
                        }
                    };
                }
                // each take: loop (auto: a cycle loops), root travel, loop pose, cycle offset, root motion bakes, speed; asset.settings.set of clips.<take>
                const core::json::Value clips = eff->find("clips") != nullptr ? *eff->find("clips") : core::json::Value(core::json::Object{});
                const auto set_take = [&s, path, this](const std::string& take, const std::string& key, const core::json::Value& v) {
                    const CommandResult res = s.run("asset.settings.set", core::json::Value(core::json::Object{{"path", core::json::Value(path)}, {"field", core::json::Value("clips." + take)}, {"value", core::json::Value(core::json::Object{{key, v}})}}));
                    if (!res.ok) s.log(core::Severity::Warning, "editor", res.error);
                    dirty = true;
                };
                if (ms.value.find("takes") != nullptr)
                    for (const core::json::Value& c : ms.value.find("takes")->as_array()) {
                        const std::string take = c.find("name")->as_string();
                        const core::json::Value* mine = clips.find(take);
                        const auto take_field = [&](const char* k) { return mine != nullptr ? mine->find(k) : nullptr; };
                        add_child(box, "Label", "", "jage-dim", "Take " + take + ": " + (c.find("decision") != nullptr ? c.find("decision")->as_string() : std::string()));
                        ui::Element& rate_row = add_child(box, "VisualElement", "", "jage-row");
                        add_child(rate_row, "Label", "", "jage-grow", "Sample rate");
                        ui::Element& rate = add_child(rate_row, "TextField", "model-take-sample_rate-" + take, "");
                        rate.set_attribute("is-delayed", "true");
                        rate.set_attribute("placeholder", "Model");
                        const auto* own_rate = take_field("sample_rate");
                        if (own_rate) rate.set_text(core::json::write(*own_rate));
                        const double effective = c.find("sample_rate")->as_double();
                        const std::string& origin = c.find("sample_rate_source")->as_string();
                        char text[32];
                        std::snprintf(text, sizeof text, "%.5g", effective);
                        add_child(rate_row, "Label", "model-take-rate-origin-" + take, "jage-dim",
                                  std::string(text) + (origin == "frame_limit" ? ", frame limit" : ", from the " + origin));
                        rate.on_change = [set_take, take, effective](ui::Element& e) {
                            double v = 0;
                            if (e.text().empty()) set_take(take, "sample_rate", core::json::Value());
                            else if (ui::eval_number_expression(e.text(), effective, v)) set_take(take, "sample_rate", core::json::Value(v));
                        };
                        ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
                        add_child(row, "Label", "", "jage-grow", "Loop");
                        ui::Element& loop = add_child(row, "Dropdown", "model-take-loop-" + take, "");
                        loop.set_attribute("choices", "auto,on,off");
                        const core::json::Value* l = take_field("loop");
                        loop.set_selected_index(l == nullptr || l->type() != core::json::Type::Bool ? 0u : l->as_bool() ? 1u : 2u);
                        loop.on_change = [set_take, take](ui::Element& e) { const std::size_t i = e.selected_index(); set_take(take, "loop", i == 0 ? core::json::Value("auto") : core::json::Value(i == 1)); };
                        ui::Element& travel_row = add_child(box, "VisualElement", "", "jage-row");
                        add_child(travel_row, "Label", "", "jage-grow", "Root travel");
                        ui::Element& travel = add_child(travel_row, "Dropdown", "model-take-root-travel-" + take, "");
                        travel.set_attribute("choices", "in_place,root_motion");
                        const core::json::Value* rt = take_field("root_travel");
                        travel.set_selected_index(rt != nullptr && rt->type() == core::json::Type::String && rt->as_string() == "root_motion" ? 1u : 0u);
                        travel.on_change = [set_take, take](ui::Element& e) { set_take(take, "root_travel", core::json::Value(e.selected_index() == 1 ? "root_motion" : "in_place")); };
                        static constexpr std::string_view kTakeContacts[] = {"as the model", "off", "find", "solve"};
                        ui::Element& contacts_row = add_child(box, "VisualElement", "", "jage-row");
                        add_child(contacts_row, "Label", "", "jage-grow", "Contacts");
                        ui::Element& contacts = add_child(contacts_row, "Dropdown", "model-take-contacts-" + take, "");
                        contacts.set_attribute("choices", "as the model,off,find,solve");
                        const core::json::Value* kept = take_field("contacts");
                        const auto* const at = kept != nullptr && kept->type() == core::json::Type::String ? std::ranges::find(kTakeContacts, kept->as_string()) : std::begin(kTakeContacts);
                        contacts.set_selected_index(at != std::end(kTakeContacts) ? static_cast<std::size_t>(at - std::begin(kTakeContacts)) : 0u);
                        contacts.on_change = [set_take, take](ui::Element& e) { const std::size_t i = e.selected_index(); set_take(take, "contacts", i == 0 || i >= std::size(kTakeContacts) ? core::json::Value() : core::json::Value(std::string(kTakeContacts[i]))); };
                        ui::Element& flags = add_child(box, "VisualElement", "", "jage-row");
                        static constexpr std::pair<const char*, const char*> kFlags[] = {{"loop_pose", "Loop pose"}, {"bake_rotation", "Bake rotation"}, {"bake_height", "Bake height"}, {"bake_xz", "Bake XZ"}};
                        for (const auto& [key, label] : kFlags) {
                            ui::Element& t = add_child(flags, "Toggle", "model-take-" + std::string(key) + "-" + take, "", label);
                            const core::json::Value* x = take_field(key);
                            t.set_checked(x != nullptr && x->type() == core::json::Type::Bool && x->as_bool());
                            t.on_change = [set_take, take, k = std::string(key)](ui::Element& e) { set_take(take, k, core::json::Value(e.checked())); };
                        }
                        static constexpr std::pair<const char*, const char*> kNums[] = {{"cycle_offset", "Cycle offset"}, {"speed", "Speed"}};
                        for (const auto& [key, label] : kNums) {
                            ui::Element& r2 = add_child(box, "VisualElement", "", "jage-row");
                            ui::Element& lbl = add_child(r2, "Label", "", "jage-grow", label);
                            lbl.set_picking(true);
                            ui::Element& input = add_child(r2, "TextField", "model-take-" + std::string(key) + "-" + take, "");
                            input.set_attribute("is-delayed", "true");
                            const core::json::Value* x = take_field(key);
                            const double cur = x != nullptr ? x->as_double() : (std::string_view(key) == "speed" ? 1.0 : 0.0);
                            input.set_text(x != nullptr ? core::json::write(*x) : std::string(std::string_view(key) == "speed" ? "1" : "0"));
                            input.on_change = [set_take, take, cur, k = std::string(key)](ui::Element& e) {
                                double v = 0;
                                if (ui::eval_number_expression(e.text(), cur, v)) set_take(take, k, core::json::Value(v));
                            };
                            struct TakeScrub { bool active = false; float last_x = 0; double value = 0; };
                            auto scrub = std::make_shared<TakeScrub>();
                            lbl.on_pointer = [set_take, take, cur, scrub, k = std::string(key)](ui::Element&, const ui::PointerEventRef& ev) {
                                if (ev.kind == "down") { *scrub = {true, ev.x, cur}; return; }
                                if (ev.kind == "up" || ev.kind == "cancel") { scrub->active = false; return; }
                                if (ev.kind == "move" && scrub->active) {
                                    scrub->value += static_cast<double>(ev.x - scrub->last_x) * (ev.shift ? 0.5 : 0.05);
                                    scrub->last_x = ev.x;
                                    set_take(take, k, core::json::Value(scrub->value));
                                }
                            };
                        }
                    }
            }
        }
        if (r->kind == assets::Kind::Model) {
            const CommandResult* const now = report_read_.now(s, "asset.report", core::json::Value(core::json::Object{{"path", core::json::Value(r->path)}}), model_turn(*db, *r), [this] { dirty = true; });
            const CommandResult rep = now != nullptr ? *now : CommandResult::fail("Reading " + r->path);
            ui::Element& box = add_child(detail, "VisualElement", "jage-model-import-report", "jage-component");
            add_child(box, "Label", "", "jage-title", "Import report");
            if (now == nullptr) add_child(box, "Label", "", "jage-hint", rep.error);
            else if (!rep.ok) add_child(box, "Label", "", "jage-console--error", rep.error);
            const auto line = [&](const std::string& text, const char* cls = "jage-dim") { add_child(box, "Label", "", cls, text); };
            const auto num = [](const core::json::Value& v) { char b[32]; std::snprintf(b, sizeof b, "%.3g", v.as_double()); return std::string(b); };
            const auto field = [](const core::json::Value& value, std::string_view key) -> const core::json::Value& {
                static const core::json::Value empty;
                const auto* item = value.find(key);
                return item ? *item : empty;
            };
            const auto& size = field(field(rep.value, "bounds"), "size").as_array();
            if (size.size() == 3) line("size " + num(size[0]) + " x " + num(size[1]) + " x " + num(size[2]) + " m");
            if (const auto* d = rep.value.find("declared")) {
                const auto& rate = field(*d, "frame_rate");
                line("file: up " + field(*d, "up").as_string() + ", front " + field(*d, "front").as_string() + ", " +
                     num(field(*d, "unit_metres")) + " m per unit" + (rate.as_double() > 0 ? ", " + num(rate) + " fps" : std::string()));
            }
            if (const auto* settings = rep.value.find("applied"))
                line("applied: unit " + field(*settings, "unit").as_string() + ", axes " + field(*settings, "axes").as_string() +
                     ", scale " + num(field(*settings, "scale_factor")));
            if (const auto* levels = rep.value.find("generate_lods")) line(levels->as_bool() ? "Generate LODs: on" : "Generate LODs: off (source level only)");
            const auto& report_meshes = field(rep.value, "meshes").as_array();
            for (const auto& x : report_meshes)
                line("mesh " + field(x, "name").as_string() + ": " + std::to_string(field(x, "triangles").as_int()) + " triangles");
            const auto& report_skins = field(rep.value, "skins").as_array();
            for (const auto& x : report_skins)
                line("skin " + field(x, "name").as_string() + ": " + std::to_string(field(x, "bones").as_int()) + " bones");
            const auto& report_clips = field(rep.value, "clips").as_array();
            for (const auto& x : report_clips)
                line("clip " + field(x, "name").as_string() + ": " + num(field(x, "length")) + " s" +
                     (x.find("key_rate") ? ", keys at " + num(field(x, "key_rate")) + " fps" : std::string()));
            const auto& report_textures = field(rep.value, "textures").as_array();
            for (const auto& x : report_textures) {
                const auto& file = field(x, "file").as_string();
                line("texture " + field(x, "texture").as_string() + ": " + (file.empty() ? "not found" : file),
                     file.empty() ? "jage-console--warning" : "jage-dim");
            }
            const auto& report_issues = field(rep.value, "issues").as_array();
            for (const auto& x : report_issues) line(x.as_string(), "jage-console--warning");
            if (rep.value.find("reversed_meshes") != nullptr && !db->package_asset(r->path)) {
                ui::Element& turn = add_child(box, "Button", "model-turn-faces", "", "Turn the faces outwards");
                turn.set_attribute("tooltip", "Sets the import setting Faces to match_normals and imports the model again");
                const std::string path = r->path;
                turn.on_click = [&s, path, this](ui::Element&) {
                    (void)s.run("asset.settings.set", core::json::Value(core::json::Object{{"path", core::json::Value(path)}, {"field", core::json::Value("faces")}, {"value", core::json::Value("match_normals")}}));
                    dirty = true;
                };
            }
        }
        if (!db->package_asset(r->path) && r->path.ends_with(".material.json")) {
            // a material is edited in the Inspector (material.inspect), with its texture slots
            ui::Element& inspect_button = add_child(detail, "Button", "material-inspect", "", s.inspected_material == r->path ? "Shown in the Inspector" : "Show in the Inspector");
            const std::string material_path = r->path;
            inspect_button.on_click = [&s, material_path](ui::Element&) { (void)s.run("material.inspect", core::json::Value(core::json::Object{{"path", core::json::Value(material_path)}})); };
        }
        if (!db->package_asset(r->path) && r->path.ends_with(".volume.json")) {
            ui::Element& inspect_button = add_child(detail, "Button", "volume-inspect", "", s.inspected_volume == r->path ? "Shown in the Inspector" : "Show in the Inspector");
            const std::string volume_path = r->path;
            inspect_button.on_click = [&s, volume_path](ui::Element&) { (void)s.run("volume.inspect", core::json::Value(core::json::Object{{"path", core::json::Value(volume_path)}})); };
        }
        if (!db->package_asset(r->path) && r->path.ends_with(".physicsmaterial.json")) {
            // a physics material's three fields; each edit is physics.material.define, one undo step
            physics::MaterialValues v;
            std::string surface, why, file;
            std::vector<std::uint8_t> bytes;
            const bool read = assets_path(s, "path", r->path, file, why) && platform::read_file(file, bytes) &&
                              physics::parse_physics_material(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, surface, why);
            ui::Element& props = add_child(detail, "VisualElement", "physics-material-properties", "jage-component");
            add_child(props, "Label", "", "jage-title", "Physics Material");
            if (!read) add_child(props, "Label", "physics-material-error", "jage-hint", why.empty() ? "the document does not read" : why);
            const std::string path = "assets/" + r->path;
            const auto row = [&](const char* name, const char* label, const char* tip, const std::string& text, bool number) {
                ui::Element& line = add_child(props, "VisualElement", "", "jage-field");
                add_child(line, "Label", "", "jage-field__label", label);
                ui::Element& field = add_child(line, "TextField", std::string("physics-material-") + name, "jage-field__value jage-grow", text);
                field.set_attribute("tooltip", tip);
                field.set_attribute("is-delayed", "true");
                field.set_enabled(read);
                field.on_change = [&s, path, key = std::string(name), number](ui::Element& e) {
                    core::json::Object args{{"path", Value(path)}};
                    const std::string text = e.text();
                    if (!number) args.emplace_back(key, Value(text));
                    else {
                        char* end = nullptr;
                        const double n = std::strtod(text.c_str(), &end);
                        if (end == text.c_str()) return;
                        args.emplace_back(key, Value(n));
                    }
                    (void)s.run("physics.material.define", Value(std::move(args)));
                };
            };
            row("surface", "Surface", "the surface name the surface table plays for this material (metal, wood, grass ...)", surface, false);
            // the audio.surface picker: the surfaces of the project's surface tables
            if (const std::vector<std::string> surfaces = project_surfaces(s); !surfaces.empty()) {
                ui::Element& line = add_child(props, "VisualElement", "", "jage-field");
                add_child(line, "Label", "", "jage-field__label", "");
                std::vector<std::string> choices{""};
                choices.insert(choices.end(), surfaces.begin(), surfaces.end());
                std::string list;
                for (const std::string& c : choices) list += (list.empty() ? "" : ",") + (c.empty() ? std::string("(pick a surface)") : c);
                ui::Element& pick = add_child(line, "Dropdown", "physics-material-surface-pick", "jage-field__value jage-grow");
                pick.set_attribute("choices", list);
                pick.set_attribute("tooltip", "pick a surface of the project's surface table");
                pick.set_selected_index(static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, std::find(choices.begin(), choices.end(), surface) - choices.begin()) % static_cast<std::ptrdiff_t>(choices.size())));
                pick.set_enabled(read);
                pick.on_change = [&s, path, choices](ui::Element& e) {
                    if (e.selected_index() == 0 || e.selected_index() >= choices.size()) return;
                    (void)s.run("physics.material.define", Value(core::json::Object{{"path", Value(path)}, {"surface", Value(choices[e.selected_index()])}}));
                };
            }
            row("friction", "Friction", "0 to 10; two colliders combine as the square root of the product", core::json::shortest_number(v.friction), true);
            row("restitution", "Restitution", "0 to 1; the larger of the two colliders' applies", core::json::shortest_number(v.restitution), true);
        }
        if (!db->package_asset(r->path) && r->path.ends_with(".diffusion.json")) {
            const CommandResult d = s.run("diffusion.get", core::json::Value(core::json::Object{{"path", core::json::Value(r->path)}}));
            const schema::Type* type = d.ok && d.value.find("schema") != nullptr ? schema::find_type(d.value.find("schema")->as_string()) : nullptr;
            if (type != nullptr) {
                ui::Element& props = add_child(detail, "VisualElement", "diffusion-profile-properties", "jage-component");
                add_child(props, "Label", "", "jage-title", "Diffusion Profile");
                const std::string path = r->path;
                const FieldCommit commit = [&s, path](const FieldRef& f, const core::json::Value& v, bool) {
                    (void)s.run("diffusion.set", core::json::Value(core::json::Object{{"path", core::json::Value(path)}, {"field", core::json::Value(f.path)}, {"value", v}}));
                };
                build_component_widgets(props, *type, "diffusion", *d.value.find("properties"), nullptr, commit);
            } else add_child(detail, "Label", "", "jage-hint", d.ok ? "diffusion profile schema type not registered" : d.error);
        }
        ui::Element& reveal = add_child(actions, "Button", "", "", "Reveal");
        reveal.on_click = [&s, path = r->path](ui::Element&) { (void)s.run("asset.reveal", Value(core::json::Object{{"path", Value(path)}})); };
    }
    void open_asset_source(Session& s, const std::string& path) {
        std::string full, error;
        if (assets::Database* db = s.assets(); db != nullptr && assets::project_file(*db->resolved_root(), path, full, error)) (void)s.run("script.open", Value(core::json::Object{{"file", Value(full)}}));
        else s.log(core::Severity::Warning, "assets", error);
    }
    const AssetIndex* index_ = nullptr;
    AssetView view_;
    std::vector<Entry> entries_;
    std::vector<TreeRow> tree_;
    std::vector<std::string> scripts_, prefabs_;
    HeldRead<Listing> script_read_, prefab_read_;
    FileLooks looks_;
    int script_turn_ = 0, prefab_turn_ = 0;
    std::string script_made_;  // the script a row just made
    HeldAnswer settings_read_, report_read_;
    std::string renaming_, new_name_;   // key_of the entry whose name is a field now
    std::vector<std::string> users_of_;  // Find References ran for these
    bool searching_users_ = false;
    AssetUsers users_;
    std::vector<assets::IdClash> clashes_;  // the ids two files give, as this panel was built
    std::string new_id_;                    // New Id is open for this file
    std::set<std::string> new_id_chosen_;   // the documents that go to the new id
    bool searching_new_id_ = false;
    SharedIdUsers new_id_users_;
    std::vector<std::string> copied_;   // Cmd+C took these; Cmd+V copies them into the open folder
    std::uint64_t built_project_ = 0;   // the project's revision this panel was built at
    std::shared_ptr<const assets::AssetRecord> detail_;  // what the details beside the list were built from, with its import settings
    std::string detail_settings_;
    bool rows_moved_ = false;           // tell_rows(): the rows in view are bound again without a build
    std::set<std::string> selection_;   // key_of the selected entries
    std::string primary_, anchor_;      // the last one picked, and where a shift range starts
    std::string filter_, kind_, entries_key_, seen_selection_, typed_;
    std::int64_t typed_at_ = 0;
    std::size_t columns_ = 0;
    bool splitting_ = false, to_top_ = false, list_reveal_ = false, tree_reveal_ = false, focus_search_ = false, focus_name_ = false;
    std::size_t sources_left_ = 0;  // of the project's, as the window shows them
    std::uint64_t built_schema_revision_ = 0, built_index_ = 0;
    std::uint64_t reveals_ = 0;  // the asset.show count the window last opened for
    NewScriptPrompt prompt_;
    bool create_menu_ = false;  // the + menu is open
    NewUiPrompt ui_prompt_;
    NewAssetPrompt asset_prompt_;
    DoubleClick clicks_;
};

std::string trim_copy(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) sv.remove_suffix(1);
    return std::string(sv);
}

CommandResult cmd_library_import(Session& s, const CommandArgs& args) {
    const auto root = s.resolved_root();
    if (root == nullptr) return CommandResult::fail("no project is open");
    std::string url = trim_copy(args.str("url"));
    const std::string name = trim_copy(args.str("name"));
    const std::string rev = trim_copy(args.str("revision"));
    const std::string sha256 = trim_copy(args.str("sha256"));
    if (url.empty() || name.empty()) return CommandResult::fail("library.import needs url and name");
    std::string error;
    if (!url.starts_with("http://") && !url.starts_with("https://")) {
        std::string folder;
        if (!caller_path(s, "url", url, Reach::Read, folder, error)) return CommandResult::fail(error);
        url = std::move(folder);
    }
    return answer_beside(s, args, "Import " + name + " from the library", [root, url, name, rev, sha256] {
        assets::PackHeader h;
        std::string why;
        if (!assets::library_import(url, name, rev, *root, h, why, sha256)) return CommandResult::fail(why);
        return CommandResult::success(Value(core::json::Object{{"name", Value(h.name)}, {"revision", Value(h.revision)}, {"licence", Value(h.licence)}, {"sha256", Value(h.sha256)},
                                                               {"files", Value(static_cast<std::int64_t>(h.entries.size()))}, {"library", Value(url)}}));
    }, [](Session& to, CommandResult r) {
        if (r.ok) to.log(core::Severity::Info, "assets", "imported " + r.value.find("name")->as_string() + " " + r.value.find("revision")->as_string());
        else to.log(core::Severity::Warning, "assets", r.error);
        return r;
    });
}

constexpr CommandParam kLibraryImportParams[] = {
    {"url", "string", "Library folder or URL", true},
    {"name", "string", "Pack name to import", true},
    {"revision", "string", "Pack revision (empty for newest)", false},
    {"sha256", "string", "Pinned pack SHA-256 hex (required for plain http to another machine)", false},
};

class LibraryPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "library"; }
    void build(Session& s, ui::Element& root) override {
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& url = add_child(bar, "TextField", "library-url", "jage-grow", url_);
        url.set_attribute("is-delayed", "true");
        url.set_attribute("placeholder", "library url or folder");
        url.on_change = [this](ui::Element& e) { url_ = trim_copy(e.text()); status_.clear(); ++turn_; dirty = true; };
        ui::Element& pin_bar = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& pin = add_child(pin_bar, "TextField", "library-sha256", "jage-grow", sha256_);
        pin.set_attribute("is-delayed", "true");
        pin.set_attribute("placeholder", "pinned pack SHA-256 (for plain http)");
        pin.on_change = [this](ui::Element& e) { const bool was_empty = sha256_.empty(); sha256_ = trim_copy(e.text()); status_.clear(); if (!url_.empty() && !assets::library_url_trusted(url_) && was_empty != sha256_.empty()) ++turn_; dirty = true; };
        const bool refused = !url_.empty() && !assets::library_url_trusted(url_) && sha256_.empty();
        const Listed* const listed = url_.empty() || refused ? nullptr : list_.now(s, url_, std::to_string(turn_), [url = url_] {
            Listed out;
            if (!assets::library_list(url, out.entries, out.error)) out.entries.clear();
            return out;
        }, [this] { dirty = true; });
        const std::string error = refused ? assets::library_plain_http_refusal(url_) : listed != nullptr ? listed->error : std::string();
        if (!error.empty()) add_child(root, "Label", "library-error", "jage-console--warning", error);
        if (!status_.empty()) add_child(root, "Label", "library-status", status_is_error_ ? "jage-console--warning" : "jage-hint", status_);
        ui::Element& list = add_child(root, "ScrollView", "library-list", "jage-grow");
        if (listed != nullptr) for (const assets::IndexEntry& e : listed->entries) {
            ui::Element& row = add_child(list, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-grow", e.name + " " + e.revision);
            add_child(row, "Label", "", "jage-dim", e.licence);
            ui::Element& import = add_child(row, "Button", "library-import-" + e.name, "", "Import");
            const std::string name = e.name, rev = e.revision;
            import.on_click = [&s, this, name, rev](ui::Element&) {
                core::json::Object o;
                o.emplace_back("url", Value(url_));
                o.emplace_back("name", Value(name));
                o.emplace_back("revision", Value(rev));
                if (!sha256_.empty()) o.emplace_back("sha256", Value(sha256_));
                status_is_error_ = false;
                status_ = "importing " + name + " " + rev;
                dirty = true;
                when_answered(s, s.run("library.import", Value(std::move(o))), [this, name, rev](Session&, const CommandResult& r) {
                    status_is_error_ = !r.ok;
                    status_ = r.ok ? ("imported " + name + " " + rev) : r.error;
                    dirty = true;
                });
            };
        }
        if (error.empty() && (listed == nullptr || listed->entries.empty())) add_child(list, "Label", "", "jage-hint", list_.reading() ? "Reading the library" : "enter a library url");
    }
private:
    struct Listed { std::vector<assets::IndexEntry> entries; std::string error; };
    HeldRead<Listed> list_;
    std::uint64_t turn_ = 0;  // of the library: another one asks again
    std::string url_, sha256_, status_;
    bool status_is_error_ = false;
};

class SettingsPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "settings"; }
    void tick(Session& s, ui::Element& root, float) override {
        if (schema::registration_revision() != built_schema_revision_) dirty = true;
        if (show_rendering_) rendering_.tick(s, root);
    }
    void build(Session& s, ui::Element& container) override {
        built_schema_revision_ = schema::registration_revision();
        PickerScope pickers(*this, s, {});
        auto& nav = add_child(container, "VisualElement", "", "jage-panelbar");
        auto& general = add_child(nav, "Button", "settings-general", "jage-tab", "Project");
        general.toggle_class("jage-tab--active", !show_rendering_);
        general.on_click = [this](ui::Element&) { show_rendering_ = false; dirty = true; };
        auto& rendering = add_child(nav, "Button", "settings-rendering", "jage-tab", "Rendering");
        rendering.toggle_class("jage-tab--active", show_rendering_);
        rendering.on_click = [this](ui::Element&) { show_rendering_ = true; dirty = true; };
        if (s.has_project() && show_rendering_) { rendering_.build(s, container, *this); return; }
        auto& root = add_child(container, "ScrollView", "settings-scroll", "jage-rendering__scroll");
        if (!s.has_project()) { add_child(root, "Label", "", "jage-hint", "No project"); return; }
        scene::Project& p = *s.project();
        add_child(root, "Label", "", "jage-title", "Project " + p.title());
        for (const scene::Profile& prof : p.profiles()) { ui::Element& row = add_child(root, "VisualElement", "", "jage-row"); add_child(row, "Label", "", "jage-grow", "profile " + prof.name); add_child(row, "Label", "", "jage-dim", core::json::write(prof.settings)); }
        fill_code_editor_list(s, add_child(root, "Dropdown", "settings-ide", ""));
        add_picture_settings(s, root);
        ui::Element& undo_row = add_child(root, "VisualElement", "settings-undo-row", "jage-row");
        add_child(undo_row, "Label", "", "jage-dim", "Undo memory");
        ui::Element& undo = add_child(undo_row, "Dropdown", "settings-undo", "jage-grow");
        undo.set_attribute("tooltip", "What the undo steps of all open documents may keep; over it the oldest go, the newest 100 stay");
        static constexpr std::size_t kUndoGigabytes[] = {1, 2, 4, 8, 16};
        const bool listed = std::ranges::any_of(kUndoGigabytes, [&](std::size_t g) { return g * 1024 == s.undo_megabytes; });
        std::string undo_choices;
        for (const std::size_t g : kUndoGigabytes) undo_choices += (undo_choices.empty() ? "" : ",") + std::to_string(g) + " GB";
        if (!listed) undo_choices += "," + std::to_string(s.undo_megabytes) + " MB";
        undo.set_attribute("choices", undo_choices);
        undo.set_selected_index(std::size(kUndoGigabytes));
        for (std::size_t i = 0; i < std::size(kUndoGigabytes); ++i) if (kUndoGigabytes[i] * 1024 == s.undo_megabytes) undo.set_selected_index(i);
        undo.on_change = [&s](ui::Element& e) {
            if (const std::size_t i = e.selected_index(); i < std::size(kUndoGigabytes)) (void)s.run("edit.undo_limit", Value(core::json::Object{{"megabytes", Value(static_cast<std::int64_t>(kUndoGigabytes[i] * 1024))}}));
        };
        add_renderer_feature_settings(s, root);
        ui::Element& docs = add_child(root, "Label", "", "jage-dim", "documents: " + std::to_string(p.documents().size()));
        (void)docs;
        // What every run starts with; each field is a project.set
        ui::Element& game_box = add_child(root, "VisualElement", "settings-game", "jage-component");
        add_child(add_child(game_box, "VisualElement", "", "jage-component__title"), "Label", "", "jage-grow jage-title", "Game");
        {
            ui::Element& row = add_child(game_box, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-dim", "Default View");
            ui::Element& view = add_child(row, "Dropdown", "settings-game-view", "jage-grow");
            view.set_attribute("choices", "3D,2D");
            view.set_attribute("tooltip", "Whether new scenes open in 2D with a 2D camera and put 2D first under Create");
            view.set_selected_index(project_view_is_2d(s) ? 1 : 0);
            view.on_change = [&s, this](ui::Element& e) {
                (void)s.run("project.set", Value(core::json::Object{{"field", Value("view")}, {"value", Value(e.selected_index() == 1 ? "2d" : "3d")}}));
                dirty = true;
            };
        }
        std::uint32_t width = 0, height = 0;
        project_size(s, width, height);
        const std::tuple<const char*, const char*, const char*, std::uint32_t> numbers[] = {
            {"base_rate_hz", "Steps a Second", "How often the game's simulation steps in a second; the next Play runs with it", scene::project_base_rate(p, sim::kDefaultBaseHz)},
            {"default_width", "Window Width", "The width of the game's window in points", width},
            {"default_height", "Window Height", "The height of the game's window in points", height},
            {"triangle_budget", "Triangle Budget", "Triangles for all cameras and shadow views per frame. Zero turns the budget off.", project_triangle_budget(s)}};
        for (const auto& [field, label, tip, now] : numbers) {
            ui::Element& row = add_child(game_box, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-dim", label);
            ui::Element& number = add_child(row, "TextField", "settings-game-" + std::string(field), "jage-grow", std::to_string(now));
            number.set_attribute("is-delayed", "true");
            number.set_attribute("tooltip", tip);
            number.on_change = [&s, this, field](ui::Element& e) {
                const std::string text = e.text();
                std::int64_t value = 0;
                const auto [end, bad] = std::from_chars(text.data(), text.data() + text.size(), value);
                if (bad != std::errc{} || end != text.data() + text.size()) value = -1;  // the command names what it takes
                (void)s.run("project.set", Value(core::json::Object{{"field", Value(field)}, {"value", Value(value)}}));
                dirty = true;
            };
        }
        // Application settings: player.version edited through app.set, showing Apple's short version rule when invalid
        ui::Element& app_box = add_child(root, "VisualElement", "settings-app", "jage-component");
        ui::Element& app_title = add_child(app_box, "VisualElement", "", "jage-component__title");
        add_child(app_title, "Label", "", "jage-grow jage-title", "Application");
        build::AppSettings app;
        std::string app_error;
        if (build::read_app_settings(p.settings(), p.name(), app, app_error)) {
            ui::Element& row = add_child(app_box, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-dim", "Version");
            ui::Element& ver = add_child(row, "TextField", "settings-app-version", "jage-grow", app.version);
            ver.set_attribute("is-delayed", "true");
            ver.on_change = [&s, this](ui::Element& e) {
                core::json::Object o;
                o.emplace_back("field", Value("version"));
                o.emplace_back("value", Value(e.text()));
                (void)s.run("app.set", Value(std::move(o)));
                dirty = true;
            };
            std::string version_error;
            if (!build::check_apple_version(app.version, version_error))
                add_child(app_box, "Label", "settings-app-version-error", "jage-console--error", "for Apple builds: " + version_error);
        } else {
            add_child(app_box, "Label", "settings-app-error", "jage-console--error", app_error);
        }
        // Sorting Layers: settings.sprites in draw order; every edit is a sorting_layers command (manual 46, "Sorting layers")
        ui::Element& layers_box = add_child(root, "VisualElement", "settings-sorting-layers", "jage-component");
        ui::Element& layers_title = add_child(layers_box, "VisualElement", "", "jage-component__title");
        add_child(layers_title, "Label", "", "jage-grow jage-title", "Sorting Layers");
        std::vector<std::string> layer_issues;
        const renderer::SpriteSettings sorting = renderer::project_sprite_settings(p.settings(), &layer_issues);
        const auto run_layers = [&s, this](std::string_view command, core::json::Object o) { (void)s.run(command, Value(std::move(o))); dirty = true; };
        for (std::size_t i = 0; i < sorting.sorting_layers.size(); ++i) {
            const renderer::SortingLayer& l = sorting.sorting_layers[i];
            const auto id = static_cast<std::int64_t>(l.id);
            ui::Element& row = add_child(layers_box, "VisualElement", "sorting-layer-" + std::to_string(l.id), "jage-row");
            add_child(row, "Label", "", "jage-dim", std::to_string(i));
            ui::Element& name = add_child(row, "TextField", "", "jage-grow", l.name);
            name.set_attribute("is-delayed", "true");
            name.set_enabled(l.id != 0);
            name.on_change = [run_layers, id](ui::Element& e) { core::json::Object o; o.emplace_back("id", Value(id)); o.emplace_back("name", Value(e.text())); run_layers("sorting_layers.rename", std::move(o)); };
            ui::Element& up = add_child(row, "Button", "", "", "Up");
            up.set_enabled(i > 0);
            up.on_click = [run_layers, id, i](ui::Element&) { core::json::Object o; o.emplace_back("id", Value(id)); o.emplace_back("index", Value(static_cast<std::int64_t>(i) - 1)); run_layers("sorting_layers.move", std::move(o)); };
            ui::Element& down = add_child(row, "Button", "", "", "Down");
            down.set_enabled(i + 1 < sorting.sorting_layers.size());
            down.on_click = [run_layers, id, i](ui::Element&) { core::json::Object o; o.emplace_back("id", Value(id)); o.emplace_back("index", Value(static_cast<std::int64_t>(i) + 1)); run_layers("sorting_layers.move", std::move(o)); };
            ui::Element& remove = add_child(row, "Button", "", "", "-");
            remove.set_enabled(l.id != 0);
            remove.on_click = [run_layers, id](ui::Element&) { core::json::Object o; o.emplace_back("id", Value(id)); run_layers("sorting_layers.remove", std::move(o)); };
        }
        ui::Element& add_row = add_child(layers_box, "VisualElement", "", "jage-row");
        ui::Element& new_name = add_child(add_row, "TextField", "sorting-layer-new", "jage-grow", "");
        new_name.set_attribute("placeholder", "new layer name");
        new_name.on_change = [run_layers](ui::Element& e) { if (e.text().empty()) return; core::json::Object o; o.emplace_back("name", Value(e.text())); run_layers("sorting_layers.add", std::move(o)); };
        for (const std::string& i : layer_issues) add_child(layers_box, "Label", "", "jage-console--warning", i);
        // Splash Image: the schema-driven inspector over settings.splash; every edit is splash.set
        ui::Element& box = add_child(root, "VisualElement", "settings-splash", "jage-component");
        ui::Element& title = add_child(box, "VisualElement", "", "jage-component__title");
        add_child(title, "Label", "", "jage-grow jage-title", "Splash Image");
        ui::Element& preview = add_child(title, "Button", "settings-splash-preview", "", "Preview in Game view");
        preview.on_click = [&s](ui::Element&) {
            (void)s.run("game.configure", Value(core::json::Object{{"source", Value("splash")}}));
            core::json::Object o;
            o.emplace_back("panel", Value("game"));
            (void)s.run("window.show", Value(std::move(o)));
        };
        splash::SplashSettings settings;
        std::vector<std::string> issues;
        (void)splash::settings_from_json(splash::project_splash_json(p.settings(), nullptr), settings, issues);
        if (const schema::Type* type = schema::find_type("SplashSettings")) {
            const std::uint64_t type_rev = type->revision;
            const FieldCommit commit = [&s, type_rev](const FieldRef& f, const Value& v, bool merge) {
                const schema::Type* cur = schema::find_type("SplashSettings");
                if (cur == nullptr || cur->revision != type_rev) return;
                core::json::Object o;
                o.emplace_back("field", Value(f.path));
                o.emplace_back("value", v);
                o.emplace_back("merge", Value(merge));
                (void)s.run("splash.set", Value(std::move(o)));
            };
            build_component_widgets(box, *type, "SplashSettings", splash::settings_to_json(settings), nullptr, commit);
        }
        for (const std::string& i : issues) add_child(box, "Label", "", "jage-console--warning", i);
    }
private:
    RenderingPage rendering_;
    bool show_rendering_ = false;
    std::uint64_t built_schema_revision_ = 0;
};
}  // namespace

void import_model_dialog(Session& s) { pick_model(s); }
void import_files_dialog(Session& s) { pick_files(s); }
void texture_set_dialog(Session& s) { pick_files(s, true); }

std::unique_ptr<Panel> make_assets_panel(std::string_view id) {
    if (id == "library") return std::make_unique<LibraryPanel>();
    if (id == "settings") return std::make_unique<SettingsPanel>();
    return std::make_unique<AssetsPanel>();
}

JAGE_EDITOR_COMMAND("library.import", "Import Library Pack", "Asset", "", "imports a shared asset library pack into assets/library/<name>/; plain http to another machine requires sha256 or serving over https (--tls-p12)", kLibraryImportParams, &cmd_library_import, true, false, true, None);

}  // namespace jage::editor
