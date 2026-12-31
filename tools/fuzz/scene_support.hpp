#pragma once
// Scene documents on disk for the scene harnesses: an input is scene.json and up to eight object files, divided by NUL bytes (JSON has none).
#include <string>
#include <string_view>
#include <vector>

#include "fuzz.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"

namespace jage::fuzz::scene_support {

inline constexpr std::size_t kMaxObjects = 8;

// Writes the parts of `input` as <folder>/scene.json and <folder>/objects/o<i>.json, the folder emptied first.
inline void write_document(std::span<const std::uint8_t> input, const std::string& folder) {
    (void)platform::remove_directory(folder);
    (void)platform::create_directories(platform::join(folder, "objects"));
    std::size_t begin = 0, index = 0;
    for (std::size_t i = 0; i <= input.size() && index <= kMaxObjects; ++i) {
        if (i != input.size() && input[i] != 0) continue;
        const std::span<const std::uint8_t> part = input.subspan(begin, i - begin);
        (void)platform::write_file(index == 0 ? platform::join(folder, "scene.json") : platform::join(platform::join(folder, "objects"), "o" + std::to_string(index - 1) + ".json"), part);
        begin = i + 1;
        ++index;
    }
}

// The parts of a document the engine wrote, joined the way write_document reads them.
inline Bytes read_document(const std::string& folder) {
    Bytes out;
    std::string text;
    if (platform::read_text(platform::join(folder, "scene.json"), text)) out.insert(out.end(), text.begin(), text.end());
    std::vector<platform::FileInfo> files;
    (void)platform::list_directory(platform::join(folder, "objects"), files);
    std::size_t count = 0;
    for (const platform::FileInfo& fi : files) {
        if (fi.directory || count >= kMaxObjects || !platform::read_text(platform::join(platform::join(folder, "objects"), fi.name), text)) continue;
        out.push_back(0);
        out.insert(out.end(), text.begin(), text.end());
        ++count;
    }
    return out;
}

// What a loaded document promises its callers: every parent and child it names exists, and a child names its parent back.
inline void require_consistent(const scene::Document& doc) {
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        JAGE_FUZZ_REQUIRE(e != nullptr && e->id == id);
        if (e->parent.valid()) JAGE_FUZZ_REQUIRE(doc.find(e->parent) != nullptr);
        for (const scene::LocalId child : e->children) {
            const scene::Entity* c = doc.find(child);
            JAGE_FUZZ_REQUIRE(c != nullptr && c->parent == id);
        }
    }
}

}  // namespace jage::fuzz::scene_support
