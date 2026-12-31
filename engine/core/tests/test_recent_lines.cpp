#include "jage/core/recent_lines.hpp"
#include "jage/test/test.hpp"

#include <atomic>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace c = jage::core;

namespace {

constexpr c::LineName kFolders[] = {{"/Users/mara/Games/Moon Base", "<project>"}, {"/Applications/JAGE", "<engine>"}, {"/var/work/JAGE Game", "<project>"}, {"C:\\Users\\Mara S\\Moon", "<project>"}};
constexpr c::LineName kWords[] = {{"mara", "<user>"}, {"Mara Example", "<user>"}, {"studio-mac", "<host>"}, {"ab", "<user>"}};

std::string clean(std::string_view line) {
    char out[c::kRecentLineBytes];
    return std::string(out, c::clean_line(line, {kFolders, kWords}, out));
}

struct Case {
    std::string_view line, kept;
};

void check(const Case& k) {
    const std::string got = clean(k.line);
    if (got != k.kept) std::printf("line: %.*s\n want %.*s\n got  %s\n", static_cast<int>(k.line.size()), k.line.data(), static_cast<int>(k.kept.size()), k.kept.data(), got.c_str());
    JAGE_CHECK(got == k.kept);
}

void a_line_of_a_games_module();  // at the end, under the name of another file

std::string last_text() {
    c::RecentLine l;
    return c::recent_line_count() != 0 && c::recent_line(c::recent_line_count() - 1, l) ? std::string(l.text, l.text_size) : std::string();
}

}  // namespace

JAGE_TEST(recent_lines, a_path_below_the_project_or_the_engine_keeps_its_rest_and_every_other_its_file_name) {
    const Case cases[] = {
        {"cannot read /Users/mara/Games/Moon Base/Assets/Rock.png: missing", "cannot read <project>/Assets/Rock.png: missing"},
        {"cannot read \"/users/MARA/games/moon base\\Assets/Rock 2.png\"", "cannot read \"<project>/Assets/Rock 2.png\""},
        {"loaded /Applications/JAGE/share/fonts", "loaded <engine>/share/fonts"},
        {"in /private/var/work/JAGE Game/a.txt", "in <project>/a.txt"},
        {"open c:/users/mara s/moon/World.json", "open <project>/World.json"},
        {"cannot read /Users/mara/Clients/Acme/plan.pdf", "cannot read <path>/plan.pdf"},
        {"\"/Volumes/Big Disk/Acme Deal/new plan.pdf\" is missing", "\"<path>/new plan.pdf\" is missing"},
        {"cannot open /Volumes/Big Disk/Acme Deal/plan.pdf: denied", "cannot open <path>/plan.pdf: denied"},
        {"copied /home/x/My Files/a.png to /home/x/Secret Client/b.png", "copied <path>/b.png"},
        {"at C:\\Users\\MARAEX~1\\AppData\\Local\\Temp\\x.log", "at <path>/x.log"},
        {"at C:/Users\\Someone Else/Desktop\\notes.txt", "at <path>/notes.txt"},
        {"share \\\\server01\\Projects\\Acme\\scene.blend", "share <path>/scene.blend"},
        {"see file:///Users/mara/My%20Clients/plan.html now", "see <path>/plan.html now"},
        {"in ~/Clients/Acme", "in <path>"},
        {"up ../../Acme/key.json", "up <path>/key.json"},
        {"/Users/mara/Games/Moon Base/../Acme/plan.txt", "<path>/plan.txt"},
        {"/Users/mara/Games/Moon Base Two/a.txt", "<path>/a.txt"},
        {"and/or 3/4 of Assets/Rock.png", "and/or 3/4 of Assets/Rock.png"},
        // typographic marks, and an option's letters directly before a folder
        {"cannot read \xE2\x80\x9C/srv/Acme Deal/new plan.pdf\xE2\x80\x9D: missing", "cannot read \xE2\x80\x9C<path>/new plan.pdf\xE2\x80\x9D: missing"},
        {"\xE2\x80\x98/srv/Acme Deal\xE2\x80\x99 is no folder", "\xE2\x80\x98<path>\xE2\x80\x99 is no folder"},
        {"\xE2\x80\x9E/Users/mara/Games/Moon Base\xE2\x80\x9C opened", "\xE2\x80\x9E<project>\xE2\x80\x9C opened"},
        {"clang -I/srv/acme -c", "clang -I<path>"},
        {"clang -I../acme/include", "clang -I<path>"},
    };
    for (const Case& k : cases) check(k);
}

JAGE_TEST(recent_lines, an_address_a_query_and_a_person_or_machine_leave_the_line) {
    const Case cases[] = {
        {"GET https://user:pw@files.acme.com:8443/v1/pack.zip?token=abc&x=1 failed", "GET https://<host>/<path>/pack.zip? failed"},
        {"GET http://[fe80::1]:80/a#part", "GET http://<host>/a#"},
        {"joined 203.0.113.9:7777 in 12 ms", "joined <host>:7777 in 12 ms"},
        {"joined 2001:db8::ff00:42:8329", "joined <host>"},
        {"device 3c:22:fb:01:02:03 left", "device <host> left"},
        {"host game.acme.com refused", "host <host> refused"},
        {"mail to jane.doe@acme.com sent", "mail to <address> sent"},
        {"signed in as Mara on studio-mac", "signed in as <user> on <host>"},
        {"Mara Example wrote it, marathon did not", "<user> wrote it, marathon did not"},
        {"ab is too short for a name", "ab is too short for a name"},
        {"engine 0.9.1 draws 1.5 ms in System.Net at main.cpp:1204", "engine 0.9.1 draws 1.5 ms in System.Net at main.cpp:1204"},
        {"time 12:30:05 of jage::core::emit", "time 12:30:05 of jage::core::emit"},
        {"two\nlines\tand a tab", "two lines and a tab"},
        {"GET https://cdn.example/customers/acme/list", "GET https://<host>/<path>/list"},
        {"\xE2\x80\x9CMara\xE2\x80\x9D and Maras Mac, Mara\xE2\x80\x99s Mac", "\xE2\x80\x9C<user>\xE2\x80\x9D and <user>s Mac, <user>\xE2\x80\x99s Mac"},
        {"login build@studio, 1920x1080@60 and icon@2x.png", "login <address>, 1920x1080@60 and icon@2x.png"},
        {"Authorization: Bearer abc.def", "Authorization: <secret>"},
        {"sent Bearer abc.def-1 twice", "sent Bearer <secret> twice"},
        {"{\"access_token\": \"a b\", \"n\": 1}", "{\"access_token\": \"<secret>\", \"n\": 1}"},
        {"password=hunter2&x=1", "password=<secret>&x=1"},
        {"api_key: 12ab, next", "api_key: <secret>, next"},
        {"unexpected token: name", "unexpected token: name"},
    };
    for (const Case& k : cases) check(k);
}

JAGE_TEST(recent_lines, a_long_line_is_cleaned_before_it_is_cut) {
    // the name lies across the cut: cut first, "mar" would stay
    const std::string line = std::string(c::kRecentLineBytes - 4, 'x') + " mara";
    const std::string got = clean(line);
    JAGE_CHECK(got.size() <= c::kRecentLineBytes && got.find(" mar") == std::string::npos);
    const std::string wide = std::string(c::kRecentLineBytes - 1, 'x') + "\xC3\xA4";
    JAGE_CHECK(clean(wide).size() == c::kRecentLineBytes - 1);
}

JAGE_TEST(recent_lines, the_last_lines_stay_and_a_game_line_under_any_subsystem_is_only_counted) {
    c::set_diagnostic_sink([](const c::Diagnostic&, void*) {}, nullptr);
    c::emit(c::Severity::Info, "core", "before");
    JAGE_CHECK(c::recent_line_count() == 0);
    c::keep_recent_lines({kFolders, kWords});
    for (int i = 0; i < 40; ++i) c::emit(c::Severity::Info, "renderer", "line " + std::to_string(i));
    c::emit(c::Severity::Trace, "renderer", "a trace is not kept");
    {
        const c::GameLineScope own;
        c::emit(c::Severity::Error, "renderer", "the player's secret");
    }
    JAGE_CHECK(c::recent_line_count() == 40 && c::game_lines_left_out() == 1 && last_text() == "line 39");
    a_line_of_a_games_module();
    JAGE_CHECK(c::recent_line_count() == 40 && c::game_lines_left_out() == 2);
    c::RecentLine l;
    JAGE_CHECK(!c::recent_line(7, l) && !c::recent_line(40, l));
    JAGE_CHECK(c::recent_line(8, l) && std::string_view(l.text, l.text_size) == "line 8" && std::string_view(l.subsystem, l.subsystem_size) == "renderer" && l.severity == c::Severity::Info);
    c::emit(c::Severity::Warning, "core", "bad \xFF byte");
    JAGE_CHECK(last_text() == "bad ? byte");

    // four threads: a line a reader accepts is one line
    std::atomic<int> running{4};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            const std::string text(100 + static_cast<std::size_t>(t), static_cast<char>('a' + t));
            for (int i = 0; i < 20000; ++i) c::emit(c::Severity::Info, "core", text);
            running.fetch_sub(1);
        });
    bool whole = true;
    while (running.load() != 0) {
        const std::uint64_t next = c::recent_line_count();
        if (next < 60 || !c::recent_line(next - 1, l)) continue;
        const std::string_view text(l.text, l.text_size);
        whole = whole && !text.empty() && text.find_first_not_of(text[0]) == std::string_view::npos && text.size() == 100 + static_cast<std::size_t>(text[0] - 'a');
    }
    for (std::thread& t : threads) t.join();
    JAGE_CHECK(whole);
    c::stop_recent_lines();
    c::emit(c::Severity::Info, "core", "after");
    JAGE_CHECK(last_text() != "after");
    c::set_diagnostic_sink(nullptr, nullptr);
}

// macOS writes an accent apart from its letter in a file name, an address writes both encoded
JAGE_TEST(recent_lines, a_name_goes_in_every_form_and_a_device_only_while_its_line_is_written) {
    c::set_diagnostic_sink([](const c::Diagnostic&, void*) {}, nullptr);
    constexpr c::LineName words[] = {{"J\xC3\xBCrgen Wei\xC3\x9F", "<user>"}, {"Zo\xC3\xAB", "<user>"}};
    c::keep_recent_lines({{}, words});
    const auto kept = [](std::string_view line) {
        c::emit(c::Severity::Info, "core", line);
        return last_text();
    };
    JAGE_CHECK(kept("by J\xC3\xBCrgen Wei\xC3\x9F") == "by <user>" && kept("by J\xC3\x9CRGEN WEI\xC3\x9F") == "by <user>");
    JAGE_CHECK(kept("by Ju\xCC\x88rgen Wei\xC3\x9F") == "by <user>" && kept("by J%C3%BCrgen%20Wei%C3%9F") == "by <user>");
    JAGE_CHECK(kept("Zoe\xCC\x88 left") == "<user> left" && kept("Zoey left") == "Zoey left");
    {
        const c::RecentLineName device("Zoey's Pods", "<device>");
        JAGE_CHECK(kept("output coreaudio (Zoey's Pods), 48000 Hz") == "output coreaudio (<device>), 48000 Hz");
    }
    JAGE_CHECK(kept("Zoey's Pods") == "Zoey's Pods");
    c::stop_recent_lines();
    c::set_diagnostic_sink(nullptr, nullptr);
}

namespace {
#line 1 "/srv/Moon Base/source/native/moon.cpp"
void a_line_of_a_games_module() { c::emit(c::Severity::Info, "renderer", "the moon's secret"); }
}  // namespace
