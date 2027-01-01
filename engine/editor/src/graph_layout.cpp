// The half of the graph canvas that needs no window: the view, the ways of the wires and Tidy Up (manual 14, "Graph panels").
#include "jage/editor/graph_layout.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <utility>

namespace jage::editor::graph {
namespace {
constexpr float kClear = 8;      // between a wire and a block
constexpr float kTight = 1;      // where blocks leave less
constexpr float kLane = 6;       // between two wires of one lane
constexpr float kCorner = 24, kCrossing = 32, kShared = 0.75f;  // prices of the search, in points of way; the last one a share
constexpr float kGap = 40, kRow = 30, kSnap = 10, kPad = 10, kTitle = 20;

float right(const ui::Rect& r) { return r.x + r.width; }
float bottom(const ui::Rect& r) { return r.y + r.height; }
ui::Rect grown(const ui::Rect& r, float by) { return {r.x - by, r.y - by, r.width + 2 * by, r.height + 2 * by}; }
bool meets(const ui::Rect& a, const ui::Rect& b) { return a.x < right(b) && b.x < right(a) && a.y < bottom(b) && b.y < bottom(a); }
bool same(const ui::Rect& a, const ui::Rect& b) { return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height; }
ui::Rect both(const ui::Rect& a, const ui::Rect& b) {
    const float x = std::min(a.x, b.x), y = std::min(a.y, b.y);
    return {x, y, std::max(right(a), right(b)) - x, std::max(bottom(a), bottom(b)) - y};
}
ui::Rect bounds_of(std::span<const float> points) {
    float x0 = points[0], x1 = x0, y0 = points[1], y1 = y0;
    for (std::size_t i = 2; i + 1 < points.size(); i += 2) {
        x0 = std::min(x0, points[i]); x1 = std::max(x1, points[i]);
        y0 = std::min(y0, points[i + 1]); y1 = std::max(y1, points[i + 1]);
    }
    return {x0, y0, x1 - x0, y1 - y0};
}
// Liang and Barsky 1984: the part of a line inside an upright rectangle.
bool cuts(float x0, float y0, float x1, float y1, const ui::Rect& r) {
    float from = 0, to = 1;
    const float dx = x1 - x0, dy = y1 - y0;
    for (const auto& [p, q] : {std::pair{-dx, x0 - r.x}, std::pair{dx, right(r) - x0}, std::pair{-dy, y0 - r.y}, std::pair{dy, bottom(r) - y0}}) {
        if (p == 0) { if (q <= 0) return false; continue; }
        if (p < 0) from = std::max(from, q / p);
        else to = std::min(to, q / p);
    }
    return from < to;
}
void straighten(std::vector<float>& points) {
    std::vector<float> out;
    for (std::size_t i = 0; i + 1 < points.size(); i += 2) {
        const float x = points[i], y = points[i + 1];
        const std::size_t n = out.size();
        if (n >= 2 && out[n - 2] == x && out[n - 1] == y) continue;
        if (n >= 4 && ((out[n - 4] == out[n - 2] && out[n - 2] == x) || (out[n - 3] == out[n - 1] && out[n - 1] == y))) out.resize(n - 2);
        out.push_back(x);
        out.push_back(y);
    }
    points = std::move(out);
}
}  // namespace

bool Node::can_fold() const {
    return std::any_of(ports.begin(), ports.end(), [](const Port& p) { return p.flow; }) &&
           (!blocks.empty() || !note.empty() || std::any_of(ports.begin(), ports.end(), [](const Port& p) { return !p.flow; }));
}

void View::zoom_at(float px, float py, float by) {
    const auto p = at(px, py);
    zoom = std::clamp(zoom * by, std::min(0.2f, zoom), 2.0f);
    x = px - p.x * zoom;
    y = py - p.y * zoom;
}

void View::show(const ui::Rect& what, float width, float height) {
    if (width <= 0 || height <= 0) return;
    const float margin = std::min({32.0f, width / 2, height / 2});
    zoom = std::min({(width - margin) / std::max(1.0f, what.width), (height - margin) / std::max(1.0f, what.height), 1.0f});
    x = (width - (what.x + right(what)) * zoom) / 2;
    y = (height - (what.y + bottom(what)) * zoom) / 2;
}

Measures estimate(const Document& doc) {
    Measures sizes;
    std::set<Socket> linked;
    for (const Edge& e : doc.edges) { linked.insert(e.from); linked.insert(e.to); }
    const auto rows = [&](const Node& n) {
        float in = 0, out = 0;
        for (const Port& p : n.ports) if (!p.flow && (!p.extra || doc.opened.contains(n.id) || linked.contains({n.id, p.id, p.flow, p.field, p.key}))) (p.output ? out : in) += 21;
        return std::max(n.height, 48 + n.picture + (n.paired ? std::max(in, out) : in + out));
    };
    for (const Node& n : doc.nodes) {
        float height = doc.folded.contains(n.id) && n.can_fold() ? 28.0f : rows(n);
        if (!doc.folded.contains(n.id)) for (const Node& block : n.blocks) height += rows(block);
        sizes[n.id] = {n.width, height};
    }
    return sizes;
}

std::vector<Frame> frames(const Document& doc, const Measures& sizes) {
    std::vector<Frame> out;
    std::map<std::string, std::size_t, std::less<>> known;
    for (const Node& n : doc.nodes) {
        const auto size = sizes.find(n.id);
        if (n.group.empty() || size == sizes.end()) continue;
        const ui::Rect box{n.x, n.y, size->second.width, size->second.height};
        const auto [it, fresh] = known.emplace(n.group, out.size());
        if (fresh) out.push_back({n.group, box, {}, {}});
        Frame& f = out[it->second];
        f.rect = both(f.rect, box);
        f.nodes.push_back(n.id);
    }
    for (Frame& f : out) {
        f.rect = {f.rect.x - kPad, f.rect.y - kPad - kTitle, f.rect.width + 2 * kPad, f.rect.height + 2 * kPad + kTitle};
        f.title = {f.rect.x, f.rect.y, f.rect.width, kTitle};
    }
    return out;
}

// ---- Tidy Up: layers by the longest path, orders by barycentres (Sugiyama, Tagawa and Toda 1981) ------------------------------------
namespace {
struct Item {
    float width = 0, height = 0, x = 0, y = 0;
    bool last = false;
    std::vector<std::size_t> nodes{};  // of a group, with their places inside it
    std::vector<ui::Point> inner{};
};
struct Arc { std::size_t from, to, source; };

void arrange(std::vector<Item>& items, const std::vector<Arc>& arcs, std::size_t& visits) {
    const std::size_t n = items.size();
    if (n == 0) return;
    std::vector<std::vector<std::size_t>> next(n), before(n);
    for (const Arc& a : arcs) if (a.from != a.to) next[a.from].push_back(a.to);
    for (auto& to : next) { std::sort(to.begin(), to.end()); to.erase(std::unique(to.begin(), to.end()), to.end()); }
    // A group can close a circle: the arc that does counts for no column.
    std::vector<std::uint8_t> seen(n, 0);
    std::vector<std::size_t> order;
    std::vector<std::pair<std::size_t, std::size_t>> way;
    for (std::size_t root = 0; root < n; ++root) {
        if (seen[root] != 0) continue;
        seen[root] = 1;
        way.emplace_back(root, 0);
        while (!way.empty()) {
            auto& [at, k] = way.back();
            ++visits;
            if (k == next[at].size()) { seen[at] = 2; order.push_back(at); way.pop_back(); continue; }
            const std::size_t to = next[at][k];
            if (seen[to] == 1) { next[at].erase(next[at].begin() + static_cast<std::ptrdiff_t>(k)); continue; }
            ++k;
            if (seen[to] == 0) { seen[to] = 1; way.emplace_back(to, 0); }
        }
    }
    std::vector<std::size_t> column(n, 0);
    for (auto it = order.rbegin(); it != order.rend(); ++it) for (const std::size_t to : next[*it]) {
        column[to] = std::max(column[to], column[*it] + 1);
        before[to].push_back(*it);
    }
    std::size_t end = 0;
    for (std::size_t i = 0; i < n; ++i) if (!items[i].last || !next[i].empty()) end = std::max(end, column[i] + 1);
    for (std::size_t i = 0; i < n; ++i) if (items[i].last && next[i].empty()) column[i] = std::max(column[i], end);
    std::vector<std::vector<std::size_t>> columns(*std::max_element(column.begin(), column.end()) + 1);
    for (std::size_t i = 0; i < n; ++i) columns[column[i]].push_back(i);
    std::erase_if(columns, [](const auto& c) { return c.empty(); });
    for (std::size_t c = 0; c < columns.size(); ++c) for (const std::size_t i : columns[c]) column[i] = c;

    const auto middle = [&](std::size_t i) { return items[i].y + items[i].height / 2; };
    const auto stack = [&](const std::vector<std::size_t>& list) {
        float y = 0;
        for (const std::size_t i : list) { items[i].y = y; y += items[i].height + kRow; }
        for (const std::size_t i : list) items[i].y -= (y - kRow) / 2;
    };
    const auto wanted = [&](std::size_t i, const std::vector<std::vector<std::size_t>>& beside) {
        if (beside[i].empty()) return middle(i);
        float sum = 0;
        for (const std::size_t j : beside[i]) sum += middle(j);
        visits += beside[i].size();
        return sum / static_cast<float>(beside[i].size());
    };
    for (const auto& list : columns) stack(list);
    std::vector<float> key(n, 0);
    for (int pass = 0; pass < 4; ++pass) {
        const bool forward = pass % 2 == 0;
        for (std::size_t k = 0; k < columns.size(); ++k) {
            auto& list = columns[forward ? k : columns.size() - 1 - k];
            for (const std::size_t i : list) key[i] = wanted(i, forward ? before : next);
            std::stable_sort(list.begin(), list.end(), [&](std::size_t a, std::size_t b) { return key[a] < key[b]; });
            stack(list);
        }
    }
    for (const auto& list : columns) {
        float floor = -std::numeric_limits<float>::max(), off = 0;
        for (const std::size_t i : list) key[i] = wanted(i, before) - items[i].height / 2;
        for (const std::size_t i : list) {
            items[i].y = std::max(key[i], floor);
            floor = items[i].y + items[i].height + kRow;
            off += items[i].y - key[i];
        }
        for (const std::size_t i : list) items[i].y -= off / static_cast<float>(list.size());
    }
    // One lane per output that passes between two columns.
    std::map<std::size_t, std::pair<std::size_t, std::size_t>> spans;
    for (const Arc& a : arcs) {
        const auto lo = std::min(column[a.from], column[a.to]), hi = std::max(column[a.from], column[a.to]);
        const auto [it, fresh] = spans.try_emplace(a.source, lo, hi);
        if (!fresh) it->second = {std::min(it->second.first, lo), std::max(it->second.second, hi)};
    }
    std::vector<float> lanes(columns.size(), 0);
    for (const auto& [source, span] : spans) for (std::size_t c = span.first; c < span.second; ++c) { lanes[c] += 1; ++visits; }
    float x = 0;
    for (std::size_t c = 0; c < columns.size(); ++c) {
        float width = 0;
        for (const std::size_t i : columns[c]) { items[i].x = x; width = std::max(width, items[i].width); }
        x += std::ceil((width + kGap + kLane * lanes[c]) / kSnap) * kSnap;
    }
    float top = std::numeric_limits<float>::max();
    for (const Item& item : items) top = std::min(top, item.y);
    for (Item& item : items) item.y = std::round((item.y - top) / kSnap) * kSnap;
}
}  // namespace

std::vector<Place> tidy(const Document& doc, const Measures& sizes, std::span<const std::string> only, TidyWork* work) {
    std::size_t visits = 0;
    const std::set<std::string, std::less<>> chosen(only.begin(), only.end());
    std::map<std::string, std::size_t, std::less<>> node_of;
    std::vector<std::size_t> item_of(doc.nodes.size(), 0), inside(doc.nodes.size(), 0);
    std::map<std::string, std::size_t, std::less<>> groups;
    std::vector<Item> items;
    for (std::size_t i = 0; i < doc.nodes.size(); ++i) {
        const Node& n = doc.nodes[i];
        const auto size = sizes.find(n.id);
        if (size == sizes.end() || (!chosen.empty() && !chosen.contains(n.id))) continue;
        node_of[n.id] = i;
        for (const Node& block : n.blocks) node_of[block.id] = i;
        const auto [it, fresh] = n.group.empty() ? std::pair{groups.end(), true} : groups.emplace(n.group, items.size());
        if (fresh) items.push_back({n.group.empty() ? size->second.width : 0, size->second.height, 0, 0, false});
        item_of[i] = fresh ? items.size() - 1 : it->second;
        Item& item = items[item_of[i]];
        item.last = item.last || n.last;
        inside[i] = item.nodes.size();
        item.nodes.push_back(i);
    }
    std::vector<Arc> arcs;
    std::map<std::size_t, std::vector<Arc>> within;
    std::map<Socket, std::size_t> sources;
    for (const Edge& e : doc.edges) {
        const auto a = node_of.find(e.from.node), b = node_of.find(e.to.node);
        if (a == node_of.end() || b == node_of.end() || a->second == b->second) continue;
        const std::size_t source = sources.emplace(e.from, sources.size()).first->second;
        const std::size_t from = item_of[a->second], to = item_of[b->second];
        if (from == to) within[from].push_back({inside[a->second], inside[b->second], source});
        else arcs.push_back({from, to, source});
        ++visits;
    }
    for (const auto& [group, at] : groups) {
        Item& item = items[at];
        std::vector<Item> parts;
        for (const std::size_t i : item.nodes) {
            const Measure& size = sizes.find(doc.nodes[i].id)->second;
            parts.push_back({size.width, size.height, 0, 0, doc.nodes[i].last});
        }
        arrange(parts, within[at], visits);
        item.width = item.height = 0;
        for (const Item& p : parts) {
            item.inner.push_back({p.x + kPad, p.y + kPad + kTitle});
            item.width = std::max(item.width, p.x + p.width + 2 * kPad);
            item.height = std::max(item.height, p.y + p.height + 2 * kPad + kTitle);
        }
    }
    arrange(items, arcs, visits);
    float x = 20, y = 20;
    if (!chosen.empty()) {
        x = y = std::numeric_limits<float>::max();
        for (const Item& item : items) for (std::size_t k = 0; k < item.nodes.size(); ++k) {
            const Node& n = doc.nodes[item.nodes[k]];
            const float dx = item.inner.empty() ? 0 : kPad, dy = item.inner.empty() ? 0 : kPad + kTitle;
            x = std::min(x, n.x - dx);
            y = std::min(y, n.y - dy);
        }
        x = std::round(x / kSnap) * kSnap;
        y = std::round(y / kSnap) * kSnap;
    }
    std::vector<Place> places;
    for (const Item& item : items) for (std::size_t k = 0; k < item.nodes.size(); ++k) {
        const ui::Point at = item.inner.empty() ? ui::Point{} : item.inner[k];
        places.push_back({doc.nodes[item.nodes[k]].id, x + item.x + at.x, y + item.y + at.y});
    }
    if (work != nullptr) work->visits += visits;
    return places;
}

// ---- the ways of the wires --------------------------------------------------------------------------------------------------------

std::vector<float> plain_wire(ui::Point a, ui::Point b, const ui::Rect& from, const ui::Rect* to, bool flow) {
    constexpr float stem = 16;
    const ui::Point start = a, end = b;
    a.x += stem;
    if (to != nullptr) b.x -= stem;
    std::vector<float> points{start.x, start.y};
    const auto put = [&](std::initializer_list<float> more) { points.insert(points.end(), more); };
    if (b.x < a.x && !flow && to != nullptr && right(from) < to->x) {
        const float mid = (right(from) + to->x) / 2;  // facing sockets with less than two stems of space share the gap
        a.x = std::min(a.x, mid);
        b.x = std::max(b.x, mid);
    }
    if (b.x < a.x) {
        float y = std::min(a.y, b.y) - 48;
        if (!flow) {
            const ui::Rect target = to != nullptr ? *to : ui::Rect{b.x, b.y, 0, 0};
            const float upper = std::min(bottom(from), bottom(target)), lower = std::max(from.y, target.y);
            y = upper < lower ? upper + std::min(stem, (lower - upper) / 2) : std::max(bottom(from), bottom(target)) + stem;
        }
        put({a.x, a.y, a.x, y, b.x, y, b.x, b.y});
    } else if (a.y == b.y || a.x == b.x) {
        put({a.x, a.y, b.x, b.y});
    } else if (flow) {
        const float mid = (a.x + b.x) / 2;
        put({a.x, a.y, mid, a.y, mid, b.y, b.x, b.y});
    } else {
        const float dx = b.x - a.x, dy = b.y - a.y, reach = std::min(dx * 0.5f, 240.0f);
        // Twelve segments keep the short cubic within a quarter point on each axis.
        const int steps = dx <= 96 && std::fabs(dy) <= 48 ? 12 : 24;
        for (int i = 0; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps), u = 1 - t, blend = t * t * (3 - 2 * t);
            put({a.x + dx * blend + 3 * t * u * (u - t) * reach, a.y + dy * blend});
        }
    }
    if (to != nullptr) put({end.x, end.y});
    return points;
}

std::vector<float> rounded(std::span<const float> points, float radius) {
    const std::size_t n = points.size() / 2;
    if (n < 3) return {points.begin(), points.end()};
    std::vector<float> out{points[0], points[1]};
    for (std::size_t i = 1; i + 1 < n; ++i) {
        const float x = points[2 * i], y = points[2 * i + 1];
        const float ax = points[2 * i - 2] - x, ay = points[2 * i - 1] - y, bx = points[2 * i + 2] - x, by = points[2 * i + 3] - y;
        const float la = std::hypot(ax, ay), lb = std::hypot(bx, by), cut = std::min({radius, la / 2, lb / 2});
        if (cut <= 0) continue;
        for (int k = 0; k <= 4; ++k) {
            const float t = static_cast<float>(k) / 4, u = 1 - t, p = u * u * cut / la, q = t * t * cut / lb;
            out.push_back(x + ax * p + bx * q);
            out.push_back(y + ay * p + by * q);
        }
    }
    out.push_back(points[2 * n - 2]);
    out.push_back(points[2 * n - 1]);
    return out;
}

// The search for one wire's way, kept where it stands until its next frame.
struct Router::Search {
    enum class Stage : std::uint8_t { Straight, Lines, Walls, Wires, Way } stage = Stage::Straight;
    std::size_t link = 0, done = 0;    // the obstacles or wires this stage is through with
    Route out;
    bool tight = false;
    ui::Rect window;
    ui::Point start, end;
    std::vector<ui::Rect> walls;
    std::vector<float> xs, ys;
    std::vector<int> across, down;     // of each step to the right and down from a crossing: closed below zero, else the wires it crosses
    std::vector<bool> taken, closed;   // steps another wire of the same output already takes
    float least = 1;
    using Entry = std::pair<float, std::size_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
    std::vector<float> cost;
    std::vector<std::size_t> back;
    std::size_t first = 0, goal = 0;
};
Router::Router() = default;
Router::~Router() = default;
Router::Router(Router&&) noexcept = default;
Router& Router::operator=(Router&&) noexcept = default;

void Router::set(std::vector<Obstacle> obstacles, std::vector<Link> links) {
    std::vector<ui::Rect> changed;
    std::map<std::string, std::size_t, std::less<>> index;
    for (std::size_t i = 0; i < obstacles.size(); ++i) {
        index.emplace(obstacles[i].id, i);
        const auto old = index_.find(obstacles[i].id);
        if (old == index_.end()) { changed.push_back(obstacles[i].rect); continue; }
        const ui::Rect& was = obstacles_[old->second].rect;
        if (same(was, obstacles[i].rect)) continue;
        changed.push_back(was);
        changed.push_back(obstacles[i].rect);
    }
    for (const Obstacle& o : obstacles_) if (!index.contains(o.id)) changed.push_back(o.rect);
    std::map<std::pair<std::string, std::string>, std::size_t> old;
    for (std::size_t i = 0; i < links_.size(); ++i) old.emplace(std::pair{links_[i].source, links_[i].target}, i);
    std::vector<Route> routes(links.size());
    pending_ = 0;
    std::unique_ptr<Search> search = std::move(search_);
    const bool same_order = std::ranges::equal(links, links_, [](const Link& x, const Link& y) { return x.source == y.source && x.target == y.target; });
    for (std::size_t i = 0; i < links.size(); ++i) {
        const Link& l = links[i];
        const auto it = old.find({l.source, l.target});
        if (it != old.end()) {
            const Link& was = links_[it->second];
            Route& route = routes_[it->second];
            const bool searched = search != nullptr && search->link == it->second && search->stage != Search::Stage::Straight;
            const ui::Rect& reach = searched ? search->out.reach : route.reach;
            const bool stays = was.ax == l.ax && was.ay == l.ay && was.bx == l.bx && was.by == l.by && was.flow == l.flow &&
                std::none_of(changed.begin(), changed.end(), [&](const ui::Rect& r) { return meets(r, reach); });
            // while it counts the wires beside it, it knows them by their place in the list
            if (stays && searched && (search->stage != Search::Stage::Wires || same_order)) { search_ = std::move(search); search_->link = i; }
            if (stays && route.form != Route::Form::Pending) { routes[i] = std::move(route); continue; }
        }
        ++pending_;
    }
    obstacles_ = std::move(obstacles);
    index_ = std::move(index);
    links_ = std::move(links);
    routes_ = std::move(routes);
    bounds_ = {};
    for (std::size_t i = 0; i < obstacles_.size(); ++i) bounds_ = i == 0 ? obstacles_[i].rect : both(bounds_, obstacles_[i].rect);
    shown_ = routes_;
    if (pending_ == 0) spread();
}

bool Router::step(std::size_t steps) {
    if (pending_ == 0) return true;
    const std::size_t until = work.steps + steps;
    for (std::size_t next = 0; pending_ != 0 && work.steps < until;) {
        if (search_ == nullptr) {
            while (routes_[next].form != Route::Form::Pending) ++next;
            search_ = std::make_unique<Search>();
            search_->link = next;
        }
        if (!route(*search_, until)) return false;
        const std::size_t at = search_->link;
        routes_[at] = std::move(search_->out);
        shown_[at] = routes_[at];
        search_.reset();
        ++work.routed;
        ++work.steps;
        --pending_;
    }
    if (pending_ != 0) return false;
    spread();
    return true;
}

// True when `out` holds the wire's way, false when the steps are spent before.
bool Router::route(Search& s, std::size_t until) {
    const Link& l = links_[s.link];
    Route& out = s.out;
    const auto from = index_.find(l.from), to = index_.find(l.to);
    const ui::Rect a = from != index_.end() ? obstacles_[from->second].rect : ui::Rect{l.ax, l.ay, 0, 0};
    const ui::Rect b = to != index_.end() ? obstacles_[to->second].rect : ui::Rect{l.bx, l.by, 0, 0};
    if (s.stage == Search::Stage::Straight) {
        if (right(a) <= b.x) {
            const auto wire = plain_wire({l.ax, l.ay}, {l.bx, l.by}, a, &b, l.flow);
            out.reach = grown(bounds_of(wire), kClear);
            const bool free = std::none_of(obstacles_.begin(), obstacles_.end(), [&](const Obstacle& o) {
                const ui::Rect r = grown(o.rect, kClear);
                if (o.id == l.from || o.id == l.to || !meets(r, out.reach)) return false;
                for (std::size_t i = 0; i + 3 < wire.size(); i += 2) if (cuts(wire[i], wire[i + 1], wire[i + 2], wire[i + 3], r)) return true;
                return false;
            });
            if (free) { out.form = Route::Form::Plain; return true; }
        }
        s.window = grown(both(a, b), 64);
        s.stage = Search::Stage::Lines;
    }
    const ui::Rect all = grown(both(bounds_, both(a, b)), 4 * kClear);
    for (;;) {
        if (s.stage == Search::Stage::Lines) {
            out.reach = both(out.reach.width > 0 ? out.reach : s.window, s.window);
            lay(s, a, b);
        }
        if (s.stage != Search::Stage::Way && !fill(s, until)) return false;
        if (!walk(s, until)) return false;
        if (s.closed[s.goal]) break;
        const ui::Rect& window = s.window;
        const bool whole = window.x <= all.x && window.y <= all.y && right(window) >= right(all) && bottom(window) >= bottom(all);
        if (whole && s.tight) { out.form = Route::Form::Below; return true; }
        s.window = whole ? grown(both(a, b), 64) : grown(window, std::max(window.width, window.height) / 2);
        s.tight = s.tight || whole;
        s.stage = Search::Stage::Lines;
    }
    std::vector<std::size_t> way{s.goal};
    while (way.back() != s.first) way.push_back(s.back[way.back()]);
    const std::size_t nx = s.xs.size();
    out.points = {l.ax, l.ay};
    for (auto it = way.rbegin(); it != way.rend(); ++it) { out.points.push_back(s.xs[*it / 2 % nx]); out.points.push_back(s.ys[*it / 2 / nx]); }
    out.points.push_back(l.bx);
    out.points.push_back(l.by);
    straighten(out.points);
    out.form = Route::Form::Around;
    return true;
}

namespace {
std::size_t line(const std::vector<float>& lines, float v) { return static_cast<std::size_t>(std::lower_bound(lines.begin(), lines.end(), v) - lines.begin()); }
std::size_t past(const std::vector<float>& lines, float v) { return static_cast<std::size_t>(std::upper_bound(lines.begin(), lines.end(), v) - lines.begin()); }
constexpr std::size_t kCells = 16;  // crossings laid out in the time one place of the search takes
}  // namespace

// The lines at the borders of the blocks of a window.
void Router::lay(Search& s, const ui::Rect& from, const ui::Rect& to) {
    const Link& l = links_[s.link];
    const float clear = s.tight ? kTight : kClear, gap = to.x - right(from), own = gap >= 0 ? std::min(clear, gap / 2) : clear;
    s.start = {right(from) + own, l.ay};
    s.end = {to.x - own, l.by};
    s.walls.clear();
    s.xs = {s.start.x, s.end.x};
    s.ys = {s.start.y, s.end.y};
    for (const Obstacle& o : obstacles_) {
        const ui::Rect r = grown(o.rect, o.id == l.from || o.id == l.to ? own : clear);
        if (!meets(r, s.window)) continue;
        s.walls.push_back(r);
        for (const float x : {r.x, right(r)}) if (x >= s.window.x && x <= right(s.window)) s.xs.push_back(x);
        for (const float y : {r.y, bottom(r)}) if (y >= s.window.y && y <= bottom(s.window)) s.ys.push_back(y);
    }
    for (auto* lines : {&s.xs, &s.ys}) {
        std::sort(lines->begin(), lines->end());
        lines->erase(std::unique(lines->begin(), lines->end()), lines->end());
    }
    const std::size_t cells = s.xs.size() * s.ys.size();
    s.across.assign(cells, 0);
    s.down.assign(cells, 0);
    s.taken.assign(2 * cells, false);
    s.closed.assign(2 * cells, false);
    s.cost.assign(2 * cells, std::numeric_limits<float>::max());
    s.back.assign(2 * cells, 0);
    s.least = 1;
    s.open = {};
    s.done = 0;
    s.stage = Search::Stage::Walls;
    work.steps += cells / kCells;
}

// Closes the steps through blocks and counts the wires beside them; false when the steps are spent before.
bool Router::fill(Search& s, std::size_t until) {
    const std::vector<float>&xs = s.xs, &ys = s.ys;
    const std::size_t nx = xs.size(), ny = ys.size();
    std::size_t touched = 0;
    const auto spent = [&] { work.steps += touched / kCells; touched %= kCells; return work.steps >= until; };
    for (; s.stage == Search::Stage::Walls && s.done < s.walls.size(); ++s.done) {
        if (spent()) return false;
        const ui::Rect& r = s.walls[s.done];
        const std::size_t x0 = line(xs, r.x), x1 = line(xs, right(r)), y0 = line(ys, r.y), y1 = line(ys, bottom(r));
        for (std::size_t j = past(ys, r.y); j < y1; ++j) for (std::size_t i = x0 > 0 && xs[std::min(x0, nx - 1)] > r.x ? x0 - 1 : x0; i < x1 && i < nx; ++i, ++touched) s.across[j * nx + i] = -1;
        for (std::size_t i = past(xs, r.x); i < x1; ++i) for (std::size_t j = y0 > 0 && ys[std::min(y0, ny - 1)] > r.y ? y0 - 1 : y0; j < y1 && j < ny; ++j, ++touched) s.down[j * nx + i] = -1;
    }
    if (s.stage == Search::Stage::Walls) { s.stage = Search::Stage::Wires; s.done = 0; }
    for (; s.done < routes_.size(); ++s.done) {
        if (spent()) return false;
        const auto& p = routes_[s.done].points;
        if (p.empty() || !meets(routes_[s.done].reach, s.window)) continue;
        if (links_[s.done].source == links_[s.link].source) {
            for (std::size_t k = 0; k + 3 < p.size(); k += 2) {
                const bool upright = p[k] == p[k + 2];
                const std::size_t i0 = line(xs, std::min(p[k], p[k + 2])), i1 = line(xs, std::max(p[k], p[k + 2])), j0 = line(ys, std::min(p[k + 1], p[k + 3])), j1 = line(ys, std::max(p[k + 1], p[k + 3]));
                if (upright ? i0 == nx || xs[i0] != p[k] : j0 == ny || ys[j0] != p[k + 1]) continue;
                if (upright) for (std::size_t j = j0; j < j1 && j < ny; ++j, ++touched) s.taken[2 * (j * nx + i0) + 1] = true;
                else for (std::size_t x = i0; x < i1 && x < nx; ++x, ++touched) s.taken[2 * (j0 * nx + x)] = true;
                s.least = kShared;
            }
            continue;
        }
        for (std::size_t k = 0; k + 3 < p.size(); k += 2) {
            const float x0 = std::min(p[k], p[k + 2]), x1 = std::max(p[k], p[k + 2]), y0 = std::min(p[k + 1], p[k + 3]), y1 = std::max(p[k + 1], p[k + 3]);
            if (x0 == x1) {
                const std::size_t c = line(xs, x0);
                if (c > 0 && c < nx) for (std::size_t j = past(ys, y0); j < ny && ys[j] < y1; ++j, ++touched) if (int& e = s.across[j * nx + c - 1]; e >= 0) ++e;
            } else {
                const std::size_t c = line(ys, y0);
                if (c > 0 && c < ny) for (std::size_t j = past(xs, x0); j < nx && xs[j] < x1; ++j, ++touched) if (int& e = s.down[(c - 1) * nx + j]; e >= 0) ++e;
            }
        }
    }
    const auto place = [&](const ui::Point& p) { return 2 * (line(ys, p.y) * nx + line(xs, p.x)); };
    s.first = place(s.start);
    s.goal = place(s.end);
    s.cost[s.first] = 0;
    s.back[s.first] = s.first;
    s.open.emplace(s.least * (std::fabs(s.start.x - s.end.x) + std::fabs(s.start.y - s.end.y)), s.first);
    s.stage = Search::Stage::Way;
    (void)spent();
    return true;
}

// A* over those lines (Hart, Nilsson and Raphael 1968); a place is a crossing of lines and the axis it is left on. False when the steps are spent before its end.
bool Router::walk(Search& s, std::size_t until) {
    const std::size_t nx = s.xs.size(), ny = s.ys.size();
    const auto offer = [&](std::size_t to_place, std::size_t of, float price) {
        if (price >= s.cost[to_place]) return;
        s.cost[to_place] = price;
        s.back[to_place] = of;
        const std::size_t v = to_place / 2;
        s.open.emplace(price + s.least * (std::fabs(s.xs[v % nx] - s.end.x) + std::fabs(s.ys[v / nx] - s.end.y)), to_place);
    };
    while (!s.open.empty() && !s.closed[s.goal]) {
        if (work.steps >= until) return false;
        const std::size_t at = s.open.top().second;
        s.open.pop();
        if (s.closed[at]) continue;
        s.closed[at] = true;
        ++work.steps;
        if (at == s.goal) break;
        const std::size_t v = at / 2, i = v % nx, j = v / nx;
        const float price = s.cost[at];
        offer(at ^ 1, at, price + kCorner);
        const auto go = [&](std::size_t other, int edge, float way) {
            if (edge >= 0) offer(other, at, price + (s.taken[std::min(at, other)] ? kShared * way : way + kCrossing * static_cast<float>(edge)));
        };
        if ((at & 1) == 0) {
            if (i + 1 < nx) go(at + 2, s.across[v], s.xs[i + 1] - s.xs[i]);
            if (i > 0) go(at - 2, s.across[v - 1], s.xs[i] - s.xs[i - 1]);
        } else {
            if (j + 1 < ny) go(at + 2 * nx, s.down[v], s.ys[j + 1] - s.ys[j]);
            if (j > 0) go(at - 2 * nx, s.down[v - nx], s.ys[j] - s.ys[j - 1]);
        }
    }
    return true;
}

// Wires that run in one lane move side by side as far as the blocks beside it leave room.
void Router::spread() {
    shown_ = routes_;
    for (const std::size_t axis : {std::size_t{0}, std::size_t{1}}) {  // upright pieces first, then level ones
        struct Laid { float lo, hi; const std::string* source; };
        std::multimap<float, Laid> laid;
        std::map<std::pair<const std::string*, float>, float> shared;
        std::map<std::string_view, const std::string*> names;
        for (std::size_t r = 0; r < shown_.size(); ++r) {
            auto& p = shown_[r].points;
            const std::string* source = names.emplace(links_[r].source, &links_[r].source).first->second;
            for (std::size_t k = 2; k + 5 < p.size(); k += 2) {
                const float at = p[k + axis];
                if (at != p[k + 2 + axis]) continue;
                const float lo = std::min(p[k + 1 - axis], p[k + 3 - axis]), hi = std::max(p[k + 1 - axis], p[k + 3 - axis]);
                float least = -std::numeric_limits<float>::max(), most = std::numeric_limits<float>::max();
                for (const Obstacle& o : obstacles_) {
                    const float side = axis == 0 ? o.rect.y : o.rect.x, far = side + (axis == 0 ? o.rect.height : o.rect.width);
                    if (side >= hi || far <= lo) continue;
                    const float near = axis == 0 ? o.rect.x : o.rect.y, end = near + (axis == 0 ? o.rect.width : o.rect.height);
                    if (end <= at) least = std::max(least, end);
                    else if (near >= at) most = std::min(most, near);
                }
                const auto free = [&](float v, float apart) {
                    for (auto it = laid.upper_bound(v - apart); it != laid.end() && it->first < v + apart; ++it)
                        if (it->second.source != source && it->second.lo < hi && lo < it->second.hi) return false;
                    return true;
                };
                float put = at;
                bool found = false;
                const auto try_lane = [&](float clear, float apart) {
                    const auto fits = [&](float v) { return v >= least + clear && v <= most - clear && free(v, apart); };
                    if (const auto s = shared.find({source, at}); s != shared.end() && fits(s->second)) { put = s->second; return true; }
                    for (float off = 0; at - off >= least + clear || at + off <= most - clear; off += apart) {
                        if (fits(at + off)) { put = at + off; return true; }
                        if (fits(at - off)) { put = at - off; return true; }
                    }
                    return false;
                };
                for (const auto& [clear, apart] : {std::pair{kClear, kLane}, std::pair{kTight, kLane}, std::pair{kTight, kLane / 2}})
                    if (!found) found = try_lane(clear, apart);
                shared.emplace(std::pair{source, at}, put);
                laid.emplace(put, Laid{lo, hi, source});
                p[k + axis] = p[k + 2 + axis] = put;
            }
        }
    }
}

}  // namespace jage::editor::graph
