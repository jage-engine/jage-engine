// platform.os_sources: what an external platform's own files, threads and processes share with the engine's common code.
#include <cstdio>
#include <string>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/os_sources.hpp"
#include "jage/platform/process.hpp"

namespace p = jage::platform;

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "os_sources: %s\n", what);
    ++g_failures;
}
std::string g_ended;
}  // namespace

int main(int argc, char** argv) {
    check(argc == 2, "usage: jage_os_sources_check <a folder that is not there>");
    if (argc != 2) return 2;
    const std::string folder = argv[1];

    check(p::detail::program_stated(p::ProgramClass::Toolchain, "sh"), "a start that states its class is refused");
    check(!p::detail::thread_stated(p::ThreadKind{}), "a thread that states no kind is let through");
    bool taken = false;
    check(p::detail::create_private_directory(folder, taken) && !taken, "the private folder was not made");
    check(!p::detail::create_private_directory(folder, taken) && taken, "a folder that is there is not told as taken");
    std::vector<std::uint8_t> bytes;
    check(!p::detail::read_stream(folder, bytes).has_value(), "a folder is read as a stream");

    // the deadline is common code: the child ends at it, its listener hears of it and the stand-in says why no stacks are there
    check(p::stood_child_stacks("sh").ends_with("sh.txt"), "the stacks file of a child has no name");
    const std::string stacks = p::join(folder, "stacks.txt");
    p::set_child_deadline(p::process_start_ns() + 1, stacks, [](std::string_view command, const p::ProcessResult&) { g_ended = command; });
    const std::string_view args[] = {"-c", "sleep 60"};
    p::ProcessResult result;
    check(p::run_process(p::ProgramClass::Toolchain, "/bin/sh", args, result), "the child did not start");
    check(result.timed_out, "the child was not ended at the deadline");
    check(g_ended == "/bin/sh -c sleep 60", "the deadline's listener did not hear of the child");
    check(result.stacks_error == "this platform reads no stacks of another process", "the missing stacks have no reason");
    if (g_failures == 0) std::printf("os_sources: ok\n");
    return g_failures == 0 ? 0 : 1;
}
