// Three registrations and no symbol anyone references: they reach the program only when the library is linked whole.
#include "fixture.hpp"

JAGE_REGISTER(g_fixture_registry, FixtureEntry{"gamma", 3});
JAGE_REGISTER(g_fixture_registry, FixtureEntry{"alpha", 1});
JAGE_REGISTER(g_fixture_registry, FixtureEntry{"beta", 2});
