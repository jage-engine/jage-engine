// The GL function tables loaded by name.
#include "gl_api.hpp"

namespace jage::rhi::gles {

#define JAGE_GLES_LOAD_REQUIRED(ret, name, args)                                         \
    gl.name = reinterpret_cast<decltype(gl.name)>(loader(#name, user));                  \
    if (gl.name == nullptr) { missing = #name; return false; }
#define JAGE_GLES_LOAD_OPTIONAL(ret, name, args) gl.name = reinterpret_cast<decltype(gl.name)>(loader(#name, user));

bool load(Gl30& gl, ProcLoader loader, void* user, const char*& missing) noexcept {
    JAGE_GLES30_FUNCTIONS(JAGE_GLES_LOAD_REQUIRED)
    return true;
}
bool load(Gl31& gl, ProcLoader loader, void* user, const char*& missing) noexcept {
    JAGE_GLES31_FUNCTIONS(JAGE_GLES_LOAD_REQUIRED)
    return true;
}
void load(GlExt& gl, ProcLoader loader, void* user) noexcept {
    JAGE_GLES_EXT_FUNCTIONS(JAGE_GLES_LOAD_OPTIONAL)
}

#undef JAGE_GLES_LOAD_OPTIONAL
#undef JAGE_GLES_LOAD_REQUIRED

}  // namespace jage::rhi::gles
