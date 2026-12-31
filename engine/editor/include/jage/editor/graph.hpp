#pragma once
#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <memory>
#include <optional>
#include "jage/core/content_hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/scene/commands.hpp"

namespace jage::scene { class UndoEffect; }
namespace jage::editor { class Session; class FilePlan; }

namespace jage::editor::graph {

struct Choice {
    std::string kind, title, category;
};
class Palette {
public:
    using Provider = std::function<std::vector<Choice>(std::string_view context)>;
    [[nodiscard]] bool add(std::string kind, Provider provider);
    [[nodiscard]] std::vector<Choice> choices(std::string_view kind, std::string_view context = {}) const;
private:
    std::map<std::string, Provider, std::less<>> providers_;
};

struct Workspace {
    Palette palette;
    struct Edit {
        std::string path;
        core::ContentHash before, after;
    };
    std::map<std::weak_ptr<scene::UndoEffect>, Edit, std::owner_less<>> files;

};

// Writes the file as one undo step of the command, with `joined` on the active scene, then `rest`; at once when the bytes are the ones it has.
[[nodiscard]] CommandResult save(Session& session, const CommandArgs& a, const std::string& path, std::optional<core::ContentHash> before,
                                 std::string bytes, std::function<CommandResult(Session&)> rest, std::optional<scene::Command> joined = std::nullopt);
[[nodiscard]] bool available(Session& session, bool redo, std::string_view path, core::ContentHash current);
[[nodiscard]] CommandResult restore_file(Session& session, const CommandArgs& a, bool redo, std::string_view path, core::ContentHash current,
                                    std::function<CommandResult(Session&)> rest);

void register_shader_palette(Palette& palette);

}  // namespace jage::editor::graph
