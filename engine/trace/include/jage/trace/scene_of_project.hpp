#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/scene/document.hpp"
#include "jage/trace/scene.hpp"

namespace jage::trace {

struct ProjectSceneReading {
    std::uint32_t objects = 0;    // in the scene that is traced
    std::uint32_t moving = 0;     // left out: not marked static
    std::uint32_t parts = 0;      // a mesh's part with its material, as placed
    std::uint32_t cutouts = 0, glass = 0;  // of these parts
    std::vector<std::string> issues;       // what was taken otherwise than it draws, and why
};

// The standing meshes of a project's scene with their materials, for rays on the processor. No graphics device and no renderer runs.
class ProjectScene {
public:
    ProjectScene();
    ~ProjectScene();
    // `expanded`: the scene with its prefabs. `all`: also what is not marked static. Needs the job system. False: an asset did not load.
    [[nodiscard]] bool read(assets::Database& db, const scene::Document& expanded, bool all, std::string& error);
    // `count` copies of one model on a square, a metre of air between them: a scene to measure with.
    [[nodiscard]] bool read_copies(assets::Database& db, assets::AssetId model, std::uint32_t count, std::string& error);
    [[nodiscard]] const Scene& scene() const noexcept { return scene_; }
    [[nodiscard]] const ProjectSceneReading& reading() const noexcept { return reading_; }

private:
    struct Mesh;
    struct Surface;
    [[nodiscard]] Mesh* mesh(assets::Database& db, std::uint64_t id, std::string& error);
    using SurfaceOf = std::function<const Surface*(std::uint64_t material, std::string& why)>;
    [[nodiscard]] bool read_bodies(assets::Database& db, const scene::Document& expanded, const SurfaceOf& surface_of, std::string& error);
    void build();
    std::vector<std::unique_ptr<Mesh>> meshes_;
    std::vector<std::unique_ptr<Surface>> surfaces_;
    struct Part { const Mesh* mesh; std::size_t primitive; const Surface* surface; };
    std::vector<Part> parts_;  // by the scene's item number
    Scene scene_;
    ProjectSceneReading reading_;
};

}  // namespace jage::trace
