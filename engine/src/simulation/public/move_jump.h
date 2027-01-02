#ifndef SIMULATION_PUBLIC_MOVE_JUMP_H_
#define SIMULATION_PUBLIC_MOVE_JUMP_H_

#include <cstdint>
#include <vector>

#include <glm/glm.hpp>

#include "kernel/public/kernel_types.h"
#include "simulation/public/simulation.h"
#include "world/public/components.h"
#include "world/public/world.h"

// InputButton_MoveJump: a player that carries a weapon authoring move_jump
// jumps with it, in hand or not. The jump is that weapon's own cast -- its
// impulse, its charge, its refill -- flown under an ImpulseLockout marked
// `jump` (components.h), so everything that reads a lockout treats it as it
// always has, apart from what the mark says.
namespace network_example {

// The velocity a jump leaves the ground with: horizontal_speed along the
// input's move, or along its aim with none, whatever the player was running
// at, so a sprint does not jump further.
glm::vec3 jump_take_off_velocity(
    const WeaponJump& jump,
    const glm::vec3& velocity,
    const KernelPlayerInput& input);

// A jump lasts until it lands, however far down that is, rather than for the
// cast's lockout: that runs out on the very tick a jump on flat ground comes
// down, and an authority and a prediction a tick apart would disagree on which
// was first. This is only its ceiling.
inline std::uint32_t jump_until_tick(std::uint32_t tick) {
    return tick + KERNEL_MAX_IMPULSE_LOCKOUT_TICKS;
}

// One tick of steering: the horizontal velocity moves toward input_move at
// max_speed by at most acceleration * dt. With no input it carries on.
glm::vec3 steer_jump(
    const glm::vec3& velocity,
    const glm::vec3& input_move,
    float max_speed,
    float acceleration,
    float fixed_delta_seconds);

// Ends the jump of a player a bubble or a hover has taken hold of, refills
// every player's jump weapon whose time has come, then takes the jumps
// this tick's inputs press. Before the movement step, which flies them.
void apply_move_jumps(
    World& world,
    const std::vector<QueuedInput>& inputs,
    std::uint32_t current_tick);

}  // namespace network_example

#endif  // SIMULATION_PUBLIC_MOVE_JUMP_H_
