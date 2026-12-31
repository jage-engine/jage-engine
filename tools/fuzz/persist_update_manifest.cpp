// The content patch reader behind the origin's signed manifest: the harness signs the input with the development key and serves it
// from a folder, so Updater::check reaches the JSON, the identity and the content table against an empty base.
#include <string>

#include "fuzz.hpp"
#include "jage/build/pack.hpp"
#include "jage/persist/updater.hpp"
#include "jage/platform/file.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    namespace p = jage::platform;
    static const jage::build::SigningKey key = jage::build::SigningKey::development();
    const std::string& dir = jage::fuzz::scratch_directory("persist_update_manifest");
    const std::string origin = p::join(dir, "origin"), base = p::join(dir, "base");
    if (!p::create_directories(origin) || !p::create_directories(base)) return 0;
    if (!p::write_file(p::join(origin, "manifest.json"), input) || !p::write_text(p::join(origin, "manifest.sig"), key.sign_hex(input) + "\n")) return 0;
    jage::persist::UpdaterOptions options;
    options.base = base;
    options.content_root = base;
    options.trusted_key = key.public_hex();
    options.cache = p::join(dir, "cache");
    options.platform = "linux";
    jage::persist::Updater updater(options);
    jage::persist::UpdatePlan plan;
    std::string error;
    (void)updater.check(origin, plan, error);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::string hash(64, 'a');
    return {jage::fuzz::bytes_of(R"({"identity":{"build":"b2","sequence":2},"content":[{"path":"assets/a.png","hash":")" + hash + R"(","size":3},{"path":"assets/sub/b.txt","hash":")" + std::string(64, '0') + R"(","size":0}]})"),
            jage::fuzz::bytes_of(R"({"identity":{"build":"folder","sequence":"7"},"content":[]})")};
}

}  // namespace

JAGE_FUZZ_HARNESS(persist_update_manifest, run, seeds);
