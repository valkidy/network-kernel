#ifndef GAME_SERVER_PATROL_DIRECTOR_H_
#define GAME_SERVER_PATROL_DIRECTOR_H_

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "game_server/src/agent_budget.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/patrol_budget.h"
#include "game_server/src/patrol_group_runtime.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/patrol_targeting.h"
#include "game_server/src/spawn_sampling.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace network_example::game_server {

// Which of the three questions a patrol definition answers, and how. They are
// separate axes rather than one mode enum because the answers are independent:
// a quick simulation setup wants a fixed cadence and an explicitly sized squad,
// and a paced encounter system wants accumulated pressure and a credit budget,
// but every mixture of those is a sensible thing to author.
enum class PatrolSpawnTrigger : std::uint8_t {
    // A countdown.
    kFixedInterval = 0,
    // `point_budget:`: each player group earns points on an income curve and
    // spends them on squad cards (patrol_budget.h). Only under kAroundPlayers;
    // it answers WHAT as well, so it takes no count, composition or tiers.
    kPointBudget = 1,
};

enum class PatrolCompositionMode : std::uint8_t {
    // Author a total and a per-template band: `count: 8-10` with
    // `[A: 2-8, B: 4-20]`. The bands are floors plus capacity, not a second
    // opinion about the total -- see draw_spawn_composition.
    kExplicitRanges = 0,
};

// WHERE. An authored area in world coordinates, or around whoever is playing.
enum class PatrolPlacementMode : std::uint8_t {
    kArea = 0,
    // Squads are aimed at groups of players: spawned on a ring around one, out
    // of the client's relevance, on a route that crosses where it stood. See
    // docs/PLAYER_TARGETED_PATROL_PLAN.md.
    kAroundPlayers = 1,
};

// `where: {mode: around_players, ...}`. Defaults are the plan's P0-revised
// numbers, not tuning anyone has played.
struct PatrolAroundPlayersConfig {
    // Spawn distance from the target. The floor sits past the kernel's 44 m
    // relevance exit plus half a squad, so a squad is never seen appearing.
    float ring_min_meters = 50.0f;
    float ring_max_meters = 60.0f;
    // How close the route must pass the target's spawn-time position. Under a
    // member's vision range the squad engages by default and the player has to
    // step aside; over it the squad only walks by.
    float pass_within_meters = 15.0f;
    // Spread around the bearing straight across from the start.
    float exit_spread_degrees = 30.0f;
    // Players this close to one another are one group.
    float group_radius_meters = 18.0f;
    // Live squads a group may hold, per member, rounded up.
    float groups_per_member = 1.0f;
    // Live squads across the definition, per player, rounded up. Replaces
    // max_live_groups, which is refused alongside this mode.
    float groups_per_player = 1.5f;
    // A group nothing has threatened for this long is served before anyone's
    // second squad. Zero is no floor.
    std::uint32_t floor_interval_ticks = 1800;
};

// One row of `squad_by_group_size:`: how big a squad is, and what it is made
// of, for a target group of this many players. A table rather than a formula
// because the mix has to change with the size -- the full warband's floors
// alone are six bodies, more than a lone player's squad.
struct PatrolSquadTier {
    std::uint32_t members_min = 1;
    // Zero is unbounded, and only the last tier may say it.
    std::uint32_t members_max = 0;
    std::uint32_t count_min = 1;
    std::uint32_t count_max = 1;
    std::vector<SpawnCompositionEntry> composition;
};

// One step of `stages:`: from this far into the level, squads come this often
// and this many may be alive at once. A stage only decides what spawns next;
// it never takes a living squad away.
struct PatrolStageConfig {
    // Level ticks, worked out at load from level_time_ticks and from_share.
    std::uint64_t from_ticks = 0;
    std::uint32_t interval_ticks = 0;
    // For a lone player. Multiplies groups_per_member and groups_per_player,
    // so larger parties scale as they do without stages.
    std::uint32_t live_squads = 1;
};

// One authored kind of patrol. The catalog holds a list of these; each one
// spawns squads on its own cadence, into its own area, out of its own mix.
struct PatrolDefinitionConfig {
    std::uint32_t id = 0;
    std::string name;
    PatrolPlacementMode placement = PatrolPlacementMode::kArea;
    // Read only under kArea.
    SpawnAreaConfig area;
    // Read only under kAroundPlayers.
    PatrolAroundPlayersConfig around_players;
    // Not a PRNG seed in the existing spawners, where it is a starting index
    // into a golden-angle sequence. Here it really is one: every draw a
    // definition makes is derived from this and the number of squads it has
    // spawned, so a definition replays identically and a test can name a
    // squad's size before it exists.
    std::uint32_t seed = 1;

    PatrolSpawnTrigger trigger = PatrolSpawnTrigger::kFixedInterval;
    // Read only under kPointBudget.
    PatrolPointBudgetConfig point_budget;
    // With stages, the first stage's.
    std::uint32_t interval_ticks = 900;
    // Empty is one interval and one ceiling for the whole level. Only under
    // kAroundPlayers: a level's clock starts with its players.
    std::vector<PatrolStageConfig> stages;
    // Squads alive at once. A squad that has walked its route out still counts
    // until something despawns it, which nothing does yet.
    std::uint32_t max_live_groups = 1;

    PatrolCompositionMode composition_mode = PatrolCompositionMode::kExplicitRanges;
    // With tiers, these are the smallest and largest squad across all of them,
    // so a budget check against count_max stays an upper bound; composition
    // is then empty and each tier carries its own.
    std::uint32_t count_min = 1;
    std::uint32_t count_max = 1;
    std::vector<SpawnCompositionEntry> composition;
    // Empty unless authored, and only authorable under kAroundPlayers: a squad
    // sized by its target group needs a target group.
    std::vector<PatrolSquadTier> squad_tiers;

    float formation_spacing_meters = 1.5f;
    PatrolGroupTuning group{};

    // How far a route may walk relative to the straight line between its ends.
    // The bench measured 1.01 median on rolling ground and 1.23 on a walled
    // level, against a worst case of 18.10 -- so this is not about typical
    // routes, it is about refusing the pair that would have a squad spend its
    // whole life walking round one wall. Ignored without a navmesh, where every
    // route is the straight line.
    float max_detour_ratio = 4.0f;
    // Start/end pairs to try before giving up for this interval. A rectangle
    // that is mostly unwalkable will fail some draws; one that is entirely
    // unwalkable should give up rather than search forever.
    std::uint32_t route_attempts = 8;

    // A squad that has walked its route out is finished, and finished squads
    // are what a one-shot route leaves behind. Retiring them is not an
    // optimisation: without it a definition's live ceiling fills with squads
    // standing at the far end of their route and never spawns again.
    //
    // The linger is so that a squad does not vanish in front of whoever walked
    // it down. Zero retires on the tick it finishes.
    std::uint32_t despawn_linger_ticks = 300;
    // Retire early when the nearest player is further away than this, finished
    // or not. Zero leaves a squad walking its route however far from anyone it
    // gets, which is what to author when the patrol is the point rather than
    // the encounter. Never applies to a squad that is fighting.
    float despawn_distance_meters = 0.0f;
};

// A ceiling across every definition, which is the one thing per-definition
// ceilings cannot express: three definitions of four squads each are twelve
// squads, and nothing but this notices. Zero is unbounded.
struct PatrolBudgetConfig {
    std::uint32_t max_live_agents = 0;
};

// Rejects a definition that cannot be satisfied, with a sentence saying why.
// Empty means usable. Called at load, so an unsatisfiable patrol is a catalog
// that does not load rather than a squad that quietly comes out the wrong size.
std::string validate_patrol_definition(const PatrolDefinitionConfig& definition);

// Which stage holds `level_ticks` into the level; the last one whatever the
// time under `force_last`. Zero when the definition has none.
std::size_t patrol_stage_at(
    const PatrolDefinitionConfig& definition,
    std::uint64_t level_ticks,
    bool force_last);

// Where each member of a squad of `count` stands, relative to the squad, in the
// squad's own frame: +X is the direction of travel.
std::vector<KernelVec3> formation_offsets(std::uint32_t count, float spacing);

// Spawns squads and hands them to the group runtime.
//
// It lives here rather than on a director entity in the world because a patrol
// is gameplay: the kernel owns entity storage and validated mutation, and knows
// nothing about squads. Everything below runs on the public server API.
class PatrolDirector {
public:
    // `playable_bounds` clips around_players spawns; unauthored, they are
    // clipped to the navmesh's own extent when there is one.
    explicit PatrolDirector(
        std::vector<PatrolDefinitionConfig> definitions = {},
        PatrolBudgetConfig budget = {},
        PlayableBoundsConfig playable_bounds = {});

    // Runs before the agent list is resynced, so that the entities it creates
    // are discovered on the same tick their squad is. The other order drops
    // every new member the moment the group runtime looks for it.
    // `navigation` may be null, or loaded from a catalog that authored no
    // navmesh, in which case a route is the straight chord between two points
    // in the area -- exactly a pathed route on flat ground, and wrong anywhere
    // else. See //game_server:patrol_nav_bench.
    // `actors` is this tick's actor snapshot, taken once by the caller. The
    // retirement pass reads player positions out of it; it used to run its own
    // full actor query once per live squad, so the cost of retiring scaled with
    // squads times entities for a rule that only ever needs the nearest player.
    // `agent_budget` is the server-wide ceiling, which may be null: a squad is
    // admitted only if its largest draw fits, and spends that much.
    // `force_last_stage` puts every staged definition in its last stage,
    // whatever the time (GameRuleDirector::patrols_at_last_stage).
    // `combat_zones` are where the mission has players fighting
    // (GameRuleDirector::patrol_combat_zones); a point-budget group in one
    // earns less. Null is none.
    void tick(
        KernelHandle* kernel,
        PatrolGroupRuntime* groups,
        const PatrolNavigation* navigation,
        const ActorStateView& actors,
        AgentBudget* agent_budget = nullptr,
        bool force_last_stage = false,
        const std::vector<PatrolCombatZone>* combat_zones = nullptr);

    const std::vector<PatrolDefinitionConfig>& definitions() const;
    // Squads spawned since the server started, across all definitions. The
    // draws are derived from it, so it is also what makes them replayable.
    std::uint32_t spawned_group_count() const;
    // Controller specs for agents spawned since the last call, handed over
    // once; see SpawnedControllerSpec.
    std::vector<SpawnedControllerSpec> take_spawned_controllers();
    std::uint32_t retired_group_count() const;
    // Spawns abandoned because no start/end pair in the area produced an
    // acceptable route. Worth watching: a definition whose area is mostly
    // unwalkable reports it here rather than by quietly never spawning.
    std::uint32_t route_failure_count() const;

    // A point-budget definition's books, for tests and the minute log.
    struct BudgetTotals {
        // Earned by every group, after combat shares and transfers.
        double earned = 0.0;
        // Spent on squads, and what of that has since died, been retired, or
        // is still out.
        double spent = 0.0;
        double killed = 0.0;
        double retired = 0.0;
        double live = 0.0;
        // Unspent across players, and in the combat store.
        double banked = 0.0;
        double stored = 0.0;
    };
    // Zeroes for a definition that is not point-budget, or an unknown id.
    BudgetTotals budget_totals(std::uint32_t definition_id) const;

private:
    // One living player, as a point-budget definition keeps them.
    struct BudgetPlayer {
        float wallet = 0.0f;
        bool seen_in_combat = false;
        std::uint64_t last_combat_tick = 0;
        // The zone's income_share when last seen in one; negative: the
        // budget's own.
        float combat_share = -1.0f;
        // The card this player's group saves for, when they lead it (lowest
        // net id); -1 is none drawn yet.
        std::int32_t next_card = -1;
        // Cards drawn for them: their draws are derived from it.
        std::uint32_t draws = 0;
        bool touched = false;
    };
    // A squad a point-budget definition paid for.
    struct BudgetSquad {
        float points_per_member = 0.0f;
        std::size_t members = 0;
    };
    struct BudgetRuntime {
        // Ordered, so iteration and so every draw is deterministic.
        std::map<std::uint32_t, BudgetPlayer> players;
        std::map<std::uint32_t, BudgetSquad> squads;
        float stored = 0.0f;
        BudgetTotals totals;
        std::uint64_t next_report_ticks = 0;
    };

    struct DefinitionRuntime {
        std::uint32_t ticks_until_spawn = 0;
        // Into the definition's stages.
        std::size_t stage = 0;
        std::uint32_t spawn_ordinal = 0;
        // around_players only. Who has had a squad near them lately, measured
        // at this definition's own ring.
        PlayerThreatTracker threats;
        // After a ring draw that found no route, so a floor that cannot be
        // served does not retry, and warn, every tick.
        std::uint32_t ticks_until_retry = 0;
        // kPointBudget only.
        BudgetRuntime budget;
    };

    void retire_finished_patrols(
        KernelHandle* kernel,
        PatrolGroupRuntime* groups,
        const ActorStateView& actors);

    bool spawn_patrol(
        KernelHandle* kernel,
        PatrolGroupRuntime* groups,
        const PatrolNavigation* navigation,
        const PatrolDefinitionConfig& definition,
        DefinitionRuntime* runtime);

    // Moves a staged definition to the stage the level is in now.
    void update_stage(
        const PatrolDefinitionConfig& definition,
        bool force_last_stage,
        DefinitionRuntime* runtime);

    // One around_players definition's tick: record who is threatened, choose
    // a group, and spawn at most one squad for it. Returns the agents the
    // squad may cost, zero when nothing spawned.
    std::uint32_t tick_around_players(
        KernelHandle* kernel,
        PatrolGroupRuntime* groups,
        const PatrolNavigation* navigation,
        const std::vector<TargetPlayer>& players,
        const std::vector<KernelVec3>& squad_cursors,
        std::uint32_t agent_room,
        const PatrolDefinitionConfig& definition,
        DefinitionRuntime* runtime);

    // One point-budget definition's tick: pay every group, then spend at
    // most one group's points on its card. Returns the agents spawned.
    std::uint32_t tick_point_budget(
        KernelHandle* kernel,
        PatrolGroupRuntime* groups,
        const PatrolNavigation* navigation,
        const std::vector<TargetPlayer>& players,
        const std::vector<KernelVec3>& squad_cursors,
        std::uint32_t agent_room,
        const std::vector<PatrolCombatZone>& combat_zones,
        const PatrolDefinitionConfig& definition,
        DefinitionRuntime* runtime);

    // Squads that lost members since last tick, or are gone: their points
    // move from live to killed.
    void settle_budget_squads(
        const PatrolGroupRuntime& groups,
        BudgetRuntime* budget);

    // The member spawns and the group, once a route exists. Shared by both
    // placements so a squad is a squad however its start was chosen.
    bool place_squad(
        KernelHandle* kernel,
        PatrolGroupRuntime* groups,
        const PatrolDefinitionConfig& definition,
        const std::vector<SpawnCompositionEntry>& composition,
        const std::vector<std::uint32_t>& drawn,
        std::uint32_t count,
        const KernelVec3& route_start,
        std::vector<KernelVec3> waypoints,
        DefinitionRuntime* runtime,
        // Zero takes the definition's.
        float spacing_meters = 0.0f);

    // place_squad's group id, zero for none: the point budget needs to know
    // which squad it paid for.
    std::uint32_t last_placed_group_id_ = 0;

    std::vector<PatrolDefinitionConfig> definitions_;
    PatrolBudgetConfig budget_;
    PlayableBoundsConfig playable_bounds_;
    std::vector<DefinitionRuntime> runtimes_;
    // Director ticks since construction: the clock threat records are kept
    // in.
    std::uint64_t tick_ = 0;
    // Ticks since the first living player was seen in this level: what stages
    // go by. The director is built with its level, so playing the level again
    // starts over, and time spent loaded but empty does not count.
    std::uint64_t level_ticks_ = 0;
    bool level_started_ = false;
    // Said once: an around_players squad with no bounds at all can start
    // off the map.
    bool warned_unbounded_ = false;
    std::uint32_t spawned_group_count_ = 0;
    std::vector<SpawnedControllerSpec> spawned_controllers_;
    std::uint32_t retired_group_count_ = 0;
    std::uint32_t route_failure_count_ = 0;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_PATROL_DIRECTOR_H_
