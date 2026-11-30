#include "map/pathfinder.hpp"
#include "map/pathfinding_grid.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cmath>
#include <cfloat>
#include <functional>
#include <limits>
#include <queue>
#include <spdlog/spdlog.h>

namespace osc::map {

static constexpr f32 SQRT2 = 1.41421356f;

/// How far a path looks for open ground from a blocked cell: around an
/// impassable goal (find_path), or out of the footprint a unit stands in
/// (astar, reachability).
static constexpr f32 NEAREST_PASSABLE_METRES = 40.0f;

/// What a step across a footprint costs, leaving one, against open ground.
static constexpr f32 ESCAPE_COST = 10.0f;

/// The heuristic is weighted this little over the octile distance, so that
/// among the many cells of equal cost on open ground A* follows the ones
/// nearer the goal instead of flooding them all. A path is then at most 0.1%
/// longer than the shortest; a four-AI game's searches expand 9 times fewer
/// cells.
static constexpr f32 HEURISTIC_WEIGHT = 1.001f;

Pathfinder::Pathfinder(const PathfindingGrid& grid) : grid_(grid) {}

i32 Pathfinder::cells_for(f32 metres) const {
    return static_cast<i32>(std::ceil(metres / static_cast<f32>(grid_.cell_size())));
}

u32 Pathfinder::node_budget() const {
    const f32 scale = REFERENCE_CELL / static_cast<f32>(grid_.cell_size());
    return static_cast<u32>(static_cast<f32>(MAX_NODES_EXPLORED) * scale * scale);
}

size_t Pathfinder::cached_path_cells() const {
    return static_cast<size_t>(static_cast<f32>(MAX_CACHED_PATH_CELLS) * REFERENCE_CELL /
                               static_cast<f32>(grid_.cell_size()));
}

bool Pathfinder::clear_segment(f32 start_x, f32 start_z, f32 goal_x, f32 goal_z,
                               const std::string& layer, f32 draft, bool amphibious) const {
    if (!std::isfinite(start_x) || !std::isfinite(start_z) || !std::isfinite(goal_x) ||
        !std::isfinite(goal_z) || grid_.grid_width() == 0 || grid_.grid_height() == 0)
        return false;
    u32 sx = 0, sz = 0, gx = 0, gz = 0;
    grid_.world_to_grid(start_x, start_z, sx, sz);
    grid_.world_to_grid(goal_x, goal_z, gx, gz);
    const auto mover = PathfindingGrid::classify(layer, draft, amphibious);
    const auto open_at = [&](i64 x, i64 z) {
        return x >= 0 && z >= 0 && x < grid_.grid_width() && z < grid_.grid_height() &&
               grid_.passable_at(static_cast<u32>(z) * grid_.grid_width() + static_cast<u32>(x),
                                 mover);
    };
    if (!open_at(sx, sz)) return false;
    if (sx == gx && sz == gz) return true;

    // The physical segment, not the line between endpoint cell centres.
    // Double products compare boundary crossing distances without an
    // epsilon or accumulated DDA steps; exact corner crossings check both
    // side cells, as A* does. Clamp outside endpoints as world_to_grid does.
    const f64 size = grid_.cell_size();
    const f64 ax = std::clamp(f64{start_x}, 0.0, grid_.grid_width() * size);
    const f64 az = std::clamp(f64{start_z}, 0.0, grid_.grid_height() * size);
    const f64 bx = std::clamp(f64{goal_x}, 0.0, grid_.grid_width() * size);
    const f64 bz = std::clamp(f64{goal_z}, 0.0, grid_.grid_height() * size);
    const f64 dx = std::abs(bx - ax), dz = std::abs(bz - az);
    const i64 step_x = gx > sx ? 1 : -1;
    const i64 step_z = gz > sz ? 1 : -1;
    i64 x = sx, z = sz;
    while (x != gx || z != gz) {
        const f64 edge_x = static_cast<f64>(x + (step_x > 0 ? 1 : 0)) * size;
        const f64 edge_z = static_cast<f64>(z + (step_z > 0 ? 1 : 0)) * size;
        const f64 next_x =
            x == gx ? std::numeric_limits<f64>::infinity() : std::abs(edge_x - ax) * dz;
        const f64 next_z =
            z == gz ? std::numeric_limits<f64>::infinity() : std::abs(edge_z - az) * dx;
        if (next_x == next_z) {
            if (!open_at(x + step_x, z) || !open_at(x, z + step_z)) return false;
            x += step_x;
            z += step_z;
        } else if (next_x < next_z) {
            x += step_x;
        } else {
            z += step_z;
        }
        if (!open_at(x, z)) return false;
    }
    return true;
}

PathResult Pathfinder::find_path(f32 start_x, f32 start_z,
                                  f32 goal_x, f32 goal_z,
                                  const std::string& layer,
                                  f32 draft, bool amphibious) const {
    PathResult result;
    last_nodes_explored_ = 0;

    u32 sx, sz, gx, gz;
    grid_.world_to_grid(start_x, start_z, sx, sz);
    grid_.world_to_grid(goal_x, goal_z, gx, gz);

    // If start == goal (same cell), trivial path. It searches nothing, so it
    // spends none of the tick's budget: a unit parked on its patrol point
    // asks every tick, and must not starve everyone else's paths.
    if (sx == gx && sz == gz) {
        result.found = true;
        result.waypoints.push_back({goal_x, 0, goal_z});
        return result;
    }

    // A clear segment needs no search. In particular, a large group on
    // open ground must not start eight units at a time while waiting for
    // the shared A* budget. Use the same complete cell/corner checks as
    // smoothing; a footprint escape or obstructed route still searches.
    if (clear_segment(start_x, start_z, goal_x, goal_z, layer, draft, amphibious)) {
        f32 wx = 0, wz = 0;
        grid_.grid_to_world(sx, sz, wx, wz);
        result.found = true;
        result.waypoints.push_back({wx, 0, wz});
        result.waypoints.push_back({goal_x, 0, goal_z});
        return result;
    }

    if (!can_pathfind()) {
        result.throttled = true;
        return result;
    }
    increment_request_count();

    // If goal cell is impassable, find nearest passable cell
    if (!grid_.is_passable_for(gx, gz, layer, draft, amphibious)) {
        // Spiral search outward from goal for nearest passable cell
        bool found_alt = false;
        for (i32 radius = 1; radius <= cells_for(NEAREST_PASSABLE_METRES) && !found_alt; ++radius) {
            i32 igx = static_cast<i32>(gx);
            i32 igz = static_cast<i32>(gz);
            for (i32 dz = -static_cast<i32>(radius); dz <= static_cast<i32>(radius) && !found_alt; ++dz) {
                for (i32 dx = -static_cast<i32>(radius); dx <= static_cast<i32>(radius); ++dx) {
                    if (std::abs(dx) != static_cast<i32>(radius) &&
                        std::abs(dz) != static_cast<i32>(radius))
                        continue; // only check perimeter
                    i32 nx = igx + dx;
                    i32 nz = igz + dz;
                    if (nx < 0 || nz < 0) continue;
                    u32 ux = static_cast<u32>(nx);
                    u32 uz = static_cast<u32>(nz);
                    if (grid_.is_passable_for(ux, uz, layer, draft, amphibious)) {
                        gx = ux;
                        gz = uz;
                        // Update goal world position to cell center
                        grid_.grid_to_world(gx, gz, goal_x, goal_z);
                        found_alt = true;
                        break;
                    }
                }
            }
        }
        if (!found_alt) {
            spdlog::trace("Pathfinder: no passable cell near goal ({}, {})", goal_x, goal_z);
            return result; // found = false
        }
    }

    // A goal moved to the nearest open cell may be the one the unit is on:
    // it is as close as it gets.
    if (sx == gx && sz == gz) {
        result.found = true;
        result.partial = true;
        result.waypoints.push_back({goal_x, 0, goal_z});
        return result;
    }

    // Run A*. A unit that can't take a first step is closed in by buildings
    // (standing in one, or in a gap between them): it leaves across them.
    auto grid_path = astar(sx, sz, gx, gz, layer, draft, amphibious, false);
    if (grid_path.cells.empty() && grid_.get(sx, sz) != CellPassability::Obstacle)
        grid_path = astar(sx, sz, gx, gz, layer, draft, amphibious, true);
    if (grid_path.cells.empty()) {
        spdlog::trace("Pathfinder: A* found no path from ({},{}) to ({},{})", sx, sz, gx, gz);
        return result; // found = false
    }
    result.partial = !grid_path.reached_goal;

    // Smooth path
    auto smoothed = smooth_path(grid_path.cells, layer, draft, amphibious);

    // Convert to world coordinates
    result.found = true;
    for (size_t i = 0; i < smoothed.size(); ++i) {
        f32 wx, wz;
        grid_.grid_to_world(smoothed[i].first, smoothed[i].second, wx, wz);
        result.waypoints.push_back({wx, 0, wz});
    }

    // Replace last waypoint with exact goal position (a partial path ends at
    // the reachable cell, not at the unreachable goal)
    if (!result.waypoints.empty() && !result.partial) {
        bool retain_centre = false;
        if (result.waypoints.size() > 1) {
            const auto& before = result.waypoints[result.waypoints.size() - 2];
            u32 px = 0, pz = 0;
            grid_.world_to_grid(before.x, before.z, px, pz);
            retain_centre =
                grid_.is_passable_for(px, pz, layer, draft, amphibious) &&
                !clear_segment(before.x, before.z, goal_x, goal_z, layer, draft, amphibious);
        }
        if (retain_centre) {
            // The centre-to-centre route is clear, but its final corner
            // cannot be replaced by an arbitrary point in the goal cell.
            result.waypoints.push_back({goal_x, 0, goal_z});
        } else {
            result.waypoints.back().x = goal_x;
            result.waypoints.back().z = goal_z;
        }
    }

    return result;
}

Pathfinder::GridPath Pathfinder::astar(u32 sx, u32 sz, u32 gx, u32 gz, const std::string& layer,
                                       f32 draft, bool amphibious, bool closed_in) const {
    const u32 w = grid_.grid_width();
    const u32 h = grid_.grid_height();
    const u32 total = w * h;
    const f32 cs = static_cast<f32>(grid_.cell_size());

    auto idx = [w](u32 x, u32 z) -> u32 { return z * w + x; };

    const PathfindingGrid::MoveClass mover = PathfindingGrid::classify(layer, draft, amphibious);
    if (cached_grid_version_ != grid_.version()) {
        path_cache_.clear();
        cached_grid_version_ = grid_.version();
    }
    const CachedPathKey key{sx,
                            sz,
                            gx,
                            gz,
                            static_cast<u8>(mover.kind),
                            mover.kind == PathfindingGrid::MoveClass::Kind::Water
                                ? std::bit_cast<u32>(mover.draft)
                                : 0u,
                            closed_in};
    for (size_t i = path_cache_.size(); i != 0; --i) {
        const auto& entry = path_cache_[i - 1];
        if (!(entry.key == key)) continue;
        last_nodes_explored_ = entry.nodes_explored;
        GridPath result = entry.path;
        std::rotate(path_cache_.begin() + static_cast<std::ptrdiff_t>(i - 1),
                    path_cache_.begin() + static_cast<std::ptrdiff_t>(i), path_cache_.end());
        return result;
    }
    const auto remember = [&](const GridPath& path, u32 nodes) {
        // Large routes remain uncached so retained scratch memory stays bounded.
        if (path.cells.size() > cached_path_cells()) return;
        if (path_cache_.size() == MAX_CACHED_PATHS) path_cache_.erase(path_cache_.begin());
        path_cache_.push_back({key, path, nodes});
    };

    // A new stamp, instead of clearing the buffers (see seen_stamp_).
    if (seen_stamp_.size() != total) {
        g_cost_buf_.assign(total, FLT_MAX);
        parent_buf_.assign(total, UINT32_MAX);
        seen_stamp_.assign(total, 0);
        closed_stamp_.assign(total, 0);
        stamp_ = 0;
    }
    if (++stamp_ == 0) { // wrapped: old stamps could look current
        std::fill(seen_stamp_.begin(), seen_stamp_.end(), 0u);
        std::fill(closed_stamp_.begin(), closed_stamp_.end(), 0u);
        stamp_ = 1;
    }
    const u32 stamp = stamp_;
    auto g_cost = [&](u32 i) { return seen_stamp_[i] == stamp ? g_cost_buf_[i] : FLT_MAX; };
    auto reach = [&](u32 i, f32 g, u32 from) {
        g_cost_buf_[i] = g;
        parent_buf_[i] = from;
        seen_stamp_[i] = stamp;
    };
    auto closed = [&](u32 i) { return closed_stamp_[i] == stamp; };

    // Priority queue: (f_cost, node_index)
    using PQEntry = std::pair<f32, u32>;
    std::priority_queue<PQEntry, std::vector<PQEntry>, std::greater<PQEntry>> open;

    // Octile heuristic
    auto heuristic = [&](u32 x, u32 z) -> f32 {
        f32 dx = static_cast<f32>(x > gx ? x - gx : gx - x);
        f32 dz = static_cast<f32>(z > gz ? z - gz : gz - z);
        f32 mn = std::min(dx, dz);
        f32 mx = std::max(dx, dz);
        return (mx + (SQRT2 - 1.0f) * mn) * cs * HEURISTIC_WEIGHT;
    };

    // A unit inside a structure's footprint -- a factory's new unit, a
    // builder its own buildings closed in -- or `closed_in` by them leaves
    // across them: the obstacle cells joined to its start count as open, out
    // to the radius reachability() looks for a way out. Only where the ground
    // beneath is open: a footprint over a cliff's foot doesn't lead up it.
    auto& escape = escape_buf_;
    const bool escaping = closed_in || grid_.get(sx, sz) == CellPassability::Obstacle;
    if (escaping) {
        escape.assign(total, 0);
        std::vector<u32> frontier{idx(sx, sz)};
        escape[idx(sx, sz)] = 1;
        while (!frontier.empty()) {
            const u32 cur = frontier.back();
            frontier.pop_back();
            const i32 cx = static_cast<i32>(cur % w);
            const i32 cz = static_cast<i32>(cur / w);
            for (const auto& d :
                 {std::pair{1, 0}, std::pair{-1, 0}, std::pair{0, 1}, std::pair{0, -1}}) {
                const i32 nx = cx + d.first;
                const i32 nz = cz + d.second;
                if (nx < 0 || nz < 0 || static_cast<u32>(nx) >= w || static_cast<u32>(nz) >= h)
                    continue;
                if (std::abs(nx - static_cast<i32>(sx)) > cells_for(NEAREST_PASSABLE_METRES) ||
                    std::abs(nz - static_cast<i32>(sz)) > cells_for(NEAREST_PASSABLE_METRES))
                    continue;
                const u32 n = idx(static_cast<u32>(nx), static_cast<u32>(nz));
                const u32 ux = static_cast<u32>(nx);
                const u32 uz = static_cast<u32>(nz);
                if (escape[n] || grid_.get(ux, uz) != CellPassability::Obstacle ||
                    !grid_.terrain_passable_at(n, mover))
                    continue;
                escape[n] = 1;
                frontier.push_back(n);
            }
        }
    }
    auto passable = [&](u32 x, u32 z) {
        const u32 i = idx(x, z);
        return grid_.passable_at(i, mover) || (escaping && escape[i] != 0);
    };

    u32 start_idx = idx(sx, sz);
    reach(start_idx, 0, UINT32_MAX);
    open.push({heuristic(sx, sz), start_idx});

    // 8 directions: dx, dz pairs
    static constexpr i32 dirs[8][2] = {
        {1, 0}, {-1, 0}, {0, 1}, {0, -1},
        {1, 1}, {1, -1}, {-1, 1}, {-1, -1}
    };

    u32 nodes_explored = 0;
    u32 goal_idx = idx(gx, gz);
    // Closest explored cell to the goal (by heuristic, then by path cost),
    // the fallback destination when the goal cannot be reached.
    u32 best_idx = start_idx;
    f32 best_h = heuristic(sx, sz);

    while (!open.empty()) {
        auto [f, cur_idx] = open.top();
        open.pop();

        if (cur_idx == goal_idx) break; // found path

        if (closed(cur_idx)) continue;
        closed_stamp_[cur_idx] = stamp;

        {
            const f32 h_cur = heuristic(cur_idx % w, cur_idx / w);
            if (h_cur < best_h || (h_cur == best_h && g_cost(cur_idx) < g_cost(best_idx))) {
                best_h = h_cur;
                best_idx = cur_idx;
            }
        }

        if (++nodes_explored > node_budget()) {
            spdlog::trace("Pathfinder: A* hit search limit ({} nodes)", node_budget());
            break; // fall through to the closest cell found so far
        }

        u32 cx = cur_idx % w;
        u32 cz = cur_idx / w;

        for (auto& dir : dirs) {
            i32 nx = static_cast<i32>(cx) + dir[0];
            i32 nz = static_cast<i32>(cz) + dir[1];
            if (nx < 0 || nz < 0 || static_cast<u32>(nx) >= w || static_cast<u32>(nz) >= h)
                continue;

            u32 unx = static_cast<u32>(nx);
            u32 unz = static_cast<u32>(nz);
            u32 n_idx = idx(unx, unz);

            if (closed(n_idx)) continue;
            if (!passable(unx, unz)) continue;

            // Diagonal: also check that both cardinal neighbors are passable
            // (prevent cutting corners through walls)
            if (dir[0] != 0 && dir[1] != 0) {
                i32 card_x_i = static_cast<i32>(cx) + dir[0];
                i32 card_z_i = static_cast<i32>(cz) + dir[1];
                if (card_x_i < 0 || static_cast<u32>(card_x_i) >= w ||
                    card_z_i < 0 || static_cast<u32>(card_z_i) >= h)
                    continue;
                u32 card_x = static_cast<u32>(card_x_i);
                u32 card_z = static_cast<u32>(card_z_i);
                if (!passable(card_x, cz) || !passable(cx, card_z)) continue;
            }

            bool diagonal = (dir[0] != 0 && dir[1] != 0);
            f32 move_cost = diagonal ? SQRT2 * cs : cs;
            // Blocked ground is left by the shortest way: across the unit's
            // own footprint, not through the buildings packed beside it
            // (whose cells the escape can't tell from its own).
            if (escaping && escape[n_idx] != 0) move_cost *= ESCAPE_COST;
            f32 new_g = g_cost(cur_idx) + move_cost;

            if (new_g < g_cost(n_idx)) {
                reach(n_idx, new_g, cur_idx);
                f32 f_new = new_g + heuristic(unx, unz);
                open.push({f_new, n_idx});
            }
        }
    }

    last_nodes_explored_ = nodes_explored;

    // Reconstruct the path to the goal, or else to the closest cell reached.
    GridPath result;
    result.reached_goal = g_cost(goal_idx) != FLT_MAX;
    const u32 end_idx = result.reached_goal ? goal_idx : best_idx;
    if (end_idx == start_idx) { // nowhere to go
        remember(result, nodes_explored);
        return result;
    }

    u32 cur = end_idx;
    while (cur != UINT32_MAX) {
        result.cells.push_back({cur % w, cur / w});
        cur = parent_buf_[cur];
    }
    std::reverse(result.cells.begin(), result.cells.end());
    remember(result, nodes_explored);
    return result;
}

std::vector<std::pair<u32, u32>> Pathfinder::smooth_path(
    const std::vector<std::pair<u32, u32>>& path,
    const std::string& layer, f32 draft, bool amphibious) const {
    if (path.size() <= 2) return path;

    std::vector<std::pair<u32, u32>> smoothed;
    smoothed.push_back(path.front());

    size_t current = 0;
    while (current < path.size() - 1) {
        // Find the farthest visible waypoint. Looking back from the end
        // selects the same node without sweeping every shorter segment
        // first on an open route.
        size_t farthest = current + 1;
        for (size_t i = path.size() - 1; i > current + 1; --i) {
            if (has_line_of_sight(path[current].first, path[current].second,
                                  path[i].first, path[i].second, layer,
                                  draft, amphibious)) {
                farthest = i;
                break;
            }
        }
        smoothed.push_back(path[farthest]);
        current = farthest;
    }

    return smoothed;
}

bool Pathfinder::has_line_of_sight(u32 x0, u32 z0, u32 x1, u32 z1,
                                    const std::string& layer,
                                    f32 draft, bool amphibious) const {
    const i32 dx = std::abs(static_cast<i32>(x1) - static_cast<i32>(x0));
    const i32 dz = std::abs(static_cast<i32>(z1) - static_cast<i32>(z0));
    const i32 sx = x1 > x0 ? 1 : (x1 < x0 ? -1 : 0);
    const i32 sz = z1 > z0 ? 1 : (z1 < z0 ? -1 : 0);

    i32 x = static_cast<i32>(x0);
    i32 z = static_cast<i32>(z0);
    const PathfindingGrid::MoveClass mover = PathfindingGrid::classify(layer, draft, amphibious);
    const u32 w = grid_.grid_width();
    const auto open_at = [&](i32 cx, i32 cz) {
        return cx >= 0 && cz >= 0 && static_cast<u32>(cx) < w &&
               static_cast<u32>(cz) < grid_.grid_height() &&
               grid_.passable_at(static_cast<u32>(cz) * w + static_cast<u32>(cx), mover);
    };

    if (!open_at(x, z)) return false;
    i64 crossed_x = 0, crossed_z = 0;
    // Traverse every cell crossed between the cell centres. Comparing
    // the next edge's rational distance uses integers, including exact
    // corner crossings, without skipping cells as raster sampling did.
    while (x != static_cast<i32>(x1) || z != static_cast<i32>(z1)) {
        const i64 next_x = (2 * crossed_x + 1) * dz;
        const i64 next_z = (2 * crossed_z + 1) * dx;
        if (next_x == next_z) {
            // Match A*'s diagonal rule: neither side of a corner may be
            // blocked. A valid search path must remain valid when pulled
            // straight, as Moho's swept navigator shortcuts require.
            if (!open_at(x + sx, z) || !open_at(x, z + sz)) return false;
            x += sx;
            z += sz;
            ++crossed_x;
            ++crossed_z;
        } else if (next_x < next_z) {
            x += sx;
            ++crossed_x;
        } else {
            z += sz;
            ++crossed_z;
        }
        if (!open_at(x, z)) return false;
    }
    return true;
}

// --- Reachability ----------------------------------------------------------

namespace {

bool is_naval_layer(const std::string& layer) {
    return layer == "Water" || layer == "Seabed" || layer == "Sub";
}

/// Visit the cells at Chebyshev distance exactly `r` from (cx, cz) that lie
/// inside a w x h grid.
template <typename Fn>
void for_ring(i32 cx, i32 cz, i32 r, u32 w, u32 h, Fn&& fn) {
    auto visit = [&](i32 x, i32 z) {
        if (x >= 0 && z >= 0 && static_cast<u32>(x) < w && static_cast<u32>(z) < h)
            fn(static_cast<u32>(x), static_cast<u32>(z));
    };
    if (r == 0) {
        visit(cx, cz);
        return;
    }
    for (i32 dx = -r; dx <= r; ++dx) {
        visit(cx + dx, cz - r);
        visit(cx + dx, cz + r);
    }
    for (i32 dz = -r + 1; dz <= r - 1; ++dz) {
        visit(cx - r, cz + dz);
        visit(cx + r, cz + dz);
    }
}


} // namespace

const Pathfinder::ComponentLabels& Pathfinder::labels_for(
    const std::string& layer, f32 draft, bool amphibious) const {
    const bool naval = !amphibious && is_naval_layer(layer);
    const f32 key_draft =
        naval && draft > 0 ? std::ceil(draft / DRAFT_KEY_STEP) * DRAFT_KEY_STEP : 0.0f;

    ComponentLabels* set = nullptr;
    for (auto& s : label_cache_) {
        if (s.amphibious == amphibious && s.naval == naval && s.draft == key_draft) {
            set = &s;
            break;
        }
    }
    if (!set) {
        if (label_cache_.size() < MAX_LABEL_SETS) {
            set = &label_cache_.emplace_back();
        } else {
            set = &*std::min_element(label_cache_.begin(), label_cache_.end(),
                                     [](const ComponentLabels& a, const ComponentLabels& b) {
                                         return a.last_used < b.last_used;
                                     });
        }
        set->amphibious = amphibious;
        set->naval = naval;
        set->draft = key_draft;
        set->labels.clear(); // built below
    }
    set->last_used = ++label_uses_;
    if (set->labels.empty() || set->grid_version != grid_.version()) build_labels(*set);
    return *set;
}

void Pathfinder::build_labels(ComponentLabels& set) const {
    static const std::string kLand = "Land";
    static const std::string kWater = "Water";
    const std::string& layer = set.naval ? kWater : kLand;
    const u32 w = grid_.grid_width();
    const u32 h = grid_.grid_height();
    const PathfindingGrid::MoveClass mover =
        PathfindingGrid::classify(layer, set.draft, set.amphibious);
    auto passable = [&](u32 x, u32 z) { return grid_.passable_at(z * w + x, mover); };

    set.labels.assign(static_cast<size_t>(w) * h, 0);
    std::vector<u32> stack;
    u32 next_label = 0;
    for (u32 z = 0; z < h; ++z) {
        for (u32 x = 0; x < w; ++x) {
            const u32 seed = z * w + x;
            if (set.labels[seed] != 0 || !passable(x, z)) continue;
            set.labels[seed] = ++next_label;
            stack.push_back(seed);
            while (!stack.empty()) {
                const u32 cur = stack.back();
                stack.pop_back();
                const u32 cx = cur % w;
                const u32 cz = cur / w;
                auto spread = [&](u32 nx, u32 nz) {
                    const u32 n = nz * w + nx;
                    if (set.labels[n] == 0 && passable(nx, nz)) {
                        set.labels[n] = next_label;
                        stack.push_back(n);
                    }
                };
                if (cx > 0) spread(cx - 1, cz);
                if (cx + 1 < w) spread(cx + 1, cz);
                if (cz > 0) spread(cx, cz - 1);
                if (cz + 1 < h) spread(cx, cz + 1);
            }
        }
    }
    set.grid_version = grid_.version();
}

Reachability Pathfinder::reachability(f32 start_x, f32 start_z,
                                      f32 goal_x, f32 goal_z,
                                      const std::string& layer,
                                      f32 draft, bool amphibious) const {
    Reachability r;
    r.best_x = start_x;
    r.best_z = start_z;

    u32 sx, sz, gx, gz;
    grid_.world_to_grid(start_x, start_z, sx, sz);
    grid_.world_to_grid(goal_x, goal_z, gx, gz);
    if (layer == "Air" || (sx == gx && sz == gz)) {
        r.reachable = true;
        r.best_x = goal_x;
        r.best_z = goal_z;
        return r;
    }

    const auto& set = labels_for(layer, draft, amphibious);
    const u32 w = grid_.grid_width();
    const u32 h = grid_.grid_height();

    // Components on the nearest ring around (cx, cz) that has any passable
    // cell: the cell's own component when it is passable.
    auto nearest_components = [&](u32 cx, u32 cz) {
        std::vector<u32> found;
        for (i32 radius = 0; radius <= cells_for(NEAREST_PASSABLE_METRES) && found.empty(); ++radius) {
            for_ring(static_cast<i32>(cx), static_cast<i32>(cz), radius, w, h,
                     [&](u32 x, u32 z) {
                         const u32 label = set.labels[z * w + x];
                         if (label != 0 &&
                             std::find(found.begin(), found.end(), label) == found.end())
                             found.push_back(label);
                     });
        }
        return found;
    };

    // A unit standing on an obstacle (inside a factory footprint) leaves by
    // the nearest passable cells, as A* expands from an impassable start.
    const std::vector<u32> from = nearest_components(sx, sz);
    if (from.empty()) return r; // enclosed: nothing is reachable
    auto is_from = [&](u32 label) {
        return label != 0 && std::find(from.begin(), from.end(), label) != from.end();
    };

    for (u32 label : nearest_components(gx, gz)) {
        if (is_from(label)) {
            r.reachable = true;
            r.best_x = goal_x;
            r.best_z = goal_z;
            return r;
        }
    }

    // Unreachable: the closest cell the unit can get to instead, if one is
    // near the goal; else the start.
    for (i32 radius = 1; radius <= cells_for(BEST_POINT_SEARCH_METRES); ++radius) {
        f32 best_d2 = FLT_MAX;
        for_ring(static_cast<i32>(gx), static_cast<i32>(gz), radius, w, h,
                 [&](u32 x, u32 z) {
                     if (!is_from(set.labels[z * w + x])) return;
                     f32 wx, wz;
                     grid_.grid_to_world(x, z, wx, wz);
                     const f32 d2 = (wx - goal_x) * (wx - goal_x) + (wz - goal_z) * (wz - goal_z);
                     if (d2 < best_d2) {
                         best_d2 = d2;
                         r.best_x = wx;
                         r.best_z = wz;
                     }
                 });
        if (best_d2 != FLT_MAX) break;
    }
    return r;
}

} // namespace osc::map
