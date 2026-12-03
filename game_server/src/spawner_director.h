#ifndef GAME_SERVER_SPAWNER_DIRECTOR_H_
#define GAME_SERVER_SPAWNER_DIRECTOR_H_

#include <cstdint>
#include <string>
#include <utility>
#include <functional>
#include <vector>

#include "game_server/src/agent_budget.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/scene_bounds.h"
#include "game_server/src/spawn_sampling.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace network_example::game_server {

// A rule carried by a thing in the world: every so often, put this many units
// out around me.
//
// It is authored on an entity template rather than at catalog top level, and
// that is the whole point. A rule that lives on the carrier lives exactly as
// long as the carrier: destroy the nest and its rule goes with it, with no
// "anchor died, stop spawning" bookkeeping to get wrong. Three nests are three
// instances of one template, each with its own cadence and its own ceiling,
// rather than three near-identical authored rules.
//
// It never reaches the kernel, the same way `ai.sentry` and `ai.patrol` do not:
// game_server parses it off the template and runs it.
// How close to its exit a unit has to get before the walk counts as over. It
// steers at a point and will never land on it, so there has to be a tolerance --
// and the catalog checks every exit clears its carrier by more than this, so
// arriving can never release a unit that is still inside one.
inline constexpr float kSpawnerEntryArrivalMeters = 0.3f;

// How far apart, sideways, the members of one wave leave the same door. One
// exit for everyone put each unit walking the same line from the same start
// onto the same point, bit for bit -- and two bodies on one point were shoved
// together at ~24 m/s. A little over a gingerbread's capsule (0.8 m), so
// neighbours come out side by side even when each stops the arrival tolerance
// short.
inline constexpr float kSpawnerExitSpacingMeters = 1.0f;

// One door: where a unit is put, and where it has to reach before it is the
// AI's. Both are authored relative to the carrier and turned by its rotation,
// so a nest that has been placed facing anywhere puts its units out of the side
// its model has a door on.
struct SpawnerEntryExit {
    KernelVec3 start{0.0f, 0.0f, 0.0f};
    KernelVec3 exit{0.0f, 0.0f, 0.0f};
};

// Where the `member`th unit sent through `door` in one wave walks to, in the
// carrier's frame: the authored exit for the first, then alternating either
// side of it across the door's direction (+1, -1, +2, ... spacings). Along the
// door it is unchanged, so every exit stays as clear of the carrier as the
// authored one.
KernelVec3 spawner_member_exit(const SpawnerEntryExit& door, std::uint32_t member);

// The lowest exit slot that none of `held` takes. A carrier deals its slots
// across every unit it still has alive, not per wave. A guard keeps the spot
// it was released on as its post. With slots counted per wave, every wave came
// out onto the same few spots, and a nest's twelve guards spent minutes
// shoving each other for four posts, standing on each other's heads
// (issue_20261117_234647).
std::uint32_t spawner_free_exit_slot(const std::vector<std::uint32_t>& held);

// Walking out of the thing that spawned you.
//
// Generic on purpose: nothing here knows what a nest is. A spawner names doors
// and a budget, the runtime walks whatever was created through them, and any
// other director that creates agents can hand the same request over.
struct SpawnerEntryConfig {
    bool authored = false;
    // The whole walk, and its timeout: a unit that has not reached its exit by
    // then is handed to the AI anyway, because the alternative is one blocked
    // door freezing a unit for good.
    std::uint32_t max_ticks = 45;
    // Units leave one at a time; this is the gap between them. Zero puts the
    // whole wave through the door at once, which reads as a pile.
    std::uint32_t stagger_ticks = 0;
    // What blocks a unit mid-walk. Terrain only by default: the carrier must
    // stop blocking it or it cannot leave, and other actors must stop blocking
    // it or a queue inside the carrier shoves its own members out through the
    // walls -- which nothing is there to stop, since the carrier is exactly what
    // has been switched off.
    std::uint32_t movement_collision_mask = KERNEL_MOVEMENT_LAYER_TERRAIN;
    std::vector<SpawnerEntryExit> exits;
};

// What makes a spawner put out a wave.
//
// kInterval is the nest: a clock, whatever is going on around it. kOnAlert is a
// call for help: the carrier's own AI has to be engaged with a target it can
// see, so only an agent can carry one -- a prop has no AI state to read.
enum class SpawnerTrigger : std::uint8_t {
    kInterval = 0,
    kOnAlert = 1,
};

struct SpawnerConfig {
    bool authored = false;
    SpawnerTrigger trigger = SpawnerTrigger::kInterval;
    // on_alert only: calls per engagement, an engagement running from the
    // carrier leaving idle/return until it goes back to one. interval_ticks is
    // the gap between calls, and it carries across engagements, so a carrier
    // flickering in and out of alert cannot call on every flicker. Zero is
    // unbounded, like max_live_agents -- which is why it requires a ceiling.
    std::uint32_t calls_per_alert = 1;
    // Where the wave's disc is centred, relative to the carrier and turned by
    // its rotation, as entry doors are. A flying carrier drops units from
    // under its hull rather than out of its middle.
    KernelVec3 offset{0.0f, 0.0f, 0.0f};
    // Mixed with the carrier's net id, so two nests of one template do not put
    // out identical waves. That makes replays depend on entity creation order
    // being deterministic rather than on this value alone -- which holds, since
    // net ids are handed out in order, but it is a weaker promise than the one
    // a top-level rule can make.
    std::uint32_t seed = 1;
    std::uint32_t interval_ticks = 300;
    // Alive at once, from this carrier. Zero is unbounded, which for a periodic
    // emitter means it floods; authoring one is strongly advised.
    //
    // Waves are whole: a nest with room for two and a wave of three puts out
    // nothing and waits, rather than a wave of two. A wave cannot be trimmed,
    // because the composition's minimums are assigned before anything is drawn
    // -- asking for fewer than they sum to returns them anyway. So a ceiling
    // that is not a comfortable multiple of the wave size leaves headroom
    // unused, and validate_spawner_config refuses one below a whole wave.
    std::uint32_t max_live_agents = 0;
    // Where they come out: a disc centred on the carrier (plus `offset`),
    // wherever it is now.
    float radius = 0.0f;
    std::uint32_t count_min = 1;
    std::uint32_t count_max = 1;
    std::vector<SpawnCompositionEntry> composition;
    // spawner.controller: a type only, for every unit it emits.
    AgentControllerSpec controller;
    SpawnerEntryConfig entry;
};

// One unit's walk out, handed from whatever created it to whatever runs agents.
//
// It carries world-space positions rather than the authored offsets, because
// the carrier's rotation and where it is standing are known at creation and
// nowhere else: a nest knocked across the floor emits from where it ended up.
// The mask to put back is deliberately absent: it is the unit's own template's,
// which the agent runtime resolves when it attaches the request. A spawner knows
// which door it opened, not what the thing it created is normally blocked by.
struct SpawnerEntryRequest {
    std::uint32_t net_id = 0;
    KernelVec3 exit{0.0f, 0.0f, 0.0f};
    std::uint32_t hold_ticks = 0;
    std::uint32_t max_ticks = 0;
};

// One engaged agent that carries an on_alert spawner, as its controller left it
// at the end of a tick. Taken by the director on the tick after, never mid-
// controller: what a controller wrote is only settled once they have all run.
//
// Only engaged agents appear. Absence is "not engaged", which is also what ends
// an engagement -- and so what lets the next one count its calls from zero.
struct AlertSignal {
    std::uint32_t net_id = 0;
    // Which carrier rule it runs, so the director never has to ask.
    std::uint32_t entity_template_id = 0;
    // Idle or return to alert or attack, this tick. Attack falling back to
    // alert is not a new engagement: the agent never stopped being engaged.
    bool engagement_started = false;
    // Whether it can see its target this tick. Engagement outlives sight by
    // up to two forget windows, and calling for help at empty ground in that
    // tail reads as a bug, so the director asks for both.
    bool sees_target = false;
};

// A template that carries a spawner, and what kind of entity it is -- the kind
// is what the director queries for, so a catalog with no spawners costs no
// queries at all.
struct SpawnerCarrierConfig {
    std::uint32_t entity_template_id = 0;
    std::uint16_t entity_type = 0;
    std::string name;
    SpawnerConfig spawner;
};

std::string validate_spawner_config(const SpawnerConfig& spawner);

// How a carrier placed at `at` should be turned about +y so its doors open onto
// ground a unit can walk out over. Generated levels drop nests on whatever the
// map has there, and a door facing a rise kept every unit inside until the
// walk timed out (2026-12-03): released in the nest, they took their posts in
// it. Of `turns` equal turns starting from none, the first with the most exit
// slots -- as many as the spawner keeps alive -- for which `walkable(start,
// exit)` holds, in world space. No turn is better than none when nothing
// differs, so a carrier with no doors, or ground that is open all round, stays
// unturned.
KernelQuat choose_carrier_door_rotation(
    const SpawnerConfig& spawner,
    const KernelVec3& at,
    std::uint32_t turns,
    const std::function<bool(const KernelVec3& start, const KernelVec3& exit)>& walkable);

// Runs one rule instance per live carrier.
class SpawnerDirector {
public:
    // `reinforce_max_live_agents` is the catalog's reinforce_budget: what every
    // on_alert carrier together may have alive at once. Zero is unbounded.
    explicit SpawnerDirector(
        std::vector<SpawnerCarrierConfig> carriers = {},
        std::uint32_t reinforce_max_live_agents = 0);

    // `alerts` is the previous tick's engagement, as the agent runtime left it
    // after its controllers ran. Read here, in the director phase, rather than
    // acted on mid-controller, where the actor snapshot would already be stale.
    // `agent_budget` is the server-wide ceiling and may be null. Clocks and
    // callers alike take only whole waves that fit, and spend what they make.
    void tick(
        KernelHandle* kernel,
        const std::vector<AlertSignal>& alerts = {},
        AgentBudget* agent_budget = nullptr);
    // The slot this director runs in: only carriers inside it are clocked.
    void set_scene_bounds(const SceneBounds& bounds) { bounds_ = bounds; }

    struct Instance {
        std::uint32_t carrier_net_id = 0;
        std::uint32_t entity_template_id = 0;
        // A clock's countdown to its next wave; a caller's gap before it may
        // call again.
        std::uint32_t ticks_until_spawn = 0;
        std::uint32_t spawn_ordinal = 0;
        // on_alert only: calls made since this engagement started, and whether
        // one was refused for room -- which ends calling until the next.
        std::uint32_t calls_this_engagement = 0;
        bool refused_this_engagement = false;
        // What this carrier has put out and not yet lost, which is what the
        // ceiling counts. Units outlive their carrier on purpose: despawning
        // what a player has just fought their way through, at the moment they
        // destroy the nest, is worse than any population it would save.
        std::vector<std::uint32_t> spawned_net_ids;
        // The exit slot each unit walked out to, as {net id, slot}. Pruned to
        // spawned_net_ids whenever a wave is dealt, so a slot comes free when
        // its unit is lost.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> exit_slots;
    };

    const std::vector<SpawnerCarrierConfig>& carriers() const;
    const std::vector<Instance>& instances() const;
    std::uint32_t spawned_unit_count() const;
    // Units put out by on_alert calls and still alive, server-wide: what the
    // reinforce budget is held against.
    std::uint32_t reinforce_live_count() const;

    // The walks this tick's wave owes, moved out rather than copied: whoever
    // runs agents takes them once and owns them from then on. Left here they
    // would be replayed on the tick after, and the unit would set off twice.
    std::vector<SpawnerEntryRequest> take_pending_entries();
    // Controller specs for agents spawned since the last call, handed over
    // once; see SpawnedControllerSpec.
    std::vector<SpawnedControllerSpec> take_spawned_controllers();

private:
    const SpawnerCarrierConfig* carrier_for(std::uint32_t entity_template_id) const;
    SpawnerTrigger trigger_of(const Instance& instance) const;
    bool is_alert_carrier(std::uint32_t entity_template_id) const;
    void tick_interval_carriers(KernelHandle* kernel, AgentBudget* agent_budget);
    void tick_alert_carriers(
        KernelHandle* kernel,
        const std::vector<AlertSignal>& alerts,
        AgentBudget* agent_budget);
    // Creates one whole wave around the carrier and records it. Returns how
    // many units were made; zero means nothing was spent.
    std::uint32_t emit_wave(
        KernelHandle* kernel,
        Instance* instance,
        const SpawnerCarrierConfig& carrier,
        const KernelServerEntityState& carrier_state,
        std::uint32_t count,
        std::uint64_t* random_state);

    std::vector<SpawnerCarrierConfig> carriers_;
    std::vector<std::uint16_t> queried_entity_types_;
    std::vector<Instance> instances_;
    std::vector<KernelServerEntityState> query_buffer_;
    std::vector<SpawnerEntryRequest> pending_entries_;
    std::vector<SpawnedControllerSpec> spawned_controllers_;
    std::uint32_t spawned_unit_count_ = 0;
    std::uint32_t reinforce_max_live_agents_ = 0;
    // Alive units from on_alert calls, kept apart from the per-caller lists so
    // a caller dying does not hand its share of the budget back.
    std::vector<std::uint32_t> reinforce_live_net_ids_;
    // Units any spawner put out whose own template calls for help: they may
    // not, or calls would chain.
    std::vector<std::uint32_t> cannot_call_net_ids_;
    SceneBounds bounds_;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_SPAWNER_DIRECTOR_H_
