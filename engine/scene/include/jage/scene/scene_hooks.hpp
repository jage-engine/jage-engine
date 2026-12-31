#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"

// What other subsystems do with a scene document's load, its end and its build (manual 11, "Scene hooks").
namespace jage::scene {

class Document;
class Project;

using SceneArrival = std::function<void(ecs::World&)>;

// `entering` runs with the expanded document right before its entities are made, `left` once the scene went; main thread.
struct SceneListener {
    void (*entering)(ecs::World& world, const Project& project, std::uint32_t scene, const Document& expanded) = nullptr;
    void (*left)(ecs::World& world, std::uint32_t scene) = nullptr;
    // Whether `entering` reads or derives for this document; `prepare` does that part on any thread, and what it returns hands a copy of
    // the result to each world it is called with, right before `entering`. Once `stop` is set it gives up soon: nobody takes its result.
    bool (*reads)(const Document& expanded) = nullptr;
    SceneArrival (*prepare)(const Project& project, const Document& expanded, const std::atomic<bool>* stop) = nullptr;
};
void add_scene_listener(SceneListener listener) noexcept;  // from a static registration
[[nodiscard]] bool scene_entering_reads(const Document& expanded);
[[nodiscard]] SceneArrival prepare_scene_entering(const Project& project, const Document& expanded, const std::atomic<bool>* stop = nullptr);
// Without `ahead` a listener that reads does it here.
void notify_scene_entering(ecs::World& world, const Project& project, std::uint32_t scene, const Document& expanded, SceneArrival ahead = {});
void notify_scene_left(ecs::World& world, std::uint32_t scene);

// prepare_scene_entering on a job that owns all it uses: an owner that goes before its end stops it and waits for nothing.
class SceneAhead : public std::enable_shared_from_this<SceneAhead> {
public:
    void start(const Project& project, std::shared_ptr<const Document> expanded);  // once; no job when no listener reads for the document
    void start(std::shared_ptr<const Project> project, std::shared_ptr<const Document> expanded);
    void stop() noexcept { stop_.store(true, std::memory_order_release); }
    [[nodiscard]] bool stopped() const noexcept { return stop_.load(std::memory_order_acquire); }
    [[nodiscard]] bool ready() const noexcept { return done_.done(); }
    void wait() { jobs::wait(done_); }
    [[nodiscard]] SceneArrival take() { return std::exchange(arrival_, SceneArrival{}); }  // once ready
private:
    void submit(std::shared_ptr<const Project> project, std::shared_ptr<const Document> expanded);
    jobs::Counter done_;
    std::atomic<bool> stop_{false};
    SceneArrival arrival_;
};

// A frame polls these reads. Only explicit waits and boot wait for their completion.
using SceneReads = std::vector<std::shared_ptr<std::atomic_bool>>;
using SceneBinding = std::function<void(ecs::World&, std::span<const ecs::Entity>)>;
[[nodiscard]] SceneBinding prepare_scene_files(const Project& project, const Document& expanded, bool immediate, SceneReads* reads = nullptr);

// A file derived from a scene, which a build ships as `<folder>/<scene><extension>` in the scene's item. `bake` leaves `bytes` empty for a
// scene without one; false with the reason when it cannot be made, or when `stop` (null: none) was set meanwhile.
struct SceneFile {
    std::string_view folder, extension;
    bool (*bake)(const Project& project, const Document& expanded, std::vector<std::uint8_t>& bytes, std::string& error, const std::atomic<bool>* stop) = nullptr;
    SceneBinding (*prepare)(const Project&, const Document&, bool immediate, SceneReads*) = nullptr;
};
void add_scene_file(SceneFile file);
[[nodiscard]] std::span<const SceneFile> scene_files() noexcept;
[[nodiscard]] std::string scene_file_path(std::string_view folder, std::string_view scene, std::string_view extension);

}  // namespace jage::scene
