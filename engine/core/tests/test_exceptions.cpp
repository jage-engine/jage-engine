// The exception mode of the build: the macro engine code tests agrees with the flags CMake gave the target, and
// a -fno-exceptions build has no RTTI either (the engine has no dynamic_cast or typeid).
#include "jage/core/exceptions.hpp"
#include "jage/test/test.hpp"

namespace {
#if defined(JAGE_NO_EXCEPTIONS_BUILD)
constexpr bool kConfiguredWithExceptions = false;
#else
constexpr bool kConfiguredWithExceptions = true;
#endif
#if defined(__cpp_rtti) || defined(__GXX_RTTI) || defined(_CPPRTTI)
constexpr bool kRtti = true;
#else
constexpr bool kRtti = false;
#endif
}  // namespace

JAGE_TEST(exceptions, mode_matches_the_configuration) {
    JAGE_CHECK((JAGE_HAS_EXCEPTIONS == 1) == kConfiguredWithExceptions);
    JAGE_CHECK(kRtti == kConfiguredWithExceptions);
}
