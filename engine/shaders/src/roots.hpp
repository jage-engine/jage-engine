#pragma once
// The folders a compile reads from (manual 07, "Shader roots"); header only, so the pipeline and the Slang boundary share it.
#include <cctype>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/file.hpp"

namespace jage::shaders {

class ShaderRoots {
public:
    ShaderRoots() = default;
    explicit ShaderRoots(const std::vector<std::string>& folders, bool project = false) : project_(project) {
        for (const std::string& f : folders) {
            if (f.empty()) continue;
            const std::string written = absolute(f);
            const std::string real = platform::resolved_path(written);
            written_.push_back(written);
            resolved_.push_back(real.empty() ? written : platform::normalize_as_used(real));
        }
    }

    // Whether `path` lies below a root as written, and its existing part with every link and junction resolved does too.
    [[nodiscard]] bool holds(std::string_view path) const {
        const std::string file = absolute(path);
        if (!below_any(file, written_) && !below_any(file, resolved_)) return false;
        std::string at = file;
        while (!platform::exists(at) && !platform::is_link(at)) {
            const std::string up = platform::normalize_as_used(platform::parent_path(at));
            if (up.empty() || up == at || up == ".") return false;
            at = up;
        }
        for (const std::string& w : written_)
            if (below(file, w) && w.size() > at.size() && below(w, at)) return true;  // the root itself is missing: nothing below it exists
        if (const auto known = answers_.find(at); known != answers_.end()) return known->second;
        bool inside = !platform::read_only_root(at).empty();  // a mounted tree holds no links
        if (!inside) {
            const std::string real = platform::resolved_path(at);
            inside = !real.empty() && below_any(platform::normalize_as_used(real), resolved_);
        }
        answers_.emplace(at, inside);
        return inside;
    }

    [[nodiscard]] bool project() const noexcept { return project_; }  // the project is one of the roots
    [[nodiscard]] bool same_folders(const ShaderRoots& o) const { return project_ == o.project_ && written_ == o.written_ && resolved_ == o.resolved_; }

private:
    // The path a compile opens: a backslash separates in a Windows path alone.
    static std::string absolute(std::string_view p) {
        if (platform::is_absolute(p)) return platform::normalize_as_used(p);
        return platform::is_absolute(p, platform::PathForm::Windows) ? platform::normalize(p) : platform::normalize_as_used(platform::join(platform::current_directory(), p));
    }
    static bool same(char a, char b) {
#if defined(_WIN32)
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
#else
        return a == b;
#endif
    }
    static bool below(std::string_view file, std::string_view root) {
        if (root.empty() || file.size() < root.size()) return false;
        for (std::size_t i = 0; i < root.size(); ++i)
            if (!same(file[i], root[i])) return false;
        return file.size() == root.size() || root.back() == '/' || file[root.size()] == '/';
    }
    static bool below_any(std::string_view file, const std::vector<std::string>& roots) {
        for (const std::string& r : roots)
            if (below(file, r)) return true;
        return false;
    }
    std::vector<std::string> written_, resolved_;
    bool project_ = false;
    mutable std::map<std::string, bool> answers_;  // by existing path, for one compile on one thread
};

}  // namespace jage::shaders
