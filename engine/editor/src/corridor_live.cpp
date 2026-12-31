// The corridor of a dragged spline, live: one job at a time, the newest step first, swapped in on the frame's thread.
#include "corridor_live.hpp"

#include <algorithm>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "jage/vegetation/render.hpp"

namespace jage::editor {

CorridorLive::~CorridorLive() { if (job_) jobs::wait(job_->done); }

void CorridorLive::ask(CorridorStep step) {
    if (!busy() && !any_shown_) { stats_ = {}; showed_quads_ = showed_plants_ = false; }
    ++stats_.asked;
    next_ = std::make_unique<CorridorStep>(std::move(step));
}

void CorridorLive::frame(TerrainGround& ground, vegetation::VegetationRenderer* plants, std::string& error) {
    if (job_ && job_->done.done()) {
        const std::unique_ptr<Job> j = std::move(job_);
        stats_.build_ms = std::max(stats_.build_ms, j->ms);
        if (!j->dropped && !j->ok) error = j->error;
        if (!j->dropped && j->ok) {
            const std::int64_t began = platform::monotonic_ns();
            const terrain::GlobalRect& r = j->rect;
            (void)ground.show(r, [&](std::uint32_t x, std::uint32_t z, float& h, std::string&) { h = j->heights.heights[static_cast<std::size_t>(z - r.z0) * j->heights.width + (x - r.x0)]; return true; }, error);
            if (const terrain::QuadPatch& q = j->paint.quads; !q.quads.empty()) {
                (void)ground.show_quads({q.x, q.z, q.x + q.width - 1, q.z + q.depth - 1}, false, [&](std::uint32_t x, std::uint32_t z, std::uint8_t& layer, std::uint16_t& blend, std::string&) {
                    const terrain::QuadLayers& at = q.quads[std::size_t{z - q.z} * q.width + (x - q.x)];
                    if (layer != terrain::kCutQuad) layer = at.first;
                    blend = at.blend;
                    return true;
                }, error);
                showed_quads_ = true;
            }
            for (const PlantCells::Chunk& c : j->plants.chunks) {
                const std::int32_t cx = static_cast<std::int32_t>(c.x), cz = static_cast<std::int32_t>(c.z);
                showed_plants_ = true;
                if (plants == nullptr || !plants->resident().streamed(cx, cz)) continue;
                const std::uint32_t n = j->plants.quads, *p = j->plants.rect;
                const std::uint32_t x0 = std::max(p[0], c.x * n), z0 = std::max(p[1], c.z * n), x1 = std::min(p[2], c.x * n + n - 1), z1 = std::min(p[3], c.z * n + n - 1);
                std::vector<std::uint32_t> words;
                for (std::uint32_t z = z0; z <= z1; ++z) for (std::uint32_t x = x0; x <= x1; ++x) words.push_back(j->plants.words[std::size_t{z - p[1]} * (p[2] - p[0] + 1) + (x - p[0])]);
                (void)plants->set_cells(cx, cz, vegetation::CellRect{x0 - c.x * n, z0 - c.z * n, x1 - x0 + 1, z1 - z0 + 1}, words, error);
            }
            shown_ = j->step.rect;
            any_shown_ = true;
            ++stats_.shown;
            stats_.show_ms = std::max(stats_.show_ms, static_cast<double>(platform::monotonic_ns() - began) / 1e6);
        }
    }
    if (job_ || !next_) return;
    job_ = std::make_unique<Job>();
    Job* j = job_.get();
    j->step = std::move(*next_);
    next_.reset();
    j->rect = j->step.rect;
    if (any_shown_) j->rect.grow(shown_);
    jobs::JobDesc job;
    job.name = "editor.corridor.live";
    job.subsystem = "editor";
    job.signal = &j->done;
    job.fn = [j] {
        JAGE_PROFILE_ZONE("editor.corridor.live", "editor");
        const std::int64_t began = platform::monotonic_ns();
        const std::uint32_t r[4] = {j->rect.x0, j->rect.z0, j->rect.x1, j->rect.z1};
        std::vector<spline::CorridorGround::Sample> fresh;
        j->ok = spline::build_corridor_ground(j->step.directory, j->step.block, j->step.grid, r, j->step.runs, *j->step.ground, j->heights, fresh, j->error, j->step.root.get(), nullptr, &j->paint);
        if (j->ok && j->step.plants && r[2] > r[0] && r[3] > r[1] && (!j->paint.plants.bare.empty() || !j->step.ground->plants.empty())) {
            const std::uint32_t quads[4] = {r[0], r[1], r[2] - 1, r[3] - 1};
            spline::CorridorGround own;
            own.plants = j->step.ground->plants;
            j->ok = j->plants.read(j->step.directory, j->step.block, j->step.grid, quads, j->error, j->step.root.get());
            if (j->ok) (void)spline::clear_corridor_plants(own, quads, j->paint.plants.bare, j->plants.words);
        }
        j->ms = static_cast<double>(platform::monotonic_ns() - began) / 1e6;
    };
    jobs::run(std::move(job));
}

terrain::GlobalRect CorridorLive::end() {
    next_.reset();
    if (job_) job_->dropped = true;
    const terrain::GlobalRect r = any_shown_ ? shown_ : terrain::GlobalRect{};
    any_shown_ = false;
    shown_ = {};
    return r;
}

}  // namespace jage::editor
