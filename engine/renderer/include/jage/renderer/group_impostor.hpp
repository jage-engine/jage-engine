#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/renderer/components.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"

namespace jage::assets { class Database; }

// The impostor of a whole LOD group in documents (manual 15, "One impostor for a whole tree"): what it is made from, and the switch that sets one.
namespace jage::renderer {

// The LodMembers of a document by their group, read once for all of its groups.
class DocumentLodMembers {
public:
    struct Member { scene::LocalId entity; std::uint32_t level = 0; };
    explicit DocumentLodMembers(const scene::Document& doc);
    [[nodiscard]] std::span<const Member> of(scene::LocalId group) const noexcept;
private:
    std::map<scene::LocalId, std::vector<Member>> members_;
};

// The parts of `group`'s impostor in an expanded document, its level and its key, as the extractor finds them in the world; `why` names what is missing.
[[nodiscard]] bool read_group_impostor(const scene::Document& expanded, const DocumentLodMembers& members, const scene::Entity& group, ImpostorRequest& request, std::string& why);

// A mesh's box in its own space; false: it does not read.
using MeshBox = std::function<bool(std::uint64_t mesh, schema::Vec3& min, schema::Vec3& max)>;
// The boxes of a project's imported meshes, each read once; one thread at a time, any thread.
[[nodiscard]] MeshBox database_mesh_boxes(assets::Database& db);

// What the switch does to one prefab, scene object or placed model.
struct ImpostorSwitch {
    struct Stay { std::string entity, what; };   // below the root and not in the impostor
    struct Group { scene::LocalId entity; std::string name; std::uint32_t level = 0, levels = 0; std::size_t parts = 0; bool made = false; };
    std::vector<scene::Command> commands;        // on the document as it is saved; empty: it stands as asked
    std::vector<Group> groups;                   // the LOD groups with an impostor afterwards; `made`: by the switch
    std::vector<Stay> stays;
};
// Whether every LOD group of the tree below `root` has its impostor.
[[nodiscard]] bool impostor_switched_on(const scene::Document& expanded, scene::LocalId root);
// On: an Impostor on the LOD group at `root`, else on every group below it, else on a new group of one endless level that holds each renderer.
// Off: those components go, and with them a group that is as the switch makes one. `screen_fraction`: none keeps what is there. `load`: the prefabs `doc` names.
[[nodiscard]] bool switch_impostor(const scene::Document& doc, scene::LocalId root, bool on, std::optional<float> screen_fraction, const scene::PrefabLoader& load, const MeshBox& box, ImpostorSwitch& out, std::string& why);

}  // namespace jage::renderer
