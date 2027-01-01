#include "crowd_groups.hpp"

#include <algorithm>

#include "jage/animation/loop_time.hpp"

namespace jage::animation {

namespace {
constexpr std::uint64_t kLook = 64;  // a member looks for a larger group once in as many frames
// The way between two poses of a clip.
std::uint64_t span_of(std::uint32_t poses) noexcept { return ~std::uint64_t{0} / poses; }
// Half of it, with what the divisions round away: how far a member's pose may be from its phase.
std::uint64_t reach_of(std::uint32_t poses) noexcept { return span_of(poses) / 2 + 2 * std::uint64_t{poses}; }
// A little less, so that a member that joins does not stand at the edge.
std::uint64_t close_of(std::uint32_t poses) noexcept { return span_of(poses) / 16 * 7; }
// Two steps are the same within what a phase kept in float is off.
std::uint64_t slack_of(std::uint32_t poses) noexcept { return span_of(poses) / 256; }
std::uint64_t apart(std::uint64_t a, std::uint64_t b) noexcept { return std::min(a - b, b - a); }
}  // namespace

std::uint64_t crowd_key(std::uint64_t clip, std::uint64_t avatar, std::uint64_t place) noexcept {
    const std::uint64_t k = (clip * 0x9E3779B97F4A7C15ull) ^ (avatar * 0xC2B2AE3D27D4EB4Full) ^ (place * 0x165667B19E3779F9ull);
    return k == 0 ? 1 : k;
}

std::uint64_t bucket_middle(std::uint64_t phase, std::uint32_t poses) noexcept { return phase_bucket(phase, poses) * span_of(poses) + span_of(poses) / 2; }

std::uint32_t CrowdGroups::add(Clip& clip, std::uint64_t pose, std::uint64_t step) const {
    std::uint32_t id = static_cast<std::uint32_t>(clip.groups.size());
    if (clip.spare.empty()) clip.groups.emplace_back();
    else { id = clip.spare.back(); clip.spare.pop_back(); }
    clip.groups[id] = Group{pose, step, frame_, 0, 0};
    return id;
}

// The largest group near a member that comes, else a new one whole spans from the clip's largest.
std::uint32_t CrowdGroups::place_for(Clip& clip, const Member& m) const {
    std::uint32_t at = kNone, largest = kNone;
    for (std::uint32_t id = 0; id < clip.groups.size(); ++id) {
        const Group& g = clip.groups[id];
        if (g.members == 0) continue;
        if (largest == kNone || g.members > clip.groups[largest].members) largest = id;
        if (apart(g.pose, m.phase) <= reach_of(m.poses) && (at == kNone || g.members > clip.groups[at].members)) at = id;
    }
    if (at != kNone) return at;
    if (largest == kNone) return add(clip, bucket_middle(m.phase, m.poses), 0);
    const std::uint64_t from = clip.groups[largest].pose, span = span_of(m.poses);
    return add(clip, from + phase_bucket(m.phase - from + span / 2, m.poses) * span, 0);
}

void CrowdGroups::sit(Clip& clip, const Member& m, Seat& s, std::uint32_t group) const {
    Group& g = clip.groups[group];
    ++g.members;
    if (group != s.group || s.frame + 1 != frame_) s.beside = kNone;
    s = Seat{m.clip, m.avatar, frame_, m.phase, g.pose - m.phase, s.gap, group, s.beside};
}

// Members that go the same way share again: one joins a group near it, as large as its own or larger, that kept its distance since the last look.
void CrowdGroups::look(Clip& clip, const Member& m, Seat& s) const {
    Group& own = clip.groups[s.group];
    const std::uint64_t within = close_of(m.poses), slack = slack_of(m.poses);
    const auto fits = [&](std::uint32_t id) {
        const Group& g = clip.groups[id];
        return id != s.group && g.members >= own.members && apart(g.step, own.step) <= slack && apart(g.pose, m.phase) <= within && apart(g.pose, own.pose) <= within;
    };
    const std::uint32_t last = s.beside;
    if (last < clip.groups.size() && fits(last) && apart(clip.groups[last].pose - m.phase, s.gap) <= slack) {
        --own.members;
        sit(clip, m, s, last);
        s.beside = kNone;
        return;
    }
    s.beside = kNone;
    for (std::uint32_t id = 0; id < clip.groups.size(); ++id)
        if (fits(id) && (s.beside == kNone || apart(clip.groups[id].pose, m.phase) < apart(clip.groups[s.beside].pose, m.phase))) s.beside = id;
    if (s.beside != kNone) s.gap = clip.groups[s.beside].pose - m.phase;
}

void CrowdGroups::seat(std::span<const Member> members) {
    ++frame_;
    rows_.clear();
    for (const Member& m : members) {
        Clip& c = clips_[{m.clip, m.avatar}];
        if (c.poses != m.poses) { c = Clip{}; c.poses = m.poses; }
        c.frame = frame_;
        Seat& s = seats_[m.id];
        rows_.push_back({&c, &s, s.frame != 0 && s.frame + 1 == frame_ && s.clip == m.clip && s.avatar == m.avatar && s.group < c.groups.size()});
    }
    std::erase_if(clips_, [&](const auto& row) { return row.second.frame != frame_; });
    // a pose goes on by the step most of its members made: a majority vote in one pass
    for (std::size_t i = 0; i < members.size(); ++i) {
        const Row& r = rows_[i];
        if (!r.known) continue;
        Group& g = r.clip->groups[r.seat->group];
        const std::uint64_t step = members[i].phase - r.seat->phase;
        if (g.frame != frame_) { g.frame = frame_; g.members = g.votes = 0; }
        if (g.votes == 0) { g.step = step; g.votes = 1; }
        else if (apart(step, g.step) <= slack_of(members[i].poses)) ++g.votes;
        else --g.votes;
    }
    for (auto& [name, c] : clips_) {
        c.left.clear();
        c.spare.clear();
        for (std::uint32_t id = static_cast<std::uint32_t>(c.groups.size()); id-- > 0;) {
            Group& g = c.groups[id];
            if (g.frame == frame_) g.pose += g.step;
            else { g.members = 0; c.spare.push_back(id); }
        }
    }
    open_.clear();
    for (std::size_t i = 0; i < members.size(); ++i) {
        const Member& m = members[i];
        Clip& c = *rows_[i].clip;
        Seat& s = *rows_[i].seat;
        if (!rows_[i].known) { open_.push_back(static_cast<std::uint32_t>(i)); continue; }
        const std::uint64_t step = m.phase - s.phase;
        std::uint32_t group = s.group;
        if (apart(step, c.groups[group].step) > slack_of(m.poses) || apart(c.groups[group].pose, m.phase) > reach_of(m.poses)) {
            // it leaves with the pose it shows, moved on by its own step; those that leave a group alike stay together
            const auto [found, first] = c.left.try_emplace(m.phase + s.ahead, kNone);
            if (first) found->second = add(c, m.phase + s.ahead, step);
            group = found->second;
        }
        sit(c, m, s, group);
    }
    for (const std::uint32_t i : open_) sit(*rows_[i].clip, members[i], *rows_[i].seat, place_for(*rows_[i].clip, members[i]));
    for (std::size_t i = 0; i < members.size(); ++i)
        if (rows_[i].known && (((members[i].id * 0x9E3779B97F4A7C15ull) >> 32) + frame_) % kLook == 0) look(*rows_[i].clip, members[i], *rows_[i].seat);
    if (seats_.size() != members.size()) std::erase_if(seats_, [&](const auto& row) { return row.second.frame != frame_; });
}

bool CrowdGroups::shown(const Member& member, Shown& out) const {
    const auto found = clips_.find({member.clip, member.avatar});
    const auto own = seats_.find(member.id);
    if (found == clips_.end() || own == seats_.end() || found->second.poses != member.poses || own->second.clip != member.clip || own->second.avatar != member.avatar) return false;
    const Group& g = found->second.groups[own->second.group];
    if (apart(g.pose, member.phase) > reach_of(member.poses)) return false;
    out = {crowd_key(member.clip, member.avatar, std::uint64_t{kMostPoses} + own->second.group), g.pose};
    return true;
}

}  // namespace jage::animation
