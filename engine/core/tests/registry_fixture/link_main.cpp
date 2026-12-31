// ctest core.registry_link: the registrations of a library linked whole are in the program, and every refusal of the registry form.
#include <atomic>
#include <cstdio>
#include <mutex>
#include <new>
#include <thread>
#include <string>
#include <vector>

#include "fixture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"

namespace core = jage::core;

constinit core::Registry<FixtureEntry> g_fixture_registry{"fixture", "fixture", [](const FixtureEntry& e) noexcept { return e.name; }};

namespace {
struct Planted {
    std::string_view name;
    int value;
};
constinit core::Registry<Planted> g_planted{"planted", "plant", [](const Planted& e) noexcept { return e.name; }};
constinit core::Registry<Planted> g_late{"late", "plant", [](const Planted& e) noexcept { return e.name; }};
}  // namespace

constexpr unsigned kTwiceLine = __LINE__ + 1;
JAGE_REGISTER(g_planted, Planted{"twice", 1});
JAGE_REGISTER(g_planted, Planted{"twice", 2});
JAGE_REGISTER(g_planted, Planted{"", 3});
JAGE_REGISTER(g_late, Planted{"early", 1});
JAGE_REGISTER(core::command_registry, core::Command{"unstated", "plant", "a command without a code use", "", nullptr});

namespace {

// the site rule against the order of registration: the larger site registers first, the smaller site is kept
constinit core::Registry<Planted> g_order{"order", "plant", [](const Planted& e) noexcept { return e.name; }};
alignas(core::Registration<Planted>) unsigned char g_order_nodes[2][sizeof(core::Registration<Planted>)];
constexpr unsigned kSmallLine = __LINE__ + 1;
void register_small() { ::new (static_cast<void*>(g_order_nodes[0])) core::Registration<Planted>(g_order, Planted{"site", 1}); }
void register_large() { ::new (static_cast<void*>(g_order_nodes[1])) core::Registration<Planted>(g_order, Planted{"site", 2}); }

// eight threads push 1000 registrations each while a ninth makes the first read
constexpr int kThreads = 8, kEach = 1000;
constinit core::Registry<Planted> g_racing{"racing", "plant", [](const Planted& e) noexcept { return e.name; }};
char g_racing_names[kThreads][kEach][8];
alignas(core::Registration<Planted>) unsigned char g_racing_nodes[kThreads][kEach][sizeof(core::Registration<Planted>)];

}  // namespace

namespace {

std::vector<std::string> g_errors;
std::mutex g_errors_mutex;  // late registrations emit from the racing threads
void sink(const core::Diagnostic& d, void*) {
    if (d.severity != core::Severity::Error) return;
    const std::lock_guard<std::mutex> lock(g_errors_mutex);
    g_errors.push_back(std::string(d.subsystem) + ": " + std::string(d.message));
}

int g_failed = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failed;
}

bool has(std::string_view part) {
    for (const std::string& e : g_errors)
        if (e.find(part) != std::string::npos) return true;
    return false;
}

}  // namespace

int main() {
    core::set_diagnostic_sink(&sink, nullptr);
    // 1. the whole-archive link keeps the three registrations of a library nothing references, sorted
    const auto fixture = g_fixture_registry.all();
    check(fixture.size() == 3 && fixture[0].name == "alpha" && fixture[1].name == "beta" && fixture[2].name == "gamma", "the fixture library's three entries are in the program, sorted");
    // 3. the duplicate: the smaller line is kept, one Error on the registry's subsystem names the registry, the key and both lines
    const auto planted = g_planted.all();
    check(planted.size() == 1 && planted[0].value == 1, "of a name registered twice the smaller site is kept");
    check(g_planted.refused() == 2, "the duplicate and the empty name are refused");
    const std::string twice = "plant: registry planted: \"twice\" is registered twice (";
    std::size_t twice_count = 0;
    for (const std::string& e : g_errors)
        if (e.starts_with(twice) && e.find("link_main.cpp:" + std::to_string(kTwiceLine) + " and ") != std::string::npos &&
            e.find("link_main.cpp:" + std::to_string(kTwiceLine + 1) + "); the first is kept") != std::string::npos)
            ++twice_count;
    check(twice_count == 1, "exactly one Error names the registry, the key and both lines");
    // 4. an empty name
    check(has("plant: registry planted: a registration without a name ("), "an empty name is refused with an Error");
    // a command that does not state whether it runs project code
    check(core::find_command("unstated") == nullptr && core::command_registry.refused() == 1 && has("core: registry commands: \"unstated\" states no code use (None or Runs) ("),
          "a command without a code use is refused with an Error");
    // 5. a registration after the first read: refused at once and not in the table
    check(g_late.all().size() == 1, "the late registry holds its early entry");
    {
        const core::Registration<Planted> late(g_late, Planted{"late", 2});
        check(has("plant: registry late: \"late\" is registered after the registry was read ("), "a late registration is an Error at once");
    }
    check(g_late.all().size() == 1 && g_late.find("late") == nullptr && g_late.refused() == 1, "a late registration is not in the table");
    // the site rule does not follow the order of registration
    register_large();
    register_small();
    const auto order = g_order.all();
    check(order.size() == 1 && order[0].value == 1 && g_order.refused() == 1, "the smaller site is kept when the larger one registered first");
    check(has("plant: registry order: \"site\" is registered twice (") && has("link_main.cpp:" + std::to_string(kSmallLine) + " and "), "the duplicate names the kept, smaller site first");
    // registrations from eight threads against a first read: each one is in the table or refused as late, the table is the first reader's
    {
        for (int t = 0; t < kThreads; ++t)
            for (int i = 0; i < kEach; ++i) std::snprintf(g_racing_names[t][i], 8, "%d-%04d", t, i);
        std::atomic<bool> go{false};
        std::size_t first_size = 0;
        const Planted* first_data = nullptr;
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t)
            threads.emplace_back([&go, t] {
                while (!go.load()) {}
                for (int i = 0; i < kEach; ++i)
                    ::new (static_cast<void*>(g_racing_nodes[t][i])) core::Registration<Planted>(g_racing, Planted{std::string_view(g_racing_names[t][i], 6), i});
            });
        threads.emplace_back([&go, &first_size, &first_data] {
            while (!go.load()) {}
            const auto all = g_racing.all();
            first_size = all.size();
            first_data = all.data();
        });
        go.store(true);
        for (std::thread& t : threads) t.join();
        const auto all = g_racing.all();
        bool sorted = true;
        for (std::size_t i = 1; i < all.size(); ++i) sorted = sorted && all[i - 1].name < all[i].name;
        check(all.size() == first_size && (all.empty() || all.data() == first_data) && sorted, "the table is the first reader's, sorted and unique");
        check(all.size() + g_racing.refused() == static_cast<std::size_t>(kThreads * kEach), "every registration is in the table or refused as late");
        std::printf("racing registrations: %zu in the table, %zu refused as late\n", all.size(), g_racing.refused());
    }
    // 6. the sweep: the planted refusals, one Error per registry that refused something
    g_errors.clear();
    const std::size_t racing = g_racing.refused();
    const std::size_t problems = core::registry_problems();
    check(problems == 5 + racing, "registry_problems counts the planted refusals");
    check(has("plant: registry late: 1 registrations refused") && has("plant: registry planted: 2 registrations refused") && has("plant: registry order: 1 registrations refused"),
          "one Error per registry that refused");
    check(g_errors.size() == (racing != 0 ? 5u : 4u), "no Error for a registry that refused nothing");
    std::printf("%s\n", g_failed == 0 ? "registry link: passed" : "registry link: FAILED");
    return g_failed == 0 ? 0 : 1;
}
