// source: own, manual 15 "Reflection probes"
#pragma once
#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {

// A renderer test-scene probe's failing return: its reason on the diagnostics channel, then false.
inline bool probe_failed(std::string_view probe, std::string_view why) {
    core::emit(core::Severity::Error, "renderer", std::string(probe) + ": " + std::string(why));
    return false;
}

// Two frames of a probe that must be byte-identical: false with the difference named.
inline bool probe_frames_equal(std::string_view probe, std::string_view what, std::span<const std::uint8_t> first, std::span<const std::uint8_t> second, std::uint32_t width) {
    if (first.size() == second.size() && std::equal(first.begin(), first.end(), second.begin())) return true;
    return probe_failed(probe, std::string(what) + ": two frames differ, " + rhi::describe_difference(first, second, width));
}

// A frame against its reference file within `tolerance` levels per channel: false with the file or the difference named.
inline bool probe_matches_reference(std::string_view probe, std::span<const std::uint8_t> pixels, const std::string& ref_path, std::uint32_t width, int tolerance = 4) {
    std::vector<std::uint8_t> ref;
    if (!platform::read_file(ref_path, ref)) return probe_failed(probe, "cannot read the reference " + ref_path);
    if (const std::size_t n = rhi::compare_reference(pixels, ref, tolerance); n != 0)
        return probe_failed(probe, std::to_string(n) + " bytes differ from " + ref_path + " by more than " + std::to_string(tolerance) + ", " + rhi::describe_difference(pixels, ref, width));
    return true;
}

// One low-profile compile of a probe: false with the entry and the compiler's words named.
inline bool probe_compiles_clean(std::string_view probe, const shaders::CompileRequest& req) {
    const shaders::CompileResult r = shaders::compile(req);
    if (r.ok && r.non_uniform.empty() && r.diagnostics.empty()) return true;
    std::string why = req.source_path + " " + req.entry + (r.ok ? "" : " does not compile") + (r.non_uniform.empty() ? "" : " indexes a resource non-uniformly");
    if (!r.diagnostics.empty()) why += ": " + r.diagnostics;
    return probe_failed(probe, why);
}

}  // namespace jage::renderer
