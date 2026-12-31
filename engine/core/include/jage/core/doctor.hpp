#pragma once
// jage doctor: what this machine and a project need, each check registered by the subsystem that owns the knowledge (manual 01, "jage doctor").
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"

namespace jage::core {

// One finding. `fix` is one sentence or one command line; `runnable` when jage doctor --fix runs it without an administrator.
struct Finding {
    enum class Severity : std::uint8_t { Ok, Warning, Error };
    std::string id;
    Severity severity = Severity::Ok;
    std::string summary, detail, fix;
    bool runnable = false;
};
// ok, warning, error
[[nodiscard]] std::string_view severity_name(Finding::Severity s) noexcept;
// Text from outside the engine (a plug-in, the environment, a keychain) as a finding shows it: C0 and C1 controls, DEL and bytes that start no
// UTF-8 sequence dropped, cut to at most `max_bytes` at a character boundary.
[[nodiscard]] std::string finding_text(std::string_view text, std::size_t max_bytes = 1024);
// {"id", "severity", "summary", "detail", "fix", "runnable"}
[[nodiscard]] json::Value finding_json(const Finding& f);

// What one run looks at.
struct DoctorScope {
    std::string home;                    // the export home of packages, engines and feeds
    std::string project;                 // empty: no project
    std::vector<std::string> platforms;  // the platforms the run checks
    bool platforms_named = false;        // named by the caller; else a platform's error is reported as a warning
    bool offline = false;                // no feed is read
};
// A check appends its findings; each id is the check's id, a dot and a name.
using DoctorCheckFn = void (*)(const DoctorScope& scope, std::vector<Finding>& out);
// Runs the fix of the check's runnable finding `id`; `done` says what it did.
using DoctorFixFn = bool (*)(const DoctorScope& scope, std::string_view id, std::string& done, std::string& error);
struct DoctorCheck {
    std::string_view id;
    std::string_view subsystem;  // the owner of what it checks
    DoctorCheckFn check = nullptr;
    DoctorFixFn fix = nullptr;   // null: none of its findings is runnable
};

// The checks, one static registry of core (manual 02, "Static registries"): an id registered twice keeps the first by site.
extern Registry<DoctorCheck> doctor_check_registry;
[[nodiscard]] std::span<const DoctorCheck> doctor_checks() noexcept;  // sorted by id
[[nodiscard]] const DoctorCheck* find_doctor_check(std::string_view id) noexcept;
#define JAGE_DOCTOR_CHECK(id, subsystem, check, fix) JAGE_REGISTER(::jage::core::doctor_check_registry, ::jage::core::DoctorCheck{id, subsystem, check, fix})

// The wall time one check took, for jage doctor --times.
struct CheckTime {
    std::string_view id;
    std::int64_t microseconds = 0;
};
// Every check's findings, in the order of the checks' ids; `times`, when given, gets each check's wall time.
void run_doctor(const DoctorScope& scope, std::vector<Finding>& out, std::vector<CheckTime>* times = nullptr);
// Runs the fix of `id` when a run of the same scope reports it runnable, then nothing else; false with the reason otherwise.
[[nodiscard]] bool run_doctor_fix(const DoctorScope& scope, std::string_view id, std::string& done, std::string& error);

}  // namespace jage::core
