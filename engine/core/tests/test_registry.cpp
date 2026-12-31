#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/registry.hpp"
#include "jage/core/probes.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;

namespace {

struct Item {
    std::string_view name, group;
    int value;
};

constinit core::Registry<Item> g_sorted{"test sorted", "core", [](const Item& i) noexcept { return i.name; }};
constinit core::Registry<Item> g_grouped{"test grouped", "core", [](const Item& i) noexcept { return i.name; }, [](const Item& i) noexcept { return i.group; }};
constinit core::Registry<Item> g_empty{"test empty", "core", [](const Item& i) noexcept { return i.name; }};

}  // namespace

JAGE_REGISTER(g_sorted, Item{"delta", "", 4});
JAGE_REGISTER(g_sorted, Item{"alpha", "", 1});
JAGE_REGISTER(g_sorted, Item{"echo", "", 5});
JAGE_REGISTER(g_sorted, Item{"Bravo", "", 2});
JAGE_REGISTER(g_sorted, Item{"charlie", "", 3});
JAGE_REGISTER(g_grouped, Item{"probe", "water", 1});
JAGE_REGISTER(g_grouped, Item{"probe", "core", 2});
JAGE_REGISTER(g_grouped, Item{"zeta", "core", 3});

namespace {

// registrations made by a loop into a static buffer before the first read, with a key function that counts its calls
std::atomic<int> g_calls{0};
std::string_view counted(const Item& i) noexcept {
    g_calls.fetch_add(1, std::memory_order_relaxed);
    return i.name;
}
constinit core::Registry<Item> g_large{"test large", "core", &counted};
constinit core::Registry<Item> g_threads{"test threads", "core", [](const Item& i) noexcept { return i.name; }};
char g_names[2][1000][5];
alignas(core::Registration<Item>) unsigned char g_storage[2][1000][sizeof(core::Registration<Item>)];

void fill(core::Registry<Item>& r, int which) {
    for (int i = 0; i < 1000; ++i) {
        std::snprintf(g_names[which][i], 5, "%04d", (i * 7919) % 1000);
        ::new (static_cast<void*>(g_storage[which][i])) core::Registration<Item>(r, Item{std::string_view(g_names[which][i], 4), "", i});
    }
}

}  // namespace

JAGE_TEST(registries, entries_come_back_sorted_bytewise_and_are_found_by_name) {
    const auto all = g_sorted.all();
    JAGE_CHECK(all.size() == 5);
    const std::string_view order[] = {"Bravo", "alpha", "charlie", "delta", "echo"};
    for (std::size_t i = 0; i < 5 && i < all.size(); ++i) JAGE_CHECK(all[i].name == order[i]);
    for (const std::string_view n : order) JAGE_CHECK(g_sorted.find(n) != nullptr && g_sorted.find(n)->name == n);
    JAGE_CHECK(g_sorted.find("foxtrot") == nullptr && g_sorted.find("") == nullptr && g_sorted.refused() == 0);
}

JAGE_TEST(registries, a_group_sorts_first_and_separates_one_key_in_two_groups) {
    const auto all = g_grouped.all();
    JAGE_CHECK(all.size() == 3 && all[0].group == "core" && all[0].name == "probe" && all[1].name == "zeta" && all[2].group == "water");
    JAGE_CHECK(g_grouped.find("core", "probe")->value == 2 && g_grouped.find("water", "probe")->value == 1 && g_grouped.find("water", "zeta") == nullptr);
    JAGE_CHECK(g_grouped.refused() == 0);
}

JAGE_TEST(registries, a_search_of_a_thousand_entries_calls_the_key_function_eleven_times_at_most) {
    fill(g_large, 0);
    JAGE_CHECK(g_large.all().size() == 1000);
    int most = 0;
    for (const std::string_view n : {"0000", "0499", "0999", "0500", "zzzz"}) {
        g_calls.store(0);
        const Item* found = g_large.find(n);
        JAGE_CHECK((found != nullptr) == (n != "zzzz"));
        most = std::max(most, g_calls.load());
    }
    std::printf("    key function calls of one find over 1000 entries: at most %d\n", most);
    JAGE_CHECK(most <= 11);
}

JAGE_TEST(registries, a_registry_without_a_registration_is_empty_and_not_listed) {
    JAGE_CHECK(g_empty.all().empty() && g_empty.find("x") == nullptr && g_empty.refused() == 0);
    for (const core::RegistryInfo& r : core::registries()) JAGE_CHECK(r.name != "test empty");
}

JAGE_TEST(registries, eight_threads_reading_a_fresh_registry_get_one_table) {
    fill(g_threads, 1);
    const Item* data[8] = {};
    std::size_t sizes[8] = {};
    std::vector<jage::test::Thread> threads;
    for (int t = 0; t < 8; ++t) threads.emplace_back([&, t] { const auto all = g_threads.all(); data[t] = all.data(); sizes[t] = all.size(); });
    for (jage::test::Thread& t : threads) t.join();
    for (int t = 0; t < 8; ++t) JAGE_CHECK(data[t] == data[0] && sizes[t] == 1000 && data[0] != nullptr);
}

JAGE_TEST(registries, the_list_names_this_files_registries_with_their_counts_by_name) {
    const std::vector<core::RegistryInfo> list = core::registries();
    for (std::size_t i = 1; i < list.size(); ++i) JAGE_CHECK(list[i - 1].name <= list[i].name);
    std::size_t seen = 0;
    for (const core::RegistryInfo& r : list) {
        if (r.name == "test sorted") { JAGE_CHECK(r.entries == 5 && r.refused == 0 && r.subsystem == "core"); ++seen; }
        if (r.name == "test grouped") { JAGE_CHECK(r.entries == 3); ++seen; }
    }
    JAGE_CHECK(seen == 2);
}

JAGE_COMMAND_MORE("registry-test", "test", "registry test", "", [](std::span<const std::string_view>) { return 0; }, [] { return std::string("more"); }, None);
JAGE_TEST_SCENE_PROBE("shared", "test-b", [] { return true; });
JAGE_TEST_SCENE_PROBE("shared", "test-a", [] { return true; });
JAGE_DOCS_SECTION("registry-test.md", [](std::string& out) { out += "test"; });

JAGE_TEST(registries, the_inventory_covers_commands_grouped_probes_and_docs) {
    const auto list = core::registries();
    const auto listed = [&](std::string_view name, std::size_t count) {
        return std::any_of(list.begin(), list.end(), [&](const core::RegistryInfo& r) {
            return r.name == name && r.subsystem == "core" && r.entries == count && count != 0;
        });
    };
    JAGE_CHECK(listed("commands", core::commands().size()));
    JAGE_CHECK(listed("probes", core::probes().size()));
    JAGE_CHECK(listed("docs sections", core::docs_sections().size()));
    const auto* cmd = core::find_command("registry-test");
    JAGE_CHECK(cmd && cmd->more && cmd->more() == "more");
    std::string groups;
    bool sweep = false;
    for (const auto& p : core::probes()) {
        if (p.name == "shared") groups += p.subsystem;
        if (p.subsystem == "core" && p.name == "registries") sweep = p.fn();
    }
    JAGE_CHECK(groups == "test-atest-b" && sweep);
    std::string page;
    for (const auto& section : core::docs_sections())
        if (section.file == "registries.md") section.fn(page);
    std::size_t pos = 0;
    for (const auto& r : list) {
        const std::string row = "| " + std::string(r.name) + " | " + std::string(r.subsystem) + " |\n";
        pos = page.find(row, pos);
        JAGE_CHECK(pos != std::string::npos);
        if (pos == std::string::npos) break;
        pos += row.size();
    }
}
