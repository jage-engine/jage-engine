#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"

// The text of a document's files as they stand, so that a save changes only what was edited (manual 11, "What a save leaves alone").
namespace jage::scene::detail {

// What a document holds of a component value: its type's read form, or the value itself where a field of it does not read.
[[nodiscard]] core::json::Value held_form(const schema::Type& type, const core::json::Value& value, std::vector<schema::Issue>& issues);
// An entity's members as a save writes them, without its children.
[[nodiscard]] core::json::Object own_members(const Entity& e);

class FiledText {
public:
    explicit FiledText(std::string_view scene_file);  // the text of scene.json or chunk.json
    FiledText(const FiledText&) = delete;
    FiledText& operator=(const FiledText&) = delete;
    [[nodiscard]] bool usable() const noexcept { return usable_; }  // false: no JSON, or the objects are of another format version
    void add(const std::string& name, std::string text);  // an object file: objects/<id>.json
    // What a save writes: the file's own text where it says the same, else the file's values with what was edited in their place.
    [[nodiscard]] std::string scene_text(const core::json::Value& scene) const;
    [[nodiscard]] std::string object_text(const Document& doc, LocalId root) const;

private:
    struct File { std::string text; core::json::Value value; };
    void index(const core::json::Value& object, const std::string& name);
    [[nodiscard]] core::json::Value object(const Document& doc, LocalId id) const;
    File scene_;
    bool usable_ = false;
    std::map<std::string, File> files_;
    std::unordered_map<std::uint32_t, const core::json::Value*> objects_;  // by id, also those below another
};

}  // namespace jage::scene::detail
