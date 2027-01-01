// source: own, manual 60 "Railway commands and scripts"
#include "rail_service.hpp"
#include "jage/roads/railway.hpp"
#include <charconv>
#include <memory>
#include <mutex>

namespace jage::roads::detail {
namespace {
struct Departures {
    std::mutex mutex;
    std::map<std::uint64_t,std::shared_ptr<const Departure>> entries;
    std::uint64_t next = 1;
};

Departures& departures() {
    static Departures d;
    return d;
}

Value point(RailPoint p) { return Array{p.x,p.y,p.z}; }

struct Row {
    char text[4096];
    char* cursor = text;
    template<class T> void add(T x) {
        *cursor = cursor == text ? '[' : ',';
        ++cursor;
        cursor = std::to_chars(cursor,std::end(text),x).ptr;
    }
    void add(RailPoint p) { add(p.x); add(p.y); add(p.z); }
    void add(const RailFrame& f) { add(f.centre); add(f.forward); add(f.left); add(f.up); }
    Text finish() {
        *cursor++ = ']';
        return {text,static_cast<std::size_t>(cursor-text)};
    }
};
}  // namespace

Value rail_report(const Document& d, Kinds kinds, Problems& problems, double ground, double seconds, bool keep) {
    auto state = std::make_shared<Departure>();
    auto& r = state->railway;
    if (has_errors(problems) || !build_railway(d,kinds,[ground](XZ) { return ground; },r,problems)) return {};
    if (r.tracks.empty() && !has_errors(problems)) problems.push_back({"network","ways","Add a way of kind railway."});
    Array tracks, switches, trains, crossings;
    for (const auto& t : r.tracks) {
        Array platforms;
        for (const auto& p : t.platforms)
            platforms.emplace_back(Object{{"from",p.from},{"to",p.to},{"height",p.height},{"distance",p.distance},{"side",p.side}});
        tracks.emplace_back(Object{{"way",t.id},{"length",t.line.length()},{"gauge",t.gauge},{"cant",t.cant},
            {"suspended",t.suspended},{"overhead",t.masts != 0},{"closed",t.closed},{"platforms",std::move(platforms)}});
    }
    for (const auto& s : r.switches) if (!s.continuation)
        switches.emplace_back(Object{{"main",r.tracks[s.main].id},{"branch",r.tracks[s.branch].id},
            {"metre",s.metre},{"from",s.from},{"divert",s.divert}});
    for (const auto& c : r.crossings)
        crossings.emplace_back(Object{{"way",r.tracks[c.track].id},{"other",c.other},{"metre",c.metre},{"diamond",c.diamond}});
    std::size_t legs = 0;
    for (const auto& service : r.services) {
        auto& route = state->routes.emplace_back();
        if (!r.route(service,route,problems)) { state->routes.pop_back(); continue; }
        legs += route.legs.size();
        if (legs > 200000) {
            problems.push_back({"network","rail.train","Split the timetable into smaller districts."});
            return {};
        }
        const auto m = route.motion(seconds);
        const auto car = r.car(route,0,m.travel,m.travel);
        Array path;
        for (const auto& leg : route.legs) path.emplace_back(r.tracks[leg.track].id);
        trains.emplace_back(Object{{"way",r.tracks[service.start].id},{"cars",static_cast<std::uint64_t>(service.cars)},
            {"speed",m.speed*3.6},{"travel",m.travel},{"length",route.length},{"loop",route.loop},{"path",std::move(path)},
            {"body",point(car.body.centre)},{"forward",point(car.body.forward)},{"up",point(car.body.up)}});
    }
    Value result = Object{{"tracks",std::move(tracks)},{"switches",std::move(switches)},
                          {"trains",std::move(trains)},{"crossings",std::move(crossings)}};
    if (keep && !r.tracks.empty()) {
        state->network = d;
        state->ground = ground;
        auto layout = d;
        for (auto& way : layout.ways) {
            for (auto& [key,rail] : way.extra) if (key == "rail")
                for (Text field : {"train","closed","divertFrom","divertTo"}) rail.erase(field);
            std::erase_if(way.extra,[](const auto& pair) { return pair.first == "rail" && pair.second.as_object().empty(); });
        }
        state->layout = compact(encode(layout));
        auto& table = departures();
        std::lock_guard guard(table.mutex);
        if (table.entries.size() >= 128) {
            problems.push_back({"network","rail.train","Dispose of unused railways before opening another."});
            return {};
        }
        const auto id = table.next++;
        table.entries.emplace(id,std::move(state));
        result.set("handle",id);
    }
    return result;
}

std::shared_ptr<const Departure> rail_departure(std::uint64_t id) {
    auto& table = departures();
    std::lock_guard guard(table.mutex);
    const auto found = table.entries.find(id);
    return found == table.entries.end() ? nullptr : found->second;
}

bool rail_release(std::uint64_t id) {
    auto& table = departures();
    std::shared_ptr<const Departure> previous;
    std::lock_guard guard(table.mutex);
    const auto it = table.entries.find(id);
    if (it == table.entries.end()) return false;
    previous = std::move(it->second);
    table.entries.erase(it);
    return true;
}

std::uint32_t rail_sample(scripting::TextOutput out, Text request) {
    const auto fail = [&] { return out.copy("[]"); };
    if (request.size() > 256 || !request.starts_with('[')) return fail();
    RailFields fields{request.substr(1)};
    std::uint64_t id = 0;
    std::size_t train = 0, index = 0;
    double seconds = 0, before = 0;
    if (!fields.take(id,',') || !fields.take(train,',') || !fields.take(index,',') || !fields.take(seconds,',') ||
        !fields.take(before,']') || !fields.text.empty() || !(seconds >= 0 && seconds <= 1e10 && before >= 0 && before <= seconds)) return fail();
    const auto state = rail_departure(id);
    if (!state || train >= state->routes.size()) return fail();
    const auto& route = state->routes[train];
    if (index >= route.service.cars) return fail();
    const auto now = route.motion(seconds);
    const auto car = state->railway.car(route,index,now.travel,route.motion(before).travel);
    Row row;
    row.add(now.travel);
    row.add(now.speed);
    row.add(car.body);
    for (const auto& bogie : car.bogies) row.add(bogie);
    row.add(car.front);
    row.add(car.rear);
    for (const auto& axle : car.axles) {
        row.add(axle.frame);
        row.add(axle.left);
        row.add(axle.right);
        row.add(axle.track);
        row.add(axle.metre);
        row.add(axle.rotation);
        row.add(axle.joints);
    }
    return out.copy(row.finish());
}
}  // namespace jage::roads::detail
