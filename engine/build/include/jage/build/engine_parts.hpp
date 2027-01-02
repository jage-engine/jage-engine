#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"

// The parts of an installed engine beyond its core: listed, fetched once, removed (manual 01, "Engine parts").
namespace jage::build {

struct EnginePart {
    std::string name;
    std::uint64_t download = 0, bytes = 0;  // its archive and its files
    bool installed = false;
};
// The installed engine `commit` names (a prefix); empty: the one this jage runs from when a package installed it, else the current one.
[[nodiscard]] bool find_engine(std::string_view home, std::string_view commit, InstalledEngine& out, std::string& error);
// The components of an installed engine beyond the core, in name order; an engine of one package has none.
[[nodiscard]] std::vector<EnginePart> engine_parts(const InstalledEngine& x);
// What a part is, in one phrase: "the .NET SDK, which compiles C#"; the name itself for one this engine does not know.
[[nodiscard]] std::string_view engine_part_purpose(std::string_view part) noexcept;
// "100.4 MB" of 10^6 bytes, as a download shows its size.
[[nodiscard]] std::string download_size(std::uint64_t bytes);

struct EnginePartOptions {
    std::string home;                  // empty: the package home
    std::string commit;                // an installed engine (a prefix); empty: the running engine, else the current one
    std::string part;
    std::string archive;               // a part's archive or a full package; empty: from a feed
    std::vector<FeedSource> sources;   // asked in this order; empty: another installed engine with the same files, the feed the engine came from, the configured feeds
    bool remember = false;             // the one source of `sources` is where this engine's parts come from from now on, its access file with it
    ProgressSink* progress = nullptr;
};
struct EnginePartResult {
    InstalledEngine engine;
    EnginePart part;
    std::string from;      // the feed, the archive or the installed engine it came from; empty: it was there
};
// Fetches one part and moves it into the installed engine, each file checked against the engine's signed manifest first; a damaged one is replaced, one that is whole stays.
[[nodiscard]] bool install_engine_part(const EnginePartOptions& o, EnginePartResult& out, std::string& error);
[[nodiscard]] bool remove_engine_part(std::string_view home, std::string_view commit, std::string_view part, EnginePartResult& out, std::string& error);
// The engine this jage runs from when a package installed it and it lacks `part`; false when there is nothing to fetch.
[[nodiscard]] bool running_engine_lacks(std::string_view part, EnginePart& out);
[[nodiscard]] bool running_engine_lacks(std::string_view part);
// Whether that engine came in parts and holds `part`.
[[nodiscard]] bool running_engine_has(std::string_view part);
// The provider a command sets with core::set_engine_part_provider: names the part, what it is and its download size on the diagnostic line, then fetches it once;
// a second need of a part that did not come gets the first answer again.
[[nodiscard]] bool fetch_part_for_command(std::string_view part, std::string& error);
// What gets the files of a part of the running engine back: the part fetched again, or a new download of the app whose signature keeps the engine as it is.
[[nodiscard]] std::string part_repair(std::string_view part);
// The line a program shows before it fetches: "this engine lacks its part dotnet (the .NET SDK, which compiles a project's C#), a download of 100.4 MB".
[[nodiscard]] std::string missing_part_text(const EnginePart& part);
[[nodiscard]] std::string missing_part_text(std::string_view part, std::string_view purpose, std::uint64_t download);
// The part such a line names, anywhere in a text; empty when there is none.
[[nodiscard]] std::string missing_part_of(std::string_view text);
// Set to "ask", the commands fetch nothing by themselves: they end with that line and the command that fetches the part. The editor sets it for its children.
inline constexpr std::string_view kEnginePartsVariable = "JAGE_ENGINE_PARTS";

}  // namespace jage::build
