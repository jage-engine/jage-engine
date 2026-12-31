#pragma once
#include <string_view>

#include "jage/core/registry.hpp"

// The registry of the link proof (ctest core.registry_link): its entries live in a library nothing references.
struct FixtureEntry {
    std::string_view name;
    int value;
};
extern jage::core::Registry<FixtureEntry> g_fixture_registry;
