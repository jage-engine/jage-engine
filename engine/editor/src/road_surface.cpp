#include "road_window.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>

#include "jage/core/profiler.hpp"

namespace jage::editor::road_window {
const roads::Thing* Drawing::foot(std::string_view id) const {
    for (const auto& t : review.feet) if (t.id == id) return &t;
    return nullptr;
}
const Value* Drawing::thing(std::string_view id) const {
    for (const auto& t : network.things) if (str(t,"id") == id) return &t;
    return nullptr;
}
const Value* Drawing::part(std::string_view id) const {
    for (const auto& t : network.things) if (str(t,"part") == id) return &t;
    return nullptr;
}

namespace {
std::string_view reaction(roads::RoadAnswer answer) {
    using enum roads::RoadAnswer;
    switch (answer) {
        case Round: return "rounded kerb";
        case Island: return "traffic island";
        case Split: return "lanes split";
        case Narrow: return "road narrows";
        case StepBack: return "road shifts";
        case Stand: return "road unchanged";
        case Auto: return {};
    }
    return {};
}
}  // namespace

std::string pillar_title(std::string_view part) {
    const auto slash = part.find('/');
    if (slash == std::string_view::npos) return "Pillar";
    const auto index = part.substr(slash+1);
    std::uint32_t n = 0;
    const auto end = index.data()+index.size();
    const auto parsed = std::from_chars(index.data(),end,n);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return "Pillar";
    return "Pillar "+std::to_string(n+1);
}

void Drawing::build_surface() {
    JAGE_PROFILE_ZONE("editor.roads.things","editor");
    auto source = network;
    for (const auto& [id,obj] : objects) if (!obj.placed.is_null()) source.things.push_back(obj.placed);
    roads::Problems issues;
    const auto mesh = roads::build_street(source,kinds,ground,issues,roads::StreetLevel::strip,review);
    for (std::size_t i = 0; i < review.feet.size(); ++i) {
        const auto& t = review.feet[i];
        auto& row = responses[t.id];
        const auto obj = objects.find(t.id);
        if (obj != objects.end() && !obj->second.name.empty()) row.title = obj->second.name;
        else if (t.building) row.title = "Building corner";
        else if (t.radius > 0 || t.id.contains('/')) row.title = pillar_title(t.id);
        else row.title = "Obstacle";
        row.height = obj == objects.end() ? ground(t.at)+t.lift : static_cast<double>(obj->second.world.at(1,3));
        row.outlines = {t.outline(0),t.outline(t.clear),t.outline(t.clear+t.lane)};
        if (i < review.answers.size()) row.answer = reaction(review.answers[i].done);
        row.label = row.answer.empty() ? row.title : row.title+": "+row.answer;
    }
    const auto check = [&](const roads::Thing& t, const roads::Problem& detail) {
        street_checks.emplace(checks.size(),detail);
        checks.emplace_back(Object{{"type","thing"},{"foot",true},{"on",t.id},{"at",pair(t.at)},{"text",detail.sentence}});
    };
    for (const auto& c : review.contacts) {
        const auto& t = review.feet[c.thing];
        auto& row = responses[t.id];
        const auto& way = review.arms[c.arm];
        if (const auto it = lines.find(way); it != lines.end()) {
            const auto sample = it->second.at(c.metre);
            const auto distance = [&](XZ p){ return std::hypot(p.x-t.at.x,p.z-t.at.z); };
            if (!row.road || distance(sample.position) < distance(row.road->position)) row.road = sample;
        }
        const auto& reason = row.reasons.emplace_back(roads::Problem{t.id,c.in_lane ? std::string(roads::answer_name(c.answer)) : "beside",
            row.label,roads::Level::info,{way,c.metre,c.width,t.clear}});
        if (c.in_lane) check(t,reason);
    }
    for (const auto& t : review.feet) {
        auto& row = responses.at(t.id);
        if (row.road) continue;
        double best = 1e20;
        for (const auto& way : review.arms) {
            const auto it = lines.find(way);
            if (it == lines.end()) continue;
            const auto near = it->second.nearest(t.at);
            if (near.distance >= best) continue;
            best = near.distance;
            row.road = it->second.at(near.metre);
        }
    }
    for (auto& p : issues) {
        if (const auto* t = foot(p.item)) {
            auto& response = responses.at(t->id);
            response.issues.push_back(p.sentence);
            if (p.field.starts_with("needs.") && p.measure.required == 0) {
                const auto it = std::find_if(response.reasons.begin(),response.reasons.end(),[&](const auto& reason){
                    return p.measure.way.empty() || reason.measure.way == p.measure.way;
                });
                if (it != response.reasons.end()) {
                    p.measure.way = it->measure.way;
                    p.measure.metre = it->measure.metre;
                    if (p.field == "needs.lane") p.measure.required = t->lane;
                    if (p.field == "needs.clear") {
                        const auto i = static_cast<std::size_t>(t-review.feet.data());
                        if (i < review.answers.size()) p.measure.actual = review.answers[i].clear;
                        p.measure.required = t->clear;
                    }
                    if (p.field == "needs.answer") p.field = it->field;
                }
            }
            response.reasons.push_back(p);
            check(*t,p);
        } else {
            p.level = roads::Level::warning;
            problems.push_back(std::move(p));
        }
    }
    for (std::size_t i = 0; i < mesh.batches.size(); ++i) {
        const auto& batch = mesh.batches[i];
        // Cull runs of adjacent triangles without transforming the whole street on every frame.
        for (std::size_t start = 0; start < batch.indices.size(); start += 768) {
            auto& run = surface.emplace_back();
            run.material = static_cast<roads::StreetMaterial>(i);
            const auto end = std::min(start+768,batch.indices.size());
            run.points.reserve(end-start);
            run.indices.reserve(end-start);
            for (std::size_t j = start; j < end; ++j) {
                const auto& v = batch.vertices[batch.indices[j]];
                const XZ p{static_cast<double>(mesh.origin_x)+static_cast<double>(v.x),static_cast<double>(mesh.origin_z)+static_cast<double>(v.z)};
                run.low.x = std::min(run.low.x,p.x);
                run.low.z = std::min(run.low.z,p.z);
                run.high.x = std::max(run.high.x,p.x);
                run.high.z = std::max(run.high.z,p.z);
                run.indices.push_back(static_cast<std::uint32_t>(run.points.size()));
                run.points.push_back(p);
            }
        }
    }
}

void paint_surface(const State& st, const Element& e, ui::DrawList& out, const Rect& r) {
    const auto& d = st.finished ? *st.finished : *st.drawing;
    if (d.surface.empty()) return;
    const std::array colors{token(e,"--bg-1"),token(e,"--fg-dim"),token(e,"--selection"),token(e,"--bg-0"),
                            token(e,"--fg"),token(e,"--fg-strong"),token(e,"--ok")};
    static_assert(std::tuple_size_v<decltype(colors)> == static_cast<std::size_t>(roads::StreetMaterial::count));
    std::vector<ui::MeshVertex> vertices;
    for (const auto& run : d.surface) {
        const auto lo = st.map.screen(r,run.low), hi = st.map.screen(r,run.high);
        if (hi.x < static_cast<double>(r.x) || hi.z < static_cast<double>(r.y) ||
            lo.x > static_cast<double>(r.x+r.width) || lo.z > static_cast<double>(r.y+r.height)) continue;
        vertices.clear();
        vertices.reserve(run.points.size());
        const auto tint = colors[static_cast<std::size_t>(run.material)];
        for (const auto p : run.points) {
            const auto q = st.map.screen(r,p);
            vertices.push_back({static_cast<float>(q.x),static_cast<float>(q.z),0,0,tint});
        }
        out.mesh(vertices,run.indices,0);
    }
}

namespace {
void boundary(const std::vector<XZ>& line, ui::DrawList& out, XZ c, double zoom, ui::Color color) {
    if (line.empty()) return;
    auto last = line.back();
    for (const auto p : line) {
        out.line(static_cast<float>(c.x+last.x*zoom),static_cast<float>(c.z+last.z*zoom),
                 static_cast<float>(c.x+p.x*zoom),static_cast<float>(c.z+p.z*zoom),1.5f,color);
        last = p;
    }
}
}  // namespace

Rect Response::label_box(XZ at, XZ centre, double zoom, bool selected, float box_width, float box_height) const {
    XZ normal{1,0};
    double reach = 0;
    if (road) {
        normal = {road->direction.z,-road->direction.x};
        const double side = (at.x-road->position.x)*normal.x+(at.z-road->position.z)*normal.z;
        if (side < 0) normal = {-normal.x,-normal.z};
        reach = std::max(0.,(side < 0 ? road->right : road->left)-std::abs(side));
    }
    for (const auto p : outlines[selected ? 2 : 1]) reach = std::max(reach,p.x*normal.x+p.z*normal.z);
    const double half_w = static_cast<double>(box_width)*0.5, half_h = static_cast<double>(box_height)*0.5;
    const double shift = reach*zoom+6+std::abs(normal.x)*half_w+std::abs(normal.z)*half_h;
    return {static_cast<float>(centre.x+normal.x*shift-half_w),static_cast<float>(centre.z+normal.z*shift-half_h),box_width,box_height};
}

void paint_things(const State& st, const Element& e, ui::DrawList& out, const Rect& r) {
    const auto& d = st.finished ? *st.finished : *st.drawing;
    if (d.review.feet.empty()) return;
    const auto accent = token(e,"--accent"), fg = token(e,"--fg-strong"), warning = token(e,"--warning"), lane = token(e,"--ok");
    const auto background = token(e,"--bg-3");
    float pad = 4, radius = 3;
    (void)e.custom_style().try_get("--space-2",pad);
    (void)e.custom_style().try_get("--radius-sm",radius);
    const float radii[]{radius,radius,radius,radius};
    const auto* fonts = out.paint_fonts();
    ui::TextStyle style;
    style.font_size = e.style().font_size;
    (void)e.custom_style().try_get("--w-tooltip",style.max_width);
    for (const auto& t : d.review.feet) {
        const bool dragged = st.drag.active && st.drag.handle.id == t.id;
        const bool selected = dragged || st.selected.id == t.id;
        const auto at = dragged ? st.drag.now : t.at;
        const auto c = st.map.screen(r,at);
        if (!r.contains(static_cast<float>(c.x),static_cast<float>(c.z)) && !selected) continue;
        const auto& result = d.responses.at(t.id);
        const auto color = !result.issues.empty() ? warning : selected ? accent : fg;
        if (selected) {
            boundary(result.outlines[2],out,c,st.map.zoom,lane);
            boundary(result.outlines[1],out,c,st.map.zoom,warning);
        }
        boundary(result.outlines[0],out,c,st.map.zoom,color);
        if (!selected && st.map.zoom < 10) continue;
        if (!fonts) continue;
        const auto text = ui::layout_text(result.label,style,*fonts);
        const float mark = result.issues.empty() ? 0.f : style.font_size;
        const auto box = result.label_box(at,c,st.map.zoom,selected,text.width+mark+2*pad,text.height+2*pad);
        out.rect(box,background,radii);
        if (mark > 0) {
            const float x = box.x+pad, y = box.y+box.height*0.5f, h = mark/3;
            const float triangle[]{x,y+h,x+h,y-h,x+2*h,y+h};
            out.polygon(triangle,warning);
        }
        out.text(text,*fonts,box.x+pad+mark,box.y+pad,color,style.font_size);
    }
}
}  // namespace jage::editor::road_window
