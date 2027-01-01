#include "device_refusal.hpp"

#include "../d3d12/d3d12_runtime.hpp"

namespace jage::rhi {
namespace {

constexpr std::uint32_t kWindows11 = 22000, kWindowsServer2022 = 20348;

std::string windows_name(std::uint32_t build) {
    return build >= kWindows11 ? "Windows 11" : build >= kWindowsServer2022 ? "Windows Server 2022" : "Windows 10";
}

std::string version(std::uint32_t packed, unsigned shift) { return std::to_string(packed >> shift) + "." + std::to_string(packed & ((1u << shift) - 1)); }

}  // namespace

Direct3DCase direct3d_case(const Direct3DFacts& f) {
    if (f.own_runtime && f.build != 0 && !d3d12_runtime::loader_shortfall(f.build, f.revision).empty()) return Direct3DCase::MissingUpdates;
    if (f.own_runtime && !f.missing_file.empty()) return Direct3DCase::MissingFile;
    if (!f.own_runtime && f.build != 0 && f.build < kWindows11) return Direct3DCase::OldWindows;
    return f.card.empty() ? Direct3DCase::NoCard : Direct3DCase::OldCard;
}

DeviceRefusal direct3d_refusal(const Direct3DFacts& f) {
    const std::string windows = windows_name(f.build);
    switch (direct3d_case(f)) {
        case Direct3DCase::OldWindows:
            return {"DirectX on this computer is too old for this game. You have " + windows + ", the game needs Windows 11. Update to Windows 11, then start the game again.",
                    "DirectX ist auf diesem Computer zu alt für dieses Spiel. Du hast " + windows + ", das Spiel braucht Windows 11. Aktualisiere auf Windows 11 und starte das Spiel dann neu."};
        case Direct3DCase::MissingUpdates:
            return {"DirectX on this computer is too old for this game. Your " + windows + " lacks updates the game needs. Install all updates in Settings under Windows Update, then start the game again.",
                    "DirectX ist auf diesem Computer zu alt für dieses Spiel. Deinem " + windows + " fehlen Updates, die das Spiel braucht. Installiere in den Einstellungen unter Windows Update alle Updates und starte das Spiel dann neu."};
        case Direct3DCase::MissingFile:
            return {"A file of the game is missing: D3D12\\D3D12Core.dll. Install the game again, or let your store check the game's files.",
                    "Eine Datei des Spiels fehlt: D3D12\\D3D12Core.dll. Installiere das Spiel neu oder lass deinen Store die Spieldateien prüfen."};
        case Direct3DCase::OldCard:
            return {"Your graphics card or its driver is too old for this game. You have " + f.card + ", the game needs a card with DirectX 12 and Shader Model 6.6. Install " + (f.own_runtime ? "" : "all Windows updates and ") + "the newest driver from the card's maker. "
                    "If the game still does not start then, the card is too old for it.",
                    "Deine Grafikkarte oder ihr Treiber ist zu alt für dieses Spiel. Du hast " + f.card + ", das Spiel braucht eine Karte mit DirectX 12 und Shader Model 6.6. Installiere " + (f.own_runtime ? "" : "alle Windows-Updates und ") + "den neuesten Treiber vom Hersteller der Karte. "
                    "Startet das Spiel auch dann nicht, ist die Karte zu alt dafür."};
        case Direct3DCase::NoCard: break;
    }
    return {"This computer shows no graphics card with DirectX 12, and the game needs one. If a graphics card is built in, install the newest driver from its maker, then start the game again.",
            "Dieser Computer zeigt keine Grafikkarte mit DirectX 12, und das Spiel braucht eine. Ist eine Grafikkarte eingebaut, installiere den neuesten Treiber von ihrem Hersteller und starte das Spiel dann neu."};
}

std::string direct3d_program_shortfall(const Direct3DFacts& f) {
    switch (direct3d_case(f)) {
        case Direct3DCase::MissingUpdates: return d3d12_runtime::loader_shortfall(f.build, f.revision);
        case Direct3DCase::MissingFile: return f.missing_file + " is missing: the game's folder is incomplete; install it again or let its store verify its files";
        case Direct3DCase::OldWindows:
            return "this program brings no Direct3D 12 runtime, and Windows has one with Shader Model 6.6 from Windows 11 (build " + std::to_string(kWindows11) + ") on; a game built with \"Also run on Windows 10\" brings one";
        case Direct3DCase::OldCard:
        case Direct3DCase::NoCard: break;
    }
    return {};
}

std::string direct3d_facts_text(const Direct3DFacts& f) {
    std::string out = f.build == 0 ? std::string("Windows build unknown") : "Windows build " + std::to_string(f.build) + "." + std::to_string(f.revision);
    if (!f.own_runtime) out += ", no Direct3D 12 runtime with the program";
    else if (!f.missing_file.empty()) out += ", " + f.missing_file + " is missing";
    else out += ", Direct3D 12 runtime " + std::to_string(d3d12_runtime::kSdkVersion) + " with the program";
    out += f.card.empty() ? std::string(", no graphics card") : ", " + f.card;
    if (!f.card_error.empty()) out += " gives no device at feature level 12_0 (" + f.card_error + ")";
    if (f.shader_model != 0) out += ", Shader Model " + version(f.shader_model, 4) + " of 6.6, resource binding tier " + std::to_string(f.binding_tier) + " of 3";
    return out;
}

DeviceRefusal vulkan_refusal(const VulkanFacts& f) {
    constexpr const char* english = "for AMD and Intel the package mesa-vulkan-drivers or vulkan-radeon, for NVIDIA its own driver.";
    constexpr const char* german = "für AMD und Intel das Paket mesa-vulkan-drivers oder vulkan-radeon, für NVIDIA den eigenen Treiber.";
    if (!f.loader)
        return {"Vulkan is not installed on this computer, and the game needs Vulkan 1.3. Install the current Vulkan driver of your graphics card: " + std::string(english),
                "Auf diesem Computer ist Vulkan nicht installiert, und das Spiel braucht Vulkan 1.3. Installiere den aktuellen Vulkan-Treiber deiner Grafikkarte: " + std::string(german)};
    if (!f.device)
        return {"No Vulkan driver on this computer finds a graphics card, and the game needs one with Vulkan 1.3. Install the current driver of your graphics card: " + std::string(english),
                "Kein Vulkan-Treiber auf diesem Computer findet eine Grafikkarte, und das Spiel braucht eine mit Vulkan 1.3. Installiere den aktuellen Treiber deiner Grafikkarte: " + std::string(german)};
    if (f.api < 0x0103)
        return {"Your graphics card or its driver is too old for this game. You have " + f.card + " with Vulkan " + version(f.api, 8) + ", the game needs Vulkan 1.3. Install the newest driver of your graphics card: " + english +
                    " If the game still does not start then, the card is too old for it.",
                "Deine Grafikkarte oder ihr Treiber ist zu alt für dieses Spiel. Du hast " + f.card + " mit Vulkan " + version(f.api, 8) + ", das Spiel braucht Vulkan 1.3. Installiere den neuesten Treiber deiner Grafikkarte: " + german +
                    " Startet das Spiel auch dann nicht, ist die Karte zu alt dafür."};
    return {"The driver of your graphics card refuses this game. You have " + f.card + ", the game needs all of Vulkan 1.3. Install the newest driver of your graphics card: " + english +
                " If the game still does not start then, the card lacks a part the game needs.",
            "Der Treiber deiner Grafikkarte lehnt dieses Spiel ab. Du hast " + f.card + ", das Spiel braucht alles von Vulkan 1.3. Installiere den neuesten Treiber deiner Grafikkarte: " + german +
                " Startet das Spiel auch dann nicht, fehlt der Karte etwas, das das Spiel braucht."};
}

DeviceRefusal metal_refusal(const std::string& card, bool mac) {
    const std::string english = mac ? "this Mac" : "this device", german = mac ? "dieser Mac" : "dieses Gerät";
    const std::string needs = mac ? "a Mac with an M1 chip or newer" : "an iPhone or iPad with an A14 chip or newer", braucht = mac ? "einen Mac mit M1-Chip oder neuer" : "ein iPhone oder iPad mit A14-Chip oder neuer";
    if (card.empty())
        return {"T" + english.substr(1) + " offers no Metal graphics, and the game needs Metal 3: " + needs + ".", "D" + german.substr(1) + " bietet keine Metal-Grafik, und das Spiel braucht Metal 3: " + braucht + "."};
    return {"The graphics of " + english + " are too old for this game. You have " + card + ", the game needs Metal 3: " + needs + ".",
            (mac ? "Die Grafik dieses Macs" : "Die Grafik dieses Geräts") + std::string(" ist zu alt für dieses Spiel. Du hast ") + card + ", das Spiel braucht Metal 3: " + braucht + "."};
}

}  // namespace jage::rhi
