#ifndef GAME_SERVER_AGENT_RUNTIME_H_
#define GAME_SERVER_AGENT_RUNTIME_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "game_server/src/agent_orbit.h"
#include "game_server/src/ballistic_aim.h"
#include "kernel/public/kernel_types.h"

namespace network_example::game_server {

inline constexpr std::uint16_t kEntityTypeActor = 1;
inline constexpr std::uint16_t kActorTypePlayer = KernelActorType_Player;
inline constexpr std::uint16_t kActorTypeAgent = KernelActorType_Agent;

// One tick's worth of actor states, taken once and handed to every phase that
// needs it. The phases used to each run their own Kernel_ServerQueryEntities --
// four of them per tick, one of which ran once per patrol squad -- and every one
// of those walks the whole world and builds a full state per entity.
//
// It is a view, not a copy: the buffer belongs to whoever took the snapshot, and
// it is only valid until the next thing creates or destroys an entity.
// M3 (W5b): every agent's uses of a shared skill group, server-wide. A use
// holds one of the group's max_active places for its cooldown_ticks.
class SharedSkillLedger {
public:
    void tick() {
        for (auto& [group, held] : held_) {
            for (std::uint32_t& left : held) {
                if (left > 0u) --left;
            }
            held.erase(std::remove(held.begin(), held.end(), 0u), held.end());
        }
    }
    // An empty group is always free.
    bool available(const std::string& group, std::uint32_t max_active) const {
        if (group.empty()) return true;
        const auto found = held_.find(group);
        return found == held_.end() || found->second.size() < max_active;
    }
    void use(const std::string& group, std::uint32_t cooldown_ticks) {
        if (group.empty() || cooldown_ticks == 0u) return;
        held_[group].push_back(cooldown_ticks);
    }
    std::size_t active(const std::string& group) const {
        const auto found = held_.find(group);
        return found == held_.end() ? 0u : found->second.size();
    }

private:
    std::unordered_map<std::string, std::vector<std::uint32_t>> held_;
};

struct ActorStateView {
    const KernelServerEntityState* states = nullptr;
    std::uint32_t count = 0;
};

inline constexpr std::uint16_t kAgentInitialHp = 240;
inline constexpr std::uint8_t kAgentSpammerWeaponId = 128;

enum class AgentSentryState : std::uint8_t {
    kIdle = 0,
    kAlert = 1,
    kAttack = 2,
    // Walking back to the route after a pursuit, and refusing to start another
    // one on the way. Without a state of its own the agent re-acquires the
    // target it just broke off from on the very next tick and never returns.
    kReturn = 3,
    // The target is in sight but no attack can reach it yet: a chaser closes,
    // a sentry -- which has no reach to fall short of -- never is. (AI plan
    // D4: Attack is the same pursuit once something can hit.)
    kChasing = 4,
    // Sight lost mid-pursuit, still inside forget_ticks: a chaser walks to
    // where it last saw the target, a sentry turns to face it. Seeing it again
    // resumes the pursuit; forgetting it ends the engagement.
    kSearch = 5,
    // A hunter walking to where the shared table says its target is, which it
    // cannot see yet (D10). Seeing anything hostile alerts it as from Idle.
    kSeek = 6,
};

// The pursuit proper: something to close on or to hit.
inline bool is_pursuing(AgentSentryState state) {
    return state == AgentSentryState::kChasing || state == AgentSentryState::kAttack;
}

// How a pursuer gets to its target on foot, as the navmesh last said.
enum class AgentChaseReach : std::uint8_t {
    // No navmesh, or the agent off it: straight at it, as it always was.
    kUnknown = 0,
    kStraight = 1,
    // Round something: it walks chase_route.
    kRoute = 2,
    // No way there on foot: it goes back to where it was alerted.
    kUnreachable = 3,
};

// The agent has a target, or had one recently enough that it has not given up
// on it yet. A squad holds while a member is engaged, and an on_alert spawner
// only calls while its carrier is.
inline bool is_engaged(AgentSentryState state) {
    return state == AgentSentryState::kAlert || is_pursuing(state) ||
           state == AgentSentryState::kSearch;
}

// Further than this from its slot a squad member is on its way back rather than
// settling into place.
inline constexpr float kSquadAwayFromSlotMeters = 3.0f;
// Or this far above or below it: a member that fell off a canopy road stands
// right under its slot, 20 m down, and walking the formation's line keeps it
// there. Above a stair's or a ramp's rise over the slot radius.
inline constexpr float kSquadAwayFromSlotHeightMeters = 4.0f;

// What a squad member needs to know about the squad, which is very little: the
// point it should be standing on and the squad's travel velocity. The route,
// formation and progress all live on the PatrolGroup, so the controller can
// walk a patrol without knowing that routes exist.
//
// has_slot false is every agent that is not in a squad, and it leaves the
// chaser behaving exactly as it did before squads existed.
struct AgentPatrolRuntimeState {
    std::uint32_t group_id = 0;
    KernelVec3 slot{0.0f, 0.0f, 0.0f};
    // The slot was fitted to the navmesh this tick (fit_squad_slots): it is on
    // walkable ground, and its y is that ground's height, so a member one
    // layer below it can be told from one standing in it.
    bool slot_on_navmesh = false;
    // Zero while holding or finished; otherwise members keep walking even
    // inside the slot radius, and use their full move speed to catch up.
    KernelVec3 travel_velocity{0.0f, 0.0f, 0.0f};
    bool has_slot = false;
    // Where the agent stood when it broke off to give chase. The leash is
    // measured from here rather than from the slot, so "how far a pursuit may
    // drag a patrol" is a property of the pursuit and does not change as the
    // squad moves on.
    KernelVec3 leash_anchor{0.0f, 0.0f, 0.0f};
    // Where the squad itself is, which the route keeps on walkable ground. A
    // slot is that plus a formation offset, and can be over an edge.
    KernelVec3 squad_point{0.0f, 0.0f, 0.0f};
    // Finding its way back to the slot (update_squad_returns). Only meaningful
    // while it is away from it.
    bool returning = false;
    std::uint32_t return_replan_in = 0;
    std::uint32_t return_ticks = 0;
    KernelVec3 return_progress_position{0.0f, 0.0f, 0.0f};
    std::uint32_t return_stalled_ticks = 0;
    // No way back found and the straight line went nowhere: it stops walking
    // into the wall and turns its back on it for this long, then tries again.
    std::uint32_t return_stranded_ticks = 0;
};

// What an agent is there to do, which picks the controller that runs it
// (docs/AI_CONTROLLER_PLAN.md D1, D2; names from docs/AI_BEHAVIOR_PLAN.md B8).
// A template names a default; whatever spawned the agent may choose instead,
// and set_behavior may change it at runtime. Sentry runs the sentry
// controller; every other role runs the chaser, which asks agent_behavior_for
// what the role does differently.
enum class AgentControllerRole : std::uint8_t {
    kNone = 0,
    kSentry,
    // Stands its ground and fights what it sees.
    kGuard,
    // Walks the route it was given whenever it has nothing to fight.
    kPatrol,
    // A member of a patrol template's squad: holds its slot in the formation.
    // Only the squad makes these.
    kSquad,
    // Goes looking for a target it has not seen (AI plan D2, D10): the chaser,
    // with a shared table of every hostile's position to walk towards.
    kHunter,
    // Goes after one target it was given, and nothing else, until that target
    // is gone or it gives up (docs/AI_BEHAVIOR_PLAN.md §5.1). Only
    // set_behavior makes one: nothing authored knows a target's net id.
    kLockTarget,
    // Follows its owner -- the player whose peer it carries, or one
    // set_behavior names -- and fights what it meets on the way
    // (docs/SUMMON_FOLLOW_PLAN.md §6). With no owner it is a guard.
    kFollow,
};

// Who a hunter goes after (D10).
enum class HunterTargetSource : std::uint8_t {
    // The nearest hostile, re-chosen as they move.
    kNearestHostile = 0,
    // Whatever the agent that spawned it was fighting: reinforcements.
    kInherited = 1,
};

// What a hunter does once its target is gone for good -- dead, gone from the
// world -- rather than merely out of sight.
enum class HunterOnTargetLost : std::uint8_t {
    kNearestHostile = 0,
    // Stays where it is as a guard.
    kGuard = 1,
};

struct AgentHunterTuning {
    HunterTargetSource target_source = HunterTargetSource::kNearestHostile;
    HunterOnTargetLost on_target_lost = HunterOnTargetLost::kNearestHostile;
    // How often it re-reads where its target is and re-paths there. Each
    // hunter's first is staggered by its net id, so a crowd spreads the work.
    std::uint32_t repath_ticks = 60;
};

// What a lock_target becomes once its target is gone or it gives up (B5).
enum class LockTargetOnLost : std::uint8_t {
    kGuard = 0,
    kHunter = 1,
};

// Bit per relation a lock_target may be pointed at (B9). Only hostile is
// accepted this round; the field is there so allowing an ally (a heal) is a
// load-check change, not a format change.
inline constexpr std::uint8_t kLockTargetRelationHostile = 1u << 0;

// `behaviors.lock_target` (docs/AI_BEHAVIOR_PLAN.md §5.1).
struct AgentLockTargetTuning {
    LockTargetOnLost on_target_lost = LockTargetOnLost::kGuard;
    // Ticks in a row without seeing its target before it gives up. Zero never
    // gives up while the target lives.
    std::uint32_t give_up_ticks = 600;
    // How often it re-paths to where its target is while it cannot see it.
    std::uint32_t repath_ticks = 60;
    std::uint8_t target_relations = kLockTargetRelationHostile;
};

// What a spawn source asks of the agents it makes (plan D1): authored as a
// `controller:` block on a spawn_group, a spawner or a world rule, and set to
// patrol by a squad for its own members. Empty means the template's default
// controller and no route.
struct AgentControllerSpec {
    // kNone keeps the template's default_controller_role.
    AgentControllerRole role = AgentControllerRole::kNone;
    // World space. Only a patrol follows one, and a patrol needs one.
    std::vector<KernelVec3> route;
    // kHunter only: overrides the template's behaviors.hunter when set.
    bool has_hunter = false;
    AgentHunterTuning hunter;
    // kLockTarget only, and required there: who to go after.
    std::uint32_t target_net_id = 0;
    // kGuard only: where it stands guard, world space. Without one a guard
    // takes where it first goes idle (B4).
    bool has_anchor = false;
    KernelVec3 anchor{0.0f, 0.0f, 0.0f};
    // kFollow only, and required there when set_behavior makes one: whom to
    // follow. A template's default follow takes the player its peer is.
    std::uint32_t owner_net_id = 0;

    bool empty() const {
        return role == AgentControllerRole::kNone && route.empty() && !has_hunter &&
            target_net_id == 0u && !has_anchor && owner_net_id == 0u;
    }

};

// One agent a director just made, and what it asked of it. Directors only
// report these: the runtime applies them once it has discovered the agent.
struct SpawnedControllerSpec {
    std::uint32_t net_id = 0;
    AgentControllerSpec spec;
    // The agent that spawned it, when one did (a spawner's carrier): whose
    // target an inherited hunter takes.
    std::uint32_t source_net_id = 0;
    // The agent made with it for it to ride (mount_agent). It is asked the
    // same thing: seated, it is the one that walks.
    std::uint32_t mount_net_id = 0;
    // Whom it is already fighting as it appears, in sight or not; 0 for none.
    std::uint32_t engage_net_id = 0;
};

// The most skills one agent may carry (AI plan D13).
inline constexpr std::size_t kMaxAgentSkills = 8;

struct AgentSentryRuntimeState {
    std::uint32_t self_id = 0;
    AgentSentryState state = AgentSentryState::kIdle;
    std::uint32_t state_ticks = 0;
    std::uint32_t lost_target_ticks = 0;
    std::uint32_t patrol_rotation_tick = 0;
    std::uint32_t patrol_rotation_step = 0;
    std::uint32_t ballistic_retry_ticks = 0;
    std::uint32_t target = 0;
    // Where the agent's attention is (AI plan D6): the target's feet while it
    // is in sight, and where it was last seen after. Search walks or turns to
    // it. Cleared when the engagement ends.
    bool has_attention_point = false;
    KernelVec3 attention_point{0.0f, 0.0f, 0.0f};
    // This alert began with a hit, so it runs alert_on_damage_ticks.
    bool alerted_by_damage = false;
    // This alert was passed on by a squad-mate. With no target of its own the
    // agent is hearsay: it looks, and it does not pass the alert on.
    bool alerted_by_squad = false;
};

// The sentry knobs an agent runs on. These are authored per actor template
// (`ai.sentry` in an entity template), so they live on the agent rather than on
// the controller: one server ticks agents from several templates at once -- a
// patrolling walker and a stationary artillery sentry in the same wave -- and a
// single controller-wide config would silently give all of them whichever
// template the catalog's `enemy:` entry happens to name.
struct AgentSentryConfig {
    std::uint32_t alert_ticks = 90;
    // The alert after being hit (AI plan D6): long enough to turn round, not
    // the warning alert_ticks gives a target that has not fired yet.
    std::uint32_t alert_on_damage_ticks = 15;
    std::uint32_t forget_ticks = 150;
    std::uint32_t ballistic_retry_cooldown_ticks = 30;
    std::uint32_t patrol_rotation_interval_ticks = 30;
    float patrol_rotation_min_degrees = 15.0f;
    float patrol_rotation_max_degrees = 30.0f;
    float move_speed_meters_per_second = 0.0f;
    // The template's movement.sprint speed, or 0 when it only runs
    // (docs/SLIP_SPRINT_STAMINA_PLAN.md §5).
    float sprint_speed_meters_per_second = 0.0f;
    std::uint16_t weapon_id = UINT16_MAX;
    BallisticAimProfile ballistic_aim;
    // The weapon's charge time when its fire action charges (D21), else 0.
    std::uint32_t charge_ticks = 0;
    std::uint16_t animation_idle = 0;
    std::uint16_t animation_attack = 0;
};

// An agent that is still walking out of whatever spawned it.
//
// While this is active the agent is not the AI's: the controllers skip it, the
// entry pass drives it, and its movement mask is the spawner's rather than its
// template's. Everything here is resolved when the request is attached, so the
// pass itself needs nothing but the agent.
struct AgentEntryRuntimeState {
    bool active = false;
    // Where it is walking to, in world space.
    KernelVec3 exit{0.0f, 0.0f, 0.0f};
    // Ticks to wait before setting off, which is how a wave leaves one at a
    // time. It stands still inside the carrier until then.
    std::uint32_t hold_ticks = 0;
    // The budget for the walk itself. At zero the agent is released wherever it
    // stands: a door blocked by something the walk cannot push aside must not
    // strand it.
    std::uint32_t remaining_ticks = 0;
    // The template's own mask, put back the moment the walk ends. Zero is a
    // legal value -- it means the engine default -- so `active` is what says
    // whether a restore is owed, not this.
    std::uint32_t restore_movement_collision_mask = 0;
};

// An authored route a patrol walks while idle: the waypoints joined by
// navmesh corners, walked to the end and back.
struct AgentRoutePatrolState {
    std::vector<KernelVec3> path;
    std::size_t next = 0;
    // +1 walking towards the last point, -1 back towards the first.
    int step = 1;
};

// A skill's `when`, `once` and `shared` (AI plan D15; W5b made them the
// same for every skill type). Every condition given has to hold.
// Continuous: in a state, below a share of health, with or without a status.
// Events, true only on the tick they happen: entering a state, spawning,
// being hit. A weapon skill is drawn only when the agent is free to switch,
// so an event arms it instead, until it is fired.
struct AgentSkillCondition {
    bool has_when_state = false;
    AgentSentryState when_state = AgentSentryState::kIdle;
    bool has_on_state_enter = false;
    AgentSentryState on_state_enter = AgentSentryState::kIdle;
    bool on_spawn = false;
    bool on_damaged = false;
    float hp_below = 0.0f;
    std::string missing_status_ref;
    std::uint32_t missing_status_id = 0;
    // when.status: only while the agent has this status.
    std::string status_ref;
    std::uint32_t status_id = 0;
    // Used at most once in the agent's life.
    bool once = false;
    // `shared: {group, max_active, cooldown_ticks}` (M3): see
    // SharedSkillLedger. An empty group shares nothing.
    std::string shared_group;
    std::uint32_t shared_max_active = 0;
    std::uint32_t shared_cooldown_ticks = 0;

    bool has_event() const { return has_on_state_enter || on_spawn || on_damaged; }
    bool has_continuous() const {
        return has_when_state || hp_below > 0.0f || !missing_status_ref.empty() ||
            !status_ref.empty();
    }
    bool reads_statuses() const { return missing_status_id != 0u || status_id != 0u; }
    // The continuous conditions, given whether the agent has each status
    // (has_status(id)).
    template <typename HasStatus>
    bool holds(AgentSentryState state, std::uint32_t hp, std::uint32_t max_hp,
               HasStatus&& has_status) const {
        if (has_when_state && state != when_state) return false;
        if (hp_below > 0.0f &&
            !(max_hp > 0u &&
              static_cast<float>(hp) < hp_below * static_cast<float>(max_hp))) {
            return false;
        }
        if (missing_status_id != 0u && has_status(missing_status_id)) return false;
        if (status_id != 0u && !has_status(status_id)) return false;
        return true;
    }
    // The events, this tick.
    bool fired(bool spawned, bool entered, AgentSentryState state, bool damaged) const {
        return (!has_on_state_enter || (entered && state == on_state_enter)) &&
            (!on_spawn || spawned) && (!on_damaged || damaged);
    }
};

struct AgentRuntimeState {
    std::uint32_t net_id = 0;
    // On another agent's back (AgentRuntimeManager::mount_agent): it chooses
    // whom the two of them fight, through the mount's eyes, and never walks,
    // leaps or charges -- the mount does. Kept after it is thrown, with
    // `riding` false: which one was its.
    std::uint32_t mount_net_id = 0;
    bool riding = false;
    // Carrying one: it sees whom its rider fights, and nobody else.
    std::uint32_t rider_net_id = 0;
    std::uint32_t rider_target = 0;
    // Its rider is in a rooted swing: it stands still and turns to their
    // target for it, as the rider would on foot, until the turn is locked.
    bool rider_rooted = false;
    bool rider_turn_locked = false;
    // The cast a mount was last made for (riding.summon_weapon).
    std::uint32_t summoned_instance_id = 0;
    // Selects which controller and which tuning this agent runs under; agents
    // spawned from different templates share one runtime list.
    std::uint32_t actor_template_id = 0;
    // Resolved once, when the runtime first discovers the agent.
    AgentControllerRole controller_role = AgentControllerRole::kNone;
    KernelVec3 position{0.0f, 0.0f, 0.0f};
    KernelVec3 velocity{0.0f, 0.0f, 0.0f};
    std::uint16_t hp = kAgentInitialHp;
    std::uint16_t max_hp = kAgentInitialHp;
    // Legacy ABI mirror only; AI intent and presentation do not depend on it.
    std::uint16_t animation_state = 0;
    std::uint32_t target_player_net_id = 0;
    std::uint32_t next_input_seq = 1;
    std::uint32_t next_action_instance_id = 1;
    // A charging attack (D21): the action instance being charged and how many
    // held inputs it has had since the press.
    std::uint32_t charging_action_instance_id = 0;
    std::uint32_t charge_inputs = 0;
    AgentSentryRuntimeState sentry{};
    // Resolved once from this agent's own actor template when the runtime first
    // discovers it; see AgentRuntimeManager::sync_agents_from_kernel.
    AgentSentryConfig sentry_config{};
    // Patrol only: the route it was given, walked whenever it
    // has nothing to fight. Empty for everyone else.
    AgentRoutePatrolState route_patrol{};
    // Chaser only (ai.locomotion.orbit): the loop it walks round its target.
    AgentOrbitState orbit;
    // Chaser only: true once the agent has closed inside its stop distance and
    // is holding position, until the target opens the gap back up.
    bool chase_holding = false;
    // Chaser only (chase.retreat): backing off from a target that came too
    // close, for how many ticks so far, and ticks until it may again. Where
    // it stood when the current stall window began, and how many ticks that
    // window has run: a retreat that is not getting anywhere is cornered.
    bool retreating = false;
    std::uint32_t retreat_ticks = 0;
    std::uint32_t retreat_cooldown_ticks = 0;
    KernelVec3 retreat_window_start{0.0f, 0.0f, 0.0f};
    std::uint32_t retreat_window_ticks = 0;
    // Which way it is backing off: an index into the retreat's headings
    // (straight away, then 45 and 90 degrees either side), kept while it
    // stays clear so the agent does not flick between two.
    std::uint8_t retreat_heading = 0;
    // turn_and_run: done running and turning back to face the target, for
    // how many ticks so far.
    bool retreat_turning = false;
    std::uint32_t retreat_turn_ticks = 0;
    // Chaser only. Ticks until a leap it started lands, counted down once per
    // controller tick; zero when it is not leaping. And ticks until it may
    // start another.
    std::uint32_t leap_ticks_to_landing = 0;
    std::uint32_t leap_cooldown_ticks = 0;
    // Chaser only. A leap was just asked for and the kernel's flag has not
    // been read since: the next tick tells whether it armed or was refused.
    // up_a_ledge and the destination are what a refusal backs off for.
    bool leap_awaiting_arm = false;
    bool leap_up_a_ledge = false;
    KernelVec3 leap_destination{0.0f, 0.0f, 0.0f};
    // Chaser only. A leap up a ledge refused at its foot -- the arc ran into
    // the riser -- backs straight off from the target for a run-up first:
    // ticks of it left (zero: none), where it started, and how far it goes.
    // runup_spent: this approach has had its run-up; another refusal waits out
    // the cooldown instead of backing off again.
    std::uint32_t leap_runup_ticks = 0;
    std::uint32_t leap_runup_total_ticks = 0;
    // How far it had backed at the last progress check.
    float leap_runup_window_meters = 0.0f;
    KernelVec3 leap_runup_start{0.0f, 0.0f, 0.0f};
    float leap_runup_meters = 0.0f;
    bool leap_runup_spent = false;
    // Chaser only. The way to its target on foot, asked of the navmesh every
    // so often while it cannot walk straight there (issue_20261125_135253):
    // what the last ask said, the corners to walk when it found a route, the
    // target and the spot it asked for, and ticks until it asks again.
    AgentChaseReach chase_reach = AgentChaseReach::kUnknown;
    std::vector<KernelVec3> chase_route;
    std::size_t chase_route_next = 0;
    std::uint32_t chase_route_target = 0;
    KernelVec3 chase_route_goal{0.0f, 0.0f, 0.0f};
    std::uint32_t chase_route_recheck_ticks = 0;
    // Chaser only. Ticks of wind-up left before a charge is released; ticks
    // the run it released may still take (zero once the kernel's flag shows
    // it ended); the line it runs along; and ticks until another may start.
    std::uint32_t charge_windup_ticks = 0;
    std::uint32_t charge_ticks_left = 0;
    KernelVec3 charge_direction{0.0f, 0.0f, 0.0f};
    std::uint32_t charge_cooldown_ticks = 0;
    // Chaser only (AI plan P4b): the weapon skill it is using, each skill's
    // cooldown, whether to choose again (after a shot, or once the one in hand
    // stops being usable), and its own random stream for the weighted choice,
    // seeded from its net id so a run replays.
    std::uint8_t weapon_skill = 0;
    std::array<std::uint32_t, kMaxAgentSkills> skill_cooldown_ticks{};
    bool choose_weapon = true;
    std::uint32_t skill_random = 0;
    // ai.locomotion.pause: one more than the walking ticks left before the
    // next pause (zero: not drawn yet), and ticks left of the one under way.
    std::uint32_t chase_pause_countdown = 0;
    std::uint32_t chase_pause_ticks_left = 0;
    // ai.locomotion.approach (playtest 2026-12-18 item 21). The style, drawn
    // once (0: not yet; AgentApproachStyle), off a stream of its own so the
    // skill draws above stay what they were.
    std::uint8_t approach_style = 0;
    std::uint32_t approach_random = 0;
    // Sidestep: ticks in a row it has been aimed at by a firing player, ticks
    // until another may start, and how many this approach has had. A leap
    // under way that is a sidestep swings nothing on landing.
    std::uint32_t sidestep_aimed_ticks = 0;
    std::uint32_t sidestep_cooldown_ticks = 0;
    std::uint32_t sidesteps_this_approach = 0;
    bool leap_is_sidestep = false;
    // Flank: which way round (+1 / -1, 0: not drawn) and how far, drawn once;
    // this approach's phase (0 not started, 1 heading for the point, 2 cut in
    // or given up); the bearing from the target to the point; ticks left on
    // it; when the way is next checked, and where the target stood then.
    std::int8_t flank_side = 0;
    float flank_angle_degrees = 0.0f;
    std::uint8_t flank_phase = 0;
    KernelVec3 flank_bearing{0.0f, 0.0f, 0.0f};
    std::uint32_t flank_ticks_left = 0;
    std::uint32_t flank_recheck_ticks = 0;
    KernelVec3 flank_checked_target{0.0f, 0.0f, 0.0f};
    // The last action instance it saw start: a new one that is not a reload is
    // the weapon in hand going off, which is when its cooldown starts and the
    // next draw is due -- not when the input asking for it was sent, which an
    // action still recovering ignores.
    std::uint32_t seen_action_instance_id = 0;
    // Weapon skills' `when` and `once` (W5b), by weapon-skill index: which
    // have been fired once, which an event has armed (held until fired), and
    // what on_spawn / on_state_enter compare against.
    std::uint32_t weapon_skills_used_once = 0;
    // The cast under way (W5b, M2): its action instance and weapon skill, the
    // players it shares its commits between (its target first), and the
    // commits it stops after (0: the action's own count).
    std::uint32_t cast_instance_id = 0;
    std::uint8_t cast_skill = 0;
    std::vector<std::uint32_t> cast_targets;
    std::uint32_t cast_shots = 0;
    // The rooted swing under way (a weapon skill's `rooted`): its action
    // instance, and how many more ticks it may turn.
    std::uint32_t rooted_instance_id = 0;
    std::uint32_t rooted_turn_ticks_left = 0;
    bool rooted_now = false;
    // Where it last aimed while it still turned: what an arcing throw keeps
    // once its direction is locked, up as well as round.
    KernelVec3 rooted_aim{};
    // Set by a boss's phases (W5b, K5); zero keeps the template's.
    float chase_stop_override_meters = 0.0f;
    float chase_resume_override_meters = 0.0f;
    float retreat_trigger_override_meters = 0.0f;
    std::uint32_t weapon_skills_armed = 0;
    bool weapons_seen_spawn = false;
    AgentSentryState weapons_last_state = AgentSentryState::kIdle;
    // Item skills (AI plan P5): whether its template has any, the inventory
    // they live in (made the first time they are needed), each skill's item
    // instance, cooldown and used-once bit, and what on_spawn / on_state_enter
    // compare against.
    bool has_item_skills = false;
    KernelInventoryContainerId item_container = 0;
    std::array<KernelItemInstanceId, kMaxAgentSkills> item_instances{};
    std::array<std::uint32_t, kMaxAgentSkills> item_cooldown_ticks{};
    std::uint32_t items_used_once = 0;
    bool items_seen_spawn = false;
    AgentSentryState items_last_state = AgentSentryState::kIdle;
    std::uint32_t next_item_request = 1;
    // Hunter only (AI plan P6a): its tuning, its target, and the path the
    // manager last found towards it, with the ticks until it looks again.
    AgentHunterTuning hunter{};
    std::uint32_t hunt_target = 0;
    // A lock_target walks these too, towards its own target, and a guard
    // walks them home to its post.
    std::vector<KernelVec3> seek_path;
    std::size_t seek_next = 0;
    std::uint32_t seek_repath_in = 0;
    // Guard only: its post (docs/AI_BEHAVIOR_PLAN.md §12.11), where it goes
    // back to whenever it has nothing to fight. Unset until it first goes
    // idle, which then sets it to where it stands.
    bool has_guard_anchor = false;
    KernelVec3 guard_anchor{0.0f, 0.0f, 0.0f};
    // Guard only: where it stood when the current walk home last got
    // anywhere, and how many ticks it has walked since without doing so.
    KernelVec3 guard_home_progress_position{0.0f, 0.0f, 0.0f};
    std::uint32_t guard_home_stalled_ticks = 0;
    // The peer the kernel says it belongs to: its summoner's, for a summon
    // (docs/SUMMON_FOLLOW_PLAN.md E1); zero for the server's own agents.
    std::uint32_t owner_peer = 0;
    // Follow only (§6): who it follows, read each tick off the actor
    // snapshot; whether it is holding still near them; and when it next
    // re-paths to where they have got to (it walks seek_path).
    std::uint32_t follow_owner = 0;
    bool follow_owner_alive = false;
    KernelVec3 follow_owner_position{0.0f, 0.0f, 0.0f};
    bool follow_holding = false;
    std::uint32_t follow_repath_in = 0;
    KernelVec3 follow_path_goal{0.0f, 0.0f, 0.0f};
    // Lock_target only: its tuning, who it is after, and how long it has gone
    // without seeing them.
    AgentLockTargetTuning lock_tuning{};
    std::uint32_t lock_target = 0;
    std::uint32_t lock_unseen_ticks = 0;
    // When an agent command last changed its behavior (B11), on the manager's
    // own tick count. Internal switches neither set nor wait for it.
    bool remote_switched = false;
    std::uint64_t last_remote_switch_tick = 0;
    // Its vision cone is switched off while nothing hostile is near enough to
    // see (D11). The cone's range, read once when the agent is discovered; 0
    // when it has none, which leaves vision alone.
    bool vision_off = false;
    float vision_reach_meters = 0.0f;
    AgentPatrolRuntimeState patrol{};
    AgentEntryRuntimeState entry{};
    // Whether the agent was engaged when its controller last ran, so that an
    // engagement starting can be told from one carrying on. Only kept for
    // agents that carry an on_alert spawner; nothing else reads it.
    bool engaged_last_tick = false;
};

// Where each agent sits in the manager's list.
//
// Every phase after the resync used to find an agent by walking that list:
// the squad runtime does it three or four times per member, and the resync
// itself did it once per actor the kernel reported. All of them were quadratic
// in the population for a lookup that is a hash.
//
// It describes exactly one list and goes stale the moment that list is
// reordered or shortened, so whoever owns the list rebuilds it at every
// mutation rather than at every read.
class AgentIndex {
public:
    static constexpr std::size_t kNotFound = static_cast<std::size_t>(-1);

    void rebuild(const std::vector<AgentRuntimeState>& agents) {
        // Sorted pairs rather than a hash map, because this is rebuilt every
        // tick and thrown away: an unordered_map allocates a node per entry on
        // every rebuild, which measured slower than the linear scan it was
        // replacing at the population this server actually runs. Clearing a
        // vector keeps its buffer, so after the first tick nothing allocates.
        entries_.clear();
        entries_.reserve(agents.size());
        for (std::size_t position = 0; position < agents.size(); ++position) {
            entries_.push_back(Entry{
                agents[position].net_id,
                static_cast<std::uint32_t>(position)});
        }
        std::sort(
            entries_.begin(),
            entries_.end(),
            [](const Entry& lhs, const Entry& rhs) {
                return lhs.net_id < rhs.net_id;
            });
    }

    std::size_t find(std::uint32_t net_id) const {
        const auto found = std::lower_bound(
            entries_.begin(),
            entries_.end(),
            net_id,
            [](const Entry& entry, std::uint32_t value) {
                return entry.net_id < value;
            });
        if (found == entries_.end() || found->net_id != net_id) {
            return kNotFound;
        }
        return found->position;
    }

private:
    struct Entry {
        std::uint32_t net_id = 0;
        std::uint32_t position = 0;
    };

    std::vector<Entry> entries_;
};

// The agents one controller drives this tick.
//
// Pointers into the manager's own list rather than copies of it. A controller
// mutates the entry it was handed, so a batch of copies had to be walked
// afterwards and matched back by net_id -- another quadratic loop, on top of
// copying a 200-byte struct per agent in each direction.
using AgentBatch = std::vector<AgentRuntimeState*>;

// Every agent in `agents`, as one batch. The manager splits its list by actor
// template and never uses this; it is for callers driving a single controller
// over a single list, which is what the tests and benches do.
inline AgentBatch whole_batch(std::vector<AgentRuntimeState>* agents) {
    AgentBatch batch;
    if (agents == nullptr) {
        return batch;
    }
    batch.reserve(agents->size());
    for (AgentRuntimeState& agent : *agents) {
        batch.push_back(&agent);
    }
    return batch;
}

}  // namespace network_example::game_server

#endif  // GAME_SERVER_AGENT_RUNTIME_H_
