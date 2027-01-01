#pragma once
#include <cstdint>
#include <string>

#include "jage/rhi/rhi.hpp"

// Why a game gets no graphics device, for the person in front of it: one choice per backend from the facts of the machine (manual 26, "Fatal exit").
namespace jage::rhi {

// What the Direct3D 12 start found out about this machine and this program.
struct Direct3DFacts {
    std::uint32_t build = 0, revision = 0;  // of Windows; 0: it did not say
    bool own_runtime = false;               // the program brings D3D12\D3D12Core.dll
    std::string missing_file;               // the path of that file where it is gone
    std::string card;                       // the graphics card's name; empty: Windows lists none
    std::string card_error;                 // what the card answered where it gave no device at feature level 12_0
    std::uint32_t shader_model = 0;         // 0x65 for 6.5; 0: no device was there to ask
    std::uint32_t binding_tier = 0;
};
enum class Direct3DCase : std::uint8_t { OldWindows, MissingUpdates, MissingFile, OldCard, NoCard };
[[nodiscard]] Direct3DCase direct3d_case(const Direct3DFacts& facts);
[[nodiscard]] DeviceRefusal direct3d_refusal(const Direct3DFacts& facts);
// What keeps the program from this Windows before any card is asked: updates, the file or Windows 11; empty where nothing does.
[[nodiscard]] std::string direct3d_program_shortfall(const Direct3DFacts& facts);
// The facts as one line for the log: Windows build, own runtime, card, its error, shader model and binding tier, each with what is needed.
[[nodiscard]] std::string direct3d_facts_text(const Direct3DFacts& facts);

struct VulkanFacts {
    bool loader = false;
    bool device = false;    // an installed driver finds a graphics card
    std::string card;
    std::uint32_t api = 0;  // the driver's Vulkan, 0x0102 for 1.2
};
[[nodiscard]] DeviceRefusal vulkan_refusal(const VulkanFacts& facts);
#if defined(JAGE_RHI_VULKAN)
[[nodiscard]] VulkanFacts vulkan_start_facts();  // asks the loader again
#endif

// `card` empty: the system gives no Metal device; `mac` tells a Mac from an iPhone or iPad.
[[nodiscard]] DeviceRefusal metal_refusal(const std::string& card, bool mac);

}  // namespace jage::rhi
