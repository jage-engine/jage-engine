// source: own, manual 60 "Train travel"
#include "rail_detail.hpp"
#include <tuple>

namespace jage::roads {
using namespace rail;
namespace {
double joint_count(const RailTrack& track, double from, double to) {
    if (track.joint == 0) return 0;
    const auto index = [&](double m) { return std::floor(m/std::max(track.joint,0.001)); };
    return std::abs(index(to)-index(from));
}

struct Position {
    std::size_t track;
    double metre, count;
    bool reverse;
};

Position locate(const Railway& r, const RailRoute& route, double distance) {
    double count = 0;
    if (distance >= route.length && route.loop > 0) {
        const double start = route.length-route.loop;
        const double laps = std::floor((distance-start)/route.loop);
        count = laps*route.loop_joints;
        distance = start+dm::fmod(distance-start,route.loop);
    }
    distance = std::clamp(distance,0.,route.length);
    auto it = std::upper_bound(route.legs.begin(),route.legs.end(),distance,
        [](double d, const RailLeg& leg) { return d < leg.begin; });
    const auto& leg = it == route.legs.begin() ? *it : *--it;
    const bool reverse = leg.to < leg.from;
    const double m = leg.from+(distance-leg.begin)*(reverse ? -1 : 1);
    count += leg.joints+joint_count(r.tracks[leg.track],leg.from,m);
    return {leg.track,m,count,reverse};
}

RailFrame sample(const Railway& r, Position p) {
    auto row = r.tracks[p.track].at(p.metre);
    if (p.reverse) {
        row.forward = row.forward*(-1);
        row.left = row.left*(-1);
    }
    return row;
}
}  // namespace

bool Railway::set_switch(std::size_t index, bool divert, std::span<const RailRun> running, Problems& problems) {
    if (index < switches.size() && !switches[index].continuation && switches[index].divert == divert) return true;
    if (!can_switch(index,running,problems)) return false;
    switches[index].divert = divert;
    return true;
}

bool Railway::can_switch(std::size_t index, std::span<const RailRun> running, Problems& problems) const {
    if (index >= switches.size() || switches[index].continuation) {
        problems.push_back({"network","rail","Choose the attached end of a branch at a switch."});
        return false;
    }
    const auto& sw = switches[index];
    const auto& branch = tracks[sw.branch];
    const auto& main = tracks[sw.main];
    double clear = 0;
    while (clear < std::min(500.,branch.line.length())) {
        const auto p = branch.at(sw.from ? clear : branch.line.length()-clear).centre;
        if (main.line.nearest({p.x,p.z}).distance >= main.gauge+2.18) break;
        clear += 0.5;
    }
    for (const auto& run : running) for (const auto& leg : run.route.legs) {
        if (leg.track != sw.main && leg.track != sw.branch) continue;
        const double at = leg.track == sw.main ? sw.metre : sw.from ? 0 : branch.line.length();
        if (at < std::min(leg.from,leg.to)-1e-6 || at > std::max(leg.from,leg.to)+1e-6) continue;
        const double last = leg.begin+std::abs(at-leg.from)+clear;
        if (run.travel > last && (run.route.loop == 0 || last < run.route.length-run.route.loop)) continue;
        problems.push_back({branch.id,sw.from ? "divertFrom" : "divertTo","Wait until the rear of the train clears the switch."});
        return false;
    }
    return true;
}

bool Railway::route(const RailService& s, RailRoute& out, Problems& problems) const {
    const auto fail = [&](Text why) {
        const std::string id = s.start < tracks.size() ? tracks[s.start].id : "network";
        problems.push_back({id,"rail.train",id+". "+std::string(why)});
        return false;
    };
    if (s.start >= tracks.size() || s.cars == 0 || s.cars > 65536 || !std::isfinite(s.speed) ||
        s.speed < 0 || s.speed > 1e8 || !std::isfinite(s.dwell) || s.dwell < 0 || s.dwell > 86400)
        return fail("Choose a starting track, a positive car count and a nonnegative speed and dwell.");
    RailRoute route;
    route.service = s;
    std::map<std::tuple<std::size_t,double,int>,std::size_t> seen;
    std::size_t track = s.start, work = 0;
    double m = 0, joints = 0;
    int direction = 1;
    for (;;) {
        const auto [it,inserted] = seen.emplace(std::make_tuple(track,m,direction),route.legs.size());
        if (!inserted) {
            const auto& start = route.legs[it->second];
            route.loop = route.length-start.begin;
            route.loop_joints = joints-start.joints;
            break;
        }
        const auto& t = tracks[track];
        double end = direction > 0 ? t.line.length() : 0;
        const RailSwitch* turn = nullptr;
        bool branch = false;
        for (const auto& sw : switches) {
            if (++work > 10000000) return fail("Shorten the route or divide the railway into districts.");
            if (sw.main == track && sw.along == direction && (sw.divert || sw.continuation) &&
                (sw.metre-m)*direction > 1e-8 && (end-sw.metre)*direction >= 0) {
                end = sw.metre;
                turn = &sw;
                branch = true;
            } else if (sw.branch == track && sw.from == (direction < 0) && !turn) {
                turn = &sw;
            }
        }
        for (const auto& sw : switches) {
            if (sw.continuation) continue;
            const bool through = sw.main == track && (sw.metre-m)*direction > 1e-8 && (end-sw.metre)*direction >= 0;
            if (!through && turn != &sw) continue;
            if (sw.blade != (sw.divert ? 1. : 0.)) return fail("Wait for the switch blades to finish moving before departure.");
            if (turn == &sw && !branch && !sw.divert) return fail("Set the exit switch for the branch before departure.");
            if (through && sw.along != direction && sw.divert) return fail("Set the trailing switch straight for the through train.");
        }
        if (!turn && (direction > 0 ? t.buffer_to : t.buffer_from)) end -= direction*1.25;
        if ((end-m)*direction < 1e-6) return fail("Leave room to run between a switch and the end stop.");
        route.legs.push_back({track,route.length,m,end,joints});
        route.length += std::abs(end-m);
        joints += joint_count(t,m,end);
        if (!turn) break;
        if (branch) {
            track = turn->branch;
            m = turn->from ? 0 : tracks[track].line.length();
            direction = turn->from ? 1 : -1;
        } else {
            track = turn->main;
            m = turn->metre;
            direction = -turn->along;
        }
    }
    if (route.length < route.train_length() || (route.loop > 0 && route.loop < route.train_length()))
        return fail("Extend the selected route or use fewer cars. Each car needs 20 m.");
    double previous = 0;
    for (double stop : s.stops) {
        if (!std::isfinite(stop) || stop <= previous || (route.loop == 0 && stop+route.train_length() > route.length))
            return fail("List stops in increasing order within the travel left to the front of the train.");
        previous = stop;
    }
    out = std::move(route);
    return true;
}

RailMotion RailRoute::motion(double seconds) const noexcept {
    const double speed = service.speed/3.6;
    if (!(speed > 0) || !std::isfinite(seconds) || seconds < 0) return {};
    for (double stop : service.stops) {
        const double arrival = stop/speed;
        if (seconds < arrival) break;
        if (seconds < arrival+service.dwell) return {stop,0};
        seconds -= service.dwell;
    }
    const double travel = seconds*speed;
    if (loop == 0 && travel >= length-train_length()) return {length-train_length(),0};
    return {travel,speed};
}

RailFrame Railway::at(const RailRoute& route, double distance) const noexcept {
    if (route.legs.empty()) return {};
    return sample(*this,locate(*this,route,distance));
}

RailCar Railway::car(const RailRoute& route, std::size_t car_index, double travel, double previous) const noexcept {
    RailCar car{};
    if (car_index >= route.service.cars || route.legs.empty()) return car;
    const double centre = route.train_length()-10-20*static_cast<double>(car_index);
    const bool suspended = tracks[route.service.start].suspended;
    for (std::size_t i = 0; i < 4; ++i) {
        const double offset = centre+(i < 2 ? 6.5 : -6.5)+(i%2 == 0 ? 1.25 : -1.25);
        const auto pos = locate(*this,route,travel+offset);
        const auto row = sample(*this,pos);
        const double head = tracks[pos.track].head();
        const auto past = locate(*this,route,previous+offset);
        const auto hits = static_cast<std::uint64_t>(std::clamp(pos.count-past.count,0.,9e18));
        car.axles[i] = {row,row.point(head),row.point(-head),pos.track,pos.metre,travel/(suspended ? 0.25 : 0.46),hits};
    }
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& a = car.axles[2*i].frame;
        const auto& b = car.axles[2*i+1].frame;
        car.bogies[i] = frame((a.centre+b.centre)*0.5,a.centre-b.centre,a.left+b.left);
    }
    const auto& a = car.bogies[0];
    const auto& b = car.bogies[1];
    car.body = frame((a.centre+b.centre)*0.5,a.centre-b.centre,a.left+b.left);
    car.body.centre = car.body.point(0,suspended ? -2.6 : 2.45);
    car.front = car.body.point(0,suspended ? 0.9 : -1.4,9.6);
    car.rear = car.body.point(0,suspended ? 0.9 : -1.4,-9.6);
    return car;
}
}  // namespace jage::roads
