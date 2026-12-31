#include "standing.hpp"

#include <algorithm>

#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/natural.hpp"
#include "jage/text/unicode.hpp"

namespace jage::assets {
namespace {
std::pair<std::string_view, std::string_view> split(std::string_view path) noexcept {
    const std::size_t cut = path.rfind('/');
    return cut == std::string_view::npos ? std::pair(std::string_view(), path) : std::pair(path.substr(0, cut), path.substr(cut + 1));
}
}  // namespace

bool Standing::Folder::may_hold(std::string_view name) const { return there && (!read || std::ranges::binary_search(names, name) || std::ranges::find(unseen, name) != unseen.end()); }

bool Standing::holds(std::string_view path) {
    std::string at, full, error;
    if (platform::is_absolute(path, platform::PathForm::Windows) || !platform::fold_relative(path, at, error)) return false;
    // a mount lists no folder on the disk: it is asked for the path
    if (platform::detail::mounted(platform::join(root.as_given(), "assets/" + at))) return project_file(root, at, full, error) && platform::exists(full);
    const auto [above, name] = split(at);
    return folder(above).may_hold(name);
}

bool Standing::holds_one(std::string_view path) {
    std::string full, error;
    for (std::string_view at = path; !at.empty(); at = split(at).first) {
        const std::string_view above = split(at).first;
        if (folders.contains(above) || !project_file(root, at, full, error) || platform::exists(full)) break;
        // a folder that can be entered says it: one that cannot be hides its files
        if (platform::exists(platform::join(platform::parent_path(full), "."))) return false;
    }
    return holds(path);
}

bool Standing::answers(std::string_view path, File& file) {
    const auto [above, name] = split(path);
    auto at = places.find(above);
    if (at == places.end()) {
        std::string full, error;
        if (!root.inside(above.empty() ? std::string("assets") : "assets/" + std::string(above), full, error) || platform::detail::mounted(full) || !platform::is_directory(full)) full.clear();
        at = places.emplace(std::string(above), std::move(full)).first;
    }
    platform::FileIdentity id;
    // a volume without a place of 64 bits for the file answers 0 or all ones
    if (at->second.empty() || !platform::file_identity(platform::join(at->second, name), id) || id.file == 0 || id.file == ~std::uint64_t{0}) return false;
    file = {id.volume, id.file};
    return true;
}

bool Standing::apart(std::string_view path, std::string_view other) {
    if (holds(path)) return true;
    File own, its;
    return answers(path, own) && !(answers(other, its) && its == own);
}

const Standing::Folder& Standing::folder(std::string_view path) {
    if (const auto known = folders.find(path); known != folders.end()) return known->second;
    Folder f;
    std::string error;
    if (path.empty()) {
        platform::PathRefusal why = platform::PathRefusal::None;
        f.there = root.inside("assets", f.dir, error, platform::FolderItself::Refused, &why) || why != platform::PathRefusal::Leaves;
    } else {
        const auto [parent, name] = split(path);
        const Folder& above = folder(parent);
        f.there = above.may_hold(name);
        if (f.there && above.read && std::ranges::find(above.unseen, name) == above.unseen.end()) f.dir = platform::join(above.dir, name);
    }
    if (f.there && !f.dir.empty()) {
        std::vector<platform::FileInfo> listed;
        // a folder that may be listed and not entered lists nothing
        f.read = platform::list_directory(f.dir, listed, &f.unseen) && (!listed.empty() || platform::exists(platform::join(f.dir, ".")));
        f.there = f.read || platform::is_directory(f.dir);
        for (platform::FileInfo& x : listed) {
            // as in the walk: a link out of the project is no source
            if (std::string full; x.link && !root.inside("assets/" + (path.empty() ? x.name : std::string(path) + "/" + x.name), full, error)) continue;
            f.names.push_back(std::move(x.name));
        }
    }
    return folders.emplace(std::string(path), std::move(f)).first->second;
}

std::uint64_t spelling(std::string_view path) {
    std::uint64_t h = 14695981039346656037u;
    const auto mix = [&h](std::string_view bytes) {
        for (const char c : bytes) h = (h ^ static_cast<unsigned char>(c >= 'A' && c <= 'Z' ? c | 0x20 : c)) * 1099511628211u;
    };
    if (std::ranges::all_of(path, [](char c) { return static_cast<unsigned char>(c) < 0x80; })) { mix(path); return h; }
    std::vector<char32_t> points;
    text::utf8_decode(text::nfd(path), points);
    std::string one;
    for (const char32_t c : points) {
        one.clear();
        text::utf8_append(one, c);
        const std::string folded = text::fold_for_search(one);
        mix(folded.empty() ? one : folded);  // the search leaves accents out, a name does not
        if (c >= 0x80 && !folded.empty() && static_cast<unsigned char>(folded.front()) < 0x80) mix("\x01");
    }
    return h;
}

}  // namespace jage::assets
