// The Sky's texture assets (manual 38, "The moon apart from its light"): a document's Sky.moon_face is read beside the frame and bound
// by its id, where the sky source finds it once it is in the store.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/document.hpp"

namespace jage::weather {
namespace {
using core::json::Value;

// the moon faces a document's Sky components name
std::vector<std::uint64_t> moon_faces(const scene::Document& doc) {
    std::vector<std::uint64_t> ids;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        const auto sky = e->components.find("Sky");
        if (sky == e->components.end() || sky->second.type() != core::json::Type::Object) continue;
        const Value* face = sky->second.find("moon_face");
        if (face == nullptr || face->type() != core::json::Type::String || face->as_string().empty()) continue;
        const std::uint64_t asset = std::strtoull(face->as_string().c_str(), nullptr, 16);
        if (asset != 0 && std::find(ids.begin(), ids.end(), asset) == ids.end()) ids.push_back(asset);
    }
    return ids;
}

bool bind_sky_assets(assets::Database& db, const scene::Document& doc, std::vector<renderer::SinkDocument>& bind_too, std::string& error) {
    (void)db;
    (void)error;
    std::vector<std::uint64_t> faces = moon_faces(doc);
    if (faces.empty()) return true;
    renderer::SinkDocument& sink = bind_too.emplace_back();
    sink.label = (!doc.name().empty() ? std::string(doc.name()) : std::string(doc.directory())) + " Sky.moon_face";
    sink.textures = std::move(faces);
    return true;
}

bool names_sky(std::string_view component) { return component == "Sky"; }

bool read_sky_assets(assets::Database& db, const scene::Document& doc, std::vector<renderer::SinkDocument>& bind_too, const std::shared_ptr<const renderer::DocumentAsker>& asker,
                     std::vector<std::shared_ptr<const void>>& expected, std::string& error) {
    (void)asker;
    (void)expected;
    return bind_sky_assets(db, doc, bind_too, error);
}

[[maybe_unused]] const bool g_sky_sink = (renderer::register_document_asset_sink(&bind_sky_assets, {&names_sky, nullptr, &read_sky_assets}), true);
}  // namespace
}  // namespace jage::weather
