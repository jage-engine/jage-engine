// What several modifiers on one figure come to together, and which of them causes it (manual chapter 32, "Together on the figure").
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "movement_run.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation::detail {
namespace {
struct Source { std::uint64_t modifier = 0; std::uint32_t serial = 0; MoveEffect effect; };

float number_at(const void* base, const schema::Field& f) {
    float v = 0;
    std::memcpy(&v, static_cast<const std::byte*>(base) + f.offset, sizeof v);
    return v;
}
// The numbers of a struct that are 1 as they come are factors: each that somebody changes is a row.
template <typename T> void factors(TogetherWhat what, const T& all, T MoveEffect::* of, std::span<const Source> sources, std::vector<TogetherRow>& out) {
    const schema::Type* t = schema::find_type(schema::StructTraits<T>::name);
    if (t == nullptr) return;
    for (const schema::Field& f : t->fields) {
        if (f.kind != schema::Kind::F32 || f.count != 1 || number_at(t->defaults, f) != 1) continue;
        TogetherRow row{.what = what, .name = std::string(f.name), .value = number_at(&all, f), .causes = {}};
        for (const Source& s : sources) if (const float own = number_at(&(s.effect.*of), f); own != 1) row.causes.push_back({s.modifier, own});
        if (!row.causes.empty()) out.push_back(std::move(row));
    }
}
}  // namespace

std::uint64_t modifier_by(const MoveModifiers& m, std::uint32_t serial) noexcept {
    for (const ActiveModifier& a : m.active) if (serial != 0 && a.serial == serial) return a.modifier.id;
    return 0;
}
void together(const MoveModifiers& m, std::span<const WorkingPart> parts, std::vector<TogetherRow>& out) {
    std::vector<Source> sources;
    for (const WorkingPart& w : parts) {
        if (w.part->kind->tick == nullptr) continue;
        if (sources.empty() || sources.back().serial != w.serial) sources.push_back({modifier_by(m, w.serial), w.serial, {}});
        w.part->kind->tick({.fields = w.part->fields.get(), .strength = w.strength, .weight = w.weight, .age = w.age, .dt = m.tick_seconds, .serial = w.serial, .direction = w.direction, .seed = w.seed}, sources.back().effect);
    }
    std::ranges::reverse(sources);
    factors(TogetherWhat::Pace, m.pace, &MoveEffect::pace, sources, out);
    factors(TogetherWhat::Balance, m.balance, &MoveEffect::balance, sources, out);
    if (const schema::Type* abilities = schema::find_type("MoveAbility")) for (const schema::EnumEntry& a : abilities->enum_entries) {
        TogetherRow row{.what = TogetherWhat::NotPossible, .name = short_name(a.name), .value = 1, .causes = {}};
        for (const Source& s : sources) if (!s.effect.pace.can(static_cast<MoveAbility>(a.value))) row.causes.push_back({s.modifier, 1});
        if (!row.causes.empty()) out.push_back(std::move(row));
    }
    const std::size_t first = out.size();
    for (const TakesAsk& ask : m.takes) {
        const std::string tag(schema::intern_text(ask.tag));
        const auto by = std::ranges::find(sources, ask.serial, &Source::serial);
        const TogetherCause cause{by != sources.end() ? by->modifier : 0, 1};
        const auto row = std::ranges::find(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(), tag, &TogetherRow::name);
        if (row == out.end()) out.push_back({.what = TogetherWhat::Takes, .name = tag, .value = 1, .causes = {cause}});
        else if (std::ranges::find(row->causes, cause.modifier, &TogetherCause::modifier) == row->causes.end()) row->causes.push_back(cause);
    }
}

}  // namespace jage::animation::detail

JAGE_FP_STRICT_END
