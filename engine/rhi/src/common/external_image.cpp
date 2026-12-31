// The shader requests of the external frame image's conversion pass (manual 08, "External frame images").
#include "external_image.hpp"

#include <source_location>

#include "jage/platform/file.hpp"
#include "jage/rhi/shader_code.hpp"

namespace jage::rhi {

shaders::CompileRequest external_image_request(std::string_view entry, shaders::Target target) {
    shaders::CompileRequest req;
    req.site = shaders::site_of(std::source_location::current());
    const std::string dir = platform::join(shaders::engine_library_path(), "rhi");
    const bool ycbcr = entry.find("YCbCr") != std::string_view::npos;
    req.source_path = platform::join(dir, ycbcr ? "external_image_ycbcr.slang" : "external_image.slang");
    req.search_paths.push_back(dir);
    req.entry = std::string(entry);
    req.stage = entry.starts_with("vs") ? shaders::Stage::Vertex : shaders::Stage::Fragment;
    req.target = target;
    return req;
}

namespace {
constexpr std::string_view kEntries[] = {"vsConvert", "fsConvert", "fsBackground", "fsBackgroundEncoded",
                                         "vsConvertYCbCr", "fsBackgroundYCbCr", "fsBackgroundYCbCrEncoded"};
}  // namespace

std::vector<shaders::CompileRequest> external_image_requests(ShaderCode code) {
    const shaders::Target target = shader_target(code);
    std::vector<shaders::CompileRequest> reqs;
    reqs.reserve(std::size(kEntries));
    for (const std::string_view entry : kEntries) reqs.push_back(external_image_request(entry, target));
    return reqs;
}

bool ask_external_image_stages(ShaderCode code, std::string& error) {
    const std::vector<shaders::CompileRequest> reqs = external_image_requests(code);
    const std::vector<shaders::CompileResult> results = shaders::compile_batch(reqs);
    for (std::size_t i = 0; i < results.size(); ++i) {
        if (!results[i].ok) {
            const char* file = kEntries[i].find("YCbCr") != std::string_view::npos ? "external_image_ycbcr.slang " : "external_image.slang ";
            error = std::string(file) + std::string(kEntries[i]) + ": " + results[i].diagnostics;
            return false;
        }
    }
    return true;
}

}  // namespace jage::rhi
