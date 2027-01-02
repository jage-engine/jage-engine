// source: own, manual 28 "Editor packages"
#include "jage/build/editor_packages.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "package_internal.hpp"

namespace jage::build {
namespace {
std::string folder(bool signing) {
    return platform::join(platform::engine_data_directory(), signing ? "editor-signing" : "editor-authors");
}

std::string fingerprint(const std::string& key) {
    PackKey bytes{};
    return parse_key(key, bytes) ? core::sha256(bytes).hex() : std::string();
}

bool valid_author(std::string_view name) {
    return !name.empty() && name.size() <= 96 && name.front() != ' ' && name.back() != ' ' &&
           std::ranges::all_of(name, [](char c) { return c >= ' ' && c <= '~'; });
}

bool save(bool signing, const std::string& id, const std::string& name, std::span<const std::uint8_t> bytes, std::string& error) {
    const auto dir = folder(signing);
    std::vector<std::uint8_t> data;
    const platform::WipeOnExit clear(data);
    data.reserve(bytes.size() + name.size());
    data.insert(data.end(), bytes.begin(), bytes.end());
    data.insert(data.end(), name.begin(), name.end());
    if (!core::mcp_call() && detail::hex64(id) && platform::create_private_directories(dir) &&
        platform::create_private(platform::join(dir, id), data)) return true;
    error = "Cannot save the editor key in your user folder.";
    return false;
}

bool read(bool signing, const std::string& id, std::string& name, std::string& key, SigningKey* secret = nullptr) {
    if (!detail::hex64(id)) return false;
    const auto dir = folder(signing);
    const platform::EngineRootAccess own(platform::EngineRoot::Preferences, dir, platform::EngineFolderOnly{});
    std::vector<std::uint8_t> data;
    const platform::WipeOnExit clear(data);
    if (!platform::read_key_file(platform::join(dir, id), 160, data)) return false;
    const std::size_t n = secret ? secret->seed.size() : 64;
    if (data.size() <= n) return false;
    if (secret) {
        std::copy_n(data.begin(), n, secret->seed.begin());
        key = secret->public_hex();
    } else key.assign(data.begin(), data.begin() + 64);
    name.assign(reinterpret_cast<const char*>(data.data() + n), data.size() - n);
    return valid_author(name) && fingerprint(key) == id;
}
}  // namespace

bool make_editor_key(const std::string& name, EditorAuthor& out, std::string& error) {
    if (!valid_author(name)) { error = "Use an author name of 1 to 96 printable ASCII characters without outer spaces."; return false; }
    SigningKey key;
    const platform::WipeOnExit clear(key.seed.data(), key.seed.size());
    if (!platform::secure_random(key.seed)) { error = "No secure random source for a new editor key."; return false; }
    out = {name, key.public_hex(), {}};
    out.fingerprint = fingerprint(out.key);
    return save(true, out.fingerprint, name, key.seed, error);
}

bool detail::editor_signing_key(const std::string& id, SigningKey& key, ExportManifest& m, std::string& error) {
    if (m.access != "public" && m.access != "licensed") { error = "Use public or licensed with an editor author key."; return false; }
    if (!core::mcp_call() && read(true, id, m.editor_author, m.editor_key, &key)) return true;
    error = "Use the fingerprint from jage edit extension.keygen in your terminal.";
    return false;
}

bool detail::editor_author(const ExportManifest& m, const EditorPackageChange* install, std::string& error) {
    if (m.editor_key.empty()) return true;
    if (!valid_author(m.editor_author)) { error = "The package needs a printable author name."; return false; }
    const auto id = fingerprint(m.editor_key);
    std::string name, key;
    if (read(false, id, name, key) && key == m.editor_key && name == m.editor_author) return true;
    const std::string identity = m.editor_author + "\nSHA-256 " + id;
    if (!install || !install->confirm || core::mcp_call() || !install->confirm(identity)) {
        error = "Editor author not accepted: " + identity + ". Compare the fingerprint with the author and run jage edit extension.install in a terminal.";
        return false;
    }
    return save(false, id, m.editor_author, {reinterpret_cast<const std::uint8_t*>(m.editor_key.data()), m.editor_key.size()}, error);
}

bool editor_authors(std::vector<EditorAuthor>& out, std::string& error) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_if_there(folder(false), files)) { error = "Cannot read your accepted editor keys."; return false; }
    for (const auto& file : files) {
        EditorAuthor author;
        if (!read(false, file.name, author.name, author.key)) continue;
        author.fingerprint = file.name;
        out.push_back(std::move(author));
    }
    std::ranges::sort(out, {}, &EditorAuthor::fingerprint);
    return true;
}

bool forget_editor_author(const std::string& id, std::string& error) {
    const auto path = platform::join(folder(false), id);
    if (!core::mcp_call() && detail::hex64(id) && platform::exists(path) && platform::remove_file(path)) return true;
    error = "Give the fingerprint of an accepted author from extension.keys.";
    return false;
}
}  // namespace jage::build
