// Sign the test layouts and record only the fake publisher's arguments and environment checks.
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/build/build.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace p = jage::platform;
namespace j = jage::core::json;

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc == 2 && (std::string_view(argv[1]) == "sign" || std::string_view(argv[1]) == "release")) {
        std::vector<std::uint8_t> bytes;
        if (!p::read_file("manifest.json", bytes)) return 1;
        auto signer = jage::build::SigningKey::development();
        if (std::string_view(argv[1]) == "release") signer.seed[0] ^= 1;
        std::puts(signer.public_hex().c_str());
        return p::write_text("manifest.sig", signer.sign_hex(bytes)) ? 0 : 1;
    }
    std::string key, fault, previous;
    if (argc < 3 || !p::read_text("fault", fault)) return 2;
    const bool expected = p::get_env("BUTLER_API_KEY", key) && key == "fixture-only-canary";
    j::Array args, files;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]).find("fixture-only-canary") != std::string_view::npos) return 3;
        args.emplace_back(argv[i]);
    }
    const bool push = std::string_view(argv[1]) == "push";
    if (push) {
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(argv[2], entries)) return 4;
        for (const auto& file : entries) files.emplace_back(file.name);
    }
    (void)p::read_text("calls", previous);
    const j::Value call(j::Object{{"args", j::Value(std::move(args))}, {"env", j::Value(expected)}, {"files", j::Value(std::move(files))}});
    if (!p::write_text("calls", previous + j::write_line(call)) || !expected) return 5;
    std::puts("private-tool-output");
    if (push && fault == "push") {
        std::fprintf(stderr, "401 Unauthorized: %s\n", key.c_str());
        return 6;
    }
    if (push) return 0;
    if (fault == "status") return 7;
    if (fault == "malformed") return 0;
    std::puts(R"({"type":"result","value":{"target":"studio/sample","channels":[{"name":"windows","head":{"id":41},"pending":{"id":42}},{"name":"mac","head":{"id":43},"pending":{}},{"name":"linux","head":{"id":44},"pending":{"id":0}},{"name":"android","head":{"id":45}},{"name":"web","head":{"id":46}},{"name":"preview","head":{"id":47}}]}})");
    return 0;
}
