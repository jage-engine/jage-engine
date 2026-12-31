#include "jage/build/shared_shaders.hpp"

#include <string_view>
#include <utility>

#include "jage/assets/http.hpp"

namespace jage::build {
namespace {

constexpr std::uint64_t kMostBytes = std::uint64_t{64} << 20;  // no compiled stage comes near it

class CacheServerStore final : public shaders::SharedStore {
public:
    explicit CacheServerStore(assets::CacheServerClient server) : total_ms_(server.shader_timeout_ms), writes_(may_write(server)), cache_(std::string_view(), std::move(server)) {}
    bool answers() override { return cache_.remote_allowed(); }
    bool fetch(const core::Sha256& key, const std::atomic<bool>* stop, std::vector<std::uint8_t>& out) override { return cache_.read_remote(key, out, limits(stop)); }
    bool store(const core::Sha256& key, const std::atomic<bool>* stop, std::span<const std::uint8_t> bytes) override { return writes_ && cache_.write_remote(key, bytes, limits(stop)); }

private:
    // a server on another machine takes no write without a token (manual 10, "Open mode")
    static bool may_write(const assets::CacheServerClient& server) {
        assets::http::Url url;
        return !server.token.empty() || (assets::http::parse_url(server.url, url) && assets::http::is_loopback_host(url.host));
    }
    assets::RemoteLimits limits(const std::atomic<bool>* stop) const { return {.total_ms = total_ms_, .max_bytes = kMostBytes, .stop = stop}; }

    int total_ms_;
    bool writes_;
    assets::DerivationCache cache_;  // the server alone: the local copy is the shader cache's own entry
};

}  // namespace

std::unique_ptr<shaders::SharedStore> make_shader_store(assets::CacheServerClient server) { return std::make_unique<CacheServerStore>(std::move(server)); }

void share_compiled_shaders() {
    assets::CacheServerClient server = assets::cache_server_for_project({});
    if (server.url.empty()) return;
    server.token = assets::cache_token_from_environment();
    static shaders::SharedStore* const store = make_shader_store(std::move(server)).release();  // never destroyed: a job may compile while the process ends
    shaders::set_shared_store(store);
}

}  // namespace jage::build
