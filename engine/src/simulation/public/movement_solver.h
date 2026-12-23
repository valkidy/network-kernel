#ifndef SIMULATION_PUBLIC_MOVEMENT_SOLVER_H_
#define SIMULATION_PUBLIC_MOVEMENT_SOLVER_H_

#include <cstdint>
#include <string>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "kernel/public/kernel_types.h"
#include "physics/public/physics_world.h"
#include "sync/public/snapshot.h"
#include "world/public/components.h"

namespace network_example::movement_solver {

glm::vec3 input_move_to_world(const KernelPlayerInput& input);

// Where a teleport (ABI 113) puts an actor: its movement capsule lifted up to a
// metre, swept up to `distance` along the level part of `direction` against
// the static world its walk collides with, stopping short of the first wall,
// then dropped onto the ground within reach below -- or, with none, left in
// the air. False, writing nothing, for an actor with no movement capsule or a
// direction with no level part.
bool teleport_destination(
    physics::PhysicsWorld& physics_world,
    const World& world,
    NetId net_id,
    const glm::vec3& direction,
    float distance,
    glm::vec3* destination);

// Stamina from authored tick counts (docs/SLIP_SPRINT_STAMINA_PLAN.md §3.2):
// max = lcm(sprint_ticks, recover_ticks), drain = max / sprint_ticks, regen =
// max / recover_ticks, starting full. False when either count is zero or the
// lcm passes KERNEL_MAX_STAMINA.
bool make_stamina(
    std::uint16_t sprint_ticks,
    std::uint16_t recover_ticks,
    Stamina* out_stamina);

// One tick of stamina, the authority's and the prediction's alike. Returns
// whether the actor sprints this tick: it wants to, is not exhausted, and can
// pay the tick's drain. A tick that does not sprint gives back regen.
bool step_stamina(Stamina& stamina, bool wants_sprint);

// A combat state's sprint is either absent (speed 0) or a finite positive
// speed with a stamina make_stamina accepts.
bool combat_sprint_is_valid(const KernelCombatStateDefinition& combat);

// Writes a combat state's sprint (ABI 111) onto the actor: its sprint speed,
// and a full Stamina, or none when it only runs. False, writing nothing, when
// the sprint is authored but its stamina is not valid.
bool apply_combat_sprint(
    entt::registry& registry,
    entt::entity entity,
    const KernelCombatStateDefinition& combat);

// The slip rules (docs/SLIP_SPRINT_STAMINA_PLAN.md §4), the authority's and
// the local prediction's alike. What a standing slip status says.
struct SlipRules {
    float run_distance_meters = 0.0f;
    float slide_distance_meters = 0.0f;
    std::uint16_t recover_ticks = 0;
    // ABI 116.
    std::uint16_t fall_ticks = 0;
    std::uint16_t slide_ticks = 0;
    std::uint16_t immune_ticks = 0;
};

// Once this tick's movement is decided, before the step. rules is null when
// no slip status stands: the meter empties. counting is false inside the
// status's grace. moves_itself: the actor's own input moves it this tick;
// charging: a charge does. A sprint or a charge slips at once; a run fills the
// meter by the distance it asks for, and slips when it reaches
// run_distance_meters. Returns whether it slipped this tick: it spins on
// the spot for fall_ticks (this tick the first), carried on a little, then
// slides along desired_horizontal's direction for slide_ticks. Before immune_until_tick nothing counts.
bool slip_check(
    SlipState& state,
    const SlipRules* rules,
    bool counting,
    bool moves_itself,
    bool sprinting,
    bool charging,
    const glm::vec3& desired_horizontal,
    float fixed_delta_seconds,
    std::uint32_t current_tick);

// The horizontal velocity a held slip moves at on current_tick. The fall runs
// down to 1 m/s, from 4 over 12 ticks: 1 m. The slide goes from rest up to
// velocity in 4 ticks and slows linearly to a stop, summing over its ticks to
// exactly slide_distance_meters. Down, none.
glm::vec3 slip_desired_horizontal(const SlipState& state, std::uint32_t current_tick);

enum class SlipStepEnd : std::uint8_t {
    kNone = 0,
    // The slide left the ground: the caller arms a knockback's fall, keeping
    // the slide's horizontal speed. The slip is over.
    kLeftGround = 1,
};

// After the step: traveled_meters is the horizontal distance the step made
// good. The fall ends on its tick, wall or not. The slide ends after slide_ticks, after
// slide_distance_meters, or against a wall (under a quarter of its speed made
// good), and the actor is down for recover_ticks; then the slip is over and
// it is immune for immune_ticks. Leaving the ground, falling or sliding,
// ends it at once.
SlipStepEnd slip_after_step(
    SlipState& state,
    float traveled_meters,
    bool grounded,
    float fixed_delta_seconds,
    std::uint32_t current_tick);

// The re-sprint threshold after running dry: a fifth of max.
inline std::uint16_t stamina_recovered_threshold(const Stamina& stamina) {
    return static_cast<std::uint16_t>(stamina.max / 5u);
}

void apply_player_input(
    EntitySnapshot& entity,
    const KernelPlayerInput& input,
    float fixed_delta_seconds,
    float move_speed_meters_per_second);

// Vertical velocity for one character step.
//
// While standing on walkable ground this solves n . v = 0, so the character
// follows the slope instead of leaving it. That division by ground_normal.y
// has gain tan(slope) and DIVERGES as the ground approaches vertical, so it is
// applied only when the normal is genuinely walkable, never merely because the
// ground state says grounded.
//
// Those two disagree in practice: Jolt reports OnGround while handing back a
// near-horizontal ground normal, measured live at ground_normal.y = 0.0095
// against a 0.6428 limit. Guarding on the state alone (or on a token
// ground_normal.y > 0.001) let that through at a gain of 105, turning a 2.5 m/s
// walk into 146 m/s straight up and firing the actor 750 m into the air.
//
// When they disagree the normal is believed and the character falls instead.
// That is the direction that cannot explode: the worst case is a frame of
// gravity on ground it could not have walked on anyway.
glm::vec3 ground_following_velocity(
    const glm::vec3& desired_horizontal_velocity,
    physics::CharacterGroundState ground_state,
    const glm::vec3& ground_normal,
    float max_slope_degrees,
    float previous_vertical_velocity,
    float gravity_y,
    float fixed_delta_seconds);

struct CharacterMovementConfig {
    std::uint32_t character_id = 0;
    physics::CollisionShapeDescriptor shape{};
    glm::vec3 gravity{0.0f, -9.81f, 0.0f};
    float max_slope_degrees = 50.0f;
    float step_height = 0.4f;
    float ground_snap_distance = 0.5f;
    physics::CollisionQueryFilter filter{};
};

struct CharacterMovementState {
    glm::vec3 position{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 velocity{0.0f};
    physics::CharacterGroundState ground_state =
        physics::CharacterGroundState::kAirborne;
    glm::vec3 ground_normal{0.0f, 1.0f, 0.0f};
    physics::CollisionObjectIdentity supporting_identity{};
};

bool reset_character(
    physics::PhysicsWorld& physics_world,
    const CharacterMovementConfig& config,
    std::string* error);

bool step_character(
    physics::PhysicsWorld& physics_world,
    const CharacterMovementConfig& config,
    const glm::vec3& desired_horizontal_velocity,
    float fixed_delta_seconds,
    CharacterMovementState* state,
    std::string* error);

// One controller step at exactly `velocity`, with no ground following and no
// gravity added to it: what step_character does once it has worked out its
// velocity. A status suspension moves a character this way, on the authority
// and in the owner's prediction alike, so the two cannot drift apart.
bool step_character_at_velocity(
    physics::PhysicsWorld& physics_world,
    const CharacterMovementConfig& config,
    const glm::vec3& velocity,
    float fixed_delta_seconds,
    CharacterMovementState* state,
    std::string* error);

// A status hover's vertical velocity for one step (docs/PLAYER_HOVER_PLAN.md
// §2): toward height_meters of clearance under the capsule's bottom, at no
// more than vertical_speed, and zero where nothing is in reach -- off a cliff
// it holds the height it has. The probe and its reach are step_hover's, so a
// hovering player and a kHover agent read the ground the same way. Called by
// the authority and the owner's prediction alike.
float hover_vertical_velocity(
    const physics::PhysicsWorld& physics_world,
    const physics::CollisionShapeDescriptor& shape,
    const physics::CollisionQueryFilter& filter,
    const glm::vec3& position,
    const glm::quat& rotation,
    float max_slope_degrees,
    float height_meters,
    float vertical_speed,
    float fixed_delta_seconds);

// The velocity a status suspension holds an actor at: its drift, and its rise.
inline glm::vec3 suspended_velocity(float rise_speed, const glm::vec3& drift_velocity) {
    return glm::vec3{drift_velocity.x, rise_speed, drift_velocity.z};
}

}  // namespace network_example::movement_solver

#endif  // SIMULATION_PUBLIC_MOVEMENT_SOLVER_H_
