#include "jage/video/presentation.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_texture.hpp"

using jage::video::VideoPlayer;
using jage::video::VideoStarted;
using jage::video::VideoLooped;
using jage::video::VideoFinished;
using jage::video::VideoFailed;
JAGE_SCHEMA_IMPL(VideoPlayer, 1, true) {
    JAGE_FIELD(file).doc("movie under the project's loose data root");
    JAGE_FIELD(bus).doc("mixer bus, empty for master");
    JAGE_FIELD(alias).doc("optional render texture name for material slots");
    JAGE_FIELD(volume).range(0, 1);
    JAGE_FIELD(loop);
    JAGE_FIELD(playing).doc("play on enable, clear to stop");
    JAGE_FIELD(play_serial).hidden();
    JAGE_FIELD(seek_seconds).range(0, 600);
    JAGE_FIELD(seek_serial).doc("increment to seek to seek_seconds");
    JAGE_FIELD(texture).read_only();
    JAGE_FIELD(seconds).read_only();
    JAGE_FIELD(duration).read_only();
    JAGE_FIELD(loops).read_only();
    JAGE_FIELD(finished).read_only();
    JAGE_FIELD(failed).read_only();
}
JAGE_EVENT_IMPL(VideoStarted, 1) { JAGE_FIELD(entity); }
JAGE_EVENT_IMPL(VideoLooped, 1) { JAGE_FIELD(entity); }
JAGE_EVENT_IMPL(VideoFinished, 1) { JAGE_FIELD(entity); }
JAGE_EVENT_IMPL(VideoFailed, 1) { JAGE_FIELD(entity); }

namespace jage::video {
using namespace jage;
void Presentation::State::release(renderer::Renderer& r) {
    player.stop();
    if (image) r.destroy_texture(image);
    if (target) r.destroy_texture(target);
    image = target = 0;
    ready = done = false;
    frame = {};
}
void Presentation::clear(renderer::Renderer& r) {
    for (auto& entry : players_) entry.second.release(r);
    players_.clear();
    world_ = 0;
}
bool Presentation::idle(ecs::World* world) const {
    if (!players_.empty()) return false;
    if (!world) return true;
    ecs::Query query(*world, ecs::QueryDesc{{ecs::type_id<VideoPlayer>()}, {}, {}, {}, true});
    for (const ecs::ChunkView& chunk : query.chunks()) if (chunk.count) return false;
    return true;
}
void Presentation::update(ecs::World* world, renderer::Renderer& r, double dt) {
    started.clear();
    looped.clear();
    finished.clear();
    failed.clear();
    if (!world || world->id() != world_) clear(r);
    if (!world) return;
    world_ = world->id();
    for (auto& entry : players_) entry.second.seen = false;
    ecs::Query query(*world, ecs::QueryDesc{{ecs::type_id<VideoPlayer>()}, {}, {}, {}, true});
    for (ecs::ChunkView& chunk : query.chunks()) {
        auto components = chunk.get<VideoPlayer>();
        const auto entities = chunk.entities();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            auto& v = components[i];
            if (!chunk.enabled(i) || !v.playing || v.file.empty()) {
                v.texture = 0;
                v.seconds = v.duration = 0;
                v.loops = 0;
                v.finished = v.failed = false;
                continue;
            }
            const auto id = entities[i].id();
            auto& s = players_[id];
            s.seen = true;
            auto fail = [&](const std::string& reason) {
                core::emit(core::Severity::Warning, "video", std::string(schema::intern_text(v.file)) + ": " + reason);
                s.release(r);
                v.texture = 0;
                v.failed = s.done = true;
                failed.push_back({{id}});
            };
            auto& old = s.request;
            if (old.file != v.file || old.bus != v.bus || old.loop != v.loop || old.alias != v.alias || old.play_serial != v.play_serial) {
                s.release(r);
                old = v;
                old.seek_serial = 0;
                v.texture = 0;
                v.seconds = v.duration = 0;
                v.loops = 0;
                v.finished = v.failed = false;
                std::string path, error;
                if (!platform::ResolvedRoot(platform::loose_data_path()).inside(schema::intern_text(v.file), path, error) ||
                    !s.player.play(path, {v.loop, v.volume, std::string(schema::intern_text(v.bus))})) {
                    fail(error.empty() ? s.player.error() : error);
                    continue;
                }
            }
            if (s.done && v.failed) continue;
            if (v.volume != old.volume) { s.player.volume(v.volume); old.volume = v.volume; }
            if (v.seek_serial != old.seek_serial && s.player.info().valid()) {
                old.seek_serial = v.seek_serial;
                if (s.player.seek(static_cast<double>(v.seek_seconds))) {
                    v.finished = s.done = false;
                    v.loops = 0;
                } else core::emit(core::Severity::Warning, "video", std::string(schema::intern_text(v.file)) + ": the seek target is not a number");
            }
            if (s.done) continue;
            const bool picture = s.player.update(dt, s.frame);
            if (!s.player.error().empty()) { fail(s.player.error()); continue; }
            const Info& info = s.player.info();
            const auto& stats = s.player.stats();
            if (picture) {
                JAGE_PROFILE_ZONE("video.upload", "video");
                if (!s.image) {
                    s.image = r.create_texture("video", info.width, info.height, renderer::TextureFormat::RGBA8, false, false);
                    if (!v.alias.empty()) {
                        s.target = r.create_render_texture("video", info.width, info.height);
                        if (!s.target || !r.alias_render_texture(s.target, schema::intern_text(v.alias))) { fail("texture alias refused"); continue; }
                    }
                }
                auto* texture = r.runtime_texture(s.image);
                if (!texture || !texture->exchange_rgba8(s.frame.rgba) || !r.apply_texture(s.image) ||
                    (s.target && !r.blit(s.image, s.target))) { fail("texture upload failed"); continue; }
                v.texture = s.target ? s.target : s.image;
                if (!s.ready) { started.push_back({{id}}); s.ready = true; }
            }
            v.seconds = static_cast<float>(stats.clock);
            v.duration = static_cast<float>(info.duration);
            if (v.loops != stats.loops) { looped.push_back({{id}}); v.loops = static_cast<std::uint32_t>(stats.loops); }
            if (stats.finished) { finished.push_back({{id}}); v.finished = s.done = true; }
        }
    }
    std::erase_if(players_, [&](auto& entry) {
        if (entry.second.seen) return false;
        entry.second.release(r);
        return true;
    });
}
namespace {
bool upload_picture() {
    renderer::RuntimeTexture image(2, 1);
    std::vector<std::uint8_t> pixels{0, 0, 0, 255, 255, 255, 255, 255};
    return image.exchange_rgba8(pixels) && image.bytes()[4] == 255 && image.dirty().width == 2;
}
}
}  // namespace jage::video
JAGE_TEST_SCENE_PROBE("picture", "video", &jage::video::upload_picture);
