#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "jage/scene/components.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"

#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

JAGE_TEST(runtime_members, color_arithmetic_pins_the_managed_members_bits) {
    const std::array<float, 4> a{0.5f, -2.0f, 8.0f, 0.25f}, b{0.25f, 0.5f, -4.0f, 0.5f};
    const std::array<std::uint32_t, 4> sum{0x3f400000u, 0xbfc00000u, 0x40800000u, 0x3f400000u};
    const std::array<std::uint32_t, 4> difference{0x3e800000u, 0xc0200000u, 0x41400000u, 0xbe800000u};
    for (std::size_t i = 0; i < a.size(); ++i) {
        JAGE_CHECK(std::bit_cast<std::uint32_t>(a[i] + b[i]) == sum[i]);
        JAGE_CHECK(std::bit_cast<std::uint32_t>(a[i] - b[i]) == difference[i]);
    }
}

JAGE_TEST(runtime_members, finite_and_abs_pin_the_managed_members_bits) {
    const std::array<std::uint32_t, 4> inputs{0x80000000u, 0xc0200000u, 0xff800000u, 0xffc12345u};
    const std::array<std::uint32_t, 4> absolute{0u, 0x40200000u, 0x7f800000u, 0x7fc12345u};
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const float value = std::bit_cast<float>(inputs[i]);
        JAGE_CHECK(std::bit_cast<std::uint32_t>(std::abs(value)) == absolute[i]);
        JAGE_CHECK(std::isfinite(value) == (i < 2));
    }
    JAGE_CHECK(std::isfinite(std::bit_cast<float>(0x7f7fffffu)));
    JAGE_CHECK(std::isfinite(std::bit_cast<float>(0x00000001u)));
    JAGE_CHECK(std::isfinite(std::bit_cast<double>(std::uint64_t{0x7fefffffffffffff})));
    JAGE_CHECK(!std::isfinite(std::bit_cast<double>(std::uint64_t{0x7ff8000000000123})));
    JAGE_CHECK(!std::isfinite(std::bit_cast<double>(std::uint64_t{0xfff0000000000000})));
}

JAGE_TEST(runtime_members, quaternion_columns_pin_the_managed_mat3_bits) {
    const jage::scene::Mat4 matrix = jage::scene::Mat4::rotation({0.25f, -0.5f, 0.75f, 0.125f});
    const std::array<std::uint32_t, 9> expected{0xbf200000u, 0xbd800000u, 0x3f000000u, 0xbee00000u, 0xbe800000u,
        0xbf300000u, 0x3e800000u, 0xbf500000u, 0x3ec00000u};
    for (std::size_t i = 0; i < expected.size(); ++i)
        JAGE_CHECK(std::bit_cast<std::uint32_t>(matrix.m[(i / 3) * 4 + i % 3]) == expected[i]);
    const float tiny = std::bit_cast<float>(0x1a000000u);
    JAGE_CHECK(std::bit_cast<std::uint32_t>(jage::scene::Mat4::rotation({tiny, tiny, 0, 0}).m[1]) == 0u);
}

JAGE_TEST(runtime_members, clear_is_appended_to_the_abi_and_clears_only_the_named_history) {
    static_assert(offsetof(JageApi, net_input_clear) > offsetof(JageApi, capture_event));
    const JageApi& api = jage::scripting::api();
    const std::uint64_t type = jage::ecs::type_id<jage::scene::Transform>();
    api.net_input_clear(nullptr, 0, type);
    for (const std::uint32_t role : {1u, 2u}) {
        JageSim* sim = api.net_world_create(role, "history", 7, 30);
        JAGE_CHECK(sim != nullptr);
        if (sim == nullptr) continue;
        JageWorld* world = api.sim_world(sim);
        const std::uint64_t entity = api.entity_create(world, &type, 1);
        const std::uint64_t other = api.entity_create(world, &type, 1);
        jage::scene::Transform value;
        value.position.x = 4.0f;
        api.net_input_clear(world, entity, type);
        JAGE_CHECK(api.net_input_count(world, entity, type) == 0);
        JAGE_CHECK(api.net_input_set(world, entity, type, 4, &value) != 0);
        JAGE_CHECK(api.net_input_set(world, other, type, 5, &value) != 0);
        api.net_input_clear(world, entity, type);
        JAGE_CHECK(api.net_input_count(world, entity, type) == 0);
        JAGE_CHECK(api.net_input_count(world, other, type) == 1);
        JAGE_CHECK(api.net_input_at(world, entity, type, 4, nullptr, nullptr) == 0);
        JAGE_CHECK(api.net_input_entry(world, entity, type, 0, nullptr, nullptr) == 0);
        api.net_input_clear(world, entity, type);
        JAGE_CHECK(api.net_input_set(world, entity, type, 6, &value) != 0);
        std::uint32_t tick = 0;
        jage::scene::Transform read;
        JAGE_CHECK(api.net_input_entry(world, entity, type, 0, &tick, &read) != 0);
        JAGE_CHECK(tick == 6 && read.position.x == 4.0f);
        api.net_world_destroy(sim);
    }
}
