#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/scene/project.hpp"

// What the file steps of the Project window share: moves of assets (asset_file_commands.cpp), new documents and their renames.
namespace jage::editor::file_steps {

using Done = std::function<void(Session&, const CommandResult&)>;
using Readers = std::vector<std::pair<std::string, std::string>>;  // a file and what stands in it that a step does not change
using Ask = std::function<bool(const Readers& readers)>;           // true goes on

// A command's answer for work that may go on beside the frame: what it did, or that it runs, and later what it did. A failure that comes later is told here.
[[nodiscard]] CommandResult answer_of(const std::string& title, const std::function<void(Done)>& work);
// Runs a plan as one undo step and tells `done` what it did: `out`, or why it was refused; beside the frame where the session has a window.
void run_plan(Session& s, FilePlan plan, core::json::Object out, Done done, bool beside = true);
// Files from outside copied below assets/ as one step, with the texture sets made of them and of `request.paths`, on the objects the request names.
struct BringIn {
    std::vector<std::string> files;  // full paths; none: what request.paths names is in the project already
    std::string folder;
    bool overwrite = false, rename = false, sets = true;
    TextureSetRequest request;
};
[[nodiscard]] CommandResult bring_in(Session& s, BringIn what, const std::string& title);
// The reason of a refusal in a box: the window's own gesture did nothing, and its person sees why.
bool told(const std::string& title, const CommandResult& r);
[[nodiscard]] bool go_on(const char* title, const char* doing, const Readers& readers);
[[nodiscard]] CommandResult refused_readers(const Readers& broken);
// Two editors on one project: the other one's open scenes and its database would not hear of the step. Empty for the only one.
[[nodiscard]] std::string owned_elsewhere(Session& s);

// The scenes' files a step rewrites itself, by their scene::file_hash: the next save asks nobody about them.
class OwnWrites {
public:
    explicit OwnWrites(std::shared_ptr<const platform::ResolvedRoot> root) : root_(std::move(root)) {}
    void add(std::string before, std::string after, std::uint64_t hash);  // its place below the project before and after the step
    void read(bool forward);              // on the files' thread, once the files are in place
    void note(Session& s, bool forward);  // on the window's thread: reads nothing
private:
    struct File { std::string before, after; std::uint64_t now = 0, was = 0, next = 0; };
    std::shared_ptr<const platform::ResolvedRoot> root_;
    std::vector<File> files_;
    bool read_ = false;
};

// The names and folders of documents.
[[nodiscard]] std::string below_rel(std::string_view folder, std::string_view name);
[[nodiscard]] std::string doc_name_error(std::string_view name);
[[nodiscard]] bool check_writable_project(const Session& s, std::string& error);
[[nodiscard]] bool project_doc_clash(const scene::Project& proj, std::string_view doc_name, std::string_view doc_path, std::string& reason, std::string_view ignore_path = {});
[[nodiscard]] std::string unique_doc_key(const scene::Project& proj, std::string_view base_name, std::string_view ignore_path = {});

}  // namespace jage::editor::file_steps
