// Resolved roots (manual 04, "Resolved roots"): one holder per root, the retry once on a root refusal.
#include "jage/platform/resolved_root.hpp"

#include <utility>

namespace jage::platform {
namespace {

PathRefusal root_class(RootState s) noexcept { return s == RootState::Missing ? PathRefusal::RootMissing : PathRefusal::RootUnresolved; }

std::string root_error(std::string_view relative, std::string_view given, RootState s) {
    std::string out = "path " + detail::quoted(relative) + ": its root " + detail::quoted(given) + " ";
    out += s == RootState::Missing ? "does not exist" : "cannot be resolved: it is there and does not resolve, or the system cannot hold its name";
    return out;
}

}  // namespace

ResolvedRoot::ResolvedRoot(std::string folder_as_given) : given_(std::move(folder_as_given)) {
    if (given_.empty()) state_ = RootState::Missing;
}

ResolvedRoot::ResolvedRoot(std::shared_ptr<const ResolvedRoot> parent, std::string part)
    : given_(parent != nullptr ? join(parent->as_given(), part) : std::string()), parent_(std::move(parent)), part_(std::move(part)) {
    if (parent_ == nullptr) state_ = RootState::Missing;
}

bool ResolvedRoot::write_file(std::string_view relative, std::span<const std::uint8_t> data, std::string& full, std::string& error, bool make_folders, PathRefusal* why) const {
    if (!inside(relative, full, error, FolderItself::Refused, why)) return false;
    if (detail::mounted(full)) {
        if (platform::write_file(full, data)) return true;
        error = "cannot write " + full;
        return false;
    }
    std::string folded;
    if (!fold_relative(relative, folded, error)) return false;
    return write_file_below(resolved(), folded, data, error, make_folders);
}

ResolvedRoot::Snapshot ResolvedRoot::snapshot() const {
    const std::lock_guard lock(mutex_);
    return Snapshot{state_, resolved_};
}

ResolvedRoot::Snapshot ResolvedRoot::resolve() const {
    if (given_.empty()) return Snapshot{RootState::Missing, {}};
    std::string spelling = given_;
    if (parent_ != nullptr) {
        const std::string above = parent_->resolved();
        if (above.empty()) {
            const std::lock_guard lock(mutex_);
            state_ = parent_->state() == RootState::Missing ? RootState::Missing : RootState::Unresolvable;
            resolved_.clear();
            return Snapshot{state_, {}};
        }
        spelling = join(above, part_);
    }
    resolves_.fetch_add(1, std::memory_order_relaxed);
    std::string out;
    const detail::RootResolve r = detail::resolve_root(spelling, out);
    const RootState s = r == detail::RootResolve::Resolved ? RootState::Resolved : r == detail::RootResolve::Missing ? RootState::Missing : RootState::Unresolvable;
    const std::lock_guard lock(mutex_);
    state_ = s;
    resolved_ = s == RootState::Resolved ? std::move(out) : std::string();
    return Snapshot{state_, resolved_};
}

bool ResolvedRoot::inside(std::string_view relative, std::string& full, std::string& error, FolderItself itself, PathRefusal* why) const {
    full.clear();
    PathRefusal cls = PathRefusal::None;
    // a mounted tree is found by the spelling it was mounted at, the folder as given, and is lexical only (manual 04)
    if (std::string folded; !given_.empty() && fold_relative(relative, folded, error, itself)) {
        if (const std::string at = join(given_, folded); detail::mounted(at)) {
            full = at;
            if (why != nullptr) *why = PathRefusal::None;
            return true;
        }
    }
    Snapshot s = snapshot();
    bool resolved_now = false;
    if (s.state != RootState::Resolved) {
        s = resolve();
        resolved_now = true;
    }
    if (s.state != RootState::Resolved) {
        // the value's own refusal first; an empty root only answers RootMissing once the value folds
        (void)path_inside(std::string_view(), relative, full, error, itself, cls);
        if (cls == PathRefusal::RootMissing) {
            cls = root_class(s.state);
            error = root_error(relative, given_, s.state);
        }
        if (why != nullptr) *why = cls;
        return false;
    }
    if (path_inside(s.spelling, relative, full, error, itself, cls)) {
        if (why != nullptr) *why = PathRefusal::None;
        return true;
    }
    if (!resolved_now && (cls == PathRefusal::RootUnresolved || cls == PathRefusal::RootMissing)) {
        s = resolve();
        if (s.state == RootState::Resolved) {
            const bool ok = path_inside(s.spelling, relative, full, error, itself, cls);
            if (why != nullptr) *why = ok ? PathRefusal::None : cls;
            return ok;
        }
        cls = root_class(s.state);
        error = root_error(relative, given_, s.state);
    }
    if (why != nullptr) *why = cls;
    return false;
}

bool ResolvedRoot::relative_of(std::string_view folder, std::string& relative, std::string& error) const {
    relative.clear();
    const std::string spelled = normalize_as_used(folder);
    // the folder is relative to the spelling it was given out under: the resolved one, or the one a mount was found by
    std::string base = resolved();
    if (base.empty() || !detail::root_contains(spelled, base)) base = normalize_as_used(given_);
    if (base.empty() || !detail::root_contains(spelled, base)) {
        error = "folder " + detail::quoted(folder) + " does not lie below its root " + detail::quoted(given_);
        return false;
    }
    relative = spelled.size() == base.size() ? std::string() : spelled.substr(base.size() + (base.back() == '/' ? 0 : 1));
    return true;
}

bool ResolvedRoot::below(std::string_view folder, std::string_view child, std::string& full, std::string& error, PathRefusal* why) const {
    full.clear();
    std::string relative;
    if (!relative_of(folder, relative, error)) {
        if (why != nullptr) *why = PathRefusal::Leaves;
        return false;
    }
    return inside(relative.empty() ? std::string(child) : join(relative, child), full, error, FolderItself::Refused, why);
}

RootState ResolvedRoot::state() const { return snapshot().state; }

bool checked_child(const ResolvedRoot* root, std::string_view folder, std::string_view child, std::string& full, std::string& error) {
    if (root != nullptr) return root->below(folder, child, full, error);
    full = join(folder, child);
    return true;
}

std::string ResolvedRoot::resolved() const {
    Snapshot s = snapshot();
    if (s.state != RootState::Resolved) s = resolve();
    return s.state == RootState::Resolved ? s.spelling : std::string();
}

bool ResolvedRoot::within(const ResolvedRoot& other) const {
    const std::string mine = resolved();
    const std::string theirs = other.resolved();
    return !mine.empty() && !theirs.empty() && detail::root_contains(mine, theirs);
}

}  // namespace jage::platform
