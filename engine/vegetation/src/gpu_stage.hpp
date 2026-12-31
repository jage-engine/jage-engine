#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/vegetation/stage.hpp"

namespace jage::renderer { class Renderer; }

// The GPU stage's kernels (vegetation_stage.slang) and the words of their buffers (manual 48, "GPU stage").
namespace jage::vegetation::gpu {

// The grow words: a head of 16, then the type table and 8 words a block (arena slot, chunk slot, block, chunk x and z, terrain slot)
inline constexpr std::uint32_t kGrowBlocks = 0, kGrowQuads = 1, kGrowPlaces = 2, kGrowCodes = 3, kGrowSurface = 4, kGrowTable = 5, kGrowBlockAt = 6;
inline constexpr std::uint32_t kGrowWords = 7, kGrowArena = 8, kGrowCells = 9, kGrowPages = 10, kGrowOut = 11, kGrowHead = 16, kGrowBlockWords = 8;
// The camera list's words: a head of 32, then each block's arena slot, 4 words a key (indices, first index, base vertex, page), 4 words a draw
// (first record, keys, where its keys stand, its range's word) and the draws' keys
inline constexpr std::uint32_t kPassBlocks = 0, kPassPlaces = 1, kPassKeys = 2, kPassFrame = 4, kPassList = 5, kPassClassWords = 6;
inline constexpr std::uint32_t kPassPlacesAt = 7, kPassCountsAt = 8, kPassTotalsAt = 9, kPassWorkWords = 10, kPassRecordWords = 11, kPassDraws = 12;
inline constexpr std::uint32_t kPassArena = 13, kPassBlockAt = 14, kPassKeyAt = 15, kPassDrawAt = 16, kPassWords = 17, kPassArgs = 18, kPassLeans = 19, kPassHead = 32;

// The lean kernel's word (vegetation_lean.slang), the class buffer's words; and the records of the list that get a bend: the vertex stage bends
// the plants past them itself, and the casters
inline constexpr std::uint32_t kLeanWords = 0, kLeanHead = 4, kLeanMost = 1u << 20;

inline constexpr std::uint32_t kPassBoxes = 20, kPassMask = 21;

enum Kernel : std::uint32_t { kGrow, kCount, kScan, kScatter, kHash, kLean, kVisibility, kKernelCount };
inline constexpr const char* kKernelNames[kKernelCount] = {"csVegGrow", "csVegCount", "csVegScan", "csVegScatter", "csVegHash", "csVegLean", "csVegVisibility"};
[[nodiscard]] constexpr const char* kernel_file(std::uint32_t kernel) noexcept { return kernel == kVisibility ? "occlusion.slang" : kernel == kLean ? "vegetation_lean.slang" : "vegetation_stage.slang"; }

struct Kernels {
    struct One {
        shaders::CompileResult result;
        std::vector<rhi::ShaderBinding> bindings;
        std::unique_ptr<rhi::ShaderObject> object;
        rhi::PipelineHandle pipeline;
    };
    rhi::Device* device = nullptr;
    std::array<One, kKernelCount> k{};
    bool built = false, ready = false;
    Kernels() = default;
    Kernels(const Kernels&) = delete;
    Kernels& operator=(const Kernels&) = delete;
    ~Kernels();
};
// Compute writes buffers that draws read, groups of 128 threads with the count's shared memory, and the draws take GPU-written records.
[[nodiscard]] bool capable(const rhi::Capabilities& caps) noexcept;
// Every kernel once (its first use); false with the reason, the stage then stays on the CPU.
[[nodiscard]] bool build(rhi::Device& device, Kernels& kernels, std::string& error);
struct Buffers { rhi::BufferHandle grow, cells, arena, pass, classes, work, records, camera, frame, pyramid; };
// Binds each kernel's buffers by name and dispatches `groups`, or as many as stand at byte `at` of `args`.
void dispatch(rhi::CommandList& list, const Kernels& kernels, Kernel kernel, const Buffers& buffers, std::uint32_t groups, rhi::BufferHandle args = {}, std::uint64_t at = 0);
// jage build's census: the kernels' stages.
void census(renderer::Renderer& renderer);

// Test vectors: hashes of (x, z, place, salt), or the camera fade of records when supplied a frame.
[[nodiscard]] bool probe_on_device(rhi::Device& device, std::span<const std::array<std::uint32_t, 4>> entries, std::vector<std::uint32_t>& out, std::string& error, const CullFrame* frame = nullptr);
// A chunk grown over a slot array made from ground with its remap applied.
[[nodiscard]] bool grow_on_device(rhi::Device& device, const TableBuffer& table, const Ground& ground, std::span<const std::uint32_t> pages, std::uint32_t quads, GrowBlock at, std::vector<Record>& out, std::string& error);

}  // namespace jage::vegetation::gpu
