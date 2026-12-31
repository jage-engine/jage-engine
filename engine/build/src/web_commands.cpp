#include <atomic>
#include <charconv>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "jage/assets/http.hpp"
#include "jage/core/command.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/termination.hpp"

namespace jage::build {
namespace {

namespace http = assets::http;

std::string_view mime(std::string_view path) {
    if (path.ends_with(".html")) return "text/html; charset=utf-8";
    if (path.ends_with(".js") || path.ends_with(".mjs")) return "text/javascript; charset=utf-8";
    if (path.ends_with(".wasm")) return "application/wasm";
    if (path.ends_with(".json")) return "application/json";
    if (path.ends_with(".css")) return "text/css";
    if (path.ends_with(".txt")) return "text/plain; charset=utf-8";
    if (path.ends_with(".png")) return "image/png";
    if (path.ends_with(".svg")) return "image/svg+xml";
    return "application/octet-stream";
}

bool resource(std::string_view url, std::string& path) {
    url = url.substr(0, url.find('?'));
    if (url == "/") { path = "index.html"; return true; }
    if (!url.starts_with('/')) return false;
    bool first = true;
    for (std::size_t i = 1; i < url.size(); ++i) {
        char c = url[i];
        if (c == '%') {
            if (i + 2 >= url.size()) return false;
            const char* digits = url.data() + i + 1;
            unsigned value = 0;
            const auto r = std::from_chars(digits, digits + 2, value, 16);
            if (r.ec != std::errc{} || r.ptr != digits + 2 || value == '/') return false;
            c = static_cast<char>(value);
            i += 2;
        }
        if (static_cast<unsigned char>(c) < 32 || c == '\\' || c == ':' || (first && (c == '/' || c == '.'))) return false;
        first = c == '/';
        path.push_back(c);
    }
    return !first;
}

int cmd_web(std::span<const std::string_view> args) {
    if ((args.size() != 2 && args.size() != 4) || args[0] != "serve" || args[1].empty() || args[1].starts_with("--") || (args.size() == 4 && args[2] != "--port")) {
        std::fputs(core::usage_text(*core::find_command("web")).c_str(), stdout);
        return 2;
    }
    std::uint16_t port = 8080;
    if (args.size() == 4) {
        const auto text = args[3];
        const auto r = std::from_chars(text.data(), text.data() + text.size(), port);
        if (r.ec != std::errc{} || r.ptr != text.data() + text.size()) { std::puts("--port takes 0 to 65535"); return 2; }
    }
    const std::string root = platform::absolute_path(args[1]);
    if (!platform::is_regular_file(platform::join(root, "index.html"))) { std::puts("web serve needs the export folder with index.html"); return 1; }
    http::Server server;
    std::string error;
    if (!server.listen("127.0.0.1", port, nullptr, error)) { std::printf("web serve: %s\n", error.c_str()); return 1; }
    std::atomic<bool> stop{false};
    const platform::TerminationStop on_termination(stop);
    const std::string suffix = server.port() == 80 ? "" : ":" + std::to_string(server.port());
    const std::string host = "127.0.0.1" + suffix;
    std::printf("http://%s/\n", host.c_str());
    std::fflush(stdout);
    http::ServerOptions options;
    options.workers = 4;
    options.max_body_bytes = 0;
    server.run([&](const http::Request& req, http::Response& res) {
        res.headers = {{"Cross-Origin-Opener-Policy", "same-origin"}, {"Cross-Origin-Embedder-Policy", "require-corp"},
                       {"Cross-Origin-Resource-Policy", "same-origin"}, {"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}};
        if (req.header("host") != host && req.header("host") != "localhost" + suffix) { res.status = 403; return; }
        if (req.method != "GET" && req.method != "HEAD") {
            res.status = 405;
            res.headers.push_back({"Allow", "GET, HEAD"});
            return;
        }
        std::string path;
        if (!resource(req.path, path) || !platform::read_file_below(root, path, std::uint64_t{1} << 31, res.body)) { res.status = 404; return; }
        res.status = 200;
        res.content_type = mime(path);
    }, {}, options, [&] { return stop.load(); });
    return 0;
}

}  // namespace
}  // namespace jage::build

JAGE_COMMAND("web", "build", "serve a web export on 127.0.0.1 with cross-origin isolation for the player's threads (port 8080 by default, 0 for a free port)",
             "serve <folder> [--port <number>]", &jage::build::cmd_web, None,
             {.values = "port", .first = 1});
