// jage_fuzz_replay: every harness of tools/fuzz without libFuzzer, for the ctest entries fuzz.<harness> and the nightly's seed corpora.
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "jage/platform/entry.hpp"
#include "fuzz.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace {

const jage::fuzz::Harness* find(std::string_view name) {
    for (const jage::fuzz::Harness& h : jage::fuzz::harnesses())
        if (name == h.name) return &h;
    return nullptr;
}

// A harness's generator that builds no seed leaves its target an empty corpus, which proves nothing: that fails with the reason.
bool no_seeds(const jage::fuzz::Harness& h, std::size_t generated) {
    if (h.seeds == nullptr || generated != 0) return false;
    std::fprintf(stderr, "%s: its seed generator built no seed (an empty corpus proves nothing; the generator's reason is above)\n", h.name);
    return true;
}

int usage() {
    std::fprintf(stderr, "usage: jage_fuzz_replay --list | <harness> [file...] | --write-seeds <harness> <dir>\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    namespace p = jage::platform;
    p::quiet_system_error_boxes(p::CrashReports::Off);
    if (argc == 2 && std::strcmp(argv[1], "--list") == 0) {
        for (const jage::fuzz::Harness& h : jage::fuzz::harnesses()) std::printf("%s\n", h.name);
        return 0;
    }
    if (argc == 4 && std::strcmp(argv[1], "--write-seeds") == 0) {
        const jage::fuzz::Harness* h = find(argv[2]);
        if (h == nullptr) return usage();
        if (!p::create_directories(argv[3])) { std::fprintf(stderr, "cannot create %s\n", argv[3]); return 1; }
        std::size_t n = 0;
        if (h->seeds != nullptr)
            for (const jage::fuzz::Bytes& seed : h->seeds()) {
                if (!p::write_file(p::join(argv[3], "seed-" + std::to_string(n++)), seed)) { std::fprintf(stderr, "cannot write a seed into %s\n", argv[3]); return 1; }
            }
        std::printf("%s: %zu generated seeds\n", h->name, n);
        return no_seeds(*h, n) ? 1 : 0;
    }
    if (argc < 2 || argv[1][0] == '-') return usage();
    const jage::fuzz::Harness* h = find(argv[1]);
    if (h == nullptr) { std::fprintf(stderr, "no harness %s\n", argv[1]); return usage(); }
    std::size_t generated = 0, files = 0;
    if (h->seeds != nullptr)
        for (const jage::fuzz::Bytes& seed : h->seeds()) {
            (void)h->run(seed);
            ++generated;
        }
    for (int i = 2; i < argc; ++i) {
        std::vector<std::uint8_t> bytes;
        if (!p::read_file(argv[i], bytes)) { std::fprintf(stderr, "cannot read %s\n", argv[i]); return 1; }
        (void)h->run(bytes);
        ++files;
    }
    std::printf("%s: %zu generated seeds and %zu files replayed\n", h->name, generated, files);
    return generated + files == 0 || no_seeds(*h, generated) ? 1 : 0;
}
