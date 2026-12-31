#pragma once
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "jage/renderer/impostor.hpp"

// Impostors made beside the frames (manual 15, "Impostors"): a bind hands over what its scene asks for and returns, one thread asks
// the cache, one bakes and captures what it lacks, the upload step binds it; until then the meshes draw.
namespace jage::renderer {

struct ImpostorWork {
    std::uint32_t loading = 0;   // of bound meshes: asked of the cache for the first time, or made and waiting for its upload
    std::uint32_t left = 0;      // of bound meshes, the cache lacks them: baked or captured now or next
    std::uint32_t refused = 0;   // not made, each reason told once; its meshes keep drawing
    std::uint64_t bound = 0;     // bound so far, one whose sources changed counted again
    std::uint64_t captured = 0, baked = 0;  // of them captured on the graphics device, and made at all rather than read
    std::uint64_t stopped = 0;   // begun and given up: their sources changed, or nobody draws them any more
    std::uint64_t steps = 0;     // views and steps done so far: a wait with a time limit begins anew with each
};

class ImpostorsBeside : public std::enable_shared_from_this<ImpostorsBeside> {
public:
    // Atlases wait for their upload while as much as they hold stays free; a view that does not draw takes none, and nothing more is made for it.
    ImpostorsBeside(Renderer& renderer, const scene::Project& project);
    ~ImpostorsBeside();  // waits for its threads, which end after the view or the step they are in
    // Its threads end after their step and ask the renderer nothing more, which may go at once: a view that closes never waits for a capture.
    void close();
    [[nodiscard]] bool closed() const noexcept;  // they have ended
    static void finish_closed();  // waits for the closed ones: before the job pool stops
    [[nodiscard]] static std::vector<std::shared_ptr<ImpostorsBeside>> take_closed();  // those that have ended, with their databases: any thread may free them
    [[nodiscard]] static bool threads_run();  // of closed ones
    ImpostorsBeside(const ImpostorsBeside&) = delete;
    ImpostorsBeside& operator=(const ImpostorsBeside&) = delete;

    // Any thread: all impostors `document` asks for, each drawn once its mesh is bound and it is made; those it asked for before
    // and no longer does are not made. Without a name nobody hears when a document ends asking.
    void want(std::vector<ImpostorRequest>&& requests, Renderer::AssetOwner owner, std::string_view document = {});
    // Any thread: the project's assets as they are now, null to open them again; every impostor is asked for again by its sources.
    void source(std::shared_ptr<assets::Database> db);
    // The render thread after its frame, or the frame thread behind the gate: the ready ones bound together. An array no loader
    // thread made is uploaded here, one after the other until `until_ns` (platform::monotonic_ns), and `spent`, the step's bytes, takes it.
    void upload(std::int64_t until_ns, std::uint64_t& spent);
    [[nodiscard]] ImpostorWork work() const;
    // A test's fault: while on, a bake or a capture waits before its next step, one that ends too with `ending`.
    static void hold(bool on, bool ending = false) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::renderer
