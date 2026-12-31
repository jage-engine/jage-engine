#include "jage/player/annotate.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "jage/core/profiler.hpp"

namespace jage::player::annotate {
namespace {

bool contains_str(const std::vector<std::string>& v, std::string_view needle) {
    return !needle.empty() && std::find(v.begin(), v.end(), needle) != v.end();
}

void collect_annotation_anchors(const Annotation& a, std::vector<std::string>& entities, std::vector<std::string>& assets,
                                std::vector<std::string>& materials, std::vector<std::string>& graphs,
                                std::vector<ItemChunkAnchor>& chunks, std::vector<std::array<double, 3>>& points,
                                std::vector<PickUI>& ui_picks, std::vector<std::string>& tokens) {
    auto ingest_p3 = [&](const std::optional<Pick3D>& p3) {
        if (!p3.has_value() || !p3->hit) return;
        if (!p3->entity_stable_id.empty()) entities.push_back(p3->entity_stable_id);
        if (!p3->asset_path.empty()) assets.push_back(p3->asset_path);
        if (!p3->material_path.empty()) materials.push_back(p3->material_path);
        if (!p3->shader_graph.empty()) graphs.push_back(p3->shader_graph);
        if (p3->chunk.has_value() && (!p3->chunk->name.empty() || p3->chunk->cx.has_value()))
            chunks.push_back({p3->chunk->name, p3->chunk->cx, p3->chunk->cz});
        points.push_back({clean_number(p3->world_pos[0]), clean_number(p3->world_pos[1]), clean_number(p3->world_pos[2])});
    };
    auto ingest_ui = [&](const std::optional<PickUI>& pu) {
        if (pu.has_value() && pu->hit) ui_picks.push_back(*pu);
    };
    auto ingest_text = [&](std::string_view t) {
        const std::vector<std::string> toks = tokenize_note_text(t);
        tokens.insert(tokens.end(), toks.begin(), toks.end());
    };

    ingest_text(a.summary);
    for (const Pin& p : a.pins) {
        ingest_text(p.note);
        ingest_p3(p.pick_3d);
        ingest_ui(p.pick_ui);
    }
    for (const Stroke& s : a.strokes) {
        if (s.kind == "arrow") {
            ingest_p3(s.pick_3d);
            ingest_ui(s.pick_ui);
        }
    }
    auto dedup = [](std::vector<std::string>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    dedup(entities);
    dedup(assets);
    dedup(materials);
    dedup(graphs);
    dedup(tokens);
}

std::string format_distance_1dec(double d2) {
    const double meters = std::sqrt(std::max(0.0, d2));
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f", meters);
    return buf;
}

}  // namespace

MatchResult match_inbox(const Annotation& a, std::span<const Item> items, std::size_t limit, bool include_resolved) {
    JAGE_PROFILE_ZONE("annotate.match", "annotate");
    MatchResult res;
    res.annotation_id = a.id;

    std::vector<std::string> entities, assets, materials, graphs, tokens;
    std::vector<ItemChunkAnchor> chunks;
    std::vector<std::array<double, 3>> points;
    std::vector<PickUI> ui_picks;
    collect_annotation_anchors(a, entities, assets, materials, graphs, chunks, points, ui_picks, tokens);

    for (const Item& item : items) {
        if (!include_resolved && item.status != "open") continue;
        MatchCandidate c;
        c.item_id = item.id;
        c.title = item.title;
        c.status = item.status;
        c.category = item.category;

        // 1. Entity stable ID (max 400 bp)
        for (const std::string& eid : entities) {
            if (contains_str(item.anchors.entity_stable_ids, eid)) {
                c.s_entity = 400;
                c.reasons.push_back("entity_stable_id:" + eid);
                break;
            }
        }

        // 2. UI selector and localization key (max 350 bp)
        for (const PickUI& pu : ui_picks) {
            if (contains_str(item.anchors.ui_selectors, pu.selector)) {
                c.s_ui = 350;
                c.reasons.push_back("ui_selector:" + pu.selector);
                break;
            }
        }
        if (c.s_ui == 0) {
            for (const PickUI& pu : ui_picks) {
                if (contains_str(item.anchors.ui_loc_terms, pu.loc_term)) {
                    c.s_ui = 220;
                    c.reasons.push_back("ui_loc:" + pu.loc_term);
                    break;
                }
            }
        }
        if (c.s_ui == 0) {
            for (const PickUI& pu : ui_picks) {
                if (pu.element_name.empty()) continue;
                const std::string suffix = "#" + pu.element_name;
                bool hit = false;
                for (const std::string& sel : item.anchors.ui_selectors) {
                    if (sel.find(suffix) != std::string::npos) {
                        c.s_ui = 180;
                        c.reasons.push_back("ui_element:" + pu.document + "#" + pu.element_name);
                        hit = true;
                        break;
                    }
                }
                if (hit) break;
            }
        }
        c.s_ui = std::min<std::uint32_t>(350u, c.s_ui);

        // 3. Asset, material and shader graph (max 200 bp)
        std::uint32_t s_asset = 0;
        for (const std::string& ap : assets) {
            if (contains_str(item.anchors.asset_paths, ap)) {
                s_asset += 100;
                c.reasons.push_back("asset:" + ap);
                break;
            }
        }
        for (const std::string& mp : materials) {
            if (contains_str(item.anchors.material_paths, mp)) {
                s_asset += 60;
                c.reasons.push_back("material:" + mp);
                break;
            }
        }
        for (const std::string& sg : graphs) {
            if (contains_str(item.anchors.shader_graphs, sg)) {
                s_asset += 40;
                c.reasons.push_back("shader_graph:" + sg);
                break;
            }
        }
        c.s_asset = std::min<std::uint32_t>(200u, s_asset);

        // 4. Streaming chunk and world-space proximity (max 200 bp)
        std::uint32_t s_spatial = 0;
        for (const ItemChunkAnchor& ca : chunks) {
            bool matched = false;
            for (const ItemChunkAnchor& ci : item.anchors.chunks) {
                const bool coord_eq = ca.cx.has_value() && ca.cz.has_value() && ci.cx.has_value() && ci.cz.has_value()
                                      && *ca.cx == *ci.cx && *ca.cz == *ci.cz;
                const bool name_eq = !ca.name.empty() && ca.name == ci.name;
                if (coord_eq || name_eq) {
                    s_spatial += 80;
                    c.reasons.push_back("chunk:" + (!ca.name.empty() ? ca.name : ci.name));
                    matched = true;
                    break;
                }
            }
            if (matched) break;
        }
        if (!points.empty() && !item.anchors.world_points.empty()) {
            double best_d2 = std::numeric_limits<double>::infinity();
            for (const auto& pa : points) {
                for (const auto& pi : item.anchors.world_points) {
                    const double dx = pa[0] - pi[0];
                    const double dy = pa[1] - pi[1];
                    const double dz = pa[2] - pi[2];
                    const double d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < best_d2) best_d2 = d2;
                }
            }
            std::uint32_t dist_bp = 0;
            if (best_d2 <= 4.0) dist_bp = 120;
            else if (best_d2 <= 100.0) dist_bp = 80;
            else if (best_d2 <= 900.0) dist_bp = 40;
            else if (best_d2 <= 10000.0) dist_bp = 15;
            if (dist_bp > 0) {
                s_spatial += dist_bp;
                c.reasons.push_back("world_distance_m:" + format_distance_1dec(best_d2));
            }
        }
        c.s_spatial = std::min<std::uint32_t>(200u, s_spatial);

        // 5. Note token overlap (max 150 bp)
        if (!tokens.empty() && !item.anchors.tokens.empty()) {
            std::size_t inter = 0;
            for (const std::string& t : tokens) {
                if (std::binary_search(item.anchors.tokens.begin(), item.anchors.tokens.end(), t)) ++inter;
            }
            const std::size_t uni = tokens.size() + item.anchors.tokens.size() - inter;
            if (inter > 0 && uni > 0) {
                c.s_text = static_cast<std::uint32_t>((150u * inter) / uni);
                c.reasons.push_back("tokens:" + std::to_string(inter) + "/" + std::to_string(uni));
            }
        }

        // 6. Category agreement (0 or 50 bp)
        if (a.category == item.category) {
            c.s_category = 50;
            c.reasons.push_back("category:" + a.category);
        }

        c.score_bp = std::min<std::uint32_t>(1000u, c.s_entity + c.s_ui + c.s_asset + c.s_spatial + c.s_text + c.s_category);
        if (c.score_bp >= 200u) res.candidates.push_back(std::move(c));
    }

    std::sort(res.candidates.begin(), res.candidates.end(), [](const MatchCandidate& x, const MatchCandidate& y) {
        if (x.score_bp != y.score_bp) return x.score_bp > y.score_bp;
        if (x.s_entity != y.s_entity) return x.s_entity > y.s_entity;
        if (x.s_ui != y.s_ui) return x.s_ui > y.s_ui;
        if (x.s_spatial != y.s_spatial) return x.s_spatial > y.s_spatial;
        return x.item_id < y.item_id;
    });
    if (limit > 0 && res.candidates.size() > limit) res.candidates.resize(limit);
    if (res.candidates.empty()) res.recommendation = "promote";
    else if (res.candidates.front().score_bp >= 450u) res.recommendation = "attach";
    else res.recommendation = "review";
    return res;
}

core::json::Value to_json(const MatchResult& match) {
    core::json::Object root;
    root.emplace_back("annotation_id", core::json::Value(match.annotation_id));
    root.emplace_back("recommendation", core::json::Value(match.recommendation));
    core::json::Array cands;
    for (const MatchCandidate& c : match.candidates) {
        core::json::Object o;
        o.emplace_back("item_id", core::json::Value(c.item_id));
        o.emplace_back("title", core::json::Value(c.title));
        o.emplace_back("status", core::json::Value(c.status));
        o.emplace_back("category", core::json::Value(c.category));
        o.emplace_back("score_bp", core::json::Value(static_cast<std::int64_t>(c.score_bp)));
        o.emplace_back("score", core::json::Value(clean_number(static_cast<double>(c.score_bp) / 1000.0)));
        core::json::Array reasons;
        for (const std::string& r : c.reasons) reasons.emplace_back(r);
        o.emplace_back("reasons", core::json::Value(std::move(reasons)));
        cands.emplace_back(std::move(o));
    }
    root.emplace_back("candidates", core::json::Value(std::move(cands)));
    return core::json::Value(std::move(root));
}

}  // namespace jage::player::annotate
