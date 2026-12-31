#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/terrain/copy.hpp"

namespace jage::editor {

enum class CopyObjects : std::uint8_t { None, Copy, Move };  // terrain_tool.hpp declares it too

// The objects that go along with a copy of ground (manual 42, "Copying areas"), found in the chunks' documents and placed on a job.
class ObjectCopy {
public:
    CopyObjects mode = CopyObjects::None;
    std::string world_name;
    std::shared_ptr<const scene::Document> world;
    std::map<std::string, scene::Document, std::less<>> documents;            // by chunk: the open ones as they are edited, then what was read
    std::map<std::string, std::vector<scene::Issue>, std::less<>> read;       // the chunks whose documents came from the disk, with their findings
    std::set<std::string, std::less<>> made;                                  // the chunks that had no document
    std::map<std::string, scene::Document, std::less<>> prefabs;              // edited and not saved, by path
    std::map<std::string, scene::Command, std::less<>> commands;              // what place() makes of each chunk's document
    std::vector<terrain::CopyPoint> points;                                   // where the objects stand; prepare_copy fills in their grounds
    std::size_t always_loaded = 0;                                            // the world document's own objects in the area: they stay
    std::size_t off_ground = 0;                                               // placed without ground below them, here or there
    std::size_t unmeasured = 0;                                               // whose model could not be read: only their place counts for a building

    [[nodiscard]] std::size_t buildings() const noexcept { return bodies_.size(); }  // those place() moved as one each

    // The root objects standing in the source, in the chunks it reaches and those around them.
    [[nodiscard]] bool pick(const scene::Project& project, const terrain::CopySpec& spec, const terrain::CopyProgress& progress, std::string& error);
    [[nodiscard]] bool place(const scene::Project& project, const terrain::CopySpec& spec, const terrain::CopyResult& result, const terrain::CopyProgress& progress, std::string& error);
    // The commands as files of a world whose documents nobody has open.
    [[nodiscard]] bool write_files(const scene::Project& project, terrain::StrokeEdit& edit, std::string& error);

private:
    struct Placement {
        enum class Kind : std::uint8_t { Transform, Affine, Earth } kind = Kind::Transform;
        double at[3] = {0, 0, 0}, rotation[4] = {0, 0, 0, 1}, scale[3] = {1, 1, 1}, matrix[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
        core::Vec3d ecef;
        bool transform = false;  // it has one, beside its place on the Earth too
    };
    struct Object { std::string chunk; scene::LocalId id; Placement was; };
    struct Body { double ground = 0, change = 0; };  // the ground under the footing it keeps to, and what the edge makes of it
    struct Landing { std::string chunk; scene::LocalId id; std::uint64_t stable = 0; };
    [[nodiscard]] bool load(const scene::Project& project, const std::string& chunk, std::string& error);
    [[nodiscard]] bool free_stables(const scene::Project& project, const terrain::CopyTransform& pose, const terrain::CopyProgress& progress, std::string& error);
    [[nodiscard]] bool find_bodies(const scene::Project& project, const terrain::CopyProgress& progress, std::string& error);
    std::vector<Object> objects_;
    std::vector<Body> bodies_;
    std::vector<std::int32_t> body_of_;  // by object, -1: it follows the ground alone
    streaming::EarthFrame earth_;
    std::map<std::pair<std::string, scene::LocalId>, Landing> landings_;  // of every object that goes, its children among them
    std::map<std::uint64_t, std::uint64_t> stables_;                      // of the copied ones, by the id of what they were copied from
};

}  // namespace jage::editor
