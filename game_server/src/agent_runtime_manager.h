#ifndef GAME_SERVER_AGENT_RUNTIME_MANAGER_H_
#define GAME_SERVER_AGENT_RUNTIME_MANAGER_H_

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "game_server/src/agent_behavior.h"
#include "game_server/src/agent_chaser_controller.h"
#include "game_server/src/agent_sentry_controller.h"
#include "game_server/src/ai_perception_adapter.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/ai_trace.h"
#include "game_server/src/game_rule_director.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_director.h"
#include "game_server/src/shelter_director.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/scene_bounds.h"
#include "game_server/src/spawner_director.h"
#include "game_server/src/world_rule_director.h"
#include "game_server/src/patrol_group_runtime.h"
#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

class AgentRuntimeManager {
public:
    explicit AgentRuntimeManager(
        KernelHandle* kernel,
        GameServerGameplayConfig config = default_game_server_gameplay_config());
    // Pinned: large_navigation_ falls back to patrol_navigation_ by address.
    AgentRuntimeManager(AgentRuntimeManager&&) = delete;
    AgentRuntimeManager& operator=(AgentRuntimeManager&&) = delete;

    void handle_event(const KernelEvent& event);
    void tick(float delta_seconds);
    // Validates the authored directors. Neither kind is an entity any more --
    // both are game_server config, built in the constructor -- so this creates
    // nothing; it is kept because a catalog naming a template that is not a
    // director is still a configuration error worth refusing to start on.
    bool preload_directors();
    void despawn_all(std::uint32_t reason);
    // The slot this manager runs (docs/SCENE_TABLE_PLAN.md S3): it adopts,
    // drives and counts only the actors inside it, and so do its directors;
    // players elsewhere are neither targets nor counted. Unbounded by default.
    void set_scene_bounds(const SceneBounds& bounds);
    const SceneBounds& scene_bounds() const { return scene_bounds_; }
    // Whether `net_id` is one of this manager's agents on the enemy side.
    bool is_enemy_agent(std::uint32_t net_id) const;
    // An agent made outside the directors (a terminal's squad), to put on
    // mount_net_id once both are known here.
    void mount_when_known(std::uint32_t rider_net_id, std::uint32_t mount_net_id) {
        pending_controllers_.push_back(
            SpawnedControllerSpec{rider_net_id, AgentControllerSpec{}, 0u, mount_net_id});
    }

    std::size_t agent_count() const;
    // How many times tick() has run.
    std::uint64_t ticks() const { return ticks_; }
    const std::vector<AgentRuntimeState>& agents() const;
    // Switches an agent to another behavior at runtime (docs/AI_BEHAVIOR_PLAN.md
    // B3, B10): checked against what the behavior needs first, then applied at
    // once -- whatever it was fighting is dropped. The chaser runs it from the
    // next tick. A sentry, and a squad member, keep what they are.
    BehaviorSwitchResult set_behavior(
        std::uint32_t net_id,
        const AgentControllerSpec& spec);
    // Puts one agent on another's back, both already here: the seat (the
    // kernel's), the template's two statuses, and the pairing the chaser
    // reads. A spawn source's `mount:` is the only caller so far.
    bool mount_agent(std::uint32_t rider_net_id, std::uint32_t mount_net_id);
    // A player's agent command (docs/AI_BEHAVIOR_PLAN.md §8.3, §12.9), checked
    // in order -- the peer's flood guard and cooldown, a living requester, a
    // player-side agent, a behavior a command may ask for, the agent's own
    // interval, then the behavior's data -- and applied through set_behavior.
    // The answer is addressed back to the requester.
    KernelAgentCommandOutcome handle_agent_command(const KernelAgentCommand& command);
    // Who is inside which building, so hunters can leave alone a player a
    // tent hides (AI plan Q3). Not owned; null leaves every player huntable.
    void set_shelter_director(const ShelterDirector* shelter) { shelter_ = shelter; }
    // The squads this server is running. Empty until something creates one;
    // ticking them is already wired, so creating one is all that is left.
    PatrolGroupRuntime& patrol_groups();
    const PatrolGroupRuntime& patrol_groups() const;
    const PatrolDirector& patrol_director() const;
    const PatrolNavigation& patrol_navigation() const;
    // The mesh an agent of this template paths on: the large one for a wide
    // body when the level has it, the shared one otherwise.
    const PatrolNavigation& navigation_for_template(std::uint32_t actor_template_id) const;
    const WorldRuleDirector& world_rule_director() const;
    const GameRuleDirector& game_rule_director() const;
    void note_prop_activated(std::uint32_t net_id) { game_rule_director_.note_activated(net_id); }
    const SpawnerDirector& spawner_director() const;
    // For handing a requested door its wave outside a game rule (tests).
    SpawnerDirector& spawner_director();
    // Who carried an on_alert spawner and was engaged at the end of the last
    // tick. The spawner reads this on the next one.
    const std::vector<AlertSignal>& alert_signals() const;

private:
    // One controller per agent actor template and role. Agents from different
    // templates share the runtime list but never each other's tuning, so the
    // list is split into per-binding batches before the controllers run.
    struct AgentControllerBinding {
        std::uint32_t actor_template_id = 0;
        AgentControllerRole role = AgentControllerRole::kNone;
        AgentSentryController sentry;
        AgentChaserController chaser;
        // Pointers into agents_, so a controller writes straight through to the
        // entry it was given. Rebuilt every tick; never outlives one.
        AgentBatch batch;
    };

    void sync_agents_from_kernel(const ActorStateView& actors);
    // Puts an agent in a fight with `foe` at once, without the alert's
    // warning. Out of sight, it walks to where `foe` is now, as a search does.
    static void engage(AgentRuntimeState* agent, const KernelServerEntityState& foe);
    bool apply_weapon_mechanics(
        std::uint32_t net_id,
        std::uint32_t actor_template_id) const;
    bool has_live_agent() const;
    // Every agent entity in `actors`, counted the way the kernel's own
    // world-rule director counted: off the entity list, with no validity
    // filter. An agent created this tick is not valid until physics finalises,
    // so a count that skipped those would have the rule spawn a replacement for
    // the agent it just made.
    static std::uint32_t live_agent_count(const ActorStateView& actors);
    // Re-takes this tick's actor snapshot into actor_query_buffer_ and returns a
    // view of it. Called at the top of the tick and again after the directors
    // have created whatever they are going to; every phase in between reads the
    // view instead of asking the kernel again.
    ActorStateView refresh_actor_states() const;
    // Fills `buffer` with every actor state the kernel holds, growing it as
    // needed, and returns how many it wrote.
    std::uint32_t query_actor_states(
        std::vector<KernelServerEntityState>* buffer) const;
    // Takes the walks a director handed over this tick and binds each to the
    // agent it names. Runs after the resync, because the agent was created by
    // that same director moments ago and is not in the list until then.
    void attach_pending_entries();
    // Binds the routes game_rule spawns handed over to their agents, expanded
    // over the navmesh. Same timing as attach_pending_entries.
    void attach_pending_controllers(const ActorStateView& actors);
    // Every pair, before the controllers: hands the mount its rider's target,
    // and parts the two once the kernel has thrown the rider or either is
    // gone. A mount left alone hunts whoever its rider was fighting, at once.
    void update_riding(const ActorStateView& actors);
    // A new mount under each rider whose summoning cast has just committed.
    void summon_mounts(const ActorStateView& actors);
    void use_item_skills();
    // W5b: every boss's phases (BossPhasesConfig), after the game rules and
    // before the spawner, so a door asked for here is ticked this tick.
    void tick_boss_phases(const ActorStateView& actors);
    void boss_use_item(AgentRuntimeState* agent, std::uint32_t item_template_id);
    void boss_open_portals(
        const AgentRuntimeState& agent,
        const KernelServerEntityState& self,
        const BossPhasesConfig& phases,
        const BossPhaseStepConfig& step,
        const std::vector<const KernelServerEntityState*>& players);
    // Whether a building that hides its occupants holds `net_id` now.
    bool hidden_in_shelter(std::uint32_t net_id) const;
    void update_hunters(const ActorStateView& actors);
    // Paths every idle guard away from its post back to it, once per time it
    // goes idle there; the path is dropped whenever it is doing anything else.
    void update_guard_homes();
    // Finds every follower's owner, keeps its leash anchored on them and paths
    // it towards them; one whose owner is gone, or never was, turns guard
    // (docs/SUMMON_FOLLOW_PLAN.md §6, Q3).
    void update_follows(const ActorStateView& actors);
    // The oldest of a player's summons past its template's max_per_owner, for
    // each summon `discovered` this tick: they go as Destroyed (Q5).
    void retire_extra_summons(const std::vector<std::uint32_t>& discovered);
    // Finds a way back for every squad member away from its slot whose straight
    // line there is cut, and gives up a Return that is going nowhere.
    // Pulls each squad slot back onto the walkable ground between it and the
    // squad's cursor, after the squads place them and before anyone walks.
    void fit_squad_slots();
    void update_squad_returns();
    // Ends a lock_target whose target is gone or that has given up, and paths
    // the rest towards where their targets are now.
    void update_lock_targets(const ActorStateView& actors);
    // Whether `target` may be locked by `agent` (B9): alive, not itself, and in
    // a relation its lock_target tuning allows.
    bool lockable(const AgentRuntimeState& agent, std::uint32_t target) const;
    BehaviorSwitchResult check_behavior(
        const AgentRuntimeState& agent,
        const AgentControllerSpec& spec) const;
    // Leaves the old behavior, enters the new one and applies the spec's data.
    // Unchecked: a spawn source's spec was checked by the catalog. A spawner's
    // agent passes its carrier as `source_net_id`, whose target an inherited
    // hunter takes.
    void apply_behavior(
        AgentRuntimeState* agent,
        const AgentControllerSpec& spec,
        std::uint32_t source_net_id);
    void attach_route(
        AgentRuntimeState* agent,
        const std::vector<KernelVec3>& waypoints);
    // Drives everyone still walking out of whatever spawned them: one input per
    // tick towards the door, and the template's own movement mask back the
    // moment they are through it or out of time.
    void tick_entries();
    void build_controllers();
    // Takes the tick's perception frame off `actors` first: the controllers used
    // to ask the kernel per agent for the vision state and for the entity state
    // this snapshot already holds.
    void dispatch_controllers(const ActorStateView& actors, float delta_seconds);
    // After the controllers: who is engaged now, among agents that carry an
    // on_alert spawner. Rebuilt every tick, and empty -- at no cost -- in a
    // catalog that has none.
    void collect_alert_signals();
    AgentControllerBinding* binding_for(
        std::uint32_t actor_template_id,
        AgentControllerRole role);
    AgentControllerBinding make_binding(
        const ActorTemplateConfig& actor_template,
        AgentControllerRole role) const;

    KernelHandle* kernel_ = nullptr;
    GameServerGameplayConfig config_;
    // Ticks this manager has run: the clock agent command intervals are kept on.
    std::uint64_t ticks_ = 0;
    // Writes what the controllers decided, when the process opened a trace file.
    AiTrace trace_{ai_trace_file_sink()};
    // Each peer's agent commands: how many in its current one-second window
    // (a flood guard, every command counted), and when one was last obeyed
    // (the cooldown, agent_command_peer_cooldown_ticks).
    struct CommandWindow {
        std::uint64_t start_tick = 0;
        std::uint32_t count = 0;
        bool obeyed = false;
        std::uint64_t last_obeyed_tick = 0;
    };
    std::unordered_map<std::uint32_t, CommandWindow> command_windows_;
    std::vector<AgentControllerBinding> controllers_;
    std::vector<AgentRuntimeState> agents_;
    // Always describes agents_. Rebuilt wherever that list is replaced,
    // shortened or cleared -- the resync, a destroy event, and despawn_all --
    // rather than by whoever is about to read it.
    AgentIndex agent_index_;
    PatrolGroupRuntime patrol_groups_;
    PatrolDirector patrol_director_;
    PatrolNavigation patrol_navigation_;
    // A generated level's mesh for wide bodies (NavigationMeshConfig::
    // large_artifact); invalid elsewhere. Picked per agent by navigation_for.
    PatrolNavigation large_navigation_;
    // Actor templates whose movement capsule is wider than
    // kLargeAgentMinCapsuleRadiusMeters.
    std::vector<std::uint32_t> large_template_ids_;
    WorldRuleDirector world_rule_director_;
    GameRuleDirector game_rule_director_;
    std::vector<SpawnedControllerSpec> pending_controllers_;
    // The hunters' broad phase, rebuilt every tick (update_hunters).
    struct Hostile {
        std::uint32_t net_id = 0;
        KernelVec3 position{0.0f, 0.0f, 0.0f};
    };
    // One table per side a hunter can be on (docs/AI_BEHAVIOR_PLAN.md §6):
    // what an enemy-side hunter goes after -- players and player-side agents --
    // and what a player-side one does. The second is only built while a
    // player-side hunter exists.
    std::vector<Hostile> hostiles_of_enemy_side_;
    std::vector<Hostile> hostiles_of_player_side_;
    // Players a tent hides this tick: out of the table, but not gone.
    std::vector<std::uint32_t> hidden_hostiles_;
    // An actor template's camp, looked up once per template.
    std::uint8_t camp_of(std::uint32_t actor_template_id) const;
    mutable std::unordered_map<std::uint32_t, std::uint8_t> camp_cache_;
    const ShelterDirector* shelter_ = nullptr;
    SpawnerDirector spawner_director_;
    // Templates whose spawner calls on alert. A handful at most, so a scan
    // beats a set; empty means the signal pass never walks the agents at all.
    std::vector<std::uint32_t> alert_carrier_template_ids_;
    std::vector<AlertSignal> alert_signals_;
    // Kept across ticks so that a population which has already been sized for
    // does not reallocate every tick.
    mutable std::vector<KernelServerEntityState> actor_query_buffer_;
    // Kept across ticks for the same reason the buffer above is: its vision
    // buffer and net_id indices are re-filled every tick, not re-allocated.
    PerceptionFrame perception_frame_;
    // Who is firing at what, for the sidestep (item 21); fed the frame's
    // actors each tick.
    FiringPlayerTracker player_threats_;
    // M3: every agent's uses of a shared skill group (W5b).
    SharedSkillLedger shared_skills_;
    // W5b: what each boss's phases have done (tick_boss_phases).
    struct BossRuntime {
        std::size_t next_step = 0;
        std::uint32_t hold_ticks_left = 0;
        // M5: every step's gate goes on once (retried while refused); the
        // last step's comes off when gate_ticks_left runs out.
        bool gates_on = false;
        std::uint32_t gate_to_lift = 0;
        std::uint32_t gate_ticks_left = 0;
        // M4: the action whose recovery already opened it up.
        std::uint32_t opened_instance = 0;
        // Where its phase has it stop and back off (K5), apart from a hold.
        float stop_meters = 0.0f;
        float resume_meters = 0.0f;
        float retreat_meters = 0.0f;
        // The step whose doors it opens; a wave owed; ticks to the next.
        std::size_t portal_step = SIZE_MAX;
        bool portal_wave_due = false;
        std::uint32_t portal_every_left = 0;
        std::uint64_t random_state = 0;
        KernelInventoryContainerId item_container = 0;
        std::uint32_t next_item_request = 1;
    };
    std::unordered_map<std::uint32_t, BossRuntime> bosses_;
    // Doors a boss opened whose wave has not come out yet (M3: at most
    // max_open_portals over every boss).
    std::vector<std::uint32_t> boss_doors_;
    // How many units each of boss_doors_ will put out, by door.
    std::unordered_map<std::uint32_t, std::uint32_t> boss_door_counts_;
    // What the boss doors put out, while alive (boss_phases.max_live_units).
    std::vector<std::uint32_t> boss_door_units_;
    bool director_preload_attempted_ = false;
    bool director_preload_succeeded_ = false;
    bool despawn_pending_ = false;
    SceneBounds scene_bounds_;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_AGENT_RUNTIME_MANAGER_H_
