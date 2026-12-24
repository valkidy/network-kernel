#include "simulation/public/movement_solver.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace network_example::movement_solver {

glm::vec3 input_move_to_world(const KernelPlayerInput& input) {
    glm::vec3 move{input.move.x, 0.0f, input.move.y};
    const float length = glm::length(move);
    if (length > 1.0f) {
        move /= length;
    }
    return move;
}

bool make_stamina(
    std::uint16_t sprint_ticks,
    std::uint16_t recover_ticks,
    Stamina* out_stamina) {
    if (out_stamina == nullptr || sprint_ticks == 0u || recover_ticks == 0u) {
        return false;
    }
    const std::uint64_t lcm = std::lcm(
        static_cast<std::uint64_t>(sprint_ticks),
        static_cast<std::uint64_t>(recover_ticks));
    if (lcm > KERNEL_MAX_STAMINA) {
        return false;
    }
    Stamina stamina;
    stamina.max = static_cast<std::uint16_t>(lcm);
    stamina.value = stamina.max;
    stamina.drain = static_cast<std::uint16_t>(lcm / sprint_ticks);
    stamina.regen = static_cast<std::uint16_t>(lcm / recover_ticks);
    stamina.exhausted = false;
    *out_stamina = stamina;
    return true;
}

bool step_stamina(Stamina& stamina, bool wants_sprint) {
    if (stamina.max == 0u) {
        return false;
    }
    if (wants_sprint && !stamina.exhausted && stamina.value >= stamina.drain) {
        stamina.value = static_cast<std::uint16_t>(stamina.value - stamina.drain);
        if (stamina.value < stamina.drain) {
            // Run dry: this tick sprints, the next cannot.
            stamina.exhausted = true;
        }
        return true;
    }
    const std::uint32_t regained =
        static_cast<std::uint32_t>(stamina.value) + stamina.regen;
    stamina.value = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(regained, stamina.max));
    if (stamina.exhausted && stamina.value >= stamina_recovered_threshold(stamina)) {
        stamina.exhausted = false;
    }
    return false;
}

bool combat_sprint_is_valid(const KernelCombatStateDefinition& combat) {
    if (combat.sprint_speed_meters_per_second == 0.0f) {
        return true;
    }
    Stamina stamina;
    return std::isfinite(combat.sprint_speed_meters_per_second) &&
        combat.sprint_speed_meters_per_second > 0.0f &&
        make_stamina(
            combat.stamina_sprint_ticks, combat.stamina_recover_ticks, &stamina);
}

bool apply_combat_sprint(
    entt::registry& registry,
    entt::entity entity,
    const KernelCombatStateDefinition& combat) {
    MovementState& movement = registry.get_or_emplace<MovementState>(entity);
    if (!(combat.sprint_speed_meters_per_second > 0.0f)) {
        movement.sprint_speed_meters_per_second = 0.0f;
        registry.remove<Stamina>(entity);
        return true;
    }
    Stamina stamina;
    if (!std::isfinite(combat.sprint_speed_meters_per_second) ||
        !make_stamina(
            combat.stamina_sprint_ticks, combat.stamina_recover_ticks, &stamina)) {
        return false;
    }
    movement.sprint_speed_meters_per_second = combat.sprint_speed_meters_per_second;
    registry.emplace_or_replace<Stamina>(entity, stamina);
    return true;
}

bool slip_check(
    SlipState& state,
    const SlipRules* rules,
    bool counting,
    bool moves_itself,
    bool sprinting,
    bool charging,
    const glm::vec3& desired_horizontal,
    float fixed_delta_seconds,
    std::uint32_t current_tick) {
    if (rules == nullptr) {
        state.meter_meters = 0.0f;
        return false;
    }
    if (state.locked) {
        return false;
    }
    if (state.immune_until_tick != 0u) {
        // Just up from a slip: nothing counts until the immunity ends.
        if (static_cast<std::int32_t>(current_tick - state.immune_until_tick) < 0) {
            state.meter_meters = 0.0f;
            return false;
        }
        state.immune_until_tick = 0u;
    }
    if (!counting || !(moves_itself || charging)) {
        return false;
    }
    const glm::vec3 horizontal{desired_horizontal.x, 0.0f, desired_horizontal.z};
    const float speed = glm::length(horizontal);
    if (!(speed > 1e-3f) || !(fixed_delta_seconds > 0.0f) ||
        rules->slide_ticks == 0u) {
        return false;
    }
    if (!sprinting && !charging) {
        state.meter_meters += speed * fixed_delta_seconds;
        if (state.meter_meters < rules->run_distance_meters) {
            return false;
        }
    }
    state.meter_meters = 0.0f;
    state.locked = true;
    // One rise and one fall, with no slowing first (playtest 2026-12-24): from
    // the speed it came in at, up linearly over the fall to the slide's start,
    // then down linearly to a stop, covering slide_distance_meters in all.
    // velocity is the slide's start speed. Something fast enough to cover the
    // distance in the fall alone counts as just that fast.
    const float fall_seconds =
        static_cast<float>(rules->fall_ticks) * fixed_delta_seconds;
    const float slide_seconds =
        static_cast<float>(rules->slide_ticks) * fixed_delta_seconds;
    const float carried =
        std::min(speed * fall_seconds, rules->slide_distance_meters);
    state.velocity = (horizontal / speed) *
        ((2.0f * rules->slide_distance_meters - carried) /
         (fall_seconds + slide_seconds));
    state.remaining_meters = rules->slide_distance_meters;
    state.slide_start_tick = current_tick + rules->fall_ticks;
    state.slide_ticks = rules->slide_ticks;
    state.until_tick = state.slide_start_tick + rules->slide_ticks;
    state.recover_until_tick = 0u;
    state.recover_ticks = rules->recover_ticks;
    state.immune_ticks = rules->immune_ticks;
    state.immune_until_tick = 0u;
    state.phase = rules->fall_ticks > 0u ? SlipPhase::kFall : SlipPhase::kSlide;
    return true;
}

namespace {

// The slide's speed on its tick k of T, a fraction of its start speed: the
// midpoint of the linear fall over that tick.
float slip_slide_fraction(const SlipState& state, std::uint32_t current_tick) {
    const std::int32_t k =
        static_cast<std::int32_t>(current_tick - state.slide_start_tick);
    if (k < 0 || state.slide_ticks == 0u ||
        k >= static_cast<std::int32_t>(state.slide_ticks)) {
        return 0.0f;
    }
    const float ticks = static_cast<float>(state.slide_ticks);
    return (ticks - static_cast<float>(k) - 0.5f) / ticks;
}

// The fall's speed on current_tick, until_slide ticks (this one the first)
// before the slide. What is left of the fall's distance and the speed it ends
// at give the speed it is at now, so the state needs no field for the speed it
// came in at.
float slip_fall_speed(
    const SlipState& state,
    std::int32_t until_slide,
    float fixed_delta_seconds) {
    const float end_speed = glm::length(state.velocity);
    const float ticks = static_cast<float>(until_slide);
    const float left = state.remaining_meters -
        0.5f * end_speed * static_cast<float>(state.slide_ticks) *
            fixed_delta_seconds;
    const float speed = std::max(
        0.0f, 2.0f * left / (ticks * fixed_delta_seconds) - end_speed);
    return speed + (end_speed - speed) * 0.5f / ticks;
}

}  // namespace

glm::vec3 slip_desired_horizontal(
    const SlipState& state,
    float fixed_delta_seconds,
    std::uint32_t current_tick) {
    if (!state.locked || state.recover_until_tick != 0u) {
        return glm::vec3{0.0f};
    }
    const std::int32_t until_slide =
        static_cast<std::int32_t>(state.slide_start_tick - current_tick);
    if (until_slide > 0) {
        const float fastest = glm::length(state.velocity);
        if (!(fastest > 1e-3f)) {
            return glm::vec3{0.0f};
        }
        return state.velocity *
            (slip_fall_speed(state, until_slide, fixed_delta_seconds) / fastest);
    }
    return state.velocity * slip_slide_fraction(state, current_tick);
}

SlipStepEnd slip_after_step(
    SlipState& state,
    float traveled_meters,
    bool grounded,
    float fixed_delta_seconds,
    std::uint32_t current_tick) {
    if (!state.locked) {
        state.phase = SlipPhase::kNone;
        return SlipStepEnd::kNone;
    }
    if (state.recover_until_tick != 0u) {
        state.phase = SlipPhase::kDown;
        if (static_cast<std::int32_t>(current_tick - state.recover_until_tick) >= 0) {
            state.locked = false;
            state.recover_until_tick = 0u;
            state.phase = SlipPhase::kNone;
            state.immune_until_tick =
                state.immune_ticks > 0u ? current_tick + state.immune_ticks : 0u;
        }
        return SlipStepEnd::kNone;
    }
    if (!grounded) {
        state.locked = false;
        state.phase = SlipPhase::kNone;
        return SlipStepEnd::kLeftGround;
    }
    const std::int32_t until_slide =
        static_cast<std::int32_t>(state.slide_start_tick - current_tick);
    if (until_slide > 0) {
        // By what the fall asked for, not made good: held up here, it does
        // not make up the distance later.
        state.remaining_meters -=
            slip_fall_speed(state, until_slide, fixed_delta_seconds) *
            fixed_delta_seconds;
        state.phase = SlipPhase::kFall;
        return SlipStepEnd::kNone;
    }
    state.phase = SlipPhase::kSlide;
    state.remaining_meters -= traveled_meters;
    const float expected = glm::length(state.velocity) *
        slip_slide_fraction(state, current_tick) * fixed_delta_seconds;
    if (state.remaining_meters <= 0.0f || traveled_meters < 0.25f * expected ||
        static_cast<std::int32_t>(current_tick + 1u - state.until_tick) >= 0) {
        state.remaining_meters = 0.0f;
        state.velocity = glm::vec3{0.0f};
        state.recover_until_tick =
            current_tick + std::max<std::uint32_t>(1u, state.recover_ticks);
        state.phase = SlipPhase::kDown;
    }
    return SlipStepEnd::kNone;
}

void apply_player_input(
    EntitySnapshot& entity,
    const KernelPlayerInput& input,
    float fixed_delta_seconds,
    float move_speed_meters_per_second) {
    entity.velocity = input_move_to_world(input) * move_speed_meters_per_second;
    entity.position += entity.velocity * fixed_delta_seconds;
}

bool reset_character(
    physics::PhysicsWorld& physics_world,
    const CharacterMovementConfig& config,
    std::string* error) {
    physics_world.remove_character(config.character_id);
    physics::CharacterDescriptor descriptor{};
    descriptor.character_id = config.character_id;
    descriptor.shape = config.shape;
    descriptor.max_slope_degrees = config.max_slope_degrees;
    return physics_world.upsert_character(descriptor, error);
}

glm::vec3 ground_following_velocity(
    const glm::vec3& desired_horizontal_velocity,
    physics::CharacterGroundState ground_state,
    const glm::vec3& ground_normal,
    float max_slope_degrees,
    float previous_vertical_velocity,
    float gravity_y,
    float fixed_delta_seconds) {
    glm::vec3 velocity = desired_horizontal_velocity;
    // The slope limit, not a token epsilon. Below it the division's gain is
    // unbounded, and the ground state alone does not keep the normal above it.
    const float walkable_normal_y = std::cos(
        std::clamp(max_slope_degrees, 0.0f, 89.9f) *
        3.14159265358979323846f / 180.0f);
    if (ground_state == physics::CharacterGroundState::kGrounded &&
        ground_normal.y >= walkable_normal_y && walkable_normal_y > 0.0f) {
        // Keep authored X/Z speed when Jolt projects onto walkable ground.
        const float ground_dot_horizontal =
            ground_normal.x * velocity.x + ground_normal.z * velocity.z;
        velocity.y = -ground_dot_horizontal / ground_normal.y;
    } else {
        velocity.y = previous_vertical_velocity +
            gravity_y * fixed_delta_seconds;
    }
    return velocity;
}

bool step_character(
    physics::PhysicsWorld& physics_world,
    const CharacterMovementConfig& config,
    const glm::vec3& desired_horizontal_velocity,
    float fixed_delta_seconds,
    CharacterMovementState* state,
    std::string* error) {
    if (state == nullptr) {
        if (error != nullptr) {
            *error = "missing character movement state";
        }
        return false;
    }
    return step_character_at_velocity(
        physics_world,
        config,
        ground_following_velocity(
            desired_horizontal_velocity,
            state->ground_state,
            state->ground_normal,
            config.max_slope_degrees,
            state->velocity.y,
            config.gravity.y,
            fixed_delta_seconds),
        fixed_delta_seconds,
        state,
        error);
}

bool step_character_at_velocity(
    physics::PhysicsWorld& physics_world,
    const CharacterMovementConfig& config,
    const glm::vec3& velocity,
    float fixed_delta_seconds,
    CharacterMovementState* state,
    std::string* error) {
    if (state == nullptr) {
        if (error != nullptr) {
            *error = "missing character movement state";
        }
        return false;
    }
    physics::CharacterDescriptor descriptor{};
    descriptor.character_id = config.character_id;
    descriptor.shape = config.shape;
    descriptor.max_slope_degrees = config.max_slope_degrees;
    if (!physics_world.upsert_character(descriptor, error)) {
        return false;
    }

    physics::CharacterMoveRequest request{};
    request.character_id = config.character_id;
    request.current_position = state->position;
    request.current_rotation = state->rotation;
    request.linear_velocity = velocity;
    request.gravity = config.gravity;
    request.delta_seconds = fixed_delta_seconds;
    request.step_height = config.step_height;
    request.ground_snap_distance = config.ground_snap_distance;
    request.filter = config.filter;
    physics::CharacterMoveResult result{};
    if (!physics_world.move_character(request, &result, error)) {
        return false;
    }
    // Vertical speed is what the move actually made good, where that is less.
    // Jolt hands back the velocity it was given, whatever blocked it, and off
    // walkable ground the next step adds gravity to that -- so a character held
    // in place gained 9.81 m/s every second it stood there. It happens wherever
    // the "ground" Jolt reports is not a floor: two gingerbread released on the
    // same spot report each other as ground, with a horizontal normal, and were
    // measured at -327 m/s after 33 s standing at y = 0. A ceiling stops a rise
    // the same way. Only ever toward zero: a step up or a snap down moves the
    // body further than its velocity did, and that is not speed.
    glm::vec3 resolved_velocity = result.linear_velocity;
    if (fixed_delta_seconds > 0.0f) {
        const float made_good =
            (result.position.y - state->position.y) / fixed_delta_seconds;
        if (resolved_velocity.y < 0.0f && made_good > resolved_velocity.y) {
            resolved_velocity.y = std::min(0.0f, made_good);
        } else if (resolved_velocity.y > 0.0f && made_good < resolved_velocity.y) {
            resolved_velocity.y = std::max(0.0f, made_good);
        }
    }
    state->position = result.position;
    state->velocity = resolved_velocity;
    state->ground_state = result.ground_state;
    state->ground_normal = result.ground_normal;
    state->supporting_identity = result.supporting_identity;
    return true;
}

float hover_vertical_velocity(
    const physics::PhysicsWorld& physics_world,
    const physics::CollisionShapeDescriptor& shape,
    const physics::CollisionQueryFilter& filter,
    const glm::vec3& position,
    const glm::quat& rotation,
    float max_slope_degrees,
    float height_meters,
    float vertical_speed,
    float fixed_delta_seconds) {
    if (!(fixed_delta_seconds > 0.0f)) {
        return 0.0f;
    }
    // player_movement.cc's probe_ground as step_hover uses it: the first
    // walkable hit, else the first hit at all.
    const float distance = std::max(3.0f * height_meters, height_meters + 10.0f);
    physics::ShapeCastRequest request{};
    request.shape = shape;
    request.start = position;
    request.rotation = rotation;
    request.displacement = glm::vec3{0.0f, -distance, 0.0f};
    request.filter = filter;
    const float walkable_normal_y = std::cos(glm::radians(max_slope_degrees));
    bool hit = false;
    float fraction = 0.0f;
    for (const physics::CollisionHit& candidate : physics_world.shape_cast_all(request)) {
        if (!hit) {
            hit = true;
            fraction = candidate.fraction;
        }
        if (candidate.normal.y >= walkable_normal_y) {
            fraction = candidate.fraction;
            break;
        }
    }
    if (!hit) {
        return 0.0f;
    }
    const float below = distance * fraction;
    return std::clamp(
        (height_meters - below) / fixed_delta_seconds, -vertical_speed, vertical_speed);
}

}  // namespace network_example::movement_solver
