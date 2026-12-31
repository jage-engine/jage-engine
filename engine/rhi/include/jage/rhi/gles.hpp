#pragma once
// The texture-slot and record-texture contract between the `glsl-es` shader target and the GL device (manual 08, "OpenGL ES device").
#include <cstdint>
#include <string>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi::gles {

// ShaderBinding::set of a GL program's bindings: the parameter block (slot: the RHI slot) or the engine tables (slot: one of the table slots below).
constexpr std::uint32_t kParameterSet = 0, kTableSet = 1;
// kTableSet, BindingKind::Texture: the slot arrays by sampler type (size: the array's length) and the record textures `usampler2D gRecords[2]`.
constexpr std::uint32_t kSlots2D = 0, kSlotsCube = 1, kSlotsArray = 2, kSlots3D = 3, kRecords = 4;
constexpr std::uint32_t kSlotTypes = 4;
// kTableSet, BindingKind::ConstantBuffer: `JageSlotMap { uvec4 entries[68]; }` and `JageRecordMap { uvec4 slots[12]; }`.
constexpr std::uint32_t kSlotMapBlock = 0, kRecordMapBlock = 1;

constexpr std::uint32_t kRecordUnits = 2;   // texture units of the records, assigned first
constexpr std::uint32_t kSlotUnits = 14;    // the slot arrays' units beside them, of the 16 every OpenGL ES stage has
constexpr std::uint32_t kGlobalHandles = 256;  // global table indices the slot map holds: the device's bindless_global
constexpr std::uint32_t kWindowSlots = 16;    // private entries of a bindless window the slot map holds: a window's material textures
constexpr std::uint32_t kSlotMapEntries = kGlobalHandles + kWindowSlots;  // 272: the global handles, then the selected window's entries
constexpr std::uint32_t kSlotMapBytes = kSlotMapEntries * 4;
constexpr std::uint32_t kRecordMapBytes = kMaxParameterBuffers * 16;
constexpr std::uint32_t kRecordWidth = 2048;   // RGBA32UI texels a record row, 16 bytes each
constexpr std::uint32_t kRecordTexelBytes = 16;

// A slot map entry: 0 reads white without a fetch, v >= 1 is unit v - 1 of the texture's own type array.
[[nodiscard]] constexpr std::uint32_t slot_map_entry(std::uint32_t ordinal) noexcept { return ordinal + 1; }
// The slot map entry of a table index: a global handle's own, a window handle's 256 + (h & 15), kSlotMapEntries (reads 0) past the table.
[[nodiscard]] constexpr std::uint32_t slot_map_index(std::uint32_t index) noexcept {
    return index < kGlobalHandles ? index : index < kBindlessTableTextures ? kGlobalHandles + (index & (kWindowSlots - 1u)) : kSlotMapEntries;
}
// The window of a table index on a texture slots device: 16 handles from 256; kBindlessGlobalWindow for a global one.
[[nodiscard]] constexpr std::uint32_t slot_window(std::uint32_t index) noexcept { return index < kGlobalHandles ? kBindlessGlobalWindow : (index - kGlobalHandles) / kWindowSlots; }
// A record map entry for a storage slot: the record unit (0 or 1) and the first texel; a read of byte b is texel first + b / 16 at (t % 2048, t / 2048).
struct RecordMapEntry {
    std::uint32_t unit = 0, first_texel = 0, pad0 = 0, pad1 = 0;
    friend bool operator==(const RecordMapEntry&, const RecordMapEntry&) = default;
};
static_assert(sizeof(RecordMapEntry) == 16);

// What the GL device's replay did for draws, per submission and per render pass (manual 08, "Binding counts").
struct BindingCounts {
    std::uint64_t unit_binds = 0;         // texture binds on draw units, a pass start's white rebinds and the clears of left-out units included
    std::uint64_t sampler_binds = 0;
    std::uint64_t slot_map_writes = 0;    // JageSlotMap ranges written into the stream
    std::uint64_t record_map_writes = 0;  // JageRecordMap ranges written into the stream
    std::uint64_t program_binds = 0;
    std::uint64_t draws = 0;
};
struct PassBindingCounts { std::string pass; BindingCounts counts; };
// The counts of the graphics submission `fence` once it completed; false before, for an unknown fence and on other backends.
[[nodiscard]] bool binding_counts(const Device& device, std::uint64_t fence, BindingCounts& out, std::vector<PassBindingCounts>* by_pass = nullptr);
// The counts of every submission of the device frame `frame` (Device::frame_index at submit) once all completed; false before and elsewhere.
[[nodiscard]] bool frame_binding_counts(const Device& device, std::uint64_t frame, BindingCounts& out, std::vector<PassBindingCounts>* by_pass = nullptr);
// The sentence of the first program of a gl32 device that did not link from text since it started; empty when none and on every other device.
[[nodiscard]] std::string indexed_form_failure(const Device& device);

}  // namespace jage::rhi::gles
