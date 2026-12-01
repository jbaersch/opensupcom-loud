#pragma once

#include "sim/entity.hpp" // Vector3
#include "sim/formation.hpp"

#include <array>
#include <string>

namespace osc::renderer {

/// A draw-only formation slot: the input layer plans it, the renderer
/// shows its mesh or strategic icon without creating a simulated unit.
struct FormationGhost {
    std::string blueprint_id;
    sim::Vector3 position;
    f32 heading = 0;
    sim::FormationMember::Role role = sim::FormationMember::Role::Front;
};

/// The tint of a slot by its unit's class, as the BAR role formations
/// widget colours its markers: assault red, light direct fire orange,
/// artillery yellow, anti-air cyan, support green.
inline std::array<f32, 3> formation_role_tint(sim::FormationMember::Role role) {
    using Role = sim::FormationMember::Role;
    switch (role) {
    case Role::Front: return {1.0f, 0.3f, 0.25f};
    case Role::Mid: return {1.0f, 0.65f, 0.2f};
    case Role::Ranged: return {1.0f, 0.95f, 0.25f};
    case Role::Screen: return {0.35f, 0.85f, 1.0f};
    case Role::Support: return {0.35f, 1.0f, 0.45f};
    }
    return {1.0f, 1.0f, 1.0f};
}

} // namespace osc::renderer
