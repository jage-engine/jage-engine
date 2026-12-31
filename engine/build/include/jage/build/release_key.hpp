#pragma once
#include <string>
#include <string_view>

#include "jage/build/build.hpp"

namespace jage::scene {
class Project;
}

// The release key of a project whose player comes from an engine package (manual 28, "A game's own release key"): the first release build makes it, the
// private half lies in a key file of this user outside every project, the public half in project.json.
namespace jage::build {

struct ReleaseKey {
    SigningKey key;
    std::string file;   // the key file
    bool made = false;  // by this call
};

// Where the key files lie: one per project, "<name>-<project id>-<16 digits of the public key>.key", its text the seed as JAGE_BUILD_SIGNING_KEY takes it.
[[nodiscard]] std::string release_key_folder();

// The project's own key: the file of the public half project.json names, or a new pair for a project that names none and has no file here.
[[nodiscard]] bool project_release_key(scene::Project& project, ReleaseKey& out, std::string& error);

// The private half of `public_hex` from the folder, checked against it; false names the file that is missing or wrong. With `project_id` only a file made
// for that project counts, so no project signs with the key of another.
[[nodiscard]] bool find_release_key(std::string_view public_hex, std::string_view project_id, ReleaseKey& out, std::string& error);

// The key of a command that signs again what a build signed: JAGE_BUILD_SIGNING_KEY, else the private half of `public_hex` from the folder, else the
// development key where that is `public_hex`.
[[nodiscard]] bool signing_key_for(std::string_view public_hex, SigningKey& out, std::string& error);

// The key the player of a finished build trusts, which checks of the build take by default: its folder, its bundle or its package (.apk, .aab, .ipa).
[[nodiscard]] std::string key_of_build(std::string_view path);

}  // namespace jage::build
