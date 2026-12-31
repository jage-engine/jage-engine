#pragma once
#include <string>
#include <string_view>

// A part of the installed engine that is fetched when something first needs it (manual 01, "Engine parts"). The program sets how: a command
// fetches and waits, the editor asks on its own thread; a player sets nothing.
namespace jage::core {

struct EnginePartProvider {
    bool (*lacks)(std::string_view part) = nullptr;
    bool (*fetch)(std::string_view part, std::string& error) = nullptr;
    std::string (*repair)(std::string_view part) = nullptr;
};
void set_engine_part_provider(const EnginePartProvider& provider) noexcept;
// True when the part came: look for it again. False with `error` when this engine lacks it and it did not come, `error` empty when there is nothing to fetch.
[[nodiscard]] bool fetch_engine_part(std::string_view part, std::string& error);
// Whether this engine has a part of that name and does not hold it.
[[nodiscard]] bool lacks_engine_part(std::string_view part);
// What a person does to get the damaged or missing files of a part back.
[[nodiscard]] std::string engine_part_repair(std::string_view part);

}  // namespace jage::core
