#pragma once
// Compiled shaders through the machine's cache server (manual 07, "The shared cache").
#include <memory>

#include "jage/assets/assets.hpp"
#include "jage/shaders/shared_cache.hpp"

namespace jage::build {

// A store on this cache server.
[[nodiscard]] std::unique_ptr<shaders::SharedStore> make_shader_store(assets::CacheServerClient server);
// Installs one on the machine's server, when it names one, for the rest of the process: every compile of jage asks it before the compiler runs.
// Never a project's own server: what it answers goes into the shader cache all projects of the machine share.
void share_compiled_shaders();

}  // namespace jage::build
