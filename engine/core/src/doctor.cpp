#include "jage/core/doctor.hpp"

#include <chrono>
#include <utility>

namespace jage::core {

constinit Registry<DoctorCheck> doctor_check_registry{"doctor checks", "core", [](const DoctorCheck& c) noexcept { return c.id; }};

std::span<const DoctorCheck> doctor_checks() noexcept { return doctor_check_registry.all(); }

const DoctorCheck* find_doctor_check(std::string_view id) noexcept { return doctor_check_registry.find(id); }

std::string_view severity_name(Finding::Severity s) noexcept {
    switch (s) {
        case Finding::Severity::Ok: return "ok";
        case Finding::Severity::Warning: return "warning";
        case Finding::Severity::Error: return "error";
    }
    return "error";
}

std::string finding_text(std::string_view text, std::size_t max_bytes) {
    std::string out;
    for (std::size_t i = 0; i < text.size();) {
        const auto b = static_cast<unsigned char>(text[i]);
        const std::size_t n = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
        bool whole = n != 0 && i + n <= text.size();
        for (std::size_t k = 1; whole && k < n; ++k) whole = (static_cast<unsigned char>(text[i + k]) & 0xC0) == 0x80;
        if (!whole) { ++i; continue; }
        const bool control = (n == 1 && (b < 0x20 || b == 0x7F)) || (n == 2 && b == 0xC2 && static_cast<unsigned char>(text[i + 1]) < 0xA0);
        if (!control) {
            if (out.size() + n > max_bytes) break;
            out.append(text.substr(i, n));
        }
        i += n;
    }
    return out;
}

json::Value finding_json(const Finding& f) {
    return json::Value(json::Object{{"id", json::Value(f.id)},
                                    {"severity", json::Value(std::string(severity_name(f.severity)))},
                                    {"summary", json::Value(f.summary)},
                                    {"detail", json::Value(f.detail)},
                                    {"fix", json::Value(f.fix)},
                                    {"runnable", json::Value(f.runnable)}});
}

void run_doctor(const DoctorScope& scope, std::vector<Finding>& out, std::vector<CheckTime>* times) {
    out.clear();
    if (times != nullptr) times->clear();
    for (const DoctorCheck& c : doctor_checks()) {
        if (c.check == nullptr) continue;
        const auto start = std::chrono::steady_clock::now();
        c.check(scope, out);
        if (times != nullptr) times->push_back(CheckTime{c.id, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()});
    }
}

bool run_doctor_fix(const DoctorScope& scope, std::string_view id, std::string& done, std::string& error) {
    done.clear();
    const std::size_t dot = id.find('.');
    const DoctorCheck* c = dot == std::string_view::npos ? nullptr : find_doctor_check(id.substr(0, dot));
    if (c == nullptr || c->check == nullptr) { error = "no check reports " + std::string(id) + ": jage doctor --json lists the findings and their ids"; return false; }
    std::vector<Finding> found;
    c->check(scope, found);
    for (const Finding& f : found) {
        if (f.id != id) continue;
        if (!f.runnable || c->fix == nullptr) { error = std::string(id) + " has no fix jage runs: " + (f.fix.empty() ? std::string("it needs none") : f.fix); return false; }
        return c->fix(scope, id, done, error);
    }
    error = "this machine has no finding " + std::string(id) + " now: jage doctor --json lists the findings and their ids";
    return false;
}

}  // namespace jage::core
