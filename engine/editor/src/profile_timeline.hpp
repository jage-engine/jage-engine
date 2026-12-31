#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <map>
#include <utility>
#include <string>
#include <vector>

#include "profile_memory.hpp"
#include "jage/platform/profile_recording.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

namespace jage::editor {

class ProfileTimeline {
    using Row = core::TracePacket;
    using Kind = core::TraceKind;
    using Time = std::int64_t;
    using Color = ui::Color;
    struct Hit { ui::Rect rect; Time start, end; std::string name; };
    static constexpr Color dim{.62f,.66f,.71f,1}, fg{.86f,.88f,.91f,1}, ink{.08f,.1f,.12f,1};
    static constexpr Color red{1,.42f,.43f,1}, green{.38f,.76f,.47f,1}, blue{.27f,.61f,.99f,1};
    static constexpr Color grid{.2f,.22f,.25f,1}, selection{.18f,.28f,.39f,1};
    static Color color(std::string_view area) {
        if (area == kUnnamedArea) return {.54f,.56f,.59f,1};
        if (area.starts_with("GPU texture") || area == "GPU: other textures") return {.3f,.76f,.73f,1};
        if (area.starts_with("GPU")) return {.89f,.66f,.23f,1};
        if (area == "Profiler") return {.33f,.36f,.4f,1};
        if (area == "Managed" || area == "Scripting" || area == "scripting") return {.56f,.49f,.89f,1};
        if (area == "Terrain GPU" || area == "Terrain" || area == "terrain") return {.88f,.48f,.36f,1};
        if (area == "World" || area == "World and objects" || area == "Streaming" || area == "Scene" || area == "streaming") return green;
        if (area == "Meshes GPU" || area == "Rendering" || area == "Rendering lists" || area == "Meshes in memory" || area == "Shader graphs" || area == "renderer") return {.89f,.66f,.23f,1};
        if (area == "Audio" || area == "audio") return dim;
        if (area == "Textures" || area == "Textures GPU" || area == "platform" || area == "assets" || area == "Asset index" || area.starts_with("Assets waiting")) return {.3f,.76f,.73f,1};
        return blue;
    }
    static void label(ui::DrawList& out, float x, float y, float width, std::string_view value, Color tint = fg) {
        const auto* fonts = out.paint_fonts();
        if (!fonts || width < 6 || value.empty()) return;
        ui::TextStyle style;
        style.font_size = 12;
        out.push_clip({x,y,width,17});
        out.text(ui::layout_text(value, style, *fonts), *fonts, x, y, tint, style.font_size);
        out.pop_clip();
    }
    static std::string seconds(Time t) {
        char buf[40];
        std::snprintf(buf, sizeof(buf), t < 1'000'000'000 ? "%.0f ms" : "%.1f s", static_cast<double>(t) / (t < 1'000'000'000 ? 1e6 : 1e9));
        return buf;
    }
    static Time tick_interval(Time span, float width) {
        const auto count = std::max<Time>(1,static_cast<Time>(width/125));
        const Time target = (span+count-1)/count;
        Time magnitude = 1;
        while (magnitude*10 <= target) magnitude *= 10;
        for (const int step : {1,2,5,10}) if (step*magnitude >= target) return step*magnitude;
        return magnitude;
    }
    static std::string axis_label(Time t, Time step) {
        if (!t) return "0";
        if (step < 1000) return std::to_string(t)+" ns";
        if (step < 1'000'000) return std::to_string(t/1000)+" us";
        if (step < 100'000'000) return std::to_string(t/1'000'000)+" ms";
        return seconds(t);
    }
    using Areas = ProfileAreas;
    std::map<Time,Areas> samples_;
    std::map<Time,Time> totals_;
    struct Beside { Time mapped = 0, reserved = 0; };
    std::map<Time,Beside> beside_;
    std::vector<std::pair<Time,Time>> resident_;
    float memory_top_ = 0;
    bool measuring_ = false;
    Time press_time_ = 0;
    static std::string mib(Time bytes) {
        char text[48];
        std::snprintf(text,sizeof(text),"%.1f MiB",static_cast<double>(bytes)/1048576.);
        return text;
    }
    void memory(ui::DrawList& out, float split, float right, float base, float limit) {
        Time peak = 1;
        for (auto [stamp,bytes] : resident_) if (stamp >= left_ && stamp <= left_+span_) peak = std::max(peak,bytes);
        float px = plot_, py = base;
        bool first = true;
        for (auto [stamp,bytes] : resident_) {
            if (stamp < left_ || stamp > left_+span_) continue;
            const float xx = x(stamp), yy = base-(base-memory_top_-3)*static_cast<float>(bytes)/static_cast<float>(peak);
            if (!first) {
                out.rect({px,py,xx-px,base-py},{.15f,.25f,.36f,.8f});
                out.line(px,py,xx,yy,1.3f,blue);
            }
            first = false; px = xx; py = yy;
        }
        if (first) label(out,plot_+8,memory_top_+8,width_-16,"No resident samples in this interval",dim);
        if (!first && base-memory_top_ > 35) label(out,plot_-std::min(168.f,width_*.23f),memory_top_+18,158,"RSS "+mib(peak),dim);
        if (right-split < 100) return;
        if (samples_.empty()) {
            label(out,split+10,bottom_+30,right-split-20,"No memory breakdown recorded",dim);
            return;
        }
        const auto at = [&](Time t) {
            const auto upper = samples_.upper_bound(t);
            return upper == samples_.begin() ? upper : std::prev(upper);
        };
        auto before = at(from_), after = at(to_);
        auto sorted = profile_memory_changes(before->second,after->second);
        const auto descending = [](const ProfileAreaRow& a,const ProfileAreaRow& b) { return a.bytes > b.bytes; };
        std::stable_sort(sorted.begin(),sorted.end(),descending);
        const Beside beside = beside_.contains(after->first) ? beside_.at(after->first) : Beside{};
        if (beside.mapped > 0) label(out,split+10,limit -= 21,right-split-20,"Mapped files outside the total    "+mib(beside.mapped),dim);
        if (beside.reserved > 0) label(out,split+10,limit -= 21,right-split-20,"Freed and kept reserved, not all resident    "+mib(beside.reserved),dim);
        const auto capacity = static_cast<std::size_t>(std::max(0.f,(limit-bottom_-64)/21));
        if (capacity >= 2 && sorted.size() > capacity) {
            const auto rest = std::find_if(sorted.begin(),sorted.end(),[](const auto& row){ return row.area == kUnnamedArea; });
            if (rest != sorted.end()) std::rotate(rest,rest+1,sorted.end());
            ProfileAreaRow other{"Other named areas",0,0};
            for (auto i=capacity-2;i+1<sorted.size();++i) {
                other.bytes += sorted[i].bytes;
                *other.change += sorted[i].change.value_or(0);
            }
            sorted[capacity-2] = std::move(other);
            sorted[capacity-1] = sorted.back();
            sorted.resize(capacity);
            std::stable_sort(sorted.begin(),sorted.end(),descending);
        }
        const float u = (right-split)/100;
        const Time total = totals_.find(after->first)->second;
        const auto sum = mib(total) + (to_ == data.first_picture ? " at the first picture" : " at "+seconds(to_));
        label(out,split+std::max(120.f,right-split-222),bottom_+6,214,sum);
        float start = split+10;
        Time accumulated = 0, divided = 0;
        for (const auto& row : sorted) divided += row.bytes;
        divided = std::max(divided,total);  // owners can hold more than is resident
        for (const auto& [area,bytes,change] : sorted) {
            if (!bytes || !divided) continue;
            accumulated += bytes;
            const float edge = split+10+(right-split-20)*static_cast<float>(static_cast<double>(accumulated)/static_cast<double>(divided));
            out.rect({start,bottom_+30,std::max(0.f,edge-start-1),13},color(area));
            start = edge;
        }
        float y = bottom_+49;
        label(out,split+10,y,40*u,"Area",dim);
        label(out,split+42*u,y,23*u,"Now",dim);
        label(out,split+65*u,y,34*u,from_ ? "Change" : "Since start",dim);
        for (const auto& [area,bytes,change] : sorted) {
            y += 21;
            if (y+15 > limit) break;
            const auto tint = color(area);
            out.rect({split+9,y+4,7,7},tint);
            label(out,split+20,y,42*u-22,area);
            label(out,split+42*u,y,23*u,mib(bytes));
            label(out,split+65*u,y,23*u,change ? (*change>0 ? "+" : "")+mib(*change) : "not known",dim);
            if (sorted.front().bytes > 0) out.rect({split+88*u,y+5,10*u*static_cast<float>(bytes)/static_cast<float>(sorted.front().bytes),5},tint);
        }
    }
    std::vector<Hit> hits_;
    std::vector<const Row*> steps_;
    Time duration_ = 1, left_ = 0, span_ = 1, from_ = 0, to_ = 1, last_click_ = -1, anchor_ = 0;
    float list_height_ = 0;
    float plot_ = 0, width_ = 1, bottom_ = 0, press_ = 0, last_x_ = 0, last_y_ = 0;
    bool down_ = false, moved_ = false;
    std::size_t offset_ = 0;
    std::uint32_t main_ = 0;
    std::vector<const Row*> lines_;
    std::size_t line_offset_ = 0;
    float log_top_ = 0, log_end_ = 0;
    std::string chosen_, filter_;
    float x(Time t) const {
        return plot_ + width_ * static_cast<float>(std::clamp(static_cast<double>(t - left_) / static_cast<double>(span_), 0.0, 1.0));
    }
    void list() {
        steps_.clear();
        offset_ = 0;
        log.clear();
        lines_.clear();
        line_offset_ = 0;
        for (const auto& p : data.rows) {
            if (p.kind == Kind::Log && p.start >= from_ && p.start <= to_) {
                if (lines_.empty()) log = p.name;
                lines_.push_back(&p);
                continue;
            }
            if (p.start >= left_ + span_ || p.end < left_) continue;
            if (p.kind == Kind::Step && !(p.thread & 0x80000000u)) {
                if (filter_.empty() || std::string_view(p.name).find(filter_) != std::string_view::npos) steps_.push_back(&p);
            } else if (p.kind == Kind::Zone && (!filter_.empty() || view == 1) && p.start <= to_ && p.end >= from_ &&
                       std::string_view(p.name).find(filter_) != std::string_view::npos) steps_.push_back(&p);
        }
        std::stable_sort(steps_.begin(), steps_.end(), [](const Row* a, const Row* b) { return a->end - a->start > b->end - b->start; });
    }
public:
    ui::Rect log_button{};
    static float lane_height(float height) {
        return std::clamp((height-70)*.075f,18.f,55.f);
    }
    ui::Rect filter_box(const ui::Rect& r) const {
        const float width = r.width < 750 ? r.width : r.width*.64f;
        const float field = std::min(300.f,width*.42f);
        if (field < 80 || comparing) return {};
        return {width-field-10,51+8*lane_height(r.height),field,21};
    }
    platform::Recording data;
    std::string path, log, status;
    int view = 0;
    platform::ProfileComparison comparison;
    bool comparing = false;
    void select(Time from, Time to) {
        from_ = std::clamp<Time>(from,0,duration_-1);
        to_ = std::clamp<Time>(to,from_+1,duration_);
        left_ = from_;
        span_ = to_ - from_;
        chosen_ = "Selection";
        list();
    }
    void fit() {
        left_ = from_ = 0;
        span_ = to_ = view == 0 && data.first_picture ? data.first_picture : duration_;
        chosen_.clear();
        list();
    }
    void filter(std::string value) { filter_ = std::move(value); list(); }
    void adopt(platform::Recording value, std::string file) {
        data = std::move(value);
        path = std::move(file);
        duration_ = 1;
        main_ = 0;
        samples_.clear();
        totals_.clear();
        beside_.clear();
        resident_.clear();
        Areas detail;
        std::map<Time,Areas> gpu;
        Time lost = 0;
        for (const auto& p : data.rows) {
            duration_ = std::max(duration_, p.end);
            if (!(p.thread & 0x80000000u) && p.value >= 0) {
                if (p.kind == Kind::Memory && std::string_view(p.area) == "Detail") detail[p.name] = p.value;
                if (p.kind == Kind::Memory && std::string_view(p.name) == "Resident") resident_.emplace_back(p.start,p.value);
                if (p.kind == Kind::Memory && std::string_view(p.area) == "Pool") samples_[p.start][p.name] = p.value;
                if (p.kind == Kind::Memory && std::string_view(p.area) == "Total") {
                    totals_[p.start] = p.value;
                    gpu[p.start] = detail;
                }
            }
            if (p.kind == Kind::Heartbeat) main_ = p.thread;
            if (p.kind == Kind::Gap) lost += std::clamp<Time>(p.value, 0, 1'000'000'000);
        }
        for (const auto& [stamp,total] : totals_) {
            auto& pool = samples_[stamp];
            const auto amount = [&](std::string_view area) { const auto it = pool.find(std::string(area)); return it != pool.end() ? it->second : 0; };
            beside_[stamp] = {amount(kMappedArea),amount(kReservedArea)};
            auto& device = pool["Device total (named)"];
            for (const auto& [area,bytes] : gpu[stamp]) {
                const auto part = std::min(device,bytes);
                if (part > 0) pool[area] = part;
                device -= part;
            }
            if (!device) pool.erase("Device total (named)");
            pool = profile_memory_divided(std::move(pool),total);
        }
        std::erase_if(samples_,[this](const auto& pair) { return !totals_.contains(pair.first); });
        status = lost ? "Gaps in recording, " + std::to_string(lost) + " missing" : "";
        if (data.result == platform::RecordingEnd::Cancelled) status += " Play cancelled";
        if (data.result == platform::RecordingEnd::Failed) status += " Play failed";
        hits_.clear();
        fit();
    }
    void pointer(const ui::PointerEventRef& e) {
        const auto cursor = [&] { return left_ + static_cast<Time>(static_cast<double>(span_)*static_cast<double>(std::clamp((e.x-plot_)/width_,0.f,1.f))); };
        if (e.kind == "down" && e.y >= memory_top_ && e.y < bottom_ && e.x >= plot_) {
            measuring_ = true;
            press_time_ = cursor();
            return;
        }
        if (measuring_ && (e.kind == "up" || e.kind == "move")) {
            from_ = std::min(press_time_,cursor());
            to_ = std::max(press_time_,cursor());
            chosen_ = "Memory";
            if (e.kind == "up") { measuring_ = false; list(); }
            return;
        }
        if (e.kind == "wheel") {
            if (e.y >= log_top_ && e.y < log_end_ && !lines_.empty() && !chosen_.empty() && !comparing) {
                if (e.wheel_y > 0) line_offset_ = line_offset_ ? line_offset_-1 : 0;
                else line_offset_ = std::min(line_offset_+1,lines_.size()-1);
                log = lines_[line_offset_]->name;
                return;
            }
            if (e.y >= bottom_) {
                if (e.wheel_y > 0) offset_ = offset_ > 2 ? offset_ - 3 : 0;
                else {
                    const auto n = comparing ? comparison.steps.size() : steps_.size();
                    if (n) offset_ = std::min(offset_+3,n-1);
                }
                return;
            }
            const double fraction = static_cast<double>(std::clamp((e.x - plot_) / width_, 0.0f, 1.0f));
            const Time next = std::clamp<Time>(static_cast<Time>(static_cast<double>(span_) * (e.wheel_y > 0 ? .8 : 1.25)), std::min<Time>(1000, duration_), duration_);
            left_ = std::clamp<Time>(left_ + static_cast<Time>(fraction * static_cast<double>(span_ - next)), 0, duration_ - next);
            span_ = next;
            list();
        } else if (e.kind == "down") {
            const auto time = core::now();
            if (last_click_ >= 0 && time - last_click_ < 350'000'000 && std::abs(e.x - last_x_) + std::abs(e.y - last_y_) < 5) {
                fit(); last_click_ = -1; down_ = false; return;
            }
            last_click_ = time; last_x_ = press_ = e.x; last_y_ = e.y;
            anchor_ = left_; down_ = true; moved_ = false;
        } else if (e.kind == "move" && down_ && last_y_ < bottom_ && std::abs(press_ - e.x) > 3) {
            moved_ = true;
            left_ = std::clamp<Time>(anchor_ + static_cast<Time>(static_cast<double>(span_) * static_cast<double>((press_ - e.x) / width_)), 0, duration_ - span_);
        } else if (e.kind == "up" && down_) {
            down_ = false;
            const auto prior = offset_;
            if (!moved_) for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                const auto& r = it->rect;
                if (e.x < r.x || e.x >= r.x + r.width || e.y < r.y || e.y >= r.y + r.height) continue;
                from_ = it->start; to_ = it->end; chosen_ = it->name;
                break;
            }
            list();
            if (!moved_ && !chosen_.empty()) {
                const auto hit = std::find_if(steps_.begin(),steps_.end(),[&](const Row* row) {
                    return chosen_ == row->name && from_ == row->start && to_ == row->end;
                });
                if (hit != steps_.end()) {
                    const auto index = static_cast<std::size_t>(hit-steps_.begin());
                    const auto above = static_cast<std::size_t>(std::max(0.f,(list_height_-130)/21));
                    offset_ = std::max(std::min(index,prior),index > above ? index-above : 0);
                }
            }
        }
    }

    void paint(ui::DrawList& out, const ui::Rect& r) {
        hits_.clear();
        log_button = {};
        log_top_ = log_end_ = 0;
        out.push_clip(r);
        out.rect(r, {.105f,.12f,.135f,1});
        const float right = r.x + r.width;
        plot_ = r.x + std::min(176.f, r.width * .2f);
        width_ = std::max(1.f, right - plot_ - 8);
        const float top = r.y + 47;
        const float h = lane_height(r.height);
        bottom_ = top + 8 * h;
        list_height_ = r.y+r.height-bottom_;
        memory_top_ = top + (view == 2 ? 0.f : 7.f)*h;
        const Time end = view == 0 && data.first_picture ? data.first_picture : duration_;
        Time longest = 0;
        for (const auto& w : data.window) if (w.stopped && w.start < end) longest = std::max(longest, std::min(end,w.end) - w.start);
        label(out,r.x+8,r.y+4,218,seconds(end) + (data.first_picture && !view ? " to the first picture" : " recorded"));
        const bool legend = r.width >= 1290 && status.empty();
        const auto stalled = data.stood_still(0,end);
        label(out,r.x+230,r.y+4,r.width-(legend ? 808.f : 235.f),"Window stood still for " + seconds(stalled) + ", at most " + seconds(longest) + " at once   " + status,stalled || !status.empty() ? red : dim);
        if (legend) {
            float key = right-570;
            for (const char* area : {"Scripting","Textures","World","Terrain","Rendering","Editor","Audio"}) {
                out.rect({key,r.y+9,8,8},color(area));
                label(out,key+13,r.y+4,67,area,dim);
                key += 81;
            }
        }
        if (!chosen_.empty()) out.rect({x(from_),top,x(to_)-x(from_),8*h},{.14f,.18f,.23f,1});
        const Time spacing = tick_interval(span_,width_);
        for (Time t = ((left_+spacing-1)/spacing)*spacing;t<left_+span_;t+=spacing) {
            out.rect({x(t),r.y+24,1,bottom_-r.y-24},grid);
            const auto tick = axis_label(t,spacing);
            if (right-x(t) > 8+7*static_cast<float>(tick.size())) label(out,x(t)+4,r.y+26,106,tick,dim);
        }
        const char* names[] = {view == 1 ? "Frames" : "Steps","Window","Main thread","Loading","Disk","Workers","GPU","Memory"};
        const char* details[] = {view == 1 ? "choose a frame" : "what the start is doing","new pictures","CPU, 3 levels","files, textures, world","","","passes and uploads",""};
        for (int i=0;i<8;++i) {
            if (view == 2 && i != 7) continue;
            const float y = view == 2 ? top : top + h*static_cast<float>(i);
            out.rect({r.x,y,r.width,1},grid);
            label(out,r.x+8,y+2,plot_-r.x-10,names[i]);
            if (h >= 36) label(out,r.x+8,y+18,plot_-r.x-10,details[i],dim);
        }
        if (view != 2) {
        std::array<bool,7> populated{};
        std::array<int,32> last_pixel{};
        last_pixel.fill(-1);
        const auto bar = [&](Time a, Time b, float lane, float height, Color tint, std::string_view text) {
            if (b < left_ || a >= left_+span_) return;
            populated[static_cast<std::size_t>(lane)] = true;
            const ui::Rect box{x(a),top+h*lane+2,std::max(1.f,x(b)-x(a)-1),std::max(2.f,h*height-3)};
            if (box.width <= 1 && lane >= 2) {
                auto& last = last_pixel[static_cast<std::size_t>(lane*4)];
                const auto pixel = static_cast<int>(box.x-plot_);
                if (pixel == last) return;
                last = pixel;
            }
            out.rect(box,tint);
            if (box.width > 30 && box.height >= 14) label(out,box.x+3,box.y,box.width-5,text,ink);
            hits_.push_back({box,a,b,std::string(text)});
        };
        for (const auto& w : data.window) bar(w.start,w.end,1,.8f,w.stopped ? red : green,w.stopped ? "stood still " + seconds(w.end-w.start) : "draws");
        const auto columns = static_cast<std::size_t>(std::clamp(width_,1.f,2048.f));
        std::vector<double> disk(columns), workers(columns);
        const auto bin = [&](Time t) {
            return std::min(columns-1, static_cast<std::size_t>((x(t)-plot_)/width_*static_cast<float>(columns)));
        };
        Time frame = 0;
        for (const auto& p : data.rows) {
            if (p.start > left_ + span_ && (view != 1 || frame > left_ + span_)) break;
            const bool child = (p.thread & 0x80000000u) != 0;
            if (p.kind == Kind::Frame && !child && view == 1) {
                bar(frame,p.start,0,.9f,blue,"Frame " + std::to_string(p.frame)); frame = p.start;
                if (frame > left_+span_) break;
            }
            if (p.end < left_ || p.start > left_+span_) continue;
            if (p.kind == Kind::Gpu) bar(p.start,p.end,6,.48f,color("Rendering"),p.name);
            if (p.kind == Kind::Counter && p.value > 0) {
                if (std::string_view(p.name) == "file-read-bytes") disk[bin(p.start)] += static_cast<double>(p.value);
                if (std::string_view(p.name) == "stream-upload-bytes")
                    bar(p.start,p.start,6.51f,.46f,green,std::to_string(p.value)+" bytes uploaded");
            }
            if (p.kind == Kind::Zone && p.worker != core::kNoWorker) {
                const auto a = bin(p.start), b = bin(p.end);
                for (auto k=a;k<=b;++k) {
                    const Time low = left_ + span_*static_cast<Time>(k)/static_cast<Time>(columns);
                    const Time high = left_ + span_*static_cast<Time>(k+1)/static_cast<Time>(columns);
                    workers[k] += static_cast<double>(std::max<Time>(0,std::min(high,p.end)-std::max(low,p.start)));
                }
            }
            if (p.kind == Kind::Zone && !child && p.thread != main_ && p.depth < 3 &&
                (std::string_view(p.area) == "platform" || std::string_view(p.area) == "assets" || std::string_view(p.area) == "streaming"))
                bar(p.start,p.end,3.f+static_cast<float>(p.depth)/3.f,1.f/3,color(p.area),p.name);
            if (p.kind == Kind::Gap) bar(p.start,p.end,0,1,red,p.name);
            if (p.kind == Kind::Step && (child || view != 1)) {
                const auto tint = std::string_view(p.name) == "Game view and textures" ? color("Textures") : color(p.area);
                bar(p.start,p.end,child ? 3.f : 0.f,.85f,tint,p.name);
            }
            if (p.kind == Kind::Zone && p.depth < 3 && (child || p.thread == main_))
                bar(p.start,p.end,(child ? 3.f : 2.f)+static_cast<float>(p.depth)/3.f,1.f/3,color(p.area),p.name);
        }
        const auto graph = [&](const std::vector<double>& values, float lane, Color tint, double scale, const char* suffix) {
            const double peak = *std::max_element(values.begin(),values.end());
            if (peak <= 0) return;
            populated[static_cast<std::size_t>(lane)] = true;
            const float dx = width_/static_cast<float>(columns);
            const float base = top+(lane+1)*h-2;
            float previous = base;
            for (std::size_t i=0;i<columns;++i) {
                const float y = base-static_cast<float>(values[i]/peak)*(h-6);
                const float px = plot_+dx*static_cast<float>(i);
                out.rect({px,y,dx,base-y},{tint.r,tint.g,tint.b,.2f});
                out.line(px,previous,px+dx,y,1,tint);
                previous = y;
            }
            char text[64];
            std::snprintf(text,sizeof(text),"peak %.2f %s",peak*scale,suffix);
            if (h > 34) label(out,r.x+8,top+lane*h+18,plot_-r.x-10,text,dim);
        };
        const double rate = static_cast<double>(columns)/static_cast<double>(span_);
        graph(disk,4,color("platform"),rate*1000,"MB/s");
        graph(workers,5,blue,rate,"busy");
        const char* empty[] = {view == 1 ? "No frames recorded" : "No startup steps recorded",
            "No window activity recorded", "No main thread zones recorded", "No loading recorded",
            "No file reads recorded", "No worker jobs recorded", "No GPU passes or uploads recorded"};
        for (std::size_t i=0;i<populated.size();++i)
            if (!populated[i]) label(out,plot_+8,top+h*(static_cast<float>(i)+.5f)-8,width_-16,empty[i],dim);
        }
        out.rect({r.x,bottom_,r.width,r.height},{.135f,.15f,.17f,1});
        const float split = r.x + (r.width < 750 ? r.width : r.width*.64f);
        const float unit = (split-r.x)/100;
        if (comparing) {
            label(out,r.x+9,bottom_+6,r.width-12,std::string("Compare    ")+comparison.verdict());
            const float col = r.width/100;
            const auto write = [&](float pos, float w, float y, std::string_view text, Color c = fg) {
                label(out,r.x+8+pos*col,y,col*w-10,text,c);
            };
            float y = bottom_+29;
            write(0,40,y,"Step"); write(40,20,y,"Baseline"); write(60,20,y,"Current"); write(80,20,y,"Change");
            for (auto i=offset_;i<comparison.steps.size() && y+39<r.y+r.height;++i) {
                const auto& row = comparison.steps[i];
                y += 21;
                write(0,40,y,row.name);
                write(40,20,y,row.before < 0 ? "Missing" : seconds(row.before));
                write(60,20,y,row.after < 0 ? "Missing" : seconds(row.after));
                if (row.before >= 0 && row.after >= 0) {
                    const auto delta = row.after-row.before;
                    write(80,20,y,(delta > 0 ? "+" : delta < 0 ? "-" : "")+seconds(std::abs(delta)),delta > 0 ? red : green);
                }
            }
            out.pop_clip();
            return;
        }
        const float field_width = filter_box(r).width;
        label(out,r.x+9,bottom_+6,split-r.x-field_width-24,"Slowest steps    " + chosen_ + (chosen_.empty() ? "" : "    " + seconds(to_-from_)));
        label(out,split+10,bottom_+6,right-split-10,"Memory by area");
        memory(out,split,right,bottom_-3,r.y+r.height);
        const auto cell = [&](float column, float size, float y, std::string_view text, Color tint = fg) {
            label(out,r.x+8+column*unit,y,size*unit-9,text,tint);
        };
        float y = bottom_+29;
        cell(0,32,y,"Step",dim); cell(32,16,y,"Area",dim); cell(48,11,y,"Starts at",dim);
        cell(59,12,y,"Time",dim); cell(71,18,y,"Share of start",dim); cell(89,11,y,"Stood still",dim);
        const float lower = r.y+r.height;
        const auto expand = [&](float pos, bool stopped) {
            const float top_line = pos+17;
            const auto available = std::max(0,static_cast<int>((lower-top_line)/20));
            if (!available) return pos;
            const auto count = std::min<std::size_t>(std::min<std::size_t>(3,static_cast<std::size_t>(available)),lines_.size()-line_offset_);
            log_top_ = top_line;
            log_end_ = top_line+20*static_cast<float>(std::max<std::size_t>(count,1));
            out.rect({r.x,top_line,split-r.x,log_end_-top_line},selection);
            if (!count) {
                cell(2,96,top_line+2,stopped ? "No picture was drawn. No log entries in this interval." : "No log entries in this interval.",dim);
            } else {
                log_button = {split-r.x-100,top_line-r.y,91,20};
                for (std::size_t j=0;j<count;++j) {
                    const auto& line = *lines_[line_offset_+j];
                    const float line_y = top_line+2+20*static_cast<float>(j);
                    cell(2,12,line_y,seconds(line.start),dim);
                    label(out,r.x+14*unit,line_y,86*unit-112,line.name,j ? dim : fg);
                }
            }
            return log_end_-17;
        };
        const auto matches = [&](const Row* row) { return chosen_ == row->name && from_ == row->start && to_ == row->end; };
        if (!chosen_.empty() && std::none_of(steps_.begin(),steps_.end(),matches)) y = expand(y,false);
        for (auto i=offset_;i<steps_.size() && y+38<lower;++i) {
            const auto& p = *steps_[i];
            y += 21;
            const ui::Rect row{r.x,y-2,split-r.x,21};
            const bool selected = matches(&p);
            if (selected) out.rect(row,selection);
            hits_.push_back({row,p.start,p.end,p.name});
            const Color tint = std::string_view(p.name) == "Game view and textures" ? color("Textures") : color(p.area);
            const auto dt = p.end-p.start;
            const float share = std::min(1.f,static_cast<float>(dt)/static_cast<float>(end));
            out.rect({r.x+4,y+5,6,6},tint);
            cell(1,31,y,p.name); cell(32,16,y,p.area,dim); cell(48,11,y,seconds(p.start),dim); cell(59,12,y,seconds(dt));
            out.rect({r.x+71*unit+8,y+6,12*unit*share,5},tint);
            cell(84,5,y,std::to_string(static_cast<int>(100*share))+"%",dim);
            const auto still = data.stood_still(p.start,p.end);
            cell(89,11,y,seconds(still),still ? red : dim);
            if (selected) y = expand(y,still == dt);
        }
        out.pop_clip();
    }
};
}  // namespace jage::editor
