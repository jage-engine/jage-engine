// `jage net session join` as a page (manual 25, "Browser clients"), driven by join.mjs: the ticket comes from an account service of another origin.
#include <sys/stat.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/http.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/net/link.hpp"

namespace {

void print(const jage::core::Diagnostic& d, void*) {
    std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}

int fail(const std::string& why) {
    std::fprintf(stderr, "join page: %s\n", why.c_str());
    return 2;
}

}  // namespace

// arguments: <ticket url> <login> <endpoint> [option of net session join]...
int main(int argc, char** argv) {
    jage::core::set_diagnostic_sink(&print, nullptr);
    if (argc < 4) return fail("usage: <ticket url> <login> <endpoint> [option]...");
    jage::net::UdpLink udp;
    if (udp.open(jage::net::Address::ipv4(0, 0, 0, 0, 0))) return fail("a page opened a UDP socket");

    namespace http = jage::assets::http;
    const std::string body = "{\"endpoint\":\"" + std::string(argv[3]) + "\"}";
    http::Options o;
    o.timeout_ms = 20000;
    o.deadline_ns = http::small_answer_deadline(o.timeout_ms, body.size());
    o.headers.push_back({"Content-Type", "application/json"});
    o.bearer = "no session";
    http::Response r;
    if (http::request("POST", argv[1], {reinterpret_cast<const std::uint8_t*>(body.data()), body.size()}, r, o)) return fail("a bearer token with a space left the page");
    o.bearer = "unknown";
    if (!http::request("POST", argv[1], {reinterpret_cast<const std::uint8_t*>(body.data()), body.size()}, r, o) || r.status != 401) return fail("a login the service does not know was not answered with 401");
    o.bearer = argv[2];
    if (!http::request("POST", argv[1], {reinterpret_cast<const std::uint8_t*>(body.data()), body.size()}, r, o) || r.status != 200 || r.content_type != "application/octet-stream") return fail("no ticket, status " + std::to_string(r.status));

    constexpr const char* ticket = "/ticket.bin";
    std::FILE* f = std::fopen(ticket, "wb");
    const bool written = f != nullptr && std::fwrite(r.body.data(), 1, r.body.size(), f) == r.body.size();
    if (f != nullptr) std::fclose(f);
    if (!written || ::chmod(ticket, 0600) != 0) return fail("the ticket was not written");
    std::vector<std::string_view> args = {"session", "join", argv[3], "--token", ticket};
    for (int i = 4; i < argc; ++i) args.emplace_back(argv[i]);
    const jage::core::Command* net = jage::core::find_command("net");
    return net == nullptr ? fail("the module carries no net command") : net->fn(args);
}
