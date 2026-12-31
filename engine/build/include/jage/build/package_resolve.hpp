#pragma once
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/packages.hpp"

namespace jage::build {

// One version of a package that a feed offers, as its index says (manual 45, "The resolver").
struct PackageCandidate {
    assets::LockedPackage package;  // source "feed", with class, location, file, sha256, size, tree, prefix, engine and dependencies
    std::string yanked;             // the reason; empty when not yanked
    bool class_held = true;         // whether the user holds the class the version is offered in
    std::string origin;             // the feed's feed_location() where it differs from package.location (a folder outside the repository); empty: package.location
};

// One row of project.json's dependencies; a git or path row carries the locked form of what its folder holds.
struct PackageRoot {
    std::string name, source;  // source: range, git or path
    assets::PackageRange range;
    std::string feed, prefix;  // feed: the pinned feed's feed_location()
    std::vector<std::string> overrides;
    assets::LockedPackage fixed;
};

struct ResolveInput {
    std::vector<PackageRoot> roots;
    std::string roots_hash;
    assets::PackageEngine engine;
    std::vector<PackageCandidate> index;
    const assets::PackageLock* previous = nullptr;
    // names whose previous choice is dropped for the newest candidate the current requirements allow
    std::vector<std::string> update;
    std::map<std::string, std::string> exact;  // a name of `update` with the one version it takes (update --to)
    // the top folders of the game's own assets: a package prefix equal to one needs a declared override there
    std::vector<std::string> game_folders;
};

// The pure resolver: one version per name, the highest lower bound wins, upper bounds, engine ranges and layouts refuse.
// The result is a function of its inputs alone: no file, no network, no clock, and an index in any order gives the same lock.
[[nodiscard]] bool resolve_packages(const ResolveInput& input, assets::PackageLock& lock, std::string& refusal);

// `jage package` (manual 45).
int package_command(std::span<const std::string_view> args);
// `jage package <args> --json` in this process with nothing on stdout: exit 0 with its JSON value in `out`, 1 (a refusal) or 2 (a usage error) with the sentence.
int package_command_json(std::span<const std::string> args, core::json::Value& out, std::string& sentence);

}  // namespace jage::build
