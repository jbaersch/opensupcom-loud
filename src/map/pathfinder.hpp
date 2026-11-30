#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3

#include <string>
#include <utility>
#include <vector>

namespace osc::map {

class PathfindingGrid;

struct PathResult {
    bool found = false;
    bool throttled = false;  // true if request was deferred (budget exhausted)
    /// found, but the goal itself is unreachable: the path ends at the
    /// reachable cell closest to it (as FA units stop at the cliff edge).
    bool partial = false;
    std::vector<sim::Vector3> waypoints; // world-space positions
};

/// Answer to "can this unit get there at all?" (see Pathfinder::reachability).
struct Reachability {
    bool reachable = false;
    /// The goal when reachable; otherwise the reachable point closest to it,
    /// searched out to BEST_POINT_SEARCH_METRES from the goal, else
    /// the start (as retail's own graph fallback does).
    f32 best_x = 0;
    f32 best_z = 0;
};

class Pathfinder {
public:
    explicit Pathfinder(const PathfindingGrid& grid);

    /// Find a path from start to goal for the given movement layer.
    /// Returns smoothed waypoints in world coordinates.
    PathResult find_path(f32 start_x, f32 start_z, f32 goal_x, f32 goal_z, const std::string& layer,
                         f32 draft = 0, bool amphibious = false) const;

    /// Whether the segment crosses only passable cells and corners. A
    /// movement step can recheck its accepted route against new obstacles
    /// without spending an A* request.
    bool clear_segment(f32 start_x, f32 start_z, f32 goal_x, f32 goal_z, const std::string& layer,
                       f32 draft = 0, bool amphibious = false) const;

    bool can_pathfind() const { return requests_this_tick_ < MAX_REQUESTS_PER_TICK; }
    void increment_request_count() const { ++requests_this_tick_; }
    void reset_request_count() const { requests_this_tick_ = 0; }
    int requests_this_tick() const { return requests_this_tick_; }
    static constexpr int MAX_REQUESTS_PER_TICK = 8;
    /// Original expansion count for the last search result. Reusing a cached
    /// route retains that result's original effort; no cells are re-expanded.
    u32 last_nodes_explored() const { return last_nodes_explored_; }

    /// Can a unit on `layer` get from start to goal at all? Answered from
    /// connected-component labels of the passability grid (cached per
    /// passability class, rebuilt when obstacles change) rather than a path
    /// search, so it neither uses nor is refused by the per-tick path budget.
    /// Script queries (unit:CanPathTo) need that: an AI told "unreachable"
    /// because movement orders spent the budget calls for transports instead.
    /// A goal on an impassable cell counts as reached from the nearest ring of
    /// passable cells around it, as find_path() retargets such goals.
    Reachability reachability(f32 start_x, f32 start_z, f32 goal_x, f32 goal_z,
                              const std::string& layer, f32 draft = 0,
                              bool amphibious = false) const;
    bool reachable(f32 start_x, f32 start_z, f32 goal_x, f32 goal_z,
                   const std::string& layer, f32 draft = 0,
                   bool amphibious = false) const {
        return reachability(start_x, start_z, goal_x, goal_z, layer, draft,
                            amphibious).reachable;
    }

    /// How far (in metres) reachability() looks around an unreachable goal
    /// for the closest point the unit can reach. Bounded so a query across
    /// open water stays cheap.
    static constexpr f32 BEST_POINT_SEARCH_METRES = 128.0f;

private:
    /// Connected components of one passability class; 0 = impassable cell.
    /// Movement is 8-way without corner cutting, which connects exactly what
    /// 4-way movement does, so the labels use 4-connectivity.
    struct ComponentLabels {
        bool amphibious = false;
        bool naval = false;
        f32 draft = 0;
        u64 grid_version = 0;
        u64 last_used = 0;
        std::vector<u32> labels;
    };
    const ComponentLabels& labels_for(const std::string& layer, f32 draft,
                                      bool amphibious) const;
    void build_labels(ComponentLabels& set) const;

    mutable std::vector<ComponentLabels> label_cache_;
    mutable u64 label_uses_ = 0;
    /// Land, amphibious and one per naval draft bucket. Retail uses five
    /// drafts (0, 1.5, 2, 3.6, 5), so 7 sets are live at once; fewer slots
    /// would evict and relabel (a full flood fill) on every query.
    static constexpr size_t MAX_LABEL_SETS = 10;
    /// Draft keys are rounded up to this step so modded drafts share sets.
    /// Rounding up keeps the answer conservative: never "reachable" where
    /// the unit's own draft can't pass.
    static constexpr f32 DRAFT_KEY_STEP = 0.5f;

    struct GridPath {
        std::vector<std::pair<u32, u32>> cells; ///< start -> end, inclusive
        bool reached_goal = false;
    };

    /// Exact raw-search inputs for one immutable grid version. Precise world
    /// endpoints and path smoothing remain outside this derived cache.
    struct CachedPathKey {
        u32 sx, sz, gx, gz;
        u8 mover_kind;
        u32 draft_bits; ///< exact effective Water draft; zero for other classes
        bool closed_in;
        bool operator==(const CachedPathKey&) const = default;
    };
    struct CachedGridPath {
        CachedPathKey key;
        GridPath path;
        u32 nodes_explored;
    };
    static constexpr size_t MAX_CACHED_PATHS = 128;
    /// A route this long is cached, in cells of the reference size: the limit
    /// is a length on the ground, whatever the grid's cell.
    static constexpr size_t MAX_CACHED_PATH_CELLS = 4096;
    /// Pure derived results, local to this Pathfinder and never serialized.
    /// Least -> most recently used; at most 4 MiB of coordinate payload on 2 m cells.
    mutable std::vector<CachedGridPath> path_cache_;
    mutable u64 cached_grid_version_ = 0;

    /// Raw A* on the grid. If the goal is unreachable (or the search limit
    /// is hit) the path leads to the explored cell closest to the goal
    /// instead; empty only when no cell other than the start is reachable.
    /// From a start cell inside a structure's footprint, or when `closed_in`,
    /// it may cross the obstacle cells joined to the start, at a cost, to
    /// get out.
    GridPath astar(u32 sx, u32 sz, u32 gx, u32 gz, const std::string& layer, f32 draft = 0,
                   bool amphibious = false, bool closed_in = false) const;

    /// Smooth path by removing redundant waypoints via line-of-sight.
    std::vector<std::pair<u32, u32>> smooth_path(
        const std::vector<std::pair<u32, u32>>& path,
        const std::string& layer, f32 draft = 0, bool amphibious = false) const;

    /// Complete cell traversal on the passability grid; diagonal corner
    /// crossings require both side cells, as A* does.
    bool has_line_of_sight(u32 x0, u32 z0, u32 x1, u32 z1,
                           const std::string& layer,
                           f32 draft = 0, bool amphibious = false) const;

    const PathfindingGrid& grid_;

    // The search limits below were tuned on 2 m cells; they are areas and
    // lengths on the ground, so a finer grid scales them (cells_for,
    // node_budget, cached_path_cells).
    static constexpr f32 REFERENCE_CELL = 2.0f;
    static constexpr u32 MAX_NODES_EXPLORED = 50000;
    i32 cells_for(f32 metres) const;
    u32 node_budget() const;
    size_t cached_path_cells() const;
    mutable int requests_this_tick_ = 0;
    mutable u32 last_nodes_explored_ = 0;

    // Reusable buffers for A*. A cell's cost and parent hold for this search
    // only where its seen stamp is the search's; it is closed where its
    // closed stamp is. So a search starts without clearing the grid-sized
    // buffers (which had cost more than the search itself on long paths).
    mutable std::vector<f32> g_cost_buf_;
    mutable std::vector<u32> parent_buf_;
    mutable std::vector<u32> seen_stamp_;
    mutable std::vector<u32> closed_stamp_;
    mutable u32 stamp_ = 0;
    mutable std::vector<u8> escape_buf_; ///< the footprint a start is inside
};

} // namespace osc::map
