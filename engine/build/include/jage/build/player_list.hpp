#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The players of other platforms that belong to this very engine, jage::build (manual 28, "The players of a release"): one release makes them and the
// engine, and the engine's own files name their bytes. Such a player carries no class signature; no other engine takes it.
namespace jage::build {

class ProgressSink;

inline constexpr std::string_view kPlayerList = "share/jage/players.json";

struct ListedPlayer {
    std::string name;            // the platform its package installs: android-arm64-v8a, ios
    std::string platform, abi;   // what jage build --platform takes, and the ABI where a platform has several
    std::string display_name;    // "Android"
    std::string file;            // its archive in the release
    std::string sha256;          // of the archive
    std::string manifest;        // SHA-256 of the manifest inside, which names every file with its own
    std::uint64_t size = 0;      // bytes of the archive
};
struct PlayerList {
    std::string version, commit;  // the engine it belongs to
    std::string address;          // the folder of the release on the web, with its last slash
    std::vector<ListedPlayer> players;
};
// The list in `file`: an empty one where there is no such file, false with the reason for one that does not read or belongs to another engine.
[[nodiscard]] bool read_player_list(const std::string& file, PlayerList& out, std::string& error);
// This engine's own.
[[nodiscard]] bool own_player_list(PlayerList& out, std::string& error);
// A player of this engine put into the list `file`, made when it is missing; a row of the same name is replaced.
[[nodiscard]] bool add_to_player_list(const std::string& file, const ListedPlayer& player, std::string_view address, std::string& error);
// The rows `platform` names: a player by its own name, or every one of a platform with several ABIs that `abis` holds.
[[nodiscard]] std::vector<const ListedPlayer*> listed_players(const PlayerList& list, std::string_view platform, std::span<const std::string> abis);
// "the player for Android phones and tablets of 64 bit", as a message says what a download is.
[[nodiscard]] std::string player_purpose(const ListedPlayer& player);

// While it lives this process fetches the players it lacks also where commands ask first (JAGE_ENGINE_PARTS=ask): a person said yes to the download. Its progress goes to `sink`.
class PlayerLoad {
public:
    explicit PlayerLoad(ProgressSink* sink) noexcept;
    ~PlayerLoad();
    PlayerLoad(const PlayerLoad&) = delete;
    PlayerLoad& operator=(const PlayerLoad&) = delete;
    [[nodiscard]] static const PlayerLoad* current() noexcept;
    ProgressSink* sink;
private:
    PlayerLoad* before_;
};

namespace detail {

// What stands in the place of the signature: the engine the player belongs to, "<version>+<commit>". False for any other signature file.
[[nodiscard]] bool listed_signature(std::string_view signature, std::string& engine);
[[nodiscard]] std::string listed_signature_text();
// The row whose archive has exactly these bytes; hashed only when a row has their size.
[[nodiscard]] const ListedPlayer* player_of_archive(const PlayerList& list, std::span<const std::uint8_t> bytes);
// The list a test puts in the place of the engine's own; empty: the engine's again.
void set_player_list_for_test(const std::string& file);

}  // namespace detail
}  // namespace jage::build
