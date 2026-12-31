#include "jage/jobs/bench.hpp"

#include <algorithm>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"

namespace jage::jobs {
namespace {

struct Vec3 {
    float x, y, z;
};

void integrate(Vec3* p, const Vec3* v, std::size_t count) {
    for (std::size_t r = 0; r < count; ++r) {
        p[r].x += v[r].x * 0.016f;
        p[r].y += v[r].y * 0.016f;
        p[r].z += v[r].z * 0.016f;
    }
}

}  // namespace

bool bench_integration(unsigned workers, const BenchOptions& o, BenchResult& result) {
    if (started() || o.entities == 0 || o.chunk == 0 || o.rounds == 0) return false;
    std::vector<Vec3> pos(o.entities, Vec3{0, 0, 0});
    const std::vector<Vec3> vel(o.entities, Vec3{1.0f, 0.5f, 0.25f});
    const std::size_t chunks = (o.entities + o.chunk - 1) / o.chunk;
    Vec3* const p = pos.data();
    const Vec3* const v = vel.data();
    const auto chunk_range = [&](std::size_t k, std::size_t& begin, std::size_t& count) {
        begin = k * o.chunk;
        count = std::min(o.chunk, o.entities - begin);
    };
    const auto ms = [](std::int64_t from, std::int64_t to) { return static_cast<double>(to - from) / 1e6; };
    result = BenchResult{};
    result.workers = workers;
    result.chunks = chunks;
    const std::size_t batch = o.batch != 0 ? o.batch : std::max<std::size_t>(1, chunks / (4 * workers));
    result.jobs = (chunks + batch - 1) / batch;
    result.serial_ms = 1e30;
    for (unsigned i = 0; i < 3 + o.rounds / 4; ++i) {
        const std::int64_t t0 = platform::monotonic_ns();
        for (std::size_t k = 0; k < chunks; ++k) {
            std::size_t begin, count;
            chunk_range(k, begin, count);
            integrate(p + begin, v + begin, count);
        }
        result.serial_ms = std::min(result.serial_ms, ms(t0, platform::monotonic_ns()));
    }
    start(workers);
    std::vector<double> times;
    for (unsigned i = 0; i < 3 + o.rounds; ++i) {
        Counter c;
        const std::int64_t t0 = platform::monotonic_ns();
        parallel_for(ParallelForDesc{"integrate", "jobs", chunks, o.batch, [&](std::size_t b, std::size_t e) {
            for (std::size_t k = b; k < e; ++k) {
                std::size_t begin, count;
                chunk_range(k, begin, count);
                integrate(p + begin, v + begin, count);
            }
        }, &c});
        wait(c);
        const double t = ms(t0, platform::monotonic_ns());
        if (i >= 3) times.push_back(t);  // the first rounds warm the workers and the caches
    }
    result.stolen = stats().stolen;
    stop();
    std::sort(times.begin(), times.end());
    result.best_ms = times.front();
    result.median_ms = times[times.size() / 2];
    // every entity went through the same additions in the same order, so all of them are equal
    result.consistent = p[0].x > 0.0f && std::all_of(pos.begin(), pos.end(), [&](const Vec3& e) { return e.x == p[0].x && e.y == p[0].y && e.z == p[0].z; });
    return true;
}

}  // namespace jage::jobs
