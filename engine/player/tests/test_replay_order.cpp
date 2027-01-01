#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "../../rhi/tests/flat_shader.hpp"
#include "../src/replay_order.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace d = jage::player::detail;
namespace r = jage::rhi;
namespace sh = jage::shaders;
using List = std::vector<std::uint8_t>;

std::unique_ptr<r::Device> null_device() {
    r::DeviceDesc desc;
    desc.backend = r::Backend::Null;
    desc.prefer_native = false;
    return r::create_device(desc);
}

bool same_pipelines(const List& a, const List& b) {
    return r::pipeline_list_size(r::subtract_pipeline_lists(a, b)) == 0 && r::pipeline_list_size(r::subtract_pipeline_lists(b, a)) == 0;
}

// Four pipelines of one vertex and one fragment shader: every tier draws the first, "low" the second, "high" the third, "medium" the fourth.
struct Tiers {
    jage::test::TempDir cache{"replay-order", false};
    std::string saved = sh::cache_directory();
    List low, high, medium, all, named;
    bool ok = false;

    Tiers() {
        sh::set_cache_directory(cache.path());
        const std::unique_ptr<r::Device> dev = null_device();
        std::vector<r::ShaderBinding> vertex_bindings, fragment_bindings;
        r::record_pipelines(true);
        const auto vs = r::testing::flat_shader(*dev, sh::Target::Spirv, "vsMain", r::ShaderStage::Vertex, vertex_bindings);
        const auto fs = r::testing::flat_shader(*dev, sh::Target::Spirv, "fsMain", r::ShaderStage::Fragment, fragment_bindings);
        if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); return; }
        const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
        const r::VertexBufferLayout layout{12, false, false};
        const auto make = [&](r::Format format) {
            r::GraphicsPipelineDesc pd;
            pd.vertex = vs.get();
            pd.fragment = fs.get();
            pd.attributes = std::span(&attribute, 1);
            pd.vertex_buffers = std::span(&layout, 1);
            pd.color_formats[0] = format;
            const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
            const bool valid = h.valid();
            dev->destroy(h);
            return valid;
        };
        ok = make(r::Format::RGBA8Unorm);
        const List both = r::recorded_pipelines();
        ok = make(r::Format::RGBA16Float) && ok;
        low = r::recorded_pipelines();
        ok = make(r::Format::BGRA8Unorm) && ok;
        const List three = r::recorded_pipelines();
        high = r::merge_pipeline_lists(r::subtract_pipeline_lists(three, low), both);
        ok = make(r::Format::RG16Float) && ok;
        r::record_pipelines(false);
        all = r::recorded_pipelines();
        medium = r::merge_pipeline_lists(r::subtract_pipeline_lists(all, three), both);
        named = r::pipeline_list_with_tier(r::pipeline_list_with_tier(r::pipeline_list_with_tier(all, "low", low), "high", high), "medium", medium);
    }
    ~Tiers() { sh::set_cache_directory(saved); }
    Tiers(const Tiers&) = delete;
    Tiers& operator=(const Tiers&) = delete;
};

d::ReplayTier tier(const char* name) { return {name, {}}; }
// one after the other
d::ReplayLanes one_lane() { return d::ReplayLanes(1, [] { return d::ReplayLook{}; }); }
}  // namespace

JAGE_TEST(replay_order, a_start_at_low_makes_no_pipeline_only_high_lists_and_a_change_to_high_makes_the_missing_one) {
    const Tiers tiers;
    JAGE_CHECK(tiers.ok);
    if (!tiers.ok) return;
    const std::unique_ptr<r::Device> dev = null_device();
    d::ReplayOrder order;
    d::ReplayLanes lanes = one_lane();
    order.want(tier("low"), {});
    List left = tiers.named;
    std::size_t made = 0;
    r::record_pipelines(true);
    JAGE_CHECK(order.next() == tier("low") && d::replay_tier(*dev, order, tier("low"), lanes, [] { return true; }, left, made));
    order.done(tier("low"));
    const List at_low = r::recorded_pipelines();
    std::printf("    at low %zu made of %zu listed, %zu left\n", made, r::pipeline_list_size(tiers.all), r::pipeline_list_size(left));
    JAGE_CHECK(made == 2 && dev->kept_ahead() == 2 && same_pipelines(at_low, tiers.low) && r::pipeline_list_size(left) == 2 && !order.next());
    order.want(tier("high"), {});
    JAGE_CHECK(order.next() == tier("high") && d::replay_tier(*dev, order, tier("high"), lanes, [] { return true; }, left, made));
    // the third tier's own one stays in the list
    JAGE_CHECK(made == 3 && dev->kept_ahead() == 3 && same_pipelines(r::recorded_pipelines(), r::merge_pipeline_lists(tiers.low, tiers.high)) && r::pipeline_list_size(left) == 1);
    order.done(tier("high"));
    order.want(tier("medium"), {});
    JAGE_CHECK(order.next() == tier("medium") && d::replay_tier(*dev, order, tier("medium"), lanes, [] { return true; }, left, made));
    r::record_pipelines(false);
    JAGE_CHECK(made == 4 && dev->kept_ahead() == 4 && same_pipelines(r::recorded_pipelines(), tiers.all) && r::pipeline_list_size(left) == 0);
}

JAGE_TEST(replay_order, a_change_of_the_tier_turns_the_list_at_its_next_pipeline_and_none_is_made_twice) {
    const Tiers tiers;
    JAGE_CHECK(tiers.ok);
    if (!tiers.ok) return;
    const std::unique_ptr<r::Device> dev = null_device();
    d::ReplayOrder order;
    d::ReplayLanes lanes = one_lane();
    order.want(tier("low"), {});
    List left = tiers.named;
    std::size_t made = 0;
    // the frame asks for high once one pipeline of low is there
    const bool whole = d::replay_tier(*dev, order, tier("low"), lanes, [&] { if (dev->kept_ahead() == 1) order.want(tier("high"), {}); return true; }, left, made);
    JAGE_CHECK(!whole && made == 1 && r::pipeline_list_size(left) == 3 && order.next() == tier("high"));
    JAGE_CHECK(d::replay_tier(*dev, order, tier("high"), lanes, [] { return true; }, left, made));
    order.done(tier("high"));
    JAGE_CHECK(!order.next());
    order.want(tier("low"), {});
    JAGE_CHECK(order.next() == tier("low") && d::replay_tier(*dev, order, tier("low"), lanes, [] { return true; }, left, made));
    std::printf("    %zu made in three goes, %zu kept ahead, %zu left\n", made, dev->kept_ahead(), r::pipeline_list_size(left));
    JAGE_CHECK(made == 3 && dev->kept_ahead() == 3 && r::pipeline_list_size(left) == 1);
}

JAGE_TEST(replay_order, a_start_that_changed_its_tier_gives_no_pipeline_of_the_builds_list_another_tier) {
    const Tiers tiers;
    JAGE_CHECK(tiers.ok);
    if (!tiers.ok) return;
    // the build lists low's and high's; the start ran at low, went to high and wrote all it made under that name, with one no build lists
    const List built = r::merge_pipeline_lists(r::pipeline_list_with_tier(tiers.low, "low", tiers.low), r::pipeline_list_with_tier(tiers.high, "high", tiers.high));
    const List own = r::pipeline_list_with_tier(tiers.all, "high", tiers.all);
    List left = r::merge_pipeline_lists(built, r::pipeline_list_beside(own, built));
    const std::unique_ptr<r::Device> dev = null_device();
    d::ReplayOrder order;
    order.want(tier("high"), {});
    std::size_t made = 0;
    d::ReplayLanes lanes = one_lane();
    JAGE_CHECK(d::replay_tier(*dev, order, tier("high"), lanes, [] { return true; }, left, made));
    std::printf("    at high %zu made of %zu, %zu left\n", made, r::pipeline_list_size(tiers.all), r::pipeline_list_size(left));
    JAGE_CHECK(made == 3 && same_pipelines(left, r::subtract_pipeline_lists(tiers.low, tiers.high)));
    // a tier the build does not name keeps what the start wrote of it, and so does every tier beside a list without names
    const List other = r::pipeline_list_with_tier(tiers.low, "ultra", tiers.low);
    JAGE_CHECK(r::pipeline_list_beside(other, built) == other && r::pipeline_list_beside(own, tiers.all) == own);
}

// A list of an older build, or one of a tier the census did not play.
JAGE_TEST(replay_order, a_list_that_names_no_tiers_or_not_this_one_is_made_whole) {
    const Tiers tiers;
    JAGE_CHECK(tiers.ok);
    if (!tiers.ok) return;
    for (const List& list : {tiers.all, tiers.named}) {
        const std::unique_ptr<r::Device> dev = null_device();
        d::ReplayOrder order;
        d::ReplayLanes lanes = one_lane();
        const d::ReplayTier asked = tier(list == tiers.all ? "low" : "ultra");
        order.want(asked, {});
        List left = list;
        std::size_t made = 0;
        JAGE_CHECK(d::replay_tier(*dev, order, asked, lanes, [] { return true; }, left, made) && made == 4 && dev->kept_ahead() == 4 && r::pipeline_list_size(left) == 0);
    }
}

JAGE_TEST(replay_order, the_tier_a_check_may_lower_to_follows_the_own_one_and_only_while_the_check_runs) {
    d::ReplayOrder order;
    JAGE_CHECK(!order.next());
    order.want(tier("high"), tier("medium"));
    JAGE_CHECK(order.next() == tier("high") && !order.turned(tier("high")) && order.turned(tier("medium")));
    order.done(tier("high"));
    JAGE_CHECK(order.next() == tier("medium") && !order.turned(tier("medium")));
    // the check has ended: nothing more ahead
    order.want(tier("high"), {});
    JAGE_CHECK(!order.next() && order.turned(tier("medium")));
    // other rays of one tier are other pipelines
    const d::ReplayTier rays{"high", {jage::renderer::ReflectionsTier::Half, false}};
    order.want(rays, {});
    JAGE_CHECK(order.next() == rays);
    order.done(rays);
    std::atomic<int> woke{0};
    jage::test::Thread list([&] {
        if (order.rest()) woke.store(1);
        order.done(tier("low"));
        if (!order.rest()) woke.fetch_add(1);
    });
    order.want(tier("low"), {});
    for (const jage::test::HangDeadline deadline; woke.load() == 0 && deadline.open();) jage::platform::sleep_ns(1'000'000);
    order.end();
    list.join();
    JAGE_CHECK(woke.load() == 2);
    order.begin();
    JAGE_CHECK(!order.next());
}
