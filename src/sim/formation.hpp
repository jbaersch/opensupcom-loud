#pragma once

#include "sim/entity.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

struct lua_State;

namespace osc::map {
class Terrain;
}

namespace osc::sim {

class EntityRegistry;
class SimState;
class Unit;

/// Where one unit of a formation order goes.
struct FormationSlot {
    u32 unit_id = 0;
    Vector3 position;
};

struct FormationMember {
    enum class Role { Front, Mid, Ranged, Screen, Support };
    u32 id = 0;
    i32 army = -1;
    Vector3 position;
    f32 size = 1.0f; ///< its footprint's larger side
    std::string blueprint_id;
    Role role = Role::Front;
    f32 weapon_range = 0;
    f32 durability = 0; ///< its maximum health
};
using PushFormationMember = std::function<void(lua_State*, const FormationMember&)>;

inline constexpr std::string_view kRoleLine = "Role Line";
inline constexpr std::string_view kRoleBox = "Role Box";
inline constexpr std::string_view kRoleColumn = "Role Column";
bool is_role_formation(std::string_view name);
FormationMember formation_member(const Unit& unit, const Vector3& position);

bool formation_segment_clear(SimState& sim, const Unit& unit, const Vector3& from,
                             const Vector3& to);

/// Where a member last made headway, and since when.
struct MarchStall {
    Vector3 at;
    u32 since = 0;
};

struct FormationMarch {
    std::vector<Vector3> route;
    std::map<u32, f32> member_progress;
    std::map<u32, MarchStall> member_stall;
    f32 progress = 0;
    u32 retry_tick = 0;
    bool column = false;
    bool replan = false;
    bool partial = false;
    bool threat_chosen = false; ///< the end layout's facing was picked, once
    f32 threat_turn = 0;        ///< its turn from the order's heading, toward the threat
};
using FormationMarchKey = std::tuple<u64, f32, f32>; // command and anchor

struct FormationDrive {
    u32 command = 0;
    Vector3 target;
    f32 pace = 0;
    bool waiting = true;
    bool arrived = false;
    bool assembling = false;
    bool turning = false;
    bool unreachable = false;
    bool direct_to_slot = false;
};

/// /lua/formations.lua's AirFormations, else its SurfaceFormations (FORMATION_GetScriptName)
std::vector<std::string> formation_scripts(lua_State* L, bool air);

/// Lay a group order out in `formation`, as Moho does (M204). The function
/// of that name in /lua/formations.lua gives the slots, {x, y, category,
/// moveDelay, rotate}, with x across the formation and y forward (rows behind
/// at negative y). They are placed about `target`:
/// - facing `facing` (the engine's heading: 0 south, pi/2 east), else from
///   the group's centre toward the target;
/// - scaled so that 1 is the group's largest footprint + 2 world units
///   (FAF's notes on the engine).
/// Each slot in turn takes the nearest unassigned unit of its category (ties
/// to the lower id); units left over go to the target. Returns nothing (the
/// order stays plain) for fewer than two units, a name with no function, or
/// a script error.
std::vector<FormationSlot> plan_formation(lua_State* L, const EntityRegistry& registry,
                                          const map::Terrain* terrain, std::vector<u32> unit_ids,
                                          const std::string& formation, const Vector3& target,
                                          std::optional<f32> facing);
/// The same in any Lua state, `push` pushing a unit's object there
std::vector<FormationSlot> plan_formation(lua_State* L, const std::vector<FormationMember>& units,
                                          const PushFormationMember& push,
                                          const map::Terrain* terrain, const std::string& formation,
                                          const Vector3& target, std::optional<f32> facing);

} // namespace osc::sim
