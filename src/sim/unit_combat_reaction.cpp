#include "sim/unit.hpp"

#include "map/pathfinder.hpp"
#include "map/pathfinding_grid.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/weapon.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <tuple>
#include <vector>

namespace osc::sim {

namespace {

constexpr u32 ticks(f64 seconds) {
    return static_cast<u32>(seconds / SimState::SECONDS_PER_TICK);
}

// Timing and health thresholds come from BAR's Fight Back, Take Cover and
// Insist. Distances use the scale of this unit's footprint and tactical scan.
constexpr u32 kRepeatWindow = ticks(15);
constexpr u32 kHitWindow = ticks(5);
constexpr u32 kGiveUpFighting = ticks(5);
constexpr u32 kQuietTime = ticks(10);
constexpr u32 kRecheckCover = ticks(1);
constexpr u32 kReactionLimit = ticks(60);
constexpr u8 kFirmRepeats = 3;
constexpr u8 kHitsToReact = 2;
constexpr f32 kDamageToReact = 0.04f;
constexpr f32 kMinimumHealth = 0.25f;

f32 distance_squared(const Vector3& first, const Vector3& second) {
    const f32 dx = first.x - second.x;
    const f32 dz = first.z - second.z;
    return dx * dx + dz * dz;
}

bool combat_unit(const Unit& unit) {
    return !unit.destroyed() && !unit.is_dying() && !unit.is_being_built() &&
           !unit.is_stunned() && unit.parent_entity_id() == 0 &&
           unit.health() >= unit.max_health() * kMinimumHealth &&
           !unit.has_category("ENGINEER") && !unit.has_category("COMMAND") &&
           !unit.has_category("SUBCOMMANDER") && !unit.has_category("SACU_BEHAVIOR") &&
           std::any_of(unit.weapons().begin(), unit.weapons().end(), [](const auto& gun) {
               return gun->enabled && gun->is_standoff_weapon();
           });
}

bool can_answer(const Unit& unit, const Entity& attacker, const SimState& sim) {
    if (!attacker.is_unit() || !sim.is_enemy(unit.army(), attacker.army()) ||
        static_cast<const Unit&>(attacker).is_dying() ||
        !(sim.recon_of(attacker, static_cast<u32>(unit.army())) &
          (SimState::kReconLOS | SimState::kReconOmni))) {
        return false;
    }
    return std::any_of(unit.weapons().begin(), unit.weapons().end(), [&](const auto& gun) {
        return gun->enabled && gun->is_standoff_weapon() &&
               gun->in_firing_range(unit, attacker) && gun->can_target(unit, attacker, &sim);
    });
}

// A player's units react to fire, and so does any unit with no order at all: an
// AI's pooled unit would otherwise stand where it is shot at out of its own reach.
bool reacts_to_fire(const Unit& unit, const SimState& sim) {
    return sim.army_has_player(unit.army()) || unit.command_queue().empty();
}

bool can_seek_cover(const Unit& unit) {
    return unit.is_mobile() && !unit.immobile() && !unit.is_air_unit() &&
           !unit.is_cloaked() && unit.fire_state() != 2;
}

struct Cover {
    u32 provider;
    Vector3 position;
    int priority;
    f32 distance_sq;
};

std::optional<Cover> find_cover(const Unit& unit, const SimContext& ctx) {
    std::vector<Cover> choices;
    const Vector3 origin = unit.position();
    ctx.registry.for_each_unit([&](const Entity& entity) {
        const auto& other = static_cast<const Unit&>(entity);
        if (&other == &unit || other.army() != unit.army() || other.destroyed() ||
            other.is_dying() || other.is_being_built()) {
            return;
        }
        const Entity* shield = ctx.registry.find(other.shield_entity_id());
        const f32 sq = distance_squared(origin, other.position());
        int priority = 0;
        f32 radius = 0;
        if (shield && shield->is_shield() && !shield->destroyed()) {
            const auto& bubble = static_cast<const Shield&>(*shield);
            if (bubble.is_on && bubble.shield_type != "Personal") radius = bubble.size;
        }
        if (radius <= 0) {
            priority = 1;
            for (const char* sense : {"Jammer", "RadarStealthField", "SonarStealthField"}) {
                if (other.is_intel_enabled(sense))
                    radius = std::max(radius, other.get_intel_radius(sense));
            }
        }
        Vector3 destination = other.position();
        if (radius > 0) {
            // Aim halfway inside the field, or stay in place if sheltered.
            const f32 distance = std::sqrt(sq);
            const f32 depth = radius * 0.5f;
            if (distance <= depth) {
                destination = origin;
            } else {
                destination.x += (origin.x - destination.x) * depth / distance;
                destination.z += (origin.z - destination.z) * depth / distance;
            }
        } else if (other.has_category("FACTORY")) {
            priority = 2;
            // Two metres of ground clear of the factory, whatever the path grid's cell.
            const f32 clearance = 2.0f;
            const f32 distance = std::sqrt(sq);
            if (distance > 0) {
                const f32 near_edge =
                    0.5f * std::max(other.footprint_size_x(), other.footprint_size_z()) + clearance;
                destination.x += (origin.x - destination.x) * near_edge / distance;
                destination.z += (origin.z - destination.z) * near_edge / distance;
            }
        } else {
            return;
        }
        choices.push_back({other.entity_id(), destination, priority, sq});
    });
    std::sort(choices.begin(), choices.end(), [](const Cover& left, const Cover& right) {
        return std::tie(left.priority, left.distance_sq, left.provider) <
               std::tie(right.priority, right.distance_sq, right.provider);
    });
    for (const Cover& cover : choices) {
        const auto& at = cover.position;
        if (ctx.sim->moho_pathing() && unit.footprint_class() >= 0 &&
            ctx.sim->footprint_fits_at(unit.footprint(), at.x, at.z) == 0) {
            continue;
        }
        const auto* pathfinder = ctx.sim->pathfinder();
        if (!pathfinder || pathfinder->reachable(origin.x, origin.z, at.x, at.z, unit.layer(),
                                                  unit.naval_draft(),
                                                  unit.is_amphibious() || unit.is_hover())) {
            return cover;
        }
    }
    return std::nullopt;
}

} // namespace

void Unit::clear_combat_tactics() {
    if (reaction_.mode == CombatResponse::Mode::TakeCover) release_navigator();
    insistence_ = {};
    reaction_ = {};
    retaliation_hits_ = {};
    cover_hits_ = {};
}

void Unit::observe_player_order(const UnitCommand& command, u32 tick, bool replace_queue) {
    if (command.type == CommandType::Stop) {
        clear_combat_tactics();
        return;
    }
    if (!replace_queue || command.factory) return;
    switch (command.type) {
    case CommandType::Move:
    case CommandType::AggressiveMove:
    case CommandType::Patrol:
    case CommandType::Attack:
    case CommandType::Guard:
        break;
    default:
        clear_combat_tactics();
        return;
    }
    if (insistence_.order == command.command_id && command.command_id != 0) return;

    const f32 near = std::max(footprint_size_x(), footprint_size_z()) +
                     std::max(0.0f, guard_scan_radius_);
    const bool same = insistence_.count != 0 && insistence_.type == command.type &&
                      insistence_.target == command.target_id &&
                      distance_squared(insistence_.position, command.target_pos) <= near * near &&
                      (insistence_.count >= kFirmRepeats ||
                       tick - insistence_.first_tick <= kRepeatWindow);
    if (!same) {
        clear_combat_tactics();
        insistence_.first_tick = tick;
    }
    insistence_.type = command.type;
    insistence_.target = command.target_id;
    insistence_.position = command.target_pos;
    insistence_.order = command.command_id;
    if (insistence_.count < kFirmRepeats) ++insistence_.count;
}

void Unit::observe_combat_hit(const Entity& attacker, f32 loss, const SimState& sim) {
    if (!sim.combat_reactions_enabled() || !reacts_to_fire(*this, sim) ||
        !sim.is_enemy(army(), attacker.army()) || !combat_unit(*this) || loss <= 0 ||
        insistence_.count >= kFirmRepeats) {
        return;
    }
    const u32 now = sim.tick_count();
    if (reaction_.mode != CombatResponse::Mode::None) {
        reaction_.last_hit = now;
        reaction_.attacker = attacker.entity_id();
        return;
    }

    const bool answer = fire_state_ != 1 && can_answer(*this, attacker, sim);
    if (!answer && !can_seek_cover(*this)) return;
    auto& hit = answer ? retaliation_hits_ : cover_hits_;
    const u32 source = answer ? attacker.entity_id() : 0;
    if (!hit.count || hit.attacker != source || now - hit.first > kHitWindow)
        hit = {.attacker = source, .first = now};
    hit.damage += loss;
    if (hit.count < kHitsToReact) ++hit.count;
    if (hit.count < kHitsToReact || hit.damage < max_health() * kDamageToReact) return;

    reaction_ = {
        .mode = answer ? CombatResponse::Mode::FightBack : CombatResponse::Mode::TakeCover,
        .target = source,
        .attacker = attacker.entity_id(),
        .started = now,
        .last_hit = now,
    };
    retaliation_hits_ = {};
    cover_hits_ = {};
}

bool Unit::tick_combat_reaction(SimContext& ctx) {
    if (command_queue_.empty()) insistence_ = {};
    if (reaction_.mode == CombatResponse::Mode::None) return false;
    if (formation_yield_for_ != 0) {
        formation_yield_for_ = 0;
        formation_yield_order_ = 0;
        release_navigator();
    }
    const auto finish = [&] {
        if (reaction_.mode == CombatResponse::Mode::TakeCover) release_navigator();
        reaction_ = {};
        return false;
    };
    const u32 now = ctx.sim->tick_count();
    if (!reacts_to_fire(*this, *ctx.sim) || !combat_unit(*this) ||
        insistence_.count >= kFirmRepeats || now - reaction_.started >= kReactionLimit) {
        return finish();
    }
    if (reaction_.mode == CombatResponse::Mode::FightBack) {
        if (fire_state_ == 1) return finish();
        const Entity* target = ctx.registry.find(reaction_.target);
        if (!target || target->destroyed() ||
            (target->is_unit() && static_cast<const Unit&>(*target).is_dying())) {
            return finish();
        }
        const bool answer = can_answer(*this, *target, *ctx.sim);
        if (answer) reaction_.last_answer = now;
        const u32 last = std::max(reaction_.started, reaction_.last_answer);
        if (!answer && now - last >= kGiveUpFighting) return finish();
        // Aircraft keep their flight task while their weapons answer. The
        // extra target never gives a unit an order to chase.
        return !is_air_unit();
    }

    if (!can_seek_cover(*this) || now - reaction_.last_hit >= kQuietTime) return finish();
    const Entity* provider = ctx.registry.find(reaction_.target);
    if (!provider || provider->destroyed() || provider->army() != army() ||
        now - reaction_.cover_checked >= kRecheckCover) {
        const auto cover = find_cover(*this, ctx);
        if (!cover) return finish();
        reaction_.cover_checked = now;
        const f32 near = std::max(footprint_size_x(), footprint_size_z());
        if (cover->provider != reaction_.target ||
            distance_squared(cover->position, reaction_.position) > near * near) {
            release_navigator();
            reaction_.target = cover->provider;
            reaction_.position = cover->position;
            set_path_goal(reaction_.position, ctx);
        }
    }
    if (navigator_.status() == Navigator::Status::WaitingForPath) {
        set_path_goal(reaction_.position, ctx);
    }
    if (navigator_.busy()) nav_update();
    return true;
}

u32 Unit::retaliation_target() const {
    return reaction_.mode == CombatResponse::Mode::FightBack && fire_state_ != 1 &&
                   insistence_.count < kFirmRepeats
        ? reaction_.target : 0;
}

u32 Unit::formation_threat() const {
    return accepts_formation_fire() && reaction_.mode != CombatResponse::Mode::None
               ? reaction_.attacker : 0;
}

bool Unit::accepts_formation_fire() const {
    return fire_state_ != 1 && insistence_.count < kFirmRepeats;
}

void Unit::fingerprint_combat_tactics(Fnv& fingerprint) const {
    const auto position = [&](const Vector3& at) {
        fingerprint.mix_f32(at.x);
        fingerprint.mix_f32(at.y);
        fingerprint.mix_f32(at.z);
    };
    fingerprint.mix(static_cast<u32>(insistence_.type));
    position(insistence_.position);
    fingerprint.mix(insistence_.target);
    fingerprint.mix(insistence_.order);
    fingerprint.mix(insistence_.first_tick);
    fingerprint.mix(insistence_.count);
    for (const auto* hit : {&retaliation_hits_, &cover_hits_}) {
        fingerprint.mix(hit->attacker);
        fingerprint.mix(hit->first);
        fingerprint.mix_f32(hit->damage);
        fingerprint.mix(hit->count);
    }
    fingerprint.mix(static_cast<u32>(reaction_.mode));
    fingerprint.mix(reaction_.target);
    fingerprint.mix(reaction_.attacker);
    fingerprint.mix(reaction_.started);
    fingerprint.mix(reaction_.last_hit);
    fingerprint.mix(reaction_.last_answer);
    fingerprint.mix(reaction_.cover_checked);
    position(reaction_.position);
}

} // namespace osc::sim
