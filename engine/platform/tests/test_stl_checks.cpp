#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/resource.h>
#endif

namespace p = jage::platform;

int stl_element_cxx14(const std::vector<int>& from, std::size_t at);  // stl_checks_cxx14.cpp

// stl-child <span|vector|string_view|cxx14> <index>: reads that element of four; the memory behind them is the child's own, so an unchecked read ends well
int stl_child(std::string_view type, std::string_view index) {
#if !defined(_WIN32)
    const struct rlimit none{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &none);
#endif
    volatile std::size_t at = static_cast<std::size_t>(index[0] - '0');
    int read = 0;
    if (type == "span") {
        const int eight[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        read = std::span<const int>(eight).first(4)[at];
    } else if (type == "vector" || type == "cxx14") {
        std::vector<int> four = {1, 2, 3, 4};
        four.reserve(8);
#if defined(_WIN32)
        if (type == "cxx14") jage::core::stl_check_told = [](const char*) { (void)std::fputs("told ", stderr); };
#endif
        read = type == "vector" ? four[at] : stl_element_cxx14(four, at);
    } else {
        read = std::string_view("abcdefgh").substr(0, 4)[at];
    }
    std::printf("read %d\n", read);
    return 0;
}

JAGE_TEST(stl_checks, an_index_past_the_end_ends_the_process_and_names_the_check) {
    const std::string self = p::executable_path();
    for (const std::string_view type : {"span", "vector", "string_view", "cxx14"}) {
        p::ProcessResult inside, outside;
        const std::string_view last[] = {"stl-child", type, "3"}, past[] = {"stl-child", type, "4"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, self, last, inside) && p::run_process(p::ProgramClass::Engine, self, past, outside));
        JAGE_CHECK(inside.exit_code == 0 && inside.stdout_text.starts_with("read "));
        const std::string_view said = outside.stderr_text;
        const bool named = said.find(type == "cxx14" ? "vector" : type) != std::string_view::npos &&
                           (said.find("out of range") != std::string_view::npos || said.find("out of bounds") != std::string_view::npos || said.find("Assertion '") != std::string_view::npos);
#if defined(_WIN32)
        const bool ended = static_cast<unsigned>(outside.exit_code) == 0xC0000409u;
        JAGE_CHECK(type != "cxx14" || said.starts_with("told "));  // one hook for every standard
#else
        const bool ended = outside.signal == SIGABRT;
#endif
        JAGE_CHECK(ended && outside.stdout_text.empty());
        JAGE_CHECK(named);
        if (!ended || !named) std::printf("    %.*s: exit %d, signal %d, stdout '%s', stderr '%s'\n", static_cast<int>(type.size()), type.data(), outside.exit_code, outside.signal, outside.stdout_text.c_str(), outside.stderr_text.c_str());
    }
}
