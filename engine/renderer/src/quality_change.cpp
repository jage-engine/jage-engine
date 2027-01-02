// source: own, manual 15 "When a new value is drawn"
#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::renderer {

namespace {
// The list on as many lanes as the lazy pipelines have: the driver compiles one pipeline for each thread that asks.
void in_lanes(std::size_t count, const std::function<void(std::size_t)>& body) {
    std::atomic<std::size_t> next{0};
    const auto lane = [&] {
        const rhi::UncountedCompiles beside_play;
        for (std::size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) body(i);
    };
    jobs::Counter others;
    for (std::size_t n = std::min<std::size_t>(rhi::lazy_threads(), count); n > 1; --n) {
        jobs::JobDesc jd;
        jd.name = "quality-change-replay";
        jd.subsystem = "renderer";
        jd.signal = &others;
        jd.fn = lane;
        jobs::run(std::move(jd));
    }
    lane();
    jobs::wait(others);
}
}  // namespace

QualityChange::~QualityChange() { release(); }

void QualityChange::release() {
    park_replay();
    // a stopped scheduler ran every job before it stopped
    if (jobs::started()) for (Parked& p : parked_) jobs::wait(*p.done);
    for (Parked& p : parked_) stats_.replayed += p.made->load();
    parked_.clear();
    release_hidden_frame();
    warm_graph_ = nullptr;
}

void QualityChange::release_hidden_frame() {
    graph_.reset();
    if (target_tex_.valid()) device_->destroy(target_tex_);
    target_tex_ = {};
    device_ = nullptr;
    target_w_ = target_h_ = 0;
}

// The running replay is cancelled and parked: the main thread never waits for a pipeline the driver is compiling.
void QualityChange::park_replay() {
    if (replay_done_) {
        if (cancel_) cancel_->store(true);
        parked_.push_back({std::move(replay_done_), replayed_});
    }
    replay_done_.reset();
    reap_parked();
}

void QualityChange::reap_parked() {
    std::erase_if(parked_, [this](Parked& p) {
        if (!p.done->done()) return false;
        stats_.replayed += p.made->load();
        return true;
    });
}

void QualityChange::request(QualityResolution asked, std::string project_folder, std::vector<std::uint8_t> pipeline_list, bool beside) {
    request(std::move(asked.renderer), std::move(project_folder), std::move(pipeline_list));
    resolved_ = asked.settings;
    beside_ = beside;
}

void QualityChange::request(core::json::Value renderer_json, std::string project_folder, std::vector<std::uint8_t> pipeline_list) {
    resolved_.reset();
    beside_ = false;
    park_replay();
    list_ = pipeline_list.empty() ? nullptr : std::make_shared<const std::vector<std::uint8_t>>(std::move(pipeline_list));
    if (state_ != State::Idle) ++stats_.replaced;
    ++stats_.requests;
    json_ = std::move(renderer_json);
    folder_ = std::move(project_folder);
    state_ = State::Requested;
    asked_.reset();
    textures_staged_ = false;
}

void QualityChange::cancel(Renderer* renderer) {
    park_replay();
    if (renderer != nullptr && mip_staged_) renderer->textures().unstage_mip_limit(committed_mip_limit_);
    mip_staged_ = false;
    if (renderer != nullptr) { renderer->forget_next_settings(); renderer->restart_settings_wait(); }
    asked_.reset();
    list_.reset();
    state_ = State::Idle;
    textures_staged_ = false;
}

// A resolved target starts from its own settings, so no value of the running ones stays and none of its own is lost.
RenderSettings QualityChange::asked_settings(const RenderSettings& current, std::vector<std::string>& issues) const {
    RenderSettings s = resolved_ ? *resolved_ : current;
    s.width = current.width;
    s.height = current.height;
    render_settings_from_json(json_, s, issues);
    return s;
}

RenderSettings QualityChange::frame_settings(const RenderSettings& current) {
    committed_ = false;
    if (state_ != State::Warmed) return current;
    state_ = State::Idle;
    mip_staged_ = false;
    committed_ = true;
    ++stats_.commits;
    release_hidden_frame();
    if (warm_graph_ != nullptr) warm_graph_->trim(kTierTrimFrames);
    warm_graph_ = nullptr;
    return target_;
}

bool QualityChange::replays() const noexcept { return replay_done_ != nullptr && !replay_done_->done(); }

bool QualityChange::after_frame(Renderer& renderer, ecs::World& world, const RenderSettings& current, bool loading, std::string& error, bool frame_open, rendergraph::Graph* graph,
                                const FrameOf& frame_of) {
    frame_ended_ = false;
    reap_parked();
    // the bound textures' levels at the target's limit are read on a job beside the replay
    const bool start_replay = state_ == State::Requested && list_ && jobs::started();
    ReplaySettings replay;
    if (state_ == State::Requested && (!textures_staged_ || start_replay)) {
        if (!mip_staged_) {
            committed_mip_limit_ = renderer.textures().mip_limit();
            mip_staged_ = true;
        }
        std::vector<std::string> ignored;
        const RenderSettings next = asked_settings(current, ignored);
        replay = {next.reflections, next.reflections_transparent};
        if (!textures_staged_) renderer.textures().stage_mip_limit(next.texture_mip_limit);
        textures_staged_ = true;
    }
    // the target's pipeline list on a job first, loading or not: the driver's compiles leave the frame path
    if (start_replay) {
        cancel_ = std::make_shared<std::atomic<bool>>(false);
        replayed_ = std::make_shared<std::atomic<std::uint64_t>>(0);
        replay_done_ = std::make_unique<jobs::Counter>();
        jobs::JobDesc jd;
        jd.name = "quality-change-replay";
        jd.subsystem = "renderer";
        jd.signal = replay_done_.get();
        jd.top_level = jd.background = jd.ahead = !blocking_;  // an ordinary job could run on a frame that waits for its own
        jd.fn = [dev = &renderer.device(), list = list_, cancel = cancel_, made = replayed_, replay] {
            made->store(rhi::replay_pipelines(*dev, replay.pipelines(*list), cancel.get(), in_lanes));
        };
        jobs::run(std::move(jd));
        state_ = State::Replaying;
        if (blocking_) jobs::wait(*replay_done_);
    }
    // the frames before draw on under the settings before until the worker made what they show under the target
    const auto shown_is_made = [&] {
        if (!asked_) {
            std::vector<std::string> ignored;
            asked_ = asked_settings(current, ignored);
            asked_->low_forms = renderer.low_forms(*asked_);
        }
        // a fixed-step run waits for no worker to make the pass of a smaller picture: it is made here
        std::optional<rhi::InlineLazyPipelines> build_here;
        if (blocking_) build_here.emplace(renderer.device());
        return renderer.settings_ready(world, frame_of ? frame_of(*asked_) : *asked_);
    };
    if (state_ == State::Replaying) {
        if (!replay_done_->done()) {
            // the change takes the longer of the two and not both, and its time limit begins after the list
            if (beside_ && !loading) (void)shown_is_made();
            if (beside_) renderer.restart_settings_wait();
            return true;
        }
        stats_.replayed += replayed_->load();
        replay_done_.reset();
        list_.reset();
        state_ = State::Requested;
    }
    if (state_ != State::Requested) return true;
    if (loading) { ++stats_.held_for_loading; return true; }
    if (!shown_is_made()) { ++stats_.pipeline_waits; return true; }
    // every bound texture at the target's limit, copied on the GPU and rebound before the hidden frame samples it
    TextureStore& textures = renderer.textures();
    if (blocking_) textures.wait_mip_limit();
    if (!textures.mip_limit_read()) { ++stats_.texture_waits; return true; }
    renderer.submit_texture_uploads();
    if (blocking_) textures.wait_mip_limit();
    if (!textures.mip_limit_ready()) { ++stats_.texture_waits; return true; }
    stats_.textures_rebound += textures.commit_mip_limit();
    // the target as start-up builds it: unknown keys are reported, as start-up reports them, and never stop the change
    issues_.clear();
    target_ = asked_settings(current, issues_);
    if (resolved_ || json_.find("features") != nullptr) {
        (void)apply_renderer_json(renderer, json_, folder_, target_, issues_);
    } else {
        target_.low_forms = renderer.low_forms(target_);
    }
    RenderSettings target = frame_of ? frame_of(target_) : target_;
    // the hidden frame at the frame's size makes every pipeline and resource the target draws with, and keeps the histories' size
    rhi::Device& dev = renderer.device();
    if (device_ != &dev || target_w_ != target.width || target_h_ != target.height) {
        if (device_ != nullptr && target_tex_.valid()) device_->destroy(target_tex_);
        rhi::TextureDesc td;
        td.width = target.width;
        td.height = target.height;
        td.format = rhi::Format::RGBA16Float;
        td.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::CopyDest | rhi::TextureUsage::CopySource;
        td.name = "quality-change-warm";
        target_tex_ = dev.create_texture(td);
        device_ = &dev;
        target_w_ = target.width;
        target_h_ = target.height;
    }
    const std::uint64_t before = rhi::compiled_objects();
    const std::int64_t t0 = platform::monotonic_ns();
    if (graph == nullptr && !graph_) graph_ = std::make_unique<rendergraph::Graph>(dev);
    rendergraph::Graph& g = graph != nullptr ? *graph : *graph_;
    warm_graph_ = graph;
    if (!frame_open) dev.begin_frame();
    g.begin();
    const rendergraph::TextureId id = g.import_texture(target_tex_, rhi::ResourceState::Common, "quality-change-warm");
    {
        // a pass the frames before still wait for stays out of this one too: no compile of theirs stands on this thread
        std::optional<rhi::InlineLazyPipelines> build_here;
        if (blocking_ || !passes_later_) build_here.emplace(dev, blocking_ ? rhi::InlineLazyPipelines::InLine::Make : rhi::InlineLazyPipelines::InLine::Leave);
        renderer.empty_sun_shadow_cache();
        renderer.bake_environment_whole();
        renderer.render(world, g, id, target);
    }
    g.export_resource(id, rhi::ResourceState::Common);
    const bool compiled = g.compile();
    if (compiled) g.execute();
    dev.end_frame();
    frame_ended_ = true;
    stats_.warm_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    stats_.warm_objects += rhi::compiled_objects() - before;
    ++stats_.warms;
    // the features are the target's already: a failed hidden frame still commits, so no frame mixes two tiers
    state_ = State::Warmed;
    if (!compiled) { error = "quality change: the hidden frame's graph did not compile"; return false; }
    return true;
}

}  // namespace jage::renderer
