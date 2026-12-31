#include "fixture_module.hpp"

namespace jage_fixture {

int consumer_sees_the_engine() noexcept { return engine_identity_is_visible() ? 1 : 0; }

}  // namespace jage_fixture
