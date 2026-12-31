#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/version.hpp"
#include "jage/test/test.hpp"

namespace {

int g_calls = 0;

int handler(std::span<const std::string_view>) {
    ++g_calls;
    return 7;
}

const jage::core::Command kCommand{"probe-help", "test", "does a thing", "--out <file> [--json]", &handler};

int run(std::vector<std::string_view> args, std::string* help = nullptr) { return jage::core::run_command(kCommand, args, help); }

}  // namespace

JAGE_TEST(command, help_and_h_return_the_usage_and_never_call_the_handler) {
    g_calls = 0;
    for (const char* flag : {"--help", "-h"}) {
        std::string help;
        JAGE_CHECK(run({flag}, &help) == 0);
        JAGE_CHECK(help == "usage: jage probe-help --out <file> [--json]\n\ndoes a thing\n");
        help.clear();
        JAGE_CHECK(run({"--out", "x", flag}, &help) == 0 && !help.empty());
    }
    JAGE_CHECK(g_calls == 0);
}

JAGE_TEST(command, the_arguments_after_a_bare_double_dash_are_not_a_request_for_usage) {
    g_calls = 0;
    std::string help;
    JAGE_CHECK(run({"--out", "x", "--", "--help"}, &help) == 7);
    JAGE_CHECK(run({"--", "-h"}, &help) == 7);
    JAGE_CHECK(run({"--help", "--"}, &help) == 0);
    JAGE_CHECK(help.find("usage: jage probe-help") == 0);
    JAGE_CHECK(g_calls == 2);
}

JAGE_TEST(command, a_command_without_a_usage_names_only_itself) {
    const jage::core::Command bare{"bare", "test", "prints a line", "", &handler};
    JAGE_CHECK(jage::core::usage_text(bare) == "usage: jage bare\n\nprints a line\n");
    JAGE_CHECK(!jage::core::wants_help({}));
}

JAGE_TEST(command, every_other_argument_reaches_the_handler) {
    g_calls = 0;
    JAGE_CHECK(run({}) == 7);
    JAGE_CHECK(run({"--out", "x", "--json"}) == 7);
    JAGE_CHECK(run({"--helpful", "-help", "-H"}) == 7);
    JAGE_CHECK(g_calls == 3);
}

JAGE_COMMAND("probe-program", "test", "names the program", "", &handler, None);

// The help names the product first; cli.version pins the first line of jage version the same way.
JAGE_TEST(command, the_help_banner_names_the_product_and_its_version) {
    JAGE_CHECK(jage::core::kProductName == "JAGE Engine");
    JAGE_CHECK(jage::core::help_banner() == "JAGE Engine " + std::string(jage::core::version_name()) + "\n\n");
}

JAGE_TEST(command, a_help_function_answers_for_what_the_arguments_name) {
    g_calls = 0;
    const auto of = [](std::span<const std::string_view> args) { return args.front() == "thing" ? std::string("thing: its parameters\n") : std::string(); };
    const jage::core::Command with{"probe-sub", "test", "runs a thing", "<thing>", &handler, jage::core::CodeUse::None, nullptr, of};
    std::string help, other;
    JAGE_CHECK(jage::core::run_command(with, std::vector<std::string_view>{"thing", "--help"}, &help) == 0 && help == "thing: its parameters\n");
    JAGE_CHECK(jage::core::run_command(with, std::vector<std::string_view>{"other", "-h"}, &other) == 0 && other == "usage: jage probe-sub <thing>\n\nruns a thing\n" && g_calls == 0);
}

JAGE_TEST(command, the_usage_and_the_help_name_the_program_that_set_its_name) {
    const jage::core::Command bare{"bare", "test", "prints a line", "", &handler};
    JAGE_CHECK(jage::core::program_name() == "jage" && jage::core::help_text().starts_with("usage: jage <command> [args]\n\n"));
    jage::core::set_program_name("jage-tool");
    std::string help;
    JAGE_CHECK(jage::core::run_command(bare, std::vector<std::string_view>{"--help"}, &help) == 0 && help == "usage: jage-tool bare\n\nprints a line\n");
    const std::string all = jage::core::help_text();
    JAGE_CHECK(all.starts_with("usage: jage-tool <command> [args]\n\n") && all.find("\n  probe-program  names the program\n") != std::string::npos);
    jage::core::set_program_name({});
    JAGE_CHECK(jage::core::usage_text(bare) == "usage: jage bare\n\nprints a line\n");
}

namespace {
const std::string g_long_summary = std::string(600, 'w') + " ends here";
}  // namespace
JAGE_COMMAND("probe-long", "test", g_long_summary, "", &handler, None);

JAGE_TEST(command, the_help_keeps_a_summary_longer_than_any_line_buffer_whole) {
    const std::string all = jage::core::help_text();
    JAGE_CHECK(all.find("\n  probe-long     " + g_long_summary + "\n") != std::string::npos);
}
