#include "road_window.hpp"

#include <algorithm>
#include <cmath>

namespace jage::editor::road_window {
namespace {
struct Profile {
    const roads::Way* way = nullptr;
    const roads::Line* line = nullptr;
    const Path* path = nullptr;
    double low = 0, high = 0;
    Rect chart;
    explicit Profile(const State& st, Rect box) {
        if (!st.drawing || box.width <= 80 || box.height <= 64) return;
        const auto& d = *st.drawing;
        const auto& id = st.selected.way;
        const auto it = d.lines.find(id);
        if (it == d.lines.end()) return;
        line = &it->second;
        path = &d.paths.at(id);
        chart = {box.x+48,box.y+24,box.width-64,box.height-46};
        low = high = path->ground.front();
        for (std::size_t i = 0; i < path->samples.size(); ++i) {
            low = std::min({low,path->samples[i].height,path->ground[i]});
            high = std::max({high,path->samples[i].height,path->ground[i]});
        }
        low = std::floor(low)-2;
        high = std::ceil(high)+2;
        way = d.way(id);
    }
    float x(double m) const { return chart.x+chart.width*static_cast<float>(m/line->length()); }
    float y(double h) const { return chart.y+chart.height*static_cast<float>((high-h)/(high-low)); }
    double height(float py) const { return high-static_cast<double>((py-chart.y)/chart.height)*(high-low); }
    double metre(const Value& span, std::string_view key) const {
        const auto p = roads::parse_place(str(span,key));
        return p ? line->metres(*p).value_or(0) : 0;
    }
};

std::string metres(double n) { return core::json::shortest_number(std::round(n*10)/10)+" m"; }
void paint_profile(Session& s, Element& e, ui::DrawList& out, const Rect& r) {
    const auto& st = road_window::state(s);
    Profile p(st,r);
    if (!p.way) return;
    const auto& w = *p.way;
    const auto& d = *st.drawing;
    const auto accent = token(e,"--accent"), fg = token(e,"--fg"), dim = token(e,"--fg-dim");
    const auto cut = token(e,"--play"), fill = token(e,"--ok"), grid = token(e,"--line");
    const auto label = [&](float x, float y, const std::string& value){
        if (const auto* fonts = out.paint_fonts()) {
            ui::TextStyle style;
            style.font_size = e.style().font_size;
            out.text(ui::layout_text(value,style,*fonts),*fonts,x,y,fg,style.font_size);
        }
    };
    out.push_clip(r);
    out.rect(r,token(e,"--bg-1"));
    for (int i = 0; i <= 4; ++i) {
        const double h = p.low+i*(p.high-p.low)/4;
        const double m = p.line->length()*i/4;
        out.line(p.chart.x,p.y(h),p.x(p.line->length()),p.y(h),1,grid);
        if (p.chart.height > 100 || i%2 == 0) label(r.x,p.y(h)-6,metres(h));
        label(p.x(m)-(i == 4 ? 36 : 0),r.y+r.height-18,metres(m));
    }
    for (const auto& span : d.network.stretches) if (str(span,"on") == w.id && span.find("as")) {
        const auto a = p.x(p.metre(span,"from")), b = p.x(p.metre(span,"to"));
        out.rect({a,r.y,b-a,18},token(e,"--selection"));
        const auto& type = str(span,"as");
        label(a+2,r.y+1,type == "bridge" ? "Bridge" : type == "tunnel" ? "Tunnel" :
              type == "wall" ? "Wall" : "Ground");
    }
    const auto junction = [&](double m) {
        out.line(p.x(m),p.chart.y,p.x(m),r.y+r.height-20,1,accent);
        label(p.x(m)-(m == p.line->length() ? 62 : 0),p.chart.y,"Junction");
    };
    if (!w.from.is_null()) junction(0);
    if (!w.to.is_null()) junction(p.line->length());
    for (const auto& other : d.network.ways) for (const auto* end : {&other.from,&other.to})
        if (str(*end,"on") == w.id) junction(p.metre(*end,"at"));
    const auto& path = *p.path;
    float last = p.chart.x, road = p.y(path.samples.front().height), ground = p.y(path.ground.front());
    for (std::size_t i = 1; i < path.samples.size(); ++i) {
        const auto x = p.chart.x+p.chart.width*static_cast<float>(i)/static_cast<float>(path.samples.size()-1);
        const auto y = p.y(path.samples[i].height), g = p.y(path.ground[i]);
        auto c = y > g ? cut : fill;
        c.a = token(e,"--selection").a;
        const float band[]{last,ground,x,g,x,y,last,road};
        if (std::abs(y-g) > 0.1f) out.polygon(band,c);
        out.line(last,ground,x,g,1,dim);
        out.line(last,road,x,y,2,accent);
        last = x;
        road = y;
        ground = g;
    }
    for (const auto& mark : w.points) {
        const auto m = p.line->metres({mark.id,0});
        if (!m) continue;
        const auto id = w.id+"."+mark.id;
        const auto x = p.x(*m), y = p.y(p.line->at(*m).height);
        const float radii[]{5,5,5,5};
        out.rect({x-5,y-5,10,10},id == st.selected.id ? accent : fg,radii);
        if (st.drag.active && st.drag.handle.id == id) {
            const auto h = p.y(st.drag.change);
            out.line(x,y,x,h,2,fill);
            out.rect({x-5,h-5,10,10},accent,radii);
            label(x+8,h,metres(st.drag.change));
        }
    }
    out.pop_clip();
}

class HeightProfile final : public Panel {
public:
    std::string_view id() const noexcept override { return "road_profile"; }
    bool holds_pointer(Session& s) override { return active_ && road_window::state(s).drag.active; }
    void build(Session& s, Element& root) override {
        auto& st = road_window::state(s);
        if (!st.drawing || st.selected.way.empty()) {
            add_child(root,"Label","","jage-hint","Select a way in Roads.");
            return;
        }
        auto& row = bar(root);
        add_child(row,"Label","road-height-title","jage-row--primary jage-road-single",way_title(st,st.selected.way))
            .set_attribute("tooltip",st.selected.way);
        const auto key = [&](const std::string& id, const char* text) {
            auto& item = add_child(row,"VisualElement","","jage-road-key");
            add_child(item,"VisualElement","road-swatch-"+id,"jage-road-swatch jage-road-key-"+id);
            add_child(item,"Label","","jage-dim",text);
        };
        key("ground","Ground");
        key("road","Road");
        key("cut","Cut");
        key("fill","Fill");
        add_child(row,"VisualElement","","jage-grow");
        add_child(row,"Label","road-height-hint","jage-dim","Drag a point to change height");
        auto& plot = add_child(root,"VisualElement","road-height","jage-road-map");
        plot.on_paint = [&s](Element& e, ui::DrawList& out, const Rect& r){ paint_profile(s,e,out,r); };
        plot.on_pointer = [&s,this](Element& e, const ui::PointerEventRef& ev) {
            auto& now = road_window::state(s);
            Profile p(now,e.box().world);
            if (!p.way) return;
            e.mark_paint_dirty();
            auto& drag = now.drag;
            if (ev.kind == "down") {
                float best = 12;
                active_ = false;
                for (const auto& mark : p.way->points) {
                    const auto m = p.line->metres({mark.id,0});
                    if (!m) continue;
                    const double h = p.line->at(*m).height;
                    const auto dist = std::hypot(ev.x-p.x(*m),ev.y-p.y(h));
                    if (dist >= best) continue;
                    best = dist;
                    drag = {};
                    drag.handle = {p.way->id+"."+mark.id,p.way->id,mark.at};
                    drag.start = drag.now = mark.at;
                    drag.active = active_ = true;
                    drag.change = h;
                    start_ = ev.y;
                }
                if (active_ && e.document()) (void)e.document()->capture_pointer(e,ev.pointer_id);
            } else if (active_ && drag.active && (ev.kind == "move" || ev.kind == "up")) {
                drag.change = p.height(ev.y);
                drag.operation = Object{{"op","set"},{"on",drag.handle.id},{"set",Object{{"y",drag.change},{"lift",nullptr}}}};
                ++now.serial;
                if (ev.kind == "up") {
                    active_ = false;
                    if (e.document()) e.document()->release_pointer(e,ev.pointer_id);
                    now.pending.reset();
                    now.selected = drag.handle;
                    if (std::abs(ev.y-start_) > 1) edit(s,drag.operation);
                    else select(s,drag.handle,false);
                    drag = {};
                }
            } else if (ev.kind == "cancel") { active_ = false; cancel(now); }
        };
    }
private:
    bool active_ = false;
    float start_ = 0;
};
}  // namespace
std::unique_ptr<Panel> make_profile() { return std::make_unique<HeightProfile>(); }
}  // namespace jage::editor::road_window
