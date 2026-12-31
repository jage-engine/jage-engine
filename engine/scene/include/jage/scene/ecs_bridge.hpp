#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/scene/document.hpp"

namespace jage::scene {

// Instantiates an expanded document into an ECS world; a non-zero owner tags every entity with SceneOwner.
struct Instantiated { std::map<LocalId, ecs::Entity> entities; std::vector<ecs::Entity> order; std::vector<std::string> names; std::vector<Issue> issues; };  // names: the document names, as order
[[nodiscard]] Instantiated instantiate(const Document& doc, ecs::World& world, std::uint32_t owner = 0);
// The same in parts, in the same order: nothing else may change the world or the document before the last step. `with`: the components it takes.
class Instantiation {
public:
    Instantiation(const Document& doc, ecs::World& world, std::uint32_t owner = 0, std::function<bool(const schema::Type&)> with = {});
    [[nodiscard]] bool step();  // one entity in one pass; true once all are made
    [[nodiscard]] std::size_t done() const noexcept { return static_cast<std::size_t>(pass_) * ids_.size() + (pass_ == Pass::Done ? 0 : at_); }
    [[nodiscard]] std::size_t total() const noexcept { return static_cast<std::size_t>(Pass::Done) * ids_.size(); }
    [[nodiscard]] bool lacks_types() const noexcept { return lacks_types_; }  // a component of a type nobody registered was left out so far
    [[nodiscard]] Instantiated take() noexcept { return std::move(out_); }

private:
    enum class Pass : std::uint8_t { Create, Values, Enabled, Done };
    void create(LocalId id);
    void fill(LocalId id);
    void singletons();
    const Document& doc_;
    ecs::World& world_;
    std::uint32_t owner_ = 0;
    std::function<bool(const schema::Type&)> with_;
    std::vector<LocalId> ids_;
    std::vector<std::pair<std::uint64_t, ecs::Entity>> stable_;  // the document's own entities by stable id, sorted
    Instantiated out_;
    std::size_t at_ = 0;
    Pass pass_ = Pass::Create;
    bool lacks_types_ = false;
};

// document_asset_ids in parts, one entity a step; `document` may not change before the last one.
class DocumentAssetIds {
public:
    explicit DocumentAssetIds(const Document& document);
    [[nodiscard]] bool step();  // true once there is none left
    [[nodiscard]] std::vector<std::uint64_t> take();  // with the steps that are left

private:
    const Document& document_;
    std::vector<LocalId> next_;  // the next one last
    std::vector<std::uint64_t> out_;
    bool done_ = false;
};

// Whether neither the entity nor one of its parents has an `Enabled` whose value is false.
[[nodiscard]] bool enabled_in_hierarchy(const Document& doc, LocalId id);

enum class ValueUpdate : std::uint8_t { Same, Written, Mismatch };
// Writes `e`'s components that `with` takes into the entity made from it, as instantiate does; `stable_of`: the stable id of a local id, or 0.
// Mismatch, with nothing written: the entity holds other components than `e`, or a reference names nothing.
[[nodiscard]] ValueUpdate update_values(ecs::World& world, ecs::Entity into, const Entity& e, const std::function<bool(const schema::Type&)>& with,
                                        const std::function<std::uint64_t(LocalId)>& stable_of);

}  // namespace jage::scene
