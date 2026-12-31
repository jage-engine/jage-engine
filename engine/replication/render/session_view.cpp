// The session view (manual 27, "Viewing a session"): a replication session drawn through the renderer, in a window, as PNG frames or an MP4.
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/capture.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/replication/bench.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/replication/view.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/schema/schema.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::replication {
namespace {

namespace r = rhi;
namespace rg = rendergraph;
namespace rn = renderer;
using schema::Color;
using schema::Quat;
using schema::Vec3;

constexpr double kPi = 3.14159265358979323846;
constexpr r::Format kOutFormat = r::Format::RGBA8Unorm;

float to_linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
Color linear(std::uint32_t hex, float scale = 1) {
    const auto ch = [&](int shift) { return to_linear(static_cast<float>((hex >> shift) & 0xFF) / 255.0f) * scale; };
    return {ch(16), ch(8), ch(0), 1};
}
ui::Color display(std::uint32_t hex, float alpha = 1) {
    return ui::Color::rgba(static_cast<float>((hex >> 16) & 0xFF) / 255.0f, static_cast<float>((hex >> 8) & 0xFF) / 255.0f, static_cast<float>(hex & 0xFF) / 255.0f, alpha);
}
Color mix(const Color& a, const Color& b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1}; }

// The look: a dark ground, twelve connection hues, pale NPCs, white for the client in focus
constexpr std::uint32_t kHues[] = {0x4FC3F7, 0x81C784, 0xFFB74D, 0xBA68C8, 0xF06292, 0x4DB6AC, 0xDCE775, 0xFF8A65, 0x9575CD, 0x64B5F6, 0xAED581, 0xFFD54F};
constexpr std::uint32_t kHueCount = sizeof kHues / sizeof kHues[0];
constexpr std::uint32_t kGround = 0x0D131B, kGrid = 0x1A2430, kEdge = 0x34404E;
constexpr std::uint32_t kNpcIn = 0xA9BCCF, kNpcOut = 0x4A5664, kFocus = 0xFFFFFF, kServerTrail = 0xFFC857, kCorrection = 0xFF4D6D, kSnapshot = 0x7FDBFF;
constexpr float kOutside = 0.45f;  // the brightness of a body outside the focus client's interest

struct Pose {
    Vec3 position{};
    Quat rotation{};
};
Vec3 lerp(const Vec3& a, const Vec3& b, float t) { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}; }
Quat nlerp(Quat a, const Quat& b, float t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) a = {-a.x, -a.y, -a.z, -a.w};
    Quat q{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n > 0) q = {q.x / n, q.y / n, q.z / n, q.w / n};
    return q;
}
float smooth(float t) { t = std::clamp(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }

// Camera keys: what it looks at (0 the area's centre, 1 the focus body), its distance, pitch and yaw in degrees
struct CameraKey {
    double t = 0, look = 0, distance = 900, pitch = -40, yaw = 0;
    bool linear = false;
};
struct CameraPose {
    double look = 0, distance = 900, pitch = -40, yaw = 0;
};

std::vector<CameraKey> preset_keys(ViewCamera c, double area, double radius) {
    const double reach = radius > 0 ? radius : 120;
    switch (c) {
        case ViewCamera::Top: return {{0, 0, area * 1.16, -89.5, 0, false}};
        case ViewCamera::Follow: return {{0, 1, reach * 3.2, -52, 20, true}, {3600, 1, reach * 3.2, -52, 20 + 3600 * 2, true}};
        case ViewCamera::Orbit: break;
    }
    return {{0, 0, area * 1.5, -42, 0, true}, {3600, 0, area * 1.5, -42, 3600 * 5, true}};
}

bool read_camera_script(const std::string& path, std::vector<CameraKey>& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read the camera script " + path; return false; }
    core::json::Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, pe)) {
        error = "the camera script " + path + ": " + pe.message + " at line " + std::to_string(pe.line);
        return false;
    }
    const core::json::Value* keys = doc.find("keys");
    if (keys == nullptr || keys->type() != core::json::Type::Array || keys->as_array().empty()) { error = "the camera script needs a non-empty \"keys\" array"; return false; }
    for (const core::json::Value& k : keys->as_array()) {
        CameraKey key;
        const auto number = [&](std::string_view name, double& v) { if (const core::json::Value* x = k.find(name); x != nullptr && x->is_number()) v = x->as_double(); };
        number("t", key.t);
        number("distance", key.distance);
        number("pitch", key.pitch);
        number("yaw", key.yaw);
        if (const core::json::Value* look = k.find("look"); look != nullptr) {
            if (look->is_number()) key.look = std::clamp(look->as_double(), 0.0, 1.0);
            else if (look->as_string() == "focus") key.look = 1;
            else if (look->as_string() == "area") key.look = 0;
            else { error = "a camera key's \"look\" is \"area\", \"focus\" or a share between them"; return false; }
        }
        if (const core::json::Value* ease = k.find("ease"); ease != nullptr) key.linear = ease->as_string() == "linear";
        if (!out.empty() && key.t <= out.back().t) { error = "the camera keys' times rise"; return false; }
        if (key.distance <= 0) { error = "a camera key's distance is above 0"; return false; }
        out.push_back(key);
    }
    return true;
}

CameraPose camera_at(const std::vector<CameraKey>& keys, double t) {
    const auto pose = [](const CameraKey& k) { return CameraPose{k.look, k.distance, k.pitch, k.yaw}; };
    if (t <= keys.front().t) return pose(keys.front());
    for (std::size_t i = 1; i < keys.size(); ++i) {
        if (t > keys[i].t) continue;
        const CameraKey& a = keys[i - 1];
        const CameraKey& b = keys[i];
        const double s = (t - a.t) / (b.t - a.t);
        const double e = b.linear ? s : static_cast<double>(smooth(static_cast<float>(s)));
        return {a.look + (b.look - a.look) * e, a.distance * std::pow(b.distance / a.distance, e), a.pitch + (b.pitch - a.pitch) * e, a.yaw + (b.yaw - a.yaw) * e};
    }
    return pose(keys.back());
}

// A figure of unit length along +z: a hull with a pointed bow (ships, NPCs) or a hexagonal post (walkers)
bool build_figure(rn::DynamicMesh& m, bool hull) {
    std::vector<Vec3> outline;
    if (hull) outline = {{0, 0, 0.5f}, {0.2f, 0, 0.17f}, {0.2f, 0, -0.5f}, {-0.2f, 0, -0.5f}, {-0.2f, 0, 0.17f}};
    else for (int i = 0; i < 6; ++i) outline.push_back({0.5f * static_cast<float>(std::sin(i * kPi / 3)), 0, 0.5f * static_cast<float>(std::cos(i * kPi / 3))});
    const float h = hull ? 0.22f : 1.6f;
    std::vector<Vec3> pos, nrm;
    std::vector<std::uint32_t> idx;
    const auto face = [&](std::initializer_list<Vec3> pts, Vec3 n) {
        const auto base = static_cast<std::uint32_t>(pos.size());
        for (const Vec3& p : pts) { pos.push_back(p); nrm.push_back(n); }
        for (std::uint32_t i = 2; i < pts.size(); ++i) idx.insert(idx.end(), {base, base + i - 1, base + i, base, base + i, base + i - 1});
    };
    std::vector<Vec3> top;
    for (const Vec3& p : outline) top.push_back({p.x, h, p.z});
    {
        const auto base = static_cast<std::uint32_t>(pos.size());
        for (const Vec3& p : top) { pos.push_back(p); nrm.push_back({0, 1, 0}); }
        for (std::uint32_t i = 2; i < top.size(); ++i) idx.insert(idx.end(), {base, base + i, base + i - 1, base, base + i - 1, base + i});
    }
    for (std::size_t i = 0; i < outline.size(); ++i) {
        const Vec3 a = outline[i], b = outline[(i + 1) % outline.size()];
        Vec3 n{b.z - a.z, 0, -(b.x - a.x)};
        const float len = std::sqrt(n.x * n.x + n.z * n.z);
        n = {n.x / len, 0, n.z / len};
        face({a, {a.x, h, a.z}, {b.x, h, b.z}, b}, n);
    }
    m.clear();
    return m.set_positions(pos) && m.set_normals(nrm) && m.set_indices(idx);
}

// Flat ribbons on the ground in vertex colours: one mesh a frame for rings, trails, the grid and the marks
class Ribbons {
public:
    void clear() { pos_.clear(); col_.clear(); idx_.clear(); }
    void segment(Vec3 a, Vec3 b, float width, const Color& ca, const Color& cb, float y) {
        float dx = b.x - a.x, dz = b.z - a.z;
        const float len = std::sqrt(dx * dx + dz * dz);
        if (len < 1e-4f) return;
        dx /= len;
        dz /= len;
        const float hw = width * 0.5f;
        a = {a.x - dx * hw * 0.5f, y, a.z - dz * hw * 0.5f};
        b = {b.x + dx * hw * 0.5f, y, b.z + dz * hw * 0.5f};
        const float nx = -dz * hw, nz = dx * hw;
        const auto base = static_cast<std::uint32_t>(pos_.size());
        pos_.insert(pos_.end(), {{a.x + nx, y, a.z + nz}, {a.x - nx, y, a.z - nz}, {b.x - nx, y, b.z - nz}, {b.x + nx, y, b.z + nz}});
        col_.insert(col_.end(), {ca, ca, cb, cb});
        idx_.insert(idx_.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
    }
    void ring(Vec3 c, float radius, float width, const Color& col, float y, int dashes = 0) {
        constexpr int kSides = 120;
        for (int i = 0; i < kSides; ++i) {
            if (dashes > 0 && (i * dashes / kSides) % 2 == 1) continue;
            const double a0 = 2 * kPi * i / kSides, a1 = 2 * kPi * (i + 1) / kSides;
            segment({c.x + radius * static_cast<float>(std::sin(a0)), y, c.z + radius * static_cast<float>(std::cos(a0))},
                    {c.x + radius * static_cast<float>(std::sin(a1)), y, c.z + radius * static_cast<float>(std::cos(a1))}, width, col, col, y);
        }
    }
    bool upload(rn::DynamicMesh& m) {
        m.clear();
        if (pos_.empty()) return true;
        std::vector<Vec3> nrm(pos_.size(), Vec3{0, 1, 0});
        return m.set_index_format(rn::IndexFormat::UInt32) && m.set_positions(pos_) && m.set_normals(nrm) && m.set_colors(col_) && m.set_indices(idx_);
    }
    [[nodiscard]] bool empty() const noexcept { return pos_.empty(); }

private:
    std::vector<Vec3> pos_;
    std::vector<Color> col_;
    std::vector<std::uint32_t> idx_;
};

// PNG frames encoded and written beside the frames on a few threads, at most a few frames held
class PngWriter {
public:
    explicit PngWriter(unsigned threads) {
        for (unsigned i = 0; i < threads; ++i) threads_.emplace_back([this] { run(); });
    }
    ~PngWriter() { finish(); }
    PngWriter(const PngWriter&) = delete;
    PngWriter& operator=(const PngWriter&) = delete;
    void push(std::string path, assets::Image image) {
        std::unique_lock lock(m_);
        room_.wait(lock, [&] { return queue_.size() < 2 * threads_.size(); });
        queue_.push_back({std::move(path), std::move(image)});
        work_.notify_one();
    }
    // waits for every frame; false when one did not write
    bool finish() {
        {
            std::lock_guard lock(m_);
            done_ = true;
        }
        work_.notify_all();
        for (std::thread& t : threads_) if (t.joinable()) t.join();
        threads_.clear();
        return !failed_;
    }

private:
    struct Item { std::string path; assets::Image image; };
    void run() {
        for (;;) {
            Item item;
            {
                std::unique_lock lock(m_);
                work_.wait(lock, [&] { return done_ || !queue_.empty(); });
                if (queue_.empty()) return;
                item = std::move(queue_.front());
                queue_.pop_front();
                room_.notify_one();
            }
            const std::vector<std::uint8_t> png = assets::encode_png(item.image);
            if (!platform::write_file(item.path, png)) {
                std::lock_guard lock(m_);
                failed_ = true;
            }
        }
    }
    std::mutex m_;
    std::condition_variable work_, room_;
    std::deque<Item> queue_;
    std::vector<std::thread> threads_;
    bool done_ = false, failed_ = false;
};

struct Mark {
    double t = 0;
    Vec3 at{};
    bool correction = false;
};
struct Sample {
    double t = 0;
    Vec3 at{};
};
struct Correction {
    double t = 0;
    Vec3 from{}, to{};
    float metres = 0;
};

class RenderViewer final : public SessionViewer {
public:
    explicit RenderViewer(const ViewOptions& o) : o_(o) {}
    ~RenderViewer() override { release(); }
    RenderViewer(const RenderViewer&) = delete;
    RenderViewer& operator=(const RenderViewer&) = delete;

    bool start(std::string& error);
    bool tick(LocalHost& host, const ViewTick& t) override;
    ViewReport finish() override;

private:
    ViewOptions o_;
    ViewReport report_;
    std::uint64_t warnings0_ = 0;
    std::vector<CameraKey> keys_;
    std::unique_ptr<r::Device> device_;
    std::unique_ptr<rn::Renderer> renderer_;
    std::unique_ptr<rg::Graph> graph_;
    ecs::World world_;
    ecs::Entity camera_{};
    std::uint64_t figure_hull_ = 0, figure_post_ = 0, lines_mesh_ = 0, lines_material_ = 0;
    std::vector<std::uint64_t> body_materials_;  // per hue in and outside the interest, NPCs in and out, the focus
    r::TextureHandle out_{};
    r::ResourceState out_state_ = r::ResourceState::Undefined;
    r::BufferHandle readback_{};
    platform::WindowId window_ = 0;
    std::uint32_t window_w_ = 0, window_h_ = 0;
    r::SwapchainHandle swapchain_{}, record_swapchain_{};
    std::unique_ptr<player::capture::Recorder> recorder_;
    std::unique_ptr<PngWriter> png_;
    std::shared_ptr<ui::FontSet> fonts_;
    std::unique_ptr<ui::CanvasRenderer> canvas_;
    ui::DrawList overlay_;
    ui::TextScratch scratch_;
    std::string csv_;
    bool released_ = false;

    // the session as the last two ticks left it
    struct Body {
        std::int32_t id = 0, owner = 0;
        bool npc = false;
        Pose now, before;
    };
    struct Scene {
        std::unordered_map<std::int32_t, Body> bodies;
        std::unordered_set<std::int32_t> interest;
        std::int32_t focus_connection = 0, focus_ghost = 0;
        Pose focus_predicted, focus_predicted_before;
        bool focus_seen = false;
        std::deque<Sample> predicted_trail, server_trail;
        std::deque<Mark> marks;
        std::deque<Correction> corrections;
        ViewTick last{};
        double tick_time = -1, prev_tick_time = -1, warm_end = -1;
    };
    Scene live_;  // read from the session on its thread
    Scene d_;     // what the frames being drawn show
    std::unique_ptr<ecs::Query> server_query_, focus_query_;
    LocalHost* host_ = nullptr;
    std::uint64_t focus_corrections_ = 0, focus_snapshots_ = 0;
    // frames drawn on their own thread when nothing is shown in a window: the session's thread only hands over a tick's scene
    struct FrameAsk {
        double time = 0;
        float alpha = 0;
        bool keep = false;
    };
    struct Job {
        Scene scene;
        std::vector<FrameAsk> frames;
    };
    static constexpr std::size_t kQueued = 8;
    std::thread drawer_;
    std::mutex jobs_m_;
    std::condition_variable jobs_cv_;
    std::deque<Job> jobs_;
    bool closing_ = false;
    std::atomic<bool> failed_{false};
    std::atomic<std::size_t> queued_{0};
    void draw_jobs();
    void stop_drawer();
    bool run_job(const Job& job);
    std::uint64_t first_frame_ = 0, end_frame_ = 0;  // the frame clock's indices the outputs keep, end exclusive (0 open)
    std::uint64_t frame_index_ = 0;  // frames of the frame clock since the first tick
    std::uint64_t captured_index_ = 0;
    std::vector<double> frame_ms_;

    void release();
    void attach(LocalHost& host);
    void read_ticks(LocalHost& host, const ViewTick& t, double time);
    [[nodiscard]] Pose in_picture(const scene::WorldPosition& at) const noexcept;
    bool frame(double time, float alpha, bool keep);
    void draw_scene(double time, float alpha, const CameraPose& cam, Vec3& look_at, float& mpp);
    void paint_overlay(double time);
    void text(float x, float y, std::string_view s, float size, const ui::Color& c, bool bold = false);
    bool write_capture(std::uint64_t index);
};

bool RenderViewer::start(std::string& error) {
    warnings0_ = core::diagnostic_counts().warning + core::diagnostic_counts().error + core::diagnostic_counts().fatal;
    if (!o_.camera_script.empty()) {
        if (!read_camera_script(o_.camera_script, keys_, error)) return false;
    } else {
        keys_ = preset_keys(o_.camera, static_cast<double>(o_.area), static_cast<double>(o_.radius));
    }
    if (!o_.capture.empty() && !platform::create_directories(o_.capture)) { error = "cannot create " + o_.capture; return false; }
    if (o_.window) {
        if (!platform::init() || !platform::has_display()) { error = "--view needs a display; --capture and --record run without one"; return false; }
        platform::WindowDesc wd;
        wd.title = "Replication session";
        wd.width = o_.width;
        wd.height = o_.height;
        wd.high_dpi = false;
        wd.background[0] = 0.03f; wd.background[1] = 0.043f; wd.background[2] = 0.063f;
        window_ = platform::create_window(wd);
        if (window_ == 0) { error = "the window did not open"; return false; }
    }
    r::DeviceDesc dd;
    dd.name = "net-view";
    device_ = r::create_device(dd);
    if (!device_ || device_->capabilities().backend == r::Backend::Null) { error = r::no_native_device_message(); return false; }
    renderer_ = std::make_unique<rn::Renderer>(*device_);
    if (!renderer_->init(error)) return false;
    graph_ = std::make_unique<rg::Graph>(*device_);
    rn::link_renderer_components();
    scene::link_builtin_components();

    figure_hull_ = renderer_->create_mesh("net-view/hull");
    figure_post_ = renderer_->create_mesh("net-view/post");
    lines_mesh_ = renderer_->create_mesh("net-view/lines");
    if (!build_figure(*renderer_->dynamic_mesh(figure_hull_), true) || !build_figure(*renderer_->dynamic_mesh(figure_post_), false)) { error = "the figures' meshes were refused"; return false; }
    const auto material = [&](std::string_view shader, const Color& c, std::string_view name) {
        rn::RuntimeMaterial m(shader);
        (void)m.set_color("_BaseColor", c);
        (void)m.set_float("_Smoothness", 0.25f);
        return renderer_->create_material(name, m);
    };
    lines_material_ = material("ParticlesUnlit", {1, 1, 1, 1}, "net-view/lines");
    for (std::uint32_t h = 0; h < kHueCount; ++h) {
        body_materials_.push_back(material("Unlit", linear(kHues[h]), "net-view/in"));
        body_materials_.push_back(material("Unlit", linear(kHues[h], kOutside), "net-view/out"));
    }
    body_materials_.push_back(material("Unlit", linear(kNpcIn), "net-view/npc-in"));
    body_materials_.push_back(material("Unlit", linear(kNpcOut), "net-view/npc-out"));
    body_materials_.push_back(material("Unlit", linear(kFocus), "net-view/focus"));

    const ecs::TypeId cam_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<rn::Camera>()};
    camera_ = world_.create(cam_types);
    rn::Camera* cam = world_.get<rn::Camera>(camera_);
    cam->fov = 38;
    cam->near_plane = 1;
    cam->far_plane = std::max(6000.0f, o_.area * 6);
    cam->clear_flags = rn::CameraClearFlags::SolidColor;
    cam->clear_color = linear(kGround);
    cam->msaa = 4;
    cam->main = true;
    world_.advance_tick();

    r::TextureDesc td;
    td.width = o_.width;
    td.height = o_.height;
    td.format = kOutFormat;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    td.name = "net-view-out";
    out_ = device_->create_texture(td);
    if (!out_.valid()) { error = "the view's target was refused"; return false; }
    if (!o_.capture.empty()) {
        r::BufferDesc rb;
        rb.size = static_cast<std::uint64_t>(r::texture_copy_pitch(o_.width * 4)) * o_.height;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "net-view-readback";
        readback_ = device_->create_buffer(rb);
        if (!readback_.valid()) { error = "the read-back buffer was refused"; return false; }
        png_ = std::make_unique<PngWriter>(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u));
    }
    if (window_ != 0) {
        r::SwapchainDesc sd;
        sd.surface = platform::native_surface(window_);
        platform::framebuffer_size(window_, sd.width, sd.height);
        window_w_ = sd.width;
        window_h_ = sd.height;
        sd.vsync_count = 1;
        swapchain_ = device_->create_swapchain(sd);
        if (!swapchain_.valid()) { error = "no swapchain on the window"; return false; }
    }
    if (!o_.record.empty()) {
        player::capture::RecordingDesc d;
        d.name = o_.record;
        d.width = o_.width;
        d.height = o_.height;
        d.fps = o_.fps;
        if (!player::capture::valid(d, error)) return false;
        recorder_ = std::make_unique<player::capture::Recorder>();
        const std::string path = player::capture::resolve(o_.record);
        if (path.empty()) { error = "--record names no file"; return false; }
        if (const player::capture::Status st = recorder_->start(player::capture::make_encoder(), path, d, {}, 0, error); st != player::capture::Status::Ok) {
            error = "--record " + path + " (" + std::string(player::capture::status_name(st)) + "): " + error;
            return false;
        }
        r::SwapchainDesc sd;
        sd.surface = recorder_->encoder()->surface();
        sd.width = recorder_->taken().width;
        sd.height = recorder_->taken().height;
        sd.format = r::Format::RGBA8Unorm;
        sd.vsync_count = 1;
        sd.pre_rotate = false;
        record_swapchain_ = device_->create_swapchain(sd);
        if (!record_swapchain_.valid()) { error = "no swapchain on the encoder's surface"; return false; }
    }
    if (o_.overlay) {
        fonts_ = std::make_shared<ui::FontSet>();
        fonts_->set_clock(ui::GlyphClock::Fixed);
        std::vector<std::string> missing;
        if (!ui::load_default_fonts(*fonts_, error, {}, &missing)) return false;
        canvas_ = std::make_unique<ui::CanvasRenderer>(*device_, kOutFormat);
        if (!canvas_->valid()) { error = "the overlay's canvas: " + canvas_->error(); return false; }
        canvas_->register_fonts(*fonts_);
    }
    if (!o_.csv.empty()) csv_ = "frame,time,repeat,tick,server_ms,second,second_server_ms,kbps_per_client,corrections_per_client,connected,interest_size,focus\n";
    if (!o_.window) drawer_ = std::thread([this] { draw_jobs(); });
    return true;
}

void RenderViewer::release() {
    stop_drawer();
    if (released_) return;
    released_ = true;
    if (device_) device_->wait_idle();
    server_query_.reset();
    focus_query_.reset();
    if (graph_) graph_->release();
    canvas_.reset();
    if (device_) {
        if (swapchain_.valid()) device_->destroy_swapchain(swapchain_);
        if (record_swapchain_.valid()) device_->destroy_swapchain(record_swapchain_);
        if (readback_.valid()) device_->destroy(readback_);
        if (out_.valid()) device_->destroy(out_);
    }
    recorder_.reset();
    graph_.reset();
    renderer_.reset();
    device_.reset();
    if (window_ != 0) platform::destroy_window(window_);
    window_ = 0;
}

void RenderViewer::attach(LocalHost& host) {
    host_ = &host;
    live_.bodies.clear();
    live_.predicted_trail.clear();
    live_.server_trail.clear();
    live_.marks.clear();
    live_.corrections.clear();
    live_.focus_seen = false;
    server_query_ = std::make_unique<ecs::Query>(host.server().world(), ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    focus_query_.reset();
    if (o_.focus < host.client_count())
        focus_query_ = std::make_unique<ecs::Query>(host.client(o_.focus).world(), ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<NetPredicted>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
}

// A place in the world's coordinates as the picture has it: metres from the area's centre.
Pose RenderViewer::in_picture(const scene::WorldPosition& at) const noexcept {
    const auto metres = [](double v, double centre) { return static_cast<float>(v - centre); };
    return {{metres(at.ecef.x, o_.centre.x), metres(at.ecef.y, o_.centre.y), metres(at.ecef.z, o_.centre.z)},
            {static_cast<float>(at.rotation.x), static_cast<float>(at.rotation.y), static_cast<float>(at.rotation.z), static_cast<float>(at.rotation.w)}};
}

// Reads the tick: every server ghost, the focus client's interest, its predicted body, corrections and snapshots; nothing is written.
void RenderViewer::read_ticks(LocalHost& host, const ViewTick& t, double time) {
    ServerReplication* server = host.server().server();
    const ecs::World& sw = host.server().world();
    for (auto& [id, b] : live_.bodies) b.before = b.now;
    std::unordered_set<std::int32_t> seen;
    server_query_->each_chunk([&](ecs::ChunkView& v) {
        const auto ghosts = v.get_read<NetGhost>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const std::int32_t id = ghosts[i].id;
            if (id == 0 || !sw.enabled(v.entities()[i])) continue;
            const NetOwner* owner = sw.get_read<NetOwner>(v.entities()[i]);
            auto [it, fresh] = live_.bodies.try_emplace(id);
            Body& b = it->second;
            b.id = id;
            b.owner = owner != nullptr ? owner->connection : 0;
            b.npc = b.owner == 0;
            scene::WorldPosition at;
            b.now = scene::root_place(sw, v.entities()[i], at) ? in_picture(at) : Pose{};
            if (fresh) b.before = b.now;
            seen.insert(id);
        }
    });
    for (auto it = live_.bodies.begin(); it != live_.bodies.end();) it = seen.contains(it->first) ? std::next(it) : live_.bodies.erase(it);
    live_.interest.clear();
    live_.focus_connection = 0;
    live_.focus_ghost = 0;
    if (o_.focus >= host.client_count() || server == nullptr) return;
    ClientReplication* client = host.client(o_.focus).client();
    if (client == nullptr) return;
    live_.focus_connection = client->connection_id();
    if (const ecs::Entity c = server->connection(live_.focus_connection); c.valid())
        for (const std::int32_t id : server->interest(c)) live_.interest.insert(id);
    for (const auto& [id, b] : live_.bodies)
        if (b.owner == live_.focus_connection && live_.focus_connection != 0) live_.focus_ghost = id;
    if (live_.focus_ghost != 0) {
        live_.server_trail.push_back({time, live_.bodies[live_.focus_ghost].now.position});
    }
    bool have = false;
    Pose presented, simulated;
    ecs::Entity body{};
    if (focus_query_) {
        const scene::SceneOrigin* own = scene::find_scene_origin(host.client(o_.focus).world());  // a client's frame is not the server's
        focus_query_->each_chunk([&](ecs::ChunkView& v) {
            const auto poses = v.get_read<scene::Transform>();
            for (std::uint32_t i = 0; i < v.count && !have; ++i) {
                have = true;
                body = v.entities()[i];
                presented = in_picture(scene::to_world(own, poses[i].position, poses[i].rotation));
                scene::Transform s = poses[i];
                (void)client->simulated_pose(body, s);
                simulated = in_picture(scene::to_world(own, s.position, s.rotation));
            }
        });
    }
    const ClientStats& st = client->stats();
    if (have) {
        live_.focus_predicted_before = live_.focus_seen ? live_.focus_predicted : presented;
        if (st.corrections > focus_corrections_ && live_.focus_seen) {
            Vec3 offset{};
            Quat rot{};
            const Vec3 from = client->correction_offset(body, offset, rot) ? Vec3{simulated.position.x + offset.x, simulated.position.y + offset.y, simulated.position.z + offset.z}
                                                                            : live_.focus_predicted.position;
            const float dx = from.x - simulated.position.x, dz = from.z - simulated.position.z;
            live_.corrections.push_back({time, from, simulated.position, std::sqrt(dx * dx + dz * dz)});
            live_.marks.push_back({time, simulated.position, true});
        }
        if (st.snapshots > focus_snapshots_ && live_.focus_seen) live_.marks.push_back({time, presented.position, false});
        live_.focus_predicted = presented;
        live_.focus_seen = true;
        live_.predicted_trail.push_back({time, presented.position});
    }
    focus_corrections_ = st.corrections;
    focus_snapshots_ = st.snapshots;
    const double keep = time - 8;
    while (!live_.predicted_trail.empty() && live_.predicted_trail.front().t < keep) live_.predicted_trail.pop_front();
    while (!live_.server_trail.empty() && live_.server_trail.front().t < keep) live_.server_trail.pop_front();
    while (!live_.marks.empty() && live_.marks.front().t < time - 1.5) live_.marks.pop_front();
    while (!live_.corrections.empty() && live_.corrections.front().t < time - 4) live_.corrections.pop_front();
    (void)t;
}

bool RenderViewer::tick(LocalHost& host, const ViewTick& t) {
    if (host_ != &host || t.repeat != live_.last.repeat || live_.bodies.empty()) {
        if (host_ != &host || t.repeat != live_.last.repeat) {
            attach(host);
            live_.tick_time = live_.prev_tick_time = -1;
            live_.warm_end = -1;
            frame_index_ = 0;
        }
    }
    ++report_.ticks;
    const double time = static_cast<double>(t.tick) / std::max<std::uint32_t>(1, t.hz);
    if (t.measured && live_.warm_end < 0) {
        live_.warm_end = time - 1.0 / std::max<std::uint32_t>(1, t.hz);
        first_frame_ = core::saturate_cast<std::uint64_t>(std::round((live_.warm_end + o_.from) * o_.fps)) + 1;
        end_frame_ = o_.seconds > 0 ? first_frame_ + core::saturate_cast<std::uint64_t>(std::round(o_.seconds * o_.fps)) : 0;
    }
    read_ticks(host, t, time);
    live_.last = t;
    live_.prev_tick_time = live_.tick_time < 0 ? time - 1.0 / std::max<std::uint32_t>(1, t.hz) : live_.tick_time;
    live_.tick_time = time;
    // every frame of the frame clock that falls in (previous tick, this tick]
    Job job;
    for (;;) {
        const double ft = static_cast<double>(frame_index_) / o_.fps;
        if (ft > time + 1e-9) break;
        ++frame_index_;
        if (ft <= live_.prev_tick_time + 1e-9) continue;
        const std::uint64_t index = frame_index_ - 1;
        const bool wanted = live_.warm_end >= 0 && index >= first_frame_ && (end_frame_ == 0 || index < end_frame_);
        const bool keep = wanted && (!o_.capture.empty() || !o_.record.empty() || !o_.csv.empty());
        if (!keep && !o_.window) continue;
        job.frames.push_back({ft, static_cast<float>((ft - live_.prev_tick_time) / (live_.tick_time - live_.prev_tick_time)), keep});
    }
    if (!job.frames.empty()) {
        job.scene = live_;
        if (!drawer_.joinable()) {
            if (!run_job(job)) return false;
        } else {
            // a full queue waits here, between the session's ticks; spinning keeps this core as warm as the run without the view
            while (queued_.load(std::memory_order_acquire) >= kQueued && !failed_.load(std::memory_order_acquire)) std::this_thread::yield();
            {
                std::lock_guard lock(jobs_m_);
                jobs_.push_back(std::move(job));
                queued_.fetch_add(1, std::memory_order_release);
            }
            jobs_cv_.notify_one();
        }
    }
    if (failed_.load(std::memory_order_acquire)) return false;
    if (o_.window) {
        std::vector<platform::Event> events;
        (void)platform::poll_events(events);
        for (const platform::Event& e : events)
            if (e.type == platform::EventType::WindowClose || e.type == platform::EventType::Quit) return false;
    }
    return true;
}

void RenderViewer::stop_drawer() {
    if (!drawer_.joinable()) return;
    {
        std::lock_guard lock(jobs_m_);
        closing_ = true;
    }
    jobs_cv_.notify_all();
    drawer_.join();
}

bool RenderViewer::run_job(const Job& job) {
    d_ = job.scene;
    for (const FrameAsk& f : job.frames)
        if (!frame(f.time, f.alpha, f.keep)) return false;
    return true;
}

void RenderViewer::draw_jobs() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(jobs_m_);
            jobs_cv_.wait(lock, [&] { return closing_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        const bool ok = !failed_.load(std::memory_order_acquire) && run_job(job);
        queued_.fetch_sub(1, std::memory_order_release);
        if (!ok) failed_.store(true, std::memory_order_release);
    }
}

void RenderViewer::draw_scene(double time, float alpha, const CameraPose& cam, Vec3& look_at, float& mpp) {
    Vec3 focus{};
    if (d_.focus_ghost != 0) {
        const Body& b = d_.bodies[d_.focus_ghost];
        focus = lerp(b.before.position, b.now.position, alpha);
    }
    look_at = lerp(Vec3{0, 0, 0}, focus, static_cast<float>(cam.look));
    const Quat rot = rn::quat_from_euler_degrees(static_cast<float>(cam.pitch), static_cast<float>(cam.yaw), 0);
    const Vec3 back = rn::rotate(rot, Vec3{0, 0, 1});
    const auto d = static_cast<float>(cam.distance);
    scene::Transform* ct = world_.get<scene::Transform>(camera_);
    ct->position = {look_at.x + back.x * d, look_at.y + back.y * d, look_at.z + back.z * d};
    ct->rotation = rot;
    const rn::Camera* lens = world_.get_read<rn::Camera>(camera_);
    mpp = 2 * d * static_cast<float>(std::tan(static_cast<double>(lens->fov) * kPi / 360)) / static_cast<float>(o_.height);

    // bodies: one instanced draw per material
    const float size_px = std::max(1.0f, static_cast<float>(o_.height) / 1080.0f);
    const bool ground = o_.scene == "ground";
    std::vector<std::vector<rn::Mat4>> groups(body_materials_.size());
    const std::size_t npc_in = kHueCount * 2, npc_out = npc_in + 1, focus_group = npc_in + 2;
    for (const auto& [id, b] : d_.bodies) {
        const Vec3 p = lerp(b.before.position, b.now.position, alpha);
        const Quat q = nlerp(b.before.rotation, b.now.rotation, alpha);
        const bool in = d_.interest.empty() || d_.interest.contains(id);
        std::size_t g = 0;
        float length = 0;
        if (id == d_.focus_ghost) { g = focus_group; length = ground ? 4.0f : 13; }
        else if (b.npc) { g = in ? npc_in : npc_out; length = ground ? 2.6f : 11; }
        else { g = static_cast<std::size_t>(static_cast<std::uint32_t>(b.owner) % kHueCount) * 2 + (in ? 0 : 1); length = ground ? 3.0f : 10; }
        length = std::max(length, (ground ? 7.0f : 12.0f) * mpp * size_px);
        groups[g].push_back(rn::Mat4::trs({p.x, ground ? p.y : 0.0f, p.z}, q, {length, length, length}));
    }
    for (std::size_t g = 0; g < groups.size(); ++g) {
        if (groups[g].empty()) continue;
        rn::DrawParams dp;
        dp.mesh = rn::Renderer::submesh_id(ground ? figure_post_ : figure_hull_, 0);
        dp.material = body_materials_[g];
        dp.shadow_casting_mode = rn::ShadowCastingMode::Off;
        renderer_->draw_mesh_instanced(dp, groups[g]);
    }

    // ribbons: the grid, the area's edge, the focus client's interest, its two trails, its corrections and the marks
    Ribbons rb;
    const float y = ground ? 0.05f : -0.4f, px = mpp * size_px;
    const Color ground_c = linear(kGround), grid = linear(kGrid), edge = linear(kEdge);
    const float half = o_.area * 0.5f, step = o_.area >= 600 ? 100.0f : 50.0f;
    for (float v = -half; v <= half + 0.01f; v += step) {
        rb.segment({v, y, -half}, {v, y, half}, 1.2f * px, grid, grid, y);
        rb.segment({-half, y, v}, {half, y, v}, 1.2f * px, grid, grid, y);
    }
    rb.segment({-half, y, -half}, {half, y, -half}, 2.2f * px, edge, edge, y);
    rb.segment({half, y, -half}, {half, y, half}, 2.2f * px, edge, edge, y);
    rb.segment({half, y, half}, {-half, y, half}, 2.2f * px, edge, edge, y);
    rb.segment({-half, y, half}, {-half, y, -half}, 2.2f * px, edge, edge, y);
    const float ly = y + 0.1f;
    if (d_.focus_ghost != 0 && o_.radius > 0) {
        rb.ring(focus, o_.radius, 2.4f * px, mix(ground_c, linear(kFocus), 0.75f), ly);
        rb.ring(focus, o_.radius * 1.2f, 1.6f * px, mix(ground_c, linear(kFocus), 0.35f), ly, 48);
    }
    const auto trail = [&](const std::deque<Sample>& s, std::uint32_t hex, float width, float yy, const Vec3* head) {
        const Color full = linear(hex);
        for (std::size_t i = 1; i < s.size(); ++i) {
            const float a = 1 - static_cast<float>((time - s[i - 1].t) / 8.0), b = 1 - static_cast<float>((time - s[i].t) / 8.0);
            rb.segment(s[i - 1].at, s[i].at, width * px, mix(ground_c, full, std::clamp(a, 0.0f, 1.0f)), mix(ground_c, full, std::clamp(b, 0.0f, 1.0f)), yy);
        }
        if (head != nullptr && !s.empty()) rb.segment(s.back().at, *head, width * px, full, full, yy);
    };
    const Vec3 predicted = lerp(d_.focus_predicted_before.position, d_.focus_predicted.position, alpha);
    trail(d_.server_trail, kServerTrail, 5.5f, ly + 0.05f, d_.focus_ghost != 0 ? &focus : nullptr);
    trail(d_.predicted_trail, kFocus, 2.0f, ly + 0.1f, d_.focus_seen ? &predicted : nullptr);
    for (const Correction& c : d_.corrections) {
        const float fade = std::clamp(1 - static_cast<float>((time - c.t) / 4.0), 0.0f, 1.0f);
        const Color col = mix(ground_c, linear(kCorrection), fade);
        rb.segment(c.from, c.to, 3.4f * px, col, col, ly + 0.15f);
        rb.ring(c.from, 3.0f * px, 2.0f * px, col, ly + 0.15f);
    }
    for (const Mark& m : d_.marks) {
        const double age = time - m.t, life = m.correction ? 1.2 : 0.35;
        if (age < 0 || age > life) continue;
        const auto s = static_cast<float>(age / life);
        const float radius = (m.correction ? 10 + 46 * s : 7 + 16 * s) * px;
        const Color col = mix(ground_c, linear(m.correction ? kCorrection : kSnapshot), 1 - s);
        rb.ring(m.at, radius, (m.correction ? 3.0f : 2.0f) * px, col, ly + 0.2f);
    }
    if (!rb.upload(*renderer_->dynamic_mesh(lines_mesh_))) return;
    if (!rb.empty()) {
        rn::DrawParams lp;
        lp.mesh = rn::Renderer::submesh_id(lines_mesh_, 0);
        lp.material = lines_material_;
        lp.shadow_casting_mode = rn::ShadowCastingMode::Off;
        renderer_->draw_mesh(lp, rn::Mat4{});
    }
}

void RenderViewer::text(float x, float y, std::string_view s, float size, const ui::Color& c, bool bold) {
    ui::TextStyle st;
    st.font_size = size;
    st.bold = bold;
    st.white_space = ui::WhiteSpace::NoWrap;
    ui::TextBlock block;
    ui::layout_text(s, st, *fonts_, scratch_, block);
    if (!block.complete(*fonts_)) {
        fonts_->settle();
        ui::layout_text(s, st, *fonts_, scratch_, block);
    }
    overlay_.text(block, *fonts_, x, y, c, size);
}

void RenderViewer::paint_overlay(double time) {
    overlay_.clear();
    if (!o_.overlay) return;
    const float u = static_cast<float>(o_.height) / 1080.0f;
    const float pad = 28 * u, size = 21 * u, line = 31 * u;
    const ui::Color white = display(0xF2F5F8), dim = display(0x9AA7B4), panel = display(0x05070A, 0.72f);
    char b[160];
    const float radii[4] = {12 * u, 12 * u, 12 * u, 12 * u};
    overlay_.rect(ui::Rect{pad, pad, 470 * u, line * 6.6f}, panel, radii);
    float y = pad + 18 * u;
    std::snprintf(b, sizeof b, "tick %llu", static_cast<unsigned long long>(d_.last.tick));
    text(pad + 22 * u, y, b, size * 1.25f, white, true);
    std::snprintf(b, sizeof b, "%u Hz   t %.2f s", d_.last.hz, time);
    text(pad + 250 * u, y + 4 * u, b, size * 0.85f, dim);
    y += line * 1.35f;
    const bool closed = d_.last.second >= 0;
    std::snprintf(b, sizeof b, "%.3f ms server tick", d_.last.server_ms);
    text(pad + 22 * u, y, b, size, white);
    y += line;
    if (closed) std::snprintf(b, sizeof b, "%.3f ms mean over second %lld", d_.last.second_server_ms, static_cast<long long>(d_.last.second));
    else std::snprintf(b, sizeof b, "the first second is still running");
    text(pad + 22 * u, y, b, size * 0.85f, dim);
    y += line;
    std::snprintf(b, sizeof b, closed ? "%.1f kbit/s per client" : "- kbit/s per client", d_.last.kbps_per_client);
    text(pad + 22 * u, y, b, size, white);
    y += line;
    const bool predicting = d_.focus_seen;
    if (predicting) std::snprintf(b, sizeof b, closed ? "%.3f corrections/s per client" : "- corrections/s per client", d_.last.corrections_per_client);
    else std::snprintf(b, sizeof b, "thin clients: no prediction");
    text(pad + 22 * u, y, b, size, predicting ? white : dim);
    y += line;
    std::snprintf(b, sizeof b, "%u clients   %u NPCs   %zu in view of the focus", o_.clients, o_.npcs, d_.interest.size());
    text(pad + 22 * u, y, b, size * 0.85f, dim);

    // the legend, bottom left
    struct Row { std::uint32_t hex; const char* label; bool line; bool predicted; };
    const Row rows[] = {{kFocus, "client in focus", false, false}, {kHues[0], "other clients (colour per connection)", false, false}, {kNpcIn, "NPCs in its interest set", false, false},
                        {kNpcOut, "outside its interest set", false, false}, {kFocus, "predicted path (client)", true, true}, {kServerTrail, "authoritative path (server)", true, false},
                        {kCorrection, "correction", true, true}, {kSnapshot, "snapshot applied", true, true}};
    const float lh = 27 * u, ls = size * 0.82f;
    std::size_t shown = 0;
    for (const Row& row : rows) shown += predicting || !row.predicted ? 1 : 0;
    const float legend = lh * (static_cast<float>(shown) + 0.6f), top = static_cast<float>(o_.height) - pad - legend;
    overlay_.rect(ui::Rect{pad, top, 400 * u, legend}, panel, radii);
    float ry = top + 14 * u;
    for (const Row& row : rows) {
        if (row.predicted && !predicting) continue;
        const ui::Color c = display(row.hex);
        if (row.line) overlay_.line(pad + 22 * u, ry + lh * 0.42f, pad + 52 * u, ry + lh * 0.42f, 3 * u, c);
        else {
            const float rr[4] = {4 * u, 4 * u, 4 * u, 4 * u};
            overlay_.rect(ui::Rect{pad + 29 * u, ry + lh * 0.18f, 15 * u, 15 * u}, c, rr);
        }
        text(pad + 66 * u, ry + 2 * u, row.label, ls, white);
        ry += lh;
    }
    if (!d_.corrections.empty()) {
        std::snprintf(b, sizeof b, "last correction %.2f m", static_cast<double>(d_.corrections.back().metres));
        const float w = 300 * u;
        overlay_.rect(ui::Rect{static_cast<float>(o_.width) - pad - w, pad, w, line * 1.6f}, panel, radii);
        text(static_cast<float>(o_.width) - pad - w + 22 * u, pad + 14 * u, b, size, display(kCorrection));
    }
    canvas_->sync_fonts();
}

bool RenderViewer::frame(double time, float alpha, bool keep) {
    const std::int64_t t0 = platform::monotonic_ns();
    const CameraPose cam = camera_at(keys_, d_.warm_end >= 0 ? time - d_.warm_end - o_.from : 0);
    Vec3 look{};
    float mpp = 1;
    draw_scene(time, alpha, cam, look, mpp);
    if (o_.overlay) paint_overlay(time);
    world_.advance_tick();

    rn::RenderSettings s;
    s.width = o_.width;
    s.height = o_.height;
    s.msaa = 4;
    s.time_seconds = time;
    s.post = false;
    s.shadow_distance = 0;
    device_->begin_frame();
    graph_->begin();
    const rg::TextureId frame = renderer_->render_frame(world_, *graph_, s);
    const rg::TextureId out = graph_->import_texture(out_, out_state_, "net-view-out");
    std::string error;
    rn::Renderer::PostProgram* present = renderer_->fullscreen_program("present.slang", "fsPresent", kOutFormat, 1, rn::Renderer::Blend::None, error);
    if (present == nullptr || !frame.valid()) {
        device_->end_frame();
        report_.error = present == nullptr ? "the present program: " + error : "the renderer made no frame";
        return false;
    }
    {
        rg::PassDesc p;
        p.name = "net-view-present";
        rg::PassAttachment a;
        a.texture = out;
        a.load = r::LoadOp::DontCare;
        a.store = r::StoreOp::Store;
        p.colors = {a};
        p.side_effects = true;
        p.reads.push_back(rg::ResourceUse{frame, rg::Access::ShaderRead});
        const r::PipelineHandle pipeline = rn::Renderer::pipeline_of(*present);
        const std::uint32_t sampler = renderer_->sampler_index(true, false), w = o_.width, h = o_.height;
        r::Device* dev = device_.get();
        ui::CanvasRenderer* canvas = canvas_.get();
        const ui::DrawList* list = &overlay_;
        if (canvas != nullptr) p.prologue = [canvas](rg::PassContext& ctx) { (void)canvas->textures().record(ctx.list, r::FrameUploads::Mode::Unbounded); };
        p.execute = [dev, frame, pipeline, sampler, w, h, canvas, list](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, w, h});
            ctx.list.set_pipeline(pipeline);
            const std::uint32_t push[4] = {dev->bindless_index(ctx.texture(frame)), sampler, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
            if (canvas != nullptr) {
                canvas->begin_frame();
                canvas->render(*list, ctx.list, w, h);
            }
        };
        (void)graph_->add_pass(std::move(p));
    }
    // the window and the encoder take the composed frame through the player's fit program
    const auto fit = [&](r::TextureHandle image, const char* name) {
        const r::TextureDesc td = device_->texture_desc(image);
        rn::Renderer::PostProgram* program = renderer_->fullscreen_program("present.slang", "fsFit", td.format, 1, rn::Renderer::Blend::None, error);
        if (program == nullptr) return false;
        const double sc = std::min(static_cast<double>(td.width) / o_.width, static_cast<double>(td.height) / o_.height);
        const float sx = static_cast<float>(o_.width * sc / td.width), sy = static_cast<float>(o_.height * sc / td.height);
        const rg::TextureId target = graph_->import_texture(image, r::ResourceState::Present, name);
        renderer_->add_fullscreen_pass(*graph_, name, program, {out}, target, td.width, td.height, [sx, sy](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
            const std::uint32_t pp[2] = {idx[0], sampler};
            const float f[2] = {sx, sy};
            std::memcpy(push, pp, sizeof pp);
            std::memcpy(push + sizeof pp, f, sizeof f);
            return sizeof pp + sizeof f;
        });
        graph_->export_resource(target, r::ResourceState::Present);
        return true;
    };
    r::TextureHandle window_image, record_image;
    if (swapchain_.valid()) {
        std::uint32_t fw = 0, fh = 0;
        platform::framebuffer_size(window_, fw, fh);
        if (fw != 0 && fh != 0 && (fw != window_w_ || fh != window_h_)) {
            device_->wait_idle();
            device_->resize_swapchain(swapchain_, fw, fh);
            window_w_ = fw;
            window_h_ = fh;
        }
        window_image = device_->acquire_image(swapchain_);
        if (window_image.valid() && !fit(window_image, "net-view-window")) window_image = {};
    }
    std::int64_t pts = 0;
    bool record_due = false;
    const std::int64_t slot_ns = player::capture::slot_time_ns(captured_index_, o_.fps, 1) + 1;
    if (recorder_ && keep && recorder_->frame_due(slot_ns, pts)) {
        record_image = device_->acquire_image(record_swapchain_);
        if (record_image.valid()) {
            (void)device_->set_present_time(record_swapchain_, recorder_->clock_base() + pts);
            record_due = fit(record_image, "net-view-record");
        } else {
            recorder_->slot_dropped();
        }
    }
    graph_->export_resource(out, keep && readback_.valid() ? r::ResourceState::CopySource : r::ResourceState::ShaderRead);
    if (!graph_->compile()) {
        device_->end_frame();
        report_.error = "the view's render graph did not compile";
        return false;
    }
    graph_->execute();
    out_state_ = keep && readback_.valid() ? r::ResourceState::CopySource : r::ResourceState::ShaderRead;
    if (window_image.valid()) device_->present(swapchain_);
    if (record_due) {
        device_->present(record_swapchain_);
        recorder_->frame_sent(pts, true);
        ++report_.recorded;
        if (const player::capture::Status st = recorder_->poll(error); st != player::capture::Status::Ok) {
            device_->end_frame();
            report_.error = "the recording: " + error;
            return false;
        }
    }
    bool ok = true;
    if (keep && readback_.valid()) {
        device_->wait_idle();
        r::CommandList* cl = device_->create_command_list(r::QueueType::Graphics, "net-view-readback");
        cl->begin();
        cl->copy_texture_to_buffer(out_, r::TextureRegion{}, readback_, 0, r::texture_copy_pitch(o_.width * 4));
        cl->end();
        r::CommandList* lists[] = {cl};
        device_->wait(r::QueueType::Graphics, device_->submit(r::QueueType::Graphics, lists));
        device_->destroy_command_list(cl);
        ok = write_capture(captured_index_);
    }
    device_->end_frame();
    if (keep) {
        if (!csv_.empty()) {
            char row[320];
            std::snprintf(row, sizeof row, "%llu,%.6f,%u,%llu,%.4f,%lld,%.4f,%.2f,%.3f,%u,%zu,%d\n", static_cast<unsigned long long>(captured_index_), time, d_.last.repeat,
                          static_cast<unsigned long long>(d_.last.tick), d_.last.server_ms, static_cast<long long>(d_.last.second), d_.last.second_server_ms, d_.last.kbps_per_client,
                          d_.last.corrections_per_client, d_.last.connected, d_.interest.size(), d_.focus_connection);
            csv_ += row;
        }
        ++captured_index_;
    }
    ++report_.frames;
    frame_ms_.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
    return ok;
}

bool RenderViewer::write_capture(std::uint64_t index) {
    const std::uint32_t row = o_.width * 4, pitch = r::texture_copy_pitch(row);
    const auto* p = static_cast<const std::uint8_t*>(device_->map(readback_));
    if (p == nullptr) {
        report_.error = "the read-back did not map";
        return false;
    }
    assets::Image img;
    img.width = o_.width;
    img.height = o_.height;
    img.pixels.resize(static_cast<std::size_t>(row) * o_.height);
    for (std::uint32_t y = 0; y < o_.height; ++y) std::memcpy(img.pixels.data() + static_cast<std::size_t>(y) * row, p + static_cast<std::size_t>(y) * pitch, row);
    device_->unmap(readback_);
    for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
    char name[32];
    std::snprintf(name, sizeof name, "frame-%06llu.png", static_cast<unsigned long long>(index));
    png_->push(platform::join(o_.capture, name), std::move(img));
    ++report_.captured;
    return true;
}

ViewReport RenderViewer::finish() {
    stop_drawer();
    if (png_ && !png_->finish() && report_.error.empty()) report_.error = "a PNG frame did not write under " + o_.capture;
    if (recorder_ && recorder_->state() != player::capture::State::Idle) {
        std::string error;
        device_->wait_idle();
        if (const player::capture::Status st = recorder_->stop(error); st != player::capture::Status::Ok && report_.error.empty()) report_.error = "the recording did not finish: " + error;
        report_.missed = recorder_->stats().missed;
    }
    if (!csv_.empty() && !platform::write_file(o_.csv, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(csv_.data()), csv_.size())) && report_.error.empty())
        report_.error = "cannot write " + o_.csv;
    if (!frame_ms_.empty()) {
        double sum = 0;
        for (const double v : frame_ms_) sum += v;
        report_.frame_ms_mean = sum / static_cast<double>(frame_ms_.size());
        report_.frame_ms_max = *std::max_element(frame_ms_.begin(), frame_ms_.end());
    }
    release();
    const core::DiagnosticCounts c = core::diagnostic_counts();
    report_.warnings = static_cast<std::uint32_t>(c.warning + c.error + c.fatal - warnings0_);
    return report_;
}

std::unique_ptr<SessionViewer> make_render_viewer(const ViewOptions& options, std::string& error) {
    auto v = std::make_unique<RenderViewer>(options);
    if (!v->start(error)) return nullptr;
    return v;
}

const schema::Registration g_viewer{[] { set_viewer_factory(&make_render_viewer); }};

// A short session drawn offscreen: frames come out, the overlay shows the bench's seconds, and the world hashes match a run without the view.
bool probe_session_view() {
    std::unique_ptr<r::Device> dev = r::create_device(r::DeviceDesc{});
    if (!dev || dev->capabilities().backend == r::Backend::Null) {
        core::emit(core::Severity::Info, "net", "net.session-view: no native graphics device, skipped");
        return true;
    }
    dev.reset();
    BenchOptions o;
    o.clients = 4;
    o.npcs = 40;
    o.area = 300;
    o.radius = 80;
    o.seconds = 2;
    o.repeats = 1;
    o.predict = true;
    o.push_every = 20;
    o.world_hash = true;
    const BenchReport plain = run_bench(o);
    ViewOptions vo;
    vo.width = 320;
    vo.height = 180;
    vo.fps = 30;
    vo.csv = platform::join(platform::process_temp_directory(), "net-view-probe.csv");
    vo.clients = o.clients;
    vo.npcs = o.npcs;
    vo.area = o.area;
    vo.radius = o.radius;
    std::string error;
    std::unique_ptr<SessionViewer> viewer = make_viewer(vo, error);
    if (!viewer) {
        core::emit(core::Severity::Error, "net", "net.session-view: " + error);
        return false;
    }
    o.viewer = viewer.get();
    const BenchReport viewed = run_bench(o);
    const ViewReport vr = viewer->finish();
    (void)platform::remove_file(vo.csv);
    const bool same = plain.ok && viewed.ok && plain.repeats[0].world_hashes == viewed.repeats[0].world_hashes;
    if (!same || vr.frames < 50 || !vr.error.empty()) {
        core::emit(core::Severity::Error, "net", "net.session-view: " + (vr.error.empty() ? std::string(same ? "too few frames" : "the world differs with the view on") : vr.error));
        return false;
    }
    return true;
}
JAGE_TEST_SCENE_PROBE("net.session-view", "net", &probe_session_view);

}  // namespace
}  // namespace jage::replication
