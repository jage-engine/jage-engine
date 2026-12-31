// The voice clock the bindings give the animation: a lip track follows what is heard, not what the mixer reads (manual 32, "A talking face").
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/device.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/test/test.hpp"

namespace {

namespace an = jage::animation;
namespace au = jage::audio;
namespace p = jage::platform;

constexpr double kLatency = 0.2;

// A pulled output heard 200 ms after it is mixed, as over Bluetooth.
class LateDevice final : public au::Device {
public:
    LateDevice(au::RenderFn render, void* user) : render_(render), user_(user) {}
    bool start(std::string&) override { return true; }
    void stop() noexcept override {}
    au::DeviceInfo info() const override {
        au::DeviceInfo i;
        i.backend = "late";
        i.name = "a late output";
        i.period_frames = 256;
        i.buffer_frames = 256;
        i.device_latency = kLatency;
        return i;
    }
    bool pulled() const noexcept override { return true; }
    void pull(std::uint32_t frames) noexcept override {
        for (std::uint32_t done = 0; done < frames; done += 256) {
            float block[512] = {};
            render_(user_, block, std::min(256u, frames - done), 2, p::monotonic_ns() + static_cast<std::int64_t>(kLatency * 1e9));
        }
    }

private:
    au::RenderFn render_;
    void* user_;
};

}  // namespace

JAGE_TEST(voice_clock, a_lip_track_follows_what_is_heard_through_loops_and_past_the_end) {
    au::register_device_backend("late", [](const au::DeviceDesc&, au::RenderFn render, void* user, std::string&) -> std::unique_ptr<au::Device> { return std::make_unique<LateDevice>(render, user); }, false);
    an::reset_system();
    an::link_animation_components();
    jage::scene::link_builtin_components();
    au::link_components();
    const jage::test::TempDir dir("voice-clock", false);
    const std::string& project = dir.path();
    jage::assets::AudioClip line{48000, 1, std::vector<float>(24000, 0.1f)};
    JAGE_CHECK(p::create_directories(p::join(project, "assets")) && p::write_text(p::join(project, "project.json"), "{}\n"));
    JAGE_CHECK(p::write_file(p::join(project, "assets/line.wav"), jage::assets::encode_wav(line)));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "line.wav", "licence": "proprietary", "settings": {}}]})"));
    // the weight of Jaw is the second of the line
    an::ClipSource ramp;
    ramp.duration = 1;
    ramp.sample_rate = 60;
    auto& jaw = ramp.properties.emplace_back();
    jaw.path = ":BlendShapes.Jaw";
    jaw.curve.keys = {{0, 0, 1, 1, false}, {1, 1, 1, 1, false}};
    an::register_clip(0xb1, an::compress(ramp, an::Compression{}));
    au::Engine& mixer = au::engine();
    au::EngineDesc desc;
    desc.device = "late";
    std::string error;
    JAGE_CHECK(mixer.start(desc, error));
    mixer.reset();
    jage::scripting::bindings::bind_renderer(nullptr, nullptr);
    const auto run = [&](bool loop) {
        jage::ecs::World world;
        const auto face = world.create<jage::scene::Transform, au::AudioSource, an::BlendShapes>();
        auto& source = *world.get<au::AudioSource>(face);
        source.clip.id = 0xa1;
        source.loop = loop;
        source.play_on_awake = true;
        world.get<an::BlendShapes>(face)->lip_track.id = 0xb1;
        au::attach_world(world, project);
        au::host_frame(0);
        for (int i = 0; i < 500 && !mixer.voice(au::source_voice(world, face.id())).real; ++i) { p::sleep_ns(10'000'000); au::host_frame(0); }
        au::host_frame(0);
        const auto mouth = [&] { an::present_world(world, 0.5f, 0.01f); return static_cast<double>(an::shape_weight(world, face, "Jaw", -1)); };
        const auto close = [](double weight, double second) { return weight > second - 1.0 / 60 && weight < second + 0.1; };  // a busy machine reads later, never earlier
        au::host_frame(0.4);
        const double mixed = mixer.voice(au::source_voice(world, face.id())).time, heard = mouth();
        std::printf("    %s: mixer at %.3f s, mouth at %.3f s\n", loop ? "loop" : "line", mixed, heard);
        JAGE_CHECK(std::fabs(mixed - 0.4) < 0.01 && close(heard, mixed - kLatency));
        if (loop) {
            au::host_frame(0.4);
            const double wrapped = mouth();
            std::printf("    loop: mouth at %.3f s in its second pass\n", wrapped);
            JAGE_CHECK(close(wrapped, 0.1));
        } else {
            au::host_frame(0.09);
            (void)mouth();
            au::host_frame(0.02);
            au::host_frame(0.02);
            JAGE_CHECK(!mixer.active(au::source_voice(world, face.id())));
            const double rest = mouth();
            p::sleep_ns(300'000'000);
            const double after = mouth();
            std::printf("    line: mouth at %.3f s after the mixer's end, %.3f once all is heard\n", rest, after);
            JAGE_CHECK(close(rest, 0.29) && after == -1);
        }
        au::detach_world(world);
        mixer.reset();
    };
    run(true);  // derives the clip a one-shot does not wait for
    run(false);
    mixer.stop();
    an::set_voice_clock(nullptr);
}
