// Units moving as Moho's do (roadmap item 4c-2c): with the sim's switch on,
// a ground unit's move asks its army's path queue, and its navigator
// follows the cells (faf-re CAiNavigatorLand, CAiPathNavigator), driving at
// each target and refused ground it won't fit.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/path_navigator.hpp"
#include "sim/path_tables.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::i32;
using osc::u32;
using osc::u8;
using osc::blueprints::NamedFootprint;
using osc::sim::Unit;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr u32 kMap = 128;

std::unique_ptr<osc::map::Terrain> flat_terrain() {
    std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
    osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

NamedFootprint land_class(int size, const char* name) {
    NamedFootprint f;
    f.name = name;
    f.size_x = static_cast<u8>(size);
    f.size_z = static_cast<u8>(size);
    f.caps = oc::kLand;
    f.max_water_depth = 0.05f;
    f.max_slope = 0.75f;
    return f;
}

/// A sim on a flat 128 x 128 map with land classes 1x1 and 3x3, a 1x1 and a
/// 3x3 tank, and Moho pathing as `moho` says.
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(bool moho) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        store.add_footprint_class(land_class(1, "Vehicle1x1"));
        store.add_footprint_class(land_class(3, "Vehicle3x3"));
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(flat_terrain());
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        sim.set_moho_pathing(moho);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4, MaxAcceleration = 4,"
                 "  MaxBrake = 4, TurnRate = 180}}",
                 "{BlueprintId = 'bigtank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, Footprint = {SizeX = 3, SizeZ = 3},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4, MaxAcceleration = 4,"
                 "  MaxBrake = 4, TurnRate = 180}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"tank", "bigtank"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0); // at rest, as a save wants it
    }

    Unit* make(const char* bp, f32 x, f32 z) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', 1, " +
                               std::to_string(x) + ", 10, " + std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            const auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && u.position().x == x && u.position().z == z)
                found = static_cast<Unit*>(&e);
        });
        REQUIRE(found);
        return found;
    }

    static void move(Unit& u, f32 x, f32 z) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Move;
        cmd.target_pos = {x, 10.0f, z};
        u.push_command(cmd, true);
    }

    /// Ticks until `u` has no orders left (or `limit`); whether its
    /// footprint always fitted where it stood.
    bool run(Unit& u, int limit, int& ticks) {
        bool fitted = true;
        for (ticks = 0; ticks < limit && !u.command_queue().empty(); ++ticks) {
            sim.tick();
            if (sim.footprint_fits_at(u.footprint(), u.position().x, u.position().z) == 0)
                fitted = false;
        }
        return fitted;
    }
};

} // namespace

TEST_CASE("Standoff keeps a Moho route alive while it brakes and waits", "[standoff]") {
    World world(true);
    auto& sim = world.sim;
    sim.add_army("ARMY_2", "ARMY_2");
    sim.build_intel_grids();
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");
    sim.begin_command_sources();
    sim.set_command_source(0, 0, true);
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComStandoff", true);
    sim.set_game_setup(std::move(setup));

    auto* unit = world.make("tank", 10.5f, 22.5f);
    unit->set_guard_scan_radius(5);
    unit->set_max_health(100000);
    unit->set_health(100000);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->max_range = 5;
    gun->damage = 1;
    unit->add_weapon(std::move(gun));

    auto defense = std::make_unique<Unit>();
    defense->set_army(1);
    defense->set_immobile(true);
    defense->set_position({61.5f, 10, 22.5f});
    defense->set_max_health(100);
    defense->set_health(100);
    auto defense_gun = std::make_unique<osc::sim::Weapon>();
    defense_gun->max_range = 20;
    defense_gun->damage = 1;
    defense->add_weapon(std::move(defense_gun));
    const auto defense_id = sim.entity_registry().register_entity(std::move(defense));

    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::AggressiveMove;
    order.target_pos = {96.5f, 10, 22.5f};
    order.command_id = 73;
    unit->push_command(order, true);

    f32 farthest = unit->position().x;
    int held = 0;
    for (int tick = 0; tick < 320; ++tick) {
        sim.tick();
        farthest = std::max(farthest, unit->position().x);
        held += unit->deliberately_holding_route() ? 1 : 0;
    }
    CHECK(farthest > 37);
    CHECK(farthest < 41.5f);
    CHECK(held > 30);
    REQUIRE_FALSE(unit->command_queue().empty());
    CHECK(unit->command_queue().front().command_id == order.command_id);

    sim.entity_registry().unregister_entity(defense_id);
    for (int tick = 0; tick < 390 && !unit->command_queue().empty(); ++tick) sim.tick();
    CHECK(unit->position().x > 93);
}

TEST_CASE("With Moho pathing a tank's move asks its army, follows the cells and stops in its "
          "goal cell",
          "[moho_pathing]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    CHECK(tank.footprint_class() == 0);
    World::move(tank, 100.5f, 90.5f);
    w.sim.tick();
    CHECK(tank.navigator().moho_active());
    int ticks = 0;
    CHECK(w.run(tank, 600, ticks));
    CHECK(tank.command_queue().empty());
    const auto at =
        osc::sim::footprint_rect(tank.footprint(), tank.position().x, tank.position().z);
    CHECK(at.x0 == 100);
    CHECK(at.z0 == 90);
    CHECK_FALSE(tank.navigator().moho_active());
    CHECK(ticks < 400); // ~106 units at 4 a second
}

TEST_CASE("With Moho pathing tanks go round a wall through its gap, never standing in it",
          "[moho_pathing]") {
    for (const char* bp : {"tank", "bigtank"}) {
        INFO(bp);
        World w(true);
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 70}, {60, 76, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(9999, wall);
        Unit& tank = *w.make(bp, 30.5f, 20.5f);
        World::move(tank, 100.5f, 20.5f);
        int ticks = 0;
        CHECK(w.run(tank, 1200, ticks));
        CHECK(tank.command_queue().empty());
        CHECK(tank.position().x > 95.0f);
        CHECK(std::abs(tank.position().z - 20.5f) < 4.0f);
    }
}

TEST_CASE("With Moho pathing off, a tank moves by the grid pathfinder as before",
          "[moho_pathing]") {
    World w(false);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    World::move(tank, 100.5f, 90.5f);
    int ticks = 0;
    w.run(tank, 600, ticks);
    CHECK(tank.command_queue().empty());
    CHECK_FALSE(tank.navigator().moho_active());
    CHECK(std::abs(tank.position().x - 100.5f) < 1.0f);
}

namespace {

/// Where the save test's tank `i` starts: six to a row, twelve apart.
osc::sim::Vector3 start_of(int i) {
    const int col = i % 6;
    const int row = i / 6;
    return {10.5f + static_cast<f32>(col) * 6.0f, 10.0f, 10.5f + static_cast<f32>(row) * 12.0f};
}

} // namespace

TEST_CASE("With Moho pathing a game saved with searches waiting and one in flight loads and "
          "goes on exactly as the original",
          "[moho_pathing]") {
    const auto setup = [](World& w) {
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 70}, {60, 76, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(9999, wall);
    };
    World a(true);
    setup(a);
    std::vector<Unit*> tanks;
    tanks.reserve(24);
    for (int i = 0; i < 24; ++i)
        tanks.push_back(a.make(i % 3 == 0 ? "bigtank" : "tank", start_of(i).x, start_of(i).z));
    a.sim.set_recording(true);
    a.sim.tick();
    for (size_t i = 0; i < tanks.size(); ++i)
        World::move(*tanks[i], 110.5f - static_cast<f32>(i % 4) * 5.0f,
                    15.5f + static_cast<f32>(i) * 4.0f);
    // A few ticks in: some searches done, one in flight, the rest waiting.
    bool waiting = false;
    for (int t = 0; t < 10 && !waiting; ++t) {
        a.sim.tick();
        const auto& q = a.sim.get_army(0)->path_queue();
        waiting = !q.pending().empty() && q.search().traveler() != nullptr;
    }
    CHECK(waiting);
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "paths");
    REQUIRE_FALSE(save.snapshot.empty());

    World b(true);
    setup(b);
    for (int i = 0; i < 24; ++i)
        b.make(i % 3 == 0 ? "bigtank" : "tank", start_of(i).x, start_of(i).z);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(b.sim.moho_pathing());
    CHECK(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    for (int t = 0; t < 300; ++t) {
        a.sim.tick();
        b.sim.tick();
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    }
    // And every one got through the gap. (Counting the moves that ended
    // would count one given up short of it.)
    int through = 0;
    for (Unit* u : tanks) through += u->position().x > 62.0f ? 1 : 0;
    CHECK(through == 24);
}

TEST_CASE("With Moho pathing a destination the unit won't fit moves to the nearest place it "
          "will (Unit::PrepareMove), so the move ends beside a structure, not round and round",
          "[moho_pathing]") {
    World w(true);
    osc::sim::GroundOccupant site;
    site.caps = oc::kLand;
    site.rects = {{60, 60, 64, 64}};
    w.sim.occupy_ground(9999, site);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    World::move(tank, 62.0f, 62.0f); // inside it
    int ticks = 0;
    CHECK(w.run(tank, 600, ticks));
    CHECK(tank.command_queue().empty());
    CHECK(std::abs(tank.position().x - 62.0f) < 5.0f);
    CHECK(std::abs(tank.position().z - 62.0f) < 5.0f);

    // On a cell edge beside it: z = 65.0 rounds to cell 64 (free), where
    // truncating 64.5 would also say 64; z = 64.0 rounds to cell 64 too,
    // where truncating 63.5 says 63, inside.
    Unit& other = *w.make("tank", 30.5f, 80.5f);
    World::move(other, 62.5f, 64.0f);
    CHECK(w.run(other, 600, ticks));
    CHECK(other.command_queue().empty());
    const auto at =
        osc::sim::footprint_rect(other.footprint(), other.position().x, other.position().z);
    CHECK(at.z0 == 64);
    CHECK(ticks < 300);
}

namespace {

/// The checksum's domains that differ between `a` and `b`, by name.
std::string changed_domains(const osc::sim::SimState::ChecksumParts& a,
                            const osc::sim::SimState::ChecksumParts& b) {
    std::string out;
    const auto before = a.values();
    const auto after = b.values();
    for (size_t i = 0; i < before.size(); ++i) {
        if (before[i] == after[i]) continue;
        if (!out.empty()) out += ' ';
        out += osc::sim::SimState::ChecksumParts::kNames[i];
    }
    return out;
}

} // namespace

TEST_CASE("With Moho pathing its state is in the sync checksum's navigation domain, and only "
          "there; with it off, not at all",
          "[moho_pathing][checksum]") {
    for (const bool moho : {true, false}) {
        INFO("moho pathing " << moho);
        World w(moho);
        osc::sim::PathTables& tables = *w.sim.path_tables();
        osc::sim::path::PathQueue& queue = w.sim.get_army(0)->path_queue();
        // Every cluster built first, so dirtying one is news.
        for (int t = 0; t < 2000 && !tables.done(); ++t) w.sim.tick();
        REQUIRE(tables.done());
        const auto check = [&](const char* what, const std::function<void()>& change) {
            const auto before = w.sim.checksum_parts();
            change();
            INFO(what);
            CHECK(changed_domains(before, w.sim.checksum_parts()) == (moho ? "navigation" : ""));
        };
        check("a cluster dirtied", [&] { tables.dirty({40, 40, 44, 44}); });

        // Tanks crossing the wall's gap: searches waiting and one in flight.
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 70}, {60, 76, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(9999, wall);
        std::vector<Unit*> tanks;
        tanks.reserve(24);
        for (int i = 0; i < 24; ++i) {
            tanks.push_back(w.make(i % 3 == 0 ? "bigtank" : "tank", start_of(i).x, start_of(i).z));
        }
        for (size_t i = 0; i < tanks.size(); ++i)
            World::move(*tanks[i], 110.5f, 15.5f + static_cast<f32>(i) * 4.0f);
        // Ticks until their searches wait (those its army's budget leaves
        // as its army's phase ends).
        for (int t = 0; t < 10 && queue.pending().empty(); ++t) w.sim.tick();
        if (moho) REQUIRE(queue.pending().size() > 2);
        if (moho) {
            const auto work_once = [&] {
                osc::i32 budget = 1;
                queue.work(tables, budget);
            };
            check("a search begun", work_once);
            REQUIRE(queue.search().traveler());
            check("its progress", work_once);
            check("a search cancelled", [&] { queue.cancel(*queue.pending().back()); });
        }
        // Then one following its path.
        Unit* moving = nullptr;
        for (int t = 0; t < 20 && !moving; ++t) {
            w.sim.tick();
            for (Unit* u : tanks)
                if (!moving && !queue.queued(u->navigator().moho_path().finder()) &&
                    u->navigator().moho_path().state() ==
                        osc::sim::path::PathNavigator::State::HasPath)
                    moving = u;
        }
        if (moho) REQUIRE(moving);
        if (!moving) moving = tanks.front();
        osc::sim::path::PathNavigator& nav = moving->navigator().moho_path();
        check("a search queued", [&] { queue.queue(nav.finder()); });
        check("the next search's type",
              [&] { nav.finder().set_type(osc::sim::path::SearchType::Leader); });
        check("a repath asked", [&] { nav.request_repath(); });
        check("a new goal", [&] {
            nav.set_goal({{100, 100, 104, 104}, {}}, moving->position().x, moving->position().z);
        });
        check("its path dropped", [&] { nav.reset(); });
    }
}

// Roadmap P1: the cases a default-on switch must survive. Each runs on the
// flat map with walls of occupied ground, and checks no unit ever stands
// where its footprint doesn't fit.

namespace {

/// Ticks until none of `units` has orders left (or `limit`); whether every
/// footprint always fitted where it stood.
bool run_all(World& w, const std::vector<Unit*>& units, int limit, int& ticks) {
    bool fitted = true;
    const auto busy = [&] {
        for (const Unit* u : units)
            if (!u->command_queue().empty()) return true;
        return false;
    };
    for (ticks = 0; ticks < limit && busy(); ++ticks) {
        w.sim.tick();
        for (const Unit* u : units)
            if (w.sim.footprint_fits_at(u->footprint(), u->position().x, u->position().z) == 0)
                fitted = false;
    }
    return fitted;
}

/// The closest two of `units` stand.
f32 closest_pair(const std::vector<Unit*>& units) {
    f32 best = 1e9f;
    for (size_t i = 0; i < units.size(); ++i)
        for (size_t j = i + 1; j < units.size(); ++j) {
            const f32 dx = units[i]->position().x - units[j]->position().x;
            const f32 dz = units[i]->position().z - units[j]->position().z;
            best = std::min(best, std::sqrt(dx * dx + dz * dz));
        }
    return best;
}

/// Spot `i` of a grid `per_row` wide from (x0, z0), `step_x` and `step_z` apart.
osc::sim::Vector3 grid_spot(int i, int per_row, f32 x0, f32 z0, f32 step_x, f32 step_z) {
    const int col = i % per_row;
    const int row = i / per_row;
    return {x0 + static_cast<f32>(col) * step_x, 10.0f, z0 + static_cast<f32>(row) * step_z};
}

/// A wall of occupied ground down x = 60..62, open at z = [gap0, gap1).
void wall_with_gap(World& w, i32 gap0, i32 gap1) {
    osc::sim::GroundOccupant wall;
    wall.caps = oc::kLand;
    wall.rects = {{60, 0, 62, gap0}, {60, gap1, 62, static_cast<i32>(kMap)}};
    w.sim.occupy_ground(9999, wall);
}

} // namespace

TEST_CASE("With Moho pathing a gap two cells wide lets a 1x1 tank through and not a 3x3 one, "
          "which gives up on the near side",
          "[moho_pathing][scenarios]") {
    World w(true);
    wall_with_gap(w, 70, 72);
    Unit& small = *w.make("tank", 30.5f, 70.5f);
    Unit& big = *w.make("bigtank", 30.5f, 40.5f);
    World::move(small, 100.5f, 70.5f);
    World::move(big, 100.5f, 70.5f);
    int ticks = 0;
    CHECK(run_all(w, {&small, &big}, 1500, ticks));
    INFO("ticks " << ticks);
    CHECK(small.command_queue().empty());
    CHECK(small.position().x > 99.0f);
    CHECK(big.command_queue().empty());
    CHECK(big.position().x < 60.0f); // never through
    CHECK(big.position().x > 50.0f); // but as near as it fits
    // Given up: no search of its still waiting or in flight.
    const auto& queue = w.sim.get_army(0)->path_queue();
    CHECK(queue.pending().empty());
    CHECK(queue.search().traveler() == nullptr);
}

TEST_CASE("With Moho pathing a goal walled in all round ends the move outside, beside it, "
          "without searching on",
          "[moho_pathing][scenarios]") {
    World w(true);
    osc::sim::GroundOccupant box;
    box.caps = oc::kLand;
    box.rects = {{90, 90, 110, 92}, {90, 108, 110, 110}, {90, 92, 92, 108}, {108, 92, 110, 108}};
    w.sim.occupy_ground(9999, box);
    Unit& tank = *w.make("tank", 30.5f, 30.5f);
    World::move(tank, 100.5f, 100.5f);
    int ticks = 0;
    CHECK(w.run(tank, 1500, ticks));
    INFO("ticks " << ticks);
    CHECK(tank.command_queue().empty());
    const f32 dx = tank.position().x - 100.5f;
    const f32 dz = tank.position().z - 100.5f;
    CHECK(std::sqrt(dx * dx + dz * dz) < 16.0f); // at the box's wall
    const bool inside = tank.position().x > 90.0f && tank.position().x < 110.0f &&
                        tank.position().z > 90.0f && tank.position().z < 110.0f;
    CHECK_FALSE(inside);
    const auto& queue = w.sim.get_army(0)->path_queue();
    CHECK(queue.pending().empty());
    CHECK(queue.search().traveler() == nullptr);
    // And nothing more asked for it: a tick on, the army's queue stays idle.
    for (int t = 0; t < 30; ++t) w.sim.tick();
    CHECK(queue.pending().empty());
    CHECK(queue.search().traveler() == nullptr);
}

TEST_CASE("With Moho pathing a crowd of twenty goes through one gap to twenty places beyond "
          "it, and every one arrives",
          "[moho_pathing][scenarios]") {
    World w(true);
    wall_with_gap(w, 70, 76);
    std::vector<Unit*> tanks;
    tanks.reserve(20);
    for (int i = 0; i < 20; ++i) {
        const osc::sim::Vector3 at = grid_spot(i, 5, 30.5f, 60.5f, 3.0f, 6.0f);
        tanks.push_back(w.make("tank", at.x, at.z));
    }
    for (int i = 0; i < 20; ++i) {
        const osc::sim::Vector3 to = grid_spot(i, 5, 90.5f, 60.5f, 3.0f, 6.0f);
        World::move(*tanks[static_cast<size_t>(i)], to.x, to.z);
    }
    int ticks = 0;
    CHECK(run_all(w, tanks, 3000, ticks));
    INFO("ticks " << ticks);
    int arrived = 0;
    for (const Unit* u : tanks) arrived += u->command_queue().empty() && u->position().x > 85.0f;
    CHECK(arrived == 20);
    CHECK(closest_pair(tanks) > 1.0f); // none stacked on another
}

TEST_CASE("With Moho pathing a formation of nine goes through the gap to its slots, and a game "
          "saved on the way goes on as the original",
          "[moho_pathing][scenarios]") {
    // Nine slots of one formation order (UnitCommand::formed, one command
    // id: one formation layer), three apart.
    const auto scene = [](World& w) {
        wall_with_gap(w, 70, 76);
        std::vector<Unit*> tanks;
        tanks.reserve(9);
        for (int i = 0; i < 9; ++i) {
            const osc::sim::Vector3 at = grid_spot(i, 3, 30.5f, 64.5f, 3.0f, 3.0f);
            tanks.push_back(w.make("tank", at.x, at.z));
        }
        return tanks;
    };
    const auto slot = [](size_t i) {
        return grid_spot(static_cast<int>(i), 3, 95.5f, 70.5f, 3.0f, 3.0f);
    };
    World a(true);
    const std::vector<Unit*> tanks = scene(a);
    a.sim.set_recording(true);
    a.sim.tick();
    for (size_t i = 0; i < tanks.size(); ++i) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Move;
        cmd.target_pos = slot(i);
        cmd.command_id = 77;
        cmd.formation = "AttackFormation";
        cmd.formed = true;
        cmd.speed_cap = 4.0f;
        tanks[i]->push_command(cmd, true);
    }
    for (int t = 0; t < 40; ++t) a.sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "formation");
    REQUIRE_FALSE(save.snapshot.empty());

    World b(true);
    scene(b);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    bool fitted = true;
    for (int t = 0; t < 600; ++t) {
        a.sim.tick();
        b.sim.tick();
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
        for (const Unit* u : tanks)
            if (a.sim.footprint_fits_at(u->footprint(), u->position().x, u->position().z) == 0)
                fitted = false;
    }
    CHECK(fitted);
    for (size_t i = 0; i < tanks.size(); ++i) {
        INFO("slot " << i);
        CHECK(tanks[i]->command_queue().empty());
        const auto at = osc::sim::footprint_rect(tanks[i]->footprint(), tanks[i]->position().x,
                                                 tanks[i]->position().z);
        const auto want = osc::sim::footprint_rect(tanks[i]->footprint(), slot(i).x, slot(i).z);
        CHECK(at.x0 == want.x0);
        CHECK(at.z0 == want.z0);
    }
}

TEST_CASE("Role formation keeps a common route with mixed speeds and resumes after a save",
          "[role-formations][formation]") {
    const auto scene = [](World& world) {
        osc::sim::GameSetup setup;
        setup.scenario = "/maps/test/test_scenario.lua";
        setup.options.set_bool("OpenSupComRoleFormations", true);
        world.sim.set_game_setup(std::move(setup));
        world.sim.set_victory_condition("sandbox");
        auto* fast = world.make("tank", 24.5f, 53.5f);
        auto* slow = world.make("bigtank", 24.5f, 58.5f);
        fast->set_max_speed(8);
        slow->set_max_speed(2);
        return std::array<Unit*, 2>{fast, slow};
    };
    World a(true);
    const auto members = scene(a);
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.formation = osc::sim::kRoleLine;
    order.target_pos = {95.5f, 10, 56.5f};
    order.has_facing = true;
    order.facing = 0;
    a.sim.route_command({members[0]->entity_id(), members[1]->entity_id()}, order, true);
    REQUIRE_FALSE(members[0]->command_queue().empty());
    std::array<osc::sim::Vector3, 2> slots{members[0]->command_queue().front().target_pos,
                                         members[1]->command_queue().front().target_pos};
    a.sim.set_recording(true);
    for (int tick = 0; tick < 60; ++tick) a.sim.tick();
    CHECK(members[0]->position().x > 25);
    CHECK(std::abs(members[0]->position().x - members[1]->position().x) < 8);
    auto save = osc::sim::save_game(a.sim, "role formation");
    REQUIRE_FALSE(save.snapshot.empty());
    World b(true);
    scene(b);
    const auto error = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(error);
    REQUIRE(error.empty());
    for (int tick = 0; tick < 850 && !members[0]->command_queue().empty(); ++tick) {
        a.sim.tick();
        b.sim.tick();
        REQUIRE(a.sim.compute_sync_checksum() == b.sim.compute_sync_checksum());
    }
    for (size_t i = 0; i < members.size(); ++i) {
        const auto* member = members[i];
        CHECK(member->command_queue().empty());
        CHECK(member->position().x > 92);
        CHECK(std::abs(member->position().x - slots[i].x) < 1.6f);
        CHECK(std::abs(member->position().z - slots[i].z) < 1.6f);
    }
}

TEST_CASE("Direct formation waypoints use the same footprint clearance as their route",
          "[role-formations][formation]") {
    const bool marked_after_dispatch = GENERATE(false, true);
    CAPTURE(marked_after_dispatch);
    World world(false);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    auto* first = world.make("tank", 24.5f, 53.5f);
    auto* second = world.make("tank", 24.5f, 58.5f);
    auto* grid = sim.pathfinding_grid();
    const auto mark_coarse_obstacle = [&] { grid->mark_obstacle(43, 56, 2, 16); };
    if (!marked_after_dispatch) mark_coarse_obstacle();

    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.formation = osc::sim::kRoleLine;
    order.target_pos = {70.5f, 10, 56.5f};
    sim.route_command({first->entity_id(), second->entity_id()}, order, true);
    bool crossed_coarse_cell = false;
    bool fitted = true;
    for (int tick = 0; tick < 500 && (!first->command_queue().empty() ||
                                      !second->command_queue().empty()); ++tick) {
        if (marked_after_dispatch && tick == 12) mark_coarse_obstacle();
        sim.tick();
        for (const auto* member : {first, second}) {
            const auto at = member->position();
            u32 x = 0, z = 0;
            grid->world_to_grid(at.x, at.z, x, z);
            crossed_coarse_cell |= grid->get(x, z) == osc::map::CellPassability::Obstacle;
            fitted &= sim.footprint_fits_at(member->footprint(), at.x, at.z) != 0;
        }
    }
    CHECK(crossed_coarse_cell);
    CHECK(fitted);
    CHECK(first->command_queue().empty());
    CHECK(second->command_queue().empty());
    CHECK(first->position().x > 68);
    CHECK(second->position().x > 68);
}

TEST_CASE("A friendly idle unit makes room with a move while the role formation avoids contact",
          "[role-formations][formation]") {
    const bool moho = GENERATE(false, true);
    CAPTURE(moho);
    World world(moho);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    auto* first = world.make("tank", 23.5f, 48.5f);
    auto* second = world.make("tank", 23.5f, 51.5f);
    auto* idle = world.make("tank", 39.5f, 48.5f);
    for (auto* unit : {first, second, idle}) {
        unit->set_collision_shape({.type = osc::sim::CollisionShapeType::SPHERE, .sx = 0.8f});
    }
    idle->set_max_speed(8);
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {80.5f, 10, 50};
    order.formation = osc::sim::kRoleLine;
    sim.route_command({first->entity_id(), second->entity_id()}, order, true);
    REQUIRE_FALSE(first->command_queue().empty());
    const auto id = first->command_queue().front().command_id;
    bool yielded = false;
    bool penetrated = false;
    for (int tick = 0; tick < 500 && !first->command_queue().empty(); ++tick) {
        sim.tick();
        yielded |= idle->formation_yield_for() != 0;
        CHECK(idle->command_queue().empty());
        CHECK_FALSE(idle->jostled());
        for (auto* mover : {first, second}) {
            if (!mover->command_queue().empty())
                CHECK(mover->command_queue().front().command_id == id);
            const f32 dx = mover->position().x - idle->position().x;
            const f32 dz = mover->position().z - idle->position().z;
            penetrated |= dx * dx + dz * dz < 1.59f * 1.59f;
        }
    }
    CHECK(yielded);
    CHECK_FALSE(penetrated);
    CHECK(first->command_queue().empty());
    CHECK(first->position().x > 77);
    CHECK(second->position().x > 77);
}

TEST_CASE("A role line marches on while one member is held in place",
          "[role-formations][formation]") {
    const bool moho = GENERATE(false, true);
    CAPTURE(moho);
    World world(moho);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    auto* first = world.make("tank", 23.5f, 48.5f);
    auto* second = world.make("tank", 23.5f, 51.5f);
    auto* held = world.make("tank", 23.5f, 45.5f);
    const auto start = held->position();
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {80.5f, 10, 50};
    order.formation = osc::sim::kRoleLine;
    sim.route_command({first->entity_id(), second->entity_id(), held->entity_id()}, order, true);
    for (int tick = 0; tick < 1500 && first->position().x < 77; ++tick) {
        sim.tick();
        held->set_position(start); // boxed in by its neighbours
    }
    // The held member does not hold the others at the start line for good.
    CHECK(first->position().x > 77);
    CHECK(second->position().x > 77);
    CHECK(held->position().x < 30);
}

TEST_CASE("A role line passes a narrow gap at the slowest member's pace",
          "[role-formations][formation]") {
    const bool moho = GENERATE(false, true);
    const auto obstruction = GENERATE(std::string("clear"), std::string("wreck"), std::string("unit"));
    CAPTURE(moho, obstruction);
    World world(moho);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    wall_with_gap(world, 70, 75);
    auto* fast = world.make("tank", 24.5f, 69.5f);
    auto* slow = world.make("bigtank", 24.5f, 75.5f);
    fast->set_max_speed(8);
    slow->set_max_speed(2);
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {95.5f, 10, 72.5f};
    order.formation = osc::sim::kRoleLine;
    sim.route_command({fast->entity_id(), slow->entity_id()}, order, true);
    REQUIRE_FALSE(fast->command_queue().empty());
    REQUIRE_FALSE(slow->command_queue().empty());
    Unit* fixed = nullptr;
    const auto blocked = slow->command_queue().front().target_pos;
    if (obstruction == "wreck") {
        const auto rect = osc::sim::footprint_rect(slow->footprint(), blocked.x, blocked.z);
        osc::sim::GroundOccupant wreck;
        wreck.caps = oc::kLand;
        wreck.rects = {{rect.x1 - 1, rect.z1 - 1, rect.x1, rect.z1}};
        sim.occupy_ground(9998, wreck);
    } else if (obstruction == "unit") {
        fixed = world.make("tank", blocked.x, blocked.z);
        fixed->set_immobile(true);
        fixed->set_collision_shape({.type = osc::sim::CollisionShapeType::SPHERE, .sx = 0.8f});
        slow->set_collision_shape({.type = osc::sim::CollisionShapeType::SPHERE, .sx = 0.8f});
    }
    f32 lead = 0;
    bool fitted = true;
    for (int tick = 0; tick < 900 &&
         (!fast->command_queue().empty() || !slow->command_queue().empty()); ++tick) {
        sim.tick();
        lead = std::max(lead, std::abs(fast->position().x - slow->position().x));
        for (auto* member : {fast, slow}) {
            fitted &= sim.footprint_fits_at(member->footprint(), member->position().x,
                                          member->position().z) != 0;
        }
    }
    CHECK(fitted);
    const auto a = fast->position();
    const auto b = slow->position();
    CAPTURE(a.x, a.z, b.x, b.z, fast->navigator().goal().x, fast->navigator().goal().z,
            slow->navigator().goal().x, slow->navigator().goal().z);
    CHECK(lead < 12);
    CHECK(fast->command_queue().empty());
    CHECK(slow->command_queue().empty());
    CHECK(std::max(a.x, b.x) > 92);
    CHECK(std::min(a.x, b.x) > (obstruction == "clear" ? 92 : 89));
    if (fixed) {
        CHECK(fixed->position().x == blocked.x);
        CHECK(fixed->position().z == blocked.z);
    }
}

TEST_CASE("A solo player's move walks around a fixed ally instead of pushing it",
          "[role-formations][formation]") {
    const bool moho = GENERATE(false, true);
    const bool detour_obstructed = GENERATE(false, true);
    CAPTURE(moho, detour_obstructed);
    World world(moho);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    sim.begin_command_sources();
    sim.set_command_source(0, 0, true);
    auto* mover = world.make("tank", 25.5f, 30.5f);
    auto* fixed = world.make("tank", 42.5f, 30.5f);
    fixed->set_immobile(true);
    for (auto* unit : {mover, fixed}) {
        unit->set_collision_shape({.type = osc::sim::CollisionShapeType::SPHERE, .sx = 0.8f});
    }
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {75.5f, 10, 30.5f};
    sim.set_human_input_active(true);
    sim.route_player_command({mover->entity_id()}, order, true);
    sim.set_human_input_active(false);
    sim.tick();
    REQUIRE_FALSE(mover->command_queue().empty());
    bool touched = false;
    bool pushed = false;
    f32 detour = 0;
    Unit* later = nullptr;
    for (int tick = 0; tick < 600 && !mover->command_queue().empty(); ++tick) {
        sim.tick();
        if (detour_obstructed && !later && mover->navigator().sidestepping()) {
            const auto* at = mover->navigator().waypoint();
            REQUIRE(at);
            later = world.make("tank", at->x, at->z);
            later->set_immobile(true);
            later->set_collision_shape({.type = osc::sim::CollisionShapeType::SPHERE, .sx = 0.8f});
        }
        const f32 dx = mover->position().x - fixed->position().x;
        const f32 dz = mover->position().z - fixed->position().z;
        touched |= dx * dx + dz * dz < 1.59f * 1.59f;
        if (later) {
            const f32 lx = mover->position().x - later->position().x;
            const f32 lz = mover->position().z - later->position().z;
            touched |= lx * lx + lz * lz < 1.59f * 1.59f;
        }
        pushed |= mover->jostled() || fixed->jostled();
        detour = std::max(detour, std::abs(dz));
    }
    CHECK_FALSE(touched);
    CHECK_FALSE(pushed);
    CHECK((later != nullptr) == detour_obstructed);
    CHECK(detour >= 1.5f);
    CHECK(fixed->position().x == 42.5f);
    CHECK(fixed->position().z == 30.5f);
    const auto position = mover->position();
    const auto& nav = mover->navigator();
    const auto* waypoint = nav.waypoint();
    CAPTURE(position.x, position.z, nav.goal().x, nav.goal().z, waypoint != nullptr,
            waypoint ? waypoint->x : 0, waypoint ? waypoint->z : 0, nav.sidestepping(),
            nav.holding(), static_cast<int>(nav.status()));
    CHECK(mover->command_queue().empty());
    CHECK(mover->position().x > 74);
}

TEST_CASE("A solo player's move ends beside a fixed ally that holds its destination",
          "[role-formations][formation]") {
    const bool moho = GENERATE(false, true);
    CAPTURE(moho);
    World world(moho);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    sim.begin_command_sources();
    sim.set_command_source(0, 0, true);
    auto* mover = world.make("tank", 25.5f, 30.5f);
    auto* fixed = world.make("tank", 60.5f, 30.5f);
    fixed->set_immobile(true);
    for (auto* unit : {mover, fixed}) {
        unit->set_collision_shape({.type = osc::sim::CollisionShapeType::SPHERE, .sx = 0.8f});
    }
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {60.5f, 10, 30.5f};
    sim.set_human_input_active(true);
    sim.route_player_command({mover->entity_id()}, order, true);
    sim.set_human_input_active(false);
    sim.tick();
    REQUIRE_FALSE(mover->command_queue().empty());
    bool touched = false;
    for (int tick = 0; tick < 900 && !mover->command_queue().empty(); ++tick) {
        sim.tick();
        const f32 dx = mover->position().x - fixed->position().x;
        const f32 dz = mover->position().z - fixed->position().z;
        touched |= dx * dx + dz * dz < 1.59f * 1.59f;
    }
    CHECK_FALSE(touched);
    CHECK(mover->command_queue().empty());
    CHECK_FALSE(mover->navigator().busy());
    CHECK(mover->position().x > 56);
    CHECK(fixed->position().x == 60.5f);
}

TEST_CASE("A player move without a named layout follows the chosen layout's assigned slots",
          "[role-formations][formation]") {
    const std::string chosen = GENERATE(std::string(osc::sim::kRoleLine),
                                        std::string(osc::sim::kRoleBox),
                                        std::string(osc::sim::kRoleColumn));
    const bool moho = GENERATE(false, true);
    CAPTURE(chosen, moho);
    World world(moho);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    sim.begin_command_sources();
    sim.set_command_source(0, 0, true);
    auto* first = world.make("tank", 25.5f, 30.5f);
    auto* second = world.make("tank", 25.5f, 34.5f);
    sim.set_player_formation(chosen);
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {75.5f, 10, 32.5f};
    sim.set_human_input_active(true);
    sim.route_player_command({first->entity_id(), second->entity_id()}, order, true);
    sim.set_human_input_active(false);
    sim.tick();
    for (const auto* member : {first, second}) {
        REQUIRE_FALSE(member->command_queue().empty());
        const auto& assigned = member->command_queue().front();
        CHECK(assigned.formation == chosen);
        CHECK(assigned.formed);
        CHECK(assigned.speed_cap == 4.0f);
        const auto* drive = sim.formation_drive(member->entity_id());
        REQUIRE(drive);
        CHECK(drive->target.x == assigned.target_pos.x);
        CHECK(drive->target.z == assigned.target_pos.z);
        CHECK(member->navigator().goal().x == assigned.target_pos.x);
        CHECK(member->navigator().goal().z == assigned.target_pos.z);
    }
    const auto first_slot = first->command_queue().front().target_pos;
    const auto second_slot = second->command_queue().front().target_pos;
    CHECK((first_slot.x != second_slot.x || first_slot.z != second_slot.z));
    for (int tick = 0; tick < 500 &&
         (!first->command_queue().empty() || !second->command_queue().empty()); ++tick) {
        sim.tick();
    }
    CHECK(first->command_queue().empty());
    CHECK(second->command_queue().empty());
    CHECK(std::hypot(first->position().x - first_slot.x, first->position().z - first_slot.z) < 1.5f);
    CHECK(std::hypot(second->position().x - second_slot.x, second->position().z - second_slot.z) < 1.5f);
}

TEST_CASE("A blocked player formation slot releases the other member's queued move",
          "[role-formations][formation]") {
    const bool moho = GENERATE(false, true);
    CAPTURE(moho);
    World world(moho);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    sim.begin_command_sources();
    sim.set_command_source(0, 0, true);
    auto* blocked = world.make("tank", 25.5f, 30.5f);
    auto* clear = world.make("tank", 25.5f, 34.5f);
    const std::vector<u32> ids{blocked->entity_id(), clear->entity_id()};

    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.formation = osc::sim::kRoleLine;
    order.target_pos = {75.5f, 10, 32.5f};
    sim.set_human_input_active(true);
    sim.route_player_command(ids, order, true);
    sim.set_human_input_active(false);
    sim.tick();
    REQUIRE_FALSE(blocked->command_queue().empty());
    REQUIRE_FALSE(clear->command_queue().empty());
    const auto slot = blocked->command_queue().front().target_pos;
    const auto clear_slot = clear->command_queue().front().target_pos;
    const auto rect = osc::sim::footprint_rect(blocked->footprint(), slot.x, slot.z);
    osc::sim::GroundOccupant wreck;
    wreck.caps = oc::kLand;
    wreck.rects = {{rect.x0 - 1, rect.z0 - 1, rect.x1 + 1, rect.z1 + 1}};
    sim.occupy_ground(9998, wreck);
    sim.pathfinding_grid()->mark_obstacle(slot.x, slot.z, 3, 3);

    osc::sim::UnitCommand follow_up;
    follow_up.type = osc::sim::CommandType::Move;
    follow_up.target_pos = {95.5f, 10, 34.5f};
    sim.set_human_input_active(true);
    sim.route_player_command({clear->entity_id()}, follow_up, false, true);
    sim.set_human_input_active(false);
    bool visited_slot = false;
    for (int tick = 0; tick < 700 &&
         (!blocked->command_queue().empty() || !clear->command_queue().empty()); ++tick) {
        sim.tick();
        visited_slot |= std::hypot(clear->position().x - clear_slot.x,
                                   clear->position().z - clear_slot.z) < 1.5f;
    }
    CHECK(visited_slot);
    CHECK(blocked->command_queue().empty());
    CHECK(clear->command_queue().empty());
    CHECK(clear->position().x > 94);
    CHECK(std::hypot(blocked->position().x - slot.x, blocked->position().z - slot.z) > 0.6f);
}

TEST_CASE("A role line puts the toughest direct-fire units in front of lighter ones",
          "[role-formations][formation]") {
    const bool similar = GENERATE(false, true);
    CAPTURE(similar);
    World world(false);
    auto& sim = world.sim;
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    auto* light_a = world.make("tank", 25.5f, 30.5f);
    auto* heavy = world.make("tank", 25.5f, 34.5f);
    auto* light_b = world.make("tank", 25.5f, 38.5f);
    light_a->set_max_health(similar ? 3500 : 500);
    light_b->set_max_health(similar ? 3500 : 500);
    heavy->set_max_health(4000);
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {75.5f, 10, 34.5f};
    order.formation = osc::sim::kRoleLine;
    sim.route_command({light_a->entity_id(), heavy->entity_id(), light_b->entity_id()}, order,
                      true);
    for (const auto* unit : {light_a, heavy, light_b}) REQUIRE_FALSE(unit->command_queue().empty());
    const f32 front = heavy->command_queue().front().target_pos.x;
    for (const auto* unit : {light_a, light_b}) {
        const f32 x = unit->command_queue().front().target_pos.x;
        if (similar) CHECK(x == front);
        else CHECK(x < front);
    }
}

TEST_CASE("A role line ends facing a visible armed enemy unless a heading was dragged",
          "[role-formations][formation]") {
    const bool enemy = GENERATE(false, true);
    const bool dragged = GENERATE(false, true);
    CAPTURE(enemy, dragged);
    World world(false);
    auto& sim = world.sim;
    sim.add_army("ARMY_2", "ARMY_2");
    sim.build_intel_grids();
    sim.set_fog_of_war("none");
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    std::vector<Unit*> group{world.make("tank", 25.5f, 30.5f), world.make("tank", 25.5f, 34.5f)};
    for (auto* unit : group) {
        unit->set_max_health(100000);
        unit->set_health(100000);
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->max_range = 30;
        gun->damage = 1;
        unit->add_weapon(std::move(gun));
    }
    if (enemy) {
        auto foe = std::make_unique<Unit>();
        foe->set_army(1);
        foe->set_immobile(true);
        foe->set_position({75.5f, 10, 55.5f});
        foe->set_max_health(100000);
        foe->set_health(100000);
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->max_range = 30;
        gun->damage = 1;
        foe->add_weapon(std::move(gun));
        sim.entity_registry().register_entity(std::move(foe));
    }
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {75.5f, 10, 32.5f};
    order.formation = osc::sim::kRoleLine;
    if (dragged) {
        order.has_facing = true;
        order.facing = 1.5707963f; // east, the way it marches
    }
    sim.route_command({group[0]->entity_id(), group[1]->entity_id()}, order, true);
    for (int tick = 0; tick < 900 && (!group[0]->command_queue().empty() ||
                                      !group[1]->command_queue().empty()); ++tick) {
        sim.tick();
    }
    const f32 dx = std::abs(group[0]->position().x - group[1]->position().x);
    const f32 dz = std::abs(group[0]->position().z - group[1]->position().z);
    CAPTURE(dx, dz);
    CHECK(group[0]->command_queue().empty());
    CHECK(group[1]->command_queue().empty());
    // Marching east, the line stands north to south; facing the enemy to the south, east to west.
    if (enemy && !dragged) CHECK(dx > dz);
    else CHECK(dz > dx);
}

TEST_CASE("A factory holds its next order until the unit it built has left its skirt",
          "[factory][rolloff]") {
    const bool moho = GENERATE(false, true);
    CAPTURE(moho);
    World world(moho);
    auto& sim = world.sim;
    sim.set_victory_condition("sandbox");
    sim.begin_command_sources();
    sim.set_command_source(0, 0, true);
    auto* factory = world.make("tank", 40.5f, 40.5f);
    factory->set_immobile(true);
    factory->set_skirt(8, 8, -3.5f, -3.5f); // x and z 36.5 to 44.5
    auto* built = world.make("tank", 41.5f, 41.5f);
    built->set_creator_id(factory->entity_id());
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::BuildFactory;
    order.command_id = 77;
    order.rolloff_wait = 1;
    factory->push_command(order, true);
    REQUIRE_FALSE(factory->command_queue().empty());
    const auto start = built->position();
    int held = 0;
    for (int tick = 0; tick < 900 && !factory->command_queue().empty(); ++tick) {
        sim.tick();
        if (!factory->command_queue().empty()) ++held;
    }
    // Held for more than the one tick the roll-off wait lasts, until the unit moved out.
    CHECK(held >= 3);
    CHECK(held < 300);
    CHECK(factory->command_queue().empty());
    const auto at = built->position();
    CHECK((at.x != start.x || at.z != start.z));
}

TEST_CASE("Formation sweeps keep the fractional path that enters a blocked cell",
          "[role-formations][formation]") {
    World world(false);
    const auto* tank = world.make("tank", 10.1f, 20.98f);
    osc::sim::GroundOccupant post;
    post.caps = oc::kLand;
    post.rects = {{10, 21, 11, 22}};
    world.sim.occupy_ground(9998, post);
    CHECK_FALSE(osc::sim::formation_segment_clear(world.sim, *tank, tank->position(),
                                                  {20.1f, 10, 21.98f}));
}

TEST_CASE("An AI mover can pass an idle player unit without pushing it", "[formation]") {
    World world(false);
    auto& sim = world.sim;
    sim.add_army("ARMY_2", "ARMY_2");
    osc::sim::GameSetup setup;
    setup.options.set_bool("OpenSupComRoleFormations", true);
    sim.set_game_setup(std::move(setup));
    sim.set_victory_condition("sandbox");
    sim.begin_command_sources();
    sim.set_command_source(0, 0, true);
    auto* ai = world.make("tank", 25.5f, 30.5f);
    auto* player = world.make("tank", 42.5f, 30.5f);
    ai->set_army(1);
    for (auto* unit : {ai, player}) {
        unit->set_collision_shape({.type = osc::sim::CollisionShapeType::SPHERE, .sx = 0.8f});
    }
    World::move(*ai, 75.5f, 30.5f);
    bool touched = false;
    for (int tick = 0; tick < 500 && !ai->command_queue().empty(); ++tick) {
        sim.tick();
        const f32 dx = ai->position().x - player->position().x;
        const f32 dz = ai->position().z - player->position().z;
        touched |= dx * dx + dz * dz < 1.59f * 1.59f;
    }
    CHECK_FALSE(touched);
    CHECK(player->position().x == 42.5f);
    CHECK(player->position().z == 30.5f);
    CHECK(ai->command_queue().empty());
    CHECK(ai->position().x > 74);
}

namespace {

void queue_move(Unit& u, f32 x, f32 z) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Move;
    cmd.target_pos = {x, 10.0f, z};
    u.push_command(cmd, false);
}

f32 step_of(World& w, const Unit& u) {
    const osc::sim::Vector3 was = u.position();
    w.sim.tick();
    const f32 dx = u.position().x - was.x;
    const f32 dz = u.position().z - was.z;
    return std::sqrt(dx * dx + dz * dz);
}

i32 cell_z(const Unit& u) {
    return osc::sim::footprint_rect(u.footprint(), u.position().x, u.position().z).z0;
}

/// The thread runs in the next tick's Lua stage: that tick is T.
void move_from_thread(World& w, Unit& u) {
    u.add_command_cap("RULEUCC_Move");
    REQUIRE(w.state.do_string("function go() IssueMove({made}, {20.5, 10, 60.5}) end").ok());
    REQUIRE(w.state.do_string("ForkThread(go)").ok());
}

} // namespace

TEST_CASE("With Moho pathing an IssueMove from a Lua thread at tick T first steps along its path "
          "at T+3",
          "[moho_pathing][tick-phases]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    move_from_thread(w, tank);
    for (int t = 0; t < 3; ++t) {
        INFO("T+" << t);
        CHECK(step_of(w, tank) == 0.0f);
    }
    CHECK(step_of(w, tank) > 0.0f);
    CHECK(tank.position().z > 20.5f);
}

TEST_CASE("With Moho pathing off, an IssueMove from a Lua thread at tick T first steps at T+1",
          "[moho_pathing][tick-phases]") {
    World w(false);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    move_from_thread(w, tank);
    CHECK(step_of(w, tank) == 0.0f);
    CHECK(step_of(w, tank) > 0.0f);
    CHECK(tank.position().z > 20.5f);
}

TEST_CASE("With Moho pathing a two-point move chain slows for two ticks at the first point without "
          "stopping",
          "[moho_pathing][tick-phases]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    queue_move(tank, 20.5f, 40.5f);
    queue_move(tank, 20.5f, 70.5f);
    f32 into = 0.0f;
    for (int t = 0; t < 300 && cell_z(tank) != 40; ++t) {
        into = step_of(w, tank);
    }
    REQUIRE(cell_z(tank) == 40);
    REQUIRE(tank.command_queue().size() == 2);
    const f32 first = step_of(w, tank);
    CHECK(tank.command_queue().size() == 1);
    const f32 second = step_of(w, tank);
    const f32 on = step_of(w, tank);
    CHECK(first < into);
    CHECK(second < first);
    CHECK(second > 0.0f);
    CHECK(on > second);
}

TEST_CASE("With Moho pathing a unit walled in where it stands gives its move up four ticks "
          "after it is set, never moving",
          "[moho_pathing][tick-phases]") {
    World w(true);
    osc::sim::GroundOccupant box;
    box.caps = oc::kLand;
    box.rects = {{19, 19, 22, 20}, {19, 21, 22, 22}, {19, 20, 20, 21}, {21, 20, 22, 21}};
    w.sim.occupy_ground(9999, box);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    World::move(tank, 60.5f, 60.5f);
    for (int t = 1; t <= 4; ++t) {
        INFO("tick " << t);
        CHECK(step_of(w, tank) == 0.0f);
        CHECK(tank.command_queue().size() == 1);
    }
    CHECK(tank.navigator().moho_path().state() == osc::sim::path::PathNavigator::State::Failed);
    CHECK(step_of(w, tank) == 0.0f);
    CHECK(tank.command_queue().empty());
}

TEST_CASE("A group stacked on one point leaves it on a role formation move",
          "[role-formations][formation]") {
    World w(true);
    osc::sim::GameSetup setup;
    setup.scenario = "/maps/test/test_scenario.lua";
    setup.options.set_bool("OpenSupComRoleFormations", true);
    w.sim.set_game_setup(std::move(setup));
    w.sim.set_victory_condition("sandbox");
    std::vector<Unit*> members;
    std::vector<osc::u32> ids;
    for (int i = 0; i < 6; ++i) {
        members.push_back(w.make("tank", 40.5f, 40.5f));
        ids.push_back(members.back()->entity_id());
    }
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.formation = osc::sim::kRoleLine;
    order.target_pos = {95.5f, 10, 56.5f};
    order.has_facing = true;
    order.facing = 0;
    w.sim.route_command(ids, order, true);
    for (int tick = 0; tick < 1500; ++tick) {
        w.sim.tick();
        bool done = true;
        for (const auto* member : members) done &= member->command_queue().empty();
        if (done) break;
    }
    for (const auto* member : members) {
        CHECK(member->command_queue().empty());
        CHECK(member->position().x > 88);
    }
}
