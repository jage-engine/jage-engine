#pragma once
// The programs a start of this engine asks for, named by the renderer itself on the device tables and compiled into the folders an engine brings
// (manual 07, "The shaders an engine brings").
#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/start_set.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::player {

// What a renderer's views compile as they open, those of the program's registered views too (DeriveViewShaders).
[[nodiscard]] std::vector<shaders::CompileRequest> programs_of_views(renderer::Renderer& renderer, rhi::Device& device);

struct StartProgram {
    std::uint64_t key = 0;
    std::string request;  // shaders::request_line of the first ask
};
struct StartShadersDesc {
    std::vector<rhi::DeviceTable> devices;  // of one shader code
    std::vector<std::string> projects;      // whose materials and settings a start draws with, too: the templates' folders; nothing below them is written
    unsigned threads = 0;                   // at most so many at once; 0: the machine's
};
// Runs a start on a null device that answers as each device does, in every quality tier, and compiles what it asks into the shader cache.
// The programs by key; false with an error naming the first program that does not compile.
[[nodiscard]] bool compile_start_programs(const StartShadersDesc& desc, std::vector<StartProgram>& out, std::string& error);

// The folders `jage start-shaders` is given; only `out` and `cache` always are.
struct StartFolders { std::string out, cache, metal_out, metal_set; };
// Why it writes and removes nothing there: one folder given twice, or a file of another origin under a name it writes. Empty: it may.
[[nodiscard]] std::string start_folders_refusal(const StartFolders& folders);
// Removes the entries of earlier runs from `folder`: files named by 16 lower-case hex digits and .bin that `keep` does not hold, no link and no other file.
[[nodiscard]] bool remove_old_programs(std::string_view folder, const std::set<std::string>& keep, std::string& error);

// The words for `compiled` programs this machine compiled because the engine did not bring them, and in what `device` is another than the devices
// of the engine's tables. Empty for none.
[[nodiscard]] std::string own_programs_line(std::uint64_t compiled, const rhi::Device& device);
// The same for the shaders the system compiled from Metal text because no library lies beside it. Empty on another backend.
[[nodiscard]] std::string own_libraries_line(std::uint64_t from_text, const rhi::Device& device);
// Emits both for what came since the last call. It reads the engine's folder: on a loading thread.
void log_own_shaders(const rhi::Device& device);

}  // namespace jage::player
