#include "sim/formation.hpp"

#include "core/dmath.hpp"
#include "core/test_status.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/army_brain.hpp"
#include "sim/path_clusters.hpp"
#include "sim/path_finder.hpp"
#include "sim/path_tables.hpp"
#include "sim/path_walk.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>
#include <utility>

namespace osc::sim {

namespace {

struct Slot {
    f32 x = 0, z = 0; ///< in the world
    int category = 0; ///< index of its category in the result table
};

path::Cell center_cell(const Vector3& at) {
    return {static_cast<i32>(std::floor(at.x)), static_cast<i32>(std::floor(at.z))};
}

struct TravelFootprint {
    blueprints::Footprint footprint;
    bool water;
    OccupancyRect bounds;
};

bool in_travel_bounds(const OccupancyRect& bounds, const OccupancyRect& occupied) {
    return bounds.x0 <= occupied.x0 && occupied.x1 <= bounds.x1 &&
           bounds.z0 <= occupied.z0 && occupied.z1 <= bounds.z1;
}

bool in_no_rush(SimState& sim, i32 army, const Vector3& at) {
    if (!sim.no_rush_active()) return true;
    const auto* brain = sim.get_army(army);
    if (!brain) return false;
    const Vector3 start = brain->start_position();
    const f32 dx = at.x - start.x, dz = at.z - start.z;
    return dx * dx + dz * dz <= sim.no_rush_radius() * sim.no_rush_radius();
}

// Leave portal shortcuts disabled. Every step must satisfy every member's
// footprint, while a cluster portal belongs to just one footprint class.
class FormationTraveler final : public path::Traveler {
public:
    FormationTraveler(SimState& sim, const std::vector<Unit*>& members,
                      path::Cell goal, i32 pathcap)
        : sim_(sim), goal_(goal), pathcap_(pathcap), army_(members.front()->army()) {
        for (const Unit* member : members) {
            const i32 index = member->footprint_class();
            if (class_ < 0 && index >= 0 &&
                static_cast<size_t>(index) < sim.path_tables()->size()) class_ = index;
            const TravelFootprint profile{member->footprint(), member->layer() == "Water",
                                          sim.move_bounds(member->army())};
            const auto already = std::find_if(profiles_.begin(), profiles_.end(), [&](const auto& p) {
                return p.footprint == profile.footprint && p.water == profile.water &&
                       p.bounds.x0 == profile.bounds.x0 && p.bounds.z0 == profile.bounds.z0 &&
                       p.bounds.x1 == profile.bounds.x1 && p.bounds.z1 == profile.bounds.z1;
            });
            if (already == profiles_.end()) profiles_.push_back(profile);
        }
    }

    i32 footprint_class() const override { return class_; }
    path::Cell anchor() const override { return anchor_; }
    void set_anchor(path::Cell cell) { anchor_ = cell; }
    i32 pathcap() const override { return pathcap_; }
    f32 heuristic(path::Cell cell) const override {
        return path::octile_distance(std::abs(cell.x - goal_.x), std::abs(cell.z - goal_.z));
    }
    bool is_goal(path::Cell cell) const override { return cell == goal_; }
    bool should_search_rect(const OccupancyRect&) const override { return true; }
    bool in_bounds(path::Cell, path::Cell, f32&) const override { return true; }
    bool can_traverse(path::Cell cell) const override {
        const Vector3 at{cell.x + 0.5f, 0, cell.z + 0.5f};
        if (!in_no_rush(sim_, army_, at)) return false;
        for (const auto& profile : profiles_) {
            const auto at_rect = footprint_rect(profile.footprint, at.x, at.z);
            if (!in_travel_bounds(profile.bounds, at_rect)) return false;
            u8 caps = map_caps(profile.footprint, *sim_.terrain(), at_rect.x0, at_rect.z0);
            if (profile.water) caps &= ~blueprints::occupancy::kSub;
            if (!footprint_fits(profile.footprint, *sim_.terrain(), sim_.occupancy(),
                                at_rect.x0, at_rect.z0, caps)) return false;
        }
        return true;
    }
    void on_path(bool, std::vector<path::Cell> cells) override {
        route = std::move(cells);
    }

    std::vector<path::Cell> route;

private:
    SimState& sim_;
    path::Cell anchor_;
    path::Cell goal_;
    i32 pathcap_;
    i32 army_;
    i32 class_ = -1;
    std::vector<TravelFootprint> profiles_;
};

struct LayoutAxes {
    f32 fx, fz, scale;

    Vector3 point(const map::Terrain* terrain, const Vector3& center, f32 across, f32 along) const {
        const f32 x = center.x + (-fz * across + fx * along) * scale;
        const f32 z = center.z + (fx * across + fz * along) * scale;
        return {x, terrain ? terrain->get_surface_height(x, z) : center.y, z};
    }
};

LayoutAxes layout_axes(const std::vector<FormationMember>& units, const Vector3& target,
                       std::optional<f32> facing) {
    f32 cx = 0, cz = 0, widest = 1;
    for (const auto& unit : units) {
        cx += unit.position.x;
        cz += unit.position.z;
        widest = std::max(widest, unit.size);
    }
    const f32 count = static_cast<f32>(units.size());
    const f32 dx = target.x - cx / count, dz = target.z - cz / count;
    const f32 heading = facing.value_or(dx * dx + dz * dz > 1e-4f ? dmath::atan2(dx, dz) : 0);
    return {dmath::sin(heading), dmath::cos(heading), widest + 2};
}

// A direct-fire unit under this share of its group's toughest stands in the middle row.
constexpr f32 kLightDurabilityShare = 0.5f;

std::vector<FormationSlot> plan_role_slots(const std::vector<FormationMember>& units,
                                          const map::Terrain* terrain, std::string_view name,
                                          const Vector3& target, std::optional<f32> facing) {
    const LayoutAxes axes = layout_axes(units, target, facing);
    auto ordered = units;
    // Direct-fire units under half the group's toughest stand behind the heavy
    // ones; a group of one kind, or of similar builds, keeps a single front row.
    f32 toughest = 0;
    for (const auto& unit : ordered) {
        if (unit.role == FormationMember::Role::Front) toughest = std::max(toughest, unit.durability);
    }
    for (auto& unit : ordered) {
        if (unit.role == FormationMember::Role::Front && unit.durability < kLightDurabilityShare * toughest)
            unit.role = FormationMember::Role::Mid;
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return std::tuple(a.role, a.weapon_range, -a.durability, a.id) <
               std::tuple(b.role, b.weapon_range, -b.durability, b.id);
    });
    const size_t width = name == kRoleColumn ? 1
                         : name == kRoleBox ? static_cast<size_t>(std::ceil(std::sqrt(units.size())))
                                           : units.size();
    std::vector<std::pair<size_t, size_t>> rows;
    for (size_t first = 0; first < ordered.size();) {
        size_t end = first + 1;
        while (end < ordered.size() && end - first < width && ordered[end].role == ordered[first].role)
            ++end;
        rows.emplace_back(first, end);
        first = end;
    }
    std::vector<FormationSlot> out;
    out.reserve(units.size());
    for (size_t row = 0; row < rows.size(); ++row) {
        const auto [first, end] = rows[row];
        const f32 along = 0.5f * static_cast<f32>(rows.size() - 1) - static_cast<f32>(row);
        const f32 middle = 0.5f * static_cast<f32>(end - first - 1);
        // Seats across the row go in the order the units already stand
        // across it (the layout's across axis), so a unit never has to
        // cross its neighbours to reach its seat.
        std::sort(ordered.begin() + static_cast<std::ptrdiff_t>(first),
                  ordered.begin() + static_cast<std::ptrdiff_t>(end),
                  [&](const auto& a, const auto& b) {
                      const f32 la = -axes.fz * a.position.x + axes.fx * a.position.z;
                      const f32 lb = -axes.fz * b.position.x + axes.fx * b.position.z;
                      return la != lb ? la < lb : a.id < b.id;
                  });
        for (size_t i = first; i < end; ++i) {
            const f32 across = static_cast<f32>(i - first) - middle;
            out.push_back({ordered[i].id, axes.point(terrain, target, across, along)});
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.unit_id < b.unit_id; });
    return out;
}

/// Push /lua/formations.lua's module, or nothing (false).
bool push_formations_module(lua_State* L) {
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    lua_pushstring(L, "/lua/formations.lua");
    if (lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    return true;
}

/// Push /lua/formations.lua's function `name`, or nothing (false). Read raw:
/// the module's metatable errors on a name it lacks, and retail's AI asks for
/// formations it has none of ('NoFormation'), which Moho takes as none. The
/// sim reads it outside any protected call, where an error ends the process.
bool push_formation_function(lua_State* L, const std::string& name) {
    const int top = lua_gettop(L);
    if (!push_formations_module(L)) {
        return false;
    }
    lua_pushstring(L, name.c_str());
    lua_rawget(L, -2);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    lua_remove(L, -2); // the module
    return true;
}

} // namespace

bool is_role_formation(std::string_view name) {
    return name == kRoleLine || name == kRoleBox || name == kRoleColumn;
}

bool formation_segment_clear(SimState& sim, const Unit& unit, const Vector3& from,
                             const Vector3& to) {
    const map::Terrain* terrain = sim.terrain();
    if (!terrain || !in_no_rush(sim, unit.army(), to)) return false;
    const auto bounds = sim.move_bounds(unit.army());
    const auto& fp = unit.footprint();
    const auto first = footprint_rect(fp, from.x, from.z);
    const auto last = footprint_rect(fp, to.x, to.z);
    if (!in_travel_bounds(bounds, first) || !in_travel_bounds(bounds, last)) return false;
    const path::Cell start{first.x0, first.z0};
    const path::Cell finish{last.x0, last.z0};
    const bool water = unit.layer() == "Water";
    if (start == finish) {
        return path::cell_step_clear(fp, water, *terrain, sim.occupancy(), start, finish);
    }
    return path::world_step_clear(fp, water, *terrain, sim.occupancy(),
                                  from.x, from.z, to.x, to.z);
}

namespace {

struct FormationRoutePlan {
    std::vector<Vector3> points;
    bool partial = false;
};

FormationRoutePlan plan_formation_route(SimState& sim, const std::vector<Unit*>& members,
                                        const Vector3& origin, const Vector3& destination) {
    const auto* terrain = sim.terrain();
    auto* tables = sim.path_tables();
    if (members.empty() || !terrain) return {};
    if (std::all_of(members.begin(), members.end(), [&](const Unit* unit) {
            return formation_segment_clear(sim, *unit, origin, destination);
        })) {
        return {{origin, destination}};
    }
    if (!tables || tables->size() == 0) return {};

    const i32 pathcap = path::default_pathcap(std::max(terrain->map_width(), terrain->map_height()));
    FormationTraveler traveler(sim, members, center_cell(destination), pathcap);
    auto start = center_cell(origin);
    if (!traveler.can_traverse(start)) {
        const auto candidate = std::find_if(members.begin(), members.end(), [&](const Unit* unit) {
            return traveler.can_traverse(center_cell(unit->position()));
        });
        if (candidate == members.end()) return {};
        start = center_cell((*candidate)->position());
    }
    traveler.set_anchor(start);
    path::PathSearch search;
    search.begin(traveler);
    i32 budget = pathcap + 2;
    const auto result = search.run(*tables, budget);
    search.finish(result == path::PathSearch::Step::GoalReached);
    FormationRoutePlan plan;
    plan.partial = result == path::PathSearch::Step::BudgetExhausted ||
                   result == path::PathSearch::Step::PathCapExceeded;
    plan.points.reserve(traveler.route.size());
    for (size_t i = 0; i < traveler.route.size(); ++i) {
        const auto cell = traveler.route[i];
        if (i > 0 && i + 1 < traveler.route.size()) {
            const auto prev = traveler.route[i - 1], next = traveler.route[i + 1];
            if (cell.x - prev.x == next.x - cell.x && cell.z - prev.z == next.z - cell.z)
                continue;
        }
        const f32 x = cell.x + 0.5f, z = cell.z + 0.5f;
        plan.points.push_back({x, terrain->get_surface_height(x, z), z});
    }
    return plan;
}

constexpr f32 kMarchArrivalTolerance = 0.6f;
// A member that gains no metre in this long no longer holds the march back.
/// One member in this many (the slowest) never holds a march.
constexpr size_t kStragglerShare = 5;
constexpr u32 kMarchStallTicks = static_cast<u32>(5.0 / SimState::SECONDS_PER_TICK);
constexpr u32 kContactLogInterval = static_cast<u32>(3 / SimState::SECONDS_PER_TICK);

bool role_move(const UnitCommand& order) {
    return order.formed && is_role_formation(order.formation) &&
           (order.type == CommandType::Move || order.type == CommandType::AggressiveMove);
}

bool same_contact_layer(const Unit& a, const Unit& b) {
    return (a.layer() == "Sub") == (b.layer() == "Sub");
}

bool blocks_contact(const Unit& mover, const Unit& other) {
    return &other != &mover && !other.destroyed() && !other.is_dying() &&
           !other.is_air_unit() && other.max_speed() > 0 && !other.is_being_built() &&
           other.transport_id() == 0 && other.parent_entity_id() == 0 &&
           same_contact_layer(mover, other) && other.separation_radius() > 0;
}

FormationMarchKey march_id(const Unit& member, const UnitCommand& order) {
    const u64 army = static_cast<u32>(member.army());
    const u64 water = member.is_naval() ? 1 : 0;
    const u64 key = army << 33 | water << 32 | order.command_id;
    return {key, order.formation_center.x, order.formation_center.z};
}

f32 flat_distance(const Vector3& a, const Vector3& b) {
    const f32 dx = b.x - a.x, dz = b.z - a.z;
    return std::sqrt(dx * dx + dz * dz);
}

bool march_member_stalled(MarchStall& stall, const Vector3& at, u32 tick) {
    if (stall.since == 0 || flat_distance(at, stall.at) > 1.0f) {
        stall.at = at;
        stall.since = tick;
    }
    return tick - stall.since >= kMarchStallTicks;
}

class MarchRoute {
public:
    explicit MarchRoute(const std::vector<Vector3>& points) : points_(points) {
        distances_.push_back(0);
        for (size_t i = 1; i < points.size(); ++i)
            distances_.push_back(distances_.back() + flat_distance(points[i - 1], points[i]));
    }

    f32 length() const { return distances_.back(); }

    f32 corner_after(f32 distance) const {
        const size_t first = segment_at(distance);
        const f32 dx = points_[first + 1].x - points_[first].x;
        const f32 dz = points_[first + 1].z - points_[first].z;
        for (size_t next = first + 1; next + 1 < points_.size(); ++next) {
            const f32 nx = points_[next + 1].x - points_[next].x;
            const f32 nz = points_[next + 1].z - points_[next].z;
            if (dx * nz != dz * nx || dx * nx + dz * nz <= 0) return distances_[next];
        }
        return length();
    }

    bool turns_between(f32 start, f32 end) const {
        const f32 corner = corner_after(start);
        return corner < length() && corner <= end;
    }

    Vector3 slot(f32 distance, f32 across) const {
        const size_t i = segment_at(distance);
        const Vector3 start = points_[i];
        const Vector3 end = points_[i + 1];
        const f32 length = distances_[i + 1] - distances_[i];
        const f32 fx = length > 0 ? (end.x - start.x) / length : 0;
        const f32 fz = length > 0 ? (end.z - start.z) / length : 1;
        const f32 step = distance - distances_[i];
        return {start.x + fx * step - fz * across, start.y,
                start.z + fz * step + fx * across};
    }

    // Look only around the seat's expected segment, since at a switchback
    // another leg can be closer than the leg the unit is actually on.
    std::optional<f32> progress(const Vector3& position, f32 expected, f32 allowance) const {
        const size_t at = segment_at(expected);
        const size_t first = at > 0 ? at - 1 : at;
        const size_t last = std::min(at + 1, points_.size() - 2);
        f32 best_error = allowance;
        std::optional<f32> best;
        for (size_t i = first; i <= last; ++i) {
            const f32 length = distances_[i + 1] - distances_[i];
            if (length <= 0) continue;
            const Vector3& a = points_[i];
            const Vector3& b = points_[i + 1];
            const f32 fx = (b.x - a.x) / length, fz = (b.z - a.z) / length;
            const f32 projection = (position.x - a.x) * fx + (position.z - a.z) * fz;
            const f32 step = std::clamp(projection, i == 0 ? std::min(0.0f, expected) : 0,
                                        i == points_.size() - 2
                                            ? std::max(length, expected - distances_[i]) : length);
            const f32 error = flat_distance(position, {a.x + fx * step, 0, a.z + fz * step});
            if (error < best_error) {
                best_error = error;
                best = distances_[i] + step;
            }
        }
        return best;
    }

private:
    size_t segment_at(f32 distance) const {
        const auto end = std::upper_bound(distances_.begin() + 1, distances_.end(), distance);
        return std::min(static_cast<size_t>(end - distances_.begin() - 1), points_.size() - 2);
    }

    const std::vector<Vector3>& points_;
    std::vector<f32> distances_;
};

struct MarchSeat {
    Unit* unit;
    f32 across;
    f32 along;
};

std::vector<MarchSeat> march_seats(const std::vector<Unit*>& members) {
    std::vector<MarchSeat> seats;
    for (Unit* unit : members) {
        const auto& order = unit->command_queue().front();
        const f32 fx = dmath::sin(order.facing), fz = dmath::cos(order.facing);
        const auto& offset = order.slot_offset;
        seats.push_back({unit, -fz * offset.x + fx * offset.z, fx * offset.x + fz * offset.z});
    }
    return seats;
}

void column_seats(std::vector<MarchSeat>& seats, f32 spacing) {
    std::sort(seats.begin(), seats.end(), [](const auto& a, const auto& b) {
        if (a.along != b.along) return a.along > b.along;
        return a.unit->entity_id() < b.unit->entity_id();
    });
    const f32 middle = 0.5f * static_cast<f32>(seats.size() - 1);
    for (size_t i = 0; i < seats.size(); ++i) {
        seats[i].across = 0;
        seats[i].along = (middle - static_cast<f32>(i)) * spacing;
    }
}

} // namespace

void SimState::replan_formation_route(const Unit& member) {
    const auto& orders = member.command_queue();
    if (orders.empty() || !role_move(orders.front())) return;
    const auto march = role_marches_.find(march_id(member, orders.front()));
    if (march == role_marches_.end() || march->second.replan) return;
    march->second.replan = true;
    if (tick_count_ >= march->second.retry_tick) {
        spdlog::debug("Formation route tick={} order={} unit={}: slot approach blocked",
                      tick_count_, orders.front().command_id, member.entity_id());
    }
}

void SimState::update_formation_threats() {
    role_threats_.clear();
    if (!role_formations_enabled_ || !combat_reactions_enabled_) return;
    entity_registry_.for_each_unit([&](Entity& entity) {
        const auto& unit = static_cast<const Unit&>(entity);
        const auto& q = unit.command_queue();
        if (unit.destroyed() || unit.is_dying() || q.empty() || !role_move(q.front())) return;
        if (const u32 attacker = unit.formation_threat(); attacker != 0) {
            role_threats_[march_id(unit, q.front())].insert(attacker);
        }
    });
}

u32 SimState::formation_threat_for(const Unit& unit, const Weapon& weapon) const {
    const auto& q = unit.command_queue();
    if (role_threats_.empty() || q.empty() || !role_move(q.front()) ||
        !unit.accepts_formation_fire() || !weapon.is_standoff_weapon()) return 0;
    const auto group = role_threats_.find(march_id(unit, q.front()));
    if (group == role_threats_.end()) return 0;
    for (const u32 id : group->second) {
        const Entity* attacker = entity_registry_.find(id);
        if (attacker && (recon_of(*attacker, static_cast<u32>(unit.army())) &
                         (kReconLOS | kReconOmni)) &&
            weapon.in_firing_range(unit, *attacker) && weapon.can_target(unit, *attacker, this)) {
            return id;
        }
    }
    return 0;
}

f32 SimState::threat_turn(const std::vector<Unit*>& members, const Vector3& end) const {
    f32 reach = 0;
    for (const Unit* member : members) {
        const auto& order = member->command_queue().front();
        // A heading the player dragged is kept.
        if (order.has_facing) return 0;
        reach = std::max(reach, formation_member(*member, member->position()).weapon_range);
    }
    const Unit& lead = *members.front();
    const Unit* nearest = nullptr;
    f32 nearest_distance = reach;
    entity_registry_.visit_units_in_radius(end.x, end.z, reach, [&](const Entity& entity) {
        const auto& other = static_cast<const Unit&>(entity);
        if (other.destroyed() || other.is_dying() || other.is_air_unit() ||
            other.is_being_built() || other.parent_entity_id() != 0 ||
            !is_enemy(lead.army(), other.army()) ||
            !(recon_of(other, static_cast<u32>(lead.army())) & (kReconLOS | kReconOmni)) ||
            std::none_of(other.weapons().begin(), other.weapons().end(),
                         [](const auto& weapon) { return weapon->enabled; })) return;
        const f32 distance = flat_distance(end, other.position());
        if (!nearest || distance < nearest_distance ||
            (distance == nearest_distance && other.entity_id() < nearest->entity_id())) {
            nearest = &other;
            nearest_distance = distance;
        }
    });
    if (!nearest) return 0;
    const Vector3 at = nearest->position();
    const f32 heading = members.front()->command_queue().front().facing;
    const f32 bearing = dmath::atan2(at.x - end.x, at.z - end.z);
    return std::remainder(bearing - heading, 6.283185307179586f);
}

void SimState::update_formation_marches() {
    role_drives_.clear();
    formation_sweep_reach_ = 0;
    if (!role_formations_enabled_) {
        role_marches_.clear();
        return;
    }
    std::map<FormationMarchKey, std::vector<Unit*>> active;
    std::set<FormationMarchKey> queued;
    entity_registry_.for_each_unit([&](Entity& entity) {
        auto& unit = static_cast<Unit&>(entity);
        if (unit.destroyed() || unit.is_dying() || unit.is_being_built() || !unit.is_mobile() ||
            unit.is_air_unit() || unit.parent_entity_id() != 0) return;
        const f32 motion = std::max(std::abs(unit.ground_speed()), unit.effective_speed());
        formation_sweep_reach_ = std::max(formation_sweep_reach_, unit.separation_radius() +
                                           motion * static_cast<f32>(SECONDS_PER_TICK));
        const auto& orders = unit.command_queue();
        for (const auto& order : orders) {
            if (!role_move(order)) continue;
            const auto id = march_id(unit, order);
            if (&order == &orders.front()) active[id].push_back(&unit);
            else queued.insert(id);
        }
    });
    std::erase_if(role_marches_, [&](const auto& entry) {
        return !active.contains(entry.first) && !queued.contains(entry.first);
    });
    bool searched = false;
    for (const auto& [id, members] : active) {
        const bool waiting_for_members = queued.contains(id);
        const Vector3 destination = members.front()->command_queue().front().formation_center;
        if (members.size() < 2 && !waiting_for_members) {
            role_marches_.erase(id);
            continue;
        }
        for (const Unit* member : members) {
            role_drives_.try_emplace(member->entity_id()).first->second.command =
                member->command_queue().front().command_id;
        }
        if (waiting_for_members) continue;

        auto& march = role_marches_[id];
        if (army_has_player(members.front()->army())) {
            // The player's preview shows the ordered slots. Keep the orders
            // active until the other units arrive or give up on a blocked slot.
            bool all_arrived = true;
            for (const Unit* member : members) {
                const auto& order = member->command_queue().front();
                const u32 unit = member->entity_id();
                auto& drive = role_drives_.at(unit);
                drive.target = order.target_pos;
                drive.pace = order.speed_cap;
                drive.direct_to_slot = true;
                const auto at = member->position();
                const bool yielding = member->formation_yield_for() != 0;
                drive.waiting = flat_distance(at, drive.target) <= kMarchArrivalTolerance;
                if (drive.waiting || yielding || member->deliberately_holding_route() ||
                    member->taking_cover()) {
                    march.member_stall.erase(unit);
                } else {
                    drive.unreachable = march_member_stalled(march.member_stall[unit], at, tick_count_);
                }
                all_arrived &= drive.waiting && !yielding;
            }
            if (all_arrived) {
                for (const Unit* member : members)
                    role_drives_.at(member->entity_id()).arrived = true;
            }
            continue;
        }

        Vector3 origin{};
        f32 pace = std::numeric_limits<f32>::infinity();
        f32 widest = 1;
        for (const Unit* member : members) {
            const Vector3 at = member->position();
            origin.x += at.x;
            origin.z += at.z;
            pace = std::min(pace, member->effective_speed());
            widest = std::max(widest, std::max(member->footprint_size_x(), member->footprint_size_z()));
        }
        if (pace <= 0) continue;
        origin.x /= static_cast<f32>(members.size());
        origin.z /= static_cast<f32>(members.size());
        if (terrain_) origin.y = terrain_->get_surface_height(origin.x, origin.z);
        if (march.replan) {
            march.route.clear();
            march.member_progress.clear();
            march.member_stall.clear();
            march.progress = 0;
            march.column = false;
            march.replan = false;
        }
        if (march.route.empty()) {
            if (searched || tick_count_ < march.retry_tick) continue;
            searched = true;
            auto plan = plan_formation_route(*this, members, origin, destination);
            march.route = std::move(plan.points);
            march.partial = plan.partial;
            march.retry_tick = tick_count_ + static_cast<u32>(1 / SECONDS_PER_TICK);
            spdlog::debug("Formation route tick={} order={} units={} from=({:.1f},{:.1f}) "
                          "to=({:.1f},{:.1f}) waypoints={} partial={}",
                          tick_count_, members.front()->command_queue().front().command_id,
                          members.size(), origin.x, origin.z, destination.x, destination.z,
                          march.route.size(), march.partial);
            if (march.route.empty()) {
                for (const Unit* member : members)
                    role_drives_.at(member->entity_id()).unreachable = true;
                continue;
            }
            if (march.route.size() == 1) march.route.push_back(march.route.back());
        }

        MarchRoute route(march.route);
        const f32 spacing = widest + 2;
        const f32 next_center = std::min(route.corner_after(march.progress), march.progress + spacing);
        const bool center_clear = std::all_of(members.begin(), members.end(), [&](const Unit* member) {
            return formation_segment_clear(*this, *member, route.slot(march.progress, 0),
                                           route.slot(next_center, 0));
        });
        if (!center_clear) {
            // A new static obstacle on the common route invalidates it for
            // everyone. The next search starts from the group's live position.
            spdlog::debug("Formation route tick={} order={}: shared route now blocked",
                          tick_count_, members.front()->command_queue().front().command_id);
            march.route.clear();
            march.member_progress.clear();
            march.member_stall.clear();
            march.progress = 0;
            march.column = false;
            continue;
        }
        auto seats = march_seats(members);
        f32 depth = 0;
        for (const auto& seat : seats) depth = std::max(depth, std::abs(seat.along));
        const f32 column_depth = 0.5f * static_cast<f32>(seats.size() - 1) * spacing;
        depth = std::max(depth, column_depth);
        const bool turning = route.turns_between(march.progress - depth - spacing,
                                                 march.progress + depth + spacing);
        const auto width_clear = [&](const auto& seat) {
            const auto start = route.slot(march.progress + seat.along, seat.across);
            const auto end = route.slot(std::min(route.length(), march.progress + spacing)
                                            + seat.along, seat.across);
            if (!formation_segment_clear(*this, *seat.unit, start, end)) return false;
            if (!march.column) return true;
            const auto at = seat.unit->position();
            // Keep the whole column together through a constriction. A
            // member near its exit may have a clear diagonal to the far
            // preview slot while the lateral step at its own pose is blocked.
            const f32 behind = std::max(0.0f, march.progress - depth - spacing);
            const auto exit = route.slot(behind + seat.along, seat.across);
            return formation_segment_clear(*this, *seat.unit, exit, start) &&
                   formation_segment_clear(*this, *seat.unit, at, start);
        };
        const bool column_required = members.front()->command_queue().front().formation == kRoleColumn;
        const bool was_column = march.column;
        march.column = column_required || turning || !std::all_of(seats.begin(), seats.end(), width_clear);
        if (march.column != was_column) {
            spdlog::debug("Formation shape tick={} order={} progress={:.1f} column={} "
                          "requested_column={} turning={}",
                          tick_count_, members.front()->command_queue().front().command_id,
                          march.progress, march.column, column_required, turning);
        }
        if (march.column) column_seats(seats, spacing);

        f32 slowest = route.length();
        f32 slowest_seated = route.length(); // the same, over the members on the route
        u32 slowest_unit = 0;
        bool paced = false; // some member set `slowest`
        std::set<u32> assembling;
        std::vector<std::pair<f32, u32>> lags; // seated members: how far behind their seat, id
        for (const auto& seat : seats) {
            auto [tracked, fresh] = march.member_progress.try_emplace(seat.unit->entity_id(), 0);
            if (fresh) tracked->second = march.progress + seat.along;
            const auto at = seat.unit->position();
            const auto observed = seat.unit->taking_cover() ? std::nullopt
                : route.progress(at, tracked->second, spacing + std::abs(seat.across));
            if (!observed) {
                assembling.insert(seat.unit->entity_id());
                if (march.progress - spacing < slowest) slowest_unit = seat.unit->entity_id();
                slowest = std::min(slowest, march.progress - spacing);
                paced = true;
                continue;
            }
            f32 progress = *observed;
            const f32 corner = route.corner_after(std::min(progress, tracked->second));
            if (corner < route.length() &&
                flat_distance(at, route.slot(corner, seat.across)) <= kMarchArrivalTolerance) {
                const auto outgoing = route.slot(std::min(corner + kMarchArrivalTolerance,
                                                          route.corner_after(corner)),
                                                 seat.across);
                if (formation_segment_clear(*this, *seat.unit, at, outgoing)) {
                    progress = std::max(progress, corner);
                }
            }
            tracked->second = progress;
            const bool stalled =
                march_member_stalled(march.member_stall[seat.unit->entity_id()], at, tick_count_);
            // The member that pins the march sits exactly `spacing` behind its
            // head, so "behind" includes that edge (a half metre of slack).
            if (stalled && progress - seat.along <= march.progress - spacing + 0.5f) {
                // Boxed in behind its seat: it catches up on its own.
                assembling.insert(seat.unit->entity_id());
                continue;
            }
            lags.emplace_back(progress - seat.along, seat.unit->entity_id());
            if (progress - seat.along < slowest) slowest_unit = seat.unit->entity_id();
            slowest = std::min(slowest, progress - seat.along);
            slowest_seated = std::min(slowest_seated, progress - seat.along);
            paced = true;
        }
        // Members still off the route (boxed in at the start, or behind a
        // blocked neighbour) must not hold the rest at the start line for
        // good: once most of the group is on the route it marches, and they
        // catch up at their own speed.
        // The quorum counts only those off the route or boxed in. On top of
        // them, the slowest fifth of the members on the route trail when they
        // are clearly behind the median: in a dense start they jam one
        // another, and holding the march for the worst of them keeps everyone
        // standing. A group under five keeps every member.
        const bool quorum = assembling.size() * 2 <= seats.size();
        std::sort(lags.begin(), lags.end());
        size_t stragglers = 0;
        if (quorum && lags.size() >= kStragglerShare) {
            const f32 median = lags[lags.size() / 2].first;
            const size_t most = lags.size() / kStragglerShare;
            while (stragglers < most && lags[stragglers].first < median - 0.5f * spacing) ++stragglers;
            for (size_t i = 0; i < stragglers; ++i) assembling.insert(lags[i].second);
            if (stragglers) {
                slowest_seated = lags[stragglers].first;
                slowest_unit = lags[stragglers].second;
            }
        }
        const bool underway = quorum && !assembling.empty();
        if (underway) slowest = slowest_seated;
        if ((tick_count_ + members.front()->command_queue().front().command_id) % 50 == 0) {
            spdlog::debug("Formation pace tick={} order={} progress={:.1f} of {:.1f} slowest_unit={} "
                          "slowest={:.1f} assembling={} stragglers={} members={}",
                          tick_count_, members.front()->command_queue().front().command_id,
                          march.progress, route.length(), slowest_unit, slowest, assembling.size(),
                          stragglers, members.size());
        }
        const bool holding = std::any_of(members.begin(), members.end(), [](const Unit* member) {
            return member->deliberately_holding_route() || member->taking_cover();
        });
        // With every member boxed in nobody paces the march: it stands.
        const f32 limit = holding || !paced ? march.progress
                                  : std::clamp(slowest + spacing, march.progress, route.length());
        march.progress = std::min(limit, march.progress + pace * static_cast<f32>(SECONDS_PER_TICK));
        const f32 lead = std::min(limit, march.progress + spacing);
        const bool finishing = march.progress >= route.length();
        const Vector3 end = route.slot(route.length(), 0);
        const auto final_target = [&](const Unit& unit, f32 turn) {
            const auto& order = unit.command_queue().front();
            auto at = order.target_pos;
            if (turn != 0) {
                // The same seat, its offset from the anchor turned toward the threat.
                const f32 s = dmath::sin(turn), c = dmath::cos(turn);
                const f32 x = order.slot_offset.x, z = order.slot_offset.z;
                at.x = order.formation_center.x + x * c + z * s;
                at.z = order.formation_center.z + z * c - x * s;
                at = clamp_to_playable(at, unit.army());
                if (no_rush_active()) at = clamp_to_no_rush(unit, at);
            }
            at.x += end.x - destination.x;
            at.z += end.z - destination.z;
            return at;
        };
        std::vector<Vector3> final_slots;
        const auto add_slot = [&](const MarchSeat& seat, const Vector3& from, const Vector3& at) {
            if (!formation_segment_clear(*this, *seat.unit, from, at)) return false;
            for (size_t i = 0; i < final_slots.size(); ++i) {
                const auto* other = seats[i].unit;
                if (same_contact_layer(*seat.unit, *other) &&
                    flat_distance(at, final_slots[i]) <
                        seat.unit->separation_radius() + other->separation_radius()) return false;
            }
            if (formation_position_occupied(*seat.unit, at, members)) return false;
            final_slots.push_back(at);
            return true;
        };
        if (finishing) {
            if (!march.threat_chosen && !march.partial) {
                march.threat_chosen = true;
                march.threat_turn = threat_turn(members, end);
                spdlog::debug("Formation threat tick={} order={} turn={:.3f}", tick_count_,
                              members.front()->command_queue().front().command_id,
                              march.threat_turn);
            }
            if (!march.partial) {
                for (const auto& seat : seats) {
                    if (!add_slot(seat, end, final_target(*seat.unit, march.threat_turn))) break;
                }
                if (final_slots.size() != seats.size() && march.threat_turn != 0) {
                    // The turned layout does not fit: keep the ordered one.
                    march.threat_turn = 0;
                    final_slots.clear();
                    for (const auto& seat : seats) {
                        if (!add_slot(seat, end, final_target(*seat.unit, 0))) break;
                    }
                }
            }
            if (final_slots.size() != seats.size()) {
                const u32 order = members.front()->command_queue().front().command_id;
                if ((tick_count_ + order) % 50 == 0) {
                    spdlog::debug("Formation final tick={} order={} fitted={}/{} reason={} "
                                  "fallback=column",
                                  tick_count_, order, final_slots.size(), seats.size(),
                                  march.partial ? "partial-route" : "slot-blocked");
                }
                final_slots.clear();
                column_seats(seats, spacing);
                f32 position = route.length();
                for (size_t i = 0; i < seats.size(); ++i) {
                    while (position >= 0) {
                        const Vector3 at = route.slot(position, 0);
                        position -= spacing;
                        if (add_slot(seats[i], at, at)) break;
                    }
                    if (final_slots.size() <= i) break;
                }
            }
            if (final_slots.size() != seats.size()) {
                // A cramped end may have no valid layout. Their existing
                // positions are the only placements all of them have reached.
                for (const auto* unit : members)
                    role_drives_.at(unit->entity_id()).unreachable = true;
                continue;
            }
        }
        bool all_arrived = finishing;
        for (size_t i = 0; i < seats.size(); ++i) {
            const auto& seat = seats[i];
            const f32 progress = march.member_progress.at(seat.unit->entity_id());
            const f32 corner = route.corner_after(progress);
            const f32 target_progress = std::min(lead + seat.along, corner);
            const auto target = finishing ? final_slots[i] : route.slot(target_progress, seat.across);
            auto& drive = role_drives_.at(seat.unit->entity_id());
            drive.target = target;
            if (terrain_) drive.target.y = terrain_->get_surface_height(target.x, target.z);
            drive.pace = underway && assembling.contains(seat.unit->entity_id()) ? 0 : pace;
            // A member already ahead can brake in its current slot.
            const f32 error = flat_distance(seat.unit->position(), target);
            drive.turning = !finishing && corner < route.length() && target_progress == corner;
            const f32 tolerance = drive.turning ? 0.05f : kMarchArrivalTolerance;
            drive.waiting = error <= tolerance ||
                            (progress > target_progress && lead < route.length());
            drive.assembling = march.progress <= spacing || finishing ||
                               assembling.contains(seat.unit->entity_id());
            all_arrived &= error <= kMarchArrivalTolerance;
        }
        if (all_arrived) {
            if (march.partial && route.length() > spacing) {
                march.replan = true;
            } else {
                for (const Unit* member : members) role_drives_.at(member->entity_id()).arrived = true;
            }
        }
    }
}

namespace {

// The same body allowance used by ground separation. Compare the
// relative motions, so a step can yield to a move reserved earlier in
// this beat and cannot meet another body midway between their final poses.
bool contact_during_step(const Unit& other, const Vector3& from, const Vector3& to, f32 reach) {
    const Vector3 a = other.position(), b = other.pending_position();
    const f32 dx = from.x - a.x, dz = from.z - a.z;
    const f32 vx = to.x - b.x - dx, vz = to.z - b.z - dz;
    const f32 close = dx * vx + dz * vz;
    const f32 start2 = dx * dx + dz * dz;
    // A unit already overlapping after a warp or build can walk out.
    if (start2 < reach * reach && close >= 0) return false;
    const f32 length2 = vx * vx + vz * vz;
    const f32 t = length2 > 0 ? std::clamp(-close / length2, 0.0f, 1.0f) : 0;
    const f32 x = dx + vx * t, z = dz + vz * t;
    return x * x + z * z < reach * reach;
}

f32 time_to_step(const Unit& unit, const Vector3& from, const Vector3& to, f32 speed) {
    if (speed <= 0) return std::numeric_limits<f32>::infinity();
    const f32 length = flat_distance(from, to);
    const f32 heading = dmath::atan2(to.x - from.x, to.z - from.z);
    const f32 turned = std::abs(std::remainder(heading - quat_yaw(unit.orientation()), 6.283185307179586f));
    const f32 turn = unit.drive().turn_rate > 0 ? turned / unit.drive().turn_rate : 0;
    return length / speed + turn;
}

} // namespace

bool SimState::avoids_unit_contact(const Unit& unit) const {
    return role_formations_enabled_ &&
           (formation_drive(unit.entity_id()) || unit.formation_yield_for() != 0 ||
            (unit.is_mobile() && !unit.is_air_unit() && army_has_player(unit.army())));
}

bool SimState::formation_position_occupied(const Unit& unit, const Vector3& at,
                                           std::span<Unit* const> ignored) const {
    bool occupied = false;
    const f32 radius = unit.separation_radius();
    entity_registry_.visit_units_in_radius(at.x, at.z, radius + formation_sweep_reach_,
        [&](const Entity& entity) {
            const auto& other = static_cast<const Unit&>(entity);
            if (occupied || !blocks_contact(unit, other) ||
                std::find(ignored.begin(), ignored.end(), &other) != ignored.end()) return;
            occupied = flat_distance(at, other.position()) < radius + other.separation_radius();
        });
    return occupied;
}

bool SimState::avoid_formation_contact(Unit& unit, const Vector3& from, const Vector3& to) {
    if (!role_formations_enabled_ || !unit.is_mobile() || unit.is_air_unit() ||
        unit.parent_entity_id() != 0 || flat_distance(from, to) == 0) return false;
    const bool avoiding_others = avoids_unit_contact(unit);
    const auto find_contact = [&](const Unit& mover, const Vector3& start,
                                  const Vector3& finish, bool include_all) -> Unit* {
        const f32 radius = mover.separation_radius();
        if (radius <= 0) return nullptr;
        const f32 margin = radius + formation_sweep_reach_;
        for (Entity* entity : entity_registry_.units_in_rect(
                 std::min(start.x, finish.x) - margin, std::min(start.z, finish.z) - margin,
                 std::max(start.x, finish.x) + margin, std::max(start.z, finish.z) + margin)) {
            auto& other = static_cast<Unit&>(*entity);
            if (!blocks_contact(mover, other)) continue;
            if (!include_all && !avoids_unit_contact(other)) continue;
            if (contact_during_step(other, start, finish, radius + other.separation_radius()))
                return &other;
        }
        return nullptr;
    };
    Unit* blocker = find_contact(unit, from, to, avoiding_others);
    if (!blocker) return false;
    if (unit.formation_yield_for() || !unit.navigator().is_moving() ||
        unit.navigator().sidestepping() || unit.navigator().holding()) return true;

    const Vector3 at = blocker->pending_position();
    const f32 distance = unit.separation_radius() + blocker->separation_radius() + 0.5f;
    const auto* waypoint = unit.navigator().waypoint();
    const Vector3 goal = waypoint ? *waypoint : unit.navigator().goal();
    const f32 travel = flat_distance(from, goal);
    if (travel <= 0) return true;
    const f32 fx = (goal.x - from.x) / travel, fz = (goal.z - from.z) / travel;
    const auto* drive = formation_drive(unit.entity_id());
    const f32 speed = drive && drive->pace > 0 ? std::min(drive->pace, unit.effective_speed())
                                               : unit.effective_speed();
    if (speed <= 0) return true;
    // A formation member parked on its seat gives way as an idle unit does:
    // in a dense start the parked ones would otherwise wall in the movers.
    const auto* blocker_drive = formation_drive(blocker->entity_id());
    const bool parked = blocker_drive && blocker_drive->waiting && !blocker_drive->arrived &&
                        !blocker->command_queue().empty() &&
                        blocker_drive->command == blocker->command_queue().front().command_id;
    const bool can_yield = !unit.command_queue().empty() &&
                           unit.army() == blocker->army() && !blocker->immobile() &&
                           blocker->effective_speed() > 0 &&
                           (parked || (blocker->command_queue().empty() &&
                                       !blocker->navigator().busy())) &&
                           !blocker->has_unit_state("Attacking") &&
                           std::none_of(blocker->weapons().begin(), blocker->weapons().end(),
                                        [](const auto& weapon) { return weapon->has_target(); });
    f32 bypass_time = std::numeric_limits<f32>::infinity();
    f32 yield_time = bypass_time;
    std::array<Vector3, 3> bypass;
    size_t bypass_points = 0;
    Vector3 yielding{};
    const auto clear = [&](const Vector3& start, const Vector3& finish) {
        return formation_segment_clear(*this, unit, start, finish) &&
               !find_contact(unit, start, finish, true);
    };
    const Vector3 back{from.x - fx * distance, from.y, from.z - fz * distance};
    const bool can_back_up = clear(from, back);
    for (const f32 side : {-1.0f, 1.0f}) {
        const Vector3 pocket{at.x - fz * distance * side, at.y, at.z + fx * distance * side};
        const Vector3 past{pocket.x + fx * distance, pocket.y, pocket.z + fz * distance};
        for (const bool retreat_first : {false, true}) {
            if (retreat_first && !can_back_up) continue;
            const auto start = retreat_first ? back : from;
            const Vector3 detour{start.x - fz * distance * side, start.y,
                                  start.z + fx * distance * side};
            if (!clear(start, detour)) continue;
            const bool one_turn = clear(detour, goal);
            if (!one_turn && (!clear(detour, past) || !clear(past, goal))) continue;
            const f32 exit = one_turn ? flat_distance(detour, goal)
                                      : flat_distance(detour, past) + flat_distance(past, goal);
            const f32 entry = retreat_first ? time_to_step(unit, from, back, speed) : 0;
            const f32 cost = entry + time_to_step(unit, start, detour, speed) + exit / speed;
            if (cost < bypass_time) {
                bypass_time = cost;
                bypass_points = 0;
                if (retreat_first) bypass[bypass_points++] = back;
                bypass[bypass_points++] = detour;
                if (!one_turn) bypass[bypass_points++] = past;
            }
        }
        if (can_yield && formation_segment_clear(*this, *blocker, at, pocket) &&
            !find_contact(*blocker, at, pocket, true)) {
            const f32 cost = time_to_step(*blocker, at, pocket, blocker->effective_speed()) +
                             flat_distance(from, goal) / speed;
            if (cost < yield_time) {
                yield_time = cost;
                yielding = pocket;
            }
        }
    }
    if (yield_time < bypass_time) {
        spdlog::debug("Unit contact tick={} mover={} blocker={}: yield to ({:.1f},{:.1f})",
                      tick_count_, unit.entity_id(), blocker->entity_id(), yielding.x, yielding.z);
        blocker->yield_to_formation(unit.entity_id(), unit.command_queue().front().command_id,
                                    yielding);
    } else if (bypass_points) {
        spdlog::debug("Unit contact tick={} mover={} blocker={}: detour via ({:.1f},{:.1f}) "
                      "waypoints={}", tick_count_, unit.entity_id(), blocker->entity_id(),
                      bypass.front().x, bypass.front().z, bypass_points);
        unit.navigator().sidestep(std::span(bypass).first(bypass_points));
    } else if (const Vector3& destination = unit.navigator().goal();
               avoiding_others && !formation_drive(unit.entity_id()) &&
               !unit.command_queue().empty() &&
               unit.command_queue().front().type == CommandType::Move &&
               !unit.command_queue().front().formed && unit.army() == blocker->army() &&
               !blocker->navigator().busy() && blocker->formation_yield_for() == 0 &&
               flat_distance(destination, at) <
                   unit.separation_radius() + blocker->separation_radius() &&
               flat_distance(from, destination) <= 2.0f + 3.0f * unit.separation_radius()) {
        // Its destination lies under a body that will neither yield nor
        // move: no detour reaches it, so the move ends beside it.
        spdlog::debug("Unit contact tick={} mover={} blocker={}: destination held, move ends",
                      tick_count_, unit.entity_id(), blocker->entity_id());
        unit.navigator().settle();
    } else if ((tick_count_ + unit.entity_id()) % kContactLogInterval == 0) {
        spdlog::debug("Unit contact tick={} mover={} blocker={}: no clear detour or yield",
                      tick_count_, unit.entity_id(), blocker->entity_id());
    }
    return true;
}

FormationMember formation_member(const Unit& unit, const Vector3& position) {
    FormationMember member{unit.entity_id(), unit.army(), position,
                           std::max(unit.footprint_size_x(), unit.footprint_size_z()),
                           unit.blueprint_id()};
    member.durability = unit.max_health();
    using Role = FormationMember::Role;
    if (unit.has_category("ENGINEER") || unit.has_category("SHIELD") ||
        unit.has_category("COUNTERINTELLIGENCE")) {
        member.role = Role::Support;
    } else if (unit.has_category("ARTILLERY") || unit.has_category("INDIRECTFIRE") ||
               unit.has_category("SNIPER")) {
        member.role = Role::Ranged;
    } else if (unit.has_category("ANTIAIR") || unit.has_category("SCOUT")) {
        member.role = Role::Screen;
    }
    for (const auto& weapon : unit.weapons()) {
        if (weapon->enabled && weapon->is_standoff_weapon())
            member.weapon_range = std::max(member.weapon_range, weapon->max_range);
    }
    return member;
}

std::vector<std::string> formation_scripts(lua_State* L, bool air) {
    std::vector<std::string> out;
    const int top = lua_gettop(L);
    if (!push_formations_module(L)) {
        return out;
    }
    lua_pushstring(L, air ? "AirFormations" : "SurfaceFormations");
    lua_rawget(L, -2);
    if (lua_istable(L, -1)) {
        const int n = luaL_getn(L, -1);
        for (int i = 1; i <= n; ++i) {
            lua_rawgeti(L, -1, i);
            if (lua_type(L, -1) == LUA_TSTRING) {
                out.emplace_back(lua_tostring(L, -1));
            }
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);
    return out;
}

std::vector<FormationSlot> plan_formation(lua_State* L, const EntityRegistry& registry,
                                          const map::Terrain* terrain, std::vector<u32> unit_ids,
                                          const std::string& formation, const Vector3& target,
                                          std::optional<f32> facing) {
    std::sort(unit_ids.begin(), unit_ids.end());
    unit_ids.erase(std::unique(unit_ids.begin(), unit_ids.end()), unit_ids.end());
    std::vector<FormationMember> members;
    const bool roles = is_role_formation(formation);
    for (const u32 id : unit_ids) {
        const Entity* e = registry.find(id);
        if (e && !e->destroyed() && e->is_unit() && (roles || e->lua_table_ref() >= 0)) {
            const auto& unit = static_cast<const Unit&>(*e);
            if (roles && (!unit.is_mobile() || unit.parent_entity_id() != 0))
                continue;
            members.push_back(roles ? formation_member(unit, unit.position())
                                    : FormationMember{id, unit.army(), unit.position(),
                                        std::max(unit.footprint_size_x(), unit.footprint_size_z()),
                                        unit.blueprint_id()});
        }
    }
    return plan_formation(
        L, members,
        [&](lua_State* state, const FormationMember& m) {
            lua_rawgeti(state, LUA_REGISTRYINDEX, registry.find(m.id)->lua_table_ref());
        },
        terrain, formation, target, facing);
}

std::vector<FormationSlot> plan_formation(lua_State* L, const std::vector<FormationMember>& units,
                                          const PushFormationMember& push,
                                          const map::Terrain* terrain, const std::string& formation,
                                          const Vector3& target, std::optional<f32> facing) {
    std::vector<FormationSlot> out;
    if (units.size() < 2) {
        return out;
    }
    if (is_role_formation(formation)) return plan_role_slots(units, terrain, formation, target, facing);
    if (!L) return out;

    const int top = lua_gettop(L);
    if (!push_formation_function(L, formation)) return out;
    lua_newtable(L);
    for (size_t i = 0; i < units.size(); ++i) {
        push(L, units[i]);
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    if (lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
        if (lua_isstring(L, -1)) {
            const std::string message = "Formation " + formation + " error: " + lua_tostring(L, -1);
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
        lua_settop(L, top);
        return out;
    }
    const int slots_table = lua_gettop(L);

    // Facing: as ordered, else from the group's centre toward the target.
    const LayoutAxes axes = layout_axes(units, target, facing);

    std::vector<Slot> slots;
    const int n = luaL_getn(L, slots_table);
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, slots_table, i);
        if (lua_istable(L, -1)) {
            lua_rawgeti(L, -1, 1);
            const auto sx = static_cast<f32>(lua_tonumber(L, -1));
            lua_rawgeti(L, -2, 2);
            const auto sy = static_cast<f32>(lua_tonumber(L, -1));
            lua_pop(L, 2);
            const Vector3 at = axes.point(nullptr, target, sx, sy);
            slots.push_back({at.x, at.z, i});
        }
        lua_pop(L, 1);
    }

    // Each slot in turn takes the nearest unassigned unit of its category.
    // Retail's formation scripts make one slot per unit, category by category.
    std::map<std::pair<const void*, std::string>, bool> fits; // (category, blueprint)
    const auto matches = [&](int slot_index, const FormationMember& u) {
        lua_rawgeti(L, slots_table, slot_index);
        lua_rawgeti(L, -1, 3);
        const void* category = lua_topointer(L, -1);
        const auto key = std::make_pair(category, u.blueprint_id);
        if (const auto it = fits.find(key); it != fits.end()) {
            lua_pop(L, 2);
            return it->second;
        }
        bool fit = true; // a slot without a category takes anyone
        if (!lua_isnil(L, -1)) {
            lua_pushstring(L, "EntityCategoryContains");
            lua_rawget(L, LUA_GLOBALSINDEX);
            lua_pushvalue(L, -2);
            push(L, u);
            fit = lua_pcall(L, 2, 1, 0) == 0 && lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
        }
        lua_pop(L, 2);
        fits.emplace(key, fit);
        return fit;
    };
    std::vector<bool> taken(units.size(), false);
    for (const Slot& slot : slots) {
        size_t best = units.size();
        f32 best_d2 = std::numeric_limits<f32>::max();
        for (size_t i = 0; i < units.size(); ++i) {
            if (taken[i]) continue;
            const f32 dx = units[i].position.x - slot.x;
            const f32 dz = units[i].position.z - slot.z;
            const f32 d2 = dx * dx + dz * dz;
            if (d2 >= best_d2 || !matches(slot.category, units[i])) continue;
            best = i;
            best_d2 = d2;
        }
        if (best == units.size()) continue;
        taken[best] = true;
        const f32 y = terrain ? terrain->get_surface_height(slot.x, slot.z) : target.y;
        out.push_back({units[best].id, {slot.x, y, slot.z}});
    }
    for (size_t i = 0; i < units.size(); ++i)
        if (!taken[i]) out.push_back({units[i].id, target});
    lua_settop(L, top);
    std::sort(out.begin(), out.end(),
              [](const FormationSlot& a, const FormationSlot& b) { return a.unit_id < b.unit_id; });
    return out;
}

} // namespace osc::sim
