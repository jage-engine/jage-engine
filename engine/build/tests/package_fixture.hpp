#pragma once
// Project packages packed and published into folder feeds for the package tests (manual 45, "Feeds").
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/package_archive.hpp"
#include "jage/build/package_feed.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace package_fixture {
namespace b = jage::build;
namespace p = jage::platform;

inline bool write(const std::string& file, std::string_view text) { return p::create_directories(std::string(p::parent_path(file))) && p::write_text(file, text); }

struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { if (had_) (void)p::set_env(name_, before_); else (void)p::unset_env(name_); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

// The published development seed of a project package class.
inline std::string development_seed(std::string_view access) {
    return jage::core::sha256("JAGE development project package key of the " + std::string(access) + " class; published in the engine source").hex();
}

// A package folder of one asset whose text is `note`, with dependencies as a JSON array, packed into <dir>/<name>-<version>.jagepackage
// for the class `access` with `seed` (empty: the public class's development seed).
inline std::string pack(const std::string& dir, const std::string& name, const std::string& version, std::string_view dependencies = "[]", std::string_view note = {},
                        std::string_view access = "public", std::string_view seed = {}) {
    const std::string folder = p::join(dir, "src/" + name + "-" + version);
    const std::string text = R"({"name":")" + name + R"(","version":")" + version + R"(","licence":"MIT","description":"the package )" + name +
                             R"(","assets":"assets","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}},"dependencies":)" + std::string(dependencies) + "}";
    JAGE_CHECK(write(p::join(folder, "package.json"), text));
    JAGE_CHECK(write(p::join(folder, "assets/" + name + "/note.txt"), note.empty() ? name + " " + version : std::string(note)));
    b::PackagePackOptions o;
    o.folder = folder;
    o.out = p::join(dir, name + "-" + version + std::string(b::kArchiveNames.package_ending));
    o.access = std::string(access);
    o.signing_key = seed.empty() ? development_seed("public") : std::string(seed);
    b::PackagePackResult r;
    std::string error;
    const bool packed = b::pack_package(o, r, error);
    if (!packed) std::printf("    pack %s %s: %s\n", name.c_str(), version.c_str(), error.c_str());
    JAGE_CHECK(packed);
    return o.out;
}

inline bool publish(const std::string& feed, std::initializer_list<std::string> archives, const std::string& home, std::string* error_out = nullptr) {
    const std::vector<std::string> list(archives);
    b::PublishResult r;
    std::string error;
    const bool ok = b::publish_packages(feed, list, {}, home, r, error);
    if (error_out != nullptr) *error_out = error;
    else if (!ok) std::printf("    publish: %s\n", error.c_str());
    return ok;
}

// The jage binary with these variables; its output and exit code.
inline p::ProcessResult cli(std::initializer_list<std::string_view> args, const std::vector<std::pair<std::string, std::string>>& environment) {
    const std::vector<std::string_view> list(args);
    p::ProcessResult r;
    if (!p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, list, r, {}, environment)) r.exit_code = -1;
    return r;
}
inline bool has(const std::string& text, std::string_view what) {
    if (text.find(what) != std::string::npos) return true;
    std::printf("    expected \"%s\" in: %s\n", std::string(what).c_str(), text.c_str());
    return false;
}
}  // namespace package_fixture
