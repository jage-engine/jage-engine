#pragma once
#include <string>
#include <vector>

#include "jage/animation/contacts.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The whole-clip solve (manual chapter 32, "Contacts and carrying a clip"): the smallest smooth change over time that keeps a clip's contacts.
namespace jage::animation {

enum class Places : std::uint8_t { Moved, Kept };  // steps in the body's own size, or in the source's metres
struct ContactMove { std::size_t contact = 0; Vec3 by{}; };
struct SolveSettings {
    bool solve = true;                // false: the plain carry of bake_retargeted, only checked
    Places places = Places::Moved;
    std::vector<ContactMove> moves;   // a contact's place by metres in model space; a load's place in the frame of what carries it
    Vec3 end{};                       // the end point of the way by metres in model space
    float end_turn = 0;               // and by degrees about up
    float turn_limit = 1.1f;          // times a joint's fastest turn in the source; a contact goes before it
    float longest = 600;              // seconds of a clip the solve takes, a longer one is carried plainly with a remark
    float chord = 0.0008f;            // metres a planted limb may cut its arc between two samples, by an estimate from above
};
// What the solve could not keep, one per contact or joint, or why a clip was not solved; `text` says it in a sentence.
struct SolveRemark {
    enum class Kind : std::uint8_t { Contact, Turn, Floor, Unknown, Slip, Limit, Clip };
    Kind kind = Kind::Contact;
    std::string name, text;
    float at = 0, amount = 0;         // clip seconds; metres missed or slipped, times the source's turn, or degrees past a limit
};
struct SolveReport {
    std::vector<SolveRemark> remarks;
    ClipCheck before, after;          // the plain carry or the clip as it was, and the result, against the source
    float way = 1;                    // the share of the source's scaled way that is left
    float rate = 0;
    int unknowns = 0, steps = 0;      // of the largest system solved, and of all
    [[nodiscard]] bool met() const noexcept { return remarks.empty(); }
};
// The clip of the source rig on the target rig with its contacts kept. Contacts come from the clip's markers, else from find_contacts.
[[nodiscard]] ClipSource carry_clip(const Clip& clip, const Avatar& source, const Avatar& target, const SolveSettings& settings, SolveReport& report);
// The clip on its own rig with its contacts kept: moved ones at their new place, the others where they are.
[[nodiscard]] ClipSource solve_clip(const Clip& clip, const Avatar& avatar, const SolveSettings& settings, SolveReport& report);
// What a model's import setting `contacts` asks of a take: its contacts as markers, and with Solve the take itself keeping them.
void import_contacts(assets::ModelContacts mode, const Skeleton& rig, std::string_view profile, ClipSource& clip);
[[nodiscard]] core::json::Value report_to_json(const SolveReport& report);
// `jage anim check`, `solve` and `retarget` as an array of their arguments; the answer of --json, or {"error": ...}.
[[nodiscard]] core::json::Value clip_request(const core::json::Value& request);

}  // namespace jage::animation

JAGE_FP_STRICT_END
