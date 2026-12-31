#ifndef GAME_SERVER_GAME_RULE_DIRECTOR_H_
#define GAME_SERVER_GAME_RULE_DIRECTOR_H_

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "game_server/src/agent_budget.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/patrol_budget.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/scene_bounds.h"
#include "game_server/src/spawn_sampling.h"
#include "game_server/src/spawner_director.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace network_example::game_server {

enum class GameRuleConditionType : std::uint8_t {
    kGroupEliminated = 0,
    kPlayerCountAtLeast = 1,
    // Someone activated a member of the node's group (an altar).
    kGroupActivated = 2,
    // condition_count ticks have passed since the node opened.
    kCountdown = 3,
};

enum class GameRuleNodeState : std::uint8_t {
    kInactive = 0,
    kActive = 1,
    kCompleted = 2,
};

enum class GameRuleStatus : std::uint8_t {
    kRunning = 0,
    kCompleted = 1,
    kFailed = 2,
};

// What activating a node spawns. One group per node at most, which is what the
// authoring allows.
// spawn_group.at: one way to find a spawn's place on a generated map, read
// when the map is made (scene_table.cc place_level_content) and written into
// position. Alternatives are tried in order; the first that the map has wins.
struct GameRuleSpawnAnchor {
    enum class Kind : std::uint8_t {
        // The index-th place a stamp site option tagged `site` put on the
        // map, in the order the stamps were placed.
        kSite,
        // The canopy platform of `layer` nearest (x, z), on its deck.
        kCanopy,
        // The ground at (x, z).
        kGround,
    };
    Kind kind = Kind::kGround;
    std::string site;
    std::uint32_t index = 0;
    // kSite: the place on the stamp of this point of the map's `stamps.group`,
    // instead of site and index, which count in no order a scene can rely on.
    std::string point;
    std::uint8_t layer = 1;
    float x = 0.0f;
    float z = 0.0f;
};

struct GameRuleSpawnEffectConfig {
    std::uint32_t group_id = 0;
    std::uint32_t count = 0;
    std::uint32_t entity_template_id = 0;
    KernelVec3 position{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
    std::uint32_t seed = 1;
    // Non-empty: position is the map's, found from these (see above).
    std::vector<GameRuleSpawnAnchor> at;
    // Handed to every member it spawns. The director only reports it:
    // following a route is the agent runtime's business, and turning
    // waypoints into a walkable path needs the navmesh, which the runtime owns.
    AgentControllerSpec controller;
    // Non-zero: every member arrives on one of these. Both are in the group.
    std::uint32_t mount_template_id = 0;
};

// Enemies sent at the players while a node is being held or counted down:
// spawned on walkable ground in a ring around one of them, locked onto them.
struct GameRuleAssaultConfig {
    bool authored = false;
    std::uint32_t interval_ticks = 0;
    // Live members near a player; one left far behind no longer counts.
    std::uint32_t max_live = 0;
    float ring_min_meters = 0.0f;
    float ring_max_meters = 0.0f;
    std::uint32_t count_min = 0;
    std::uint32_t count_max = 0;
    std::uint32_t seed = 1;
    std::vector<SpawnCompositionEntry> composition;
    // `portal:` an on_request carrier template (the reinforcement portal).
    // Set, each wave is a door opened where the wave would have appeared,
    // facing its target, which puts the wave out after its warning and then
    // closes. Zero: the wave appears on the spot, as before.
    std::string portal_ref;
    std::uint32_t portal_template_id = 0;
};

// `boss.after_charge.income_share`: once the charge is done and the boss is
// still out, the patrol_combat zone pays this share of income instead of the
// patrol budget's combat_income_share: `start`, plus `step` every
// `every_ticks`, up to `max` (over 1 is more than a group out of a fight).
struct GameRuleIncomeRampConfig {
    bool authored = false;
    float start = 0.5f;
    float step = 0.0f;
    std::uint32_t every_ticks = 0;
    float max = 0.5f;
};

// `boss:` on a group_activated node with a hold (R3, the king altar; reworked
// 2026-12-22 to ROR2's rules). Lighting the altar also brings out one of
// entity_template_id, distance_meters from it on the far side from the
// players, and starts the hold (the charge). The charge alone opens the way
// home: the rule counts the node done for that once its hold is complete,
// whatever the boss is doing. The node itself stays active -- its fight, its
// timer and the pressure after the charge go on -- until the boss is dead or
// time_limit_ticks have passed since the lighting (then he leaves: removed,
// not defeated). A boss killed before the charge is done leaves the hold to
// finish all the same.
struct GameRuleBossConfig {
    // 0: the node has no boss.
    std::uint32_t entity_template_id = 0;
    float distance_meters = 0.0f;
    std::uint32_t time_limit_ticks = 0;
    // The patrol_combat zone while the fight is on: the hold centre, this far
    // or the hold's own radius, whichever is wider. A boss fight drags the
    // players further than the hold.
    float combat_radius = 0.0f;
    // `must_defeat: true` (Defeat the King): the mission is failed unless the
    // boss is dead when the party goes home.
    bool must_defeat = false;
    // `exit_gate: {distance}`: the way home stands this far from the altar
    // (towards the map's middle), not on an exit stamp. Placed with the map
    // (scene_table.cc). Negative: not authored.
    float exit_gate_distance_meters = -1.0f;
    // `after_charge:` the pressure on a party that stays to fight once the
    // charge is done: the patrols' income climbs back, and doors open.
    GameRuleIncomeRampConfig after_charge_income;
    // Its first wave comes interval_ticks after the charge is done; its open
    // doors close when the fight ends.
    GameRuleAssaultConfig after_charge_assault;
};

// How an activated altar is unlocked (docs: ALTAR_ADJUSTMENT_PLAN 4). Which one
// a node has follows from what it authors; see GameRuleNodeConfig::unlock.
enum class GameRuleUnlockType : std::uint8_t {
    // Nothing more to do: activating it is enough.
    kInstant = 0,
    // Stay in its circle until the time is up; out of it the time stops.
    kHold = 1,
    // Kill the guards that come out for it, all of them.
    kGuards = 2,
    // Wait: the time runs from the lighting whoever stays or leaves.
    kWait = 3,
};

struct GameRuleGuardEntry {
    std::string entity_template_ref;
    std::uint32_t entity_template_id = 0;
    std::uint32_t count = 0;
    // The template's, read when it is resolved: progress counts a guard not
    // out yet at full health.
    std::uint32_t max_hp = 0;
};

// `unlock: {type: guards, squad}`: a squad that comes out once, whole, when
// the altar is lit -- however long it has to wait for room in the agent budget
// -- and is never topped up. One that leaves the altar (or falls off its deck)
// for return_ticks is put back beside it, so no altar is stuck on a guard
// nobody can reach.
struct GameRuleGuardsConfig {
    std::vector<GameRuleGuardEntry> members;
    // `kind: mage`: what a client shows them as before any is out, whatever
    // the variants among them. kind_id is its hash
    // (GAME_SERVER_GUARD_KIND_*); 0: not authored.
    std::string kind;
    std::uint32_t kind_id = 0;
    // As an assault's: an on_request carrier. Zero: they appear on the spot.
    std::string portal_ref;
    std::uint32_t portal_template_id = 0;
    // From the altar.
    float ring_min_meters = 8.0f;
    float ring_max_meters = 14.0f;
    // Further than this is away; on a canopy so is off the deck's height.
    float leash_meters = 30.0f;
    std::uint32_t return_ticks = 300;
    std::uint32_t seed = 1;

    bool authored() const { return !members.empty(); }
};

enum class GameRuleRewardType : std::uint8_t {
    kNone = 0,
    // World items beside the altar, how many by the party's size.
    kItems = 1,
    // The king's altar and every altar still to do are marked, for everyone.
    kReveal = 2,
};

struct GameRuleRewardConfig {
    GameRuleRewardType type = GameRuleRewardType::kNone;
    std::string item_ref;
    std::uint32_t item_template_id = 0;
    // A staff: it keeps the map-weapon drop tag and goes back with the level.
    bool is_weapon = false;
    // For 1, 2, 3 and 4 players in the level when it is given.
    std::array<std::uint32_t, 4> count_by_players{1u, 1u, 1u, 1u};
};

// What an altar is for, as a client tells altars apart.
enum class GameRuleAltarFunction : std::uint8_t {
    kNone = 0,
    kStaff = 1,
    // Any other item: the healing potions.
    kSupplies = 2,
    kReveal = 3,
};

struct GameRuleNodeConfig {
    std::uint32_t node_id = 0;
    GameRuleConditionType condition_type =
        GameRuleConditionType::kGroupEliminated;
    std::uint32_t condition_group_id = 0;
    std::uint32_t condition_count = 0;
    std::vector<std::uint32_t> next_node_ids;
    bool has_spawn_effect = false;
    GameRuleSpawnEffectConfig spawn;
    // kGroupActivated only. Non-zero: activation starts this many ticks, which
    // run only while a living player is within hold_radius of the hold
    // centre, spawn.position + hold_offset, and the node completes when they
    // are up.
    std::uint32_t hold_ticks = 0;
    float hold_radius = 0.0f;
    KernelVec3 hold_offset{0.0f, 0.0f, 0.0f};
    // Placed on a canopy platform (spawn_group.at, by the map): the hold also
    // wants the player within kCanopyHoldHeightMeters of the centre's height,
    // so one knocked off the deck is out of it. On the ground a player far
    // above it (kGroundHoldHeightMeters) is on a deck over it, and not in it.
    bool hold_on_canopy = false;
    // `unlock: {type: wait}`, in place of a hold: this many ticks from the
    // activation, wherever the players are, and the node completes.
    std::uint32_t wait_ticks = 0;
    // `unlock: {type: guards}`, in place of a hold; empty otherwise.
    GameRuleGuardsConfig guards;
    // `reward:`, given once it is unlocked. condition.hold_reward is the old
    // way to write one of a weapon item (K7-4: each altar its own staff).
    GameRuleRewardConfig reward;
    GameRuleAssaultConfig assault;
    // `patrol_stage: last`: from the moment this node opens, staged patrols
    // are in their last stage whatever the time.
    bool patrols_last_stage = false;
    // `patrol_combat: true`: while this node's hold runs, players inside it
    // are fighting, and point-budget patrols pay their group less
    // (patrol_combat_zones). While guards are out, within their leash. Only on
    // a node with a hold or guards.
    bool patrol_combat = false;
    // `optional: true`: the mission is done without it (the altars of Defeat
    // the King). It still opens, and can still be done, as any other.
    bool optional = false;
    GameRuleBossConfig boss;

    // kGroupActivated only.
    GameRuleUnlockType unlock() const {
        return guards.authored() ? GameRuleUnlockType::kGuards
            : hold_ticks > 0u ? GameRuleUnlockType::kHold
            : wait_ticks > 0u ? GameRuleUnlockType::kWait
                              : GameRuleUnlockType::kInstant;
    }
};

// What is left to stand on for a door, its wave and a fight: guards need the
// ground or a canopy platform at least this wide. A road's junction pad (4.6 m)
// is not; the big round ones (17-22 m) are.
inline constexpr float kGuardPlatformMinRadiusMeters = 17.0f;

struct GameRuleAltarRange {
    std::uint32_t min = 0;
    std::uint32_t max = 0;
};

// `altars:` (ALTAR_ADJUSTMENT_PLAN AL2): the optional altars of a generated
// map, drawn from its seed instead of written out one by one. How many and of
// which function is drawn before the map (altar_layout.h roll_altars), since
// the map has to hold that many; which stands where, and how each is unlocked,
// once its places are known (place_altars), as ordinary nodes at the end of
// the rule. The same seed gives the same altars.
struct GameRuleAltarsConfig {
    // The node they open after; 0: with the rule.
    std::uint32_t after_node_id = 0;
    // The altars' entry of terrain.stamps.require (its catalog id), and the tag
    // its places carry.
    std::uint32_t stamp_template_id = 0;
    std::string site;
    // How many, the king's not counted; the second when his altar is on the
    // canopy (max 0: the same), where they have more room.
    GameRuleAltarRange total;
    GameRuleAltarRange total_king_on_canopy;
    // At least the rest go up on the canopy.
    std::uint32_t most_on_ground = 0;
    struct Reward {
        GameRuleRewardConfig reward;
        // Dealt before the others.
        bool guaranteed = false;
    };
    struct Function {
        std::string id;
        std::string entity_template_ref;
        std::uint32_t entity_template_id = 0;
        GameRuleAltarRange count;
        // One each, none twice until all have been.
        std::vector<Reward> rewards;
        // Takes the place nearest the way in; the others are dealt at random.
        bool nearest_entrance = false;
    };
    std::vector<Function> functions;
    struct Unlock {
        std::uint32_t weight = 1;
        // hold_*, guards, assault and patrol_combat, as an altar's own node
        // would have them.
        GameRuleNodeConfig node;
    };
    std::vector<Unlock> unlocks;
    // How many of each function this map has; empty until roll_altars.
    std::vector<std::uint32_t> rolled;

    bool authored() const { return !functions.empty(); }
};

// One authored mission flow: an acyclic graph of nodes, each waiting on a
// condition and each optionally spawning a group when it opens.
struct GameRuleConfig {
    std::uint32_t director_template_id = 0;
    std::string name;
    std::uint32_t tick_interval = 1;
    std::vector<GameRuleNodeConfig> nodes;
    GameRuleAltarsConfig altars;
    // graph.hold_drops: this many of this item, one each, put down round
    // every node whose hold completes, for the players to pick up (issue 25).
    std::uint32_t hold_drop_item_id = 0;
    std::uint32_t hold_drop_count = 0;
};

// Runs the authored mission flows.
//
// This used to be a director entity carrying GameRuleRuntime, ticked by the
// kernel, emitting SpawnGroup intents that a kernel executor validated back
// against catalog structs in the kernel ABI, with group bookkeeping wired into
// the entity-creation dispatcher. None of that is something the kernel needs:
// "this wave is cleared, open the next one" is a mission rule.
//
// Spawning here is synchronous -- Kernel_ServerCreateEntity returns the net id
// -- which removes the whole pending/sealed dance the kernel version needed.
// That existed because creation went through a command queue, so a group could
// not know when it was fully populated. It knows immediately.
class GameRuleDirector {
public:
    explicit GameRuleDirector(std::vector<GameRuleConfig> rules = {});

    // Without a navigation, assaults spawn at their target's height; without a
    // budget they are not refused for room. Without a spawner director an
    // assault that names a portal cannot open one, and its waves appear on the
    // spot as an assault without one does.
    void tick(
        KernelHandle* kernel,
        const PatrolNavigation* navigation = nullptr,
        AgentBudget* budget = nullptr,
        SpawnerDirector* spawner = nullptr);
    // The slot this director's mission plays in: only players inside it
    // count towards a player_count_at_least condition.
    void set_scene_bounds(const SceneBounds& bounds) { bounds_ = bounds; }
    // A player activated this prop; a group_activated node it belongs to
    // completes, or starts its hold, on its next update.
    void note_activated(std::uint32_t net_id);

    // Whether a node marked `patrol_stage: last` has opened. It stays so once
    // the node completes: patrols do not ease off when the way home opens.
    bool patrols_at_last_stage() const;

    // Where players are fighting the mission now: the hold (or the guards'
    // leash) of every `patrol_combat` node lit and not done --
    // a boss node's for as long as its fight goes on, widened to the boss's
    // combat_radius.
    std::vector<PatrolCombatZone> patrol_combat_zones() const;

    enum class BossState : std::uint8_t {
        kNone = 0,      // not out yet
        kFighting = 1,
        kDefeated = 2,
        kTimedOut = 3,  // the time limit came first; the boss was removed
    };
    // A `boss:` node's fight, for the boss's own logic (W5) and the mission
    // state: which entity it is and whether the fight is on.
    struct BossFight {
        std::size_t rule = 0;
        std::uint32_t node_id = 0;
        // 0 before it is out; kept once it is gone.
        std::uint32_t net_id = 0;
        BossState state = BossState::kNone;
        // Left of the time limit; 0 once it is over.
        std::uint32_t ticks_left = 0;
        bool in_progress() const { return state == BossState::kFighting; }
    };
    // A fight's MISSION_STATE objective state: OPEN while it is on, DONE once
    // the boss is killed, TIMED_OUT once its time limit came first.
    static std::uint8_t mission_objective_state(const BossFight& fight);
    // Every boss node of every rule that has opened, in node order.
    std::vector<BossFight> boss_fights() const;
    // An altar as the mission state tells it (AL3): what it is for, how it is
    // unlocked and how far along that is.
    struct AltarStatus {
        enum class State : std::uint8_t {
            kOpen = 0,       // not lit
            kUnlocking = 1,
            kPaused = 2,     // a hold with nobody in its circle
            kDone = 3,       // unlocked; its reward is given
        };
        std::size_t rule = 0;
        std::uint32_t node_id = 0;
        // The altar prop.
        std::uint32_t net_id = 0;
        KernelVec3 position{0.0f, 0.0f, 0.0f};
        GameRuleAltarFunction function = GameRuleAltarFunction::kNone;
        GameRuleUnlockType unlock = GameRuleUnlockType::kInstant;
        State state = State::kOpen;
        // 0 to 1: time held of all of it; health the guards have lost of all
        // they came with; 1 once done.
        float progress = 0.0f;
        // A hold's, while it runs or is paused, or a wait's.
        std::uint32_t ticks_left = 0;
        // A boss node: the altar the mission is about.
        bool is_boss_altar = false;
        // Shown to everyone: a reveal altar was unlocked and this one is still
        // to do.
        bool marked = false;
        // Guards out and alive.
        std::vector<std::uint32_t> guard_net_ids;
        // Guards to kill in all, and still to kill, those not out yet among
        // them; 0 of an altar without guards.
        std::uint32_t guards_total = 0;
        std::uint32_t guards_left = 0;
        // Their squad's kind (GameRuleGuardsConfig::kind_id); 0 likewise.
        std::uint32_t guard_kind = 0;
    };
    // Every altar that has opened (group_activated nodes), in node order.
    std::vector<AltarStatus> altars() const;
    // Whether going home now fails the mission: a `must_defeat` boss of some
    // rule is not dead (still fighting, timed out, or not out yet).
    bool required_boss_undefeated() const;

    // No `sealed` flag. The kernel version needed one -- it dispatched creates
    // through a command queue, so a group could not know when it was fully
    // populated, and an empty-but-unfilled group would have read as cleared.
    // Here a node is activated, its group filled and its members recorded
    // inside one call, so there is no tick on which an active node can see a
    // group that has not been filled yet. A flag nothing can observe is a flag
    // that will eventually be believed; this was checked by mutation, and
    // removing the check changed no behaviour.
    struct GroupRuntime {
        std::uint32_t group_id = 0;
        std::vector<std::uint32_t> member_net_ids;
        bool failed = false;
        bool activated = false;
    };

    struct RuleRuntime {
        bool initialized = false;
        GameRuleStatus status = GameRuleStatus::kRunning;
        std::uint32_t ticks_until_update = 0;
        std::vector<GameRuleNodeState> node_states;
        // Per node: what is left of a countdown, a hold or a wait, in ticks.
        std::vector<std::uint32_t> countdown_ticks;
        // Per node: a hold (or a wait) has begun, and whether nobody is near
        // enough for it to run (a hold only).
        std::vector<std::uint8_t> hold_started;
        std::vector<std::uint8_t> hold_paused;
        // Per node: the hold is complete (its reward given). A boss node stays
        // active past this while its fight goes on.
        std::vector<std::uint8_t> hold_done;
        struct Boss {
            std::uint32_t net_id = 0;
            std::uint32_t ticks_left = 0;
            BossState state = BossState::kNone;
        };
        // Per node; kNone on a node without a boss.
        std::vector<Boss> bosses;
        // Per node: ticks since a boss node's charge was done, while its
        // fight goes on (after_charge.income_share's clock).
        std::vector<std::uint32_t> after_charge_ticks;
        struct Assault {
            std::uint32_t ticks_until_wave = 0;
            std::uint32_t waves = 0;
            // Counts failed draws too, so a retry draws differently.
            std::uint64_t random_state = 0;
            std::vector<std::uint32_t> member_net_ids;
            // Doors this assault has opened whose wave is not out yet, and how
            // many each will put out: counted against max_live as if already
            // there, so a wave that is coming is never doubled up on.
            struct Portal {
                std::uint32_t carrier_net_id = 0;
                std::uint32_t count = 0;
            };
            std::vector<Portal> portals;
        };
        std::vector<Assault> assaults;
        // Per node: boss.after_charge_assault's.
        std::vector<Assault> after_charge_assaults;
        struct Guards {
            bool started = false;
            // Still owed: not out, or a door that closed empty owes them again.
            std::vector<std::uint32_t> pending_template_ids;
            // The door they are behind; 0 when none is open.
            std::uint32_t carrier_net_id = 0;
            // On the rule's clock.
            std::uint64_t retry_at = 0;
            std::uint32_t failed_places = 0;
            std::uint64_t random_state = 0;
            struct Member {
                std::uint32_t net_id = 0;
                std::uint32_t hp = 0;
                bool away = false;
                std::uint64_t away_since = 0;
                // The door it is about to be put back in front of.
                std::uint32_t return_door = 0;
                KernelVec3 return_position{0.0f, 0.0f, 0.0f};
                std::uint64_t return_at = 0;
            };
            // Out and alive.
            std::vector<Member> members;
            // Doors a guard was put back through, and when each closes.
            std::vector<std::pair<std::uint32_t, std::uint64_t>> closing_doors;
            // Health left, those still owed counted whole, of all there was.
            std::uint32_t left_hp = 0;
            std::uint32_t total_hp = 0;
        };
        // Per node; not started on a node without guards.
        std::vector<Guards> guards;
        // Ticks this rule has run.
        std::uint64_t clock = 0;
        // A reveal altar was unlocked.
        bool revealed = false;
        // Staffs given: taken back when the party goes home.
        std::vector<KernelItemInstanceId> reward_items;
        // Potions given (rewards and graph.hold_drops); not taken back.
        std::vector<KernelItemInstanceId> drop_items;
        std::vector<GroupRuntime> groups;
    };

    const std::vector<GameRuleConfig>& rules() const;
    const std::vector<RuleRuntime>& runtimes() const;

    // Controller specs for agents spawned since the last call, handed over
    // once; see SpawnedControllerSpec.
    std::vector<SpawnedControllerSpec> take_spawned_controllers();

private:
    void tick_assault(
        KernelHandle* kernel,
        const PatrolNavigation* navigation,
        AgentBudget* budget,
        SpawnerDirector* spawner,
        const std::vector<KernelServerEntityState>& targets,
        const GameRuleAssaultConfig& assault,
        RuleRuntime::Assault* runtime);
    void grant_reward(
        KernelHandle* kernel,
        const PatrolNavigation* navigation,
        const GameRuleConfig& rule,
        const GameRuleNodeConfig& node,
        std::uint32_t player_count,
        RuleRuntime* runtime);
    // Runs a lit altar's guards; true once every one of them is dead.
    bool tick_guards(
        KernelHandle* kernel,
        const PatrolNavigation* navigation,
        AgentBudget* budget,
        SpawnerDirector* spawner,
        const GameRuleNodeConfig& node,
        std::uint64_t now,
        RuleRuntime::Guards* guards);
    // Brings out the node's boss beside its altar; false if it could not be.
    bool spawn_boss(
        KernelHandle* kernel,
        const PatrolNavigation* navigation,
        const GameRuleConfig& rule,
        const GameRuleNodeConfig& node,
        const std::vector<KernelServerEntityState>& players,
        RuleRuntime::Boss* boss);
    // Cancels the doors of an assault still in their warning.
    static void close_portals(KernelHandle* kernel, SpawnerDirector* spawner, RuleRuntime::Assault* assault);
    void activate_node(
        KernelHandle* kernel,
        const GameRuleConfig& rule,
        RuleRuntime* runtime,
        std::size_t node_offset);

    std::vector<GameRuleConfig> rules_;
    std::vector<RuleRuntime> runtimes_;
    std::vector<SpawnedControllerSpec> spawned_controllers_;
    SceneBounds bounds_;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_GAME_RULE_DIRECTOR_H_
