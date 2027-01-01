// The groups of a presented crowd (manual chapter 32, "Crowds"): members that show one pose, which goes where they go.
#pragma once
#include <cstdint>
#include <map>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace jage::animation {

constexpr std::uint32_t kMostPoses = 4096;  // the poses of one clip

// The name of a pose a crowd shares: a clip, an avatar and a place, a phase bucket below kMostPoses, from there on a group.
[[nodiscard]] std::uint64_t crowd_key(std::uint64_t clip, std::uint64_t avatar, std::uint64_t place) noexcept;
// The middle of a phase bucket.
[[nodiscard]] std::uint64_t bucket_middle(std::uint64_t phase, std::uint32_t poses) noexcept;

// One world's groups. Only the way a phase went since the last frame counts, not what moved it. No pose is further from its member than half a span.
class CrowdGroups {
public:
    struct Member { std::uint64_t id = 0, clip = 0, avatar = 0, phase = 0; std::uint32_t poses = 1; };
    // The pose a member shows: its group's name and the phase it is sampled at.
    struct Shown { std::uint64_t key = 0, phase = 0; };

    // Every member of the frame, in an order that does not change by itself.
    void seat(std::span<const Member> members);
    // False for a member that has no pose here: seat() has not met it, or its phase was moved away since.
    [[nodiscard]] bool shown(const Member& member, Shown& out) const;

private:
    static constexpr std::uint32_t kNone = ~0u;
    struct Group { std::uint64_t pose = 0, step = 0, frame = 0; std::uint32_t members = 0, votes = 0; };  // members 0: free
    struct Clip {
        std::uint64_t frame = 0;
        std::uint32_t poses = 0;
        std::vector<Group> groups;
        std::vector<std::uint32_t> spare;              // the free ones, the lowest last
        std::map<std::uint64_t, std::uint32_t> left;   // this frame's groups of members that left another, by pose
    };
    // ahead: how far the pose is in front of the member's phase. beside: a group it may join, `gap` in front of it at its last look
    struct Seat { std::uint64_t clip = 0, avatar = 0, frame = 0, phase = 0, ahead = 0, gap = 0; std::uint32_t group = kNone, beside = kNone; };
    struct Row { Clip* clip = nullptr; Seat* seat = nullptr; bool known = false; };  // known: it showed this clip in the last frame

    [[nodiscard]] std::uint32_t add(Clip& clip, std::uint64_t pose, std::uint64_t step) const;
    [[nodiscard]] std::uint32_t place_for(Clip& clip, const Member& m) const;
    void sit(Clip& clip, const Member& m, Seat& s, std::uint32_t group) const;
    void look(Clip& clip, const Member& m, Seat& s) const;

    std::map<std::pair<std::uint64_t, std::uint64_t>, Clip> clips_;  // by clip and avatar
    std::unordered_map<std::uint64_t, Seat> seats_;
    std::vector<Row> rows_;            // this frame's members
    std::vector<std::uint32_t> open_;  // those that come
    std::uint64_t frame_ = 0;
};

}  // namespace jage::animation
