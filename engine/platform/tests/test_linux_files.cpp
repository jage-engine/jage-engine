// The Linux file choosers and dropped files (manual 04, "Linux desktop"): stand-in programs and a stand-in portal answer, a second X client drags files in.
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "dbus_api.hpp"
#include "file_chooser.hpp"
#include "jage/core/doctor.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "x11_api.hpp"

namespace p = jage::platform;
namespace x = jage::platform::x11;
namespace d = jage::platform::dbus;
namespace l = jage::platform::linux_desktop;
using State = p::FileDialogState;

namespace {

// Sets variables for a scope and puts back what was there.
class Environment {
public:
    ~Environment() {
        for (auto it = before_.rbegin(); it != before_.rend(); ++it) {
            if (it->second) (void)p::set_env(it->first, *it->second);
            else (void)p::unset_env(it->first);
        }
    }
    Environment() = default;
    Environment(const Environment&) = delete;
    Environment& operator=(const Environment&) = delete;
    void set(const std::string& name, const std::string& value) { keep(name); (void)p::set_env(name, value); }
    void unset(const std::string& name) { keep(name); (void)p::unset_env(name); }

private:
    void keep(const std::string& name) {
        std::string value;
        before_.emplace_back(name, p::get_env(name, value) ? std::optional<std::string>(value) : std::nullopt);
    }
    std::vector<std::pair<std::string, std::optional<std::string>>> before_;
};

// A PATH of the test's own, whose programs write down what they were asked and answer when the test says so.
struct Desktop {
    jage::test::TempDir dir{"choosers"};
    Environment env;
    Desktop() {
        (void)p::create_directories(dir.child("bin"));
        (void)p::create_directories(dir.child("home"));
        env.set("PATH", dir.child("bin"));
        env.set("HOME", dir.child("home"));
        env.unset("JAGE_USER_CACHE_DIR");
        env.unset("JAGE_USER_DATA_DIR");
        env.set("XDG_RUNTIME_DIR", dir.child("home"));
        env.unset("DBUS_SESSION_BUS_ADDRESS");
        env.unset("XDG_CURRENT_DESKTOP");
        p::set_native_dialogs(true);
    }
    ~Desktop() { p::end_file_dialog(); p::set_native_dialogs(jage::test::windows_allowed()); }
    // Waits for the file "<name>.go", then prints "<name>.answer" and ends as `end` says.
    void program(const std::string& name, const std::string& end = "exit 0") {
        const std::string at = dir.child(name);
        const std::string script = "#!/bin/sh\nset -eu\nprintf '%s\\0' \"$@\" > '" + at + ".args.part'\necho \"${LC_ALL:-}\" > '" + at + ".locale'\necho $$ > '" + at + ".pid'\n/bin/mv '" + at + ".args.part' '" + at +
                                   ".args'\nwhile [ ! -f '" + at + ".go' ]; do /bin/sleep 0.02; done\n/bin/cat '" + at + ".answer'\n" + end + "\n";
        const std::string file = dir.child("bin/" + name);
        JAGE_CHECK(p::write_text(file, script) && ::chmod(file.c_str(), 0755) == 0);
        (void)p::remove_file(at + ".args");
        (void)p::remove_file(at + ".go");
        (void)p::write_text(at + ".answer", "");
    }
    void answer(const std::string& name, const std::string& printed) {
        JAGE_CHECK(p::write_text(dir.child(name + ".answer"), printed) && p::write_text(dir.child(name + ".go"), ""));
    }
    [[nodiscard]] bool asked(const std::string& name) const { return p::exists(dir.child(name + ".args")); }
    [[nodiscard]] std::vector<std::string> arguments(const std::string& name) const {
        std::string text;
        std::vector<std::string> out;
        (void)p::read_text(dir.child(name + ".args"), text);
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = text.find('\0', at);
            out.push_back(text.substr(at, end - at));
            at = end + 1;
        }
        return out;
    }
    [[nodiscard]] std::string argument(const std::string& name, std::size_t at) const {
        const std::vector<std::string> all = arguments(name);
        return at < all.size() ? all[at] : std::string();
    }
    [[nodiscard]] std::uint32_t pid(const std::string& name) const {
        std::string text;
        (void)p::read_text(dir.child(name + ".pid"), text);
        return static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    }
};

std::vector<p::Event> pump(double seconds) {
    std::vector<p::Event> all, some;
    const std::int64_t start = p::monotonic_ns();
    while (static_cast<double>(p::monotonic_ns() - start) / 1e9 < seconds) {
        p::wait_events(0.02);
        (void)p::poll_events(some);
        all.insert(all.end(), some.begin(), some.end());
    }
    return all;
}
std::size_t count(const std::vector<p::Event>& events, p::EventType type) {
    return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), [&](const p::Event& e) { return e.type == type; }));
}
template <typename Done>
bool until(Done done, double seconds = 5.0) {
    const std::int64_t start = p::monotonic_ns();
    while (!done()) {
        if (static_cast<double>(p::monotonic_ns() - start) / 1e9 > seconds) return false;
        (void)pump(0.02);
    }
    return true;
}
// Runs the window's loop until the open question ends.
State ended(std::vector<std::string>& out, double seconds = 10.0) {
    State state = State::Open;
    (void)until([&] { state = p::poll_file_dialog(out); return state != State::Open; }, seconds);
    return state;
}

struct Shown {
    p::WindowId id = 0;
    int left = 0, top = 0;
    explicit Shown(const char* title) {
        if (!jage::test::windows_allowed() || !p::init()) return;
        p::WindowDesc desc;
        desc.title = title;
        desc.width = 400;
        desc.height = 300;
        id = p::create_window(desc);
        (void)until([this] { return p::window_focused(id); }, 3.0);
        p::WindowState state;
        (void)p::window_state(id, state);
        left = state.x;
        top = state.y;
    }
    ~Shown() { p::destroy_window(id); p::shutdown(); }
    [[nodiscard]] x::XWindow handle() const { return reinterpret_cast<x::XWindow>(p::native_surface(id).layer_or_hwnd); }
};

// A second client of the server: presses keys and buttons, and is the file manager that drags files.
struct Client {
    const x::Api& api = x::api();
    p::Library library;
    x::XDisplay* display = nullptr;
    x::XWindow window = 0;
    int (*press_key)(x::XDisplay*, unsigned, int, unsigned long) = nullptr;
    int (*press_button)(x::XDisplay*, unsigned, int, unsigned long) = nullptr;
    int (*motion)(x::XDisplay*, int, int, int, unsigned long) = nullptr;
    // the drag: what is offered, and what the target said
    std::string list;
    std::size_t piece = 0, sent = 0;  // piece: 0 at once, else INCR in pieces of this size
    bool piecewise = false;
    x::XWindow asker = 0;
    x::XAtom asker_property = 0;
    int statuses = 0, finishes = 0;
    bool accepted = false, taken = false, answers = true;
    x::XAtom action = 0;

    Client() {
        std::string error;
        if (!library.open("libXtst.so.6", error)) return;
        press_key = reinterpret_cast<int (*)(x::XDisplay*, unsigned, int, unsigned long)>(library.symbol("XTestFakeKeyEvent"));
        press_button = reinterpret_cast<int (*)(x::XDisplay*, unsigned, int, unsigned long)>(library.symbol("XTestFakeButtonEvent"));
        motion = reinterpret_cast<int (*)(x::XDisplay*, int, int, int, unsigned long)>(library.symbol("XTestFakeMotionEvent"));
        display = api.XOpenDisplay(nullptr);
    }
    ~Client() { if (display != nullptr) (void)api.XCloseDisplay(display); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    [[nodiscard]] bool ready() const { return display != nullptr && press_key != nullptr && press_button != nullptr && motion != nullptr; }
    void tap(unsigned code) const { (void)press_key(display, code, 1, 0); (void)press_key(display, code, 0, 0); (void)api.XSync(display, 0); }
    void click(int px, int py) const {
        (void)motion(display, -1, px, py, 0);
        (void)press_button(display, 1, 1, 0);
        (void)press_button(display, 1, 0, 0);
        (void)api.XSync(display, 0);
    }
    [[nodiscard]] x::XAtom atom(const char* name) const { return api.XInternAtom(display, name, 0); }

    void begin(std::string offered, std::size_t in_pieces = 0) {
        list = std::move(offered);
        piece = in_pieces;
        sent = 0;
        piecewise = false;
        statuses = finishes = 0;
        accepted = taken = false;
        action = 0;
        if (window == 0) window = api.XCreateWindow(display, api.XDefaultRootWindow(display), 0, 0, 1, 1, 0, 0, x::kInputOnly, nullptr, 0, nullptr);
        (void)api.XSetSelectionOwner(display, atom("XdndSelection"), window, 0);
        (void)api.XSync(display, 0);
    }
    void tell(x::XWindow target, const char* message, long b = 0, long c = 0, long e = 0, long f = 0) const {
        x::XEvent m{};
        m.xclient.type = x::kClientMessage;
        m.xclient.window = target;
        m.xclient.message_type = atom(message);
        m.xclient.format = 32;
        m.xclient.data.l[0] = static_cast<long>(window);
        m.xclient.data.l[1] = b;
        m.xclient.data.l[2] = c;
        m.xclient.data.l[3] = e;
        m.xclient.data.l[4] = f;
        (void)api.XSendEvent(display, target, 0, 0, &m);
        (void)api.XSync(display, 0);
    }
    void enter(x::XWindow target, const char* type = "text/uri-list") const { tell(target, "XdndEnter", 5L << 24, static_cast<long>(atom("text/plain")), static_cast<long>(atom(type))); }
    void at(x::XWindow target, int px, int py) const { tell(target, "XdndPosition", 0, static_cast<long>(px) << 16 | py, 0, static_cast<long>(atom("XdndActionMove"))); }
    void drop(x::XWindow target) const { tell(target, "XdndDrop"); }
    void leave(x::XWindow target) const { tell(target, "XdndLeave"); }

    void write(x::XAtom type, std::string_view data) const {
        (void)api.XChangeProperty(display, asker, asker_property, type, 8, x::kPropModeReplace, reinterpret_cast<const unsigned char*>(data.data()), static_cast<int>(data.size()));
    }
    // Answers what the target asks, as a file manager's own loop does.
    void serve() {
        while (display != nullptr && api.XPending(display) > 0) {
            x::XEvent e;
            (void)api.XNextEvent(display, &e);
            if (e.type == x::kClientMessage && e.xclient.message_type == atom("XdndStatus")) {
                ++statuses;
                accepted = (e.xclient.data.l[1] & 1) != 0;
                action = static_cast<x::XAtom>(e.xclient.data.l[4]);
            } else if (e.type == x::kClientMessage && e.xclient.message_type == atom("XdndFinished")) {
                ++finishes;
                taken = (e.xclient.data.l[1] & 1) != 0;
            } else if (e.type == x::kSelectionRequest && answers) {
                asker = e.xselectionrequest.requestor;
                asker_property = e.xselectionrequest.property;
                if (piece == 0) {
                    write(atom("text/uri-list"), list);
                } else {
                    piecewise = true;
                    (void)api.XSelectInput(display, asker, x::kPropertyChangeMask);
                    const unsigned long size[] = {static_cast<unsigned long>(list.size())};
                    (void)api.XChangeProperty(display, asker, asker_property, atom("INCR"), 32, x::kPropModeReplace, reinterpret_cast<const unsigned char*>(size), 1);
                }
                x::XEvent reply{};
                reply.xselection.type = x::kSelectionNotify;
                reply.xselection.requestor = asker;
                reply.xselection.selection = e.xselectionrequest.selection;
                reply.xselection.target = e.xselectionrequest.target;
                reply.xselection.property = asker_property;
                (void)api.XSendEvent(display, asker, 0, 0, &reply);
            } else if (e.type == x::kPropertyNotify && piecewise && e.xproperty.window == asker && e.xproperty.atom == asker_property && e.xproperty.state == x::kPropertyDelete) {
                const std::size_t size = std::min(piece, list.size() - sent);
                write(atom("text/uri-list"), std::string_view(list).substr(sent, size));
                sent += size;
                piecewise = size != 0;
            }
        }
        if (display != nullptr) (void)api.XFlush(display);
    }
};

const std::string kOdd = "/a b/Grün \"x\" 'y'\nzwei.png";

}  // namespace

JAGE_TEST(file_choosers, arguments_and_answers_keep_every_name) {
    l::FileQuestion q;
    q.kind = p::FileDialogKind::Open;
    q.title = "Import; $(touch x) \"Modell\"";
    q.folder = "/my models";
    q.multiple = true;
    q.filters = {{"3D | models", {"fbx", "glb2"}}, {"Pictures", {"png"}}};
    JAGE_CHECK(l::zenity_arguments(q) == std::vector<std::string>({"--file-selection", "--title=" + q.title, "--filename=/my models/*", "--multiple", "--separator=//",
                                                                  "--file-filter=3D   models | *.[fF][bB][xX] *.[gG][lL][bB]2", "--file-filter=Pictures | *.[pP][nN][gG]"}));
    JAGE_CHECK(l::kdialog_arguments(q) == std::vector<std::string>({"--title", q.title, "--multiple", "--separate-output", "--getopenfilename", "/my models/",
                                                                   "3D   models, Pictures (*.fbx *.FBX *.glb2 *.GLB2 *.png *.PNG)"}));
    q.kind = p::FileDialogKind::Save;
    q.multiple = false;
    q.name = "Neu.json";
    q.filters.clear();
    JAGE_CHECK(l::zenity_arguments(q) == std::vector<std::string>({"--file-selection", "--title=" + q.title, "--filename=/my models/Neu.json", "--save", "--confirm-overwrite"}));
    JAGE_CHECK(l::kdialog_arguments(q) == std::vector<std::string>({"--title", q.title, "--getsavefilename", "/my models/Neu.json"}));
    q.kind = p::FileDialogKind::Folder;
    q.folder = "/";
    JAGE_CHECK(l::zenity_arguments(q).at(2) == "--filename=/" && l::zenity_arguments(q).at(3) == "--directory" && l::kdialog_arguments(q).at(2) == "--getexistingdirectory");

    const std::vector<std::string> two = {kOdd, "/c/d"};
    JAGE_CHECK(l::zenity_paths(kOdd + "\n", false) == std::vector<std::string>{kOdd} && l::zenity_paths("\n", true).empty() && l::zenity_paths("", false).empty());
    JAGE_CHECK(l::zenity_paths(kOdd + "//" + "/c/d\n", true) == two && l::zenity_paths(kOdd + "//c/d\n", true) == two && l::zenity_paths("/c/d\n", true) == std::vector<std::string>{"/c/d"});
    const jage::test::TempDir dir("kdialog");
    const std::string odd = dir.child("zwei\nZeilen"), other = dir.child("b.png");
    JAGE_CHECK(p::write_text(odd, "") && p::write_text(other, ""));
    JAGE_CHECK(l::kdialog_paths(odd + "\n" + other + "\n", true) == std::vector<std::string>({odd, other}) && l::kdialog_paths(other + "\n" + odd + "\n", true) == std::vector<std::string>({other, odd}));
    JAGE_CHECK(l::kdialog_paths(odd + "\n", false) == std::vector<std::string>{odd} && l::kdialog_paths("\n", true).empty());
}

JAGE_TEST(file_choosers, a_uri_list_names_this_machines_files) {
    std::string path;
    JAGE_CHECK(l::path_of_file_uri("file:///a%20b/Gr%C3%BCn%20%22x%22%0Azwei%25.png", path) && path == "/a b/Grün \"x\"\nzwei%.png");
    JAGE_CHECK(l::path_of_file_uri("FILE://localhost/c", path) && path == "/c" && l::path_of_file_uri("file:/d", path) && path == "/d");
    JAGE_CHECK(l::path_of_file_uri("file://" + p::host_name() + "/e", path) && path == "/e");
    for (const char* bad : {"file://another.machine/c", "http://a/b", "file:", "file://", "file:relative", "file:///a%0", "file:///a%zz", "file:///a%00b", ""}) JAGE_CHECK(!l::path_of_file_uri(bad, path) && path.empty());
    JAGE_CHECK(l::files_of_uri_list("# from a file manager\r\nfile:///a\r\nhttp://x/y\r\nfile:///b%20c\r\n") == std::vector<std::string>({"/a", "/b c"}));
    JAGE_CHECK(l::files_of_uri_list("file:///a\nfile:///b") == std::vector<std::string>({"/a", "/b"}) && l::files_of_uri_list("").empty());
}

JAGE_TEST(x11_files, a_desktops_program_chooses_while_the_window_goes_on) {
    if (!jage::test::windows_allowed()) return;
    Desktop desk;
    desk.program("zenity");
    Shown w("jage chooser");
    Client hand;
    JAGE_CHECK(w.id != 0 && hand.ready());
    const std::string folder = desk.dir.child("my models"), odd = folder + "/Grün \"x\" 'y'\nzwei.png", other = folder + "/b.png";
    JAGE_CHECK(p::create_directories(folder));
    const p::FileFilter filters[] = {{"Pictures", "png,jpg"}};
    p::FileDialogDesc ask;
    ask.title = "Import; $(touch x)";
    ask.directory = folder;
    ask.filters = filters;
    ask.multiple = true;
    ask.parent = w.id;
    std::vector<std::string> chosen;
    const std::int64_t before = p::monotonic_ns();
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && p::last_dialog().shown && p::last_dialog().kind == "open");
    const double took = static_cast<double>(p::monotonic_ns() - before) / 1e6;
    JAGE_CHECK(until([&] { return desk.asked("zenity"); }));
    JAGE_CHECK(desk.arguments("zenity") == std::vector<std::string>({"--file-selection", "--title=Import; $(touch x)", "--filename=" + folder + "/*", "--multiple", "--separator=//", "--file-filter=Pictures | *.[pP][nN][gG] *.[jJ][pP][gG]"}));
    // the window's own events go on, what is typed and pressed into it does not
    (void)pump(0.1);
    p::set_window_size(w.id, 420, 310);
    constexpr unsigned kCodeA = 38, kCodeEscape = 9;
    hand.tap(kCodeA);
    hand.click(w.left + 50, w.top + 50);
    std::vector<p::Event> events = pump(0.3);
    JAGE_CHECK(count(events, p::EventType::WindowResize) != 0 && count(events, p::EventType::KeyDown) == 0 && count(events, p::EventType::Text) == 0 && count(events, p::EventType::MouseDown) == 0 && count(events, p::EventType::MouseUp) == 0);
    JAGE_CHECK(p::poll_file_dialog(chosen) == State::Open);
    std::vector<std::string> none;
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, none) == State::Cancelled);  // one question at a time
    desk.answer("zenity", odd + "//" + other + "\n");
    JAGE_CHECK(ended(chosen) == State::Answered && chosen == std::vector<std::string>({odd, other}));
    std::printf("    the question took %.1f ms of a frame to ask\n", took);
    p::focus_window(w.id);
    (void)until([&] { return p::window_focused(w.id); });
    hand.tap(kCodeA);
    hand.click(w.left + 50, w.top + 50);
    events = pump(0.3);
    JAGE_CHECK(count(events, p::EventType::KeyDown) == 1 && count(events, p::EventType::MouseDown) == 1 && count(events, p::EventType::MouseUp) == 1);

    // Escape in the window behind the chooser ends the question and the program
    desk.program("zenity");
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Folder, ask, chosen) == State::Open && until([&] { return desk.asked("zenity"); }));
    const std::uint32_t pid = desk.pid("zenity");
    JAGE_CHECK(p::process_alive(pid) && desk.argument("zenity", 3) == "--directory");
    hand.tap(kCodeEscape);
    JAGE_CHECK(ended(chosen, 2.0) == State::Cancelled && chosen.empty() && !p::process_alive(pid));

    // a caller that waits gets the same answer; the folder of the last answer is where the next question begins
    desk.program("zenity");
    desk.answer("zenity", other + "\n");
    p::FileDialogDesc plain;
    plain.title = "Save";
    plain.default_name = "Neu.json";
    std::string path;
    JAGE_CHECK(p::save_file_dialog(plain, path) && path == other);
    JAGE_CHECK(desk.argument("zenity", 2) == "--filename=" + folder + "/Neu.json");
    // a saved name without an ending gets the question's first one
    const p::FileFilter json[] = {{"Preset", "json"}};
    plain.filters = json;
    desk.program("zenity");
    desk.answer("zenity", folder + "/Neu\n");
    JAGE_CHECK(p::save_file_dialog(plain, path) && path == folder + "/Neu.json");
}

JAGE_TEST(x11_files, a_chooser_that_ends_never_leaves_the_question_open) {
    if (!jage::test::windows_allowed()) return;
    Desktop desk;
    Shown w("jage chooser ends");
    JAGE_CHECK(w.id != 0);
    p::FileDialogDesc ask;
    ask.title = "Open";
    ask.parent = w.id;
    std::vector<std::string> chosen;
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Unavailable && !p::last_dialog().shown);  // the program draws its own list
    desk.program("zenity", "exit 1");
    desk.program("kdialog");
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && until([&] { return desk.asked("zenity"); }));
    (void)pump(0.4);
    desk.answer("zenity", "");
    JAGE_CHECK(ended(chosen) == State::Cancelled && !desk.asked("kdialog"));
    // ended from outside: the question is over
    desk.program("zenity");
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && until([&] { return desk.asked("zenity"); }));
    JAGE_CHECK(::kill(static_cast<pid_t>(desk.pid("zenity")), SIGTERM) == 0 && ended(chosen) == State::Cancelled && !desk.asked("kdialog"));
    // one that crashes, one that refuses its arguments and one that ends before it can show a window hand the question on
    for (const char* end : {"kill -SEGV $$", "exit 255"}) {
        desk.program("zenity", end);
        desk.program("kdialog");
        desk.answer("zenity", "");
        desk.answer("kdialog", "/a/b.png\n");
        JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && ended(chosen) == State::Answered && chosen == std::vector<std::string>{"/a/b.png"} && desk.asked("kdialog"));
    }
    bool handed_on = false;
    for (int i = 0; i < 5 && !handed_on; ++i) {  // a loaded machine may take longer to start it than a person to cancel
        desk.program("zenity", "exit 1");
        desk.program("kdialog");
        desk.answer("zenity", "");
        desk.answer("kdialog", "/a/b.png\n");
        JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open);
        handed_on = ended(chosen) == State::Answered && desk.asked("kdialog");
    }
    JAGE_CHECK(handed_on);
    desk.program("zenity", "exit 255");
    desk.program("kdialog", "kill -ABRT $$");
    desk.answer("zenity", "");
    desk.answer("kdialog", "");
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && ended(chosen) == State::Unavailable);
    // KDE asks with its own program first; a program without a UTF-8 locale gets one
    desk.env.set("XDG_CURRENT_DESKTOP", "KDE");
    desk.env.set("LC_ALL", "C");
    desk.program("zenity");
    desk.program("kdialog");
    desk.answer("kdialog", "/a/ü.png\n");
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && ended(chosen) == State::Answered && !desk.asked("zenity") && chosen == std::vector<std::string>{"/a/ü.png"});
    std::string locale;
    JAGE_CHECK(p::read_text(desk.dir.child("kdialog.locale"), locale) && locale == "C.UTF-8\n");
    // batch mode and dialogs that are off start nothing
    desk.program("kdialog");
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Cancelled);
    p::set_batch_mode(batch);
    p::set_native_dialogs(false);
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Cancelled);
    (void)pump(0.2);
    JAGE_CHECK(!desk.asked("kdialog") && !desk.asked("zenity"));
}

JAGE_TEST(x11_files_managed, a_press_beside_the_chooser_brings_it_forward) {
    if (!jage::test::windows_allowed()) return;
    Desktop desk;
    desk.program("zenity");
    Shown w("jage chooser behind");
    Client hand;
    JAGE_CHECK(w.id != 0 && hand.ready());
    p::FileDialogDesc ask;
    ask.title = "Open";
    ask.parent = w.id;
    std::vector<std::string> chosen;
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && until([&] { return desk.asked("zenity"); }));
    x::XSetWindowAttributes a{};
    const x::XWindow root = hand.api.XDefaultRootWindow(hand.display);
    const x::XWindow chooser = hand.api.XCreateWindow(hand.display, root, 0, 0, 200, 150, 0, 0, x::kInputOutput, nullptr, x::kCWBorderPixel, &a);
    const unsigned long pid[] = {desk.pid("zenity")};
    (void)hand.api.XChangeProperty(hand.display, chooser, hand.atom("_NET_WM_PID"), x::kAtomCardinal, 32, x::kPropModeReplace, reinterpret_cast<const unsigned char*>(pid), 1);
    (void)hand.api.XMapRaised(hand.display, chooser);
    (void)hand.api.XSync(hand.display, 0);
    const auto active = [&] {
        x::XAtom type = 0;
        int format = 0;
        unsigned long n = 0, after = 0, found = 0;
        unsigned char* data = nullptr;
        (void)hand.api.XGetWindowProperty(hand.display, root, hand.atom("_NET_ACTIVE_WINDOW"), 0, 1, 0, x::kAtomWindow, &type, &format, &n, &after, &data);
        if (data != nullptr && n == 1) std::memcpy(&found, data, sizeof found);
        if (data != nullptr) (void)hand.api.XFree(data);
        return found;
    };
    JAGE_CHECK(until([&] { return active() == chooser; }));
    p::focus_window(w.id);
    JAGE_CHECK(until([&] { return active() == w.handle(); }));
    hand.click(w.left + 390, w.top + 290);
    JAGE_CHECK(until([&] { return active() == chooser; }));
    p::end_file_dialog();
    JAGE_CHECK(!p::process_alive(desk.pid("zenity")));
}

JAGE_TEST(x11_files, a_covered_part_that_shows_again_asks_for_a_picture) {
    if (!jage::test::windows_allowed()) return;
    Shown w("jage uncovered");
    Client hand;
    JAGE_CHECK(w.id != 0 && hand.ready());
    (void)pump(0.3);
    constexpr unsigned long kOwnPlace = 1ul << 9;  // CWOverrideRedirect
    x::XSetWindowAttributes a{};
    a.override_redirect = 1;
    const x::XWindow over = hand.api.XCreateWindow(hand.display, hand.api.XDefaultRootWindow(hand.display), w.left + 100, w.top + 100, 50, 50, 0, 0, x::kInputOutput, nullptr,
                                                   kOwnPlace | x::kCWBorderPixel, &a);
    (void)hand.api.XMapRaised(hand.display, over);
    (void)hand.api.XSync(hand.display, 0);
    JAGE_CHECK(count(pump(0.3), p::EventType::WindowExposed) == 0);
    (void)hand.api.XDestroyWindow(hand.display, over);
    (void)hand.api.XSync(hand.display, 0);
    JAGE_CHECK(count(pump(0.3), p::EventType::WindowExposed) == 1);
}

JAGE_TEST(x11_files, files_dragged_in_arrive_and_are_answered) {
    if (!jage::test::windows_allowed()) return;
    Shown w("jage drops");
    Client manager;
    JAGE_CHECK(w.id != 0 && manager.ready());
    p::FileDrops reply = p::FileDrops::Accept;
    std::vector<p::Event> events;
    // the program's loop beside the file manager's: it answers each move the way the editor does
    const auto turn = [&](auto done, double seconds = 3.0) {
        const std::int64_t start = p::monotonic_ns();
        while (!done() && static_cast<double>(p::monotonic_ns() - start) / 1e9 < seconds) {
            std::vector<p::Event> some;
            p::wait_events(0.01);
            (void)p::poll_events(some);
            for (const p::Event& e : some) {
                if (e.type == p::EventType::FileDragMove) p::set_file_drops(w.id, reply);
                if (e.type == p::EventType::FileDrop) p::set_file_drops(w.id, p::FileDrops::Refuse);
            }
            events.insert(events.end(), some.begin(), some.end());
            manager.serve();
        }
        return done();
    };
    const auto last = [&](p::EventType type) {
        for (auto it = events.rbegin(); it != events.rend(); ++it) if (it->type == type) return *it;
        return p::Event{};
    };
    // a window that takes no files says nothing of drops
    const auto aware = [&] {
        x::XAtom type = 0;
        int format = 0;
        unsigned long n = 0, after = 0, version = 0;
        unsigned char* data = nullptr;
        (void)manager.api.XGetWindowProperty(manager.display, w.handle(), manager.atom("XdndAware"), 0, 1, 0, x::kAtomAtom, &type, &format, &n, &after, &data);
        if (data != nullptr && n == 1) std::memcpy(&version, data, sizeof version);
        if (data != nullptr) (void)manager.api.XFree(data);
        return version;
    };
    JAGE_CHECK(aware() == 0);
    p::set_file_drops(w.id, p::FileDrops::Refuse);
    JAGE_CHECK(aware() == 5);
    const std::vector<std::string> files = {"/a b/Grün.png", "/c/d%.glb"};
    const std::string list = "file:///a%20b/Gr%C3%BCn.png\r\nfile:///c/d%25.glb\r\n";
    const x::XWindow target = w.handle();

    manager.begin(list);
    manager.enter(target);
    manager.at(target, w.left + 120, w.top + 90);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }) && manager.accepted && manager.action == manager.atom("XdndActionCopy"));
    JAGE_CHECK(count(events, p::EventType::FileDragMove) == 1 && last(p::EventType::FileDragMove).x == 120.0f && last(p::EventType::FileDragMove).y == 90.0f && last(p::EventType::FileDragMove).window == w.id && p::dragged_files() == files);
    reply = p::FileDrops::Refuse;
    manager.at(target, w.left + 10, w.top + 20);
    JAGE_CHECK(turn([&] { return manager.statuses == 2; }) && !manager.accepted && manager.action == 0);
    reply = p::FileDrops::Accept;
    manager.at(target, w.left + 200, w.top + 30);
    JAGE_CHECK(turn([&] { return manager.statuses == 3; }) && manager.accepted);
    manager.drop(target);
    JAGE_CHECK(turn([&] { return manager.finishes == 1; }) && manager.taken);
    JAGE_CHECK(turn([&] { return count(events, p::EventType::FileDrop) == 1; }) && last(p::EventType::FileDrop).x == 200.0f && last(p::EventType::FileDrop).y == 30.0f && count(events, p::EventType::FileDragLeave) == 0 && p::dragged_files() == files);

    // one that is left again
    events.clear();
    manager.begin(list);
    manager.enter(target);
    manager.at(target, w.left + 5, w.top + 5);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }));
    manager.leave(target);
    JAGE_CHECK(turn([&] { return count(events, p::EventType::FileDragLeave) == 1; }) && count(events, p::EventType::FileDrop) == 0);

    // a refused one, one without files and one of another machine's files drop nothing
    events.clear();
    reply = p::FileDrops::Refuse;
    manager.begin(list);
    manager.enter(target);
    manager.at(target, w.left + 5, w.top + 5);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }) && !manager.accepted);
    manager.drop(target);
    JAGE_CHECK(turn([&] { return manager.finishes == 1; }) && !manager.taken && count(events, p::EventType::FileDrop) == 0);
    reply = p::FileDrops::Accept;
    events.clear();
    manager.begin(list);
    manager.enter(target, "text/html");
    manager.at(target, w.left + 5, w.top + 5);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }) && !manager.accepted);
    manager.leave(target);
    manager.begin("http://a/b\r\nfile://another.machine/c\r\n");
    manager.enter(target);
    manager.at(target, w.left + 5, w.top + 5);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }) && !manager.accepted);
    manager.leave(target);
    (void)turn([] { return false; }, 0.1);
    JAGE_CHECK(count(events, p::EventType::FileDragMove) == 0 && count(events, p::EventType::FileDragLeave) == 0);

    // a long list comes in pieces, the button goes up before it is here
    std::string many;
    for (int i = 0; i < 20'000; ++i) many += "file:///pictures/a%20rather%20long%20folder/picture-" + std::to_string(i) + ".png\r\n";
    events.clear();
    manager.begin(many, 65'536);
    manager.enter(target);
    manager.at(target, w.left + 40, w.top + 50);
    manager.drop(target);
    JAGE_CHECK(turn([&] { return manager.finishes == 1; }, 10.0) && manager.taken && turn([&] { return count(events, p::EventType::FileDrop) == 1; }));
    const std::vector<std::string> got = p::dragged_files();
    std::printf("    %zu bytes of names in pieces: %zu files\n", many.size(), got.size());
    JAGE_CHECK(got.size() == 20'000 && got.back() == "/pictures/a rather long folder/picture-19999.png");

    // a source that says nothing is refused, one that goes is a leave
    events.clear();
    manager.answers = false;
    manager.begin(list);
    manager.enter(target);
    manager.at(target, w.left + 5, w.top + 5);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }) && !manager.accepted);
    manager.answers = true;
    manager.begin(list);
    manager.enter(target);
    manager.at(target, w.left + 5, w.top + 5);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }) && manager.accepted && count(events, p::EventType::FileDragLeave) == 0);
    (void)manager.api.XDestroyWindow(manager.display, std::exchange(manager.window, 0));
    (void)manager.api.XSync(manager.display, 0);
    JAGE_CHECK(turn([&] { return count(events, p::EventType::FileDragLeave) == 1; }));

    // beside an open chooser nothing is dropped, as beside a modal dialog
    Desktop desk;
    desk.program("zenity");
    std::vector<std::string> chosen;
    p::FileDialogDesc ask;
    ask.title = "Open";
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open);
    events.clear();
    manager.begin(list);
    manager.enter(target);
    manager.at(target, w.left + 5, w.top + 5);
    JAGE_CHECK(turn([&] { return manager.statuses == 1; }) && !manager.accepted && count(events, p::EventType::FileDragMove) == 0);
}

namespace {

// The desktop portal as its documentation describes it, on a bus of the test's own.
struct Portal {
    enum class Way : std::uint8_t { Answer, AnswerFirst, Cancel, Hold, Go };
    const d::Api& bus = d::api();
    std::string address;
    std::uint32_t version = 4;
    std::atomic<Way> way{Way::Answer};
    std::atomic<bool> stop{false}, serving{false}, gone{false};
    std::atomic<int> questions{0}, closes{0};
    std::vector<std::string> uris;
    // the last question, read by the test after `questions` moved
    std::string method, parent, title, folder, name, filter, pattern;
    bool multiple = false, directory = false;
    std::unique_ptr<jage::test::Thread> thread;

    void start(const std::string& at) {
        address = at;
        thread = std::make_unique<jage::test::Thread>([this] { run(); });
        const std::int64_t begun = p::monotonic_ns();
        while (!serving && p::monotonic_ns() - begun < 5'000'000'000LL) p::sleep_ns(5'000'000);
    }
    void end() { stop = true; if (thread != nullptr) { thread->join(); thread.reset(); } }
    ~Portal() { end(); }

    std::string string_at(d::Iter& it) const {
        const char* s = "";
        const int type = bus.dbus_message_iter_get_arg_type(&it);
        if (type == d::kString || type == d::kObjectPath) bus.dbus_message_iter_get_basic(&it, static_cast<void*>(&s));
        (void)bus.dbus_message_iter_next(&it);
        return s;
    }
    void send(d::Connection* c, d::Message* m) const {
        (void)bus.dbus_connection_send(c, m, nullptr);
        bus.dbus_message_unref(m);
        bus.dbus_connection_flush(c);
    }
    void respond(d::Connection* c, const std::string& request, const std::string& to, std::uint32_t code) const {
        d::Message* m = bus.dbus_message_new_signal(request.c_str(), "org.freedesktop.portal.Request", "Response");
        (void)bus.dbus_message_set_destination(m, to.c_str());
        d::Iter args{}, results{}, entry{}, value{}, list{};
        bus.dbus_message_iter_init_append(m, &args);
        (void)bus.dbus_message_iter_append_basic(&args, d::kUint32, &code);
        (void)bus.dbus_message_iter_open_container(&args, d::kArray, "{sv}", &results);
        if (code == 0) {
            const char* name_of = "uris";
            (void)bus.dbus_message_iter_open_container(&results, d::kDictEntry, nullptr, &entry);
            (void)bus.dbus_message_iter_append_basic(&entry, d::kString, static_cast<const void*>(&name_of));
            (void)bus.dbus_message_iter_open_container(&entry, d::kVariant, "as", &value);
            (void)bus.dbus_message_iter_open_container(&value, d::kArray, "s", &list);
            for (const std::string& u : uris) { const char* s = u.c_str(); (void)bus.dbus_message_iter_append_basic(&list, d::kString, static_cast<const void*>(&s)); }
            (void)bus.dbus_message_iter_close_container(&value, &list);
            (void)bus.dbus_message_iter_close_container(&entry, &value);
            (void)bus.dbus_message_iter_close_container(&results, &entry);
        }
        (void)bus.dbus_message_iter_close_container(&args, &results);
        send(c, m);
    }
    // Reads the options and names the request the way the documentation says.
    std::string read_question(d::Message* m, const std::string& sender) {
        multiple = directory = false;
        folder.clear();
        name.clear();
        filter.clear();
        pattern.clear();
        d::Iter at{}, options{};
        std::string token;
        if (bus.dbus_message_iter_init(m, &at) == 0) return {};
        parent = string_at(at);
        title = string_at(at);
        bus.dbus_message_iter_recurse(&at, &options);
        for (; bus.dbus_message_iter_get_arg_type(&options) == d::kDictEntry; (void)bus.dbus_message_iter_next(&options)) {
            d::Iter entry{}, value{}, deep{}, one{}, patterns{}, pair{};
            bus.dbus_message_iter_recurse(&options, &entry);
            const std::string key = string_at(entry);
            bus.dbus_message_iter_recurse(&entry, &value);
            if (key == "handle_token") token = string_at(value);
            if (key == "current_name") name = string_at(value);
            if (key == "multiple" || key == "directory") { d::Bool on = 0; bus.dbus_message_iter_get_basic(&value, &on); (key == "multiple" ? multiple : directory) = on != 0; }
            if (key == "current_folder") {
                bus.dbus_message_iter_recurse(&value, &deep);
                for (; bus.dbus_message_iter_get_arg_type(&deep) == d::kByte; (void)bus.dbus_message_iter_next(&deep)) { unsigned char b = 0; bus.dbus_message_iter_get_basic(&deep, &b); folder += static_cast<char>(b); }
            }
            if (key == "filters") {
                bus.dbus_message_iter_recurse(&value, &deep);
                bus.dbus_message_iter_recurse(&deep, &one);
                filter = string_at(one);
                bus.dbus_message_iter_recurse(&one, &patterns);
                bus.dbus_message_iter_recurse(&patterns, &pair);
                (void)bus.dbus_message_iter_next(&pair);
                pattern = string_at(pair);
            }
        }
        std::string from = sender.substr(1);
        std::replace(from.begin(), from.end(), '.', '_');
        return "/org/freedesktop/portal/desktop/request/" + from + "/" + token;
    }
    void run() {
        std::string why;
        d::Connection* c = d::connect(bus, address, why);
        if (c == nullptr) { std::printf("    the stand-in portal: %s\n", why.c_str()); return; }
        constexpr unsigned kDoNotQueue = 4;
        (void)bus.dbus_bus_request_name(c, "org.freedesktop.portal.Desktop", kDoNotQueue, nullptr);
        serving = true;
        while (!stop && bus.dbus_connection_read_write(c, 20) != 0) {
            while (d::Message* m = bus.dbus_connection_pop_message(c)) {
                const char* sender = bus.dbus_message_get_sender(m);
                const std::string to = sender != nullptr ? sender : "";
                if (bus.dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get") != 0) {
                    d::Message* reply = bus.dbus_message_new_method_return(m);
                    d::Iter args{}, value{};
                    bus.dbus_message_iter_init_append(reply, &args);
                    (void)bus.dbus_message_iter_open_container(&args, d::kVariant, "u", &value);
                    (void)bus.dbus_message_iter_append_basic(&value, d::kUint32, &version);
                    (void)bus.dbus_message_iter_close_container(&args, &value);
                    send(c, reply);
                } else if (bus.dbus_message_is_method_call(m, "org.freedesktop.portal.Request", "Close") != 0) {
                    ++closes;
                } else if (const bool save = bus.dbus_message_is_method_call(m, "org.freedesktop.portal.FileChooser", "SaveFile") != 0; save || bus.dbus_message_is_method_call(m, "org.freedesktop.portal.FileChooser", "OpenFile") != 0) {
                    const Way now = way;
                    method = save ? "SaveFile" : "OpenFile";
                    const std::string request = read_question(m, to);
                    if (now == Way::AnswerFirst) respond(c, request, to, 0);
                    d::Message* reply = bus.dbus_message_new_method_return(m);
                    d::Iter args{};
                    const char* handle = request.c_str();
                    bus.dbus_message_iter_init_append(reply, &args);
                    (void)bus.dbus_message_iter_append_basic(&args, d::kObjectPath, static_cast<const void*>(&handle));
                    send(c, reply);
                    if (now == Way::Answer) respond(c, request, to, 0);
                    if (now == Way::Cancel) respond(c, request, to, 1);
                    if (now == Way::Go) stop = true;
                    ++questions;
                }
                bus.dbus_message_unref(m);
            }
        }
        d::close(bus, c);
        gone = true;
    }
};

std::string doctor_line() {
    std::vector<jage::core::Finding> found;
    if (const jage::core::DoctorCheck* check = jage::core::find_doctor_check("dialogs"); check != nullptr) check->check({}, found);
    for (const jage::core::Finding& f : found) if (f.id == "dialogs.files" && f.severity == jage::core::Finding::Severity::Ok) return f.summary;
    return {};
}

}  // namespace

JAGE_TEST(x11_portal, the_desktop_portal_is_asked_first_and_doctor_names_who_asks) {
    if (!jage::test::windows_allowed()) return;
    Desktop desk;
    JAGE_CHECK(doctor_line() == "files and folders are chosen in the editor's own list");
    desk.program("kdialog");
    JAGE_CHECK(doctor_line() == "files and folders are chosen in kdialog");
    desk.program("zenity");
    JAGE_CHECK(doctor_line() == "files and folders are chosen in zenity");
    if (!d::api().error.empty()) { std::printf("    no portal here: %s\n", d::api().error.c_str()); return; }
    p::Process daemon;
    const std::string conf = desk.dir.child("bus.conf"), named = "--config-file=" + conf;  // it names no services, or the bus would start this machine's own portal
    JAGE_CHECK(p::write_text(conf, "<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/><allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>\n"));
    const std::string_view args[] = {named, "--nofork", "--nopidfile", "--print-address=1"};
    std::string address;
    JAGE_CHECK(daemon.start(p::ProgramClass::Toolchain, "/usr/bin/dbus-daemon", args) && daemon.read_until(address, "\n", 5000));
    address.resize(address.find('\n'));
    desk.env.set("DBUS_SESSION_BUS_ADDRESS", address);
    JAGE_CHECK(doctor_line() == "files and folders are chosen in zenity");  // a bus without a portal
    Portal portal;
    portal.uris = {"file:///a%20b/Gr%C3%BCn%20%22x%22%0Azwei.png", "file:///c/d"};
    portal.start(address);
    JAGE_CHECK(portal.serving && doctor_line() == "files and folders are chosen in the desktop portal's file chooser");

    Shown w("jage portal");
    Client hand;
    JAGE_CHECK(w.id != 0 && hand.ready());
    const std::string folder = desk.dir.child("my models");
    JAGE_CHECK(p::create_directories(folder));
    const p::FileFilter filters[] = {{"Bilder ü", "png"}};
    p::FileDialogDesc ask;
    ask.title = "Import \"Modell\"";
    ask.directory = folder;
    ask.filters = filters;
    ask.multiple = true;
    ask.parent = w.id;
    std::vector<std::string> chosen;
    const auto through = [&](p::FileDialogKind kind, Portal::Way way) {
        const int asked = portal.questions;
        portal.way = way;
        State state = p::begin_file_dialog(kind, ask, chosen);
        if (state == State::Open) state = ended(chosen);
        JAGE_CHECK(until([&] { return portal.questions == asked + 1; }));
        return state;
    };
    const std::vector<std::string> both = {"/a b/Grün \"x\"\nzwei.png", "/c/d"};
    JAGE_CHECK(through(p::FileDialogKind::Open, Portal::Way::Answer) == State::Answered && chosen == both);
    JAGE_CHECK(through(p::FileDialogKind::Open, Portal::Way::AnswerFirst) == State::Answered && chosen == both);
    char handle[32];
    std::snprintf(handle, sizeof handle, "x11:%lx", w.handle());
    JAGE_CHECK(portal.method == "OpenFile" && portal.parent == handle && portal.title == "Import \"Modell\"" && portal.multiple && !portal.directory);
    JAGE_CHECK(portal.folder == folder + std::string(1, '\0') && portal.filter == "Bilder ü" && portal.pattern == "*.[pP][nN][gG]");
    ask.multiple = false;
    JAGE_CHECK(through(p::FileDialogKind::Folder, Portal::Way::Answer) == State::Answered && chosen.size() == 1 && portal.directory && !portal.multiple && portal.filter.empty());
    ask.default_name = "Szene \xff.json";  // a byte that is no text stops nothing
    JAGE_CHECK(through(p::FileDialogKind::Save, Portal::Way::Answer) == State::Answered && portal.method == "SaveFile" && portal.name == "Szene .json");
    JAGE_CHECK(through(p::FileDialogKind::Open, Portal::Way::Cancel) == State::Cancelled && chosen.empty());
    // Escape in the window closes the portal's chooser too
    portal.way = Portal::Way::Hold;
    const int before = portal.questions;
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && until([&] { return portal.questions == before + 1; }));
    (void)pump(0.2);
    JAGE_CHECK(p::poll_file_dialog(chosen) == State::Open);
    constexpr unsigned kCodeEscape = 9;
    hand.tap(kCodeEscape);
    JAGE_CHECK(ended(chosen, 2.0) == State::Cancelled && until([&] { return portal.closes == 1; }));
    JAGE_CHECK(!desk.asked("zenity") && !desk.asked("kdialog"));
    // a portal that goes while it asks hands the question on, and is not asked again
    portal.way = Portal::Way::Go;
    desk.answer("zenity", "/from/zenity\n");
    JAGE_CHECK(p::begin_file_dialog(p::FileDialogKind::Open, ask, chosen) == State::Open && ended(chosen) == State::Answered && chosen == std::vector<std::string>{"/from/zenity"});
    daemon.kill();
}
