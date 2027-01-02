#include "game_server/src/rolling_director.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "game_server/src/scene_table.h"

namespace network_example::game_server {
namespace {

constexpr float kTickSeconds = 1.0f / 30.0f;
// How fast one that landed outside its radii is drawn into them.
constexpr float kRadiusMetersPerSecond = 4.0f;
// How fast it comes down to, or climbs onto, the ground beneath it.
constexpr float kHeightMetersPerSecond = 9.0f;
constexpr float kGroundSearchMeters = 2.0f;
// The navmesh stands one of its height steps over the ground it was baked from.
constexpr float kNavmeshRiseMeters = 0.2f;

float approach(float from, float to, float step) {
    return from + std::clamp(to - from, -step, step);
}

bool state_of(KernelHandle* kernel, std::uint32_t net_id, KernelServerEntityState* state) {
    state->struct_size = sizeof(*state);
    return Kernel_ServerGetEntityState(kernel, net_id, state);
}

}  // namespace

RollingDirector::RollingDirector(
    KernelHandle* kernel, const GameServerGameplayConfig& config, ManagerAt manager_at)
    : kernel_(kernel), config_(config), manager_at_(std::move(manager_at)) {}

void RollingDirector::note_spawned(std::uint32_t net_id) {
    KernelServerEntityState state{};
    // A listen host hears of a spawn twice.
    if (kernel_ == nullptr || rollers_.count(net_id) != 0u || !state_of(kernel_, net_id, &state)) return;
    const auto found = std::find_if(
        config_.entity_templates.begin(), config_.entity_templates.end(),
        [&](const EntityTemplateConfig& t) { return t.actor_template_id == state.entity_template_id; });
    if (found == config_.entity_templates.end() || !found->rolling.any()) return;
    Roller roller;
    roller.entity_template_id = state.entity_template_id;
    roller.rule = found->rolling;
    roller.centre = scene_slot_offset(scene_slot_of(state.position.x));
    const float x = state.position.x - roller.centre.x;
    const float z = state.position.z - roller.centre.z;
    roller.radius = std::hypot(x, z);
    roller.angle = std::atan2(z, x);
    roller.y = state.position.y;
    // Made facing the way it was thrown: a turn about y alone.
    const float yaw = 2.0f * std::atan2(state.rotation.y, state.rotation.w);
    roller.turn = x * std::cos(yaw) - z * std::sin(yaw) >= 0.0f ? 1.0f : -1.0f;
    rollers_[net_id] = roller;
}

void RollingDirector::tick() {
    if (kernel_ == nullptr) return;
    const std::uint32_t now = Kernel_GetCurrentTick(kernel_);
    const float seconds = static_cast<float>(std::min(now - last_tick_, 30u)) * kTickSeconds;
    last_tick_ = now;
    if (seconds == 0.0f) return;
    for (auto it = rollers_.begin(); it != rollers_.end();) {
        const std::uint32_t net_id = it->first;
        Roller& roller = it->second;
        KernelServerEntityState state{};
        if (!state_of(kernel_, net_id, &state) || state.entity_template_id != roller.entity_template_id) {
            it = rollers_.erase(it);
            continue;
        }
        ++it;
        const RollingConfig& rule = roller.rule;
        roller.radius = approach(
            roller.radius,
            std::clamp(roller.radius, rule.min_radius_meters, rule.max_radius_meters),
            kRadiusMetersPerSecond * seconds);
        roller.angle += roller.turn * rule.speed_meters_per_second * seconds /
            std::max(roller.radius, rule.min_radius_meters);
        const float c = std::cos(roller.angle);
        const float s = std::sin(roller.angle);
        KernelVec3 at{roller.centre.x + roller.radius * c, roller.y, roller.centre.z + roller.radius * s};
        KernelVec3 ground{};
        if (AgentRuntimeManager* manager = manager_at_(at.x); manager != nullptr) {
            const PatrolNavigation& navigation =
                manager->navigation_for_template(roller.entity_template_id);
            if (navigation.valid() && navigation.snap(at, kGroundSearchMeters, &ground)) {
                roller.y = at.y = approach(
                    roller.y, ground.y - kNavmeshRiseMeters, kHeightMetersPerSecond * seconds);
            }
        }
        const float yaw = std::atan2(-s * roller.turn, c * roller.turn);
        const KernelQuat facing{0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
        (void)Kernel_ServerSetEntityTransform(kernel_, net_id, &at, &facing);
    }
}

}  // namespace network_example::game_server
