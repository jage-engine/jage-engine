#pragma once
#include <functional>
#include <map>

#include "jage/roads/document.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

using Ground = std::function<double(XZ)>;

struct Sample {
    XZ position, direction;
    // Positive bend turns left, toward (direction.z, -direction.x).
    double bend = 0, height = 0, climb = 0, left = 0, right = 0;
};

struct Nearest {
    double metre = 0, sideways = 0, distance = 0;
};

namespace detail { struct KerbPath; }

class Line {
public:
    // For a way with its ends resolved. An empty line reports failure in problems.
    [[nodiscard]] static Line build(const Way& way, const Kind& kind, const Ground& ground, Problems& problems);
    [[nodiscard]] double length() const noexcept;
    // Clamps to the ends. At a joint the outgoing piece supplies the bend.
    [[nodiscard]] Sample at(double metre) const noexcept;
    [[nodiscard]] std::optional<double> metres(const Place& place) const noexcept;
    [[nodiscard]] Place place(double metre) const;
    // Sideways distances and offsets are positive to the left.
    [[nodiscard]] Nearest nearest(XZ point) const noexcept;
    [[nodiscard]] Line parallel(double offset, Problems& problems) const;
    [[nodiscard]] std::vector<XZ> points(double error) const;

private:
    friend struct detail::KerbPath;
    friend struct RailTrack;
    struct Piece {
        XZ start, direction;
        double metre, length, bend;
    };
    struct Mark {
        std::string id;
        double metre, height, left, right;
        bool fixed;
    };
    std::vector<Piece> pieces_;
    std::vector<Mark> marks_;
    double rounding_ = 0;
};

using Lines = std::map<std::string, Line, std::less<>>;
[[nodiscard]] Lines build_lines(const Document& document, Kinds kinds, const Ground& ground, Problems& problems);
[[nodiscard]] std::vector<std::string> rebuild(Lines& lines, std::string_view way, const Document& document,
                                              Kinds kinds, const Ground& ground, Problems& problems);

}  // namespace jage::roads
JAGE_FP_STRICT_END
