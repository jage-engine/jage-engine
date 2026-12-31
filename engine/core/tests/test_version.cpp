#include "jage/core/platform_descriptor.hpp"
#include "jage/core/version.hpp"
#include "jage/test/test.hpp"

#include <string>

JAGE_TEST(version, build_identity_is_the_engine_commit) {
    const auto commit = jage::core::build_commit();
    JAGE_CHECK(!commit.empty());
    bool hex = true;
    for (const char c : commit) hex = hex && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    JAGE_CHECK(hex || commit == "unknown");
}

namespace {
const jage::core::ModuleRegistration g_test_module_b{jage::core::ModuleIdentity{"test-module-b", "2.0.0", "unknown"}};
const jage::core::ModuleRegistration g_test_module_a{jage::core::ModuleIdentity{"test-module-a", "1.4.2", "0123456789ab"}};
const jage::core::ModuleRegistration g_test_module_a_again{jage::core::ModuleIdentity{"test-module-a", "1.4.2", "0123456789ab"}};
}  // namespace

JAGE_TEST(version, modules_and_build_identity) {
    const auto mods = jage::core::modules();
    std::size_t a = mods.size(), b = mods.size(), count_a = 0;
    for (std::size_t i = 0; i < mods.size(); ++i) {
        if (i != 0) JAGE_CHECK(mods[i - 1].name < mods[i].name);
        if (mods[i].name == "test-module-a") { a = i; ++count_a; }
        if (mods[i].name == "test-module-b") b = i;
    }
    JAGE_CHECK(count_a == 1 && a < b && b < mods.size());
    JAGE_CHECK(mods[a].version == "1.4.2" && mods[a].commit == "0123456789ab" && mods[b].version == "2.0.0");
    const std::string platform(jage::core::build_platform()), compiler(jage::core::build_compiler());
    JAGE_CHECK(platform.find('-') != std::string::npos && platform.find("unknown") == std::string::npos);
    JAGE_CHECK(!compiler.empty() && compiler != "unknown" && compiler.find(' ') != std::string::npos);
}

JAGE_TEST(version, an_engine_with_modules_has_a_name_of_its_own) {
    using jage::core::ModuleIdentity;
    const ModuleIdentity sea{"sea", "1.2.0", "aaaaaaaaaaaa"}, lake{"lake", "1.0.0", "bbbbbbbbbbbb"}, other{"sea", "1.2.0", "cccccccccccc"};
    const ModuleIdentity both[] = {sea, lake}, turned[] = {lake, sea};
    const std::string plain = jage::core::engine_key("0123456789ab", {}), one = jage::core::engine_key("0123456789ab", {&sea, 1});
    JAGE_CHECK(plain == "0123456789ab" && one.starts_with("0123456789ab-m") && one.size() == 26);
    JAGE_CHECK(one != jage::core::engine_key("0123456789ab", {&other, 1}) && one != jage::core::engine_key("0123456789ab", both));
    JAGE_CHECK(jage::core::engine_key("0123456789ab", both) == jage::core::engine_key("0123456789ab", turned));
}

namespace d = jage::core::platform_descriptor;
// The descriptor of an in-tree build is the one of the system the compiler targets; an external platform names its own.
#if defined(__EMSCRIPTEN__)
static_assert(d::kExternal || (d::kName == "web" && d::kFamily == "web" && d::kGraphics == "webgpu" && d::kShaderTarget == "wgsl" && d::kRuntimeIdentifier == "browser-wasm" && d::kArch == "wasm32" && d::kWindowed));
#elif defined(__ANDROID__)
static_assert(d::kExternal || (d::kName == "android" && d::kFamily == "mobile" && d::kGraphics == "vulkan" && d::kShaderTarget == "spirv" && d::kRuntimeIdentifier == "android-arm64"));
#elif defined(__APPLE__)
static_assert(d::kExternal || (d::kName == "macos" && d::kFamily == "desktop" && d::kGraphics == "metal" && d::kShaderTarget == "metal" && d::kWindowed));
#elif defined(_WIN32)
static_assert(d::kExternal || (d::kName == "windows" && d::kFamily == "desktop" && d::kGraphics == "d3d12" && d::kShaderTarget == "dxil" && d::kWindowed));
#else
static_assert(d::kExternal || (d::kName == "linux" && d::kFamily == "desktop" && d::kGraphics == "vulkan" && d::kShaderTarget == "spirv" && d::kWindowed));
#endif

JAGE_TEST(version, the_build_platform_is_the_descriptor_name_and_word) {
    const std::string platform(jage::core::build_platform());
    JAGE_CHECK(platform == std::string(d::kName) + "-" + std::string(d::kArch) && !d::kDisplayName.empty() && (d::kExternal || (!d::kStorePatchesContent && !d::kNamedVolumes)));
}
