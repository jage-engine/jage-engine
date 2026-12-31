#include "jage/streaming/streamed_world.hpp"

#include <mutex>
#include <unordered_map>

namespace jage::streaming {
namespace {

struct Told {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, StreamedWorld> of;
    StreamedWorld joined;
    std::uint32_t changes = 0;
};
// never destroyed: a host that outlives this file's statics still takes its world out
Told& told() {
    static Told* t = new Told;
    return *t;
}
void name_it(Told& t, StreamedWorld& w, std::string_view name, std::string_view folder) {
    if (w.change != 0 && w.name == name && w.folder == folder) return;
    w = StreamedWorld{std::string(name), std::string(folder), ++t.changes, false};
}

}  // namespace

void tell_streamed_world(std::uint64_t world, std::string_view name, std::string_view folder) {
    if (name.empty()) return forget_streamed_world(world);
    Told& t = told();
    const std::lock_guard<std::mutex> lock(t.mutex);
    name_it(t, t.of[world], name, folder);
}

void tell_streamed_ground(std::uint64_t world, bool in) {
    Told& t = told();
    const std::lock_guard<std::mutex> lock(t.mutex);
    if (const auto it = t.of.find(world); it != t.of.end()) it->second.ground = in;
}

void forget_streamed_world(std::uint64_t world) {
    Told& t = told();
    const std::lock_guard<std::mutex> lock(t.mutex);
    t.of.erase(world);
}

void tell_joined_streamed_world(std::string_view name, std::string_view folder) {
    Told& t = told();
    const std::lock_guard<std::mutex> lock(t.mutex);
    if (name.empty()) t.joined = {};
    else name_it(t, t.joined, name, folder);
}

StreamedWorld streamed_world_of(const ecs::World& world) {
    Told& t = told();
    const std::lock_guard<std::mutex> lock(t.mutex);
    const auto it = t.of.find(world.id());
    return it == t.of.end() ? StreamedWorld{} : it->second;
}

StreamedWorld joined_streamed_world() {
    Told& t = told();
    const std::lock_guard<std::mutex> lock(t.mutex);
    return t.joined;
}

}  // namespace jage::streaming
