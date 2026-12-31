#include "jage/splash/stage_requests.hpp"

#include "jage/platform/file.hpp"

namespace jage::splash {

const std::vector<StageName>& stage_names() {
    static const std::vector<StageName> kStages = {{"splash_blur.slang", "vsMain", true}, {"splash_blur.slang", "fsBlur", false}, {"splash_composite.slang", "vsMain", true},
                                                   {"splash_composite.slang", "fsComposite", false}, {"splash_loading.slang", "vsMain", true}, {"splash_loading.slang", "fsLoading", false}};
    return kStages;
}

shaders::CompileRequest stage_request(std::string_view file, std::string_view entry, bool vertex, shaders::Target target, std::string site) {
    shaders::CompileRequest req;
    req.site = std::move(site);
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "splash"), file);
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.entry = std::string(entry);
    req.stage = vertex ? shaders::Stage::Vertex : shaders::Stage::Fragment;
    req.target = target;
    return req;
}

std::vector<shaders::CompileRequest> stage_requests(shaders::Target target, std::string_view site) {
    std::vector<shaders::CompileRequest> out;
    out.reserve(stage_names().size());
    for (const StageName& s : stage_names()) out.push_back(stage_request(s.file, s.entry, s.vertex, target, std::string(site)));
    return out;
}

}  // namespace jage::splash
