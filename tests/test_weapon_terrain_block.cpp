// A weapon whose shots fly free does not take a target the ground shields
// it from, and a guided or beam weapon is never held back by the ground.

#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

#include <memory>
#include <vector>

namespace {

using osc::f32;
using osc::sim::Unit;
using osc::sim::Weapon;

constexpr osc::u32 kMap = 64;

/// Flat ground 10 high with a ridge 12 above it along x = 30.
std::unique_ptr<osc::map::Terrain> ridge_terrain() {
    std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
    for (osc::u32 z = 0; z <= kMap; ++z) heights[z * (kMap + 1) + 30] = 2816;
    osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

struct Scene {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    Unit owner;
    Weapon gun;

    Scene() {
        sim.set_terrain(ridge_terrain());
        owner.set_position({10, 10, 32});
        gun.muzzle_velocity = 20;
        gun.projectile_physics = Weapon::ProjectilePhysics{};
    }

    bool blocked(f32 x) { return gun.terrain_blocks_shot(owner, {x, 10, 32}, &sim); }
};

} // namespace

TEST_CASE("A direct shot across a ridge is blocked, along open ground it is not",
          "[weapon][terrain]") {
    Scene s;
    CHECK(s.blocked(50));
    CHECK_FALSE(s.blocked(25));
}

TEST_CASE("A high arc clears the ridge a low or straight one meets", "[weapon][terrain]") {
    Scene s;
    s.gun.ballistic_arc = Weapon::Arc::High;
    CHECK_FALSE(s.blocked(50));
    s.gun.ballistic_arc = Weapon::Arc::Low;
    CHECK(s.blocked(50));
}

TEST_CASE("A guided, beam or projectile-hunting weapon is not held back by terrain",
          "[weapon][terrain]") {
    Scene s;
    s.gun.projectile_physics->track_target = true;
    CHECK_FALSE(s.blocked(50));
    s.gun.projectile_physics->track_target = false;
    s.gun.beam = true;
    CHECK_FALSE(s.blocked(50));
    s.gun.beam = false;
    s.gun.targets_projectiles = true;
    CHECK_FALSE(s.blocked(50));
}

TEST_CASE("Without a sim or terrain nothing is shielded", "[weapon][terrain]") {
    Scene s;
    CHECK_FALSE(s.gun.terrain_blocks_shot(s.owner, {50, 10, 32}, nullptr));
}
