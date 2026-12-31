#include "jage/build/release_key.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include "jage/build/engine_mark.hpp"
#include "jage/build/player_key.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/scene/project.hpp"

namespace jage::build {
namespace {

constexpr std::string_view kEnding = ".key";
constexpr char kDigits[] = "0123456789abcdef";

bool lower_hex(std::string_view s, std::size_t digits) { return s.size() == digits && s.find_first_not_of(kDigits) == std::string_view::npos; }

// what every key file of this public key ends with
std::string public_ending(std::string_view public_hex) { return "-" + std::string(public_hex.substr(0, 16)) + std::string(kEnding); }

// project.json is no trusted file: an id of another form names no path
std::string id_part(std::string_view id) { return lower_hex(id, 32) ? std::string(id) : core::sha256(id).hex().substr(0, 32); }

std::string name_part(std::string_view name) {
    std::string out;
    for (const char c : name) {
        const bool plain = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (out.size() == 40) break;
        if (plain) out += c;
        else if (!out.empty() && out.back() != '-') out += '-';
    }
    while (out.ends_with('-')) out.pop_back();
    return out.empty() ? "game" : out;
}

// The deepest folder of the path that exists, with its links resolved; empty when an MCP call may look at none of them, the root included.
std::string resolved(std::string_view path) {
    std::string at = platform::normalize(path);
    while (!at.empty()) {
        if (std::string real = platform::resolved_path(at); !real.empty()) return platform::normalize(real);
        std::string above(platform::parent_path(at));
        if (above.size() >= at.size()) break;
        at = std::move(above);
    }
    return {};
}

bool read_key(const std::string& file, SigningKey& key, std::string& error) {
    std::vector<std::uint8_t> bytes;
    std::string text;
    const platform::WipeOnExit wipe_bytes(bytes), wipe_text(text);
    if (!platform::read_key_material("the release key " + file, file, platform::kMaxSecretBytes, bytes, error)) return false;
    if (platform::key_file_text(bytes, text)) {
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
        if (SigningKey::from_hex(text, key)) return true;
    }
    error = "the release key " + file + " is damaged: it holds no 64 hex digits; put your copy of it in its place";
    return false;
}

bool key_files(const std::string& folder, std::string_view part, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    out.clear();
    if (!platform::list_if_there(folder, entries)) { error = "the folder of the release keys " + folder + " cannot be read to its end, so whether it holds this project's key is not known: run this again, and check the disk when it stays"; return false; }
    for (const platform::FileInfo& e : entries)
        if (!e.directory && e.name.ends_with(kEnding) && e.name.find(part) != std::string::npos) out.push_back(platform::join(folder, e.name));
    return true;
}

bool make_key(const std::string& file_start, ReleaseKey& out, std::string& error) {
    if (!platform::secure_random(out.key.seed)) { error = "no secure random source for the project's release key"; return false; }
    const std::string public_hex = out.key.public_hex();
    std::string text;
    const platform::WipeOnExit wipe_text(text);
    text.reserve(out.key.seed.size() * 2 + 1);
    for (const std::uint8_t b : out.key.seed) { text += kDigits[b >> 4]; text += kDigits[b & 15]; }
    text += '\n';
    out.file = file_start + public_ending(public_hex);
    // read back as the next build reads it, and under its name only when whole: a build cut off here leaves no key file
    SigningKey written;
    const platform::WipeOnExit wipe_written(written.seed.data(), written.seed.size());
    const std::string unfinished = platform::temp_sibling(out.file);
    if (!platform::create_private(unfinished, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) {
        error = "cannot write the project's release key " + out.file + " as a file of this user alone";
        return false;
    }
    bool ok = read_key(unfinished, written, error);
    if (ok && written.seed != out.key.seed) { error = "the release key " + out.file + " did not read back as it was written"; ok = false; }
    std::string why;
    if (ok && !platform::rename_new(unfinished, out.file, nullptr, &why)) { error = "cannot name the project's release key: " + why; ok = false; }
    if (!ok) { (void)platform::remove_file(unfinished); return false; }
    if (!platform::sync_directory(platform::parent_path(out.file))) { error = "cannot store the project's release key " + out.file; return false; }
    out.made = true;
    return true;
}

// under the lock: what a build of this project that was cut off left, a key no player trusts
void remove_unfinished(const std::string& folder, std::string_view id) {
    std::vector<platform::FileInfo> entries;
    (void)platform::list_directory(folder, entries);
    for (const platform::FileInfo& e : entries)
        if (!e.directory && e.name.find(id) != std::string::npos && e.name.find(".key.tmp-") != std::string::npos) (void)platform::remove_file(platform::join(folder, e.name));
}

bool on_build_machine() {
    std::string ci;
    return platform::get_env("CI", ci) && !ci.empty() && ci != "0" && ci != "false";
}

}  // namespace

std::string release_key_folder() {
    const std::string data = platform::engine_data_directory();
    return data.empty() ? data : platform::join(data, "release-keys");
}

bool find_release_key(std::string_view public_hex, std::string_view project_id, ReleaseKey& out, std::string& error) {
    const std::string folder = release_key_folder(), shown(public_hex);
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ReleaseKeys, folder, platform::EngineFolderOnly{});
    if (!lower_hex(public_hex, 64)) { error = "the release_key in project.json is no public key of 64 lowercase hex digits: put back the line your first release build wrote, or remove it"; return false; }
    // a project from somebody else that names the key of a game of this user has another id
    const std::string any = public_ending(public_hex), own = project_id.empty() ? any : "-" + id_part(project_id) + any;
    std::vector<std::string> files, others;
    if (!key_files(folder, own, files, error)) return false;
    if (files.empty()) {
        if (!key_files(folder, any, others, error)) return false;
        if (!others.empty()) {
            error = "project.json names the release key " + shown + ", which belongs to another project of yours: remove \"release_key\" from project.json, and the next release build makes this project's own";
            return false;
        }
        error = "the key file of the release key " + shown + " is not on this computer: copy the file whose name ends with " + own.substr(1) + " from your copy, or from the computer that made it, into " + folder +
                ", or set JAGE_BUILD_SIGNING_KEY to its text. If no copy is left, or the project came from somebody else, remove \"release_key\" from project.json: the next release build makes a new key, and games "
                "already given out take no update signed with it";
        return false;
    }
    out.file = files.front();
    if (!read_key(out.file, out.key, error)) return false;
    if (out.key.public_hex() == public_hex) return true;
    platform::secure_zero(out.key.seed.data(), out.key.seed.size());
    error = "the key file " + out.file + " holds another key than its name says: put your copy of the right file in its place";
    return false;
}

bool project_release_key(scene::Project& project, ReleaseKey& out, std::string& error) {
    const std::string folder = release_key_folder();
    if (folder.empty()) { error = "this user has no folder for JAGE's own files, where the project's release key would lie"; return false; }
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ReleaseKeys, folder, platform::EngineFolderOnly{});
    const std::string root = resolved(project.folder()), keys = resolved(folder);
    if (keys == root || keys.starts_with(root + "/")) {
        error = "the project's release key would lie in " + folder + ", inside the project, which others get: name a folder outside it in JAGE_USER_DATA_DIR";
        return false;
    }
    if (!project.release_key().empty()) return find_release_key(project.release_key(), project.id(), out, error);
    if (!platform::create_private_directories(folder)) { error = "cannot make " + folder + " as a folder of this user alone"; return false; }
    {
        // two first builds at once make one key
        platform::FileLock lock;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!lock.acquire(platform::join(folder, "keys.lock"))) {
            if (std::chrono::steady_clock::now() >= until) { error = "another build holds " + folder + "/keys.lock: run this again when it has ended"; return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        const std::string id = "-" + id_part(project.id()) + "-";
        remove_unfinished(folder, id);
        std::vector<std::string> files;
        if (!key_files(folder, id, files, error)) return false;
        if (files.size() > 1) {
            error = folder + " holds " + std::to_string(files.size()) + " release keys of this project, and project.json names none: move the ones no game was given out with to another folder";
            return false;
        }
        if (files.size() == 1) {
            out.file = files.front();
            if (!read_key(out.file, out.key, error)) {
                error += ". If no game was given out with this key, delete the file: the next release build makes a new one";
                return false;
            }
            if (!out.file.ends_with(public_ending(out.key.public_hex()))) { error = "the key file " + out.file + " holds another key than its name says: put your copy of the right file in its place"; return false; }
        } else {
            if (on_build_machine()) {
                error = "a release build makes the project's key once, and a build machine (CI is set) would lose it: make the first release build on your computer, then set JAGE_BUILD_SIGNING_KEY here to the text of its key file";
                return false;
            }
            if (!make_key(platform::join(folder, name_part(project.name()) + id.substr(0, id.size() - 1)), out, error)) return false;
        }
    }
    const std::string public_hex = out.key.public_hex();
    if (!project.give_release_key(public_hex, error)) return false;
    if (project.release_key() == public_hex) return true;
    out = {};
    return find_release_key(project.release_key(), project.id(), out, error);
}

bool signing_key_for(std::string_view public_hex, SigningKey& out, std::string& error) {
    std::string seed;
    const platform::WipeOnExit wipe_seed(seed);
    if (platform::get_env("JAGE_BUILD_SIGNING_KEY", seed)) {
        if (SigningKey::from_hex(seed, out)) return true;
        error = "JAGE_BUILD_SIGNING_KEY is 64 hex digits";
        return false;
    }
    out = SigningKey::development();
    if (out.public_hex() == public_hex) return true;
    ReleaseKey own;
    const platform::WipeOnExit wipe_own(own.key.seed.data(), own.key.seed.size());
    if (!find_release_key(public_hex, {}, own, error)) return false;
    out = own.key;
    return true;
}

std::string key_of_build(std::string_view path) {
    if (platform::is_directory(path)) return trusted_manifest_key(path);
    GameInfo info;
    std::string ignored;
    return read_game_info(path, info, ignored) && !info.release_key.empty() ? info.release_key : trusted_manifest_key();
}

}  // namespace jage::build
