// Node functions and nodes on the native device against CPU references (manual chapter 21, "Tests").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/library.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace sg = jage::shadergraph;
namespace r = jage::rhi;
namespace p = jage::platform;
namespace json = jage::core::json;

namespace {

using F4 = std::array<float, 4>;
using V = sg::ValueType;
constexpr int kInputs = 6;           // float4 inputs per case: a to f
using Inputs = std::array<F4, kInputs>;
constexpr std::uint32_t kWidth = 16;  // pixels per row: 16 RGBA32F texels are one 256-byte copy row
constexpr float kPi = 3.14159265358979f;

// ---- the device harness -------------------------------------------------------------------------

// the shader compiler's binding kinds as the RHI's (storage buffers for the rest)
r::BindingKind binding_kind(jage::shaders::BindingKind k) {
    using SK = jage::shaders::BindingKind;
    static const std::pair<SK, r::BindingKind> kinds[] = {{SK::ConstantBuffer, r::BindingKind::ConstantBuffer}, {SK::Texture, r::BindingKind::Texture}, {SK::Sampler, r::BindingKind::Sampler},
                                                          {SK::StorageTexture, r::BindingKind::StorageTexture}, {SK::PushConstant, r::BindingKind::PushConstants}};
    for (const auto& [from, to] : kinds) if (from == k) return to;
    return r::BindingKind::StorageBuffer;
}

// A float as Slang source that reads back as the same float (NaN and infinities by their bits).
std::string literal(float v) {
    if (std::isnan(v)) return "asfloat(0x7fc00000u)";
    if (std::isinf(v)) return v > 0 ? "asfloat(0x7f800000u)" : "asfloat(0xff800000u)";
    if (v == 0 && std::signbit(v)) return "asfloat(0x80000000u)";
    char buf[48];
    std::snprintf(buf, sizeof buf, "%.9g", static_cast<double>(v));
    return buf;
}

struct Stage {
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
    jage::shaders::CompileResult result;
};

class Gpu {
public:
    Gpu() {
        dev_ = jage::test::try_create_native_device("shadergraph-node-tests", true);
        ok_ = dev_ != nullptr;
    }
    ~Gpu() { if (dev_) dev_->wait_idle(); }
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] r::Backend backend() const noexcept { return dev_ ? dev_->capabilities().backend : r::Backend::Null; }
    std::string diagnostics;  // the compiler's diagnostics of every stage built since the last clear

    // One pixel per case, or with `field` every pixel of a field x field target on case 0; `out` gets one float4 each.
    bool run(const std::string& module, const std::string& body, const std::vector<Inputs>& cases, std::vector<F4>& out, std::uint32_t field = 0) {
        out.clear();
        if (!ok_ || cases.empty()) return false;
        const std::uint32_t count = static_cast<std::uint32_t>(cases.size());
        const std::uint32_t width = field != 0 ? field : std::min(count, kWidth), height = field != 0 ? field : (count + kWidth - 1) / kWidth;
        std::string src = module;
        src += "\nstatic const float4 kNodeTestCases[" + std::to_string(count * kInputs) + "] = {";
        for (std::size_t c = 0; c < cases.size(); ++c)
            for (int k = 0; k < kInputs; ++k) {
                const F4& v = cases[c][static_cast<std::size_t>(k)];
                src += std::string(c + static_cast<std::size_t>(k) > 0 ? ", " : "") + "float4(" + literal(v[0]) + ", " + literal(v[1]) + ", " + literal(v[2]) + ", " + literal(v[3]) + ")";
            }
        src += "};\n";
        src += "struct NodeTestVaryings { float4 position : SV_Position; };\n";
        src += "[shader(\"vertex\")]\nNodeTestVaryings vsNodeTest(uint vertex : SV_VertexID)\n{\n    NodeTestVaryings o;\n"
               "    float2 corner = float2(float((vertex << 1u) & 2u), float(vertex & 2u));\n"
               "    o.position = float4(corner * 2.0 - 1.0, 0.0, 1.0);\n    return o;\n}\n";
        src += "[shader(\"fragment\")]\nfloat4 fsNodeTest(NodeTestVaryings input) : SV_Target\n{\n"
               "    uint2 pixel = uint2(input.position.xy);\n";
        src += field != 0 ? "    uint index = 0u;\n" : "    uint index = min(pixel.y * " + std::to_string(kWidth) + "u + pixel.x, " + std::to_string(count - 1) + "u);\n";
        src += "    float4 a = kNodeTestCases[index * 6u + 0u], b = kNodeTestCases[index * 6u + 1u], c = kNodeTestCases[index * 6u + 2u];\n"
               "    float4 d = kNodeTestCases[index * 6u + 3u], e = kNodeTestCases[index * 6u + 4u], f = kNodeTestCases[index * 6u + 5u];\n"
               "    float2 uv = input.position.xy / float2(" + std::to_string(width) + ".0, " + std::to_string(height) + ".0);\n"
               "    float4 result = float4(0.0, 0.0, 0.0, 0.0);\n";
        src += body + "\n    return result;\n}\n";
        const std::string path = dir_.child("sgnodes_" + std::to_string(serial_++) + ".slang");
        if (!p::write_text(path, src)) { std::printf("    cannot write %s\n", path.c_str()); return false; }
        Stage vs, fs;
        const bool built = build(path, "vsNodeTest", r::ShaderStage::Vertex, vs) && build(path, "fsNodeTest", r::ShaderStage::Fragment, fs);
        (void)p::remove_file(path);
        if (!built) return false;
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.object.get();
        pd.fragment = fs.object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA32Float;
        pd.name = "shadergraph-node-test";
        const r::PipelineHandle pipe = dev_->create_graphics_pipeline(pd);
        if (!pipe.valid()) { std::printf("    the node test pipeline did not build\n"); return false; }
        r::TextureDesc td;
        td.width = width; td.height = height;
        td.format = r::Format::RGBA32Float;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "shadergraph-node-test-target";
        const r::TextureHandle target = dev_->create_texture(td);
        const std::uint32_t pitch = r::texture_copy_pitch(width * 16);
        r::BufferDesc bd;
        bd.size = static_cast<std::uint64_t>(pitch) * height;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "shadergraph-node-test-readback";
        const r::BufferHandle readback = dev_->create_buffer(bd);
        dev_->begin_frame();
        r::CommandList* cl = dev_->create_command_list(r::QueueType::Graphics, "shadergraph-node-test");
        cl->begin();
        const r::TextureBarrier to_target[] = {{target, r::ResourceState::Common, r::ResourceState::RenderTarget}};
        cl->barrier(to_target, {});
        r::RenderPassDesc rp;
        rp.name = "shadergraph-node-test";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        cl->begin_render_pass(rp);
        cl->set_pipeline(pipe);
        cl->set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        cl->set_scissor(r::Rect{0, 0, width, height});
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();
        const r::TextureBarrier to_copy[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        r::TextureRegion all;
        cl->copy_texture_to_buffer(target, all, readback, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        const std::uint64_t fence = dev_->submit(r::QueueType::Graphics, lists);
        dev_->wait(r::QueueType::Graphics, fence);
        const auto* bytes = static_cast<const std::uint8_t*>(dev_->map(readback));
        const std::uint32_t pixels = field != 0 ? width * height : count;
        if (bytes != nullptr)
            for (std::uint32_t i = 0; i < pixels; ++i) {
                F4 v;
                std::memcpy(v.data(), bytes + static_cast<std::size_t>(i / width) * pitch + static_cast<std::size_t>(i % width) * 16, 16);
                out.push_back(v);
            }
        dev_->unmap(readback);
        dev_->destroy_command_list(cl);
        dev_->end_frame();
        dev_->destroy(pipe);
        dev_->destroy(target);
        dev_->destroy(readback);
        return bytes != nullptr;
    }

private:
    bool build(const std::string& path, std::string_view entry, r::ShaderStage stage, Stage& out) {
        jage::shaders::CompileRequest req;
        req.source_path = path;
        req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer"), std::string(p::parent_path(path))};
        req.entry = std::string(entry);
        req.stage = stage == r::ShaderStage::Vertex ? jage::shaders::Stage::Vertex : jage::shaders::Stage::Fragment;
        req.target = r::shader_target(*dev_);
        req.disabled_warnings = sg::generated_disabled_warnings();
        req.site = "test_nodes.cpp";
        out.result = jage::shaders::compile(req);
        diagnostics += out.result.diagnostics;
        if (!out.result.ok) { std::printf("    %.*s: %s\n", static_cast<int>(entry.size()), entry.data(), out.result.diagnostics.c_str()); return false; }
        for (const jage::shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
        r::ShaderDesc sd;
        sd.stage = stage;
        sd.code = out.result.code;
        sd.entry = jage::shaders::entry_function_name(entry);
        sd.bindings = out.bindings;
        sd.code_hash = out.result.key;
        sd.name = "shadergraph-node-test";
        out.object = dev_->create_shader(sd);
        if (out.object == nullptr) { std::printf("    create_shader failed for %.*s\n", static_cast<int>(entry.size()), entry.data()); return false; }
        return true;
    }
    jage::test::TempDir dir_{"sgnodes"};
    std::unique_ptr<r::Device> dev_;
    bool ok_ = false;
    int serial_ = 0;
};

// ---- comparing ----------------------------------------------------------------------------------

bool near(float got, float want, float tol) {
    if (std::isnan(want)) return std::isnan(got);
    return std::fabs(got - want) <= tol * std::max(1.0f, std::fabs(want));
}
// Compares the first `n` components; prints the case on a mismatch.
bool expect(const F4& got, const F4& want, int n, float tol, const std::string& what) {
    bool ok = true;
    for (int i = 0; i < n; ++i) if (!near(got[static_cast<std::size_t>(i)], want[static_cast<std::size_t>(i)], tol)) ok = false;
    if (!ok) std::printf("    %s: got (%.7g %.7g %.7g %.7g), want (%.7g %.7g %.7g %.7g)\n", what.c_str(), static_cast<double>(got[0]), static_cast<double>(got[1]), static_cast<double>(got[2]), static_cast<double>(got[3]),
                         static_cast<double>(want[0]), static_cast<double>(want[1]), static_cast<double>(want[2]), static_cast<double>(want[3]));
    return ok;
}

// the components a slot type carries in a float4 (1 for scalars and booleans)
int width_of(V t) { return std::clamp(static_cast<int>(sg::channel_count(t)), 1, 4); }
// a case input (a float4) read as the slot's type, and an output widened to the float4 result
std::string read_as(V t, const std::string& src) { static const char* const masks[] = {"", ".x", ".xy", ".xyz", ""}; return src + masks[width_of(t)]; }
std::string pack(V t, const std::string& var) {
    static const char* const pads[] = {"", ", 0.0, 0.0, 0.0", ", 0.0, 0.0", ", 0.0", ""};
    return width_of(t) == 4 ? var : "float4(" + var + pads[width_of(t)] + ")";
}

// A node function case: function, inputs in input slot order (a, b, c, ...), output slot read, CPU reference.
struct Case {
    std::string function;
    V vector = V::Float;
    std::vector<F4> in;
    std::function<F4(const Inputs&)> reference;
    float tol = 2e-5f;
    int output = -1;  // slot id; -1: the first output
};

// The fragment body that calls the function with the case inputs and returns the chosen output.
std::string call_body(const sg::NodeFunction& f, V vector, int output, V& out_type, std::string& functions) {
    std::string name;
    functions += sg::node_function_text(f, vector, V::Matrix4, name) + "\n";
    auto concrete = [&](V t) { return t == V::DynamicVector ? vector : t; };
    std::vector<const sg::FunctionSlot*> sorted;
    for (const sg::FunctionSlot& s : f.slots) sorted.push_back(&s);
    std::stable_sort(sorted.begin(), sorted.end(), [](const sg::FunctionSlot* x, const sg::FunctionSlot* y) { return x->id < y->id; });
    std::map<int, std::string> source;
    int next = 0;
    for (const sg::FunctionSlot& s : f.slots) if (!s.output) source[s.id] = std::string(1, static_cast<char>('a' + next++));
    std::string body;
    const sg::FunctionSlot* chosen = nullptr;
    for (const sg::FunctionSlot& s : f.slots) if (s.output && (output < 0 ? chosen == nullptr : s.id == output)) chosen = &s;
    for (const sg::FunctionSlot& s : f.slots) if (s.output) body += "    " + sg::type_text(concrete(s.type)) + " o" + std::to_string(s.id) + ";\n";
    std::string call = "    " + name + "(";
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        if (i > 0) call += ", ";
        call += sorted[i]->output ? "o" + std::to_string(sorted[i]->id) : read_as(concrete(sorted[i]->type), source[sorted[i]->id]);
    }
    body += call + ");\n";
    out_type = chosen != nullptr ? concrete(chosen->type) : V::Float;
    if (chosen != nullptr) body += "    result = " + pack(out_type, "o" + std::to_string(chosen->id)) + ";\n";
    return body;
}

// Runs a batch of cases of one function and width per draw.
int run_cases(Gpu& gpu, const std::vector<Case>& cases) {
    int failures = 0;
    std::map<std::pair<std::string, std::string>, std::vector<const Case*>> groups;
    for (const Case& c : cases) {
        const sg::NodeFunction* f = sg::find_node_function(c.function);
        if (f == nullptr) { std::printf("    no node function %s\n", c.function.c_str()); ++failures; continue; }
        groups[{c.function, std::string(sg::value_type_name(c.vector)) + "/" + std::to_string(c.output)}].push_back(&c);
    }
    for (const auto& [key, list] : groups) {
        const sg::NodeFunction* f = sg::find_node_function(key.first);
        std::string functions;
        V out_type = V::Float;
        const std::string body = call_body(*f, list.front()->vector, list.front()->output, out_type, functions);
        std::vector<Inputs> inputs;
        for (const Case* c : list) {
            Inputs in{};
            for (std::size_t k = 0; k < c->in.size() && k < kInputs; ++k) in[k] = c->in[k];
            inputs.push_back(in);
        }
        std::vector<F4> got;
        if (!gpu.run("import shadergraph;\n" + functions, body, inputs, got) || got.size() != list.size()) { std::printf("    %s did not draw\n", key.first.c_str()); ++failures; continue; }
        for (std::size_t i = 0; i < list.size(); ++i) {
            const F4 want = list[i]->reference(inputs[i]);
            if (!expect(got[i], want, width_of(out_type), list[i]->tol, key.first + " (" + key.second + ") case " + std::to_string(i))) ++failures;
        }
    }
    return failures;
}

// ---- CPU references -------------------------------------------------------------------------------

// component-wise helpers over the four components of a case value
F4 each(const F4& a, const std::function<float(float)>& fn) { F4 o{}; std::transform(a.begin(), a.end(), o.begin(), fn); return o; }
F4 each(const F4& a, const F4& b, const std::function<float(float, float)>& fn) { F4 o{}; std::transform(a.begin(), a.end(), b.begin(), o.begin(), fn); return o; }
F4 each(const F4& a, const F4& b, const F4& c, const std::function<float(float, float, float)>& fn) {
    F4 o{};
    std::size_t lane = 0;
    std::generate(o.begin(), o.end(), [&] { const float v = fn(a[lane], b[lane], c[lane]); ++lane; return v; });
    return o;
}
float dotn(const F4& a, const F4& b, int n) { float s = 0; for (int i = 0; i < n; ++i) s += a[static_cast<std::size_t>(i)] * b[static_cast<std::size_t>(i)]; return s; }
F4 scale(const F4& a, float k) { return each(a, [k](float v) { return v * k; }); }
F4 add(const F4& a, const F4& b) { return each(a, b, std::plus<float>()); }
F4 sub(const F4& a, const F4& b) { return each(a, b, std::minus<float>()); }
F4 cross3(const F4& a, const F4& b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0], 0}; }
F4 normalize3(const F4& a) { const float l = std::sqrt(dotn(a, a, 3)); F4 o = scale(a, 1 / l); o[3] = 0; return o; }
float saturate(float x) { return std::clamp(x, 0.0f, 1.0f); }
float frac(float x) { return x - std::floor(x); }

F4 to_hsv(const F4& c) {
    const float mx = std::max({c[0], c[1], c[2]}), mn = std::min({c[0], c[1], c[2]}), d = mx - mn;
    float h = 0;
    if (d > 0) {
        if (mx == c[0]) h = (c[1] - c[2]) / (6 * d);
        else if (mx == c[1]) h = 1.0f / 3 + (c[2] - c[0]) / (6 * d);
        else h = 2.0f / 3 + (c[0] - c[1]) / (6 * d);
        if (h < 0) h += 1;
    }
    return {h, mx == 0 ? 0.0f : d / mx, mx, 0};
}
F4 from_hsv(const F4& hsv) {
    const float h = frac(hsv[0]) * 6, s = hsv[1], v = hsv[2];
    const int i = static_cast<int>(std::floor(h)) % 6;
    const float f = h - std::floor(h), pp = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    switch (i) { case 0: return {v, t, pp, 0}; case 1: return {q, v, pp, 0}; case 2: return {pp, v, t, 0}; case 3: return {pp, q, v, 0}; case 4: return {t, pp, v, 0}; default: return {v, pp, q, 0}; }
}
// IEC 61966-2-1: a linear segment below the knee, a 2.4 power curve above it
float srgb_decode(float c) {
    if (c > 0.04045f) return std::pow((c + 0.055f) * (1.0f / 1.055f), 2.4f);
    return c * (1.0f / 12.92f);
}
float srgb_encode(float c) {
    const bool above_knee = c > 0.0031308f;
    return above_knee ? std::pow(c, 1.0f / 2.4f) * 1.055f - 0.055f : 12.92f * c;
}

// Ottosson's Oklab (2020, https://bottosson.github.io/posts/oklab/): matrices M1 and M2 with a cube root between.
using M3 = std::array<std::array<double, 3>, 3>;
constexpr M3 kOklabM1 = {{{0.4122214708, 0.5363325363, 0.0514459929}, {0.2119034982, 0.6806995451, 0.1073969566}, {0.0883024619, 0.2817188376, 0.6299787005}}};
constexpr M3 kOklabM2 = {{{0.2104542553, 0.7936177850, -0.0040720468}, {1.9779984951, -2.4285922050, 0.4505937099}, {0.0259040371, 0.7827717662, -0.8086757660}}};
constexpr M3 kOklabM2Inverse = {{{1.0, 0.3963377774, 0.2158037573}, {1.0, -0.1055613458, -0.0638541728}, {1.0, -0.0894841775, -1.2914855480}}};
constexpr M3 kOklabM1Inverse = {{{4.0767416621, -3.3077115913, 0.2309699292}, {-1.2684380046, 2.6097574011, -0.3413193965}, {-0.0041960863, -0.7034186147, 1.7076147010}}};
std::array<double, 3> transform3(const M3& m, const std::array<double, 3>& v) {
    std::array<double, 3> o{};
    for (std::size_t row = 0; row < 3; ++row) for (std::size_t col = 0; col < 3; ++col) o[row] += m[row][col] * v[col];
    return o;
}
F4 as_f4(const std::array<double, 3>& v) { return {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), 0}; }
std::array<double, 3> as_d3(const F4& v) { return {static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2])}; }
F4 oklab(const F4& c) {
    std::array<double, 3> lms = transform3(kOklabM1, as_d3(c));
    for (double& x : lms) x = std::cbrt(x);
    return as_f4(transform3(kOklabM2, lms));
}
F4 from_oklab(const F4& c) {
    std::array<double, 3> lms = transform3(kOklabM2Inverse, as_d3(c));
    for (double& x : lms) x = x * x * x;
    return as_f4(transform3(kOklabM1Inverse, lms));
}

// Compute both white points in XYZ and adapt in Bradford coordinates.
F4 white_balance(const F4& c, float temperature, float tint) {
    const double cat[3][3] = {{0.8951, 0.2664, -0.1614}, {-0.7502, 1.7135, 0.0367}, {0.0389, -0.0685, 1.0296}};
    const double xyz[3][3] = {{506752.0 / 1228815, 87881.0 / 245763, 12673.0 / 70218},
                              {87098.0 / 409605, 175762.0 / 245763, 12673.0 / 175545},
                              {7918.0 / 409605, 87881.0 / 737289, 1001167.0 / 1053270}};
    double m[3][3], inv[3][3];
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) { m[i][j] = 0; for (int k = 0; k < 3; ++k) m[i][j] += cat[i][k] * xyz[k][j]; }
    const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        const int a = (j + 1) % 3, b = (j + 2) % 3, cc = (i + 1) % 3, d = (i + 2) % 3;
        inv[i][j] = (m[a][cc] * m[b][d] - m[a][d] * m[b][cc]) / det;
    }
    auto lms_of = [&](double x, double y) { const double v[3] = {x / y, 1.0, (1 - x - y) / y}; std::array<double, 3> o{}; for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) o[static_cast<std::size_t>(i)] += cat[i][k] * v[k]; return o; };
    const double t = std::clamp(static_cast<double>(temperature) / 100.0, -1.0, 1.0);
    const double u = std::clamp(static_cast<double>(tint) / 100.0, -1.0, 1.0);
    const double dx = 0.3457 - 0.3127, dy = 0.3585 - 0.3290;
    const auto d65 = lms_of(0.3127, 0.3290), w = lms_of(0.3127 + t * dx + u * dy, 0.3290 + t * dy - u * dx);
    double lms[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) lms[i] += m[i][k] * static_cast<double>(c[static_cast<std::size_t>(k)]);
    for (int i = 0; i < 3; ++i) lms[i] *= w[static_cast<std::size_t>(i)] / d65[static_cast<std::size_t>(i)];
    F4 o{};
    for (int i = 0; i < 3; ++i) { double s = 0; for (int k = 0; k < 3; ++k) s += inv[i][k] * lms[k]; o[static_cast<std::size_t>(i)] = static_cast<float>(s); }
    return o;
}

// Scalar reference for the grid words and their high 24 bits (manual 21, "Noise hashes").
using Words = std::array<std::uint32_t, 3>;
std::uint32_t grid_coordinate(float x) {
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(std::clamp(x, -2147483648.0f, 2147483520.0f)));
}
Words grid_words(float x, float y, bool fast = false, float z = 0) {
    std::uint32_t h = (grid_coordinate(x) * 2654435761u) ^ (grid_coordinate(y) * 668265263u + 374761393u);
    h += grid_coordinate(z) * 3266489917u;
    if (!fast) h ^= h >> 15;
    return {h * (fast ? 668265263u : 2246822519u), h * 3266489917u, h * 2654435761u};
}
float unit(std::uint32_t word) { return static_cast<float>(word / 256u) / 16777216.0f; }

// ---- graph helpers ---------------------------------------------------------------------------------

struct G {
    sg::Graph g = sg::new_graph("node-test", sg::TargetMaterial::Unlit);
    std::string node(std::string_view kind, json::Value s = json::Value(json::Object{})) { std::string id, error; JAGE_CHECK(sg::add_node(g, kind, 0, 0, s, id, error)); if (!error.empty()) std::printf("    %s: %s\n", std::string(kind).c_str(), error.c_str()); return id; }
    void link(const std::string& a, int ap, const std::string& b, int bp) { std::string error; JAGE_CHECK(sg::connect(g, a, ap, b, bp, error)); if (!error.empty()) std::printf("    connect: %s\n", error.c_str()); }
    void set(const std::string& n, int port, json::Value v) { std::string error; JAGE_CHECK(sg::set_input(g, n, port, v, error)); if (!error.empty()) std::printf("    set: %s\n", error.c_str()); }
    std::string block(std::string_view d) { for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == d) return b; std::string id, error; JAGE_CHECK(sg::add_block(g, d, id, error)); return id; }
    void out(const std::string& n, int port) { link(n, port, block("SurfaceDescription.BaseColor"), 0); }
    // a constant: Vector1 to Vector4 by the value count
    std::string constant(std::initializer_list<float> v) {
        static const char* kinds[] = {"Vector1", "Vector2", "Vector3", "Vector4"};
        const std::string n = node(kinds[v.size() - 1]);
        int port = 1;
        for (const float x : v) set(n, port++, json::Value(static_cast<double>(x)));
        return n;
    }
};
json::Value setting(std::string_view key, json::Value v) { json::Value o = json::Value(json::Object{}); o.set(std::string(key), std::move(v)); return o; }
json::Value arr(std::initializer_list<float> v) { json::Array a; for (const float x : v) a.emplace_back(static_cast<double>(x)); return json::Value(std::move(a)); }

// Generates the graph and draws its surface description: BaseColor and Alpha of one pixel.
bool eval_graph(Gpu& gpu, const sg::Graph& g, F4& out, const sg::GenerateOptions& options = {}, std::vector<std::string>* issues = nullptr) {
    const sg::GeneratedShader gen = sg::generate(g, options);
    for (const std::string& e : gen.errors) std::printf("    generate: %s\n", e.c_str());
    for (const std::string& u : gen.unsupported) std::printf("    unsupported: %s\n", u.c_str());
    if (issues != nullptr) *issues = gen.issues;
    if (!gen.ok) return false;
    std::vector<F4> got;
    const std::string body = "    SGInputs inputs = {};\n    SGSurface surface = graph_surface(inputs);\n    result = float4(surface.base_color, surface.alpha);";
    if (!gpu.run(gen.source, body, {Inputs{}}, got) || got.empty()) return false;
    out = got[0];
    return true;
}

}  // namespace

// ---- every node function against its reference -------------------------------------------------------

JAGE_TEST(shadergraphnodes, node_functions_match_their_documented_behaviour) {
    JAGE_CHECK(sg::node_functions().size() == 160);
    for (const sg::NodeFunction& f : sg::node_functions()) {
        JAGE_CHECK(f.name.starts_with("sg_"));
        JAGE_CHECK(sg::find_node_function(f.name) == &f);
    }
    // every function kind names functions of the table
    for (const sg::NodeKind& k : sg::node_kinds()) for (const std::string_view fn : k.functions) if (sg::find_node_function(fn) == nullptr) { std::printf("    %.*s names %.*s\n", static_cast<int>(k.name.size()), k.name.data(), static_cast<int>(fn.size()), fn.data()); JAGE_CHECK(false); }
    Gpu gpu;
    if (!jage::test::require_graphics_device(gpu.ok(), "shadergraph GPU node evaluation")) return;
    const F4 v4 = {-1.5f, 0.25f, 2.0f, 0.75f}, w4 = {0.5f, -2.0f, 3.0f, 1.25f}, pos = {0.5f, 2.0f, 10.0f, 100.0f};
    std::vector<Case> cases;
    auto unary = [&](const std::string& fn, std::initializer_list<F4> ins, std::function<float(float)> ref, float tol = 2e-5f) {
        for (const F4& in : ins) cases.push_back({fn, V::Vector4, {in}, [ref](const Inputs& x) { return each(x[0], ref); }, tol});
    };
    auto binary = [&](const std::string& fn, std::initializer_list<std::pair<F4, F4>> ins, std::function<float(float, float)> ref, float tol = 2e-5f) {
        for (const auto& [a, b] : ins) cases.push_back({fn, V::Vector4, {a, b}, [ref](const Inputs& x) { return each(x[0], x[1], ref); }, tol});
    };
    // Math: advanced, basic, interpolation, range, round, trigonometry
    unary("sg_absolute", {v4}, [](float x) { return std::fabs(x); });
    unary("sg_exponential", {v4}, [](float x) { return std::exp(x); }, 1e-5f);
    unary("sg_exponential2", {v4}, [](float x) { return std::exp2(x); }, 1e-5f);
    unary("sg_log", {pos}, [](float x) { return std::log(x); }, 1e-5f);
    unary("sg_log2", {pos}, [](float x) { return std::log2(x); }, 1e-5f);
    unary("sg_log10", {pos}, [](float x) { return std::log10(x); }, 1e-5f);
    unary("sg_negate", {v4}, [](float x) { return -x; });
    unary("sg_reciprocal", {pos, w4}, [](float x) { return 1 / x; });
    unary("sg_reciprocal_fast", {pos, w4}, [](float x) { return 1 / x; }, 1e-4f);
    unary("sg_reciprocal_square_root", {pos}, [](float x) { return 1 / std::sqrt(x); }, 1e-4f);
    unary("sg_square_root", {pos}, [](float x) { return std::sqrt(x); });
    unary("sg_fraction", {v4, {1.25f, -1.25f, 3.0f, -0.5f}}, frac);
    unary("sg_one_minus", {v4}, [](float x) { return 1 - x; });
    unary("sg_saturate", {v4}, saturate);
    unary("sg_ceiling", {v4, {-0.4f, 2.6f, 0.0f, -2.2f}}, [](float x) { return std::ceil(x); });
    unary("sg_floor", {v4, {-0.4f, 2.6f, 0.0f, -2.2f}}, [](float x) { return std::floor(x); });
    unary("sg_round", {{-1.6f, -0.4f, 0.4f, 2.6f}}, [](float x) { return std::round(x); });
    unary("sg_sign", {{-1.6f, 0.0f, 0.4f, -0.0f}}, [](float x) { return x > 0 ? 1.0f : x < 0 ? -1.0f : 0.0f; });
    cases.push_back({"sg_sign", V::Float, {{-0.25f}}, [](const Inputs&) { return F4{-1}; }});
    unary("sg_truncate", {{-1.6f, -0.4f, 0.4f, 2.6f}}, [](float x) { return std::trunc(x); });
    // Vulkan allows atan 4096 ULP and asin and acos what their atan2 formula gives (spirvenv, precision table): 4.9e-4 at pi/2
    const float inverse_trig = gpu.backend() == r::Backend::Vulkan ? 5e-4f : 1e-4f;
    unary("sg_arccosine", {{0.5f, -0.25f, 1.0f, 0.0f}}, [](float x) { return std::acos(x); }, inverse_trig);
    unary("sg_arcsine", {{0.5f, -0.25f, 1.0f, 0.0f}}, [](float x) { return std::asin(x); }, inverse_trig);
    unary("sg_arctangent", {v4}, [](float x) { return std::atan(x); }, inverse_trig);
    unary("sg_cosine", {v4}, [](float x) { return std::cos(x); }, 1e-4f);
    unary("sg_sine", {v4}, [](float x) { return std::sin(x); }, 1e-4f);
    unary("sg_tangent", {{0.25f, -0.5f, 1.0f, 0.0f}}, [](float x) { return std::tan(x); }, 1e-4f);
    unary("sg_degrees_to_radians", {{90.0f, -45.0f, 180.0f, 1.0f}}, [](float x) { return x * kPi / 180; }, 1e-5f);
    unary("sg_radians_to_degrees", {{1.0f, -0.5f, kPi, 0.0f}}, [](float x) { return x * 180 / kPi; }, 1e-5f);
    unary("sg_hyperbolic_cosine", {v4}, [](float x) { return std::cosh(x); }, 1e-4f);
    unary("sg_hyperbolic_sine", {v4}, [](float x) { return std::sinh(x); }, 1e-4f);
    unary("sg_hyperbolic_tangent", {v4}, [](float x) { return std::tanh(x); }, 1e-4f);
    unary("sg_preview", {v4}, [](float x) { return x; });
    // waves: a sawtooth and a triangle through 0 at the integers' halves, a square of +-1
    unary("sg_sawtooth_wave", {{0.25f, 0.75f, -0.3f, 1.6f}}, [](float x) { return 2 * (x - std::floor(0.5f + x)); });
    unary("sg_square_wave", {{0.25f, 0.75f, 1.2f, 1.9f}}, [](float x) { return 1 - 2 * std::round(frac(x)); });
    unary("sg_triangle_wave", {{0.25f, 0.75f, -0.3f, 1.6f}}, [](float x) { return 2 * std::fabs(2 * (x - std::floor(0.5f + x))) - 1; });
    binary("sg_add", {{v4, w4}}, [](float a, float b) { return a + b; });
    binary("sg_subtract", {{v4, w4}}, [](float a, float b) { return a - b; });
    binary("sg_divide", {{v4, w4}}, [](float a, float b) { return a / b; });
    binary("sg_power", {{pos, w4}}, [](float a, float b) { return std::pow(a, b); }, 1e-4f);
    binary("sg_modulo", {{{5.5f, -5.5f, 7.0f, 0.25f}, {2.0f, 2.0f, 3.5f, 0.1f}}}, [](float a, float b) { return std::fmod(a, b); }, 1e-5f);
    const float below = std::nextafter(7.0f, 0.0f), above = std::nextafter(7.0f, 8.0f);
    cases.push_back({"sg_modulo", V::Vector3, {{-below, -7, -above}, {-3.5f, -3.5f, -3.5f}},
                     [below, above](const Inputs&) { return F4{3.5f - below, 0, 7.0f - above}; }, 1e-5f});
    binary("sg_maximum", {{v4, w4}}, [](float a, float b) { return std::max(a, b); });
    binary("sg_minimum", {{v4, w4}}, [](float a, float b) { return std::min(a, b); });
    binary("sg_arctangent2", {{v4, w4}}, [](float a, float b) { return std::atan2(a, b); }, 1e-4f);
    binary("sg_step", {{{0.5f, 0.5f, -1.0f, 2.0f}, {0.4f, 0.5f, -0.5f, 3.0f}}}, [](float e, float x) { return x >= e ? 1.0f : 0.0f; });
    cases.push_back({"sg_posterize", V::Vector4, {{0.33f, 0.66f, 0.99f, -0.4f}, {4, 4, 3, 2}}, [](const Inputs& x) { return each(x[0], x[1], [](float i, float s) { return std::floor(i * s) / s; }); }});
    cases.push_back({"sg_inverse_lerp", V::Vector4, {{0, 1, 2, 3}, {4, 5, 6, 7}, {1, 3, 4, 9}}, [](const Inputs& x) { return each(x[0], x[1], x[2], [](float a, float b, float t) { return (t - a) / (b - a); }); }});
    cases.push_back({"sg_lerp", V::Vector4, {{0, 1, 2, 3}, {4, 5, 6, 7}, {0.25f, 0.5f, -1, 2}}, [](const Inputs& x) { return each(x[0], x[1], x[2], [](float a, float b, float t) { return std::lerp(a, b, t); }); }});
    cases.push_back({"sg_smoothstep", V::Vector4, {{0, 0, 1, 0}, {1, 2, 3, 1}, {-0.5f, 0.5f, 2.5f, 0.3f}}, [](const Inputs& x) { return each(x[0], x[1], x[2], [](float e0, float e1, float v) { const float t = saturate((v - e0) / (e1 - e0)); return t * t * (3 - 2 * t); }); }});
    cases.push_back({"sg_clamp", V::Vector4, {v4, {-1, 0.5f, 0, 0}, {1, 1, 1.5f, 0.5f}}, [](const Inputs& x) { return each(x[0], x[1], x[2], [](float v, float lo, float hi) { return std::min(std::max(v, lo), hi); }); }});
    cases.push_back({"sg_remap", V::Vector4, {{0.5f, -1, 1, 0}, {-1, 1, 0, 0}, {0, 10, 0, 0}}, [](const Inputs& x) { return each(x[0], [&](float v) { return x[2][0] + (v - x[1][0]) * (x[2][1] - x[2][0]) / (x[1][1] - x[1][0]); }); }});
    cases.push_back({"sg_random_range", V::Float, {{0, 0}, {0.25f}, {0.75f}}, [](const Inputs&) { return F4{0.25f + 0.5f * unit(grid_words(0, 0)[0])}; }});
    cases.push_back({"sg_random_range", V::Float, {{12.5f, -3, 0, 0}, {0.4f, 0, 0, 0}, {0.4f, 0, 0, 0}}, [](const Inputs&) { return F4{0.4f, 0, 0, 0}; }});
    // Noise Sine Wave: with Min = Max the noise is that value
    for (const char* fn : {"sg_noise_sine_wave_v0", "sg_noise_sine_wave_v1"})
        cases.push_back({fn, V::Vector3, {{0.5f, -1, 2, 0}, {0.3f, 0.3f, 0, 0}}, [](const Inputs& x) { return each(x[0], [](float v) { return std::sin(v) + 0.3f; }); }, 1e-4f});
    for (bool fast : {false, true}) {
        cases.push_back({fast ? "sg_noise_sine_wave_v0" : "sg_noise_sine_wave_v1", V::Float, {{-0.25f}, {0, 1}}, [fast](const Inputs&) {
            return F4{std::sin(-0.25f) + 0.25f * unit(grid_words(-1, 0, fast)[0]) + 0.75f * unit(grid_words(0, 0, fast)[0])};
        }, 1e-5f});
    }
    // Math: matrix and vector
    cases.push_back({"sg_length", V::Vector3, {{1, 2, 2, 0}}, [](const Inputs&) { return F4{3, 0, 0, 0}; }});
    cases.push_back({"sg_normalize", V::Vector3, {{3, 0, -4, 0}}, [](const Inputs&) { return F4{0.6f, 0, -0.8f, 0}; }});
    cases.push_back({"sg_distance", V::Vector2, {{1, 1, 0, 0}, {4, 5, 0, 0}}, [](const Inputs&) { return F4{5, 0, 0, 0}; }});
    cases.push_back({"sg_dot_product", V::Vector4, {v4, w4}, [](const Inputs& x) { return F4{dotn(x[0], x[1], 4), 0, 0, 0}; }});
    cases.push_back({"sg_cross_product", V::Vector3, {{1, 2, 3, 0}, {-2, 0.5f, 4, 0}}, [](const Inputs& x) { return cross3(x[0], x[1]); }});
    cases.push_back({"sg_projection", V::Vector3, {{1, 2, 3, 0}, {0, 2, 0, 0}}, [](const Inputs&) { return F4{0, 2, 0, 0}; }});
    cases.push_back({"sg_rejection", V::Vector3, {{1, 2, 3, 0}, {0, 2, 0, 0}}, [](const Inputs&) { return F4{1, 0, 3, 0}; }});
    cases.push_back({"sg_reflection", V::Vector3, {{1, -1, 0, 0}, {0, 1, 0, 0}}, [](const Inputs&) { return F4{1, 1, 0, 0}; }});
    // Fresnel: (1 - N.V)^Power with N normalised, here N.V = 0.8
    cases.push_back({"sg_fresnel_effect", V::Float, {{0, 0, 2, 0}, {0, 0.6f, 0.8f, 0}, {2, 0, 0, 0}}, [](const Inputs&) { return F4{0.04f, 0, 0, 0}; }, 1e-4f});
    // Rotate About Axis: a quarter turn about +z takes +x to +y; any angle: Rodrigues' formula
    cases.push_back({"sg_rotate_about_axis_degrees", V::Float, {{1, 0, 0, 0}, {0, 0, 2, 0}, {90, 0, 0, 0}}, [](const Inputs&) { return F4{0, 1, 0, 0}; }, 1e-5f});
    cases.push_back({"sg_rotate_about_axis_radians", V::Float, {{0.5f, -1, 2, 0}, {1, 1, 0, 0}, {0.7f, 0, 0, 0}}, [](const Inputs& x) {
        const F4 k = normalize3(x[1]), v = x[0];
        const float c = std::cos(0.7f), s = std::sin(0.7f);
        return add(add(scale(v, c), scale(cross3(k, v), s)), scale(k, dotn(k, v, 3) * (1 - c)));
    }, 1e-4f});
    // Sphere Mask: distance 0.1 against radius 0.05 with hardness 0.5
    cases.push_back({"sg_sphere_mask", V::Vector3, {{0.5f, 0.6f, 0.5f, 0}, {0.5f, 0.5f, 0.5f, 0}, {0.05f, 0, 0, 0}, {0.5f, 0, 0, 0}}, [](const Inputs&) { return F4{0.9f, 0, 0, 0}; }, 1e-4f});
    cases.push_back({"sg_matrix_determinant", V::Float, {}, [](const Inputs&) { return F4{}; }});  // replaced below by the matrix cases
    cases.pop_back();
    // Artistic: adjustment
    const F4 colour = {0.8f, 0.3f, 0.1f, 0}, grey = {0.4f, 0.4f, 0.4f, 0};
    cases.push_back({"sg_contrast", V::Float, {colour, {1.5f, 0, 0, 0}}, [](const Inputs& x) { const float m = srgb_decode(0.5f); return each(x[0], [&](float c) { return (c - m) * 1.5f + m; }); }, 1e-5f});
    cases.push_back({"sg_saturation", V::Float, {colour, {0.25f, 0, 0, 0}}, [](const Inputs& x) {
        const float y = (87098.0f / 409605) * x[0][0] + (175762.0f / 245763) * x[0][1] + (12673.0f / 175545) * x[0][2];
        return each(x[0], [&](float c) { return y + 0.25f * (c - y); });
    }, 1e-5f});
    for (const auto& [fn, offset, shift] : {std::tuple{"sg_hue_degrees", 90.0f, 0.25f}, std::tuple{"sg_hue_degrees", -300.0f, 1.0f / 6.0f}, std::tuple{"sg_hue_normalized", 0.5f, 0.5f}}) {
        cases.push_back({fn, V::Float, {colour, {offset, 0, 0, 0}}, [s = shift](const Inputs& x) {
            F4 hsv = to_hsv(x[0]);
            hsv[0] = frac(hsv[0] + s);
            return from_hsv(hsv);
        }, 2e-4f});
    }
    cases.push_back({"sg_hue_degrees", V::Float, {grey, {45, 0, 0, 0}}, [](const Inputs& x) { return x[0]; }, 1e-5f});
    cases.push_back({"sg_replace_color", V::Float, {colour, {0.8f, 0.3f, 0.2f, 0}, {0, 1, 0, 0}, {0.05f, 0, 0, 0}, {0.1f, 0, 0, 0}}, [](const Inputs& x) {
        const float e = std::sqrt(std::pow(x[0][0] - 0.8f, 2.0f) + std::pow(x[0][1] - 0.3f, 2.0f) + std::pow(x[0][2] - 0.2f, 2.0f));
        const float k = saturate((e - 0.05f) / 0.1f);
        return F4{std::lerp(0.0f, x[0][0], k), std::lerp(1.0f, x[0][1], k), std::lerp(0.0f, x[0][2], k), 0};
    }, 1e-5f});
    for (const auto& [temp, tint] : {std::pair{20.0f, -10.0f}, std::pair{100.0f, 0.0f}, std::pair{-100.0f, 100.0f}})
        cases.push_back({"sg_white_balance", V::Float, {colour, {temp}, {tint}}, [](const Inputs& x) { return white_balance(x[0], x[1][0], x[2][0]); }, 1e-5f});
    cases.push_back({"sg_white_balance", V::Float, {colour, {0}, {0}}, [](const Inputs& x) { return x[0]; }, 1e-6f});
    // Artistic: blend (each mode's result mixed over Base by Opacity)
    {
        const F4 base = {0.2f, 0.6f, 0.9f, 0}, over = {0.7f, 0.3f, 0.5f, 0};
        using B2 = std::function<float(float, float)>;
        const std::vector<std::pair<const char*, B2>> modes = {
            {"sg_blend_burn", [](float b, float l) { return 1 - (1 - l) / b; }}, {"sg_blend_darken", [](float b, float l) { return std::min(b, l); }},
            {"sg_blend_difference", [](float b, float l) { return std::fabs(l - b); }}, {"sg_blend_dodge", [](float b, float l) { return b / (1 - l); }},
            {"sg_blend_divide", [](float b, float l) { return b / l; }}, {"sg_blend_exclusion", [](float b, float l) { return l + b - 2 * l * b; }},
            {"sg_blend_hard_light", [](float b, float l) { return l <= 0.5f ? 2 * b * l : 1 - 2 * (1 - b) * (1 - l); }}, {"sg_blend_hard_mix", [](float b, float l) { return b + l >= 1 ? 1.0f : 0.0f; }},
            {"sg_blend_lighten", [](float b, float l) { return std::max(b, l); }}, {"sg_blend_linear_burn", [](float b, float l) { return b + l - 1; }},
            {"sg_blend_linear_dodge", [](float b, float l) { return b + l; }}, {"sg_blend_linear_light", [](float b, float l) { return l < 0.5f ? std::max(b + 2 * l - 1, 0.0f) : std::min(b + 2 * (l - 0.5f), 1.0f); }},
            {"sg_blend_linear_light_add_sub", [](float b, float l) { return l + 2 * b - 1; }}, {"sg_blend_multiply", [](float b, float l) { return b * l; }},
            {"sg_blend_negation", [](float b, float l) { return 1 - std::fabs(1 - l - b); }}, {"sg_blend_screen", [](float b, float l) { return 1 - (1 - l) * (1 - b); }},
            {"sg_blend_overlay", [](float b, float l) { return b <= 0.5f ? 2 * b * l : 1 - 2 * (1 - b) * (1 - l); }},
            {"sg_blend_pin_light", [](float b, float l) { return l >= 0.5f ? std::max(2 * (b - 0.5f), l) : std::min(2 * b, l); }},
            {"sg_blend_soft_light", [](float b, float l) { return l < 0.5f ? 2 * b * l + b * b * (1 - 2 * l) : std::sqrt(b) * (2 * l - 1) + 2 * b * (1 - l); }},
            {"sg_blend_vivid_light", [](float b, float l) { const float c = b; return c >= 0.5f ? l / (2 * (1 - c)) : 1 - (1 - l) / (2 * c); }},
            {"sg_blend_subtract", [](float b, float l) { return b - l; }}, {"sg_blend_overwrite", [](float, float l) { return l; }}};
        for (const auto& [fn, mode] : modes)
            cases.push_back({fn, V::Vector3, {base, over, {0.75f, 0, 0, 0}}, [m = mode](const Inputs& x) { return each(x[0], x[1], [&](float b, float l) { return std::lerp(b, m(b, l), 0.75f); }); }, 1e-5f});
    }
    // Dither: sg_screen_params is (1, 1) outside a draw, so (2.5, 3.5) is pixel (2, 3), matrix entry 11 = 10/17.
    cases.push_back({"sg_dither", V::Vector2, {{0.5f, 0.25f, 0, 0}, {2.5f, 3.5f, 0, 0}}, [](const Inputs& x) { return F4{x[0][0] - 10.0f / 17, x[0][1] - 10.0f / 17, 0, 0}; }});
    cases.push_back({"sg_color_mask", V::Float, {colour, {0.8f, 0.3f, 0.3f, 0}, {0.1f, 0, 0, 0}, {0.25f, 0, 0, 0}}, [](const Inputs&) { return F4{saturate(1 - (0.2f - 0.1f) / 0.25f), 0, 0, 0}; }, 1e-5f});
    cases.push_back({"sg_normal_blend", V::Float, {{0.2f, -0.1f, 0.9f, 0}, {-0.3f, 0.4f, 0.8f, 0}}, [](const Inputs&) { return normalize3({-0.1f, 0.3f, 0.72f, 0}); }, 1e-5f});
    // reoriented (Barre-Brisebois and Hill 2012): a flat base keeps the detail normal
    cases.push_back({"sg_normal_blend_reoriented", V::Float, {{0, 0, 1, 0}, {-0.3f, 0.4f, 0.866f, 0}}, [](const Inputs& x) { return x[1]; }, 1e-5f});
    cases.push_back({"sg_normal_blend_reoriented", V::Float, {{0.3f, 0, 0.954f, 0}, {0, 0, 1, 0}}, [](const Inputs& x) { return x[0]; }, 1e-4f});
    cases.push_back({"sg_normal_reconstruct_z", V::Float, {{0.6f, 0, 0, 0}}, [](const Inputs&) { return F4{0.6f, 0, 0.8f, 0}; }, 1e-5f});
    cases.push_back({"sg_normal_reconstruct_z", V::Float, {{1.2f, 0, 0, 0}}, [](const Inputs&) { return F4{1, 0, 0, 0}; }, 1e-5f});
    cases.push_back({"sg_normal_strength", V::Float, {{0.2f, -0.4f, 0.8f, 0}, {0.5f, 0, 0, 0}}, [](const Inputs&) { return F4{0.1f, -0.2f, 0.9f, 0}; }, 1e-5f});
    cases.push_back({"sg_normal_strength", V::Float, {{0.2f, -0.4f, 0.8f, 0}, {2, 0, 0, 0}}, [](const Inputs&) { return F4{0.4f, -0.8f, 0.8f, 0}; }, 1e-5f});
    cases.push_back({"sg_normal_unpack_tangent", V::Float, {{0.75f, 0.5f, 1, 0.25f}}, [](const Inputs&) { return F4{0.5f, 0, 1, 0}; }, 1e-5f});
    cases.push_back({"sg_normal_unpack_object", V::Float, {{0.25f, 1, 0.5f, 1}}, [](const Inputs&) { return F4{-0.5f, 1, 0, 0}; }, 1e-5f});
    // colour space conversion
    const F4 rgb = {0.8f, 0.03f, 0.4f, 0};
    auto decode = [](const F4& c) { return each(c, srgb_decode); };
    auto encode = [](const F4& c) { return each(c, srgb_encode); };
    cases.push_back({"sg_colorspace_rgb_to_rgb", V::Float, {rgb}, [](const Inputs& x) { return x[0]; }});
    cases.push_back({"sg_colorspace_linear_to_linear", V::Float, {rgb}, [](const Inputs& x) { return x[0]; }});
    cases.push_back({"sg_colorspace_hsv_to_hsv", V::Float, {rgb}, [](const Inputs& x) { return x[0]; }});
    cases.push_back({"sg_colorspace_rgb_to_linear", V::Float, {rgb}, [decode](const Inputs& x) { return decode(x[0]); }, 1e-5f});
    cases.push_back({"sg_colorspace_linear_to_rgb", V::Float, {rgb}, [encode](const Inputs& x) { return encode(x[0]); }, 1e-5f});
    cases.push_back({"sg_colorspace_rgb_to_hsv", V::Float, {rgb}, [](const Inputs& x) { return to_hsv(x[0]); }, 1e-5f});
    cases.push_back({"sg_colorspace_linear_to_hsv", V::Float, {rgb}, [encode](const Inputs& x) { return to_hsv(encode(x[0])); }, 1e-5f});
    cases.push_back({"sg_colorspace_hsv_to_rgb", V::Float, {{0.9f, 0.5f, 0.7f, 0}}, [](const Inputs& x) { return from_hsv(x[0]); }, 1e-5f});
    cases.push_back({"sg_colorspace_hsv_to_linear", V::Float, {{0.9f, 0.5f, 0.7f, 0}}, [decode](const Inputs& x) { return decode(from_hsv(x[0])); }, 1e-5f});
    // Channel: Combine's three outputs
    for (const int out : {4, 5, 6}) cases.push_back({"sg_combine", V::Float, {{0.1f, 0, 0, 0}, {0.2f, 0, 0, 0}, {0.3f, 0, 0, 0}, {0.4f, 0, 0, 0}}, [out](const Inputs&) { return out == 4 ? F4{0.1f, 0.2f, 0.3f, 0.4f} : out == 5 ? F4{0.1f, 0.2f, 0.3f, 0} : F4{0.1f, 0.2f, 0, 0}; }, 2e-5f, out});
    // Integrated CIE 1931 chromaticities at 1000, 160, 150 and 30 mired before clipping.
    auto lamp = [](double x, double y) {
        const double z = 1 - x - y;
        const double r = (12831.0 * x - 1974.0 * z) / 3959 - 329.0 * y / 214;
        const double g = (-851781.0 * x + 1648619.0 * y + 36519.0 * z) / 878810;
        const double b = (705.0 * x - 2585.0 * y) / 12673 + 705.0 * z / 667;
        const double peak = std::max({r, g, b});
        return as_f4({std::max(r, 0.0) / peak, std::max(g, 0.0) / peak, std::max(b, 0.0) / peak});
    };
    const auto cold = lamp(0.652752967919, 0.344459642273), hot = lamp(0.248897649391, 0.247134190895);
    const auto mid = scale(add(lamp(0.317608974937, 0.327557121204), lamp(0.311003369422, 0.321152967897)), 0.5f);
    for (const auto& [t, value] : {std::pair{0.0f, F4{}}, {512.0f, scale(cold, 0.512f)}, {1000.0f, cold}, {1e6f / 155, mid}, {40000.0f, hot}})
        cases.push_back({"sg_blackbody", V::Float, {{t}}, [expected = value](const Inputs&) { return expected; }, 1e-5f});
    cases.push_back({"sg_eye_index", V::Float, {}, [](const Inputs&) { return F4{0, 0, 0, 0}; }});
    // Utility: logic (Boolean slots are floats, 1 true)
    for (const auto& [fn, ref] : std::vector<std::pair<const char*, std::function<bool(float, float)>>>{
             {"sg_comparison_equal", [](float a, float b) { return a == b; }}, {"sg_comparison_not_equal", [](float a, float b) { return a != b; }},
             {"sg_comparison_less", [](float a, float b) { return a < b; }}, {"sg_comparison_less_or_equal", [](float a, float b) { return a <= b; }},
             {"sg_comparison_greater", [](float a, float b) { return a > b; }}, {"sg_comparison_greater_or_equal", [](float a, float b) { return a >= b; }}})
        for (const auto& [a, b] : {std::pair{1.0f, 2.0f}, std::pair{2.0f, 2.0f}, std::pair{3.0f, 2.0f}})
            cases.push_back({fn, V::Float, {{a, 0, 0, 0}, {b, 0, 0, 0}}, [cmp = ref, x = a, y = b](const Inputs&) { return F4{cmp(x, y) ? 1.0f : 0.0f, 0, 0, 0}; }});
    for (const auto& [fn, ref] : std::vector<std::pair<const char*, std::function<bool(bool, bool)>>>{
             {"sg_and", [](bool a, bool b) { return a && b; }}, {"sg_or", [](bool a, bool b) { return a || b; }}, {"sg_nand", [](bool a, bool b) { return !(a && b); }}})
        for (const auto& [a, b] : {std::pair{0.0f, 0.0f}, std::pair{1.0f, 0.0f}, std::pair{1.0f, 1.0f}})
            cases.push_back({fn, V::Float, {{a, 0, 0, 0}, {b, 0, 0, 0}}, [cmp = ref, x = a, y = b](const Inputs&) { return F4{cmp(x != 0, y != 0) ? 1.0f : 0.0f, 0, 0, 0}; }});
    for (const float a : {0.0f, 1.0f}) cases.push_back({"sg_not", V::Float, {{a, 0, 0, 0}}, [a](const Inputs&) { return F4{a != 0 ? 0.0f : 1.0f, 0, 0, 0}; }});
    cases.push_back({"sg_all", V::Vector3, {{1, 2, 0, 0}}, [](const Inputs&) { return F4{0, 0, 0, 0}; }});
    cases.push_back({"sg_all", V::Vector3, {{1, 2, -3, 0}}, [](const Inputs&) { return F4{1, 0, 0, 0}; }});
    cases.push_back({"sg_any", V::Vector3, {{0, 0, 0, 1}}, [](const Inputs&) { return F4{0, 0, 0, 0}; }});
    cases.push_back({"sg_any", V::Vector3, {{0, 0.5f, 0, 0}}, [](const Inputs&) { return F4{1, 0, 0, 0}; }});
    cases.push_back({"sg_branch", V::Vector3, {{1, 0, 0, 0}, {1, 2, 3, 0}, {4, 5, 6, 0}}, [](const Inputs&) { return F4{1, 2, 3, 0}; }});
    cases.push_back({"sg_branch", V::Vector3, {{0, 0, 0, 0}, {1, 2, 3, 0}, {4, 5, 6, 0}}, [](const Inputs&) { return F4{4, 5, 6, 0}; }});
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    for (const float v : {1.0f, inf, -inf, nan}) {
        cases.push_back({"sg_is_infinite", V::Float, {{v, 0, 0, 0}}, [v](const Inputs&) { return F4{std::isinf(v) ? 1.0f : 0.0f, 0, 0, 0}; }});
        cases.push_back({"sg_is_nan", V::Float, {{v, 0, 0, 0}}, [v](const Inputs&) { return F4{std::isnan(v) ? 1.0f : 0.0f, 0, 0, 0}; }});
    }
    // UV
    const F4 uvp = {0.8f, 0.3f, 0, 0}, centre = {0.5f, 0.5f, 0, 0};
    cases.push_back({"sg_tiling_and_offset", V::Float, {uvp, {2, 3, 0, 0}, {0.1f, -0.2f, 0, 0}}, [](const Inputs&) { return F4{1.7f, 0.7f, 0, 0}; }, 1e-5f});
    cases.push_back({"sg_polar_coordinates", V::Float, {uvp, centre, {1.5f, 0, 0, 0}, {2, 0, 0, 0}}, [](const Inputs&) {
        const float dx = 0.3f, dy = -0.2f;
        return F4{std::sqrt(dx * dx + dy * dy) * 2 * 1.5f, std::atan2(dx, dy) / kPi, 0, 0};
    }, 1e-4f});
    cases.push_back({"sg_radial_shear", V::Float, {uvp, centre, {10, 5, 0, 0}, {0.01f, 0.02f, 0, 0}}, [](const Inputs&) {
        const float dx = 0.3f, dy = -0.2f, r2 = dx * dx + dy * dy;
        return F4{0.8f + dy * r2 * 10 + 0.01f, 0.3f - dx * r2 * 5 + 0.02f, 0, 0};
    }, 1e-5f});
    cases.push_back({"sg_spherize", V::Float, {uvp, centre, {10, 5, 0, 0}, {0.01f, 0.02f, 0, 0}}, [](const Inputs&) {
        const float dx = 0.3f, dy = -0.2f, r2 = dx * dx + dy * dy;
        return F4{0.8f + dx * r2 * r2 * 10 + 0.01f, 0.3f + dy * r2 * r2 * 5 + 0.02f, 0, 0};
    }, 1e-5f});
    // Rotate: clockwise about the centre, so a quarter turn takes +x to -y; Twirl: counterclockwise by strength times distance
    cases.push_back({"sg_rotate_degrees", V::Float, {{0.75f, 0.5f, 0, 0}, centre, {90, 0, 0, 0}}, [](const Inputs&) { return F4{0.5f, 0.25f, 0, 0}; }, 1e-5f});
    cases.push_back({"sg_rotate_radians", V::Float, {uvp, centre, {0.6f, 0, 0, 0}}, [](const Inputs&) {
        const float dx = 0.3f, dy = -0.2f, c = std::cos(0.6f), s = std::sin(0.6f);
        return F4{dx * c + dy * s + 0.5f, dy * c - dx * s + 0.5f, 0, 0};
    }, 1e-5f});
    cases.push_back({"sg_twirl", V::Float, {uvp, centre, {2, 0, 0, 0}, {0.01f, 0, 0, 0}}, [](const Inputs&) {
        const float dx = 0.3f, dy = -0.2f, a = 2 * std::sqrt(dx * dx + dy * dy), c = std::cos(a), s = std::sin(a);
        return F4{c * dx - s * dy + 0.5f + 0.01f, s * dx + c * dy + 0.5f, 0, 0};
    }, 1e-5f});
    JAGE_CHECK(run_cases(gpu, cases) == 0);

    // Matrices: the determinant and the transpose of a 3x3 (rows a, b, c)
    {
        const std::string fns = [] {
            std::string t, name;
            t += sg::node_function_text(*sg::find_node_function("sg_matrix_determinant"), V::Float, V::Matrix3, name) + "\n";
            t += sg::node_function_text(*sg::find_node_function("sg_matrix_transpose"), V::Float, V::Matrix3, name) + "\n";
            return t;
        }();
        std::vector<F4> got;
        const std::string body = "    float3x3 m = float3x3(a.xyz, b.xyz, c.xyz);\n    float det;\n    sg_matrix_determinant_float3x3(m, det);\n    float3x3 t;\n    sg_matrix_transpose_float3x3(m, t);\n"
                                 "    result = float4(det, t[0][1], t[1][0], t[2][0]);";
        JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, {Inputs{F4{2, 1, 0, 0}, F4{1, 3, 1, 0}, F4{0, 1, 4, 0}}}, got) && got.size() == 1);
        if (!got.empty()) JAGE_CHECK(expect(got[0], {2 * (12 - 1) - 1 * (4 - 0) + 0, 1, 1, 0}, 4, 1e-5f, "matrix determinant and transpose"));
    }
    // View Vector: camera at (1, 2, 3) looking down -z, surface at the origin (orthographic: forward part only).
    {
        std::string fns, name;
        for (const char* fn : {"sg_view_vector_world", "sg_view_vector_view", "sg_view_vector_object", "sg_view_vector_tangent"}) fns += sg::node_function_text(*sg::find_node_function(fn), V::Float, V::Matrix4, name) + "\n";
        const std::string setup = "    sg_camera_position = float3(1.0, 2.0, 3.0);\n    sg_matrix_world_to_view = float4x4(1, 0, 0, -1, 0, 1, 0, -2, 0, 0, 1, -3, 0, 0, 0, 1);\n"
                                  "    sg_matrix_world_to_object = float4x4(0.5, 0, 0, 0, 0, 0.5, 0, 0, 0, 0, 0.5, 0, 0, 0, 0, 1);\n    sg_ortho_params = float4(0, 0, 0, a.x);\n";
        std::vector<F4> got;
        const std::string body = setup + "    float3 w, v, o, t;\n    sg_view_vector_world(w, float3(0.0, 0.0, 0.0));\n    sg_view_vector_view(v, float3(-1.0, -2.0, -3.0));\n"
                                 "    sg_view_vector_object(o, float3(0.0, 0.0, 0.0));\n    sg_view_vector_tangent(t, float3(0.0, 0.0, 0.0), float3(0.0, 1.0, 0.0), float3(0.0, 0.0, 1.0), float3(1.0, 0.0, 0.0));\n"
                                 "    result = b.x < 0.5 ? float4(w, 0.0) : (b.x < 1.5 ? float4(v, 0.0) : (b.x < 2.5 ? float4(o, 0.0) : float4(t, 0.0)));";
        std::vector<Inputs> in;
        for (int ortho = 0; ortho < 2; ++ortho) for (int which = 0; which < 4; ++which) in.push_back(Inputs{F4{static_cast<float>(ortho), 0, 0, 0}, F4{static_cast<float>(which), 0, 0, 0}});
        JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, in, got) && got.size() == in.size());
        const F4 want[8] = {{1, 2, 3, 0}, {1, 2, 3, 0}, {0.5f, 1, 1.5f, 0}, {2, 3, 1, 0},   // perspective: world, view, object (half scale), tangent (t, b, n basis)
                            {0, 0, 3, 0}, {0, 0, 3, 0}, {0, 0, 1.5f, 0}, {0, 3, 0, 0}};   // orthographic: along -z only
        for (std::size_t i = 0; i < got.size() && i < 8; ++i) JAGE_CHECK(expect(got[i], want[i], 3, 1e-5f, "view vector " + std::to_string(i)));
    }
    // Split Texture Transform: the texture's tiling and offset, and the texture without them
    {
        std::string fns, name;
        fns = sg::node_function_text(*sg::find_node_function("sg_split_texture_transform"), V::Float, V::Matrix4, name);
        std::vector<F4> got;
        const std::string body = "    SGTexture2D t = (SGTexture2D)0;\n    t.tiling_offset = a;\n    float2 tiling, offset;\n    SGTexture2D plain;\n"
                                 "    sg_split_texture_transform(t, tiling, offset, plain);\n    result = (b.x < 0.5) ? float4(tiling, offset) : plain.tiling_offset;";
        JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, {Inputs{F4{2, 3, 0.25f, 0.5f}, F4{0, 0, 0, 0}}, Inputs{F4{2, 3, 0.25f, 0.5f}, F4{1, 0, 0, 0}}}, got) && got.size() == 2);
        if (got.size() == 2) { JAGE_CHECK(expect(got[0], {2, 3, 0.25f, 0.5f}, 4, 0, "split texture transform")); JAGE_CHECK(expect(got[1], {1, 1, 0, 0}, 4, 0, "texture only")); }
    }
    // Sample Gradient: three colour and two alpha keys in blend and fixed modes; version 1 blends in Oklab.
    {
        std::string fns, name;
        for (const char* fn : {"sg_sample_gradient_v0", "sg_sample_gradient_v1"}) fns += sg::node_function_text(*sg::find_node_function(fn), V::Float, V::Matrix4, name) + "\n";
        const F4 keys[3] = {{1, 0, 0, 0}, {0, 0.5f, 1, 0.4f}, {0.2f, 1, 0.2f, 1}};
        const float alphas[2][2] = {{0.25f, 0}, {1, 1}};
        std::vector<Inputs> in;
        std::vector<F4> want;
        for (int version = 0; version < 2; ++version)
            for (int mode = 0; mode < 3; ++mode)
                for (const float t : {0.0f, 0.001f, 0.2f, 0.4f, 0.7f, 1.0f}) {
                    if (version == 0 && mode == 2) continue;
                    in.push_back(Inputs{F4{t, static_cast<float>(mode), static_cast<float>(version), 0}});
                    // the segment that holds t: blend mixes its keys, fixed takes its end key in its open interior
                    auto key = [&](int k) { F4 c = keys[k]; if (version == 0) for (int i = 0; i < 3; ++i) c[static_cast<std::size_t>(i)] = srgb_decode(c[static_cast<std::size_t>(i)]); return mode == 2 ? oklab(c) : c; };
                    F4 c = key(0);
                    for (int k = 1; k < 3; ++k) {
                        const float u = saturate((t - keys[k - 1][3]) / (keys[k][3] - keys[k - 1][3]));
                        const float wgt = mode == 1 ? (u > 0.0f ? 1.0f : 0.0f) : u;
                        const F4 next = key(k);
                        for (int i = 0; i < 3; ++i) c[static_cast<std::size_t>(i)] = std::lerp(c[static_cast<std::size_t>(i)], next[static_cast<std::size_t>(i)], wgt);
                    }
                    if (mode == 2) c = from_oklab(c);
                    const float u = saturate((t - alphas[0][1]) / (alphas[1][1] - alphas[0][1]));
                    c[3] = std::lerp(alphas[0][0], alphas[1][0], mode == 1 ? (u > 0.0f ? 1.0f : 0.0f) : u);
                    want.push_back(c);
                }
        const std::string body = "    SGGradient g = sg_gradient(int(a.y), 3, 2, float4[8](float4(1, 0, 0, 0), float4(0, 0.5, 1, 0.4), float4(0.2, 1, 0.2, 1), float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0)),"
                                 " float2[8](float2(0.25, 0), float2(1, 1), float2(0, 0), float2(0, 0), float2(0, 0), float2(0, 0), float2(0, 0), float2(0, 0)));\n"
                                 "    float4 o0, o1;\n    sg_sample_gradient_v0(g, a.x, o0);\n    sg_sample_gradient_v1(g, a.x, o1);\n    result = a.z < 0.5 ? o0 : o1;";
        std::vector<F4> got;
        JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, in, got) && got.size() == in.size());
        for (std::size_t i = 0; i < got.size(); ++i) JAGE_CHECK(expect(got[i], want[i], 4, 2e-4f, "sample gradient case " + std::to_string(i)));
    }
    // Shapes and checkerboard over a 16 x 16 field (uv 1/32 to 31/32, exact derivatives): centre 1, corner 0.
    {
        struct Shape { const char* fn; std::vector<F4> in; };
        const std::vector<Shape> shapes = {{"sg_ellipse", {{0, 0, 0, 0}, {0.5f, 0, 0, 0}, {0.5f, 0, 0, 0}}}, {"sg_polygon", {{0, 0, 0, 0}, {6, 0, 0, 0}, {0.5f, 0, 0, 0}, {0.5f, 0, 0, 0}}},
                                           {"sg_rectangle_fastest", {{0, 0, 0, 0}, {0.5f, 0, 0, 0}, {0.5f, 0, 0, 0}}}, {"sg_rectangle_nicest", {{0, 0, 0, 0}, {0.5f, 0, 0, 0}, {0.5f, 0, 0, 0}}},
                                           {"sg_rounded_polygon", {{0, 0, 0, 0}, {0.5f, 0, 0, 0}, {0.5f, 0, 0, 0}, {5, 0, 0, 0}, {0.3f, 0, 0, 0}}}, {"sg_rounded_rectangle", {{0, 0, 0, 0}, {0.5f, 0, 0, 0}, {0.5f, 0, 0, 0}, {0.1f, 0, 0, 0}}}};
        for (const Shape& s : shapes) {
            std::string fns;
            V out_type = V::Float;
            std::string body = call_body(*sg::find_node_function(s.fn), V::Float, -1, out_type, fns);
            body = "    a = float4(uv, 0.0, 0.0);\n" + body;  // the UV slot reads the pixel's uv
            Inputs in{};
            for (std::size_t k = 0; k < s.in.size(); ++k) in[k] = s.in[k];
            std::vector<F4> got;
            JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, {in}, got, 16) && got.size() == 256);
            if (got.size() != 256) continue;
            JAGE_CHECK(expect(got[8 * 16 + 8], {1, 0, 0, 0}, 1, 1e-4f, std::string(s.fn) + " centre"));
            JAGE_CHECK(expect(got[0], {0, 0, 0, 0}, 1, 1e-4f, std::string(s.fn) + " corner"));
            if (std::string_view(s.fn) == "sg_rounded_rectangle" || std::string_view(s.fn) == "sg_rounded_polygon") {
                // Put a straight right edge of the box or a horizontal edge of a hexagon at a pixel centre.
                const bool box = std::string_view(s.fn) == "sg_rounded_rectangle";
                if (box) in[1][0] = 9.0f / 16;
                else { in[2][0] = (7.0f / 16) / std::cos(kPi / 6); in[3][0] = 6; }
                JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, {in}, got, 16) && got.size() == 256);
                if (got.size() == 256) JAGE_CHECK(expect(got[box ? 8 * 16 + 12 : 4 * 16 + 8], {0.5f}, 1, 1e-4f, std::string(s.fn) + " boundary"));
            }
        }
        std::string fns;
        V out_type = V::Float;
        std::string body = "    a = float4(uv, 0.0, 0.0);\n" + call_body(*sg::find_node_function("sg_checkerboard"), V::Float, -1, out_type, fns);
        std::vector<F4> got;
        JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, {Inputs{F4{0, 0, 0, 0}, F4{1, 0, 0, 0}, F4{0, 0, 1, 0}, F4{2, 2, 0, 0}}}, got, 16) && got.size() == 256);
        if (got.size() == 256) {
            JAGE_CHECK(expect(got[1 * 16 + 1], {0, 0, 1}, 3, 1e-5f, "equal half cycles"));
            JAGE_CHECK(expect(got[2 * 16 + 6], {1, 0, 0}, 3, 1e-5f, "opposite half cycles"));
        }
        // Three cycles across sixteen pixels. Pixel 2 spans 6/16 to 9/16, with two thirds in the first half.
        const Inputs colours{F4{}, F4{1, 0, 0}, F4{0, 0, 1}, F4{3, 3}};
        JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, {colours}, got, 16) && got.size() == 256);
        if (got.size() == 256) JAGE_CHECK(expect(got[2], {1.0f / 3, 0, 2.0f / 3}, 3, 1e-5f, "integrated checker edge"));
        Inputs tiny = colours;
        tiny[3] = {32, 3};
        JAGE_CHECK(gpu.run("import shadergraph;\n" + fns, body, {tiny}, got, 16) && got.size() == 256);
        if (got.size() == 256) JAGE_CHECK(expect(got[2], {0.5f, 0, 0.5f}, 3, 1e-5f, "two full periods"));
    }
}

// ---- the runtime's hashes ------------------------------------------------------------------------------

JAGE_TEST(shadergraphnodes, the_runtime_hashes_follow_their_published_definitions) {
    Gpu gpu;
    if (!jage::test::require_graphics_device(gpu.ok(), "shadergraph GPU node evaluation")) return;
    const std::vector<F4> cells = {{0, 0, 0}, {3, -2, 7}, {-11.4f, 25.6f, -3}, {-0.6f, 0.4f, 1.5f},
                                   {2.5f, -3.5f, -0.5f}, {-1048577, 16777216, 65537}, {-1e20f, 1e20f, 0}};
    std::vector<Inputs> in;
    std::vector<F4> want;
    for (const F4& p : cells) {
        for (int kind = 0; kind < 7; ++kind) {
            const bool volume = kind == 3 || kind == 4, fast = kind >= 5;
            const auto h = grid_words(p[0], p[1], fast, volume ? p[2] : 0);
            constexpr int widths[] = {1, 2, 3, 1, 3, 1, 2};
            // Each half of a 32-bit integer is exact in the float target.
            for (int part = 0; part < (fast ? 1 : 3); ++part) {
                in.push_back(Inputs{p, F4{static_cast<float>(kind), static_cast<float>(part)}});
                F4 v{};
                for (int j = 0; j < widths[kind]; ++j) {
                    const auto lane = static_cast<std::size_t>(j);
                    v[lane] = part == 0 ? unit(h[lane]) : static_cast<float>(part == 1 ? h[lane] & 65535u : h[lane] >> 16);
                }
                want.push_back(v);
            }
        }
    }
    const std::string body = R"(
    float s; float2 t; float3 u;
    uint i; uint2 j;
    uint3 q = uint3(int3(clamp(a.xyz, -2147483648.0, 2147483520.0)));
    uint3 words = uint3(0u, 0u, 0u);
    if (b.x == 0.0) { sg_hash_fold_2_1_float(a.xy, s); result.x = s; sg_hash_fold_2_1_uint(q.xy, i); words.x = i; }
    else if (b.x == 1.0) { sg_hash_fold_2_2_float(a.xy, t); result.xy = t; sg_hash_fold_2_2_uint(q.xy, j); words.xy = j; }
    else if (b.x == 2.0) { sg_hash_fold_2_3_float(a.xy, u); result.xyz = u; sg_hash_fold_2_3_uint(q.xy, words); }
    else if (b.x == 3.0) { sg_hash_fold_3_1_float(a.xyz, s); result.x = s; sg_hash_fold_3_1_uint(q, i); words.x = i; }
    else if (b.x == 4.0) { sg_hash_fold_3_3_float(a.xyz, u); result.xyz = u; sg_hash_fold_3_3_uint(q, words); }
    else if (b.x == 5.0) { sg_hash_fast_2_1_float(a.xy, s); result.x = s; }
    else { sg_hash_fast_2_2_float(a.xy, t); result.xy = t; }
    if (b.y > 0.0) result.xyz = float3(b.y == 1.0 ? (words & 65535u) : (words >> 16u));
)";
    std::vector<F4> got;
    JAGE_CHECK(gpu.run("import shadergraph;\n", body, in, got) && got.size() == want.size());
    for (std::size_t i = 0; i < got.size(); ++i)
        JAGE_CHECK(expect(got[i], want[i], 4, 0, "noise hash " + std::to_string(i)));
}

JAGE_TEST(shadergraphnodes, corner_and_row_hashes_match_the_grid_and_have_no_neighbour_bias) {
    Gpu gpu;
    if (!jage::test::require_graphics_device(gpu.ok(), "noise neighbourhoods")) return;
    constexpr int side = 256;
    const std::string body = R"(
    float2 cell = float2(pixel) - 128.0;
    bool fast = a.x != 0.0;
    float4 corners = sg_noise_corners(cell, fast);
    float3 left, right;
    sg_noise_row(cell, -1, fast, left, right);
    result = float4(corners.x, corners.w, left.x, right.z);
)";
    for (const bool fast : {false, true}) {
        std::vector<F4> got;
        JAGE_CHECK(gpu.run("import shadergraph;\n", body, {Inputs{F4{fast ? 1.0f : 0.0f}}}, got, side));
        JAGE_CHECK(got.size() == side * side);
        if (got.size() != side * side) return;
        std::array<int, 256> bins{};
        double horizontal = 0, vertical = 0;
        for (std::size_t i = 0; i < got.size(); ++i) {
            const float x = static_cast<float>(i % side) - 128, y = static_cast<float>(i / side) - 128;
            const F4 want{unit(grid_words(x, y, fast)[0]), unit(grid_words(x + 1, y + 1, fast)[0]),
                          unit(grid_words(x - 1, y - 1, fast)[0]), unit(grid_words(x + 1, y - 1, fast)[1])};
            if (got[i] != want) { JAGE_CHECK(expect(got[i], want, 4, 0, "noise neighbourhood " + std::to_string(i))); return; }
            const double v = static_cast<double>(got[i][0]);
            ++bins[static_cast<std::size_t>(v * 256)];
            if (i % side) horizontal += (v - 0.5) * (static_cast<double>(got[i - 1][0]) - 0.5);
            if (i >= side) vertical += (v - 0.5) * (static_cast<double>(got[i - side][0]) - 0.5);
        }
        double chi2 = 0;
        for (const int count : bins) chi2 += (count - 256.0) * (count - 256.0) / 256.0;
        // Uniform samples have mean 1/2 and variance 1/12.
        constexpr double scale = 12.0 / (side * (side - 1));
        JAGE_CHECK(chi2 < 370 && std::abs(horizontal * scale) < 0.02 && std::abs(vertical * scale) < 0.02);
    }
}

JAGE_TEST(shadergraphnodes, saved_noise_graphs_choose_their_hash_and_read_old_function_names) {
    Gpu gpu;
    if (!jage::test::require_graphics_device(gpu.ok(), "saved noise graphs")) return;
    for (const bool fast : {false, true}) {
        G g;
        const auto n = g.node("Noise", setting("hash", json::Value(fast ? "legacy" : "deterministic")));
        g.link(g.constant({-0.5f, 0.25f}), 0, n, 0);
        g.set(n, 1, arr({16}));
        g.out(n, 2);
        sg::Graph saved;
        std::string error;
        JAGE_CHECK(saved.from_json(g.g.to_json(), error));
        const float sum = 0.125f * unit(grid_words(-8, 4, fast)[0]) + 0.25f * unit(grid_words(-4, 2, fast)[0]) + 0.5f * unit(grid_words(-2, 1, fast)[0]);
        F4 got{};
        JAGE_CHECK(eval_graph(gpu, saved, got) && expect(got, {sum}, 1, 1e-6f, "saved simple noise"));
    }
    G g;
    const json::Object port{{"id", json::Value(0)}, {"name", json::Value("Out")}, {"type", json::Value("vector3")}};
    const std::string body = "float sg_hash_tchou_2_1_float_extra; float2 b;\n"
                             "sg_hash_tchou_2_1_float(float2(-3, 5), sg_hash_tchou_2_1_float_extra);\n"
                             "sg_hash_legacy_sine_2_2_float(float2(-3, 5), b); Out = float3(sg_hash_tchou_2_1_float_extra, b);";
    const json::Object settings{{"function", json::Value("Pattern")}, {"body", json::Value(body)}, {"outputs", json::Value(json::Array{json::Value(port)})}};
    g.out(g.node("CustomFunction", json::Value(settings)), 0);
    sg::Graph saved;
    std::string error;
    JAGE_CHECK(saved.from_json(g.g.to_json(), error));
    const auto source = sg::generate(saved).source;
    JAGE_CHECK(source.find("sg_hash_tchou_2_1_float_extra") != std::string::npos && source.find("sg_hash_fold_2_1_float(") != std::string::npos);
    const auto fast = grid_words(-3, 5, true);
    F4 got{};
    JAGE_CHECK(eval_graph(gpu, saved, got) && expect(got, {unit(grid_words(-3, 5)[0]), unit(fast[0]), unit(fast[1])}, 3, 0, "saved hash calls"));
}

JAGE_TEST(shadergraphnodes, generated_graphs_follow_the_type_rules_modes_and_hand_written_nodes) {
    Gpu gpu;
    if (!jage::test::require_graphics_device(gpu.ok(), "shadergraph GPU node evaluation")) return;
    F4 got{};
    // the dynamic vector rule: Vector2 + Vector3 adds as Vector2, the stack's BaseColor pads it with 0
    {
        G g;
        const std::string a = g.constant({1, 2}), b = g.constant({10, 20, 30}), s = g.node("Add");
        g.link(a, 0, s, 0); g.link(b, 0, s, 1); g.out(s, 2);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {11, 22, 0, 1}, 4, 1e-6f, "add vector2 + vector3"));
        JAGE_CHECK(sg::generate(g.g).source.find("sg_add_float2(") != std::string::npos);
    }
    // port defaults: Lerp's A 0 and B 1, T set to 0.25
    {
        G g;
        const std::string l = g.node("Lerp");
        g.set(l, 2, arr({0.25f}));
        g.out(l, 3);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {0.25f, 0.25f, 0.25f, 1}, 4, 1e-6f, "lerp defaults"));
    }
    // mode settings: Blend in Screen mode, Colorspace Conversion from Linear to RGB, Comparison less
    {
        G g;
        const std::string a = g.constant({0.2f, 0.4f, 0.6f}), b = g.constant({0.5f, 0.5f, 0.5f}), bl = g.node("Blend", setting("mode", json::Value("Screen")));
        g.link(a, 0, bl, 0); g.link(b, 0, bl, 1); g.out(bl, 2);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {0.6f, 0.7f, 0.8f, 1}, 3, 1e-5f, "blend screen"));
    }
    {
        G g;
        json::Value s = setting("from", json::Value("Linear"));
        s.set("to", json::Value("RGB"));
        const std::string a = g.constant({0.5f, 0.001f, 1}), cc = g.node("ColorspaceConversion", std::move(s));
        g.link(a, 0, cc, 0); g.out(cc, 1);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {srgb_encode(0.5f), srgb_encode(0.001f), 1, 1}, 3, 1e-5f, "colorspace linear to rgb"));
    }
    // Multiply: a 3x3 matrix (rows) times a vector, a vector times a vector component-wise
    {
        G g;
        json::Array rows;
        rows.emplace_back(arr({1, 2, 0})); rows.emplace_back(arr({0, 1, 0})); rows.emplace_back(arr({0, 0, 3}));
        const std::string m = g.node("Matrix3", setting("rows", json::Value(std::move(rows)))), v = g.constant({1, 2, 3}), mul = g.node("Multiply");
        g.link(m, 0, mul, 0); g.link(v, 0, mul, 1); g.out(mul, 2);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {5, 2, 9, 1}, 3, 1e-5f, "matrix times vector"));
    }
    {
        G g;
        const std::string a = g.constant({1, 2, 3}), b = g.constant({4, 5, 6}), mul = g.node("Multiply");
        g.link(a, 0, mul, 0); g.link(b, 0, mul, 1); g.out(mul, 2);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {4, 10, 18, 1}, 3, 1e-5f, "vector times vector"));
    }
    // Matrix Construction from rows and Matrix Determinant; Matrix Split back into its second row
    {
        G g;
        const std::string r0 = g.constant({2, 1, 0, 0}), r1 = g.constant({1, 3, 1, 0}), r2 = g.constant({0, 1, 4, 0}), r3 = g.constant({0, 0, 0, 1});
        const std::string mc = g.node("MatrixConstruction", setting("axis", json::Value("row"))), det = g.node("MatrixDeterminant"), split = g.node("MatrixSplit", setting("axis", json::Value("row")));
        g.link(r0, 0, mc, 0); g.link(r1, 0, mc, 1); g.link(r2, 0, mc, 2); g.link(r3, 0, mc, 3);
        g.link(mc, 5, det, 0); g.out(det, 1);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {18, 18, 18, 1}, 3, 1e-5f, "matrix construction and determinant"));
        g.link(mc, 5, split, 0);
        g.out(split, 2);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {1, 3, 1, 1}, 3, 1e-5f, "matrix split row 1"));
    }
    // Refract (Snell's law): 30 degrees into glass (1 to 1.5); Safe mode past the critical angle returns no NaN
    {
        const float s30 = 0.5f, c30 = std::sqrt(3.0f) / 2, eta = 1 / 1.5f;
        const float k = 1 - eta * eta * (1 - c30 * c30);
        const F4 i = {s30, 0, -c30, 0}, n = {0, 0, 1, 0};
        const F4 want = sub(scale(i, eta), scale(n, eta * (-c30) + std::sqrt(k)));
        G g;
        const std::string in = g.constant({s30, 0, -c30}), nn = g.constant({0, 0, 1}), rf = g.node("Refract", setting("mode", json::Value("critical_angle")));
        g.link(in, 0, rf, 0); g.link(nn, 0, rf, 1); g.set(rf, 2, arr({1})); g.set(rf, 3, arr({1.5f})); g.out(rf, 4);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, want, 3, 1e-5f, "refract into glass"));
        G t;
        const std::string in2 = t.constant({std::sqrt(3.0f) / 2, 0, -0.5f}), n2 = t.constant({0, 0, 1}), rf2 = t.node("Refract", setting("mode", json::Value("safe")));
        t.link(in2, 0, rf2, 0); t.link(n2, 0, rf2, 1); t.set(rf2, 2, arr({1.5f})); t.set(rf2, 3, arr({1})); t.out(rf2, 4);
        // Safe mode returns the grazing direction: a finite vector in the surface plane, no NaN
        JAGE_CHECK(eval_graph(gpu, t.g, got) && std::isfinite(got[0]) && std::isfinite(got[1]) && std::isfinite(got[2]) && std::fabs(got[2]) < 1e-5f);
    }
    // Refract past the critical angle (60 degrees, glass to air): Safe gives Intensity 0, Critical Angle reflects with 1.
    {
        const F4 i = {std::sqrt(3.0f) / 2, 0, -0.5f, 0}, n = {0, 0, 1, 0};
        for (const bool safe : {true, false}) {
            for (const int port : {4, 5}) {
                G t;
                const std::string in = t.constant({i[0], i[1], i[2]}), nn = t.constant({0, 0, 1}), rf = t.node("Refract", setting("mode", json::Value(safe ? "safe" : "critical_angle")));
                t.link(in, 0, rf, 0); t.link(nn, 0, rf, 1); t.set(rf, 2, arr({1.5f})); t.set(rf, 3, arr({1})); t.out(rf, port);
                const F4 reflected = sub(i, scale(n, 2 * dotn(i, n, 3)));
                const F4 grazing = sub(scale(i, 1.5f), scale(n, 1.5f * dotn(i, n, 3)));
                const F4 want = port == 5 ? F4{safe ? 0.0f : 1.0f, safe ? 0.0f : 1.0f, safe ? 0.0f : 1.0f, 1} : safe ? grazing : reflected;
                JAGE_CHECK(eval_graph(gpu, t.g, got) && expect(got, want, 3, 1e-5f, std::string(safe ? "safe" : "critical angle") + (port == 5 ? " intensity" : " refracted") + " past the critical angle"));
            }
        }
        // air into glass at 30 degrees: 1 - (F0 + (1 - F0) (1 - cos)^5), F0 = (0.5 / 2.5)^2
        G t;
        const float c30 = std::sqrt(3.0f) / 2, f0 = 0.04f, x = 1 - c30;
        const std::string in = t.constant({0.5f, 0, -c30}), nn = t.constant({0, 0, 1}), rf = t.node("Refract", setting("mode", json::Value("safe")));
        t.link(in, 0, rf, 0); t.link(nn, 0, rf, 1); t.set(rf, 2, arr({1})); t.set(rf, 3, arr({1.5f})); t.out(rf, 5);
        const float want = 1 - (f0 + (1 - f0) * x * x * x * x * x);
        JAGE_CHECK(eval_graph(gpu, t.g, got) && expect(got, {want, want, want, 1}, 1, 1e-5f, "refract intensity into glass"));
    }
    // Material swatches and normal-incidence reflectances from manual 21.
    {
        const std::vector<std::pair<std::string, F4>> metals = {
            {"iron", {0.56f, 0.57f, 0.58f}}, {"silver", {0.95f, 0.93f, 0.88f}}, {"aluminium", {0.91f, 0.92f, 0.92f}},
            {"gold", {1.0f, 0.71f, 0.29f}}, {"copper", {0.95f, 0.64f, 0.54f}}, {"chromium", {0.56f, 0.56f, 0.56f}},
            {"nickel", {0.66f, 0.62f, 0.58f}}, {"titanium", {0.52f, 0.5f, 0.48f}}, {"cobalt", {0.60f, 0.62f, 0.64f}},
            {"platinum", {0.70f, 0.68f, 0.66f}}};
        for (const auto& [metal, want] : metals) {
            G g;
            g.out(g.node("MetalReflectance", setting("material", json::Value(metal))), 0);
            JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, want, 3, 1e-6f, "metal reflectance " + metal));
        }
        const std::vector<std::pair<std::string, float>> presets = {{"rusted_metal", 0.030f}, {"water", 0.020f}, {"ice", 0.02f}, {"glass", 0.040f}};
        for (const auto& [material, want] : presets) {
            G g;
            g.out(g.node("DielectricSpecular", setting("material", json::Value(material))), 0);
            JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {want, want, want, 1}, 3, 1e-6f, "dielectric specular " + material));
        }
    }
    // A saved fade graph retains the three controls and the output port.
    for (float f : {0.0f, 0.25f, 1.0f}) {
        G g;
        const auto fade = g.node("FadeTransition");
        g.set(fade, 1, arr({0.75f}));
        g.set(fade, 2, arr({f}));
        g.out(fade, 0);
        std::string error;
        sg::Graph saved;
        JAGE_CHECK(saved.from_json(g.g.to_json(), error));
        const float expected = f + 0.5f * (f - f * f);
        JAGE_CHECK(eval_graph(gpu, saved, got) && expect(got, {expected}, 1, 1e-6f, "fade endpoints and interior"));
    }
    // Flipbook: tile 5 of a 4 x 2 sheet is column 1 of row 1; with Invert Y the rows count from the top
    for (const bool invert_y : {false, true}) {
        G g;
        json::Value s = setting("invert_x", json::Value(false));
        s.set("invert_y", json::Value(invert_y));
        const std::string uv = g.constant({0.25f, 0.5f}), fb = g.node("Flipbook", std::move(s));
        g.link(uv, 0, fb, 0); g.set(fb, 1, arr({4})); g.set(fb, 2, arr({2})); g.set(fb, 3, arr({5})); g.out(fb, 4);
        const float row = invert_y ? 0.0f : 1.0f;
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {(0.25f + 1) / 4, (0.5f + row) / 2, 0, 1}, 3, 1e-5f, invert_y ? "flipbook inverted" : "flipbook"));
    }
    // Channel: Swizzle zyx, Split's green
    {
        G g;
        const std::string a = g.constant({1, 2, 3}), sw = g.node("Swizzle", setting("mask", json::Value("zyx")));
        g.link(a, 0, sw, 0); g.out(sw, 1);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {3, 2, 1, 1}, 3, 0, "swizzle"));
        G h;
        const std::string b = h.constant({1, 2, 3, 4}), sp = h.node("Split");
        h.link(b, 0, sp, 0); h.out(sp, 2);
        JAGE_CHECK(eval_graph(gpu, h.g, got) && expect(got, {2, 2, 2, 1}, 3, 0, "split"));
    }
    // Gradient values (manual 21, "Gradients"): a Gradient node, a gradient property and an unconnected slot, built by sg_gradient and drawn through Sample Gradient.
    {
        auto document = [](std::string_view mode, const std::vector<F4>& colors, const std::vector<std::array<float, 2>>& alphas) {
            json::Value d = json::Value(json::Object{});
            d.set("mode", json::Value(std::string(mode)));
            json::Array c, a;
            for (const F4& k : colors) c.push_back(arr({k[0], k[1], k[2], k[3]}));
            for (const std::array<float, 2>& k : alphas) a.push_back(arr({k[0], k[1]}));
            d.set("colors", json::Value(std::move(c)));
            d.set("alphas", json::Value(std::move(a)));
            return d;
        };
        // Sample Gradient (version 1) at a time into BaseColor and, through Split's A, Alpha
        auto sample = [](G& g, const std::string& source, float time) {
            const std::string sample_node = g.node("SampleGradient", setting("version", json::Value(1))), split = g.node("Split");
            if (!source.empty()) g.link(source, 0, sample_node, 0);
            g.set(sample_node, 1, arr({time}));
            g.link(sample_node, 2, split, 0);
            g.out(sample_node, 2);
            g.link(split, 4, g.block("SurfaceDescription.Alpha"), 0);
        };
        const json::Value red_to_blue = document("blend", {{1, 0, 0, 0}, {0, 0, 1, 1}}, {{1, 0}, {0, 1}});
        G keyed;
        sample(keyed, keyed.node("Gradient", setting("gradient", red_to_blue)), 0.25f);
        JAGE_CHECK(eval_graph(gpu, keyed.g, got) && expect(got, {0.75f, 0, 0.25f, 0.75f}, 4, 1e-5f, "gradient node blends its keys"));
        std::vector<F4> eight;
        std::vector<std::array<float, 2>> eight_alphas;
        for (int k = 0; k < 8; ++k) {
            eight.push_back(k == 7 ? F4{0, 1, 0, 1} : F4{1, 0, 0, static_cast<float>(k) / 7.0f});
            eight_alphas.push_back({k == 7 ? 0.5f : 1.0f, static_cast<float>(k) / 7.0f});
        }
        G full;
        sample(full, full.node("Gradient", setting("gradient", document("fixed", eight, eight_alphas))), 1.0f);
        JAGE_CHECK(eval_graph(gpu, full.g, got) && expect(got, {0, 1, 0, 0.5f}, 4, 1e-6f, "the eighth key of both arrays"));
        G property;
        std::string ramp_id, ramp_error;
        JAGE_CHECK(sg::add_property(property.g, "gradient", "Ramp", "_Ramp", ramp_id, ramp_error));
        if (sg::Property* ramp = property.g.find_property(ramp_id); ramp != nullptr) ramp->gradient = document("fixed", {{1, 0, 0, 0}, {0, 0, 1, 1}}, {{1, 0}, {0, 1}});
        sample(property, property.node("Property", setting("property", json::Value(ramp_id))), 0.25f);
        JAGE_CHECK(eval_graph(gpu, property.g, got) && expect(got, {0, 0, 1, 0}, 4, 1e-6f, "gradient property in fixed mode"));
        G unconnected;
        sample(unconnected, "", 0.6f);
        JAGE_CHECK(eval_graph(gpu, unconnected.g, got) && expect(got, {1, 1, 1, 1}, 4, 1e-6f, "unconnected gradient slot is white and opaque"));
    }
    // Noise: Gradient Noise is 0.5 on the lattice; Voronoi with angle offset 0 puts every feature point at (0.5, 1).
    {
        G g;
        const std::string uv = g.constant({0.3f, 0.7f}), gn = g.node("GradientNoise");
        g.link(uv, 0, gn, 0); g.set(gn, 1, arr({10})); g.out(gn, 2);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {0.5f, 0.5f, 0.5f, 1}, 1, 1e-4f, "gradient noise on the lattice"));
    }
    {
        G g;
        const std::string uv = g.constant({0.4f, 0.8f}), sn = g.node("Noise");
        g.link(uv, 0, sn, 0); g.set(sn, 1, arr({20})); g.out(sn, 2);
        // UV x Scale = (8, 16): octave o reads the cell UV x Scale / 2^o with weight 0.5^(3 - o)
        const float want = 0.125f * unit(grid_words(8, 16)[0]) + 0.25f * unit(grid_words(4, 8)[0]) + 0.5f * unit(grid_words(2, 4)[0]);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {want, 0, 0, 0}, 1, 1e-5f, "simple noise on the lattice"));
    }
    for (const auto& [x, y, distance] : {std::tuple{0.5f, 0.6f, 0.0f}, std::tuple{0.5f, 0.5f, 0.5f}}) {
        G g;
        const std::string uv = g.constant({x, y}), vo = g.node("Voronoi");
        g.link(uv, 0, vo, 0); g.set(vo, 1, arr({0})); g.set(vo, 2, arr({5})); g.out(vo, 3);
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {distance, 0, 0, 0}, 1, 1e-5f, "voronoi distance"));
    }
    // Voronoi with the fast hash: nearest feature point and cell offset over 3 x 3 cells, in double.
    for (const auto& [x, y] : {std::pair{0.3f, 0.7f}, std::pair{0.62f, 0.15f}, std::pair{0.81f, 0.44f}, std::pair{0.12f, 0.93f}}) {
        constexpr double kAngle = 2, kDensity = 3;
        auto fract = [](double v) { return v - std::floor(v); };
        const double px = static_cast<double>(x) * kDensity, py = static_cast<double>(y) * kDensity;
        const double gx = std::floor(px), gy = std::floor(py), fx = fract(px), fy = fract(py);
        double best = 8, cell = 0;
        for (int j = -1; j <= 1; ++j)
            for (int i = -1; i <= 1; ++i) {
                const auto h = grid_words(static_cast<float>(gx + i), static_cast<float>(gy + j), true);
                const double ox = 0.5 * std::sin(static_cast<double>(unit(h[1])) * kAngle) + 0.5;
                const double oy = 0.5 * std::cos(static_cast<double>(unit(h[0])) * kAngle) + 0.5;
                const double d = std::hypot(i + ox - fx, j + oy - fy);
                if (d < best) { best = d; cell = ox; }
            }
        for (const int port : {3, 4}) {
            G g;
            const std::string uv = g.constant({x, y}), vo = g.node("Voronoi", setting("hash", json::Value("legacy")));
            g.link(uv, 0, vo, 0); g.set(vo, 1, arr({static_cast<float>(kAngle)})); g.set(vo, 2, arr({static_cast<float>(kDensity)})); g.out(vo, port);
            const float want = static_cast<float>(port == 3 ? best : cell);
            JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {want, 0, 0, 0}, 1, 1e-4f, port == 3 ? "voronoi legacy distance" : "voronoi legacy cell"));
        }
    }
    // custom function code calls node functions by their JAGE names: the generator adds each one it calls
    {
        G g;
        json::Value s = json::Value(json::Object{});
        s.set("function", json::Value("Mix"));
        s.set("source_type", json::Value("string"));
        // an #if on a define a JAGE target never sets reads as off and raises no diagnostic (warning 15205 is off)
        s.set("body", json::Value("sg_lerp_float3(A, B, float3(0.25, 0.25, 0.25), Out);\nfloat k;\nsg_saturate_float(2.0, k);\nOut *= k;\n#if JAGE_REVERSED_Z\nOut = float3(0.0, 0.0, 0.0);\n#endif"));
        json::Array ins, outs;
        json::Value a = json::Value(json::Object{}); a.set("id", json::Value(0)); a.set("name", json::Value("A")); a.set("type", json::Value("vector3")); ins.push_back(a);
        json::Value b = json::Value(json::Object{}); b.set("id", json::Value(1)); b.set("name", json::Value("B")); b.set("type", json::Value("vector3")); ins.push_back(b);
        json::Value o = json::Value(json::Object{}); o.set("id", json::Value(2)); o.set("name", json::Value("Out")); o.set("type", json::Value("vector3")); outs.push_back(o);
        s.set("inputs", json::Value(std::move(ins)));
        s.set("outputs", json::Value(std::move(outs)));
        const std::string ca = g.constant({0, 0, 0}), cb = g.constant({4, 8, 12}), cf = g.node("CustomFunction", std::move(s));
        g.link(ca, 0, cf, 0); g.link(cb, 0, cf, 1); g.out(cf, 2);
        const sg::GeneratedShader gen = sg::generate(g.g);
        JAGE_CHECK(gen.source.find("void sg_lerp_float3(") != std::string::npos && gen.source.find("void sg_saturate_float(") != std::string::npos);
        gpu.diagnostics.clear();
        JAGE_CHECK(eval_graph(gpu, g.g, got) && expect(got, {1, 2, 3, 1}, 3, 1e-5f, "custom function calling node functions"));
        // a custom function that builds a gradient with sg_gradient reads its keys and counts
        {
            G n;
            json::Value fs = json::Value(json::Object{});
            fs.set("function", json::Value("Ramp"));
            fs.set("source_type", json::Value("string"));
            const std::string zeros4 = ", float4(0, 0, 0, 0)", zeros2 = ", float2(0, 0)";
            std::string pad4, pad2;
            for (int k = 0; k < 6; ++k) { pad4 += zeros4; pad2 += zeros2; }
            fs.set("body", json::Value("SGGradient g = sg_gradient(1, 2, 3, float4[8](float4(1, 0, 0, 0), float4(0, 0, 0.5, 1)" + pad4 + "), float2[8](float2(1, 0), float2(0, 1)" + pad2 + "));\n"
                                       "Out = float3(g.colors[1].b, float(g.color_count), float(g.alpha_count));"));
            json::Array fouts;
            json::Value fo = json::Value(json::Object{}); fo.set("id", json::Value(0)); fo.set("name", json::Value("Out")); fo.set("type", json::Value("vector3")); fouts.push_back(fo);
            fs.set("inputs", json::Value(json::Array{}));
            fs.set("outputs", json::Value(std::move(fouts)));
            n.out(n.node("CustomFunction", std::move(fs)), 0);
            JAGE_CHECK(eval_graph(gpu, n.g, got) && expect(got, {0.5f, 2, 3, 1}, 3, 1e-6f, "custom function building a gradient with sg_gradient"));
        }
        if (!gpu.diagnostics.empty()) std::printf("    %s\n", gpu.diagnostics.c_str());
        JAGE_CHECK(gpu.diagnostics.find("15205") == std::string::npos && gpu.diagnostics.find("arning") == std::string::npos);
    }
}

// A texture set on a node itself, not wired to it, is declared once per function
JAGE_TEST(shadergraphnodes, a_texture_set_on_a_node_is_declared_once) {
    const auto is_texture = [](V t) { return t == V::Texture2D || t == V::Texture2DArray || t == V::Texture3D || t == V::Cubemap; };
    int graphs = 0;
    for (const sg::NodeKind& k : sg::node_kinds()) for (const char* type : {"default", "normal"}) {
        const bool typed = std::ranges::any_of(k.settings, [](const auto& s) { return s.name == "type"; });
        if ((static_cast<unsigned>(k.stages) & static_cast<unsigned>(sg::StageMask::Fragment)) == 0 || (!typed && std::string_view(type) == "normal")) continue;
        if (std::ranges::none_of(k.ports, [&](const sg::PortDef& p) { return !p.output && is_texture(p.type); })) continue;
        const auto out = std::ranges::find_if(k.ports, [](const sg::PortDef& p) { return p.output && sg::is_vector(p.type); });
        if (out == k.ports.end()) continue;
        G g;
        g.out(g.node(k.name, typed ? setting("type", json::Value(type)) : json::Value(json::Object{})), out->id);
        const sg::GeneratedShader gen = sg::generate(g.g);
        JAGE_CHECK(gen.ok);
        ++graphs;
        std::set<std::string> seen;
        std::istringstream lines(gen.source);
        for (std::string line; std::getline(lines, line);) {
            if (line == "}") seen.clear();
            const std::size_t at = line.find_first_not_of(' ');
            if (at == std::string::npos || line.compare(at, 9, "SGTexture") != 0 || line.find(" = ") == std::string::npos) continue;
            const bool once = seen.insert(line.substr(0, line.find(" = "))).second;
            if (!once) std::printf("    %s (%s): declared twice:%s\n", std::string(k.name).c_str(), type, line.substr(0, line.find(" = ")).c_str());
            JAGE_CHECK(once);
        }
    }
    std::printf("    %d graphs\n", graphs);
    JAGE_CHECK(graphs >= 12);
}

// ---- Branch On Input Connection -------------------------------------------------------------------------

JAGE_TEST(shadergraphnodes, branch_on_input_connection_follows_the_sub_graph_nodes_input) {
    Gpu gpu;
    if (!jage::test::require_graphics_device(gpu.ok(), "shadergraph GPU node evaluation")) return;
    // the sub-graph: a custom-binding float property; Connected reads it, Not Connected is 0.25
    sg::Graph sub;
    sub.name = "Pick";
    sub.kind = sg::GraphKind::SubGraph;
    std::string prop, id, error;
    JAGE_CHECK(sg::add_property(sub, "float", "Value", "_Value", prop, error));
    sub.find_property(prop)->custom_binding = true;
    JAGE_CHECK(sg::add_node(sub, "Property", 0, 0, setting("property", json::Value(prop)), id, error));
    const std::string pn = id;
    JAGE_CHECK(sg::add_node(sub, "BranchOnInputConnection", 0, 0, json::Value(json::Object{}), id, error));
    const std::string branch = id;
    json::Array outs;
    json::Value o = json::Value(json::Object{}); o.set("id", json::Value(1)); o.set("name", json::Value("Out")); o.set("type", json::Value("float")); outs.push_back(o);
    JAGE_CHECK(sg::add_node(sub, "SubGraphOutput", 0, 0, setting("outputs", json::Value(std::move(outs))), id, error));
    const std::string output = id;
    JAGE_CHECK(sg::connect(sub, pn, 0, branch, 0, error));
    JAGE_CHECK(sg::connect(sub, pn, 0, branch, 1, error));
    JAGE_CHECK(sg::set_input(sub, branch, 2, json::Value(0.25), error));
    JAGE_CHECK(sg::connect(sub, branch, 3, output, 1, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    sg::GenerateOptions options;
    options.resolve_subgraph = [&](const std::string& reference, sg::Graph& out, std::string& err) { if (reference != "pick") { err = "unknown " + reference; return false; } out = sub; return true; };
    for (const bool connected : {true, false}) {
        G g;
        json::Value s = setting("subgraph", json::Value("pick"));
        json::Value iface = json::Value(json::Object{});
        json::Array ins, souts;
        json::Value in = json::Value(json::Object{}); in.set("id", json::Value(0)); in.set("name", json::Value("Value")); in.set("type", json::Value("float")); ins.push_back(in);
        json::Value so = json::Value(json::Object{}); so.set("id", json::Value(1)); so.set("name", json::Value("Out")); so.set("type", json::Value("float")); souts.push_back(so);
        iface.set("inputs", json::Value(std::move(ins)));
        iface.set("outputs", json::Value(std::move(souts)));
        s.set("interface", std::move(iface));
        s.set("property_ports", setting(prop, json::Value(0)));
        const std::string node = g.node("SubGraph", std::move(s));
        if (connected) g.link(g.constant({0.75f}), 0, node, 0);
        g.out(node, 1);
        F4 got{};
        JAGE_CHECK(eval_graph(gpu, g.g, got, options));
        JAGE_CHECK(expect(got, {connected ? 0.75f : 0.25f, 0, 0, 0}, 1, 0, connected ? "connected" : "not connected"));
    }
}

JAGE_TEST(shadergraphnodes, terrain_surface_node_exposes_eleven_fragment_outputs_and_requirement) {
    const sg::NodeKind* nk = sg::find_node_kind("TerrainSurface");
    JAGE_CHECK(nk != nullptr);
    if (nk == nullptr) return;
    JAGE_CHECK(nk->stages == sg::StageMask::Fragment);
    JAGE_CHECK((nk->requirements & sg::kNeedsTerrainSurface) != 0u);
    JAGE_CHECK(nk->ports.size() == 11u);
    struct WantPort { int id; const char* name; V type; };
    const WantPort want[11] = {
        {0, "Albedo", V::Vector3}, {1, "NormalWS", V::Vector3}, {2, "NormalTS", V::Vector3},
        {3, "HeightNormal", V::Vector3}, {4, "Specular", V::Float}, {5, "Smoothness", V::Float},
        {6, "Metallic", V::Float}, {7, "PlanarUV", V::Vector2}, {8, "FarBlend", V::Float},
        {9, "SpecularOff", V::Float}, {10, "Occlusion", V::Float},
    };
    for (std::size_t i = 0; i < 11u && i < nk->ports.size(); ++i) {
        JAGE_CHECK(nk->ports[i].id == want[i].id && nk->ports[i].output && nk->ports[i].name == want[i].name && nk->ports[i].type == want[i].type);
    }
}

JAGE_TEST(shadergraphnodes, terrain_surface_at_position_node_exposes_ports_settings_and_requirement) {
    const sg::NodeKind* nk = sg::find_node_kind("TerrainSurfaceAtPosition");
    JAGE_CHECK(nk != nullptr);
    if (nk == nullptr) return;
    JAGE_CHECK(nk->title == "Terrain Surface At Position");
    JAGE_CHECK(nk->category == "Input/Terrain");
    JAGE_CHECK(nk->stages == sg::StageMask::All);
    JAGE_CHECK((nk->requirements & sg::kNeedsTerrainSample) != 0u);
    JAGE_CHECK(nk->dynamic_ports != nullptr);
    JAGE_CHECK(nk->settings.size() == 1u && nk->settings[0].name == "footprint" && nk->settings[0].choices == "pixel,gradient");

    struct WantPort { int id; const char* name; V type; bool output; };
    const WantPort want_pixel[15] = {
        {0, "Height", V::Float, true}, {1, "Albedo", V::Vector3, true}, {2, "NormalWS", V::Vector3, true},
        {3, "Smoothness", V::Float, true}, {4, "Valid", V::Float, true}, {5, "NormalTS", V::Vector3, true},
        {6, "HeightNormal", V::Vector3, true}, {7, "Specular", V::Float, true}, {8, "Metallic", V::Float, true},
        {9, "PlanarUV", V::Vector2, true}, {10, "FarBlend", V::Float, true}, {11, "SpecularOff", V::Float, true},
        {12, "Terrain", V::Float, true}, {13, "Position", V::Vector3, false}, {14, "Reach", V::Float, false},
    };
    sg::Graph g;
    sg::Node pixel_node;
    pixel_node.kind = "TerrainSurfaceAtPosition";
    const auto pixel_ports = sg::node_ports(*nk, pixel_node, g);
    JAGE_CHECK(pixel_ports.size() == 16u && pixel_ports.back().id == 17 && pixel_ports.back().output && pixel_ports.back().name == "Occlusion");
    for (std::size_t i = 0; i < 15u && i < pixel_ports.size(); ++i) {
        JAGE_CHECK(pixel_ports[i].id == want_pixel[i].id && pixel_ports[i].output == want_pixel[i].output &&
                   pixel_ports[i].name == want_pixel[i].name && pixel_ports[i].type == want_pixel[i].type);
    }
    JAGE_CHECK(pixel_ports[13].binding == sg::Binding::Position && pixel_ports[13].space == sg::Space::World);

    sg::Node grad_node;
    grad_node.kind = "TerrainSurfaceAtPosition";
    grad_node.settings.set("footprint", json::Value("gradient"));
    const auto grad_ports = sg::node_ports(*nk, grad_node, g);
    JAGE_CHECK(grad_ports.size() == 18u && grad_ports.back().id == 17 && grad_ports.back().output && grad_ports.back().name == "Occlusion");
    if (grad_ports.size() == 18u) {
        JAGE_CHECK(grad_ports[15].id == 15 && !grad_ports[15].output && grad_ports[15].name == "DDX" && grad_ports[15].type == V::Vector2);
        JAGE_CHECK(grad_ports[16].id == 16 && !grad_ports[16].output && grad_ports[16].name == "DDY" && grad_ports[16].type == V::Vector2);
    }
}
