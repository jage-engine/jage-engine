#pragma once
// One fan-out for the chunk bakes of a world: jobs while the job pool runs, plain threads otherwise (manual 05, "Plain threads and the pool").
#include <cstddef>
#include <functional>
#include <string_view>

namespace jage::streaming {

// body(i) for every i in [0, n): one top-level job each while the pool runs, whose ECS recording a plain thread may not do;
// otherwise up to `workers` plain threads (0: one per CPU the process may use) named `thread_name` (manual 05, "Plain threads and the pool").
void for_each_chunk(std::size_t n, unsigned workers, std::string_view thread_name, const std::function<void(std::size_t)>& body);

}  // namespace jage::streaming
