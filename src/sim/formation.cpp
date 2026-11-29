#include "sim/formation.hpp"

#include "core/dmath.hpp"
#include "core/test_status.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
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

std::vector<FormationSlot> plan_role_slots(const std::vector<FormationMember>& units,
                                          const map::Terrain* terrain, std::string_view name,
                                          const Vector3& target, std::optional<f32> facing) {
    const LayoutAxes axes = layout_axes(units, target, facing);
    auto ordered = units;
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return std::tie(a.role, a.weapon_range, a.id) < std::tie(b.role, b.weapon_range, b.id);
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

FormationMember formation_member(const Unit& unit, const Vector3& position) {
    FormationMember member{unit.entity_id(), unit.army(), position,
                           std::max(unit.footprint_size_x(), unit.footprint_size_z()),
                           unit.blueprint_id()};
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
