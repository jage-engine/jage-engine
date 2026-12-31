#pragma once
// The device report of the Java calls (manual 26, "The Java report"): the player's --java-report and the probe platform/java.
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::java {

// Runs fn(context) on another thread (a job worker in the player) and returns when it ended.
using Elsewhere = void (*)(void (*fn)(void*), void* context);

// The cost bounds of a device class, given by the caller (--java-bounds); below 0 is unchecked.
struct CostBounds {
    double member_ns = -1;      // a call by member over the hand-written JNI call: static, on the activity, on a constructed object
    double named_ns = -1;       // a call by name over the call by member
    double resolution_us = -1;  // the first resolution by arguments
};
// A call by member in total, checked on every class with or without bounds: the products' per-frame need.
inline constexpr double kMemberCeilingNs = 1000;
// Adds "member=150,named=100,resolution=2000" or a part of it to out, a key of an earlier word replaced (a repeated --java-bounds):
// each key at most once in the word, at least one, every value a number above 0; out is unchanged on an error.
[[nodiscard]] bool add_cost_bounds(std::string_view text, CostBounds& out, std::string& error);

// What the report's cost loops measured, nanoseconds per call (first resolution in microseconds); below 0 not measured.
struct Costs {
    double raw = -1, member = -1, named = -1;
    double receiver_raw = -1, receiver = -1;        // Activity.hashCode on the activity, a subclass of the member's class
    double constructed_raw = -1, constructed = -1;  // Point.hashCode on a new Point, the member's own class
    double string = -1, first_resolution_us = -1;
};
// The cost line, ending "within ...", "unchecked but for member under 1000" or in a development app "unchecked: development build",
// then "java: cost FAILED <what> <measured> over <bound>" for each miss; missed says whether there was one.
[[nodiscard]] std::vector<std::string> cost_lines(const Costs& costs, const CostBounds& bounds, bool development, bool& missed);

struct ReportOptions {
    CostBounds bounds;
    bool cost_parts = false;   // one line more: a call by member cut after each of its parts (--java-cost-parts)
    bool development = false;  // the app runs debuggable (platform::development_app()): no bound is checked, a given one is refused
};
struct Report {
    std::vector<std::string> lines;  // one per check, the last "java report end" or "java report FAILED"
    bool failed = false;             // a check or a cost bound missed
    bool refused = false;            // bounds given to a development app: nothing ran, the caller's exit code is 2
};
// Off Android one line that says why Java is not available, then "java report end".
[[nodiscard]] Report device_report(Elsewhere elsewhere, const ReportOptions& options = {});
// The platform report's line: "java: available" or "java: not available (<reason>)".
[[nodiscard]] std::string availability_line();

}  // namespace jage::platform::java

JAGE_FP_STRICT_END
