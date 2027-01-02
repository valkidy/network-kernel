#include "simulation/public/move_jump.h"

#include <algorithm>
#include <optional>

#include "simulation/public/movement_solver.h"

namespace network_example {
namespace {

bool is_due(std::uint32_t current_tick, std::uint32_t tick) {
    return static_cast<std::int32_t>(current_tick - tick) >= 0;
}

void refill_jump_weapon(
    WeaponState& weapon,
    std::size_t slot,
    const WeaponMechanicsDefinition& definition,
    std::uint32_t current_tick) {
    const std::uint32_t refill =
        jump_refill_tick(weapon, slot, definition.jump);
    // With no reserve it stays due, and takes the first one that comes.
    if (refill == 0u || !is_due(current_tick, refill) ||
        weapon.reserve_magazines[slot] == 0u) {
        return;
    }
    weapon.jump_refill_tick[slot] = 0u;
    if (weapon.ammo[slot] < definition.magazine_size) {
        weapon.ammo[slot] = definition.magazine_size;
        --weapon.reserve_magazines[slot];
    }
}

// Whether the player may leave the ground by itself now. In the air already is
// no bar, as it is none to the cast; a hover is, having no fall to jump from.
bool may_jump(const World& world, entt::entity entity, std::uint32_t current_tick) {
    const auto& registry = world.registry();
    const Health* health = registry.try_get<Health>(entity);
    const ImpulseLockout* lockout = registry.try_get<ImpulseLockout>(entity);
    const MovementState& movement = registry.get<MovementState>(entity);
    return (health == nullptr || health->max_hp == 0u || health->hp > 0u) &&
        movement.controller_type == MovementState::ControllerType::kCharacter &&
        // A jump of its own is no bar either: its charges are what limit it.
        (lockout == nullptr || lockout->jump ||
         current_tick >= lockout->until_tick) &&
        !registry.any_of<Riding, LeapLockout, ChargeLockout>(entity) &&
        action_block_reason(world, entity, current_tick) ==
            KernelLocalActionResultReason_None &&
        !status_blocks_movement(world, entity) &&
        active_suspension(world, entity) == nullptr &&
        active_hover(world, entity) == nullptr;
}

void take_off(
    World& world,
    entt::entity entity,
    std::size_t slot,
    const WeaponMechanicsDefinition& definition,
    const KernelPlayerInput& input,
    std::uint32_t current_tick) {
    auto& registry = world.registry();
    const WeaponJump& jump = definition.jump;
    WeaponState& weapon = registry.get<WeaponState>(entity);
    weapon.ammo[slot] = static_cast<std::uint16_t>(weapon.ammo[slot] - jump.ammo_cost);
    weapon.next_primary_commit_tick[slot] = current_tick + jump.interval_ticks;
    weapon.jump_refill_tick[slot] = current_tick + jump.reload_ticks;
    // The holstered reload starts over from the jump, as from a shot.
    weapon.holstered_elapsed[slot] = 0u;
    if (weapon.holstered[slot]) {
        weapon.holstered_tick[slot] = current_tick;
    }

    Velocity& velocity = registry.get<Velocity>(entity);
    velocity.linear = jump_take_off_velocity(jump, velocity.linear, input);
    MovementState& movement = registry.get<MovementState>(entity);
    movement.ground_state = MovementState::GroundState::kAirborne;
    movement.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
    movement.supporting_entity_net_id = 0u;
    movement.supporting_collider_id = 0u;
    movement.has_controller_height = false;
    ImpulseLockout lockout{jump_until_tick(current_tick), current_tick};
    lockout.jump = true;
    lockout.jump_weapon_id = definition.id;
    lockout.jump_speed = jump.horizontal_speed;
    lockout.jump_air_acceleration = jump.air_acceleration;
    registry.emplace_or_replace<ImpulseLockout>(entity, lockout);
}

}  // namespace

glm::vec3 jump_take_off_velocity(
    const WeaponJump& jump,
    const glm::vec3& velocity,
    const KernelPlayerInput& input) {
    glm::vec3 along = movement_solver::input_move_to_world(input);
    if (glm::dot(along, along) <= 1e-6f) {
        along = glm::vec3{input.aim_dir.x, 0.0f, input.aim_dir.z};
    }
    const float length = glm::length(along);
    along = length > 1e-4f ? along / length : glm::vec3{0.0f};
    const float rising =
        jump.cancel_fall ? std::max(velocity.y, 0.0f) : velocity.y;
    return glm::vec3{
        along.x * jump.horizontal_speed,
        rising + jump.vertical_speed,
        along.z * jump.horizontal_speed};
}

glm::vec3 steer_jump(
    const glm::vec3& velocity,
    const glm::vec3& input_move,
    float max_speed,
    float acceleration,
    float fixed_delta_seconds) {
    const glm::vec3 current{velocity.x, 0.0f, velocity.z};
    const glm::vec3 move{input_move.x, 0.0f, input_move.z};
    if (glm::dot(move, move) <= 1e-6f) {
        return current;
    }
    const glm::vec3 change = move * max_speed - current;
    const float wanted = glm::length(change);
    const float most = acceleration * fixed_delta_seconds;
    return wanted <= most ? current + change : current + change * (most / wanted);
}

void apply_move_jumps(
    World& world,
    const std::vector<QueuedInput>& inputs,
    std::uint32_t current_tick) {
    auto& registry = world.registry();
    std::vector<const QueuedInput*> own;
    for (const auto [entity, identity, weapon, tuning] :
         registry.view<PlayerTag, NetworkIdentity, WeaponState, WeaponTuning>().each()) {
        if (const ImpulseLockout* lockout = registry.try_get<ImpulseLockout>(entity);
            lockout != nullptr && lockout->jump &&
            (active_suspension(world, entity) != nullptr ||
             active_hover(world, entity) != nullptr)) {
            registry.remove<ImpulseLockout>(entity);
        }
        const std::optional<std::size_t> slot = find_jump_weapon_slot(weapon, tuning);
        if (slot.has_value()) {
            refill_jump_weapon(
                weapon, *slot, tuning.definitions[weapon.weapon_ids[*slot]],
                current_tick);
        }
        own.clear();
        for (const QueuedInput& queued : inputs) {
            if (queued.controlled_net_id != 0u
                    ? queued.controlled_net_id == identity.net_id
                    : queued.owner_peer == identity.owner_peer) {
                own.push_back(&queued);
            }
        }
        if (own.empty()) {
            continue;
        }
        std::stable_sort(
            own.begin(), own.end(), [](const QueuedInput* lhs, const QueuedInput* rhs) {
                return lhs->input.input_seq < rhs->input.input_seq;
            });
        // Every input of the tick, where movement reads only the newest: a
        // press let go in the next one still counts. The held input the
        // kernel repeats carries a sequence already seen.
        const bool first_input = !registry.all_of<MoveJumpInput>(entity);
        MoveJumpInput& button = registry.get_or_emplace<MoveJumpInput>(entity);
        bool pressed = false;
        for (std::size_t index = 0; index < own.size(); ++index) {
            const KernelPlayerInput& input = own[index]->input;
            if (input.input_seq == button.last_input_seq &&
                !(first_input && index == 0u)) {
                continue;
            }
            const bool held = (input.buttons & InputButton_MoveJump) != 0u;
            pressed = pressed || (held && !button.held);
            button.held = held;
            button.last_input_seq = input.input_seq;
        }
        if (!pressed || !slot.has_value() ||
            !registry.all_of<Velocity, MovementState>(entity)) {
            continue;
        }
        const WeaponMechanicsDefinition& definition =
            tuning.definitions[weapon.weapon_ids[*slot]];
        const std::uint32_t next = weapon.next_primary_commit_tick[*slot];
        if (weapon.ammo[*slot] < definition.jump.ammo_cost ||
            (next != 0u && !is_due(current_tick, next)) ||
            !may_jump(world, entity, current_tick)) {
            continue;
        }
        take_off(world, entity, *slot, definition, own.back()->input, current_tick);
    }
}

}  // namespace network_example
