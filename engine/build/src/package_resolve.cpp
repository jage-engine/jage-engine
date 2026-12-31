#include "jage/build/package_resolve.hpp"

#include "package_internal.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace jage::build {
namespace {
using assets::LockedPackage;
using assets::PackageRange;

struct Requirement {
    std::string by;  // "project.json" or "<name> <version>"
    PackageRange range;
};

bool prerelease(std::string_view version) { return version.find('-') != std::string_view::npos; }

class Resolver {
public:
    explicit Resolver(const ResolveInput& in) : in_(in) {
        for (const PackageRoot& r : in.roots) rows_[r.name] = &r;
        for (const PackageCandidate& c : in.index) offered_[c.package.name].push_back(&c);
        for (auto& [name, list] : offered_)
            std::ranges::sort(list, [](const PackageCandidate* a, const PackageCandidate* b) {
                const int c = assets::compare_package_versions(a->package.version, b->package.version);
                return c != 0 ? c < 0 : std::tie(a->package.location, a->package.cls, a->package.sha256) < std::tie(b->package.location, b->package.cls, b->package.sha256);
            });
    }

    bool run(assets::PackageLock& lock, std::string& refusal) {
        // a choice only rises and is never dropped, so each unsettled pass takes a candidate or a row
        const std::size_t cap = in_.index.size() + in_.roots.size() + 1;
        bool settled = false;
        for (std::size_t pass = 0; pass < cap && !settled; ++pass) {
            settled = true;
            std::set<std::string> reach = reachable();
            for (auto it = reach.begin(); it != reach.end();) {
                const std::string name = *it;
                const LockedPackage* now = choose(name, reach);
                const auto at = choice_.find(name);
                const LockedPackage* before = at == choice_.end() ? nullptr : at->second;
                if (now == before) { ++it; continue; }
                if (now == nullptr) { ++it; continue; }
                settled = false;
                choice_[name] = now;
                floor_[name] = now->version;
                // a changed choice changes what the rows reach: the pass goes on over the names after this one
                reach = reachable();
                it = reach.upper_bound(name);
            }
        }
        if (!settled) { refusal = "the package versions did not settle within " + std::to_string(cap) + " passes"; return false; }
        return judge(lock, refusal);
    }

private:
    const ResolveInput& in_;
    std::map<std::string, const PackageRoot*> rows_;
    std::map<std::string, std::vector<const PackageCandidate*>> offered_;
    std::map<std::string, const LockedPackage*> choice_;
    std::map<std::string, std::string> floor_;

    std::set<std::string> reachable() const {
        std::set<std::string> out;
        std::vector<std::string> queued;
        for (const PackageRoot& r : in_.roots) queued.push_back(r.name);
        while (!queued.empty()) {
            const std::string name = queued.back();
            queued.pop_back();
            if (!out.insert(name).second) continue;
            if (const auto c = choice_.find(name); c != choice_.end())
                for (const assets::PackageRequirement& d : c->second->dependencies) queued.push_back(d.name);
        }
        return out;
    }

    std::vector<Requirement> requirements(const std::string& name, const std::set<std::string>& reach) const {
        std::vector<Requirement> out;
        if (const auto r = rows_.find(name); r != rows_.end() && r->second->source == "range") out.push_back({"project.json", r->second->range});
        for (const auto& [owner, chosen] : choice_) {
            if (!reach.contains(owner)) continue;
            for (const assets::PackageRequirement& d : chosen->dependencies)
                if (d.name == name) out.push_back({owner + " " + chosen->version, d.range});
        }
        return out;
    }

    // The dependency cycle through a name among the current choices of the reachable names, as "a -> b -> a"; "" when there is none.
    std::string cycle_through(const std::string& name, const std::set<std::string>& reach) const {
        std::vector<std::string> path{name};
        std::set<std::string> seen{name};
        std::vector<std::size_t> next{0};
        while (!path.empty()) {
            const auto c = choice_.find(path.back());
            const std::vector<assets::PackageRequirement>* deps = c != choice_.end() ? &c->second->dependencies : nullptr;
            if (deps == nullptr || next.back() >= deps->size()) { path.pop_back(); next.pop_back(); continue; }
            const std::string& d = (*deps)[next.back()++].name;
            if (d == name) {
                std::string out;
                for (const std::string& n : path) out += n + " -> ";
                return out + name;
            }
            if (!reach.contains(d) || !seen.insert(d).second) continue;
            path.push_back(d);
            next.push_back(0);
        }
        return {};
    }

    // The sentence for a name whose highest from no candidate meets: the requirer, its range, a cycle through the name, each rejected version.
    std::string unmet(const std::string& name, const std::vector<Requirement>& reqs, const std::vector<const PackageCandidate*>& all, const std::set<std::string>& reach) const {
        const Requirement* top = nullptr;
        for (const Requirement& q : reqs) if (top == nullptr || assets::compare_package_versions(q.range.from, top->range.from) > 0) top = &q;
        std::string out = "no version of " + name + " is at or above " + (top != nullptr ? top->range.from + ", which " + top->by + " requires (" + assets::range_text(top->range) + ")" : std::string("its lowest requirement"));
        if (const std::string cycle = cycle_through(name, reach); !cycle.empty() && top != nullptr && top->by != "project.json") out += ", in the cycle " + cycle;
        const bool pre = std::ranges::any_of(reqs, [](const Requirement& r) { return prerelease(r.range.from); });
        if (all.empty()) out += ": no feed offers it to this resolve; a path row names a folder of it (jage package add <folder>)";
        for (const PackageCandidate* c : all) {
            std::string why = rejected(*c, pre);
            if (why.empty()) why = "below " + (top != nullptr ? top->range.from : std::string());
            out += "; " + c->package.version + ": " + why;
        }
        return out;
    }

    // The versions of a name from its one origin; "" when it has one, else the sentence that names both.
    std::string origin(const std::string& name, std::vector<const PackageCandidate*>& out) const {
        out.clear();
        const auto o = offered_.find(name);
        if (o == offered_.end()) return {};
        const auto row = rows_.find(name);
        const std::string pin = row != rows_.end() ? row->second->feed : std::string();
        std::set<std::pair<std::string, std::string>> origins;
        for (const PackageCandidate* c : o->second) {
            const std::string& from = c->origin.empty() ? c->package.location : c->origin;
            if (pin.empty() || from == pin) { out.push_back(c); origins.emplace(from, c->package.cls); }
        }
        return detail::two_origins(name, origins);
    }

    // Why a version is no candidate; "" when it is one.
    std::string rejected(const PackageCandidate& c, bool prerelease_wanted) const {
        const LockedPackage& p = c.package;
        if (!c.yanked.empty()) return "yanked (" + c.yanked + ")";
        if (!c.class_held) return "in the class " + p.cls + ", which this user does not hold";
        if (p.has_engine && !assets::version_in_range(in_.engine.version, p.engine)) return "for engine " + assets::range_text(p.engine) + ", this engine is " + in_.engine.version;
        if (!p.abi_layouts.empty() && std::ranges::find(p.abi_layouts, in_.engine.layout) == p.abi_layouts.end()) return "its modules are for other gameplay ABI layouts than " + in_.engine.layout;
        if (prerelease(p.version) && !prerelease_wanted) return "a prerelease, which no requirement's from names";
        return {};
    }

    std::vector<const PackageCandidate*> candidates(const std::string& name, const std::vector<Requirement>& reqs) const {
        std::vector<const PackageCandidate*> all, out;
        if (!origin(name, all).empty()) return out;
        const bool pre = std::ranges::any_of(reqs, [](const Requirement& r) { return prerelease(r.range.from); });
        for (const PackageCandidate* c : all) if (rejected(*c, pre).empty()) out.push_back(c);
        return out;
    }

    const LockedPackage* choose(const std::string& name, const std::set<std::string>& reach) const {
        if (const auto r = rows_.find(name); r != rows_.end() && r->second->source != "range") return &r->second->fixed;
        const std::vector<Requirement> reqs = requirements(name, reach);
        const std::vector<const PackageCandidate*> cands = candidates(name, reqs);
        std::string low = floor_.contains(name) ? floor_.at(name) : std::string();
        for (const Requirement& q : reqs) if (low.empty() || assets::compare_package_versions(q.range.from, low) > 0) low = q.range.from;
        const auto at_floor = [&](const LockedPackage& p) { return !floor_.contains(name) || assets::compare_package_versions(p.version, floor_.at(name)) >= 0; };
        const auto meets_all = [&](const LockedPackage& p) { return std::ranges::all_of(reqs, [&](const Requirement& q) { return assets::version_in_range(p.version, q.range); }); };
        if (std::ranges::find(in_.update, name) != in_.update.end()) {
            if (const auto e = in_.exact.find(name); e != in_.exact.end())
                for (const PackageCandidate* c : cands)
                    if (c->package.version == e->second && meets_all(c->package) && at_floor(c->package)) return &c->package;
            for (auto c = cands.rbegin(); c != cands.rend(); ++c)
                if (meets_all((*c)->package) && at_floor((*c)->package)) return &(*c)->package;
        } else if (in_.previous != nullptr) {
            if (const LockedPackage* prev = assets::locked_package(*in_.previous, name); prev != nullptr && prev->source == "feed")
                for (const PackageCandidate* c : cands)
                    if (c->package.version == prev->version && c->package.location == prev->location && c->package.sha256 == prev->sha256 && meets_all(c->package) && at_floor(c->package)) return &c->package;
        }
        for (const PackageCandidate* c : cands)
            if (low.empty() || assets::compare_package_versions(c->package.version, low) >= 0) return &c->package;
        return nullptr;
    }

    std::string prefix_of(const std::string& name) const {
        const auto r = rows_.find(name);
        if (r != rows_.end() && !r->second->prefix.empty()) return r->second->prefix;
        const LockedPackage* p = choice_.at(name);
        return p->prefix.empty() ? name : p->prefix;
    }

    bool judge(assets::PackageLock& lock, std::string& refusal) const {
        const std::set<std::string> reach = reachable();
        for (const std::string& name : reach) {
            std::vector<const PackageCandidate*> all;
            const auto row = rows_.find(name);
            const bool fixed_row = row != rows_.end() && row->second->source != "range";
            if (std::string two = origin(name, all); !two.empty() && !fixed_row) { refusal = two; return false; }
            const std::vector<Requirement> reqs = requirements(name, reach);
            const auto chosen = choice_.find(name);
            if (chosen == choice_.end()) { refusal = unmet(name, reqs, all, reach); return false; }
            const LockedPackage& p = *chosen->second;
            const bool fixed = p.source != "feed";
            // a kept choice below the highest from: no candidate rose to it
            if (!fixed && std::ranges::any_of(reqs, [&](const Requirement& q) { return assets::compare_package_versions(p.version, q.range.from) < 0; })) { refusal = unmet(name, reqs, all, reach); return false; }
            for (const Requirement& q : reqs) {
                if (assets::version_in_range(p.version, q.range)) continue;
                if (fixed) { refusal = "the " + p.source + " package " + name + " is " + p.version + ", and " + q.by + " requires " + assets::range_text(q.range); return false; }
                const Requirement* top = &reqs.front();
                for (const Requirement& r : reqs) if (assets::compare_package_versions(r.range.from, top->range.from) > 0) top = &r;
                refusal = name + " " + p.version + " is chosen for " + top->by + " (" + assets::range_text(top->range) + ") and lies outside the range of " + q.by + " (" + assets::range_text(q.range) + ")";
                return false;
            }
            if (fixed && p.has_engine && !assets::version_in_range(in_.engine.version, p.engine)) {
                refusal = "the " + p.source + " package " + name + " " + p.version + " is for engine " + assets::range_text(p.engine) + ", this engine is " + in_.engine.version;
                return false;
            }
        }
        // closure order: dependencies before their dependents, ties by name; what remains is a cycle
        std::map<std::string, std::set<std::string>> waits;
        for (const std::string& name : reach) {
            waits[name];
            for (const assets::PackageRequirement& d : choice_.at(name)->dependencies) waits[name].insert(d.name);
        }
        lock = assets::PackageLock{};
        lock.roots = in_.roots_hash;
        while (lock.order.size() < reach.size()) {
            const auto ready = std::ranges::find_if(waits, [](const auto& w) { return w.second.empty(); });
            if (ready == waits.end()) {
                std::vector<std::string> path{waits.begin()->first};
                while (std::ranges::find(path, *waits.at(path.back()).begin()) == path.end()) path.push_back(*waits.at(path.back()).begin());
                const std::string again = *waits.at(path.back()).begin();
                refusal = "the packages depend on each other in a cycle:";
                for (auto at = std::ranges::find(path, again); at != path.end(); ++at) refusal += " " + *at + " ->";
                refusal += " " + again;
                return false;
            }
            const std::string name = ready->first;
            waits.erase(ready);
            for (auto& [other, needs] : waits) needs.erase(name);
            lock.order.push_back(name);
        }
        std::map<std::string, std::string> prefixes;
        for (const std::string& name : reach) {
            const std::string prefix = prefix_of(name);
            if (const auto [at, fresh] = prefixes.emplace(prefix, name); !fresh) { refusal = "the packages " + at->second + " and " + name + " share the prefix " + prefix; return false; }
            const auto row = rows_.find(name);
            if (std::ranges::find(in_.game_folders, prefix) != in_.game_folders.end() && (row == rows_.end() || row->second->overrides.empty())) {
                refusal = "the prefix " + prefix + " of " + name + " is a folder of the game's own assets: " +
                          (row != rows_.end() ? "declare its files as overrides in the row of " + name : "give " + name + " a row of its own with the files as overrides (jage package add <its folder> --override <path>)") + " or move the folder";
                return false;
            }
            lock.packages.push_back(*choice_.at(name));
        }
        return true;
    }
};
}  // namespace

bool resolve_packages(const ResolveInput& input, assets::PackageLock& lock, std::string& refusal) {
    Resolver r(input);
    return r.run(lock, refusal);
}

namespace detail {
std::string two_origins(const std::string& name, const std::set<std::pair<std::string, std::string>>& origins) {
    if (origins.size() <= 1) return {};
    const auto first = origins.begin();
    const auto other = std::ranges::find_if(origins, [&](const auto& o) { return o.first != first->first; });
    // a pin names a location, so two classes of one feed stay two origins
    if (other == origins.end()) return name + " is offered by " + first->first + " in two classes, " + first->second + " and " + std::next(first)->second + ": a name lives in one class of a feed";
    return name + " is offered by " + first->first + " (" + first->second + ") and by " + other->first + " (" + other->second + "): pin one with \"feed\" in a row of project.json for " + name;
}
}  // namespace detail

}  // namespace jage::build
