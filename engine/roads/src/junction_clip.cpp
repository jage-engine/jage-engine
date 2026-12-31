// The only file that calls Clipper2, whose error channel is an exception.
#include <exception>

#include "clipper2/clipper.engine.h"
#include "junction_rings.hpp"

namespace jage::roads::area {
namespace {

Clipper2Lib::Paths64 to_paths(const Rings& rings) {
    Clipper2Lib::Paths64 out;
    out.reserve(rings.size());
    for (const Ring& ring : rings) {
        Clipper2Lib::Path64 path;
        path.reserve(ring.size());
        for (const Pt p : ring) path.emplace_back(p.x, p.y);
        out.push_back(std::move(path));
    }
    return out;
}

}  // namespace

bool clip(Op op, const Rings& a, const Rings& b, Rings& out) {
    using namespace Clipper2Lib;
    Rings result;
    bool ok = false;
    try {
        Clipper64 clipper;
        clipper.PreserveCollinear(true);
        clipper.AddSubject(to_paths(a));
        if (!b.empty()) {
            if (op == Op::subtract) clipper.AddClip(to_paths(b));
            else clipper.AddSubject(to_paths(b));
        }
        Paths64 paths;
        ok = clipper.Execute(op == Op::subtract ? ClipType::Difference : ClipType::Union, op == Op::positive ? FillRule::Positive : FillRule::NonZero, paths);
        result.reserve(paths.size());
        for (const Path64& path : paths) {
            Ring ring;
            ring.reserve(path.size());
            for (const Point64& p : path) ring.push_back({static_cast<std::int32_t>(p.x), static_cast<std::int32_t>(p.y)});
            result.push_back(std::move(ring));
        }
    } catch (const std::exception&) {
        return false;
    }
    canonical(result);
    out = std::move(result);
    return ok;
}

}  // namespace jage::roads::area
