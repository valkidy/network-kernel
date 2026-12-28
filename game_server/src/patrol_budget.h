#ifndef GAME_SERVER_PATROL_BUDGET_H_
#define GAME_SERVER_PATROL_BUDGET_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "game_server/src/spawn_sampling.h"
#include "kernel/public/kernel_types.h"

namespace network_example::game_server {

// Patrols paid for in points (R4 of the 2026-12-14 boss demo playtest).
//
// A point prices a squad, not a unit: the designer writes squad cards, each a
// fixed core plus a band of filler, and each player group earns points along
// an income curve that rises with level time. A group spends its points on the
// card it drew, once it can buy that card full. Everything else -- the ring,
// the route, the floor, the formation -- is the around_players patrol as it
// was. Pure, like patrol_allocation: the director hands it numbers.

// Level time is ticks; the income curve is authored per second, at this rate.
constexpr float kPatrolBudgetTicksPerSecond = 30.0f;

// One key point of the curve. Between two key points everything is linear;
// past the last one it holds.
struct PatrolIncomeKeypoint {
    std::uint64_t at_ticks = 0;
    // A lone player's income.
    float points_per_second = 0.0f;
    // And the points a lone player may have alive near them at once.
    float live_points = 0.0f;
};

// One `squad_cards:` entry: a core that always comes, and filler bought with
// what is left, up to its max.
struct PatrolSquadCard {
    std::string name;
    std::uint32_t weight = 1;
    // Level ticks before the card can be drawn.
    std::uint64_t from_ticks = 0;
    // min_count == max_count: the core is a fixed number of each.
    std::vector<SpawnCompositionEntry> core;
    float core_points = 0.0f;
    // entity_template_id zero is no filler.
    SpawnCompositionEntry fill;
    float fill_points_each = 0.0f;
    // Zero takes the patrol's formation_spacing_meters.
    float formation_spacing_meters = 0.0f;
};

// `point_budget:`.
struct PatrolPointBudgetConfig {
    std::vector<PatrolIncomeKeypoint> income;
    // A group's income and live points are the curve's times
    // 1 + extra_member_share x (members - 1).
    float extra_member_share = 0.5f;
    // What transfers may raise a group to, as a multiple of its own income
    // and live points.
    float transfer_cap = 2.0f;
    // Points one player may hold unspent. A group holds its members' sum.
    float bank_points = 0.0f;
    // Live points across every group this definition serves, over the sum
    // of the groups' own ceilings (which always applies). Zero is no further
    // bound. A group past its floor interval is held to neither.
    float max_live_points = 0.0f;
    // A group in combat earns this share of its income; the rest goes to the
    // groups that are not, evenly, and what none of them has room for is
    // stored.
    float combat_income_share = 0.5f;
    // A player counts as in combat until this long after they last stood in
    // a combat zone.
    std::uint32_t combat_exit_ticks = 300;
    // The store's ceiling. Zero stores nothing.
    float combat_store_points = 0.0f;
    // A group out of combat draws on the store at up to this share of its own
    // income, on top of it.
    float combat_release_share = 0.5f;
    std::vector<PatrolSquadCard> cards;
};

// A place where players are fighting something the mission set them, from
// the game rule (GameRuleDirector::patrol_combat_zones). Players within
// `radius` horizontally and `half_height` vertically of `center` are in it.
struct PatrolCombatZone {
    KernelVec3 center{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
    float half_height = 0.0f;
    // The share of income a group fighting here keeps; negative: the
    // budget's combat_income_share. Over 1 pays it more than out of a fight
    // (a boss fight past its charge, boss.after_charge.income_share).
    float income_share = -1.0f;
};

bool in_patrol_combat_zone(
    const std::vector<PatrolCombatZone>& zones,
    const KernelVec3& position);
// The share a player at `position` keeps: the largest income_share of the
// zones holding them; negative when none sets one (or none holds them).
float patrol_combat_zone_share(
    const std::vector<PatrolCombatZone>& zones,
    const KernelVec3& position);

// Empty when usable.
std::string validate_patrol_point_budget(const PatrolPointBudgetConfig& budget);

// The curve at `level_ticks`.
float patrol_income_per_tick(
    const PatrolPointBudgetConfig& budget,
    std::uint64_t level_ticks);
float patrol_live_points_at(
    const PatrolPointBudgetConfig& budget,
    std::uint64_t level_ticks);

// 1 + extra_member_share x (members - 1).
float patrol_group_scale(
    const PatrolPointBudgetConfig& budget,
    std::uint32_t members);

std::uint32_t patrol_card_core_count(const PatrolSquadCard& card);
// The agents a card with `fill` filler is, mounts included.
std::uint32_t patrol_card_agents(const PatrolSquadCard& card, std::uint32_t fill);
// Core and the least filler; core and the most.
float patrol_card_min_cost(const PatrolSquadCard& card);
float patrol_card_full_cost(const PatrolSquadCard& card);

// A card unlocked by `level_ticks` whose least cost is at most `max_cost`,
// by weight. Nullopt when none is.
std::optional<std::size_t> draw_patrol_card(
    const PatrolPointBudgetConfig& budget,
    std::uint64_t level_ticks,
    float max_cost,
    std::uint64_t* random_state);

// How much filler the card gets now. Full, unless the room left under the
// live ceiling (`room_points`), what the group can ever hold (`bank_points`)
// or the agents that may still spawn (`agent_room`) say less -- then as much
// as they allow. Nullopt when that is under the card's least, or when the
// group's points (`wallet`) do not cover it yet: a group waits until it can
// buy its card full rather than putting out the smallest squad it can afford.
std::optional<std::uint32_t> patrol_card_fill(
    const PatrolSquadCard& card,
    float wallet,
    float room_points,
    float bank_points,
    std::uint32_t agent_room);

// One player group's tick of income.
struct PatrolIncomeShare {
    // Its own income this tick: the curve times its group scale.
    float own = 0.0f;
    bool in_combat = false;
    // In combat: the share it keeps; negative is combat_income_share.
    float combat_share = -1.0f;
};

// What each group earns this tick, in the order given. Groups in combat keep
// combat_income_share of their own; what they give up is split evenly among
// the others, each up to transfer_cap times its own; what is left goes into
// `*stored`, up to combat_store_points, and is lost past that. The others then
// draw on the store, each up to combat_release_share of its own and still
// within transfer_cap.
std::vector<float> distribute_patrol_income(
    const PatrolPointBudgetConfig& budget,
    const std::vector<PatrolIncomeShare>& groups,
    float* stored);

}  // namespace network_example::game_server

#endif  // GAME_SERVER_PATROL_BUDGET_H_
