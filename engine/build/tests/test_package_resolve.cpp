#include <algorithm>
#include <chrono>
#include <string>
#include <vector>
#include "jage/build/package_resolve.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/test/test.hpp"

namespace {
namespace a = jage::assets;
namespace b = jage::build;

struct Dep {
    std::string name, from, below;
};
std::vector<a::PackageRequirement> deps(std::initializer_list<Dep> list) {
    std::vector<a::PackageRequirement> out;
    for (const Dep& d : list) out.push_back({d.name, {d.from, d.below}});
    std::ranges::sort(out, {}, &a::PackageRequirement::name);
    return out;
}
b::PackageCandidate offer(std::string name, std::string version, std::vector<a::PackageRequirement> needs = {}, std::string location = "feed-a") {
    b::PackageCandidate c;
    c.package.name = std::move(name);
    c.package.version = std::move(version);
    c.package.source = "feed";
    c.package.cls = "licensed";
    c.package.location = std::move(location);
    c.package.file = c.package.name + "-" + c.package.version + ".jagepackage";
    c.package.sha256 = c.package.location + "/" + c.package.file;
    c.package.tree = "0123456789abcdef";
    c.package.has_engine = true;
    c.package.engine = {"0.1.0", "1.0.0"};
    c.package.dependencies = std::move(needs);
    return c;
}
b::PackageRoot wants(std::string name, std::string from, std::string below) {
    b::PackageRoot r;
    r.name = std::move(name);
    r.source = "range";
    r.range = {std::move(from), std::move(below)};
    return r;
}
b::PackageRoot local(std::string name, std::string version, std::vector<a::PackageRequirement> needs = {}) {
    b::PackageRoot r;
    r.name = name;
    r.source = "path";
    r.fixed.name = std::move(name);
    r.fixed.version = std::move(version);
    r.fixed.source = "path";
    r.fixed.path = "../" + r.fixed.name;
    r.fixed.dependencies = std::move(needs);
    return r;
}
b::ResolveInput input(std::vector<b::PackageRoot> roots, std::vector<b::PackageCandidate> index) {
    b::ResolveInput in;
    in.roots = std::move(roots);
    in.roots_hash = std::string(64, 'a');
    in.engine = {"0.2.0", "00000000000000ab"};
    in.index = std::move(index);
    return in;
}
std::string chosen(const a::PackageLock& lock, std::string_view name) {
    const a::LockedPackage* p = a::locked_package(lock, name);
    return p == nullptr ? std::string("none") : p->version;
}
struct Outcome {
    bool ok = false;
    a::PackageLock lock;
    std::string refusal;
};
Outcome run(const b::ResolveInput& in) {
    Outcome o;
    o.ok = b::resolve_packages(in, o.lock, o.refusal);
    return o;
}
bool refused_with(const Outcome& o, std::string_view words) { return !o.ok && o.refusal.find(words) != std::string::npos; }
}  // namespace

// One case per rule of the resolver (manual 45, "The resolver").
JAGE_TEST(package_resolve, each_rule_of_the_resolver_holds_and_a_shuffled_index_gives_the_same_lock) {
    {  // the highest lower bound wins, and the lowest version at or above it is taken
        const Outcome o = run(input({wants("a", "1.0.0", "2.0.0"), wants("b", "1.0.0", "2.0.0")},
                                    {offer("a", "1.0.0"), offer("a", "1.2.0"), offer("a", "1.5.0"), offer("b", "1.0.0", deps({{"a", "1.2.0", "2.0.0"}}))}));
        JAGE_CHECK(o.ok && chosen(o.lock, "a") == "1.2.0" && chosen(o.lock, "b") == "1.0.0");
        JAGE_CHECK(o.lock.order == (std::vector<std::string>{"a", "b"}));
    }
    {  // an upper bound crossed names both requirers
        const Outcome o = run(input({wants("a", "1.0.0", "1.1.0"), wants("b", "1.0.0", "2.0.0")}, {offer("a", "1.0.0"), offer("a", "1.2.0"), offer("b", "1.0.0", deps({{"a", "1.2.0", "2.0.0"}}))}));
        JAGE_CHECK(refused_with(o, "a 1.2.0 is chosen for b 1.0.0") && refused_with(o, "project.json (1.0.0..1.1.0)"));
    }
    {  // the engine range and the layout walk upward to the first version this engine takes
        b::PackageCandidate old = offer("a", "1.0.0"), foreign = offer("a", "1.1.0"), fits = offer("a", "1.2.0");
        old.package.engine = {"0.1.0", "0.2.0"};
        foreign.package.abi_layouts = {"00000000000000cd"};
        fits.package.abi_layouts = {"00000000000000ab", "00000000000000cd"};
        const Outcome o = run(input({wants("a", "1.0.0", "2.0.0")}, {old, foreign, fits}));
        JAGE_CHECK(o.ok && chosen(o.lock, "a") == "1.2.0");
        const Outcome none = run(input({wants("a", "1.0.0", "2.0.0")}, {old, foreign}));
        JAGE_CHECK(refused_with(none, "1.0.0: for engine 0.1.0..0.2.0") && refused_with(none, "1.1.0: its modules are for other gameplay ABI layouts"));
    }
    {  // a prerelease is a candidate only when a from names one
        JAGE_CHECK(refused_with(run(input({wants("a", "1.0.0", "2.0.0")}, {offer("a", "1.5.0-rc.1")})), "a prerelease"));
        const Outcome o = run(input({wants("a", "1.5.0-rc.1", "2.0.0")}, {offer("a", "1.5.0-rc.1")}));
        JAGE_CHECK(o.ok && chosen(o.lock, "a") == "1.5.0-rc.1");
    }
    {  // a yanked version is never chosen anew
        b::PackageCandidate gone = offer("a", "1.0.0");
        gone.yanked = "broken audio";
        const Outcome o = run(input({wants("a", "1.0.0", "2.0.0")}, {gone, offer("a", "1.1.0")}));
        JAGE_CHECK(o.ok && chosen(o.lock, "a") == "1.1.0");
        JAGE_CHECK(refused_with(run(input({wants("a", "1.0.0", "2.0.0")}, {gone})), "yanked (broken audio)"));
    }
    {  // a cycle is named in order
        const Outcome o = run(input({wants("a", "1.0.0", "2.0.0")}, {offer("a", "1.0.0", deps({{"b", "1.0.0", "2.0.0"}})), offer("b", "1.0.0", deps({{"a", "1.0.0", "2.0.0"}}))}));
        JAGE_CHECK(refused_with(o, "cycle: a -> b -> a"));
    }
    {  // a cycle whose back requirement no version meets names the range and the cycle; with a version that meets it the run settles
        const Outcome o = run(input({wants("x", "1.0.0", "2.0.0")}, {offer("x", "1.0.0", deps({{"y", "1.0.0", "2.0.0"}})), offer("y", "1.0.0", deps({{"x", "2.0.0", "3.0.0"}}))}));
        JAGE_CHECK(refused_with(o, "no version of x is at or above 2.0.0, which y 1.0.0 requires (2.0.0..3.0.0), in the cycle x -> y -> x"));
        const Outcome settles = run(input({wants("x", "1.0.0", "3.0.0")}, {offer("x", "1.0.0", deps({{"y", "1.0.0", "2.0.0"}})), offer("x", "2.0.0", deps({{"y", "1.0.0", "2.0.0"}})),
                                                                           offer("y", "1.0.0", deps({{"x", "2.0.0", "3.0.0"}}))}));
        JAGE_CHECK(refused_with(settles, "cycle: x -> y -> x") && settles.refusal.find("no version") == std::string::npos);
    }
    {  // two packages with one prefix, and a prefix that is a folder of the game's own assets without an override
        b::PackageCandidate x = offer("a", "1.0.0"), y = offer("b", "1.0.0");
        x.package.prefix = y.package.prefix = "kit";
        JAGE_CHECK(refused_with(run(input({wants("a", "1.0.0", "2.0.0"), wants("b", "1.0.0", "2.0.0")}, {x, y})), "share the prefix kit"));
        b::ResolveInput in = input({wants("a", "1.0.0", "2.0.0")}, {x});
        in.game_folders = {"kit"};
        JAGE_CHECK(refused_with(run(in), "the prefix kit of a is a folder of the game's own assets"));
        in.roots[0].overrides = {"theme.uss"};
        JAGE_CHECK(run(in).ok);
    }
    {  // a path row whose version a requirement does not admit
        const Outcome o = run(input({local("p", "1.0.0"), wants("a", "1.0.0", "2.0.0")}, {offer("a", "1.0.0", deps({{"p", "2.0.0", "3.0.0"}}))}));
        JAGE_CHECK(refused_with(o, "the path package p is 1.0.0, and a 1.0.0 requires 2.0.0..3.0.0"));
    }
    {  // a dependency that only a replaced version named is not in the lock
        const Outcome o = run(input({wants("a", "1.0.0", "2.0.0"), wants("b", "1.0.0", "2.0.0")},
                                    {offer("a", "1.0.0", deps({{"c", "1.0.0", "2.0.0"}})), offer("a", "1.1.0"), offer("b", "1.0.0", deps({{"a", "1.1.0", "2.0.0"}})), offer("c", "1.0.0")}));
        JAGE_CHECK(o.ok && chosen(o.lock, "a") == "1.1.0" && chosen(o.lock, "c") == "none" && o.lock.packages.size() == 2);
    }
    {  // the previous lock's choice is kept; update takes the newest a package without a row may have
        const std::vector<b::PackageCandidate> index{offer("a", "1.0.0", deps({{"c", "1.0.0", "2.0.0"}})), offer("c", "1.0.0"), offer("c", "1.3.0"), offer("c", "2.0.0")};
        a::PackageLock previous;
        previous.packages = {index[0].package, index[1].package};
        b::ResolveInput in = input({wants("a", "1.0.0", "2.0.0")}, index);
        in.previous = &previous;
        JAGE_CHECK(chosen(run(in).lock, "c") == "1.0.0");
        in.update = {"c"};
        const Outcome o = run(in);
        JAGE_CHECK(o.ok && chosen(o.lock, "c") == "1.3.0" && chosen(o.lock, "a") == "1.0.0");
    }
    {  // a name with two origins is refused unless a row pins its feed
        b::ResolveInput in = input({wants("a", "1.0.0", "2.0.0")}, {offer("a", "1.0.0", {}, "feed-a"), offer("a", "1.0.0", {}, "feed-b")});
        JAGE_CHECK(refused_with(run(in), "a is offered by feed-a (licensed) and by feed-b (licensed)"));
        in.roots[0].feed = "feed-b";
        const Outcome o = run(in);
        JAGE_CHECK(o.ok && a::locked_package(o.lock, "a")->location == "feed-b");
    }
    {  // the same lock bytes from a shuffled index
        std::vector<b::PackageCandidate> index{offer("a", "1.0.0", deps({{"b", "1.1.0", "2.0.0"}, {"c", "1.0.0", "2.0.0"}})), offer("b", "1.0.0"), offer("b", "1.1.0", deps({{"c", "1.2.0", "2.0.0"}})),
                                               offer("c", "1.0.0"), offer("c", "1.2.0"), offer("c", "1.4.0")};
        const Outcome first = run(input({wants("a", "1.0.0", "2.0.0")}, index));
        std::ranges::reverse(index);
        std::rotate(index.begin(), index.begin() + 2, index.end());
        const Outcome second = run(input({wants("a", "1.0.0", "2.0.0")}, index));
        JAGE_CHECK(first.ok && second.ok && a::write_package_lock(first.lock) == a::write_package_lock(second.lock));
        JAGE_CHECK(first.lock.order == (std::vector<std::string>{"c", "b", "a"}) && chosen(first.lock, "c") == "1.2.0");
    }
}

// 200 packages of 10 versions each, every package depending on the next: the time is written to the log (target under 50 ms).
JAGE_TEST(package_resolve, a_large_index_resolves_in_its_measured_time) {
    std::vector<b::PackageCandidate> index;
    const auto name = [](int i) { return "p" + std::to_string(1000 + i); };
    for (int i = 0; i < 200; ++i)
        for (int v = 0; v < 10; ++v)
            index.push_back(offer(name(i), "1." + std::to_string(v) + ".0", i + 1 < 200 ? deps({{name(i + 1), "1." + std::to_string(v) + ".0", "2.0.0"}}) : std::vector<a::PackageRequirement>{}));
    const auto start = std::chrono::steady_clock::now();
    const Outcome o = run(input({wants(name(0), "1.9.0", "2.0.0")}, index));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    JAGE_CHECK(o.ok && o.lock.packages.size() == 200 && chosen(o.lock, name(199)) == "1.9.0");
    jage::core::emit(jage::core::Severity::Info, "build", "package_resolve: 200 packages of 10 versions resolved in " + std::to_string(ms) + " ms");
}
