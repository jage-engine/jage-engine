#include "jage/player/annotate.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>

#include "jage/core/json.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"

namespace jage::player::annotate {
namespace {

struct ServiceEvent {
    std::uint32_t kind = 0;
    std::string payload;
};

struct ServiceState {
    std::mutex mutex;
    std::atomic<bool> available{false};
    bool has_open = false;
    std::uint32_t open_flags = 0;
    std::deque<CaptureRequest> captures;
    std::deque<ServiceEvent> events;
};

ServiceState& service_state() {
    static ServiceState s;
    return s;
}

bool read_vec2_req(const core::json::Value* v, std::array<float, 2>& out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 2) return false;
    for (std::size_t i = 0; i < 2; ++i) {
        if (!v->as_array()[i].is_number()) return false;
        const double d = v->as_array()[i].as_double();
        if (!std::isfinite(d) || d < 0.0 || d > 1.0) return false;
        out[i] = static_cast<float>(d);
    }
    return true;
}

std::int32_t abi_annotate_available() {
    return service_state().available.load(std::memory_order_acquire) ? 1 : 0;
}

std::int32_t abi_annotate_open(std::uint32_t flags) {
    ServiceState& s = service_state();
    if (!s.available.load(std::memory_order_acquire)) return static_cast<std::int32_t>(JAGE_ANNOTATE_REFUSED);
    const std::lock_guard lock(s.mutex);
    if (s.has_open) return static_cast<std::int32_t>(JAGE_ANNOTATE_BUSY);
    s.has_open = true;
    s.open_flags = flags;
    return static_cast<std::int32_t>(JAGE_ANNOTATE_OK);
}

std::int32_t abi_annotate_capture(const char* request_json, std::uint32_t request_len, std::uint32_t flags) {
    ServiceState& s = service_state();
    if (!s.available.load(std::memory_order_acquire)) return static_cast<std::int32_t>(JAGE_ANNOTATE_REFUSED);
    if (request_json == nullptr || request_len == 0) return static_cast<std::int32_t>(JAGE_ANNOTATE_BAD_REQUEST);
    CaptureRequest req;
    std::string err;
    if (!parse_capture_request_json(std::string_view(request_json, request_len), flags, req, err))
        return static_cast<std::int32_t>(JAGE_ANNOTATE_BAD_REQUEST);
    const std::lock_guard lock(s.mutex);
    if (s.captures.size() >= 16) return static_cast<std::int32_t>(JAGE_ANNOTATE_BUSY);
    s.captures.push_back(std::move(req));
    return static_cast<std::int32_t>(JAGE_ANNOTATE_OK);
}

std::uint32_t abi_annotate_event(std::uint32_t* kind, char* out, std::uint32_t capacity) {
    ServiceState& s = service_state();
    const std::lock_guard lock(s.mutex);
    if (s.events.empty()) return 0u;
    const ServiceEvent& front = s.events.front();
    const std::uint32_t needed = static_cast<std::uint32_t>(front.payload.size());
    if (kind != nullptr) *kind = front.kind;
    if (out == nullptr || capacity < needed) return needed;
    if (needed > 0) std::memcpy(out, front.payload.data(), needed);
    s.events.pop_front();
    return needed;
}

void provide_annotate_abi(JageApi& t) {
    t.annotate_available = &abi_annotate_available;
    t.annotate_open = &abi_annotate_open;
    t.annotate_capture = &abi_annotate_capture;
    t.annotate_event = &abi_annotate_event;
}

[[maybe_unused]] const bool g_annotate_abi = (scripting::provide(&provide_annotate_abi), true);

}  // namespace

bool parse_capture_request_json(std::string_view json_text, std::uint32_t flags, CaptureRequest& out, std::string& error) {
    out = {};
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(json_text, v, perr) || v.type() != core::json::Type::Object) {
        error = "request must be a JSON object";
        return false;
    }
    if (const auto* c = v.find("category"); c != nullptr && c->type() == core::json::Type::String) out.category = c->as_string();
    if (!valid_category(out.category)) { error = "invalid category"; return false; }
    if (const auto* sum = v.find("summary"); sum != nullptr && sum->type() == core::json::Type::String) out.summary = sum->as_string();
    if (out.summary.size() > kMaxTextBytes || !core::valid_utf8(out.summary)) { error = "invalid summary"; return false; }
    out.share = (flags & JAGE_ANNOTATE_FLAG_SHARE) != 0;
    if (const auto* sh = v.find("share"); sh != nullptr && sh->type() == core::json::Type::Bool) out.share = out.share || sh->as_bool();

    if (const auto* pins = v.find("pins"); pins != nullptr) {
        if (pins->type() != core::json::Type::Array || pins->as_array().size() > kMaxPins) { error = "invalid pins"; return false; }
        std::uint32_t n = 0;
        for (const auto& pv : pins->as_array()) {
            if (pv.type() != core::json::Type::Object) { error = "pin must be an object"; return false; }
            Pin p;
            p.number = ++n;
            const auto* pos = pv.find("position");
            if (pos == nullptr) pos = pv.find("pos");
            if (!read_vec2_req(pos, p.position)) { error = "pin position must be [u,v] in [0,1]"; return false; }
            if (const auto* col = pv.find("color"); col != nullptr && col->type() == core::json::Type::String) p.color = col->as_string();
            if (const auto* note = pv.find("note"); note != nullptr && note->type() == core::json::Type::String) p.note = note->as_string();
            if (p.note.size() > kMaxTextBytes || !core::valid_utf8(p.note)) { error = "invalid pin note"; return false; }
            out.pins.push_back(std::move(p));
        }
    }
    if (const auto* strokes = v.find("strokes"); strokes != nullptr) {
        if (strokes->type() != core::json::Type::Array || strokes->as_array().size() > kMaxStrokes) { error = "invalid strokes"; return false; }
        for (const auto& sv : strokes->as_array()) {
            if (sv.type() != core::json::Type::Object) { error = "stroke must be an object"; return false; }
            Stroke st;
            if (const auto* note = sv.find("note")) {
                if (note->type() != core::json::Type::String || note->as_string().size() > kMaxTextBytes ||
                    !core::valid_utf8(note->as_string())) { error = "invalid stroke note"; return false; }
                st.note = note->as_string();
            }
            if (const auto* k = sv.find("kind"); k != nullptr && k->type() == core::json::Type::String) st.kind = k->as_string();
            if (st.kind != "arrow" && st.kind != "rect" && st.kind != "freehand") { error = "invalid stroke kind"; return false; }
            if (const auto* col = sv.find("color"); col != nullptr && col->type() == core::json::Type::String) st.color = col->as_string();
            if (const auto* w = sv.find("width"); w != nullptr && w->is_number()) st.width = static_cast<float>(clean_number(w->as_double()));
            if (st.kind == "arrow") {
                if (!read_vec2_req(sv.find("from"), st.from) || !read_vec2_req(sv.find("to"), st.to)) { error = "invalid arrow"; return false; }
            } else if (st.kind == "rect") {
                if (!read_vec2_req(sv.find("min"), st.min_pt) || !read_vec2_req(sv.find("max"), st.max_pt)) { error = "invalid rect"; return false; }
            } else {
                const auto* pts = sv.find("points");
                if (pts == nullptr || pts->type() != core::json::Type::Array || pts->as_array().size() > kMaxFreehandPoints) { error = "invalid freehand"; return false; }
                for (const auto& pt : pts->as_array()) {
                    std::array<float, 2> xy{};
                    if (!read_vec2_req(&pt, xy)) { error = "invalid freehand point"; return false; }
                    st.points.push_back(xy);
                }
            }
            out.strokes.push_back(std::move(st));
        }
    }
    return true;
}

void set_service_available(bool available) noexcept {
    service_state().available.store(available, std::memory_order_release);
}

bool service_available() noexcept {
    return service_state().available.load(std::memory_order_acquire);
}

bool take_open_request(std::uint32_t& flags_out) {
    ServiceState& s = service_state();
    const std::lock_guard lock(s.mutex);
    if (!s.has_open) return false;
    s.has_open = false;
    flags_out = s.open_flags;
    s.open_flags = 0;
    return true;
}

bool take_capture_request(CaptureRequest& req_out) {
    ServiceState& s = service_state();
    const std::lock_guard lock(s.mutex);
    if (s.captures.empty()) return false;
    req_out = std::move(s.captures.front());
    s.captures.pop_front();
    return true;
}

void post_service_event(std::uint32_t kind, std::string_view path, std::string_view detail) {
    ServiceState& s = service_state();
    const std::lock_guard lock(s.mutex);
    if (s.events.size() >= 64) s.events.pop_front();
    std::string payload(path);
    if (!detail.empty()) {
        payload.push_back('\n');
        payload.append(detail);
    }
    s.events.push_back(ServiceEvent{kind, std::move(payload)});
}

void reset_service_state() {
    ServiceState& s = service_state();
    const std::lock_guard lock(s.mutex);
    s.available.store(false, std::memory_order_release);
    s.has_open = false;
    s.open_flags = 0;
    s.captures.clear();
    s.events.clear();
}

}  // namespace jage::player::annotate
