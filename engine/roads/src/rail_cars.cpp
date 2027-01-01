// source: own, manual 60 "Track geometry"
#include "rail_shapes.hpp"
#include <numbers>

namespace jage::roads {
using namespace rail;
namespace {

void wheel(Painter paint, RailFrame f, double radius, double angle) {
    constexpr int facets = 20;
    const auto rim = [&](int i, double offset, double size) {
        const double a = 2*std::numbers::pi*i/facets+angle;
        return f.point(offset,radius+size*dm::cos(a),size*dm::sin(a));
    };
    for (int i = 0; i < facets; ++i) {
        paint.quad(Mat::metal,bright,rim(i,-0.062,radius),rim(i+1,-0.062,radius),
                   rim(i+1,0.062,radius),rim(i,0.062,radius));
        for (int side : {-1,1}) {
            const double x = 0.062*side;
            paint.quad(Mat::metal,i == 0 ? steel : dark,rim(i,x,radius),rim(i,x,0.085),
                       rim(i+side,x,0.085),rim(i+side,x,radius));
        }
    }
    paint.box(Mat::metal,steel,shifted(f,0,radius),0.17,0.17,0.17);
}

void body_mesh(Painter paint, const RailFrame& body) {
    paint.box(Mat::paint,white,body,2.77,2.68,19);
    paint.box(Mat::metal,steel,shifted(body,0,1.37),2.56,0.14,18.86);
    paint.box(Mat::metal,dark,shifted(body,0,-1.36),2.50,0.14,18.7);
    for (int sign : {-1,1}) {
        const double side = 1.39*sign;
        paint.box(Mat::paint,blue,shifted(body,side,-0.7),0.02,0.43,18.96);
        paint.box(Mat::paint,yellow,shifted(body,side,1.01),0.02,0.13,18.96);
        for (int i = -4; i <= 4; ++i) {
            if (i == -3 || i == 3) {
                paint.box(Mat::paint,blue,shifted(body,side*1.012,-0.15,2*i),0.04,2.32,1.39);
                for (int door : {-1,1})
                    paint.box(Mat::glass,dark,shifted(body,side*1.03,0.34,2*i+door*0.32),0.022,0.75,0.54);
            } else {
                paint.box(Mat::glass,0xff392819,shifted(body,side,0.3,2*i),0.03,1.05,1.74);
            }
        }
        paint.box(Mat::glass,dark,shifted(body,0,0.31,9.505*sign),2.4,1.02,0.032);
        for (int lamp : {-1,1}) paint.box(Mat::paint,sign > 0 ? yellow : red,shifted(body,lamp,-0.55,9.51*sign),0.24,0.16,0.04);
    }
}

void bogie_mesh(Painter paint, const RailFrame& bogie, const RailTrack& track) {
    if (track.suspended) {
        paint.box(Mat::metal,steel,shifted(bogie,0,0.5),0.68,0.22,3.55);
        paint.box(Mat::metal,dark,shifted(bogie,0.45,-0.36),0.27,1.8,1.18);
    } else {
        paint.box(Mat::metal,dark,shifted(bogie,0,0.87),track.gauge+0.12,0.4,3.64);
    }
}

void wheel_set(Painter paint, const RailFrame& axle, const RailTrack& track, double rotation) {
    if (track.suspended) wheel(paint,axle,0.25,rotation);
    else {
        for (int side : {-1,1}) wheel(paint,shifted(axle,side*track.head()),0.46,rotation);
        paint.box(Mat::metal,dark,shifted(axle,0,0.46),track.gauge+0.42,0.12,0.12);
    }
}

void coach(Painter paint, const RailCar& car, const RailTrack& track) {
    body_mesh(paint,car.body);
    for (const auto& bogie : car.bogies) bogie_mesh(paint,bogie,track);
    for (const auto& axle : car.axles) wheel_set(paint,axle.frame,track,axle.rotation);
}
}  // namespace

std::array<RailChunk,4> rail_car_parts(const RailTrack& track) {
    std::array<RailChunk,4> parts;
    const RailFrame local{{},{0,0,1},{1,0,0},{0,1,0}};
    body_mesh({parts[0]},local);
    bogie_mesh({parts[1]},local,track);
    wheel_set({parts[2]},shifted(local,0,track.suspended ? -0.25 : -0.46),track,0);
    Painter{parts[3]}.box(Mat::metal,dark,local,0.21,0.18,1);
    return parts;
}


void rail_car_mesh(const Railway& r, const RailRoute& route, std::size_t index, double travel, RailChunk& out) {
    if (route.legs.empty() || index >= route.service.cars) return;
    Painter paint{out};
    const auto car = r.car(route,index,travel,travel);
    if (index) paint.beam(Mat::metal,dark,r.car(route,index-1,travel,travel).rear,car.front,0.21,0.18);
    coach(paint,car,r.tracks[route.service.start]);
}

void rail_train_mesh(const Railway& r, const RailRoute& route, double travel, RailChunk& out) {
    if (route.legs.empty()) return;
    Painter paint{out};
    RailPoint previous{};
    for (std::size_t n = 0; n < route.service.cars; ++n) {
        const auto car = r.car(route,n,travel,travel);
        if (n) paint.beam(Mat::metal,dark,previous,car.front,0.21,0.18);
        coach(paint,car,r.tracks[route.service.start]);
        previous = car.rear;
    }
}
}  // namespace jage::roads
