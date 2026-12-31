// source: own, manual 15 "Impostors"
#pragma once
#include "jage/core/registry.hpp"
#include "jage/renderer/impostor.hpp"

namespace jage::renderer {

struct ImpostorSource {
    std::string_view name;
    assets::ImpostorPart (*build)();
    bool (*option)(std::string_view key, std::string_view value, assets::ImpostorSettings& settings);
};

extern core::Registry<ImpostorSource> impostor_sources;

}  // namespace jage::renderer
