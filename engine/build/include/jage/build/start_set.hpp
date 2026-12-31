#pragma once
// What an engine brings of the programs a start needs, in words: start.json beside the compiled shaders (manual 07, "The shaders an engine brings").
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jage::build {

struct StartSet {
    std::string target;                // the shader target of the programs, "metal"
    std::uint64_t programs = 0;        // compiled programs a start of this engine asks for
    std::uint64_t libraries = 0;       // of them with a Metal library beside the text; 0 for every other target
    std::string compiler;              // Apple's compiler that made the libraries
    std::vector<std::string> devices;  // the devices whose tables named the programs
    std::string missing;               // why programs or libraries are not there; empty: nothing is missing
    std::string cure;                  // what a person does about it
};
inline constexpr std::string_view kStartSetFile = "start.json", kStartSetFormat = "jage-start-shaders";

// The one sentence the install, `jage engine module list` and a first start's log say.
[[nodiscard]] std::string start_set_line(const StartSet& set);
[[nodiscard]] std::string start_set_text(const StartSet& set);  // start.json, its member `line` being that sentence
// `folder`/start.json; false without one, or with `why` naming the file where it does not read.
bool read_start_set(std::string_view folder, StartSet& out, std::string* why = nullptr);

}  // namespace jage::build
