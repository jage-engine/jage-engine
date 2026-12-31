#pragma once
#include <string>

#include "jage/core/bench.hpp"
#include "jage/player/player.hpp"

namespace jage::player::detail {

// Attaches an external bench session (from the registered scene player/play) to a host before Host::start.
void attach_bench(Host& host, core::BenchSession* session) noexcept;

// Runs a player host with an optional external bench session; populates `error` when start or run fails.
int run_with_bench(const Options& options, core::BenchSession* external_bench, Report* report, std::string& error);

// Thermal state of the running host: ar::platform_thermal() where installed (Android), else core::machine_source()->thermal().
[[nodiscard]] core::ThermalState player_thermal_state() noexcept;

}  // namespace jage::player::detail
