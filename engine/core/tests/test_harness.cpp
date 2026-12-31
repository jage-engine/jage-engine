// jage::test::sanitized() is true exactly when the preset configured a sanitizer, and a sanitizer the compiler reports implies it.
#include <string_view>

#include "jage/test/test.hpp"

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define JAGE_TEST_COMPILER_SANITIZED 1
#endif
#endif

JAGE_TEST(harness, sanitized_follows_the_configured_sanitizer) {
    constexpr bool kConfigured = !std::string_view(JAGE_CONFIGURED_SANITIZER).empty();
    JAGE_CHECK(jage::test::sanitized() == kConfigured);
#if defined(JAGE_TEST_COMPILER_SANITIZED)
    JAGE_CHECK(jage::test::sanitized());
#endif
}
