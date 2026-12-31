// source: own, manual 15 "Streamed chunk assets"

// `jage render bind`: a document's assets bound on the calling thread as the scene flow binds them, against the streamed path; `jage
// render bind-assets`: assets bound ahead as Assets.Bind binds them (manual 15).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {

int cmd_render_bind(std::span<const std::string_view> args) {
    if (args.size() < 3) { std::printf("usage: jage render bind <project> <document>...\n"); return 2; }
    const std::vector<std::string> documents(args.begin() + 2, args.end());
    rhi::DeviceDesc dd;
    dd.name = "jage-render-bind";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("no native backend\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    scene::Project project;
    std::string error;
    if (!project.open(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
    const shaders::ProjectRootScope root_scope(project.resolved_root());
    assets::Database db(project.resolved_root());
    if (!db.open()) { std::printf("the asset database of %s did not open\n", std::string(args[1]).c_str()); return 1; }
    int code = 0;
    for (const std::string& name : documents) {
        scene::Document doc, expanded;
        std::vector<scene::Issue> issues;
        std::string why;
        if (!project.load_document(name, doc, issues, why)) { std::printf("%s: does not load: %s\n", name.c_str(), why.c_str()); code = 1; continue; }
        scene::PrefabCache prefabs;
        (void)scene::expand_prefabs(doc, scene::project_prefab_loader(project, prefabs), expanded, issues, prefabs);
        const std::vector<std::uint64_t> ids = scene::document_asset_ids(expanded);
        // today's path: the whole binding on the thread that instantiates, one frame
        double before_wall = 0, before_cpu = 0;
        {
            Renderer renderer(*dev);
            if (!renderer.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
            const std::int64_t w0 = platform::monotonic_ns(), c0 = platform::thread_cpu_ns();
            if (!bind_project_assets(renderer, project, db, expanded, error)) { std::printf("%s: %s\n", name.c_str(), error.c_str()); code = 1; }
            before_cpu = static_cast<double>(platform::thread_cpu_ns() - c0) / 1e6;
            before_wall = static_cast<double>(platform::monotonic_ns() - w0) / 1e6;
            dev->wait_idle();
        }
        // the streamed path: read, decoded and made off the thread, then handed over in the steps of frames at 60 a second
        Renderer renderer(*dev);
        if (!renderer.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
        StreamedAssets streamed(renderer, project);
        if (!streamed.start(error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::int64_t s0 = platform::monotonic_ns();
        streamed.want(0, ids);
        std::uint32_t steps = 0, uploading = 0;
        while (!streamed.ready(0)) {
            streamed.upload(FrameTime::of_frame(16'666'667, 0));
            ++steps;
            if (streamed.counters().frame_bytes != 0) ++uploading;
            platform::sleep_ns(1'000'000);
        }
        const double ready_ms = static_cast<double>(platform::monotonic_ns() - s0) / 1e6;
        const StreamedAssetCounters c = streamed.counters();
        std::printf("%s: %zu entities, %zu assets; bound on the calling thread %.3f ms wall, %.3f ms thread CPU; streamed: ready after %.1f ms in %u steps (%u uploading), "
                    "the longest step %.3f ms thread CPU, %.2f MiB at most a step, %.2f MiB uploaded, %llu meshes and materials bound, %llu bound whole, %llu failed\n",
                    name.c_str(), expanded.all().size(), ids.size(), before_wall, before_cpu, ready_ms, steps, uploading, static_cast<double>(c.frame_ns_peak) / 1e6,
                    static_cast<double>(c.frame_bytes_peak) / 1048576.0, static_cast<double>(c.upload_bytes) / 1048576.0,
                    static_cast<unsigned long long>(c.bound), static_cast<unsigned long long>(c.synchronous), static_cast<unsigned long long>(c.failed));
        streamed.release(0);
        streamed.upload();
        dev->wait_idle();
    }
    return code;
}

int cmd_render_bind_assets(std::span<const std::string_view> args) {
    if (args.size() < 3) { std::printf("usage: jage render bind-assets <project> <id>...\n"); return 2; }
    std::vector<std::uint64_t> ids;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string text(args[i]);
        char* end = nullptr;
        const std::uint64_t id = std::strtoull(text.c_str(), &end, 16);
        if (text.empty() || end == nullptr || *end != '\0' || id == 0) { std::printf("jage render bind-assets: %s is no asset id (16 hex digits)\n", text.c_str()); return 2; }
        ids.push_back(id);
    }
    rhi::DeviceDesc dd;
    dd.name = "jage-render-bind-assets";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("no native backend\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    scene::Project project;
    std::string error;
    if (!project.open(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
    const shaders::ProjectRootScope root_scope(project.resolved_root());
    Renderer renderer(*dev);
    if (!renderer.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
    StreamedAssets streamed(renderer, project);
    if (!streamed.start(error)) { std::printf("%s\n", error.c_str()); return 1; }
    int code = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::uint64_t id = ids[i], group = i + 1;
        const std::uint64_t bytes0 = streamed.counters().ahead_bytes;
        const std::int64_t t0 = platform::monotonic_ns();
        const std::uint64_t one[1] = {id};
        streamed.bind_ahead(group, one);
        StreamedAssets::AheadState st = streamed.ahead_state(group);
        constexpr std::int64_t kLimitNs = 60'000'000'000;
        while (st.pending != 0 && platform::monotonic_ns() - t0 < kLimitNs) {
            streamed.upload();
            platform::sleep_ns(1'000'000);
            st = streamed.ahead_state(group);
        }
        const double ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        const std::uint64_t bytes = streamed.counters().ahead_bytes - bytes0;
        const bool bound = renderer.asset_bound_now(id), mesh = renderer.mesh_parts_bound(id);
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
        if (st.pending != 0) {
            std::printf("%s: failed: no end of its read or upload within 60 s\n", hex);
            code = 1;
        } else if (st.failed != 0 || !bound) {
            std::printf("%s: failed: not bound as a mesh or material (its read failed, it is another kind of asset, or its binding failed)\n", hex);
            code = 1;
        } else {
            std::printf("%s: bound as a %s, %llu bytes, %.3f ms\n", hex, mesh ? "mesh" : "material", static_cast<unsigned long long>(bytes), ms);
        }
        streamed.drop_ahead(group);
    }
    streamed.upload();
    dev->wait_idle();
    return code;
}

}  // namespace jage::renderer
