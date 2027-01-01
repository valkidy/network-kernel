#ifndef GAME_SERVER_AGENT_CHASER_CONTROLLER_H_
#define GAME_SERVER_AGENT_CHASER_CONTROLLER_H_

#include <optional>
#include <vector>

#include "game_server/src/actor_intent_executor.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/agent_sentry_controller.h"
#include "game_server/src/ai_perception_adapter.h"
#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

class PatrolNavigation;

// A leap at the target before the swing: when the target is within reach of a
// leap but not of the weapon, the agent jumps to land `landing_distance_meters`
// short of it, on a flight the kernel solves to land there on a known tick.
// Inert while max_distance_meters is zero, which is every chaser authored
// before leaps existed.
// One weapon skill as the chaser runs it (AI plan D13, D14): how to fire the
// weapon -- its own aim and charge, not the template's first weapon's -- and
// when it may.
struct AgentWeaponSkill {
    ActorIntentExecutorConfig executor;
    // Origin to origin. A max of zero is no limit.
    float range_min_meters = 0.0f;
    float range_max_meters = 0.0f;
    // Drawn from cooldown_ticks..cooldown_max_ticks on each shot; a max at or
    // below the min is a fixed cooldown.
    std::uint32_t cooldown_ticks = 0;
    std::uint32_t cooldown_max_ticks = 0;
    std::uint32_t weight = 1;
    // when / once / shared (W5b).
    AgentSkillCondition when;
    // M2: see AgentSkillConfig::spread and shots.
    bool spread = false;
    std::uint32_t shots_base = 0;
    std::uint32_t shots_per_player = 0;
    std::uint32_t shots_max = 0;
    // See AgentSkillConfig::rooted. How many ticks into the swing it still
    // turns: the first commit's offset less turn_lock_ticks.
    bool rooted = false;
    std::uint32_t turn_ticks = 0;
    // Carried, never swung: the contact weapon of an agent with only a charge.
    bool held_only = false;
};

// Whether net_id has status_id now; `scratch` holds the query between calls.
bool agent_has_status(
    KernelHandle* kernel,
    std::uint32_t net_id,
    std::uint32_t status_id,
    std::vector<KernelStatusEffectView>* scratch);

struct AgentLeapTuning {
    // The band, measured between origins like attack_range_meters. Below
    // min_distance_meters it just walks the rest.
    float min_distance_meters = 0.0f;
    float max_distance_meters = 0.0f;
    // Where it lands, short of the target, measured the same way. Inside the
    // attack range, or it lands and still has to walk.
    float landing_distance_meters = 0.0f;
    // How high a level leap peaks; this is what sets its airtime.
    float apex_meters = 0.6f;
    // How much of the airtime is the fall, 0 to 1: it then hangs on the way up
    // and drops, in the same time altogether. Zero: gravity's own arc.
    float fall_share = 0.0f;
    // A long leap is stretched to stay under this. Zero: no cap.
    float max_horizontal_speed_meters_per_second = 0.0f;
    // The highest it leaps up: a target standing more than this above its
    // feet is not leapt at, however near. Zero: no cap.
    float max_rise_meters = 0.0f;
    // Ticks after one leap lands before the next may start, drawn from
    // cooldown_ticks..cooldown_max_ticks (a max at or below the min: fixed).
    std::uint32_t cooldown_ticks = 90;
    std::uint32_t cooldown_max_ticks = 0;
    // Start the swing this many ticks before the landing, so a wind-up of the
    // same length puts the hit on touchdown. Zero swings once it is down.
    std::uint32_t attack_lead_ticks = 0;
    // The weapon swung on the way down (its sp_attack's on_landing.weapon):
    // one of the agent's weapon skills, chosen for the landing.
    std::uint32_t on_landing_weapon_id = 0;
};

// A charge at the target: when it stands inside the band, the agent stops and
// winds up for windup_ticks, still turning to face it, then runs straight at
// where it stood at release (Kernel_ServerEnqueueEntityCharge), overshooting
// by overshoot_meters. The run carries the melee weapon `weapon_id`'s contact;
// it stops on the first hit, on a wall (staggering the agent), on a body, on a
// stagger, or when the distance is covered. Inert while max_distance_meters is
// zero, which is every chaser authored before charges existed.
struct AgentChargeTuning {
    // The band, origin to origin like attack_range_meters.
    float min_distance_meters = 0.0f;
    float max_distance_meters = 0.0f;
    // Standing still and facing the target before the run: the telegraph.
    std::uint32_t windup_ticks = 0;
    float speed_meters_per_second = 0.0f;
    // Run this far past where the target stood, so a target that holds still
    // is reached rather than stopped short of.
    float overshoot_meters = 1.0f;
    // Ticks after one charge ends before the next may wind up, drawn like
    // the leap's.
    std::uint32_t cooldown_ticks = 90;
    std::uint32_t cooldown_max_ticks = 0;
    // The skill's `when`: only while it holds may a wind-up start. Continuous
    // conditions only; the catalog refuses a charge any other.
    AgentSkillCondition when;
    // The target may stand at most this far above or below; zero is any.
    float max_height_difference_meters = 0.0f;
    // Only at a target it could walk straight to, by the navmesh: not across a
    // gap or through a wall. To where the target stands, not past it, so a
    // target at an edge can still lure the run over it. Both this and the
    // height are asked again at release, where failing costs the cooldown.
    bool needs_walkable_line = false;
    // A melee weapon in the loadout. Not the one the chaser swings.
    std::uint8_t weapon_id = 0;
    // Shown while winding up. Defaults to the sentry's idle.
    std::uint16_t windup_animation = 0;
    bool has_windup_animation = false;
};

// How a retreat gets away (docs/AI_RANGED_RETREAT_PLAN.md §13).
enum class AgentRetreatStyle : std::uint8_t {
    // Facing the target, walking backwards, still able to fire.
    kBackpedal = 0,
    // Turned away, running for run_ticks, then turning back to face it. Holds
    // its fire throughout. The only style for a legged rig, whose body turns
    // to the way it walks anyway.
    kTurnAndRun = 1,
};

// Backing off from a target that has come too close
// (`ai.locomotion.retreat`, docs/AI_RANGED_RETREAT_PLAN.md). Opt-in:
// trigger_distance_meters zero leaves the rest unread, which is every chaser
// authored before this existed. Only while pursuing. A legged rig may only
// turn_and_run: its body turns to the way it walks, and with it its eyes. A
// squad member backs off like anyone else; its squad leash still bounds how
// far, and it walks back to its slot once the fight is over.
struct AgentRetreatTuning {
    AgentRetreatStyle style = AgentRetreatStyle::kBackpedal;
    // Closer than this, origin to origin, and it starts backing off.
    float trigger_distance_meters = 0.0f;
    // Backed off this far, it stops. Inside the hold band, so it does not
    // turn round and close again.
    float target_distance_meters = 0.0f;
    // Fraction of the template's move speed, 0..1.
    float input_magnitude = 1.0f;
    // A target that keeps coming is faster than anything that backs off, so
    // a retreat that has not opened the gap by now gives up and fights where
    // it stands.
    std::uint32_t max_ticks = 90;
    // After a retreat ends, however it ended, how long before another.
    std::uint32_t cooldown_ticks = 150;
    // Whether it keeps shooting while it backs off. Always false for
    // turn_and_run: its back is to the target.
    bool fire_while_retreating = true;
    // turn_and_run only: how long it runs before it turns back. A fixed time,
    // not a distance; target_distance_meters and max_ticks are backpedal's.
    std::uint32_t run_ticks = 0;
    // turn_and_run only: it sprints while it runs (docs/SLIP_SPRINT_STAMINA_PLAN.md
    // §5), as far as its stamina lets it. Needs the template's movement.sprint.
    bool sprint = false;
};

// A pause in a pursuit (`ai.locomotion.pause`): after closing for a while it
// stops where it is, still facing the target, then comes on again -- so a
// chaser reads as sizing the player up instead of homing in like a missile.
// Both lengths are drawn afresh each time, min..max inclusive. Only ticks it
// actually walks count towards the next pause, and none starts while it backs
// off, leaps or charges. every_min_ticks of zero turns it off.
struct AgentChasePauseTuning {
    std::uint32_t every_min_ticks = 0;
    std::uint32_t every_max_ticks = 0;
    std::uint32_t for_min_ticks = 0;
    std::uint32_t for_max_ticks = 0;
};

// How one agent of a template closes on its target (`ai.locomotion.approach`,
// playtest 2026-12-18 item 21). Drawn once per agent, the first tick it is
// controlled, and kept. kUndrawn is "not drawn yet".
enum class AgentApproachStyle : std::uint8_t {
    kUndrawn = 0,
    kDirect = 1,
    kSidestep = 2,
    kFlank = 3,
};

// A sideways leap off a player's line of fire (`approach.sidestep`): while a
// player within within_meters aims at the agent -- the aim line passes within
// aim_miss_meters of it, turned into an angle and held to aim_*_degrees -- and
// is firing or charging a weapon that is not harmless (or stopped less than
// firing_grace_ticks ago), for reaction_ticks in a row, it leaps a
// distance_meters drawn sideways, with probability chance. Either way the next
// one waits out a cooldown. No swing on landing.
struct AgentSidestepTuning {
    float distance_min_meters = 2.0f;
    float distance_max_meters = 4.0f;
    float apex_meters = 0.4f;
    float within_meters = 25.0f;
    float aim_miss_meters = 1.2f;
    float aim_min_degrees = 4.0f;
    float aim_max_degrees = 10.0f;
    std::uint32_t reaction_ticks = 8;
    float chance = 0.6f;
    std::uint32_t cooldown_ticks = 45;
    std::uint32_t cooldown_max_ticks = 90;
    std::uint32_t max_per_approach = 2;
    std::uint32_t firing_grace_ticks = 15;
};

// Round to the target's side, then in (`approach.flank`): it heads for the
// point radius_meters from the target on a bearing turned angle_degrees
// (drawn once per agent, either way round) from the line it came in on, and
// cuts in once within arrive_meters of it or closer to the target than
// radius_meters.
struct AgentFlankTuning {
    float radius_meters = 7.0f;
    float angle_min_degrees = 70.0f;
    float angle_max_degrees = 110.0f;
    float arrive_meters = 1.5f;
};

struct AgentApproachTuning {
    // Relative weights; all zero (the default) is every agent direct, which
    // is every template authored before approaches existed.
    std::uint32_t weight_direct = 0;
    std::uint32_t weight_sidestep = 0;
    std::uint32_t weight_flank = 0;
    // Within this of the target, origin to origin, every style closes
    // straight in.
    float direct_within_meters = 3.5f;
    AgentSidestepTuning sidestep;
    AgentFlankTuning flank;
};

// The style an agent draws from `approach`, off its own approach stream (not
// the skill stream, which this leaves as it was). Exposed for tests.
AgentApproachStyle draw_approach_style(
    const AgentApproachTuning& approach, AgentRuntimeState* agent);

// Whether `threat` aims at a body standing at `agent_feet`, by `sidestep`'s
// range and angle. Firing is the caller's business. Exposed for tests.
bool sidestep_aimed_at(
    const AgentSidestepTuning& sidestep,
    const PlayerThreat& threat,
    const KernelVec3& agent_feet);

// Where a sidestep `distance` metres along `lateral` (a horizontal unit
// vector) from `from` would land, or nothing when it would not be safe: off
// the navmesh, up or down a step, not walkable straight there, at a ledge's
// edge, or onto another actor. With no navmesh only the actors are checked.
// Exposed for tests.
std::optional<KernelVec3> sidestep_landing(
    const KernelVec3& from,
    const KernelVec3& lateral,
    float distance,
    const PatrolNavigation* navigation,
    const ActorStateView& actors,
    std::uint32_t self_net_id);

// Movement tuning layered on top of the sentry's perception and attack tuning.
struct AgentChaseTuning {
    // Closer than this and the agent holds still instead of walking into the
    // target. Reopening the gap past `resume_distance_meters` starts it moving
    // again; the two thresholds must differ or the agent oscillates on the
    // boundary.
    float stop_distance_meters = 2.0f;
    float resume_distance_meters = 3.0f;
    // Fraction of the template's move speed to chase at, 0..1.
    float input_magnitude = 1.0f;
    // How close the target must be before the agent will actually attack.
    // Visibility is the sentry's gate and it reaches as far as the vision cone,
    // which is much further than a melee weapon does -- without a gate of its
    // own a chaser carrying one swings through empty air the moment it sees
    // anything. Zero means no gate, which is what a chaser carrying a ranged
    // weapon wants and what every chaser did before this field existed.
    //
    // Measured between origins, while the weapon reaches to a target's near
    // edge, so a value equal to the weapon's reach is deliberately on the
    // conservative side of it.
    float attack_range_meters = 0.0f;
    // How far apart, origin to origin, agents of this template keep while
    // they pursue. Their movement capsules do not see one another (a giant's
    // mask is terrain only, and a capsule wide enough for its body cannot
    // walk), so nothing else keeps two that close on one target from standing
    // in each other. While pursuing, each one is pushed away from any other
    // inside this distance; when several pursue the same target the nearest
    // spread round it on a ring between the stop and resume distances, and
    // those that do not fit wait on rings further out. Zero turns both off,
    // which is every chaser authored before this existed. The cost is
    // quadratic in the template's population, so only a template that is
    // never many uses it.
    float spacing_meters = 0.0f;
    // Pursuing a target it sees further off than this, origin to origin and
    // across the ground, it sprints to close the gap (docs/SLIP_SPRINT_STAMINA_PLAN.md
    // §5), as far as its stamina lets it. Zero never sprints. Needs the
    // template's movement.sprint, and must lie past resume_distance_meters.
    float sprint_beyond_meters = 0.0f;
    AgentLeapTuning leap;
    AgentChargeTuning charge;
    AgentRetreatTuning retreat;
    AgentChasePauseTuning pause;
    AgentApproachTuning approach;
    AgentOrbitTuning orbit;
};

// What walking to a squad slot costs and what it tolerates (`behaviors.squad`).
// Inert unless the agent has a slot, so a chaser that is not part of a squad
// reads the same as one authored before any of this existed.
struct AgentSquadTuning {
    // Arrival radius while the squad is stopped, also used when rejoining
    // after pursuit. Moving squads do not stop members inside this radius.
    float slot_radius_meters = 1.0f;
    // Fraction of move speed for arrival at a stopped squad's slot, 0..1.
    // During travel, members match squad velocity and correct formation error
    // up to their template's full move speed.
    float input_magnitude = 0.5f;
    // How far a pursuit may drag the agent from where it broke formation before
    // it gives up and walks back. Zero disables the leash entirely, which is
    // what a chaser with no squad wants and what every chaser did before this
    // field existed.
    float leash_meters = 0.0f;
    // The same, while it can still see its target: turning back with the player
    // in plain sight reads as a bug. Not below leash_meters, and not read when
    // that is zero. 40 m is the kernel's relevance radius; a template whose
    // squad should press harder authors its own.
    float leash_in_sight_meters = 40.0f;
    // Re-engaging while returning needs a threshold of its own, or the agent
    // oscillates on the leash boundary the same way an un-hystereticised chase
    // oscillates on the stop distance. Must be below leash_meters to have any
    // effect; at or above it the agent re-acquires the moment it breaks off.
    float leash_resume_meters = 0.0f;
};

// A guard's or a patrol's leash (AI plan D5; `behaviors.guard`,
// `behaviors.patrol`): how far a pursuit may drag it from where it broke off
// before it gives up and walks back. Measured from that point, like a squad
// member's, and zero turns it off -- it then chases until it loses sight, as
// a garrison did before P2b.
struct AgentLeashTuning {
    float leash_meters = 0.0f;
    // Back within this of where it broke off, it may engage again. Must be
    // below leash_meters; at zero it walks all the way back.
    float leash_resume_meters = 0.0f;
};

// `behaviors.follow` (docs/SUMMON_FOLLOW_PLAN.md §6): holds still within
// stop_meters of its owner and sets off again past resume_meters. Its leash
// is measured from the owner, not from where a chase began: dragged
// leash_meters from them it breaks off and walks back to within
// resume_meters.
struct AgentFollowTuning {
    float stop_meters = 6.0f;
    float resume_meters = 10.0f;
    AgentLeashTuning leash{25.0f, 10.0f};
    // How often it re-paths to where its owner has got to while walking.
    std::uint32_t repath_ticks = 30;
};

struct AgentChaserConfig {
    // Detection, alert timing, forgetting, and firing are the sentry's.
    AgentSentryConfig sentry;
    AgentChaseTuning chase;
    AgentSquadTuning squad;
    // Separate, so a switch at runtime takes the leash of the behavior it
    // switches to (docs/AI_BEHAVIOR_PLAN.md). A hunter is leashed as a guard.
    AgentLeashTuning guard;
    AgentLeashTuning patrol;
    AgentFollowTuning follow;
    // Its weapon skills, in authored order. Left empty, the controller makes
    // one from sentry.weapon_id reaching chase.attack_range_meters -- what a
    // config built in code (the tests) means.
    std::vector<AgentWeaponSkill> weapon_skills;
    // The template's movement gravity, which a leap's airtime is worked out
    // against. Not authored here.
    float gravity_y = -9.81f;
    // Its movement controller is hover: it flies over a cliff rather than off
    // it, so a retreat does not look at the navmesh. Not authored here.
    bool hovers = false;
};

// A sentry that closes on what it sees. It pursues while the target is in
// sight; the tick vision breaks it searches -- walks to where it last saw it --
// until the sentry's forget timer gives up (AI plan P2a).
//
// Given a squad slot it also walks to that slot while nothing is in sight,
// breaks off a pursuit that drags it further than its leash, and walks back.
// The slot moves because the squad does; the controller never sees the route
// that moves it. An agent with no slot behaves exactly as it did before squads
// existed -- including standing still the moment it loses sight, which is the
// behaviour a squad replaces rather than one a squad is layered onto.
class AgentChaserController {
public:
    explicit AgentChaserController(AgentChaserConfig config = {});

    // `frame` is the tick's perception snapshot, taken once for the whole
    // population by the caller.
    // `navigation`, when there is one, keeps a retreat off cliffs and out of
    // walls.
    void tick(
        KernelHandle* kernel,
        const PerceptionFrame& frame,
        const AgentBatch& agents,
        float delta_seconds,
        const PatrolNavigation* navigation = nullptr,
        SharedSkillLedger* shared_skills = nullptr) const;

private:
    AgentChaserConfig config_;
    // The weapon skill a leap swings on landing (chase.leap.on_landing_weapon_id).
    std::uint8_t leap_weapon_skill_ = 0;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_AGENT_CHASER_CONTROLLER_H_
