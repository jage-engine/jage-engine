// The object renderers' registry and the null renderer.
#include "jage/audio/objects.hpp"

namespace jage::audio {
constinit core::Registry<ObjectRendererEntry> object_renderer_registry{"object renderers", "audio", [](const ObjectRendererEntry& e) noexcept { return e.name; }};

namespace {
// Takes the objects and plays none: the mixer's own record of them (Engine::objects) is what CI and a run without output look at.
class NullObjects final : public ObjectRenderer {
public:
    ObjectInfo info() const override { return {"null", "no output", kMaxObjects, true}; }
    void render(const ObjectBlock&, float*, std::uint32_t) noexcept override {}
};
std::unique_ptr<ObjectRenderer> make_null(const ObjectRendererDesc&, std::string&) { return std::make_unique<NullObjects>(); }

JAGE_OBJECT_RENDERER("null", &make_null, false);
}  // namespace

std::unique_ptr<ObjectRenderer> open_object_renderer(std::string_view name, const ObjectRendererDesc& desc, std::string& error) {
    ObjectRendererFactory factory = nullptr;
    for (const ObjectRendererEntry& e : object_renderer_registry.all())
        if (factory == nullptr && (name.empty() ? e.native : e.name == name)) factory = e.factory;
    if (factory == nullptr) {
        error = name.empty() ? std::string("this platform has no object renderer") : "no object renderer named " + std::string(name);
        return nullptr;
    }
    return factory(desc, error);
}

}  // namespace jage::audio
