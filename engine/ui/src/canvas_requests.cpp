#include "jage/ui/canvas_requests.hpp"

#include <source_location>
#include <string>

#include "jage/platform/file.hpp"

namespace jage::ui {

std::vector<shaders::CompileRequest> canvas_requests(shaders::Target target) {
    const std::string lib = shaders::engine_library_path();
    const std::string site = shaders::site_of(std::source_location::current());
    struct Entry { const char* name; shaders::Stage stage; };
    static constexpr Entry kEntries[] = {{"vsMain", shaders::Stage::Vertex}, {"fsMain", shaders::Stage::Fragment}, {"vsFull", shaders::Stage::Vertex}, {"fsResolve", shaders::Stage::Fragment}};
    std::vector<shaders::CompileRequest> out;
    for (const Entry& e : kEntries) {
        shaders::CompileRequest req;
        req.site = site;
        req.source_path = platform::join(platform::join(lib, "ui"), "canvas.slang");
        req.search_paths.push_back(platform::join(lib, "rhi"));
        req.entry = e.name;
        req.stage = e.stage;
        req.target = target;
        out.push_back(std::move(req));
    }
    return out;
}

shaders::CompileRequest canvas_request(shaders::Target target, std::string_view entry) {
    for (shaders::CompileRequest& req : canvas_requests(target))
        if (req.entry == entry) return std::move(req);
    return {};
}

}  // namespace jage::ui
