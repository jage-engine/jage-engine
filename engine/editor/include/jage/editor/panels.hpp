#pragma once
#include <functional>
#include <memory>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/editor/held_read.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/ui_authoring.hpp"
#include "jage/schema/schema.hpp"
#include "jage/ui/document.hpp"

// Panels build UI elements from session state and act through commands, never on documents directly.
namespace jage::editor {

struct OpenPickers;

class Panel {
public:
    virtual ~Panel() = default;
    [[nodiscard]] virtual std::string_view id() const noexcept = 0;
    virtual void build(Session& session, ui::Element& root) = 0;   // fills `root` (cleared by the shell first)
    virtual void tick(Session&, ui::Element&, float) {}            // per frame while visible
    [[nodiscard]] virtual bool shows_values() const noexcept { return true; }  // false: an edit of component values changes nothing in it
    [[nodiscard]] virtual bool holds_pointer(Session&) { return false; }  // a drag runs on its elements: built again only once it ends
    virtual void restored(Session&, ui::Element&) {}                // after a rebuild got its focus and scroll offsets back
    // The session moved on and the panel is not dirty: true when it showed the change in its elements itself, so no build is needed.
    [[nodiscard]] virtual bool follow(Session&, ui::Element&) { return false; }
    [[nodiscard]] virtual std::string_view key_mode(const Session&) const { return {}; }  // the mode its keys go by now (manual 14, "Key sets")
    virtual bool key(Session&, platform::Key) { return false; }    // an overlay's: before its field sees the key; true takes it
    // An overlay hands its choice to the shell, which closes it and runs the command; an empty command only closes it.
    std::function<void(std::string_view command, const core::json::Value& params)> choose;
    bool dirty = true;
    std::uint64_t built_version = 0;
    std::shared_ptr<OpenPickers> open_pickers;  // the reference pickers its next build opens again; the shell drops them with its tab and its window
    // panel-local view state the preferences persist (scroll, filters, expanded nodes)
    core::json::Value state;
};

[[nodiscard]] std::unique_ptr<Panel> make_console_panel();
[[nodiscard]] std::unique_ptr<Panel> make_panel(std::string_view id);
// A console message in one line: its first line, and a list ("head: name: reason; name: reason; ..." of three or more) as its count
// and its reasons, "head: 312 objects: reason".
[[nodiscard]] std::string console_summary(std::string_view message);
// The full path of a scene's, a prefab's or a chunk's folder on the disk, empty with `error` when it has none.
[[nodiscard]] std::string document_folder(Session& s, std::string_view name, std::string& error);

// The inspector's widget registry: one builder per schema kind, its edits wired to `commit` (property.set).
struct FieldRef {
    std::string component;        // component type name
    std::string path;             // dotted field path inside the component
    const schema::Field* field;   // the schema field (nested struct fields resolve recursively)
    core::json::Value value;      // the current value
    bool overridden = false;      // differs from the prefab (bold)
    bool read_only = false;
    std::string label;            // the row's label instead of the field's name (a list entry: "Element 3")
    std::uint32_t mixed = 0;      // several entities shown: bit i is set where element i differs among them (bit 0 for one value)
    std::shared_ptr<const schema::Field> own = nullptr;  // a list entry's `field`, made for its row and gone with the row's last copy
    scene::WorldSpace space = scene::WorldSpace::Geodetic;
};
// The list-entry fields alive now: level over rebuilds of the same rows.
[[nodiscard]] std::size_t inspector_row_fields() noexcept;
using FieldCommit = std::function<void(const FieldRef&, const core::json::Value& value, bool merge)>;
using WidgetBuilder = std::function<void(ui::Element& parent, const FieldRef& field, const FieldCommit& commit)>;
void register_widget(schema::Kind kind, WidgetBuilder builder);
[[nodiscard]] const WidgetBuilder* widget_for(schema::Kind kind);
// Builds the widgets of one component value into `parent` (used by the inspector and the tests); `others` are the same component's
// values on the other selected entities, whose differing fields show as mixed.
void build_component_widgets(ui::Element& parent, const schema::Type& type, std::string_view component, const core::json::Value& value, const core::json::Value* prefab_value, const FieldCommit& commit, std::string_view prefix = {}, std::span<const core::json::Value* const> others = {}, scene::WorldSpace space = scene::WorldSpace::Geodetic);

// Place a project's rows below a component, moving the bound widgets that it names. The same rows serve inspector.read.
void build_inspector_sections(Session& s, ui::Element& card, std::string_view type, const core::json::Value& value,
                              std::span<const scene::LocalId> selection, core::json::Array* sections = nullptr);

// Candidates of a reference field for its picker: asset ids of an AssetRef by name, entity ids of an EntityRef by name, term keys
// of a LocalizedString or LocalizedAsset.
struct PickerItem { std::string value, label, detail, kind, thumbnail; };  // `value` stored, `label` shown, `detail` tooltip, `kind` asset/entity kind, `thumbnail` optional image src
struct PickerItems { std::vector<PickerItem> items; std::string hint; };  // `hint` says why the list is empty
// The pickers read the project of this session (its asset database and localisation terms); a panel binds the session it builds for.
void bind_pickers(Session* session) noexcept;
void unbind_pickers(const Session* session) noexcept;  // the session ends
[[nodiscard]] PickerItems picker_items(const FieldRef& field);
[[nodiscard]] std::string picker_title(const FieldRef& field);
// Closes the open reference picker, true when one was open (Escape).
bool close_open_picker(ui::Element& root);
struct MaterialPreviewSnapshot {
    std::uint64_t key = 0, fingerprint = 0;
    std::string material_file, shape;
    std::vector<std::pair<std::string, std::string>> texture_files;   // slot -> confined full path
    std::vector<std::pair<std::string, std::string>> texture_hashes;  // optional slot -> content hash hex
    float yaw = 0.45f, pitch = 0.25f;
    std::uint32_t width = 256, height = 256;
};
bool render_material_preview_image(Session& s, std::string_view path, std::string_view shape, float yaw, float pitch, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba, std::string& error);
[[nodiscard]] std::uint64_t material_preview_key(std::string_view source) noexcept;
[[nodiscard]] bool material_preview_fingerprint(Session& s, std::string_view source, std::uint64_t& key, std::uint64_t& fingerprint, std::uint32_t& width, std::uint32_t& height);
[[nodiscard]] bool prepare_material_preview_snapshot(Session& s, std::string_view source, MaterialPreviewSnapshot& out, std::string& error);
[[nodiscard]] bool render_material_preview_snapshot(const MaterialPreviewSnapshot& snap, std::vector<std::uint8_t>& rgba, std::string& error);
[[nodiscard]] std::uint64_t material_preview_render_count() noexcept;
[[nodiscard]] std::uint64_t material_preview_off_main_renders() noexcept;

// The project's render layer names by bit (settings.render_layers, manual 14 "Layer masks"): bit 0 is Default, an empty name an unnamed bit.
[[nodiscard]] std::array<std::string, 32> render_layer_names(Session& s);

// A schema identifier as the Inspector's label: words with capitals ("shadow_casting_mode" -> "Shadow Casting Mode", "_EmissionColor" -> "Emission Color").
[[nodiscard]] std::string readable_label(std::string_view identifier);
// A material asset in the Inspector: its properties, temporal keys and texture slots, each edit one material.set (one undo step).
void build_material_inspector(Session& session, ui::Element& root, const std::string& path);

// What an asset field shows for the id it holds (manual 14, "Asset fields"); `tag` is the field's schema type (the asset tag's hash).
struct AssetFieldName {
    enum class State : std::uint8_t { None, Found, Missing, Unread };  // Unread: no asset read so far has the id, and sources of the project are unread
    State state = State::None;
    std::string text;  // "hull" (hull.material.json), a sub-asset "Cube (cube)", "None (Material)", "Missing (Material) <id>", "Not read yet (Material) <id>"
    std::string kind;  // the asset kind of the file, its tile in the Project panel; empty unless found
    std::string path;  // the file below assets/, a sub-asset as <file>#<name>; empty unless found
    std::string id;        // the id the field holds, empty for None
    std::string thumbnail; // image source (asset:<path>) when a thumbnail exists, else empty
    std::string reason;    // why it is not found, for the tooltip; empty when found
};
// The asset tag a field's schema type hashes, as a title ("material" -> "Material", "ui_markup" -> "Ui markup").
[[nodiscard]] std::string asset_tag_title(std::uint64_t tag);
[[nodiscard]] AssetFieldName asset_field_name(const assets::Database* db, const core::json::Value& value, std::uint64_t tag);
// The inspector's asset field: tile and name (a click runs asset.show), the `...` picker and the copy of the id.
void build_asset_field(ui::Element& parent, const FieldRef& f, const FieldCommit& commit);
// The names of every asset field of an entity's components, keyed <Component>.<path> (entity.show's `assets`).
[[nodiscard]] core::json::Value entity_asset_names(const assets::Database* db, const scene::Entity& entity);

// The name prompt of a new script (Script panel, Asset Browser): the kind, a name checked as it is typed, and whether the code
// editor opens the file after script.new wrote it (script.open). `changed` asks the panel to rebuild, `created` gets the file's path.
class NewScriptPrompt {
public:
    void open(Session& s, std::string_view kind);
    void close() noexcept { kind_.clear(); }
    [[nodiscard]] bool active() const noexcept { return !kind_.empty(); }
    void build(Session& s, ui::Element& parent, const std::function<void()>& changed, const std::function<void(const std::string&)>& created);
private:
    void create(Session& s, const std::function<void()>& changed, const std::function<void(const std::string&)>& created);
    std::string kind_, name_;
    bool open_after_ = true;
    int opened_ = 0, named_ = 0;  // named_: the opening whose free name was given
    HeldRead<ScriptNames> scripts_;  // what stands below source/, read once each time the row opens
};
// The name row of a UI create (Hierarchy, Project tab): a name checked as it is typed, Enter creates, Escape closes; ui.new,
// ui.stylesheet.new or ui.panel.new writes into `folder` below assets, `created` gets the first file's path.
class NewUiPrompt {
public:
    void open(Session& s, UiFileKind kind, std::string_view folder = "ui");
    void close() noexcept { open_ = false; }
    [[nodiscard]] bool active() const noexcept { return open_; }
    void build(Session& s, ui::Element& parent, const std::function<void()>& changed, const std::function<void(const std::string&)>& created);
    [[nodiscard]] bool create(Session& s, const std::function<void(const std::string&)>& created);
private:
    UiFileKind kind_ = UiFileKind::Document;
    std::string folder_, name_, refused_;  // refused_: the last create's refusal, shown until the name changes
    bool open_ = false;
};
// Two clicks on one key, the second counted as one by its press or within half a second: the second is a double click.
struct DoubleClick {
    std::string key;
    std::int64_t at_ns = 0;
    [[nodiscard]] bool click(std::string_view k, int clicks = 1);
};

// Helpers shared by panels
inline constexpr float kSplitterMargin = 2;  // points beside a drawn splitter that grab it too: with its 4 drawn ones 8 (editor.uss, --splitter)
ui::Element& add_child(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view type, std::string_view name = {}, std::string_view classes = {}, std::string_view text = {});
// A card's line about what is missing, with the button that runs `command`.
struct NoticeButton {
    std::string_view id, text, tooltip, command;
    core::json::Value params = core::json::Value(core::json::Object{});
    bool on = true;
};
void add_card_notice(Session& s, ui::Element& card, std::string_view id, std::string_view sentence, const NoticeButton& button);
[[nodiscard]] std::string severity_name(core::Severity s);

}  // namespace jage::editor
