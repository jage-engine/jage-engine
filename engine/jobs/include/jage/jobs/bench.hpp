#pragma once
#include <cstddef>
#include <cstdint>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::jobs {

// The D19 section 4 bench: position-velocity integration over ECS-sized chunks in parallel_for batches, run by `jage jobs bench` and jobs.bench.
struct BenchOptions {
    std::size_t entities = 1000000;
    std::size_t chunk = 510;  // entities per chunk: the ECS's Position and Velocity chunk
    std::size_t batch = 0;    // chunks per job; 0 is parallel_for's default of four jobs per worker
    unsigned rounds = 30;
};

struct BenchResult {
    unsigned workers = 0;
    std::size_t chunks = 0;
    std::size_t jobs = 0;  // jobs per round
    double serial_ms = 0;  // the same loop on the calling thread, best round
    double best_ms = 0;    // parallel_for over the chunks, best round
    double median_ms = 0;
    std::uint64_t stolen = 0;  // jobs workers took from another deque, all rounds
    bool consistent = false;   // every entity was integrated once per round
};

// Starts a pool of `workers` threads, runs the rounds and stops it. False when a pool is already running.
[[nodiscard]] bool bench_integration(unsigned workers, const BenchOptions& options, BenchResult& result);

}  // namespace jage::jobs

JAGE_FP_STRICT_END
