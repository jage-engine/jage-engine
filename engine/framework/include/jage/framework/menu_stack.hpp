#pragma once
#include "jage/framework/accessibility.hpp"
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include "jage/framework/feedback.hpp"
#include <string>
#include <string_view>
#include <vector>

#include "jage/framework/pause.hpp"
#include "jage/framework/platform_services.hpp"
#include "jage/ui/document.hpp"

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

class Settings;
enum class ScreenEvent : std::uint32_t { Created, Enter, Covered, Revealed, Exit, Back, Changed, OpenFailed, EnterTransition, ExitTransition, TransitionPending, DialogAnswer, TextInputFallback };
enum class BackBehaviour { Pop, Ignore };
enum class BackAnswer { Default, Handled, Pop };
struct ScreenView {
    jage::ui::Document* document = nullptr;
    std::uint64_t handle = 0;
};
using ScreenHandler = std::function<BackAnswer(ScreenEvent, std::string_view, ScreenView, std::uint64_t)>;

struct ScreenDesc {
    std::string id, markup, default_focus, input_context;
    std::vector<std::string> styles;
    Sounds sounds;
    bool pauses = false, overlay = false, modal = false, allow_remote_pause = false;
    BackBehaviour back = BackBehaviour::Pop;
    ScreenHandler handler;
    std::function<bool(jage::ui::Document&)> prepare;
    std::function<void(jage::ui::Document&, float)> frame;
    std::function<void()> completed;
    std::function<bool(ScreenView, bool entering)> transition_pending;
};
struct BootStep {
    std::string kind, id, image, alt, title, text;
    float minimum = 0, duration = 0, fade = 0.5f;
    bool first = false, skippable = true;
};
struct MenuManifest {
    std::string start, pause, theme;
    std::vector<ScreenDesc> screens;
    std::vector<BootStep> boot;
    bool narrate = false;
};
inline constexpr std::string_view menu_manifest_path = "ui/menus/menus.json";
// With `left_out` a boot step that cannot be read is no error: the others stay, and it says which one and why.
bool read_manifest(std::string_view json, MenuManifest& out, std::string& error, std::vector<std::string>* left_out = nullptr);
// Opens as the game does: false when the markup or a sheet is not there or the markup does not parse; doc.issues() has what was left out.
bool load_screen(const ScreenDesc& screen, std::string_view theme, const jage::ui::FileResolver& read, jage::ui::Document& doc, std::string& error);

struct MenuHost {
    std::function<ScreenView(const ScreenDesc&, int)> open;
    std::function<void(ScreenView)> close;
    ScreenHandler notify;
    jage::ui::FileResolver read = {};
};

class MenuStack {
public:
    explicit MenuStack(PauseRequests& pause, MenuHost host = {});
    ~MenuStack();
    MenuStack(const MenuStack&) = delete;
    MenuStack& operator=(const MenuStack&) = delete;
    Feedback feedback;
    ScreenReader reader_events;
    void bind(Settings* registry) { settings_ = registry; }
    void bind(PlatformServices* services) { platform_ = services; }
    [[nodiscard]] Settings* registry() const { return settings_; }
    [[nodiscard]] PlatformServices* services() const { return platform_; }
    PlatformResult request_text_input();
    std::function<void(jage::ui::Document&, jage::ui::Element&)> on_text_input_fallback;
    [[nodiscard]] const jage::ui::FileResolver& reader() const { return host_.read; }
    bool present(ScreenDesc screen);
    void shutdown();
    bool register_screen(ScreenDesc desc);
    bool install(const MenuManifest& manifest);
    bool push(std::string_view id, std::uint64_t args = 0);
    bool replace(std::string_view id, std::uint64_t args = 0);
    bool pop();
    bool pop_to(std::string_view id);
    void clear();
    bool back();
    bool open_pause();
    void update(float dt);
    [[nodiscard]] std::string_view top() const;
    [[nodiscard]] ScreenView view() const;
    [[nodiscard]] std::size_t depth() const { return entries_.size(); }
    [[nodiscard]] bool pause_honoured() const;
    [[nodiscard]] std::string dump() const;
    [[nodiscard]] std::vector<std::string> registered() const;  // the open screens that push() opens by id, the lowest first
    [[nodiscard]] const ScreenDesc* find(std::string_view id) const;
    bool listening_rows = false;  // binding rows are buttons that a presenter fills and listens for
    std::string pause_screen;
    std::string start_screen;
private:
    enum class Op { Push, Replace, Pop, PopTo, Clear, Back };
    struct Command {
        Op op;
        std::string id;
        std::uint64_t args;
        std::shared_ptr<ScreenDesc> instance;
        ScreenView opened;
    };
    struct Entry {
        const ScreenDesc* screen;
        ScreenView view;
        std::uint64_t args;
        PauseRequests::Token request;
        std::string focus;
        std::shared_ptr<ScreenDesc> instance;
        bool shown = true, exiting = false, waiting = false, entering = false, bound = false, cancel = false;
    };
    bool enqueue(Op op, std::string_view id = {}, std::uint64_t args = 0, std::shared_ptr<ScreenDesc> instance = {});
    bool drain();
    bool execute(Command& command);
    bool reduced() const;
    bool pending(Entry& entry);
    void begin(bool entering);
    void observe(jage::ui::Document& doc);
    void cover();
    bool leave();
    void refresh();
    [[nodiscard]] bool is_handheld_session() const;
    PlatformResult request_text_input_for(jage::ui::Document& doc, jage::ui::Element& element, bool laid_out = false);  // false: a field without a box yet waits for update()
    void apply_text_input(const TextInputReply& reply);
    void cancel_text_input();
    BackAnswer send(ScreenEvent event);
    PauseRequests& pause_;
    MenuHost host_;
    std::map<std::string, ScreenDesc, std::less<>> registry_;
    std::vector<Entry> entries_;
    std::deque<Command> queue_;
    Settings* settings_ = nullptr;
    PlatformServices* platform_ = nullptr;
    std::vector<std::function<void()>> completions_;
    bool busy_ = false, blocked_ = false;
    bool text_input_open_ = false, suppress_text_input_focus_ = false;
    jage::ui::Document* text_input_doc_ = nullptr;
    std::uint64_t text_input_field_id_ = 0, suppressed_field_id_ = 0;
    std::uint64_t text_input_wanted_ = 0;  // a focused field that waits for its first layout before the keyboard is asked for
};

}  // namespace jage::framework
JAGE_FP_STRICT_END
