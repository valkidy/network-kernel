#include "game_server/src/gameplay_config.h"

#include "game_server/public/game_server_types.h"
#include "game_server/src/altar_layout.h"

#include <numeric>
#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_biome_roll.h"
#include "game_server/src/terrain/terrain_recipe.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <cmath>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <yaml-cpp/yaml.h>
#include <zip.h>

#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

DataLoadError::DataLoadError(
    std::uint32_t error_code,
    std::string diagnostic,
    std::string path,
    std::string field,
    std::uint32_t source_kind,
    std::uint32_t template_kind,
    std::uint32_t template_id,
    std::uint32_t field_id,
    std::int32_t line,
    std::int32_t column)
    : std::runtime_error(diagnostic),
      error_code(error_code),
      path(std::move(path)),
      field(std::move(field)),
      source_kind(source_kind),
      template_kind(template_kind),
      template_id(template_id),
      field_id(field_id),
      line(line),
      column(column) {}

namespace {

bool damage_stagger_is_authorable(std::uint32_t authored, float stagger) {
    return authored == 0u || (std::isfinite(stagger) && stagger >= 0.0f);
}

// Mirrors suspend_speed_is_authorable in simulation/public/action_graph.h,
// for the same reason as the pull check below.
bool suspend_speed_is_authorable(float speed) {
    return std::isfinite(speed) && speed >= 0.0f &&
        speed <= KERNEL_MAX_SUSPEND_SPEED;
}

// Mirror hover_height_is_authorable and hover_speed_is_authorable in
// simulation/public/action_graph.h, for the same reason.
bool hover_height_is_authorable(float height) {
    return std::isfinite(height) && height > 0.0f &&
        height <= KERNEL_MAX_HOVER_HEIGHT;
}

bool hover_speed_is_authorable(float speed) {
    return std::isfinite(speed) && speed > 0.0f &&
        speed <= KERNEL_MAX_SUSPEND_SPEED;
}

// Mirror slip_distance_is_authorable and slip_ticks_are_authorable in
// simulation/public/action_graph.h, for the same reason.
bool slip_distance_is_authorable(float meters) {
    return std::isfinite(meters) && meters > 0.0f &&
        meters <= KERNEL_MAX_SLIP_DISTANCE;
}

bool slip_ticks_are_authorable(std::uint32_t ticks) {
    return ticks <= KERNEL_MAX_SLIP_TICKS;
}

bool slip_slide_is_authorable(float meters, std::uint32_t ticks) {
    return slip_distance_is_authorable(meters) && ticks >= 1u &&
        ticks <= KERNEL_MAX_SLIP_TICKS &&
        2.0f * meters / static_cast<float>(ticks) <=
            KERNEL_MAX_SLIP_SLIDE_METERS_PER_TICK;
}

// Mirrors damage_taken_is_authorable in simulation/public/action_graph.h, for
// the same reason.
bool damage_taken_is_authorable(float multiplier, std::uint32_t floor_percent) {
    return std::isfinite(multiplier) && multiplier >= 0.0f &&
        multiplier <= KERNEL_MAX_DAMAGE_TAKEN_MULTIPLIER && floor_percent <= 100u &&
        (multiplier != 1.0f || floor_percent != 0u);
}

// Mirrors pull_is_authorable in simulation/public/action_graph.h, which the
// kernel's trigger validators use; the loader says so first, with a path.
bool pull_is_authorable(
    std::uint32_t mode,
    float distance,
    std::uint32_t airtime_ticks,
    float max_speed,
    float strength) {
    if (!std::isfinite(distance) || !std::isfinite(max_speed) ||
        max_speed <= 0.0f || !std::isfinite(strength) || strength <= 0.0f ||
        airtime_ticks == 0u ||
        airtime_ticks > KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) {
        return false;
    }
    if (mode == KERNEL_PULL_MODE_TO_POINT) {
        return distance >= 0.0f;
    }
    return mode == KERNEL_PULL_MODE_ALONG && distance != 0.0f;
}

// Mirrors teleport_is_authorable in simulation/public/action_graph.h.
bool teleport_is_authorable(float distance) {
    return std::isfinite(distance) && distance > 0.0f &&
        distance <= KERNEL_MAX_TELEPORT_DISTANCE;
}

// Mirrors the kernel's catalog validator; both bound against
// KERNEL_MAX_STAGGER_TICKS.
bool stagger_profile_is_authorable(
    float threshold,
    float per_damage,
    float decay_per_tick,
    std::uint32_t duration_ticks,
    std::uint32_t immunity_ticks) {
    const auto finite_non_negative = [](float value) {
        return std::isfinite(value) && value >= 0.0f;
    };
    if (!finite_non_negative(threshold)) {
        return false;
    }
    if (threshold == 0.0f) {
        return true;
    }
    return finite_non_negative(per_damage) &&
        finite_non_negative(decay_per_tick) &&
        duration_ticks != 0u && duration_ticks <= KERNEL_MAX_STAGGER_TICKS &&
        immunity_ticks <= KERNEL_MAX_STAGGER_TICKS;
}

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;
constexpr const char* kDefaultGameplayCatalogPath =
    "game_server/gameplay_catalog/gameplay_catalog.yaml";
constexpr std::uint64_t kMaxYamlEntryBytes = 1024ull * 1024ull;
constexpr std::uint64_t kMaxTotalYamlBytes = 8ull * 1024ull * 1024ull;
constexpr std::uint64_t kMaxSkeletonAssetBytes = 4ull * 1024ull * 1024ull;
constexpr std::uint16_t kDefaultReserveMagazines = 6;
void hash_bytes(std::uint64_t* hash, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t index = 0; index < size; ++index) {
        *hash ^= bytes[index];
        *hash *= kFnvPrime;
    }
}

template <typename T>
void hash_scalar(std::uint64_t* hash, const T& value) {
    hash_bytes(hash, &value, sizeof(T));
}

void hash_float(std::uint64_t* hash, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    hash_scalar(hash, bits);
}

void hash_vec3(std::uint64_t* hash, const KernelVec3& value) {
    hash_float(hash, value.x);
    hash_float(hash, value.y);
    hash_float(hash, value.z);
}

void hash_controller_spec(std::uint64_t* hash, const AgentControllerSpec& spec) {
    hash_scalar(hash, static_cast<std::uint32_t>(spec.role));
    hash_scalar(hash, spec.has_hunter);
    hash_scalar(hash, static_cast<std::uint32_t>(spec.hunter.target_source));
    hash_scalar(hash, static_cast<std::uint32_t>(spec.hunter.on_target_lost));
    hash_scalar(hash, spec.hunter.repath_ticks);
    hash_scalar(hash, static_cast<std::uint32_t>(spec.route.size()));
    for (const KernelVec3& waypoint : spec.route) {
        hash_vec3(hash, waypoint);
    }
}

void hash_string(std::uint64_t* hash, const std::string& value);

void hash_game_rule_hold(
    std::uint64_t* hash,
    std::uint32_t hold_ticks,
    float hold_radius,
    const GameRuleAssaultConfig& assault) {
    hash_scalar(hash, hold_ticks);
    hash_float(hash, hold_radius);
    hash_scalar(hash, assault.authored ? 1u : 0u);
    hash_scalar(hash, assault.interval_ticks);
    hash_scalar(hash, assault.max_live);
    hash_float(hash, assault.ring_min_meters);
    hash_float(hash, assault.ring_max_meters);
    hash_scalar(hash, assault.count_min);
    hash_scalar(hash, assault.count_max);
    hash_scalar(hash, assault.seed);
    for (const SpawnCompositionEntry& entry : assault.composition) {
        hash_scalar(hash, entry.entity_template_id);
        hash_scalar(hash, entry.min_count);
        hash_scalar(hash, entry.max_count);
    }
    hash_string(hash, assault.portal_ref);
}

// What unlocks an altar and what it gives (AL1), but for the resolved ids.
void hash_game_rule_altar(
    std::uint64_t* hash, const GameRuleGuardsConfig& guards, const GameRuleRewardConfig& reward) {
    for (const GameRuleGuardEntry& entry : guards.members) {
        hash_string(hash, entry.entity_template_ref);
        hash_scalar(hash, entry.count);
    }
    hash_string(hash, guards.kind);
    hash_string(hash, guards.portal_ref);
    hash_float(hash, guards.ring_min_meters);
    hash_float(hash, guards.ring_max_meters);
    hash_float(hash, guards.leash_meters);
    hash_scalar(hash, guards.return_ticks);
    hash_scalar(hash, guards.seed);
    hash_scalar(hash, static_cast<std::uint32_t>(reward.type));
    hash_string(hash, reward.item_ref);
    for (const std::uint32_t count : reward.count_by_players) hash_scalar(hash, count);
}

// graph.altars (AL2), but for the resolved ids.
void hash_game_rule_altars(std::uint64_t* hash, const GameRuleAltarsConfig& altars) {
    if (!altars.authored()) return;
    hash_scalar(hash, altars.after_node_id);
    hash_scalar(hash, altars.stamp_template_id);
    hash_string(hash, altars.site);
    for (const GameRuleAltarRange* range : {&altars.total, &altars.total_king_on_canopy}) {
        hash_scalar(hash, range->min);
        hash_scalar(hash, range->max);
    }
    hash_scalar(hash, altars.most_on_ground);
    for (const GameRuleAltarsConfig::Function& function : altars.functions) {
        hash_string(hash, function.id);
        hash_string(hash, function.entity_template_ref);
        hash_scalar(hash, function.count.min);
        hash_scalar(hash, function.count.max);
        hash_scalar(hash, function.nearest_entrance ? 1u : 0u);
        for (const GameRuleAltarsConfig::Reward& reward : function.rewards) {
            hash_scalar(hash, reward.guaranteed ? 1u : 0u);
            hash_game_rule_altar(hash, {}, reward.reward);
        }
    }
    for (const GameRuleAltarsConfig::Unlock& unlock : altars.unlocks) {
        hash_scalar(hash, unlock.weight);
        hash_game_rule_hold(hash, unlock.node.hold_ticks, unlock.node.hold_radius, unlock.node.assault);
        hash_vec3(hash, unlock.node.hold_offset);
        hash_scalar(hash, unlock.node.wait_ticks);
        hash_game_rule_altar(hash, unlock.node.guards, {});
        hash_scalar(hash, unlock.node.patrol_combat ? 1u : 0u);
    }
}

// What the ROR2 rules (2026-12-22) added to a boss node.
void hash_game_rule_boss_extra(std::uint64_t* hash, const GameRuleBossConfig& boss) {
    hash_scalar(hash, boss.must_defeat ? 1u : 0u);
    hash_float(hash, boss.exit_gate_distance_meters);
    const GameRuleIncomeRampConfig& ramp = boss.after_charge_income;
    hash_scalar(hash, ramp.authored ? 1u : 0u);
    hash_float(hash, ramp.start);
    hash_float(hash, ramp.step);
    hash_scalar(hash, ramp.every_ticks);
    hash_float(hash, ramp.max);
    hash_game_rule_hold(hash, 0u, 0.0f, boss.after_charge_assault);
}

void hash_vec2(std::uint64_t* hash, const KernelVec2& value) {
    hash_float(hash, value.x);
    hash_float(hash, value.y);
}

void hash_vec4(std::uint64_t* hash, const KernelVec4& value) {
    hash_float(hash, value.x);
    hash_float(hash, value.y);
    hash_float(hash, value.z);
    hash_float(hash, value.w);
}

void hash_string(std::uint64_t* hash, const std::string& value) {
    const auto size = static_cast<std::uint32_t>(value.size());
    hash_scalar(hash, size);
    hash_bytes(hash, value.data(), value.size());
}

std::uint32_t stable_channel_id(std::string_view value) {
    std::uint32_t hash = 2166136261u;
    for (const unsigned char byte : value) {
        hash ^= byte;
        hash *= 16777619u;
    }
    return hash == 0u ? 1u : hash;
}

// A standard projectile that does not move: it holds a place and fires
// on_expired there. Only accepted when it can do nothing else, so a template
// that merely forgot its speed still fails. The kernel checks the same rule.
bool is_stationary_marker(const KernelProjectileMechanicsDefinition& mechanics) {
    return mechanics.projectile_type == KernelProjectileType_Standard &&
        mechanics.speed == 0.0f &&
        mechanics.collision_mask == KERNEL_COLLISION_MASK_NONE &&
        mechanics.motion_model == KernelProjectileMotionModel_Linear &&
        mechanics.gravity.x == 0.0f && mechanics.gravity.y == 0.0f &&
        mechanics.gravity.z == 0.0f;
}

void hash_weapon(std::uint64_t* hash, const KernelWeaponMechanicsDefinition& weapon) {
    hash_scalar(hash, weapon.weapon_id);
    hash_scalar(hash, weapon.fire_mode);
    hash_scalar(hash, weapon.magazine_size);
    hash_scalar(hash, weapon.reserve_magazines);
    hash_scalar(hash, weapon.damage);
    hash_float(hash, weapon.max_range);
    hash_scalar(hash, weapon.pellet_count);
    hash_scalar(hash, weapon.strike_lead_ticks);
    hash_scalar(hash, weapon.move_jump);
    hash_scalar(hash, weapon.jump_air_acceleration);
    hash_float(hash, weapon.muzzle_height);
    hash_float(hash, weapon.pellet_spread);
    hash_scalar(hash, weapon.segment_collider_template_id);
    hash_scalar(hash, weapon.projectile_template_id);
    hash_scalar(hash, weapon.fire_action_template_id);
    hash_scalar(hash, weapon.reload_action_template_id);
    hash_scalar(hash, weapon.collision_mask);
    hash_scalar(hash, weapon.melee_collider_template_id);
}

void hash_action_template(
    std::uint64_t* hash,
    const KernelActionTemplateDefinition& action) {
    hash_scalar(hash, action.action_template_id);
    hash_scalar(hash, action.trigger_mode);
    hash_scalar(hash, action.flags);
    hash_scalar(hash, action.ammo_cost_per_commit);
    hash_scalar(hash, action.commit_offset_ticks);
    hash_scalar(hash, action.commit_interval_ticks);
    hash_scalar(hash, action.max_commit_count);
    hash_scalar(hash, action.recovery_ticks);
    hash_scalar(hash, action.hold_input_timeout_ticks);
}

void hash_collider_template(
    std::uint64_t* hash,
    const ColliderTemplateConfig& collider_template) {
    hash_string(hash, collider_template.name);
    const KernelColliderTemplateDefinition& definition =
        collider_template.definition;
    hash_scalar(hash, definition.template_id);
    hash_scalar(hash, definition.shape_type);
    hash_vec3(hash, definition.center);
    hash_vec4(hash, definition.shape_params);
    hash_scalar(hash, definition.lifetime_ticks);
    hash_scalar(hash, definition.purpose_flags);
    hash_scalar(hash, definition.layer_mask);
}

void hash_projectile_template(
    std::uint64_t* hash,
    const ProjectileTemplateConfig& projectile_template) {
    hash_string(hash, projectile_template.name);
    const KernelProjectileTemplateDefinition& definition =
        projectile_template.definition;
    const KernelProjectileMechanicsDefinition& mechanics = definition.mechanics;
    hash_scalar(hash, definition.projectile_template_id);
    hash_scalar(hash, mechanics.projectile_type);
    hash_scalar(hash, mechanics.motion_model);
    hash_scalar(hash, mechanics.sync_mode);
    hash_scalar(hash, mechanics.hit_response);
    hash_scalar(hash, mechanics.damage_shape);
    hash_scalar(hash, mechanics.damage_falloff);
    hash_scalar(hash, mechanics.collision_query_mode);
    hash_scalar(hash, mechanics.damage);
    hash_float(hash, mechanics.speed);
    hash_scalar(hash, mechanics.lifetime_ticks);
    hash_vec3(hash, mechanics.gravity);
    hash_scalar(hash, mechanics.collider_template_id);
    hash_scalar(hash, mechanics.collision_mask);
    hash_scalar(hash, mechanics.max_hit_count);
    hash_scalar(hash, mechanics.stagger_authored);
    hash_float(hash, mechanics.stagger);
    hash_float(hash, mechanics.bounce.up_speed);
    hash_float(hash, mechanics.bounce.horizontal_speed);
    hash_scalar(hash, mechanics.homing.homing_mode);
    hash_scalar(hash, mechanics.homing.sync_mode);
    hash_scalar(hash, mechanics.homing.boost_ticks);
    hash_float(hash, mechanics.homing.lock_on_range);
    hash_float(hash, mechanics.homing.lose_target_range);
    hash_float(hash, mechanics.homing.lock_cone_degrees);
    hash_float(hash, mechanics.homing.max_turn_degrees_per_tick);
    hash_float(hash, mechanics.homing.acceleration);
    hash_float(hash, mechanics.homing.max_speed);
    hash_float(hash, mechanics.area_effect.radius);
    hash_scalar(hash, mechanics.area_effect.damage_per_interval);
    hash_scalar(hash, mechanics.area_effect.damage_interval_ticks);
    hash_scalar(hash, mechanics.area_effect.lifetime_ticks);
    hash_scalar(hash, mechanics.area_effect.collision_mask);
    hash_scalar(hash, mechanics.area_effect.hit_instigator);
    hash_scalar(hash, mechanics.area_effect.motion_collision_mask);
    hash_scalar(hash, mechanics.area_effect.shape);
    hash_scalar(hash, mechanics.area_effect.motion);
    hash_float(hash, mechanics.area_effect.half_height);
    hash_float(hash, mechanics.area_effect.hover_height);
    hash_float(hash, mechanics.area_effect.max_slope_degrees);
    hash_float(hash, mechanics.area_effect.step_up);
    hash_float(hash, mechanics.area_effect.probe_depth);
    hash_float(hash, mechanics.beam.length);
    hash_float(hash, mechanics.beam.radius);
    hash_scalar(hash, mechanics.beam.damage_per_tick);
    hash_scalar(hash, mechanics.beam.lifetime_ticks);
    hash_scalar(hash, mechanics.beam.collision_mask);
    hash_scalar(hash, mechanics.replication);
    hash_scalar(hash, mechanics.launch.struct_size);
    hash_scalar(hash, mechanics.launch.launch_type);
    hash_float(hash, mechanics.launch.elevation_min_degrees);
    hash_float(hash, mechanics.launch.elevation_max_degrees);
    hash_float(hash, mechanics.launch.height);
    hash_scalar(hash, mechanics.launch.fall_ticks);
    hash_scalar(hash, mechanics.launch.clear_path);
    for (const KernelActionTriggerDefinition* trigger : {
             &mechanics.projectile_impact_trigger,
             &mechanics.expired_trigger,
         }) {
        hash_scalar(hash, trigger->action_count);
        for (std::uint32_t index = 0; index < trigger->action_count; ++index) {
            const KernelActionDefinition& action = trigger->actions[index];
            hash_scalar(hash, action.action_type);
            hash_scalar(hash, action.spawn_projectile_template_id);
            hash_scalar(hash, action.spawn_entity_template_id);
            hash_scalar(hash, action.position_source);
            hash_scalar(hash, action.direction_source);
            hash_scalar(hash, action.target_source);
            hash_scalar(hash, action.damage_amount);
            hash_scalar(hash, action.health_change_amount);
            hash_scalar(hash, action.impulse_strength);
            hash_scalar(hash, action.impulse_lockout_ticks);
            hash_scalar(hash, action.impulse_strength_mode);
            hash_scalar(hash, action.impulse_strength_vertical);
            hash_scalar(hash, action.impulse_flags);
            hash_scalar(hash, action.damage_stagger_authored);
            hash_scalar(hash, action.damage_stagger);
            hash_scalar(hash, action.spawn_lifetime_ticks);
            hash_scalar(hash, action.repeat_count_min);
            hash_scalar(hash, action.repeat_count_max);
            hash_float(hash, action.repeat_scatter_radius);
            hash_scalar(hash, action.repeat_layout);
            hash_scalar(hash, action.repeat_stagger_lifetime_ticks);
            hash_scalar(hash, action.pull_mode);
            hash_float(hash, action.pull_distance);
            hash_scalar(hash, action.pull_airtime_ticks);
            hash_float(hash, action.pull_max_speed);
            hash_scalar(hash, action.ui_id);
            hash_scalar(hash, action.spawn_placement);
            hash_float(hash, action.pull_strength);
            hash_scalar(hash, action.reserve_refill_count);
            hash_scalar(hash, action.reserve_refill_percent);
            hash_scalar(hash, action.condition_type);
            hash_scalar(hash, action.possibility_percent);
        }
    }
}

void reject_unknown_keys(
    const YAML::Node& node,
    std::initializer_list<const char*> keys,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_kind,
    std::uint32_t template_id = 0);

void hash_actor_template(
    std::uint64_t* hash,
    const ActorTemplateConfig& actor_template) {
    hash_scalar(hash, actor_template.actor_template_id);
    hash_string(hash, actor_template.name);
    hash_scalar(hash, actor_template.entity_type);
    hash_scalar(hash, actor_template.actor_type);
    hash_scalar(hash, actor_template.server_only);
    hash_vec3(hash, actor_template.transform_position);
    hash_scalar(hash, actor_template.collider_template_id);
    hash_scalar(hash, actor_template.health.hp);
    hash_scalar(hash, actor_template.health.max_hp);
    hash_vec3(hash, actor_template.hitbox_center);
    hash_vec3(hash, actor_template.hitbox_half_extents);
    hash_float(hash, actor_template.move_speed_meters_per_second);
    hash_scalar(hash, actor_template.movement_controller_type);
    hash_scalar(hash, actor_template.movement_collider_template_id);
    hash_vec3(hash, actor_template.movement_gravity);
    hash_float(hash, actor_template.movement_max_slope_degrees);
    hash_float(hash, actor_template.movement_step_height);
    hash_float(hash, actor_template.movement_ground_probe_distance);
    hash_float(hash, actor_template.movement_ground_snap_distance);
    hash_float(hash, actor_template.movement_max_yaw_degrees_per_second);
    hash_float(hash, actor_template.movement_sprint_speed_meters_per_second);
    hash_scalar(hash, actor_template.movement_sprint_ticks);
    hash_scalar(hash, actor_template.movement_sprint_recover_ticks);
    hash_float(hash, actor_template.force_resistance);
    hash_scalar(hash, actor_template.immune_effects);
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.body_boxes.size()));
    for (const KernelBodyBoxDefinition& box : actor_template.body_boxes) {
        hash_vec3(hash, box.center);
        hash_vec3(hash, box.half_extents);
        hash_scalar(hash, box.hit_zone);
    }
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.has_seat ? 1u : 0u));
    hash_vec3(hash, actor_template.seat_offset);
    hash_string(hash, actor_template.riding.mount_ref);
    hash_string(hash, actor_template.riding.rider_status_ref);
    hash_string(hash, actor_template.riding.mount_status_ref);
    hash_scalar(hash, actor_template.riding.thrown_ticks);
    hash_scalar(hash, actor_template.riding.summon_weapon_id);
    hash_scalar(hash, actor_template.riding.mount_dies_alone);
    hash_float(hash, actor_template.stagger.threshold);
    hash_float(hash, actor_template.stagger.per_damage);
    hash_float(hash, actor_template.stagger.decay_per_tick);
    hash_scalar(hash, actor_template.stagger.decay_delay_ticks);
    hash_scalar(hash, actor_template.stagger.duration_ticks);
    hash_scalar(hash, actor_template.stagger.immunity_ticks);
    hash_scalar(hash, actor_template.knockdown_recovery_ticks);
    hash_scalar(hash, actor_template.shelter_capacity);
    hash_scalar(hash, actor_template.shelter_hides_occupants);
    hash_scalar(hash, actor_template.death_policy);
    hash_scalar(hash, actor_template.movement_collision_mask);
    hash_float(hash, actor_template.movement_hover_height_meters);
    hash_float(
        hash, actor_template.movement_hover_vertical_speed_meters_per_second);
    hash_scalar(hash, actor_template.weapon_slot_count);
    for (std::uint8_t index = 0; index < actor_template.weapon_slot_count; ++index) {
        hash_scalar(hash, actor_template.weapon_ids[index]);
    }
    hash_scalar(hash, actor_template.active_weapon_slot);
    hash_scalar(hash, actor_template.inventory_slot_capacity);
    hash_scalar(
        hash,
        static_cast<std::uint32_t>(actor_template.inventory_slots.size()));
    for (const InventorySlotConfig& slot : actor_template.inventory_slots) {
        hash_scalar(hash, slot.item_template_id);
        hash_scalar(hash, slot.quantity);
    }
    hash_scalar(
        hash,
        static_cast<std::uint32_t>(actor_template.loadout_options.size()));
    for (const InventorySlotConfig& option : actor_template.loadout_options) {
        hash_scalar(hash, option.item_template_id);
        hash_scalar(hash, option.quantity);
    }
    hash_scalar(
        hash,
        static_cast<std::uint32_t>(actor_template.loadout_weapon_options.size()));
    for (const InventorySlotConfig& option : actor_template.loadout_weapon_options) {
        hash_scalar(hash, option.item_template_id);
    }
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.camp_stock.size()));
    for (const InventorySlotConfig& entry : actor_template.camp_stock) {
        hash_scalar(hash, entry.item_template_id);
        hash_scalar(hash, entry.quantity);
    }
    hash_scalar(hash, actor_template.animation_idle);
    hash_scalar(hash, actor_template.animation_chasing);
    hash_scalar(
        hash, static_cast<std::uint32_t>(actor_template.default_controller_role));
    hash_scalar(hash, actor_template.ai_stationary);
    hash_scalar(hash, actor_template.sentry.alert_ticks);
    hash_scalar(hash, actor_template.sentry.alert_on_damage_ticks);
    hash_scalar(hash, actor_template.sentry.forget_ticks);
    hash_scalar(hash, actor_template.sentry.ballistic_retry_cooldown_ticks);
    hash_scalar(hash, actor_template.sentry.patrol_rotation_interval_ticks);
    hash_float(hash, actor_template.sentry.patrol_rotation_min_degrees);
    hash_float(hash, actor_template.sentry.patrol_rotation_max_degrees);
    hash_scalar(hash, actor_template.sentry.weapon_id);
    hash_float(hash, actor_template.chaser.stop_distance_meters);
    hash_float(hash, actor_template.chaser.resume_distance_meters);
    hash_float(hash, actor_template.chaser.input_magnitude);
    hash_float(hash, actor_template.chaser.attack_range_meters);
    hash_float(hash, actor_template.chaser.spacing_meters);
    hash_float(hash, actor_template.chaser.retreat.trigger_distance_meters);
    hash_float(hash, actor_template.chaser.retreat.target_distance_meters);
    hash_float(hash, actor_template.chaser.retreat.input_magnitude);
    hash_scalar(hash, actor_template.chaser.retreat.max_ticks);
    hash_scalar(hash, actor_template.chaser.retreat.cooldown_ticks);
    hash_scalar(hash, actor_template.chaser.retreat.fire_while_retreating);
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.chaser.retreat.style));
    hash_scalar(hash, actor_template.chaser.retreat.run_ticks);
    hash_scalar(hash, actor_template.chaser.retreat.sprint);
    hash_float(hash, actor_template.chaser.sprint_beyond_meters);
    if (const AgentOrbitTuning& orbit = actor_template.chaser.orbit; orbit.enabled) {
        hash_float(hash, orbit.distance_meters);
        hash_float(hash, orbit.radius_min_meters);
        hash_float(hash, orbit.radius_max_meters);
        hash_scalar(hash, orbit.settle_ticks);
        hash_scalar(hash, orbit.retry_ticks);
        hash_float(hash, orbit.clear_meters);
        hash_float(hash, orbit.lose_meters);
        hash_float(hash, orbit.max_height_difference_meters);
        hash_float(hash, orbit.beside_speed_meters_per_second);
        hash_float(hash, orbit.turn_degrees_per_second);
        hash_float(hash, orbit.body_length_meters);
        hash_float(hash, orbit.body_width_meters);
        hash_scalar(hash, orbit.turn_back_min_ticks);
        hash_scalar(hash, orbit.turn_back_max_ticks);
        hash_float(hash, orbit.turn_back_chance);
        hash_scalar(hash, orbit.close_in_ticks);
    }
    {
        const AgentApproachTuning& approach = actor_template.chaser.approach;
        hash_scalar(hash, approach.weight_direct);
        hash_scalar(hash, approach.weight_sidestep);
        hash_scalar(hash, approach.weight_flank);
        hash_float(hash, approach.direct_within_meters);
        const AgentSidestepTuning& sidestep = approach.sidestep;
        hash_float(hash, sidestep.distance_min_meters);
        hash_float(hash, sidestep.distance_max_meters);
        hash_float(hash, sidestep.apex_meters);
        hash_float(hash, sidestep.within_meters);
        hash_float(hash, sidestep.aim_miss_meters);
        hash_float(hash, sidestep.aim_min_degrees);
        hash_float(hash, sidestep.aim_max_degrees);
        hash_scalar(hash, sidestep.reaction_ticks);
        hash_float(hash, sidestep.chance);
        hash_scalar(hash, sidestep.cooldown_ticks);
        hash_scalar(hash, sidestep.cooldown_max_ticks);
        hash_scalar(hash, sidestep.max_per_approach);
        hash_scalar(hash, sidestep.firing_grace_ticks);
        hash_float(hash, approach.flank.radius_meters);
        hash_float(hash, approach.flank.angle_min_degrees);
        hash_float(hash, approach.flank.angle_max_degrees);
        hash_float(hash, approach.flank.arrive_meters);
    }
    hash_float(hash, actor_template.chaser.leap.min_distance_meters);
    hash_float(hash, actor_template.chaser.leap.max_distance_meters);
    hash_float(hash, actor_template.chaser.leap.landing_distance_meters);
    hash_float(hash, actor_template.chaser.leap.apex_meters);
    hash_float(hash, actor_template.chaser.leap.fall_share);
    hash_float(
        hash, actor_template.chaser.leap.max_horizontal_speed_meters_per_second);
    hash_float(hash, actor_template.chaser.leap.max_rise_meters);
    hash_scalar(hash, actor_template.chaser.leap.cooldown_ticks);
    hash_scalar(hash, actor_template.chaser.leap.attack_lead_ticks);
    hash_float(hash, actor_template.chaser.charge.min_distance_meters);
    hash_float(hash, actor_template.chaser.charge.max_distance_meters);
    hash_scalar(hash, actor_template.chaser.charge.windup_ticks);
    hash_float(hash, actor_template.chaser.charge.speed_meters_per_second);
    hash_float(hash, actor_template.chaser.charge.overshoot_meters);
    hash_scalar(hash, actor_template.chaser.charge.cooldown_ticks);
    hash_scalar(hash, actor_template.chaser.charge.weapon_id);
    hash_float(hash, actor_template.chaser.charge.max_height_difference_meters);
    hash_scalar(hash, actor_template.chaser.charge.needs_walkable_line);
    hash_scalar(hash, actor_template.chaser.charge.windup_animation);
    hash_scalar(hash, actor_template.chaser.charge.has_windup_animation);
    hash_float(hash, actor_template.squad.slot_radius_meters);
    hash_float(hash, actor_template.squad.input_magnitude);
    hash_float(hash, actor_template.squad.leash_meters);
    hash_float(hash, actor_template.squad.leash_in_sight_meters);
    hash_float(hash, actor_template.squad.leash_resume_meters);
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.skills.size()));
    for (const AgentSkillConfig& skill : actor_template.skills) {
        hash_scalar(hash, static_cast<std::uint32_t>(skill.type));
        hash_scalar(hash, skill.weapon_id);
        hash_string(hash, skill.sp_attack_ref);
        hash_float(hash, skill.range_min_meters);
        hash_float(hash, skill.range_max_meters);
        hash_scalar(hash, skill.cooldown_ticks);
        hash_scalar(hash, skill.weight);
        hash_string(hash, skill.item_ref);
        hash_scalar(hash, skill.when.has_when_state ? 1u + static_cast<std::uint32_t>(skill.when.when_state) : 0u);
        hash_scalar(hash, skill.when.has_on_state_enter
                              ? 1u + static_cast<std::uint32_t>(skill.when.on_state_enter) : 0u);
        hash_scalar(hash, skill.when.on_spawn);
        hash_scalar(hash, skill.when.on_damaged);
        hash_float(hash, skill.when.hp_below);
        hash_string(hash, skill.when.missing_status_ref);
        hash_string(hash, skill.when.status_ref);
        hash_string(hash, skill.when.shared_group);
        hash_scalar(hash, skill.when.shared_max_active);
        hash_scalar(hash, skill.when.shared_cooldown_ticks);
        hash_scalar(hash, skill.when.once);
        hash_scalar(hash, skill.spread);
        hash_scalar(hash, skill.shots_base);
        hash_scalar(hash, skill.shots_per_player);
        hash_scalar(hash, skill.shots_max);
        hash_scalar(hash, skill.rooted);
        hash_scalar(hash, skill.turn_lock_ticks);
    }
    const BossPhasesConfig& boss = actor_template.boss_phases;
    hash_scalar(hash, static_cast<std::uint32_t>(boss.steps.size()));
    hash_string(hash, boss.hold_status_ref);
    hash_string(hash, boss.portal_ref);
    hash_scalar(hash, boss.max_open_portals);
    hash_scalar(hash, boss.max_live_units);
    for (const std::uint32_t weapon : boss.quiet_weapon_ids) hash_scalar(hash, weapon);
    hash_string(hash, boss.opening_status_ref);
    for (const std::uint32_t weapon : boss.opening_weapon_ids) hash_scalar(hash, weapon);
    const auto hash_locomotion = [&](const BossLocomotionConfig& locomotion) {
        hash_float(hash, locomotion.stop_distance_meters);
        hash_float(hash, locomotion.resume_distance_meters);
        hash_float(hash, locomotion.retreat_trigger_meters);
    };
    hash_locomotion(boss.locomotion);
    for (const BossPhaseStepConfig& step : boss.steps) {
        hash_float(hash, step.below);
        hash_string(hash, step.status_ref);
        hash_string(hash, step.gate_ref);
        hash_scalar(hash, step.hold_ticks);
        hash_float(hash, step.hold_retreat_meters);
        hash_string(hash, step.item_ref);
        hash_scalar(hash, step.portals.base);
        hash_scalar(hash, step.portals.per_player);
        hash_scalar(hash, step.portals.max);
        hash_scalar(hash, step.portals.every_ticks);
        hash_float(hash, step.portals.ring_min_meters);
        hash_float(hash, step.portals.ring_max_meters);
        for (const BossPortalUnitConfig& unit : step.portals.units) {
            hash_string(hash, unit.entity_template_ref);
            hash_scalar(hash, unit.count);
        }
        hash_locomotion(step.locomotion);
        hash_string(hash, step.shared_group);
        hash_scalar(hash, step.shared_max_active);
        hash_scalar(hash, step.shared_cooldown_ticks);
    }
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.hunter.target_source));
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.hunter.on_target_lost));
    hash_scalar(hash, actor_template.hunter.repath_ticks);
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.lock_target.on_target_lost));
    hash_scalar(hash, actor_template.lock_target.give_up_ticks);
    hash_scalar(hash, actor_template.lock_target.repath_ticks);
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.lock_target.target_relations));
    hash_scalar(hash, actor_template.remote_command_min_switch_interval_ticks);
    hash_float(hash, actor_template.follow.stop_meters);
    hash_float(hash, actor_template.follow.resume_meters);
    hash_float(hash, actor_template.follow.leash.leash_meters);
    hash_float(hash, actor_template.follow.leash.leash_resume_meters);
    hash_scalar(hash, actor_template.follow.repath_ticks);
    hash_scalar(hash, actor_template.summon_max_per_owner);
    hash_float(hash, actor_template.guard.leash_meters);
    hash_float(hash, actor_template.guard.leash_resume_meters);
    hash_float(hash, actor_template.patrol.leash_meters);
    hash_float(hash, actor_template.patrol.leash_resume_meters);
    hash_scalar(hash, actor_template.spawner.authored ? 1u : 0u);
    hash_scalar(
        hash, static_cast<std::uint32_t>(actor_template.spawner.trigger));
    hash_scalar(hash, actor_template.spawner.calls_per_alert);
    hash_vec3(hash, actor_template.spawner.offset);
    hash_scalar(hash, actor_template.spawner.seed);
    hash_scalar(hash, actor_template.spawner.interval_ticks);
    hash_scalar(hash, actor_template.spawner.first_wave_delay_ticks);
    hash_scalar(hash, actor_template.spawner.max_live_agents);
    hash_float(hash, actor_template.spawner.radius);
    hash_scalar(hash, actor_template.spawner.count_min);
    hash_scalar(hash, actor_template.spawner.count_max);
    hash_controller_spec(hash, actor_template.spawner.controller);
    for (const SpawnCompositionEntry& entry : actor_template.spawner.composition) {
        hash_string(hash, entry.entity_template_ref);
        hash_scalar(hash, entry.min_count);
        hash_scalar(hash, entry.max_count);
    }
    hash_scalar(hash, actor_template.spawner.entry.authored ? 1u : 0u);
    hash_scalar(hash, actor_template.spawner.entry.max_ticks);
    hash_scalar(hash, actor_template.spawner.entry.stagger_ticks);
    hash_scalar(hash, actor_template.spawner.entry.movement_collision_mask);
    hash_string(hash, actor_template.spawner.entry.phasing_status_ref);
    for (const SpawnerEntryExit& door : actor_template.spawner.entry.exits) {
        hash_vec3(hash, door.start);
        hash_vec3(hash, door.exit);
    }
    hash_scalar(hash, actor_template.vision.camp);
    hash_scalar(hash, actor_template.vision.vision_collider_template_id);
    hash_scalar(hash, actor_template.vision.max_visible_hostiles);
    hash_scalar(hash, actor_template.vision.max_visible_allies);
    hash_scalar(hash, actor_template.vision.max_visible_neutrals);
    hash_vec3(hash, actor_template.vision.local_origin);
    hash_vec3(hash, actor_template.vision.local_forward);
    hash_scalar(hash, actor_template.ai_controller_type);
    hash_scalar(hash, actor_template.ai_tick_interval);
    hash_scalar(hash, static_cast<std::uint32_t>(actor_template.director_kind));
    hash_scalar(hash, actor_template.director_spawn_target_count);
    hash_scalar(hash, actor_template.director_spawn_entity_template_id);
    hash_scalar(hash, actor_template.director_spawn_actor_template_id);
    hash_string(hash, actor_template.director_spawn_entity_template_ref);
    hash_vec3(hash, actor_template.director_spawn_position);
    hash_float(hash, actor_template.director_spawn_radius);
    hash_scalar(hash, actor_template.director_spawn_seed);
    hash_controller_spec(hash, actor_template.director_spawn_controller);
    for (const ActorTemplateConfig::GameRuleNodeConfig& node :
         actor_template.game_rule_nodes) {
        hash_scalar(hash, node.node_id);
        hash_string(hash, node.id);
        hash_scalar(hash, node.condition_type);
        hash_scalar(hash, node.condition_count);
        hash_scalar(hash, node.group_id);
        hash_string(hash, node.group);
        hash_scalar(hash, node.has_spawn_effect);
        hash_scalar(hash, node.spawn_count);
        hash_string(hash, node.spawn_entity_template_ref);
        hash_scalar(hash, node.spawn_entity_template_id);
        hash_vec3(hash, node.spawn_position);
        hash_scalar(hash, static_cast<std::uint32_t>(node.spawn_at.size()));
        for (const GameRuleSpawnAnchor& anchor : node.spawn_at) {
            hash_scalar(hash, static_cast<std::uint32_t>(anchor.kind));
            hash_string(hash, anchor.site);
            if (!anchor.point.empty()) hash_string(hash, anchor.point);
            hash_scalar(hash, anchor.index);
            hash_scalar(hash, static_cast<std::uint32_t>(anchor.layer));
            hash_float(hash, anchor.x);
            hash_float(hash, anchor.z);
        }
        hash_float(hash, node.spawn_radius);
        hash_scalar(hash, node.spawn_seed);
        hash_controller_spec(hash, node.spawn_controller);
        hash_string(hash, node.spawn_mount_ref);
        hash_game_rule_hold(hash, node.hold_ticks, node.hold_radius, node.assault);
        hash_scalar(hash, node.patrols_last_stage ? 1u : 0u);
        hash_scalar(hash, node.patrol_combat ? 1u : 0u);
        hash_vec3(hash, node.hold_offset);
        hash_scalar(hash, node.wait_ticks);
        hash_game_rule_altar(hash, node.guards, node.reward);
        hash_string(hash, node.boss_entity_template_ref);
        hash_float(hash, node.boss.distance_meters);
        hash_scalar(hash, node.boss.time_limit_ticks);
        hash_float(hash, node.boss.combat_radius);
        hash_game_rule_boss_extra(hash, node.boss);
        hash_scalar(hash, node.optional ? 1u : 0u);
        for (const std::uint32_t next_node_id : node.next_node_ids) {
            hash_scalar(hash, next_node_id);
        }
    }
    hash_game_rule_altars(hash, actor_template.game_rule_altars);
    hash_string(hash, actor_template.game_rule_hold_drop_ref);
    hash_scalar(hash, actor_template.game_rule_hold_drop_count);
    hash_string(hash, actor_template.activated_trigger.action_graph_ref);
    for (const auto& parameter : actor_template.activated_trigger.parameters) {
        hash_string(hash, parameter.first);
        hash_string(hash, parameter.second);
    }
    hash_string(hash, actor_template.collision_trigger.action_graph_ref);
    hash_scalar(hash, actor_template.collision_trigger_mask);
    for (const auto& parameter : actor_template.collision_trigger.parameters) {
        hash_string(hash, parameter.first);
        hash_string(hash, parameter.second);
    }
    hash_string(hash, actor_template.health_depleted_trigger.action_graph_ref);
    for (const auto& parameter :
         actor_template.health_depleted_trigger.parameters) {
        hash_string(hash, parameter.first);
        hash_string(hash, parameter.second);
    }
    hash_string(hash, actor_template.destroy_entity_trigger.action_graph_ref);
    for (const auto& parameter : actor_template.destroy_entity_trigger.parameters) {
        hash_string(hash, parameter.first);
        hash_string(hash, parameter.second);
    }
    hash_scalar(hash, actor_template.trigger_collider_template_id);
    hash_scalar(hash, actor_template.portal.struct_size);
    hash_string(hash, actor_template.portal_exit_template_ref);
    hash_vec3(hash, actor_template.portal.destination);
    hash_vec3(hash, actor_template.portal.forward);
    hash_scalar(hash, actor_template.portal.arrival_grace_ticks);
    hash_scalar(hash, actor_template.portal.arrival_immunity_ticks);
    hash_float(hash, actor_template.rolling.speed_meters_per_second);
    hash_float(hash, actor_template.rolling.min_radius_meters);
    hash_float(hash, actor_template.rolling.max_radius_meters);
    hash_scalar(hash, actor_template.overlap_trigger_mask);
    hash_scalar(hash, actor_template.overlap_trigger_instigators);
    for (const TriggerBindingConfig* trigger : {
             &actor_template.enter_trigger,
             &actor_template.overlap_trigger,
             &actor_template.exit_trigger,
         }) {
        hash_string(hash, trigger->action_graph_ref);
        for (const auto& parameter : trigger->parameters) {
            hash_string(hash, parameter.first);
            hash_string(hash, parameter.second);
        }
    }
    hash_scalar(hash, actor_template.prop.interaction.capability_flags);
    hash_scalar(hash, actor_template.prop.interaction.line_of_sight_required);
    hash_float(hash, actor_template.prop.interaction.interaction_range);
    hash_scalar(hash, actor_template.prop.interaction.line_of_sight_blocking_mask);
    hash_float(hash, actor_template.prop.carry_offset_x);
    hash_float(hash, actor_template.prop.carry_offset_y);
    hash_float(hash, actor_template.prop.carry_offset_z);
    hash_scalar(
        hash,
        actor_template.prop.throw_trajectory_projectile_template_id);
    hash_scalar(hash, actor_template.prop.lifetime_ticks);
    hash_scalar(hash, actor_template.prop.population_group_id);
    hash_scalar(hash, actor_template.prop.importance);
    hash_scalar(hash, actor_template.skeleton.enabled);
    if (actor_template.skeleton.enabled) {
        hash_scalar(hash, actor_template.skeleton.skeleton_asset_id);
        hash_scalar(hash, actor_template.skeleton.content_hash);
        hash_scalar(hash, actor_template.skeleton.root_bone_index);
        hash_scalar(hash, actor_template.skeleton.body_bone_index);
        hash_scalar(
            hash,
            static_cast<std::uint32_t>(
                actor_template.skeleton.legs.size()));
        // Tuning only: the legs' bones and bend geometry belong to the rig and
        // are hashed with the skeleton asset instead.
        for (const SkeletonLegConfig& leg : actor_template.skeleton.legs) {
            hash_string(hash, leg.id);
            hash_scalar(hash, leg.gait_group);
            hash_float(hash, leg.step_height_meters);
            hash_float(hash, leg.max_reach_ratio);
        }
        hash_float(hash, actor_template.skeleton.input_deadzone);
        hash_float(hash, actor_template.skeleton.step_threshold_meters);
        hash_scalar(hash, actor_template.skeleton.step_duration_ticks);
        hash_scalar(hash, actor_template.skeleton.max_swinging_legs);
        hash_float(hash, actor_template.skeleton.body_follow_speed);
        hash_float(hash, actor_template.skeleton.slope_alignment);
        hash_float(hash, actor_template.skeleton.stance_crouch_meters);
        hash_scalar(hash, actor_template.skeleton.foothold_query_type);
        hash_float(
            hash,
            actor_template.skeleton.foothold_query_start_height_meters);
        hash_float(
            hash,
            actor_template.skeleton.foothold_query_distance_meters);
        hash_scalar(
            hash,
            static_cast<std::uint32_t>(
                actor_template.skeleton.foothold_candidate_offsets.size()));
        for (const KernelVec2& offset :
             actor_template.skeleton.foothold_candidate_offsets) {
            hash_vec2(hash, offset);
        }
        for (const std::uint32_t leg_index :
             actor_template.skeleton.processing_order) {
            hash_scalar(hash, leg_index);
        }
        // Only the meaning: the geometry these apply to belongs to the rig and
        // is hashed with the skeleton asset instead.
        hash_scalar(
            hash,
            static_cast<std::uint32_t>(
                actor_template.skeleton.has_collision_flags ? 1u : 0u));
        hash_scalar(hash, actor_template.skeleton.collision_flags.hit_zone);
        hash_scalar(
            hash, actor_template.skeleton.collision_flags.purpose_flags);
        hash_scalar(hash, actor_template.skeleton.collision_flags.layer_mask);
    }
}

std::vector<PropPopulationRuleConfig> prop_population_rules_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    if (!node || !node.IsSequence()) {
        throw std::runtime_error(
            "prop_population_rules must be a sequence: " + path);
    }
    std::vector<PropPopulationRuleConfig> rules;
    for (const YAML::Node& entry : node) {
        reject_unknown_keys(
            entry,
            {"id", "name", "max_alive", "cleanup_runs_on_destroy"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!entry["id"] || !entry["name"] || !entry["max_alive"]) {
            throw std::runtime_error(
                "prop population rule requires id, name, and max_alive: " +
                path);
        }
        PropPopulationRuleConfig rule;
        rule.name = entry["name"].as<std::string>();
        rule.definition.struct_size = sizeof(rule.definition);
        rule.definition.population_group_id = entry["id"].as<std::uint32_t>();
        rule.definition.max_alive = entry["max_alive"].as<std::uint32_t>();
        // See KernelPropPopulationRuleDefinition: expiry and eviction run the
        // members' on_destroy_entity graphs too.
        rule.definition.cleanup_runs_on_destroy =
            entry["cleanup_runs_on_destroy"] &&
                entry["cleanup_runs_on_destroy"].as<bool>()
            ? 1u
            : 0u;
        if (rule.definition.population_group_id == 0u || rule.name.empty() ||
            rule.definition.max_alive == 0u ||
            rule.definition.max_alive > 256u) {
            throw std::runtime_error(
                "prop population rule id and name must be non-empty and "
                "max_alive must be between 1 and 256: " + path);
        }
        const bool duplicate = std::any_of(
            rules.begin(),
            rules.end(),
            [&](const PropPopulationRuleConfig& candidate) {
                return candidate.name == rule.name ||
                    candidate.definition.population_group_id ==
                        rule.definition.population_group_id;
            });
        if (duplicate) {
            throw std::runtime_error(
                "prop population rule id and name must be unique: " + path);
        }
        rules.push_back(std::move(rule));
    }
    return rules;
}

std::uint32_t prop_population_group_id_from_ref(
    const YAML::Node& node,
    const std::vector<PropPopulationRuleConfig>& rules) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error(
            "prop population_group reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    const auto found = std::find_if(
        rules.begin(),
        rules.end(),
        [&value](const PropPopulationRuleConfig& rule) {
            return rule.name == value;
        });
    if (found == rules.end()) {
        throw std::runtime_error("unknown prop population_group: " + value);
    }
    return found->definition.population_group_id;
}

KernelWeaponMechanicsDefinition hitscan_weapon(
    std::uint8_t weapon_id,
    std::uint16_t magazine_size,
    float max_range) {
    KernelWeaponMechanicsDefinition weapon{};
    weapon.struct_size = sizeof(KernelWeaponMechanicsDefinition);
    weapon.weapon_id = weapon_id;
    weapon.fire_mode = KernelWeaponFireMode_Hitscan;
    weapon.magazine_size = magazine_size;
    weapon.reserve_magazines = kDefaultReserveMagazines;
    // damage and collision_mask are left at zero on purpose:
    // apply_weapon_template_references fills them in from the projectile
    // template this weapon points at, the same way it does for every other
    // fire mode. One authoring surface for both.
    weapon.max_range = max_range;
    weapon.pellet_count = 1;
    return weapon;
}

KernelWeaponMechanicsDefinition shotgun_weapon(
    std::uint8_t weapon_id,
    std::uint16_t magazine_size,
    float max_range,
    std::uint8_t pellet_count,
    float pellet_spread) {
    KernelWeaponMechanicsDefinition weapon =
        hitscan_weapon(weapon_id, magazine_size, max_range);
    weapon.fire_mode = KernelWeaponFireMode_Shotgun;
    weapon.pellet_count = pellet_count;
    weapon.pellet_spread = pellet_spread;
    return weapon;
}

KernelWeaponMechanicsDefinition area_effect_weapon(
    std::uint8_t weapon_id,
    std::uint16_t magazine_size) {
    KernelWeaponMechanicsDefinition weapon{};
    weapon.struct_size = sizeof(KernelWeaponMechanicsDefinition);
    weapon.weapon_id = weapon_id;
    weapon.fire_mode = KernelWeaponFireMode_Projectile;
    weapon.magazine_size = magazine_size;
    weapon.reserve_magazines = kDefaultReserveMagazines;
    // damage is left at zero on purpose: apply_weapon_template_references
    // fills it in from the projectile template this weapon points at.
    weapon.pellet_count = 1;
    weapon.projectile_template_id = weapon_id;
    return weapon;
}

KernelWeaponMechanicsDefinition melee_weapon(
    std::uint8_t weapon_id,
    std::uint16_t magazine_size) {
    KernelWeaponMechanicsDefinition weapon{};
    weapon.struct_size = sizeof(KernelWeaponMechanicsDefinition);
    weapon.weapon_id = weapon_id;
    weapon.fire_mode = KernelWeaponFireMode_Melee;
    weapon.magazine_size = magazine_size;
    weapon.reserve_magazines = kDefaultReserveMagazines;
    // damage, collision_mask and the collider binding are all left at zero:
    // apply_weapon_template_references fills them from the shot template and
    // the melee_collider this weapon names, the same way it does for a
    // hitscan. max_range stays zero on purpose -- a melee weapon's reach is
    // its cone's, and nothing reads this field for one.
    weapon.pellet_count = 1;
    return weapon;
}

KernelWeaponMechanicsDefinition beam_weapon(
    std::uint8_t weapon_id,
    std::uint16_t magazine_size) {
    KernelWeaponMechanicsDefinition weapon{};
    weapon.struct_size = sizeof(KernelWeaponMechanicsDefinition);
    weapon.weapon_id = weapon_id;
    weapon.fire_mode = KernelWeaponFireMode_Projectile;
    weapon.magazine_size = magazine_size;
    weapon.reserve_magazines = kDefaultReserveMagazines;
    // damage is left at zero on purpose: apply_weapon_template_references
    // fills it in from the projectile template this weapon points at.
    weapon.pellet_count = 1;
    weapon.projectile_template_id = weapon_id;
    return weapon;
}

bool validate_weapon_mechanics(
    const KernelWeaponMechanicsDefinition& weapon) {
    if (weapon.struct_size < sizeof(KernelWeaponMechanicsDefinition) ||
        weapon.magazine_size == 0 ||
        (weapon.fire_mode != KernelWeaponFireMode_Projectile &&
         weapon.fire_mode != KernelWeaponFireMode_TargetedStrike &&
         weapon.fire_mode != KernelWeaponFireMode_TargetedStrikeSurface &&
         weapon.fire_mode != KernelWeaponFireMode_TargetedStrikeActor &&
         weapon.damage == 0) ||
        weapon.fire_action_template_id == 0u ||
        weapon.reload_action_template_id == 0u ||
        weapon.fire_mode > KernelWeaponFireMode_TargetedStrikeActor) {
        return false;
    }
    if (weapon.fire_mode == KernelWeaponFireMode_Projectile) {
        return weapon.projectile_template_id != 0;
    }
    // Mirrors validate_weapon_mechanics on the kernel side.
    if (weapon.fire_mode == KernelWeaponFireMode_TargetedStrikeActor) {
        return weapon.projectile_template_id != 0 && weapon.max_range > 0.0f &&
               weapon.melee_collider_template_id != 0;
    }
    if (weapon.fire_mode == KernelWeaponFireMode_TargetedStrike ||
        weapon.fire_mode == KernelWeaponFireMode_TargetedStrikeSurface) {
        return weapon.projectile_template_id != 0 && weapon.max_range > 0.0f;
    }
    // A melee weapon's reach is the cone on the collider template it names, so
    // it is deliberately not held to max_range the way the other instant modes
    // are. Mirrors validate_weapon_mechanics on the kernel side.
    if (weapon.fire_mode == KernelWeaponFireMode_Melee ||
        weapon.fire_mode == KernelWeaponFireMode_LockInstant ||
        weapon.fire_mode == KernelWeaponFireMode_LockMissile) {
        return weapon.melee_collider_template_id != 0 &&
               weapon.projectile_template_id != 0;
    }
    if (weapon.max_range <= 0.0f) {
        return false;
    }
    if ((weapon.fire_mode == KernelWeaponFireMode_Hitscan ||
         weapon.fire_mode == KernelWeaponFireMode_Shotgun) &&
        weapon.segment_collider_template_id == 0) {
        return false;
    }
    return weapon.fire_mode != KernelWeaponFireMode_Shotgun ||
           weapon.pellet_count != 0;
}

std::string trim_ascii(const std::string& value) {
    const auto first = std::find_if_not(
        value.begin(),
        value.end(),
        [](unsigned char ch) { return std::isspace(ch); });
    const auto last = std::find_if_not(
        value.rbegin(),
        value.rend(),
        [](unsigned char ch) { return std::isspace(ch); })
                          .base();
    return first >= last ? std::string{} : std::string(first, last);
}

std::uint32_t collision_mask_token_from_yaml(const std::string& token) {
    if (token == "actor" || token == "damageable") {
        return KERNEL_COLLISION_MASK_DAMAGEABLE;
    }
    if (token == "none" || token == "0") {
        return KERNEL_COLLISION_MASK_NONE;
    }
    if (token == "hostile_side") {
        return KERNEL_COLLISION_LAYER_HOSTILE_SIDE;
    }
    if (token == "player_side") {
        return KERNEL_COLLISION_LAYER_PLAYER_SIDE;
    }
    if (token == "neutral") {
        return KERNEL_COLLISION_LAYER_NEUTRAL;
    }
    if (token == "projectile") {
        return KERNEL_COLLISION_LAYER_PROJECTILE;
    }
    if (token == "area_effect") {
        return KERNEL_COLLISION_LAYER_PROJECTILE;
    }
    if (token == "agent_vision") {
        return KERNEL_COLLISION_LAYER_AGENT_VISION;
    }
    if (token == "terrain") {
        return KERNEL_COLLISION_LAYER_TERRAIN;
    }
    if (token == "static_obstacle") {
        return KERNEL_COLLISION_LAYER_STATIC_OBSTACLE;
    }
    if (token == "prop") {
        return KERNEL_COLLISION_MASK_PROP;
    }
    // A rig's own bones. Pair it with a side -- gameplay_category_mask is built
    // from the side bits alone, so "limb" by itself matches nothing and the
    // shot passes straight through.
    if (token == "limb") {
        return KERNEL_COLLISION_LAYER_LIMB;
    }
    throw std::runtime_error("unsupported collision_mask: " + token);
}

std::uint32_t collision_mask_from_yaml(
    const YAML::Node& node,
    std::uint32_t default_mask = KERNEL_COLLISION_MASK_DAMAGEABLE) {
    if (!node) {
        return default_mask;
    }
    const std::string value = node.as<std::string>();
    std::uint32_t mask = 0;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t separator = value.find('|', start);
        const std::string token = trim_ascii(value.substr(
            start,
            separator == std::string::npos ? std::string::npos : separator - start));
        if (token.empty()) {
            throw std::runtime_error("empty collision_mask token: " + value);
        }
        mask |= collision_mask_token_from_yaml(token);
        if (separator == std::string::npos) {
            break;
        }
        start = separator + 1;
    }
    return mask;
}

// movement.collision_mask names the geometry that stops a body, which is a
// different axis from the gameplay categories collision_mask_from_yaml parses --
// see the KERNEL_MOVEMENT_LAYER_* comment in kernel_types.h. It is spelled the
// same way as a projectile's collision_mask
// (projectile_templates/44_projectile_fire_ball.yaml) because it is authored the
// same way -- a '|' list of layer names -- but it is kept as its own token set
// so the two vocabularies cannot be confused:
// "hostile_side" is meaningless under movement and must fail loudly rather than
// resolve to some unrelated bit.
std::uint32_t movement_collision_layer_token_from_yaml(
    const std::string& token) {
    if (token == "terrain") {
        return KERNEL_MOVEMENT_LAYER_TERRAIN;
    }
    if (token == "static_obstacle") {
        return KERNEL_MOVEMENT_LAYER_STATIC_OBSTACLE;
    }
    if (token == "actor") {
        return KERNEL_MOVEMENT_LAYER_ACTOR;
    }
    // A rig's own bones. Naming it is the only way to collide with legs, which
    // is what keeps the cost off every template that has no use for them.
    if (token == "limb") {
        return KERNEL_MOVEMENT_LAYER_LIMB;
    }
    // A scene's invisible edge walls. Only what names it is stopped -- the
    // player -- so agents keep walking where they always did.
    if (token == "player_barrier") {
        return KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER;
    }
    throw std::runtime_error("unsupported movement collision_mask: " + token);
}

std::uint32_t movement_collision_mask_from_yaml(const YAML::Node& node) {
    const std::string value = node.as<std::string>();
    std::uint32_t mask = 0u;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t separator = value.find('|', start);
        const std::string token = trim_ascii(value.substr(
            start,
            separator == std::string::npos
                ? std::string::npos
                : separator - start));
        if (token.empty()) {
            throw std::runtime_error(
                "empty movement collision_mask token: " + value);
        }
        mask |= movement_collision_layer_token_from_yaml(token);
        if (separator == std::string::npos) {
            break;
        }
        start = separator + 1;
    }
    if (mask == 0u) {
        throw std::runtime_error(
            "movement collision_mask must name at least one layer: " + value);
    }
    return mask;
}

// hit_zone is authored as a decimal multiplier and stored as hundredths: 0.5
// becomes 50. Rounded rather than truncated, or 0.29 lands on 28 the moment the
// literal is not exactly representable. The step is therefore 0.01, and a value
// finer than that is rounded rather than rejected -- but anything that is not a
// sane multiplier fails loudly here rather than becoming a silently harmless or
// absurdly lethal volume.
std::uint16_t hit_zone_from_yaml(
    const YAML::Node& node,
    const std::string& context) {
    if (!node) {
        return KERNEL_HIT_ZONE_UNSCALED;
    }
    const double value = node.as<double>();
    if (!std::isfinite(value) || value < 0.0) {
        throw std::runtime_error(
            "hit_zone must be finite and non-negative: " + context);
    }
    const double hundredths = std::round(value * 100.0);
    if (hundredths > 65535.0) {
        throw std::runtime_error(
            "hit_zone exceeds the maximum multiplier of 655.35: " + context);
    }
    return static_cast<std::uint16_t>(hundredths);
}

void require_supported_collision_mask(
    std::uint32_t mask,
    std::uint32_t supported_mask,
    const std::string& context) {
    if ((mask & ~supported_mask) != 0u) {
        throw std::runtime_error(
            context + " contains unsupported collision_mask bits");
    }
}

std::uint8_t motion_model_from_yaml(const YAML::Node& node) {
    const std::string value = node ? node.as<std::string>() : "linear";
    if (value == "linear") {
        return KernelProjectileMotionModel_Linear;
    }
    if (value == "parabolic") {
        return KernelProjectileMotionModel_Parabolic;
    }
    if (value == "homing") {
        return KernelProjectileMotionModel_Homing;
    }
    throw std::runtime_error("unsupported projectile movement_model: " + value);
}

std::uint8_t hit_response_from_yaml(const YAML::Node& node) {
    const std::string value = node ? node.as<std::string>() : "destroy";
    if (value == "destroy") {
        return KernelProjectileHitResponse_Destroy;
    }
    if (value == "continue") {
        return KernelProjectileHitResponse_Continue;
    }
    if (value == "bounce") {
        return KernelProjectileHitResponse_Bounce;
    }
    if (value == "attach") {
        throw std::runtime_error("projectile hit response is reserved: " + value);
    }
    throw std::runtime_error("unsupported projectile hit_response: " + value);
}

std::uint8_t damage_shape_from_yaml(const YAML::Node& node) {
    const std::string value = node ? node.as<std::string>() : "direct_hit";
    if (value == "direct_hit") {
        return KernelProjectileDamageShape_DirectHit;
    }
    if (value == "none") {
        return KernelProjectileDamageShape_None;
    }
    if (value == "explosion") {
        throw std::runtime_error(
            "projectile damage_shape explosion has moved to an impact trigger");
    }
    if (value == "piercing_segment") {
        return KernelProjectileDamageShape_PiercingSegment;
    }
    if (value == "persistent_beam") {
        throw std::runtime_error("beam damage shape is not supported in this phase");
    }
    throw std::runtime_error("unsupported projectile damage_shape: " + value);
}

std::uint8_t projectile_type_from_yaml(const YAML::Node& node) {
    const std::string value = node ? node.as<std::string>() : "projectile";
    if (value == "projectile" || value == "standard") {
        return KernelProjectileType_Standard;
    }
    if (value == "area_effect") {
        return KernelProjectileType_AreaEffect;
    }
    if (value == "beam") {
        return KernelProjectileType_Beam;
    }
    throw std::runtime_error("unsupported projectile type: " + value);
}

std::uint8_t damage_falloff_from_yaml(const YAML::Node& node) {
    const std::string value = node ? node.as<std::string>() : "none";
    if (value == "none") {
        return KernelProjectileDamageFalloff_None;
    }
    if (value == "linear") {
        return KernelProjectileDamageFalloff_Linear;
    }
    throw std::runtime_error("unsupported projectile damage falloff: " + value);
}

std::uint8_t collision_query_mode_from_yaml(const YAML::Node& node) {
    const std::string value = node ? node.as<std::string>() : "auto";
    if (value == "auto") {
        return KernelProjectileCollisionQueryMode_Auto;
    }
    if (value == "overlap") {
        return KernelProjectileCollisionQueryMode_Overlap;
    }
    if (value == "sweep" || value == "swept") {
        return KernelProjectileCollisionQueryMode_Sweep;
    }
    if (value == "ray") {
        return KernelProjectileCollisionQueryMode_Ray;
    }
    throw std::runtime_error("unsupported projectile collision_query_mode: " + value);
}

std::uint8_t homing_mode_from_yaml(const YAML::Node& node) {
    const std::string value = node ? node.as<std::string>() : "fire_and_forget";
    if (value == "fire_and_forget") {
        return KernelHomingMode_FireAndForget;
    }
    throw std::runtime_error("unsupported homing_mode: " + value);
}

std::uint8_t projectile_sync_mode_from_yaml(const YAML::Node& node) {
    const std::string value =
        node ? node.as<std::string>() : "hybrid_deterministic_then_snapshot";
    if (value == "local_predicted_deterministic") {
        return KernelProjectileSyncMode_LocalPredictedDeterministic;
    }
    if (value == "server_snapshot_only") {
        return KernelProjectileSyncMode_ServerSnapshotOnly;
    }
    if (value == "hybrid_deterministic_then_snapshot") {
        return KernelProjectileSyncMode_HybridDeterministicThenSnapshot;
    }
    throw std::runtime_error("unsupported projectile sync_mode: " + value);
}

std::uint8_t projectile_sync_mode_from_weapon_yaml(const YAML::Node&) {
    return KernelProjectileSyncMode_HybridDeterministicThenSnapshot;
}

KernelVec3 vec3_from_yaml(const YAML::Node& node) {
    if (!node) {
        return KernelVec3{0.0f, 0.0f, 0.0f};
    }
    return KernelVec3{
        node["x"].as<float>(),
        node["y"].as<float>(),
        node["z"].as<float>()};
}

bool finite_vec3_value(const KernelVec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
        std::isfinite(value.z);
}

constexpr float kDegreesToRadians = 3.14159265358979323846f / 180.0f;

// `rotation: {x, y, z, w}`, normalised; `what` names the owner in errors.
KernelQuat rotation_from_yaml(const YAML::Node& rotation, const std::string& what) {
    if (!rotation.IsMap() || !rotation["x"] || !rotation["y"] || !rotation["z"] ||
        !rotation["w"] || rotation.size() != 4u) {
        throw std::runtime_error(what + " rotation needs exactly x, y, z and w");
    }
    const float x = rotation["x"].as<float>();
    const float y = rotation["y"].as<float>();
    const float z = rotation["z"].as<float>();
    const float w = rotation["w"].as<float>();
    const float length = std::sqrt(x * x + y * y + z * z + w * w);
    if (!std::isfinite(length) || length < 1e-6f) {
        throw std::runtime_error(what + " rotation must be a finite, non-zero quaternion");
    }
    return KernelQuat{x / length, y / length, z / length, w / length};
}

// A turn of `degrees` about +y.
KernelQuat yaw_rotation(float degrees) {
    const float half = degrees * kDegreesToRadians * 0.5f;
    return KernelQuat{0.0f, std::sin(half), 0.0f, std::cos(half)};
}

// `{roll, pitch, yaw}` in degrees, each optional (0); unknown keys refused.
EulerDegrees euler_from_yaml(const YAML::Node& node, const std::string& what) {
    if (!node.IsMap()) throw std::runtime_error(what + " needs {roll, pitch, yaw} in degrees");
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (key != "roll" && key != "pitch" && key != "yaw") {
            throw std::runtime_error(what + " has an unknown key " + key + " (roll, pitch, yaw)");
        }
    }
    EulerDegrees e;
    if (node["roll"]) e.roll = node["roll"].as<float>();
    if (node["pitch"]) e.pitch = node["pitch"].as<float>();
    if (node["yaw"]) e.yaw = node["yaw"].as<float>();
    if (!std::isfinite(e.roll) || !std::isfinite(e.pitch) || !std::isfinite(e.yaw)) {
        throw std::runtime_error(what + " angles must be finite");
    }
    return e;
}

// One `player_barriers:` entry (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G2).
KernelPlayerBarrierBox player_barrier_from_yaml(
    const YAML::Node& barrier,
    const std::string& path,
    std::uint32_t source_kind);

float vec3_length_squared(const KernelVec3& value) {
    return value.x * value.x + value.y * value.y + value.z * value.z;
}

std::optional<KernelVec3> optional_vec3_default_from_yaml(
    const YAML::Node& node,
    const std::string& parameter_name,
    const std::string& path) {
    if (!node || !node.IsMap()) {
        return std::nullopt;
    }
    if (parameter_name != "direction" || node.size() != 3u ||
        !node["x"] || !node["y"] || !node["z"] ||
        !node["x"].IsScalar() || !node["y"].IsScalar() ||
        !node["z"].IsScalar()) {
        throw std::runtime_error(
            "action graph vec3 default is only supported for parameters.direction: " +
            path);
    }
    const KernelVec3 value = vec3_from_yaml(node);
    if (!std::isfinite(value.x) || !std::isfinite(value.y) ||
        !std::isfinite(value.z) ||
        (value.x == 0.0f && value.y == 0.0f && value.z == 0.0f)) {
        throw std::runtime_error(
            "action graph parameters.direction must be a non-zero finite vec3: " +
            path);
    }
    return value;
}

// The list form of parameters.strength: [horizontal, vertical], both read
// straight as metres per second. Restricted to `strength` the same way the
// vec3 default is restricted to `direction` -- a bare two-element list on any
// other parameter is far more likely a typo than an intent.
std::optional<std::array<float, 2>> optional_strength_pair_from_yaml(
    const YAML::Node& node,
    const std::string& parameter_name,
    const std::string& path) {
    if (!node || !node.IsSequence()) {
        return std::nullopt;
    }
    if (parameter_name != "strength" || node.size() != 2u ||
        !node[0].IsScalar() || !node[1].IsScalar()) {
        throw std::runtime_error(
            "action graph list default is only supported as parameters.strength [horizontal, vertical]: " +
            path);
    }
    const std::array<float, 2> value{
        node[0].as<float>(), node[1].as<float>()};
    // A zero horizontal is legal -- that is a pure vertical launch. Zero on
    // both axes is not: it authors an impulse that does nothing.
    if (!std::isfinite(value[0]) || !std::isfinite(value[1]) ||
        value[0] < 0.0f || (value[0] == 0.0f && value[1] == 0.0f)) {
        throw std::runtime_error(
            "action graph parameters.strength [horizontal, vertical] requires a non-negative finite horizontal and a non-zero pair: " +
            path);
    }
    return value;
}

// A binding value: a scalar as written, or a [horizontal, vertical] pair kept
// as "[h, v]" text. Only apply_impulse's strength reads the pair form; any
// other field handed one fails its own parse.
std::string binding_value_from_yaml(
    const YAML::Node& value,
    const std::string& path) {
    if (value.IsScalar()) {
        return value.as<std::string>();
    }
    if (value.IsSequence() && value.size() == 2u && value[0].IsScalar() &&
        value[1].IsScalar()) {
        return "[" + value[0].as<std::string>() + ", " +
            value[1].as<std::string>() + "]";
    }
    throw std::runtime_error(
        "trigger parameters must be scalar values or a [horizontal, vertical] pair: " +
        path);
}

// The "[h, v]" text binding_value_from_yaml keeps, checked the way a graph's
// own list default is.
std::optional<std::array<float, 2>> strength_pair_from_binding_text(
    const std::string& text,
    const std::string& context) {
    if (text.empty() || text.front() != '[') {
        return std::nullopt;
    }
    return optional_strength_pair_from_yaml(YAML::Load(text), "strength", context);
}

// Plain suffix match, deliberately not std::filesystem::path::extension(): the
// interesting suffix here is ".skeleton_manifest.json", and extension() would
// only ever see ".json".
bool has_extension(std::string_view path, std::string_view extension) {
    return path.size() >= extension.size() &&
           path.compare(
               path.size() - extension.size(),
               extension.size(),
               extension) == 0;
}

class GameplayConfigSource {
public:
    virtual ~GameplayConfigSource() = default;
    virtual YAML::Node load_yaml(const std::string& path) const = 0;
    virtual std::vector<std::uint8_t> load_bytes(
        const std::string& path) const = 0;
    // Sorted, so a directory scan feeds templates to the loader in a stable
    // order regardless of how the filesystem or the archive enumerates them.
    virtual std::vector<std::string> list_files(
        const std::string& directory,
        std::string_view extension) const = 0;
    // The same, descending into subdirectories. Sorted by full path, so the
    // order depends on where a file sits, never on how it was enumerated.
    virtual std::vector<std::string> list_files_recursive(
        const std::string& directory,
        std::string_view extension) const = 0;
    std::vector<std::string> list_yaml_files(
        const std::string& directory) const {
        return list_files(directory, ".yaml");
    }
    std::vector<std::string> list_yaml_files_recursive(
        const std::string& directory) const {
        return list_files_recursive(directory, ".yaml");
    }
    std::vector<std::string> list_json_files(
        const std::string& directory) const {
        return list_files(directory, ".json");
    }
    virtual std::string parent_path(const std::string& path) const = 0;
    virtual std::string resolve_path(
        const std::string& base_path,
        const YAML::Node& node) const = 0;
    virtual std::string default_collider_template_dir_for_weapon_dir(
        const std::string& directory) const = 0;
    virtual std::string default_projectile_template_dir_for_weapon_dir(
        const std::string& directory) const = 0;
    virtual std::uint32_t source_kind() const = 0;
};

class FilesystemGameplayConfigSource final : public GameplayConfigSource {
public:
    YAML::Node load_yaml(const std::string& path) const override {
        try {
            return YAML::LoadFile(path);
        } catch (const YAML::Exception& error) {
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_YAML,
                error.what(),
                path,
                {},
                source_kind(),
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN,
                0,
                0,
                error.mark.line >= 0 ? error.mark.line + 1 : -1,
                error.mark.column >= 0 ? error.mark.column + 1 : -1);
        }
    }

    std::vector<std::uint8_t> load_bytes(
        const std::string& path) const override {
        std::ifstream input(path, std::ios::binary);
        const std::vector<std::uint8_t> bytes{
            std::istreambuf_iterator<char>(input),
            std::istreambuf_iterator<char>()};
        if (input.bad() || bytes.empty()) {
            throw std::runtime_error("failed to read binary asset: " + path);
        }
        return bytes;
    }

    std::vector<std::string> list_files(
        const std::string& directory,
        std::string_view extension) const override {
        std::vector<std::string> files;
        if (!std::filesystem::exists(directory)) {
            return files;
        }
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(directory)) {
            if (entry.is_regular_file() &&
                has_extension(entry.path().filename().string(), extension)) {
                files.push_back(entry.path().string());
            }
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    std::vector<std::string> list_files_recursive(
        const std::string& directory,
        std::string_view extension) const override {
        std::vector<std::string> files;
        if (!std::filesystem::exists(directory)) {
            return files;
        }
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::recursive_directory_iterator(directory)) {
            if (entry.is_regular_file() &&
                has_extension(entry.path().filename().string(), extension)) {
                files.push_back(entry.path().string());
            }
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    std::string parent_path(const std::string& path) const override {
        return std::filesystem::path(path).parent_path().string();
    }

    std::string resolve_path(
        const std::string& base_path,
        const YAML::Node& node) const override {
        std::filesystem::path path = node.as<std::string>();
        if (path.is_relative()) {
            path = std::filesystem::path(base_path) / path;
        }
        return path.lexically_normal().string();
    }

    std::string default_collider_template_dir_for_weapon_dir(
        const std::string& directory) const override {
        return (std::filesystem::path(directory).parent_path() /
                "collider_templates")
            .lexically_normal()
            .string();
    }

    std::string default_projectile_template_dir_for_weapon_dir(
        const std::string& directory) const override {
        return (std::filesystem::path(directory).parent_path() /
                "projectile_templates")
            .lexically_normal()
            .string();
    }

    std::uint32_t source_kind() const override {
        return KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_FILESYSTEM;
    }
};

std::string normalize_archive_path(const std::string& path) {
    if (path.empty() || path.front() == '/' || path.find(':') != std::string::npos) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ARCHIVE_PATH,
            "invalid archive path: " + path,
            path,
            {},
            KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
    }

    std::vector<std::string> parts;
    std::string part;
    for (const char value : path) {
        const char normalized = value == '\\' ? '/' : value;
        if (normalized == '/') {
            if (!part.empty() && part != ".") {
                if (part == "..") {
                    throw DataLoadError(
                        KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ARCHIVE_PATH,
                        "invalid archive path: " + path,
                        path,
                        {},
                        KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
                }
                parts.push_back(part);
            }
            part.clear();
            continue;
        }
        part.push_back(normalized);
    }
    if (!part.empty() && part != ".") {
        if (part == "..") {
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ARCHIVE_PATH,
                "invalid archive path: " + path,
                path,
                {},
                KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
        }
        parts.push_back(part);
    }
    if (parts.empty()) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ARCHIVE_PATH,
            "invalid archive path: " + path,
            path,
            {},
            KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
    }

    std::string normalized;
    for (const std::string& component : parts) {
        if (!normalized.empty()) {
            normalized.push_back('/');
        }
        normalized += component;
    }
    return normalized;
}

std::string archive_parent_path(const std::string& path) {
    const std::string normalized = normalize_archive_path(path);
    const std::size_t separator = normalized.find_last_of('/');
    return separator == std::string::npos ? std::string{} : normalized.substr(0, separator);
}

std::string archive_join_path(
    const std::string& base_path,
    const std::string& relative_path) {
    if (base_path.empty()) {
        return normalize_archive_path(relative_path);
    }
    return normalize_archive_path(base_path + "/" + relative_path);
}

bool has_yaml_extension(const std::string& path) {
    return has_extension(path, ".yaml");
}

bool has_json_extension(const std::string& path) {
    return has_extension(path, ".json");
}

bool has_ozz_extension(const std::string& path) {
    return has_extension(path, ".ozz");
}

class MemoryZipGameplayConfigSource final : public GameplayConfigSource {
public:
    MemoryZipGameplayConfigSource(
        const std::uint8_t* bundle_bytes,
        std::uint32_t bundle_size) {
        if (bundle_bytes == nullptr || bundle_size == 0) {
            throw std::runtime_error("gameplay catalog bundle is empty");
        }

        struct ZipStreamCloser {
            void operator()(struct zip_t* zip) const {
                zip_stream_close(zip);
            }
        };

        std::unique_ptr<struct zip_t, ZipStreamCloser> archive(zip_stream_open(
            reinterpret_cast<const char*>(bundle_bytes),
            bundle_size,
            0,
            'r'));
        if (!archive) {
            throw std::runtime_error("failed to open gameplay catalog bundle");
        }

        const ssize_t total_entries = zip_entries_total(archive.get());
        if (total_entries < 0) {
            throw std::runtime_error("failed to list gameplay catalog bundle entries");
        }

        std::uint64_t total_yaml_bytes = 0;
        std::unordered_set<std::string> seen_paths;
        for (ssize_t index = 0; index < total_entries; ++index) {
            if (zip_entry_openbyindex(archive.get(), static_cast<std::size_t>(index)) != 0) {
                throw std::runtime_error("failed to open gameplay catalog bundle entry");
            }

            const char* entry_name = zip_entry_name(archive.get());
            if (entry_name == nullptr) {
                throw std::runtime_error("gameplay catalog bundle entry has no name");
            }
            const std::string path = normalize_archive_path(entry_name);
            if (!seen_paths.insert(path).second) {
                throw DataLoadError(
                    KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_ARCHIVE_ENTRY,
                    "duplicate archive entry: " + path,
                    path,
                    {},
                    KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
            }
            if (zip_entry_issymlink(archive.get())) {
                throw std::runtime_error("archive symlink entries are not supported: " + path);
            }
            if (zip_entry_isdir(archive.get())) {
                zip_entry_close(archive.get());
                continue;
            }
            const bool document_entry =
                has_yaml_extension(path) || has_json_extension(path);
            // Binary assets the catalog reads whole: skeletons, and a terrain's
            // stamps (.hf, and a stamp's collision mesh .nksm) and ground maps
            // (.nkgm).
            const bool skeleton_entry = has_ozz_extension(path) ||
                has_extension(path, ".hf") || has_extension(path, ".nksm") ||
                has_extension(path, ".nkgm") || has_extension(path, ".nkgl");
            if (!document_entry && !skeleton_entry) {
                zip_entry_close(archive.get());
                continue;
            }

            const unsigned long long entry_size = zip_entry_size(archive.get());
            const std::uint64_t entry_limit = document_entry
                ? kMaxYamlEntryBytes
                : kMaxSkeletonAssetBytes;
            if (entry_size > entry_limit) {
                throw std::runtime_error("archive entry exceeds size limit: " + path);
            }
            if (document_entry) {
                total_yaml_bytes += entry_size;
                if (total_yaml_bytes > kMaxTotalYamlBytes) {
                    throw std::runtime_error(
                        "archive YAML content exceeds total size limit");
                }
            }
            std::string data(static_cast<std::size_t>(entry_size), '\0');
            if (entry_size > 0) {
                const ssize_t read_size = zip_entry_noallocread(
                    archive.get(),
                    data.data(),
                    data.size());
                if (read_size != static_cast<ssize_t>(data.size())) {
                    throw std::runtime_error("failed to read archive entry: " + path);
                }
            }
            files_.emplace(path, std::move(data));
            zip_entry_close(archive.get());
        }
    }

    YAML::Node load_yaml(const std::string& path) const override {
        const std::string normalized = normalize_archive_path(path);
        const auto found = files_.find(normalized);
        if (found == files_.end()) {
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_MISSING_BUNDLE_ENTRY,
                "missing YAML file in bundle: " + normalized,
                normalized,
                {},
                KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
        }
        try {
            return YAML::Load(found->second);
        } catch (const YAML::Exception& error) {
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_YAML,
                error.what(),
                normalized,
                {},
                source_kind(),
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN,
                0,
                0,
                error.mark.line >= 0 ? error.mark.line + 1 : -1,
                error.mark.column >= 0 ? error.mark.column + 1 : -1);
        }
    }

    std::vector<std::uint8_t> load_bytes(
        const std::string& path) const override {
        const std::string normalized = normalize_archive_path(path);
        const auto found = files_.find(normalized);
        if (found == files_.end()) {
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_MISSING_BUNDLE_ENTRY,
                "missing binary asset in bundle: " + normalized,
                normalized,
                {},
                KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
        }
        return std::vector<std::uint8_t>(
            found->second.begin(),
            found->second.end());
    }

    std::vector<std::string> list_files(
        const std::string& directory,
        std::string_view extension) const override {
        const std::string normalized_directory = normalize_archive_path(directory);
        const std::string prefix = normalized_directory + "/";
        std::vector<std::string> files;
        for (const auto& entry : files_) {
            const std::string& path = entry.first;
            if (!has_extension(path, extension) ||
                path.rfind(prefix, 0) != 0) {
                continue;
            }
            const std::string rest = path.substr(prefix.size());
            if (rest.find('/') == std::string::npos) {
                files.push_back(path);
            }
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    std::vector<std::string> list_files_recursive(
        const std::string& directory,
        std::string_view extension) const override {
        const std::string prefix = normalize_archive_path(directory) + "/";
        std::vector<std::string> files;
        for (const auto& entry : files_) {
            const std::string& path = entry.first;
            if (has_extension(path, extension) && path.rfind(prefix, 0) == 0) {
                files.push_back(path);
            }
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    std::string parent_path(const std::string& path) const override {
        return archive_parent_path(path);
    }

    std::string resolve_path(
        const std::string& base_path,
        const YAML::Node& node) const override {
        return archive_join_path(base_path, node.as<std::string>());
    }

    std::string default_collider_template_dir_for_weapon_dir(
        const std::string& directory) const override {
        return archive_join_path(
            archive_parent_path(directory),
            "collider_templates");
    }

    std::string default_projectile_template_dir_for_weapon_dir(
        const std::string& directory) const override {
        return archive_join_path(
            archive_parent_path(directory),
            "projectile_templates");
    }

    std::uint32_t source_kind() const override {
        return KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE;
    }

private:
    std::unordered_map<std::string, std::string> files_;
};

std::int32_t yaml_line(const YAML::Node& node) {
    return node.Mark().line >= 0 ? node.Mark().line + 1 : -1;
}

std::int32_t yaml_column(const YAML::Node& node) {
    return node.Mark().column >= 0 ? node.Mark().column + 1 : -1;
}

bool key_allowed(const std::string& key, std::initializer_list<const char*> keys) {
    for (const char* allowed : keys) {
        if (key == allowed) {
            return true;
        }
    }
    return false;
}

void reject_unknown_keys(
    const YAML::Node& node,
    std::initializer_list<const char*> keys,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_kind,
    std::uint32_t template_id) {
    if (!node || !node.IsMap()) {
        return;
    }
    for (const auto& entry : node) {
        if (!entry.first.IsScalar()) {
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_FIELD_TYPE,
                "YAML field key must be a scalar",
                path,
                {},
                source_kind,
                template_kind,
                template_id,
                0,
                yaml_line(entry.first),
                yaml_column(entry.first));
        }
        const std::string key = entry.first.as<std::string>();
        if (!key_allowed(key, keys)) {
            // A key that was renamed says what it is called now, rather
            // than leaving the author to guess from "unknown field".
            const std::string renamed =
                key == "impulse_resistance" && key_allowed("force_resistance", keys)
                ? " (renamed force_resistance: apply_impulse, apply_pull and "
                  "apply_status all weigh their strength against it)"
                : "";
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_UNKNOWN_FIELD,
                "unknown field: " + key + renamed,
                path,
                key,
                source_kind,
                template_kind,
                template_id,
                0,
                yaml_line(entry.first),
                yaml_column(entry.first));
        }
    }
}

bool valid_action_template_definition(
    const KernelActionTemplateDefinition& definition) {
    constexpr std::uint8_t kKnownFlags =
        KernelActionTemplateFlag_CancelOnRelease |
        KernelActionTemplateFlag_CancelOnDeath |
        KernelActionTemplateFlag_CancelOnWeaponChange |
        KernelActionTemplateFlag_CancelBeforeFirstCommit;
    if (definition.struct_size < sizeof(KernelActionTemplateDefinition) ||
        definition.action_template_id == 0u ||
        definition.trigger_mode > KernelActionTriggerMode_Charge ||
        (definition.flags & ~kKnownFlags) != 0u ||
        (definition.max_commit_count != 1u &&
         definition.commit_interval_ticks == 0u)) {
        return false;
    }
    if (definition.trigger_mode == KernelActionTriggerMode_Press) {
        return definition.max_commit_count >= 1u &&
               definition.hold_input_timeout_ticks == 0u;
    }
    if (definition.trigger_mode == KernelActionTriggerMode_Charge) {
        // commit_offset_ticks is the charge time: a charge of nothing would
        // be a press that fires on release.
        return definition.max_commit_count == 1u &&
               definition.commit_offset_ticks > 0u &&
               definition.hold_input_timeout_ticks > 0u;
    }
    return definition.hold_input_timeout_ticks > 0u;
}

std::uint8_t action_flag_from_name(const std::string& name) {
    if (name == "cancel_on_release") {
        return KernelActionTemplateFlag_CancelOnRelease;
    }
    if (name == "cancel_on_death") {
        return KernelActionTemplateFlag_CancelOnDeath;
    }
    if (name == "cancel_on_weapon_change") {
        return KernelActionTemplateFlag_CancelOnWeaponChange;
    }
    if (name == "cancel_before_first_commit") {
        return KernelActionTemplateFlag_CancelBeforeFirstCommit;
    }
    throw std::runtime_error("unknown action flag: " + name);
}

ActionTemplateConfig action_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    reject_unknown_keys(
        node,
        {
            "id",
            "name",
            "trigger_mode",
            "flags",
            "ammo_cost_per_commit",
            "commit_offset_ticks",
            "commit_interval_ticks",
            "max_commit_count",
            "recovery_ticks",
            "hold_input_timeout_ticks",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION);
    ActionTemplateConfig action;
    action.name = node["name"].as<std::string>();
    action.source_path = path;
    action.source_kind = source_kind;
    action.commit_interval_line = yaml_line(node["commit_interval_ticks"]);
    action.commit_interval_column = yaml_column(node["commit_interval_ticks"]);
    KernelActionTemplateDefinition& definition = action.definition;
    definition.struct_size = sizeof(definition);
    definition.action_template_id = node["id"].as<std::uint32_t>();
    const std::string trigger_mode = node["trigger_mode"].as<std::string>();
    if (trigger_mode == "press") {
        definition.trigger_mode = KernelActionTriggerMode_Press;
    } else if (trigger_mode == "hold") {
        definition.trigger_mode = KernelActionTriggerMode_Hold;
    } else if (trigger_mode == "charge") {
        definition.trigger_mode = KernelActionTriggerMode_Charge;
    } else {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ENUM_VALUE,
            "unknown action trigger_mode: " + trigger_mode,
            path,
            "trigger_mode",
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION,
            definition.action_template_id);
    }
    const YAML::Node flags = node["flags"];
    if (!flags || !flags.IsSequence()) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_FIELD_TYPE,
            "action flags must be a sequence",
            path,
            "flags",
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION,
            definition.action_template_id);
    }
    for (const YAML::Node& flag : flags) {
        definition.flags |= action_flag_from_name(flag.as<std::string>());
    }
    definition.ammo_cost_per_commit =
        node["ammo_cost_per_commit"].as<std::uint16_t>();
    definition.commit_offset_ticks =
        node["commit_offset_ticks"].as<std::uint32_t>();
    definition.commit_interval_ticks =
        node["commit_interval_ticks"].as<std::uint32_t>();
    definition.max_commit_count =
        node["max_commit_count"].as<std::uint32_t>();
    definition.recovery_ticks = node["recovery_ticks"].as<std::uint32_t>();
    definition.hold_input_timeout_ticks =
        node["hold_input_timeout_ticks"].as<std::uint32_t>();
    const auto reject_numeric = [&](const char* field, const char* diagnostic) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_NUMERIC_RANGE,
            diagnostic,
            path,
            field,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION,
            definition.action_template_id,
            0,
            yaml_line(node[field]),
            yaml_column(node[field]));
    };
    if (definition.action_template_id == 0u) {
        reject_numeric("id", "action template id must be greater than 0");
    }
    if (definition.trigger_mode == KernelActionTriggerMode_Press &&
        definition.max_commit_count == 0u) {
        reject_numeric(
            "max_commit_count",
            "Press action max_commit_count must be at least 1");
    }
    if (definition.trigger_mode == KernelActionTriggerMode_Press &&
        definition.hold_input_timeout_ticks != 0u) {
        reject_numeric(
            "hold_input_timeout_ticks",
            "Press action hold_input_timeout_ticks must be 0");
    }
    if (definition.trigger_mode == KernelActionTriggerMode_Hold &&
        definition.hold_input_timeout_ticks == 0u) {
        reject_numeric(
            "hold_input_timeout_ticks",
            "Hold action hold_input_timeout_ticks must be greater than 0");
    }
    if ((definition.max_commit_count == 0u ||
         definition.max_commit_count > 1u) &&
        definition.commit_interval_ticks == 0u) {
        reject_numeric(
            "commit_interval_ticks",
            "multi-commit action commit_interval_ticks must be greater than 0");
    }
    if (action.name.empty() || !valid_action_template_definition(definition)) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_NUMERIC_RANGE,
            "action template must satisfy the Kernel action contract",
            path,
            {},
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION,
            definition.action_template_id);
    }
    return action;
}

std::vector<ActionTemplateConfig> load_action_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory) {
    std::vector<ActionTemplateConfig> actions;
    for (const std::string& file : source.list_yaml_files(directory)) {
        ActionTemplateConfig action = action_template_from_yaml(
            source.load_yaml(file), file, source.source_kind());
        for (const ActionTemplateConfig& existing : actions) {
            if (existing.definition.action_template_id ==
                action.definition.action_template_id) {
                throw DataLoadError(
                    KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_TEMPLATE_ID,
                    "duplicate action template id",
                    file,
                    "id",
                    source.source_kind(),
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION,
                    action.definition.action_template_id);
            }
            if (existing.name == action.name) {
                throw DataLoadError(
                    KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_TEMPLATE_NAME,
                    "duplicate action template name: " + action.name,
                    file,
                    "name",
                    source.source_kind(),
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION,
                    action.definition.action_template_id);
            }
        }
        actions.push_back(std::move(action));
    }
    std::sort(
        actions.begin(),
        actions.end(),
        [](const ActionTemplateConfig& lhs, const ActionTemplateConfig& rhs) {
            return lhs.definition.action_template_id <
                   rhs.definition.action_template_id;
        });
    return actions;
}

std::string parameter_reference_from_yaml(
    const YAML::Node& node,
    const std::string& field) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error(
            "action graph " + field + " must be a params.* reference");
    }
    const std::string value = node.as<std::string>();
    constexpr std::string_view kPrefix = "params.";
    if (!value.starts_with(kPrefix) || value.size() == kPrefix.size()) {
        throw std::runtime_error(
            "action graph " + field + " must be a params.* reference");
    }
    return value.substr(kPrefix.size());
}

// For an action field that takes a literal or params.<name>: the parameter's
// name when it is a reference, empty when it is a literal for the caller to
// read as before.
// An action's possibility: a whole percent from 1 to 100. A fraction such
// as 0.3 is refused rather than read as 30, and 0 is refused because an
// action that never runs should be deleted.
std::uint8_t possibility_percent_from_text(const std::string& text, const std::string& where) {
    std::size_t parsed = 0;
    unsigned long value = 0;
    try {
        value = std::stoul(text, &parsed);
    } catch (const std::exception&) {
        parsed = 0;
    }
    if (text.empty() || parsed != text.size() || text.front() == '-' ||
        text.front() == '+' || value < 1u || value > 100u) {
        throw std::runtime_error(
            "possibility must be a whole percent from 1 to 100: " + where);
    }
    return static_cast<std::uint8_t>(value);
}

std::string optional_parameter_reference(const YAML::Node& node) {
    if (!node || !node.IsScalar()) {
        return {};
    }
    const std::string value = node.as<std::string>();
    constexpr std::string_view kPrefix = "params.";
    if (!value.starts_with(kPrefix) || value.size() == kPrefix.size()) {
        return {};
    }
    return value.substr(kPrefix.size());
}

void require_repeat_line_spacing(float spacing, const std::string& where) {
    if (!std::isfinite(spacing) || spacing <= 0.0f) {
        throw std::runtime_error(
            "spawn_projectile repeat line_spacing must be finite and positive: " +
            where);
    }
}

// `lifetime_ticks` and `repeat:` on a spawn_projectile graph action.
void read_spawn_repeat(
    const YAML::Node& action,
    ActionGraphActionConfig* compiled_action,
    const std::string& path,
    std::uint32_t source_kind) {
    // Each number may be params.<name> instead, checked when a binding
    // supplies it (compile_spawn_repeat).
    compiled_action->spawn_lifetime_ticks_parameter =
        optional_parameter_reference(action["lifetime_ticks"]);
    if (action["lifetime_ticks"] &&
        compiled_action->spawn_lifetime_ticks_parameter.empty()) {
        compiled_action->spawn_lifetime_ticks =
            action["lifetime_ticks"].as<std::uint32_t>();
        if (compiled_action->spawn_lifetime_ticks == 0u) {
            throw std::runtime_error(
                "spawn_projectile lifetime_ticks must be at least 1: " + path);
        }
    }
    const YAML::Node repeat = action["repeat"];
    if (!repeat) {
        return;
    }
    reject_unknown_keys(
        repeat,
        {"count", "scatter_radius", "scatter_shape", "line_spacing", "lifetime_spread_ticks",
         "stagger_lifetime_ticks"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN);
    // lifetime_spread_ticks: the window the spawns' expiries are spread over.
    // stagger_lifetime_ticks is its old name, still read so a catalog written
    // before the rename loads; "stagger" also names the hit reaction, which
    // is why it was renamed (docs/PLAYER_WEAPON_REVAMP_PLAN.md I5). The ABI
    // field keeps the old name.
    if (repeat["lifetime_spread_ticks"] && repeat["stagger_lifetime_ticks"]) {
        throw std::runtime_error(
            "spawn_projectile repeat names lifetime_spread_ticks and its old name "
            "stagger_lifetime_ticks; keep lifetime_spread_ticks: " + path);
    }
    const YAML::Node lifetime_spread = repeat["lifetime_spread_ticks"]
        ? repeat["lifetime_spread_ticks"]
        : repeat["stagger_lifetime_ticks"];
    // scatter_radius spreads the spawns over a disc; line_spacing sets them out
    // in a line ahead (KERNEL_ACTION_REPEAT_LAYOUT_LINE).
    if (repeat["scatter_radius"] && repeat["line_spacing"]) {
        throw std::runtime_error(
            "spawn_projectile repeat takes scatter_radius or line_spacing, not "
            "both: " + path);
    }
    compiled_action->repeat_line = static_cast<bool>(repeat["line_spacing"]);
    // scatter_shape: disc, the default, or cylinder, which reaches as high above
    // the position as it does out from it.
    if (repeat["scatter_shape"]) {
        const std::string shape = repeat["scatter_shape"].as<std::string>();
        if (!repeat["scatter_radius"] || (shape != "disc" && shape != "cylinder")) {
            throw std::runtime_error(
                "spawn_projectile repeat scatter_shape must be disc or cylinder, "
                "with a scatter_radius: " + path);
        }
        compiled_action->repeat_cylinder = shape == "cylinder";
    }
    // One number is an exact count; a pair is a range picked per event.
    const YAML::Node count = repeat["count"];
    if (!count) {
        throw std::runtime_error("spawn_projectile repeat needs count: " + path);
    }
    compiled_action->repeat_count_parameter = optional_parameter_reference(count);
    compiled_action->repeat_scatter_radius_parameter =
        optional_parameter_reference(
            repeat[compiled_action->repeat_line ? "line_spacing" : "scatter_radius"]);
    compiled_action->repeat_stagger_lifetime_ticks_parameter =
        optional_parameter_reference(lifetime_spread);
    if (!compiled_action->repeat_count_parameter.empty()) {
        // Bound: checked per binding.
    } else if (count.IsSequence()) {
        if (count.size() != 2u) {
            throw std::runtime_error(
                "spawn_projectile repeat count must be one number or "
                "[min, max]: " + path);
        }
        compiled_action->repeat_count_min = count[0].as<std::uint32_t>();
        compiled_action->repeat_count_max = count[1].as<std::uint32_t>();
    } else {
        compiled_action->repeat_count_min = count.as<std::uint32_t>();
        compiled_action->repeat_count_max = compiled_action->repeat_count_min;
    }
    if (compiled_action->repeat_count_parameter.empty() &&
        (compiled_action->repeat_count_min < 1u ||
         compiled_action->repeat_count_min > compiled_action->repeat_count_max ||
         compiled_action->repeat_count_max > KERNEL_MAX_ACTION_REPEAT)) {
        throw std::runtime_error(
            "spawn_projectile repeat count must satisfy 1 <= min <= max <= " +
            std::to_string(KERNEL_MAX_ACTION_REPEAT) + ": " + path);
    }
    if (repeat["scatter_radius"] &&
        compiled_action->repeat_scatter_radius_parameter.empty()) {
        compiled_action->repeat_scatter_radius =
            repeat["scatter_radius"].as<float>();
        if (!std::isfinite(compiled_action->repeat_scatter_radius) ||
            compiled_action->repeat_scatter_radius < 0.0f ||
            (compiled_action->repeat_cylinder &&
             compiled_action->repeat_scatter_radius == 0.0f)) {
            throw std::runtime_error(
                "spawn_projectile repeat scatter_radius must be finite and "
                "non-negative, and positive for a cylinder: " + path);
        }
    }
    if (compiled_action->repeat_line &&
        compiled_action->repeat_scatter_radius_parameter.empty()) {
        compiled_action->repeat_scatter_radius =
            repeat["line_spacing"].as<float>();
        require_repeat_line_spacing(compiled_action->repeat_scatter_radius, path);
    }
    if (lifetime_spread &&
        compiled_action->repeat_stagger_lifetime_ticks_parameter.empty()) {
        compiled_action->repeat_stagger_lifetime_ticks =
            lifetime_spread.as<std::uint32_t>();
    }
}

ActionGraphTemplateConfig action_graph_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    reject_unknown_keys(
        node,
        {"id", "parameters", "actions"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN);
    ActionGraphTemplateConfig graph;
    graph.id = node["id"].as<std::string>();
    const YAML::Node parameters = node["parameters"];
    if (graph.id.empty() || !parameters || !parameters.IsMap()) {
        throw std::runtime_error(
            "action graph requires id and parameters map: " + path);
    }
    for (const auto& entry : parameters) {
        const std::string name = entry.first.as<std::string>();
        if (name.empty() ||
            std::any_of(
                graph.parameters.begin(),
                graph.parameters.end(),
                [&](const ActionGraphParameterConfig& parameter) {
                    return parameter.name == name;
                })) {
            throw std::runtime_error(
                "action graph parameter name must be unique: " + path);
        }
        const bool has_default = !entry.second.IsNull();
        const std::optional<KernelVec3> default_vec3 =
            optional_vec3_default_from_yaml(entry.second, name, path);
        const std::optional<std::array<float, 2>> default_strength_pair =
            optional_strength_pair_from_yaml(entry.second, name, path);
        graph.parameters.push_back(ActionGraphParameterConfig{
            name,
            has_default,
            has_default
                ? (entry.second.IsScalar()
                       ? entry.second.as<std::string>()
                       : std::string{})
                : std::string{},
            default_vec3,
            default_strength_pair,
        });
    }
    const YAML::Node actions = node["actions"];
    if (!actions || !actions.IsSequence() ||
        actions.size() > KERNEL_MAX_ACTION_GRAPH_ACTIONS) {
        throw std::runtime_error(
            "action graph requires between zero and " +
            std::to_string(KERNEL_MAX_ACTION_GRAPH_ACTIONS) +
            " actions: " + path);
    }
    for (std::size_t action_index = 0; action_index < actions.size();
         ++action_index) {
        const YAML::Node action = actions[action_index];
        // Who an effect is tested against is its owner's (a projectile's
        // collision_mask); who it then moves is its strength against the
        // target's force_resistance. A graph has no say in either.
        if (action["collision_mask"]) {
            throw std::runtime_error(
                "action graph actions have no collision_mask: the owner's "
                "collision_mask picks who is tested, and force_resistance who "
                "is moved: " + path);
        }
        reject_unknown_keys(
            action,
            {
                "type",
                "projectile_template",
                "entity_template",
                "position",
                "direction",
                "owner",
                "target",
                "amount",
                "strength",
                "status",
                "operation",
                "value",
                "lockout_ticks",
                "cancel_fall",
                "stagger",
                "item_template",
                "quantity",
                "when",
                "possibility",
                "lifetime_ticks",
                "repeat",
                "anchor",
                "distance",
                "airtime_ticks",
                "max_speed",
                "ui_id",
                "placement",
                "count",
                "percent",
                "rise_speed",
                "drift_speed",
                "height_meters",
                "vertical_speed_meters_per_second",
                "collider",
                "mode",
                "origin_lift",
                "run_distance_meters",
                "slide_distance_meters",
                "grace_ticks",
                "recover_ticks",
                "fall_ticks",
                "slide_ticks",
                "immune_ticks",
                "multiplier",
                "health_floor_percent",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN);
        if (!action["type"]) {
            throw std::runtime_error(
                "action graph action requires type: " + path);
        }
        ActionGraphActionConfig compiled_action;
        compiled_action.action_type = action["type"].as<std::string>();
        // Authored on the action rather than the target, like lockout_ticks:
        // a slam and a jab want different stagger against the same actor.
        if (action["stagger"]) {
            if (compiled_action.action_type != "apply_damage") {
                throw std::runtime_error(
                    "stagger is only supported on apply_damage: " + path);
            }
            compiled_action.stagger = action["stagger"].as<float>();
            if (!damage_stagger_is_authorable(1u, *compiled_action.stagger)) {
                throw std::runtime_error(
                    "apply_damage stagger must be finite and non-negative: " +
                    path);
            }
        }
        if (action["distance"] && compiled_action.action_type == "teleport") {
            // teleport's own distance, read below.
        } else if ((action["anchor"] || action["distance"] ||
             action["airtime_ticks"] || action["max_speed"]) &&
            compiled_action.action_type != "apply_pull") {
            throw std::runtime_error(
                "anchor, distance, airtime_ticks and max_speed are only "
                "supported on apply_pull: " + path);
        }
        if (action["cancel_fall"] && compiled_action.action_type != "apply_impulse") {
            throw std::runtime_error(
                "cancel_fall is only supported on apply_impulse: " + path);
        }
        if (action["placement"] && compiled_action.action_type != "spawn_entity") {
            throw std::runtime_error(
                "placement is only supported on spawn_entity: " + path);
        }
        if ((action["rise_speed"] || action["drift_speed"]) &&
            compiled_action.action_type != "apply_suspend_movement") {
            throw std::runtime_error(
                "rise_speed and drift_speed are only supported on "
                "apply_suspend_movement: " + path);
        }
        if ((action["height_meters"] ||
             action["vertical_speed_meters_per_second"]) &&
            compiled_action.action_type != "apply_hover_movement") {
            throw std::runtime_error(
                "height_meters and vertical_speed_meters_per_second are only "
                "supported on apply_hover_movement: " + path);
        }
        if ((action["run_distance_meters"] || action["slide_distance_meters"] ||
             action["grace_ticks"] || action["recover_ticks"] ||
             action["fall_ticks"] || action["slide_ticks"] ||
             action["immune_ticks"]) &&
            compiled_action.action_type != "apply_slip") {
            throw std::runtime_error(
                "run_distance_meters, slide_distance_meters, grace_ticks, "
                "recover_ticks, fall_ticks, slide_ticks and immune_ticks are "
                "only supported on apply_slip: " + path);
        }
        if ((action["multiplier"] || action["health_floor_percent"]) &&
            compiled_action.action_type != "apply_damage_taken") {
            throw std::runtime_error(
                "multiplier and health_floor_percent are only supported on "
                "apply_damage_taken: " + path);
        }
        if (action["ui_id"] && compiled_action.action_type != "open_ui") {
            throw std::runtime_error(
                "ui_id is only supported on open_ui: " + path);
        }
        if ((action["lifetime_ticks"] &&
             compiled_action.action_type != "spawn_projectile" &&
             compiled_action.action_type != "spawn_entity") ||
            (action["repeat"] &&
             compiled_action.action_type != "spawn_projectile" &&
             compiled_action.action_type != "lock_strike")) {
            throw std::runtime_error(
                "repeat is only supported on spawn_projectile and lock_strike, "
                "lifetime_ticks only on spawn_projectile and spawn_entity: " + path);
        }
        if (action["when"]) {
            const std::string condition = action["when"].as<std::string>();
            if (condition != "event.has_target") {
                throw std::runtime_error(
                    "unsupported action condition: " + condition);
            }
            compiled_action.condition_type =
                KernelActionConditionType_EventHasTarget;
        }
        // possibility (ABI 110): a whole percent, 1 to 100, or params.<name>.
        // Not on a spawn or a lock strike: a client reproducing a derived
        // chain runs those without rolling.
        if (const YAML::Node possibility = action["possibility"]) {
            if (compiled_action.action_type == "spawn_projectile" ||
                compiled_action.action_type == "lock_strike") {
                throw std::runtime_error(
                    "possibility is not supported on " +
                    compiled_action.action_type + ": " + path);
            }
            compiled_action.possibility_parameter =
                optional_parameter_reference(possibility);
            if (compiled_action.possibility_parameter.empty()) {
                compiled_action.possibility_percent =
                    possibility_percent_from_text(
                        possibility.IsScalar() ? possibility.as<std::string>() : "",
                        path);
            }
        }
        std::vector<const std::string*> action_parameters;
        if (compiled_action.action_type == "spawn_projectile") {
            if (action["entity_template"] || action["owner"] ||
                action["target"] || action["amount"] ||
                action["item_template"] || action["quantity"]) {
                throw std::runtime_error(
                    "spawn_projectile action has unsupported fields: " + path);
            }
            compiled_action.projectile_template_parameter =
                parameter_reference_from_yaml(
                    action["projectile_template"], "projectile_template");
            read_spawn_repeat(action, &compiled_action, path, source_kind);
            compiled_action.position_parameter =
                parameter_reference_from_yaml(action["position"], "position");
            compiled_action.direction_parameter =
                parameter_reference_from_yaml(action["direction"], "direction");
            action_parameters = {
                &compiled_action.projectile_template_parameter,
                &compiled_action.position_parameter,
                &compiled_action.direction_parameter,
            };
        } else if (compiled_action.action_type == "lock_strike") {
            for (const auto& field : action) {
                const std::string key = field.first.as<std::string>();
                if (key != "type" && key != "when" && key != "collider" &&
                    key != "projectile_template" && key != "mode" &&
                    key != "position" && key != "direction" &&
                    key != "origin_lift" && key != "repeat" && key != "target") {
                    throw std::runtime_error(
                        "lock_strike takes collider, projectile_template, mode, "
                        "position, direction, origin_lift, repeat and target: " + path);
                }
            }
            if (const YAML::Node repeat = action["repeat"]) {
                reject_unknown_keys(
                    repeat,
                    {"interval_ticks", "count"},
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN);
                if (!repeat["interval_ticks"] || !repeat["count"]) {
                    throw std::runtime_error(
                        "lock_strike repeat needs interval_ticks and count: " +
                        path);
                }
                compiled_action.lock_repeat_count_parameter =
                    optional_parameter_reference(repeat["count"]);
                compiled_action.lock_repeat_interval_ticks_parameter =
                    optional_parameter_reference(repeat["interval_ticks"]);
                if (compiled_action.lock_repeat_count_parameter.empty() &&
                    repeat["count"].IsSequence()) {
                    // [min, max] (ABI 110): the count is picked per run.
                    if (repeat["count"].size() != 2u) {
                        throw std::runtime_error(
                            "lock_strike repeat count range is [min, max]: " + path);
                    }
                    const std::uint32_t low = repeat["count"][0].as<std::uint32_t>();
                    const std::uint32_t high = repeat["count"][1].as<std::uint32_t>();
                    if (low < 1u || low > high || high > KERNEL_MAX_LOCK_STRIKE_REPEAT) {
                        throw std::runtime_error(
                            "lock_strike repeat count range must satisfy 1 <= min <= max <= " +
                            std::to_string(KERNEL_MAX_LOCK_STRIKE_REPEAT) + ": " + path);
                    }
                    compiled_action.lock_repeat_count_min = static_cast<std::uint8_t>(low);
                    compiled_action.lock_repeat_count_max = static_cast<std::uint8_t>(high);
                } else if (compiled_action.lock_repeat_count_parameter.empty()) {
                    compiled_action.lock_repeat_count =
                        repeat["count"].as<std::uint32_t>();
                }
                if (compiled_action.lock_repeat_interval_ticks_parameter.empty()) {
                    compiled_action.lock_repeat_interval_ticks =
                        repeat["interval_ticks"].as<std::uint32_t>();
                }
            }
            if (!action["mode"]) {
                throw std::runtime_error("lock_strike requires mode: " + path);
            }
            compiled_action.collider_parameter =
                parameter_reference_from_yaml(action["collider"], "collider");
            compiled_action.projectile_template_parameter =
                parameter_reference_from_yaml(
                    action["projectile_template"], "projectile_template");
            compiled_action.position_parameter =
                parameter_reference_from_yaml(action["position"], "position");
            if (action["direction"]) {
                compiled_action.direction_parameter =
                    parameter_reference_from_yaml(
                        action["direction"], "direction");
            }
            compiled_action.lock_mode_parameter =
                optional_parameter_reference(action["mode"]);
            if (compiled_action.lock_mode_parameter.empty()) {
                compiled_action.lock_mode = action["mode"].as<std::string>();
                if (compiled_action.lock_mode != "instant" &&
                    compiled_action.lock_mode != "missile") {
                    throw std::runtime_error(
                        "lock_strike mode must be instant or missile: " + path);
                }
            }
            compiled_action.lock_origin_lift_parameter =
                optional_parameter_reference(action["origin_lift"]);
            if (action["origin_lift"] &&
                compiled_action.lock_origin_lift_parameter.empty()) {
                compiled_action.lock_origin_lift =
                    action["origin_lift"].as<float>();
                if (!std::isfinite(compiled_action.lock_origin_lift) ||
                    compiled_action.lock_origin_lift < 0.0f ||
                    compiled_action.lock_origin_lift > KERNEL_MAX_LOCK_ORIGIN_LIFT) {
                    throw std::runtime_error(
                        "lock_strike origin_lift must be 0 to 5 m: " + path);
                }
            }
            if (action["target"]) {
                compiled_action.lock_target_parameter =
                    parameter_reference_from_yaml(action["target"], "target");
            }
            action_parameters = {
                &compiled_action.collider_parameter,
                &compiled_action.projectile_template_parameter,
                &compiled_action.position_parameter,
            };
            if (!compiled_action.direction_parameter.empty()) {
                action_parameters.push_back(&compiled_action.direction_parameter);
            }
            if (!compiled_action.lock_target_parameter.empty()) {
                action_parameters.push_back(&compiled_action.lock_target_parameter);
            }
        } else if (compiled_action.action_type == "spawn_entity") {
            if (action["projectile_template"] || action["target"] ||
                action["amount"]) {
                throw std::runtime_error(
                    "spawn_entity action has unsupported fields: " + path);
            }
            compiled_action.entity_template_parameter =
                parameter_reference_from_yaml(
                    action["entity_template"], "entity_template");
            compiled_action.position_parameter =
                parameter_reference_from_yaml(action["position"], "position");
            if (action["direction"]) {
                compiled_action.direction_parameter =
                    parameter_reference_from_yaml(
                        action["direction"], "direction");
            }
            compiled_action.owner_parameter =
                parameter_reference_from_yaml(action["owner"], "owner");
            // How long what it spawns lasts, literal or params.<name>; zero
            // keeps the spawned template's own lifetime, if any
            // (docs/SUMMON_FOLLOW_PLAN.md E3) -- so a shared spawn graph can
            // default it to zero and only a summon need say otherwise.
            compiled_action.spawn_lifetime_ticks_parameter =
                optional_parameter_reference(action["lifetime_ticks"]);
            if (action["lifetime_ticks"] &&
                compiled_action.spawn_lifetime_ticks_parameter.empty()) {
                compiled_action.spawn_lifetime_ticks =
                    action["lifetime_ticks"].as<std::uint32_t>();
            }
            compiled_action.spawn_placement_parameter =
                optional_parameter_reference(action["placement"]);
            if (action["placement"] &&
                compiled_action.spawn_placement_parameter.empty()) {
                const std::string placement = action["placement"].as<std::string>();
                if (placement == "exact") {
                    compiled_action.spawn_placement = KERNEL_SPAWN_PLACEMENT_EXACT;
                } else if (placement == "clear") {
                    compiled_action.spawn_placement = KERNEL_SPAWN_PLACEMENT_CLEAR;
                } else {
                    throw std::runtime_error(
                        "spawn_entity placement must be exact or clear: " + path);
                }
            }
            if (action["item_template"] || action["quantity"]) {
                if (!action["item_template"] || !action["quantity"]) {
                    throw std::runtime_error(
                        "spawn_entity item_template and quantity must be authored together: " +
                        path);
                }
                compiled_action.item_template_ref =
                    action["item_template"].as<std::string>();
                compiled_action.quantity = action["quantity"].as<std::uint32_t>();
                if (compiled_action.item_template_ref.empty() ||
                    compiled_action.quantity == 0u) {
                    throw std::runtime_error(
                        "spawn_entity item quantity must be positive: " + path);
                }
            }
            action_parameters = {
                &compiled_action.entity_template_parameter,
                &compiled_action.position_parameter,
                &compiled_action.owner_parameter,
            };
            if (!compiled_action.direction_parameter.empty()) {
                action_parameters.push_back(
                    &compiled_action.direction_parameter);
            }
        } else if (compiled_action.action_type == "apply_damage" ||
                   compiled_action.action_type == "apply_health_change") {
            if (action["projectile_template"] || action["position"] ||
                action["direction"] || action["entity_template"] ||
                action["owner"] || action["item_template"] ||
                action["quantity"] || action["strength"] ||
                action["lockout_ticks"]) {
                throw std::runtime_error(
                    compiled_action.action_type +
                    " action has unsupported fields: " + path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            compiled_action.amount_parameter =
                parameter_reference_from_yaml(action["amount"], "amount");
            action_parameters = {
                &compiled_action.target_parameter,
                &compiled_action.amount_parameter,
            };
        } else if (compiled_action.action_type == "apply_impulse") {
            if (action["projectile_template"] || action["position"] ||
                action["owner"] || action["amount"] ||
                action["entity_template"] || action["item_template"] ||
                action["quantity"] || !action["direction"]) {
                throw std::runtime_error(
                    "apply_impulse requires target, strength, and direction only: " +
                    path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            compiled_action.strength_parameter =
                parameter_reference_from_yaml(action["strength"], "strength");
            compiled_action.direction_parameter =
                parameter_reference_from_yaml(action["direction"], "direction");
            // Authored on the action, not the target: a rocket and a shove
            // want different hold times against the same actor. A
            // params.<name> leaves the number to each binding.
            compiled_action.lockout_ticks_parameter =
                optional_parameter_reference(action["lockout_ticks"]);
            if (action["lockout_ticks"] &&
                compiled_action.lockout_ticks_parameter.empty()) {
                compiled_action.lockout_ticks =
                    action["lockout_ticks"].as<std::uint32_t>();
                if (compiled_action.lockout_ticks >
                    KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) {
                    throw std::runtime_error(
                        "apply_impulse lockout_ticks must not exceed " +
                        std::to_string(KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) +
                        ": " + path);
                }
            }
            // The same two ways: a jump cancels a fall, a blast does not.
            compiled_action.cancel_fall_parameter =
                optional_parameter_reference(action["cancel_fall"]);
            if (action["cancel_fall"] &&
                compiled_action.cancel_fall_parameter.empty()) {
                compiled_action.cancel_fall = action["cancel_fall"].as<bool>();
            }
            action_parameters = {
                &compiled_action.target_parameter,
                &compiled_action.strength_parameter,
                &compiled_action.direction_parameter,
            };
        } else if (compiled_action.action_type == "teleport") {
            // Who moves, along which heading, and how far at most (ABI 113).
            for (const auto& field : action) {
                const std::string key = field.first.as<std::string>();
                if (key != "type" && key != "target" && key != "direction" &&
                    key != "distance" && key != "when" && key != "possibility") {
                    throw std::runtime_error(
                        "teleport takes only target, direction and distance: " + path);
                }
            }
            if (!action["target"] || !action["direction"] || !action["distance"]) {
                throw std::runtime_error(
                    "teleport requires target, direction and distance: " + path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            compiled_action.direction_parameter =
                parameter_reference_from_yaml(action["direction"], "direction");
            compiled_action.pull_distance_parameter =
                optional_parameter_reference(action["distance"]);
            if (compiled_action.pull_distance_parameter.empty()) {
                compiled_action.pull_distance = action["distance"].as<float>();
                if (!teleport_is_authorable(compiled_action.pull_distance)) {
                    throw std::runtime_error(
                        "teleport distance must be in (0, " +
                        std::to_string(KERNEL_MAX_TELEPORT_DISTANCE) + "]: " + path);
                }
            }
            action_parameters = {
                &compiled_action.target_parameter,
                &compiled_action.direction_parameter,
            };
        } else if (compiled_action.action_type == "apply_pull") {
            // One of anchor (land near a point) or direction (move along a
            // heading); the numbers are literals, like lockout_ticks.
            if (action["projectile_template"] || action["position"] ||
                action["owner"] || action["amount"] ||
                action["entity_template"] || action["item_template"] ||
                action["quantity"] || action["lockout_ticks"] ||
                static_cast<bool>(action["anchor"]) ==
                    static_cast<bool>(action["direction"]) ||
                !action["airtime_ticks"] || !action["max_speed"] ||
                !action["strength"] ||
                (action["direction"] && !action["distance"])) {
                throw std::runtime_error(
                    "apply_pull requires target, exactly one of anchor or "
                    "direction, airtime_ticks, max_speed and strength (and "
                    "distance with direction): " + path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            if (action["anchor"]) {
                compiled_action.pull_mode = KERNEL_PULL_MODE_TO_POINT;
                compiled_action.anchor_parameter =
                    parameter_reference_from_yaml(action["anchor"], "anchor");
            } else {
                compiled_action.pull_mode = KERNEL_PULL_MODE_ALONG;
                compiled_action.direction_parameter =
                    parameter_reference_from_yaml(
                        action["direction"], "direction");
            }
            // Each number is a literal or params.<name>. Literals are checked
            // here, where there is a file to name; a bound number is checked
            // when each binding supplies it (compile_pull_action).
            compiled_action.pull_distance_parameter =
                optional_parameter_reference(action["distance"]);
            compiled_action.pull_airtime_ticks_parameter =
                optional_parameter_reference(action["airtime_ticks"]);
            compiled_action.pull_max_speed_parameter =
                optional_parameter_reference(action["max_speed"]);
            compiled_action.pull_strength_parameter =
                optional_parameter_reference(action["strength"]);
            if (compiled_action.pull_distance_parameter.empty()) {
                compiled_action.pull_distance =
                    action["distance"] ? action["distance"].as<float>() : 0.0f;
            }
            if (compiled_action.pull_airtime_ticks_parameter.empty()) {
                compiled_action.pull_airtime_ticks =
                    action["airtime_ticks"].as<std::uint32_t>();
            }
            if (compiled_action.pull_max_speed_parameter.empty()) {
                compiled_action.pull_max_speed = action["max_speed"].as<float>();
            }
            if (compiled_action.pull_strength_parameter.empty()) {
                compiled_action.pull_strength = action["strength"].as<float>();
            }
            const bool pull_fully_literal =
                compiled_action.pull_distance_parameter.empty() &&
                compiled_action.pull_airtime_ticks_parameter.empty() &&
                compiled_action.pull_max_speed_parameter.empty() &&
                compiled_action.pull_strength_parameter.empty();
            if (pull_fully_literal && !pull_is_authorable(
                    compiled_action.pull_mode,
                    compiled_action.pull_distance,
                    compiled_action.pull_airtime_ticks,
                    compiled_action.pull_max_speed,
                    compiled_action.pull_strength)) {
                throw std::runtime_error(
                    "apply_pull needs airtime_ticks in 1.." +
                    std::to_string(KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) +
                    ", a positive max_speed and strength, and a non-negative "
                    "distance with anchor or a non-zero one with direction: " +
                    path);
            }
            action_parameters = {
                &compiled_action.target_parameter,
                action["anchor"] ? &compiled_action.anchor_parameter
                                 : &compiled_action.direction_parameter,
            };
        } else if (compiled_action.action_type == "apply_status" ||
                   compiled_action.action_type == "remove_status") {
            // apply_status may carry a direction its on_apply graph reads as
            // event.direction; removing one has nothing to point.
            if (((action["direction"] || action["strength"]) &&
                 compiled_action.action_type != "apply_status") ||
                action["projectile_template"] || action["position"] ||
                action["owner"] || action["amount"] ||
                action["operation"] || action["value"] ||
                action["entity_template"] || action["item_template"] ||
                action["quantity"] ||
                action["lockout_ticks"]) {
                throw std::runtime_error(
                    compiled_action.action_type +
                    " action has unsupported fields: " + path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            compiled_action.status_parameter =
                parameter_reference_from_yaml(action["status"], "status");
            action_parameters = {
                &compiled_action.target_parameter,
                &compiled_action.status_parameter,
            };
            if (action["direction"]) {
                compiled_action.direction_parameter =
                    parameter_reference_from_yaml(action["direction"], "direction");
                action_parameters.push_back(&compiled_action.direction_parameter);
            }
            // A literal, or params.<name> for each binding to supply: the
            // number a target's force_resistance is weighed against.
            compiled_action.status_strength_parameter =
                optional_parameter_reference(action["strength"]);
            if (action["strength"] &&
                compiled_action.status_strength_parameter.empty()) {
                compiled_action.status_strength = action["strength"].as<float>();
                if (!std::isfinite(compiled_action.status_strength) ||
                    compiled_action.status_strength <= 0.0f) {
                    throw std::runtime_error(
                        "apply_status strength must be a positive finite number: " +
                        path);
                }
            }
        } else if (compiled_action.action_type == "refill_weapon_reserve") {
            // An item refilling the active weapon of whoever used it: a fixed
            // number of reserve magazines, or a percentage of the template's.
            if (action["projectile_template"] || action["position"] ||
                action["direction"] || action["owner"] || action["amount"] ||
                action["strength"] || action["status"] ||
                action["operation"] || action["value"] ||
                action["entity_template"] || action["item_template"] ||
                action["quantity"] ||
                action["lockout_ticks"] || action["ui_id"] ||
                action["count"].IsDefined() == action["percent"].IsDefined()) {
                throw std::runtime_error(
                    "refill_weapon_reserve requires target and exactly one of "
                    "count or percent, and nothing else: " + path);
            }
            // Either may be params.<name>; a bound one is range-checked when
            // each binding supplies it.
            compiled_action.reserve_refill_count_parameter =
                optional_parameter_reference(action["count"]);
            compiled_action.reserve_refill_percent_parameter =
                optional_parameter_reference(action["percent"]);
            if (!compiled_action.reserve_refill_count_parameter.empty() ||
                !compiled_action.reserve_refill_percent_parameter.empty()) {
                // Bound: nothing to read here.
            } else if (action["count"]) {
                const int count = action["count"].as<int>();
                if (count <= 0 || count > UINT16_MAX) {
                    throw std::runtime_error(
                        "refill_weapon_reserve count must be 1 to 65535: " + path);
                }
                compiled_action.reserve_refill_count =
                    static_cast<std::uint16_t>(count);
            } else {
                const int percent = action["percent"].as<int>();
                if (percent <= 0 || percent > 100) {
                    throw std::runtime_error(
                        "refill_weapon_reserve percent must be 1 to 100: " + path);
                }
                compiled_action.reserve_refill_percent =
                    static_cast<std::uint16_t>(percent);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            action_parameters = {&compiled_action.target_parameter};
        } else if (compiled_action.action_type == "open_ui") {
            // Who it opens for, and which one. Everything else a building's
            // interface does is game_server's, not the graph's.
            if (action["projectile_template"] || action["position"] ||
                action["direction"] || action["owner"] || action["amount"] ||
                action["strength"] || action["status"] ||
                action["operation"] || action["value"] ||
                action["entity_template"] || action["item_template"] ||
                action["quantity"] ||
                action["lockout_ticks"] || !action["ui_id"]) {
                throw std::runtime_error(
                    "open_ui requires target and ui_id and nothing else: " +
                    path);
            }
            compiled_action.ui_id_parameter =
                optional_parameter_reference(action["ui_id"]);
            if (compiled_action.ui_id_parameter.empty()) {
                compiled_action.ui_id = action["ui_id"].as<std::uint32_t>();
            }
            if (compiled_action.ui_id_parameter.empty() &&
                compiled_action.ui_id == 0u) {
                throw std::runtime_error(
                    "open_ui ui_id must be non-zero: " + path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            action_parameters = {&compiled_action.target_parameter};
        } else if (compiled_action.action_type == "apply_suspend_movement") {
            // Whom it holds and how fast it moves them; how long is the
            // status's duration_ticks. The direction is the status's own.
            for (const auto& field : action) {
                const std::string key = field.first.as<std::string>();
                if (key != "type" && key != "target" && key != "when" &&
                    key != "possibility" &&
                    key != "rise_speed" && key != "drift_speed") {
                    throw std::runtime_error(
                        "apply_suspend_movement takes only target, rise_speed and "
                        "drift_speed: " + path);
                }
            }
            if (!action["rise_speed"]) {
                throw std::runtime_error(
                    "apply_suspend_movement requires rise_speed: " + path);
            }
            compiled_action.suspend_rise_speed = action["rise_speed"].as<float>();
            compiled_action.suspend_drift_speed =
                action["drift_speed"] ? action["drift_speed"].as<float>() : 0.0f;
            if (!suspend_speed_is_authorable(compiled_action.suspend_rise_speed) ||
                !suspend_speed_is_authorable(compiled_action.suspend_drift_speed)) {
                throw std::runtime_error(
                    "apply_suspend_movement rise_speed and drift_speed must be "
                    "0 to " + std::to_string(KERNEL_MAX_SUSPEND_SPEED) + " m/s: " +
                    path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            action_parameters = {&compiled_action.target_parameter};
        } else if (compiled_action.action_type == "apply_hover_movement") {
            // Whom it holds up, how high and how fast it gets there; how long
            // is the status's duration_ticks.
            for (const auto& field : action) {
                const std::string key = field.first.as<std::string>();
                if (key != "type" && key != "target" && key != "when" &&
                    key != "possibility" && key != "height_meters" &&
                    key != "vertical_speed_meters_per_second") {
                    throw std::runtime_error(
                        "apply_hover_movement takes only target, height_meters and "
                        "vertical_speed_meters_per_second: " + path);
                }
            }
            if (!action["height_meters"] ||
                !action["vertical_speed_meters_per_second"]) {
                throw std::runtime_error(
                    "apply_hover_movement requires height_meters and "
                    "vertical_speed_meters_per_second: " + path);
            }
            compiled_action.hover_height_meters =
                action["height_meters"].as<float>();
            compiled_action.hover_vertical_speed =
                action["vertical_speed_meters_per_second"].as<float>();
            if (!hover_height_is_authorable(compiled_action.hover_height_meters) ||
                !hover_speed_is_authorable(compiled_action.hover_vertical_speed)) {
                throw std::runtime_error(
                    "apply_hover_movement height_meters must be above 0 and at "
                    "most " + std::to_string(KERNEL_MAX_HOVER_HEIGHT) +
                    " m, vertical_speed_meters_per_second above 0 and at most " +
                    std::to_string(KERNEL_MAX_SUSPEND_SPEED) + " m/s: " + path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            action_parameters = {&compiled_action.target_parameter};
        } else if (compiled_action.action_type == "apply_slip") {
            // Whom it makes slip, and on what terms; how long the ground stays
            // slippery is the status's duration_ticks
            // (docs/SLIP_SPRINT_STAMINA_PLAN.md §4).
            for (const auto& field : action) {
                const std::string key = field.first.as<std::string>();
                if (key != "type" && key != "target" && key != "when" &&
                    key != "possibility" && key != "run_distance_meters" &&
                    key != "slide_distance_meters" && key != "grace_ticks" &&
                    key != "recover_ticks" && key != "fall_ticks" &&
                    key != "slide_ticks" && key != "immune_ticks") {
                    throw std::runtime_error(
                        "apply_slip takes only target, run_distance_meters, "
                        "slide_distance_meters, grace_ticks, recover_ticks, "
                        "fall_ticks, slide_ticks and immune_ticks: " + path);
                }
            }
            if (!action["run_distance_meters"] || !action["slide_distance_meters"] ||
                !action["grace_ticks"] || !action["recover_ticks"] ||
                !action["fall_ticks"] || !action["slide_ticks"] ||
                !action["immune_ticks"]) {
                throw std::runtime_error(
                    "apply_slip requires run_distance_meters, slide_distance_meters, "
                    "grace_ticks, recover_ticks, fall_ticks, slide_ticks and "
                    "immune_ticks: " + path);
            }
            compiled_action.slip_run_distance_meters =
                action["run_distance_meters"].as<float>();
            compiled_action.slip_slide_distance_meters =
                action["slide_distance_meters"].as<float>();
            const std::uint32_t grace = action["grace_ticks"].as<std::uint32_t>();
            const std::uint32_t recover = action["recover_ticks"].as<std::uint32_t>();
            const std::uint32_t fall = action["fall_ticks"].as<std::uint32_t>();
            const std::uint32_t slide = action["slide_ticks"].as<std::uint32_t>();
            const std::uint32_t immune = action["immune_ticks"].as<std::uint32_t>();
            if (!slip_distance_is_authorable(compiled_action.slip_run_distance_meters) ||
                !slip_distance_is_authorable(compiled_action.slip_slide_distance_meters) ||
                !slip_ticks_are_authorable(grace) || !slip_ticks_are_authorable(recover) ||
                !slip_ticks_are_authorable(fall) || !slip_ticks_are_authorable(immune)) {
                throw std::runtime_error(
                    "apply_slip distances must be above 0 and at most " +
                    std::to_string(KERNEL_MAX_SLIP_DISTANCE) +
                    " m, grace_ticks, recover_ticks, fall_ticks and immune_ticks "
                    "at most " + std::to_string(KERNEL_MAX_SLIP_TICKS) + ": " + path);
            }
            if (!slip_slide_is_authorable(
                    compiled_action.slip_slide_distance_meters, slide)) {
                throw std::runtime_error(
                    "apply_slip slide_ticks must be 1 to " +
                    std::to_string(KERNEL_MAX_SLIP_TICKS) +
                    ", and the slide may start at most " +
                    std::to_string(KERNEL_MAX_SLIP_SLIDE_METERS_PER_TICK) +
                    " m a tick (2 x slide_distance_meters / slide_ticks): " + path);
            }
            compiled_action.slip_grace_ticks = static_cast<std::uint16_t>(grace);
            compiled_action.slip_recover_ticks = static_cast<std::uint16_t>(recover);
            compiled_action.slip_fall_ticks = static_cast<std::uint16_t>(fall);
            compiled_action.slip_slide_ticks = static_cast<std::uint16_t>(slide);
            compiled_action.slip_immune_ticks = static_cast<std::uint16_t>(immune);
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            action_parameters = {&compiled_action.target_parameter};
        } else if (compiled_action.action_type == "apply_damage_taken") {
            // Whom it changes the damage of, by how much, and the share of
            // its max health no hit takes it below; how long is the status's
            // duration_ticks (or until the server removes it).
            for (const auto& field : action) {
                const std::string key = field.first.as<std::string>();
                if (key != "type" && key != "target" && key != "when" &&
                    key != "possibility" && key != "multiplier" &&
                    key != "health_floor_percent") {
                    throw std::runtime_error(
                        "apply_damage_taken takes only target, multiplier and "
                        "health_floor_percent: " + path);
                }
            }
            if (action["multiplier"]) {
                compiled_action.damage_taken_multiplier =
                    action["multiplier"].as<float>();
            }
            std::uint32_t floor_percent = 0u;
            if (action["health_floor_percent"]) {
                floor_percent = action["health_floor_percent"].as<std::uint32_t>();
            }
            if (!damage_taken_is_authorable(
                    compiled_action.damage_taken_multiplier, floor_percent)) {
                throw std::runtime_error(
                    "apply_damage_taken multiplier must be finite and in 0.." +
                    std::to_string(KERNEL_MAX_DAMAGE_TAKEN_MULTIPLIER) +
                    ", health_floor_percent 0-100, and at least one must change "
                    "something: " + path);
            }
            compiled_action.health_floor_percent =
                static_cast<std::uint16_t>(floor_percent);
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            action_parameters = {&compiled_action.target_parameter};
        } else if (compiled_action.action_type == "apply_block_actions" ||
                   compiled_action.action_type == "apply_block_movement" ||
                   compiled_action.action_type == "apply_untargetable" ||
                   compiled_action.action_type == "portal") {
            // Whom it holds, and nothing else: how long is the status's
            // duration_ticks, not the action's.
            for (const auto& field : action) {
                const std::string key = field.first.as<std::string>();
                if (key != "type" && key != "target" && key != "when" &&
                    key != "possibility") {
                    throw std::runtime_error(
                        compiled_action.action_type + " takes only target: " + path);
                }
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            action_parameters = {&compiled_action.target_parameter};
        } else if (compiled_action.action_type == "apply_speed_modifier") {
            if (action["projectile_template"] || action["position"] ||
                action["direction"] || action["owner"] || action["amount"] ||
                action["strength"] || action["status"] ||
                action["entity_template"] || action["item_template"] ||
                action["quantity"] ||
                action["lockout_ticks"]) {
                throw std::runtime_error(
                    "apply_speed_modifier action has unsupported fields: " +
                    path);
            }
            compiled_action.target_parameter =
                parameter_reference_from_yaml(action["target"], "target");
            compiled_action.operation_parameter =
                parameter_reference_from_yaml(action["operation"], "operation");
            compiled_action.value_parameter =
                parameter_reference_from_yaml(action["value"], "value");
            action_parameters = {
                &compiled_action.target_parameter,
                &compiled_action.operation_parameter,
                &compiled_action.value_parameter,
            };
        } else {
            throw std::runtime_error(
                "unsupported action graph action type: " +
                compiled_action.action_type);
        }
        for (const std::string* bound : {
                 &compiled_action.possibility_parameter,
                 &compiled_action.lockout_ticks_parameter,
                 &compiled_action.cancel_fall_parameter,
                 &compiled_action.pull_distance_parameter,
                 &compiled_action.pull_airtime_ticks_parameter,
                 &compiled_action.pull_max_speed_parameter,
                 &compiled_action.pull_strength_parameter,
                 &compiled_action.ui_id_parameter,
                 &compiled_action.spawn_placement_parameter,
                 &compiled_action.status_strength_parameter,
                 &compiled_action.reserve_refill_count_parameter,
                 &compiled_action.reserve_refill_percent_parameter,
                 &compiled_action.spawn_lifetime_ticks_parameter,
                 &compiled_action.repeat_count_parameter,
                 &compiled_action.repeat_scatter_radius_parameter,
                 &compiled_action.repeat_stagger_lifetime_ticks_parameter,
                 &compiled_action.lock_mode_parameter,
                 &compiled_action.lock_origin_lift_parameter,
                 &compiled_action.lock_repeat_count_parameter,
                 &compiled_action.lock_repeat_interval_ticks_parameter}) {
            if (!bound->empty()) {
                action_parameters.push_back(bound);
            }
        }
        for (const std::string* action_parameter : action_parameters) {
            if (std::none_of(
                    graph.parameters.begin(),
                    graph.parameters.end(),
                    [&](const ActionGraphParameterConfig& parameter) {
                        return parameter.name == *action_parameter;
                    })) {
                throw std::runtime_error(
                    "action references undeclared graph parameter: " +
                    *action_parameter);
            }
        }
        graph.actions.push_back(std::move(compiled_action));
    }
    return graph;
}

// action_ and then lowercase snake_case: [a-z0-9] words joined by single
// underscores.
bool is_action_graph_id(const std::string& id) {
    constexpr std::string_view kPrefix = "action_";
    if (id.size() <= kPrefix.size() || id.compare(0, kPrefix.size(), kPrefix) != 0 ||
        id.back() == '_') {
        return false;
    }
    char previous = '_';
    for (std::size_t index = kPrefix.size(); index < id.size(); ++index) {
        const char c = id[index];
        const bool word = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!word && !(c == '_' && previous != '_')) {
            return false;
        }
        previous = c;
    }
    return true;
}

// Graphs may sit in subdirectories (common/, derived/<owner_type>/) but are
// still referred to by id alone, so an id has to be unique across the whole
// tree and is the file's own name: what a reference says is where the graph
// is found.
std::vector<ActionGraphTemplateConfig> load_action_graph_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory) {
    std::vector<ActionGraphTemplateConfig> graphs;
    std::vector<std::string> graph_files;
    for (const std::string& file : source.list_yaml_files_recursive(directory)) {
        ActionGraphTemplateConfig graph = action_graph_template_from_yaml(
            source.load_yaml(file), file, source.source_kind());
        if (!is_action_graph_id(graph.id)) {
            throw std::runtime_error(
                "action graph id must be action_ followed by lowercase snake_case: " +
                graph.id + " in " + file);
        }
        const std::string stem = std::filesystem::path(file).stem().string();
        if (graph.id != stem) {
            throw std::runtime_error(
                "action graph id must equal its file name: id " + graph.id +
                " in " + file);
        }
        const auto existing = std::find_if(
            graphs.begin(),
            graphs.end(),
            [&](const ActionGraphTemplateConfig& other) {
                return other.id == graph.id;
            });
        if (existing != graphs.end()) {
            throw std::runtime_error(
                "duplicate action graph id: " + graph.id + " in " +
                graph_files[static_cast<std::size_t>(existing - graphs.begin())] +
                " and " + file);
        }
        graphs.push_back(std::move(graph));
        graph_files.push_back(file);
    }
    std::sort(
        graphs.begin(),
        graphs.end(),
        [](const ActionGraphTemplateConfig& lhs,
           const ActionGraphTemplateConfig& rhs) {
            return lhs.id < rhs.id;
        });
    return graphs;
}

StatusEffectTemplateConfig status_effect_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    reject_unknown_keys(
        node,
        {"id", "name", "kind", "channel", "duration_ticks",
         "interval_ticks", "replace_policy", "max_stacks",
         "refresh_on_stack", "triggers"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN);
    if (!node["id"] || !node["name"] || !node["channel"] ||
        !node["duration_ticks"] || !node["interval_ticks"] ||
        !node["replace_policy"] || !node["triggers"] || !node["kind"] ||
        node["kind"].as<std::string>("status_effect") != "status_effect") {
        throw std::runtime_error("status effect requires id, name, kind, channel, duration_ticks, interval_ticks, replace_policy, and triggers: " + path);
    }
    StatusEffectTemplateConfig status;
    status.status_effect_id = node["id"].as<std::uint32_t>();
    status.name = node["name"].as<std::string>();
    status.channel_name = node["channel"].as<std::string>();
    status.channel_id = stable_channel_id(status.channel_name);
    status.duration_ticks = node["duration_ticks"].as<std::uint32_t>();
    status.interval_ticks = node["interval_ticks"].as<std::uint32_t>();
    const std::string replacement_policy =
        node["replace_policy"].as<std::string>();
    if (replacement_policy == "replace") {
        status.replacement_policy =
            KernelStatusEffectReplacementPolicy_Replace;
    } else if (replacement_policy == "refresh") {
        status.replacement_policy =
            KernelStatusEffectReplacementPolicy_Refresh;
    } else if (replacement_policy == "stack") {
        status.replacement_policy =
            KernelStatusEffectReplacementPolicy_Stack;
    } else {
        throw std::runtime_error(
            "status effect replace_policy must be replace, refresh, or stack: " +
            path);
    }
    if (status.replacement_policy ==
        KernelStatusEffectReplacementPolicy_Stack) {
        if (!node["max_stacks"] || !node["refresh_on_stack"]) {
            throw std::runtime_error(
                "stack status requires max_stacks and refresh_on_stack: " + path);
        }
        status.max_stacks = node["max_stacks"].as<std::uint16_t>();
        status.refresh_on_stack = node["refresh_on_stack"].as<bool>();
        if (status.max_stacks < 2u || status.max_stacks > 32u) {
            throw std::runtime_error(
                "stack status max_stacks must be between 2 and 32: " + path);
        }
    } else if (node["max_stacks"] || node["refresh_on_stack"]) {
        throw std::runtime_error(
            "max_stacks and refresh_on_stack are only valid for stack status: " +
            path);
    }
    const YAML::Node triggers = node["triggers"];
    reject_unknown_keys(
        triggers,
        {"on_apply", "on_tick", "on_expire"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN);
    const auto parse_trigger = [&](const char* name) {
        TriggerBindingConfig binding;
        const YAML::Node trigger = triggers[name];
        if (!trigger) {
            return binding;
        }
        reject_unknown_keys(
            trigger,
            {"action_graph", "parameters"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN);
        binding.action_graph_ref = trigger["action_graph"].as<std::string>();
        if (trigger["parameters"]) {
            if (!trigger["parameters"].IsMap()) {
                throw std::runtime_error("status trigger parameters must be a map: " + path);
            }
            for (const auto& entry : trigger["parameters"]) {
                binding.parameters.emplace_back(
                    entry.first.as<std::string>(),
                    binding_value_from_yaml(entry.second, path));
            }
        }
        return binding;
    };
    status.on_apply_trigger = parse_trigger("on_apply");
    status.on_tick_trigger = parse_trigger("on_tick");
    status.on_expire_trigger = parse_trigger("on_expire");
    if (status.status_effect_id == 0u || status.name.empty() ||
        status.channel_name.empty() || status.duration_ticks == 0u ||
        status.interval_ticks > status.duration_ticks ||
        (status.interval_ticks == 0u &&
         !status.on_tick_trigger.action_graph_ref.empty())) {
        throw std::runtime_error("invalid status effect timing or identity: " + path);
    }
    return status;
}

// One sp_attack template (AI plan D16), from `$id_sp_attack_$name.yaml`.
SpAttackTemplateConfig sp_attack_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    SpAttackTemplateConfig sp_attack;
    const auto reject = [&](const YAML::Node& block,
                            std::initializer_list<const char*> keys) {
        reject_unknown_keys(
            block, keys, path, source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            sp_attack.sp_attack_template_id);
    };
    const auto fail = [&](const std::string& what) {
        throw std::runtime_error("sp_attack template " + what + ": " + path);
    };
    if (!node["id"] || !node["name"] || !node["kind"]) {
        fail("requires id, name and kind");
    }
    sp_attack.sp_attack_template_id = node["id"].as<std::uint32_t>();
    sp_attack.name = node["name"].as<std::string>();
    const std::string kind = node["kind"].as<std::string>();
    const std::string stem = std::filesystem::path(path).stem().string();
    if (stem != std::to_string(sp_attack.sp_attack_template_id) + "_sp_attack_" +
                    sp_attack.name) {
        fail("file must be named $id_sp_attack_$name.yaml");
    }
    if (kind == "leap") {
        sp_attack.kind = SpAttackKind::kLeap;
        reject(node, {"id", "name", "kind", "leap", "on_landing"});
        const YAML::Node leap = node["leap"];
        const YAML::Node on_landing = node["on_landing"];
        if (!leap || !on_landing || !on_landing["weapon"] || !on_landing["lead_ticks"]) {
            fail("leap requires leap and on_landing {weapon, lead_ticks}");
        }
        reject(leap, {"landing_distance_meters", "apex_meters", "fall_share",
                      "max_horizontal_speed_meters_per_second", "max_rise_meters"});
        reject(on_landing, {"weapon", "lead_ticks"});
        if (leap["landing_distance_meters"]) {
            sp_attack.leap.landing_distance_meters =
                leap["landing_distance_meters"].as<float>();
        }
        if (leap["apex_meters"]) {
            sp_attack.leap.apex_meters = leap["apex_meters"].as<float>();
        }
        if (leap["fall_share"]) {
            const float share = leap["fall_share"].as<float>();
            if (!(share > 0.0f && share < 1.0f) ||
                !(sp_attack.leap.apex_meters > 0.0f)) {
                fail("leap fall_share must be between 0 and 1, with apex_meters above 0");
            }
            sp_attack.leap.fall_share = share;
        }
        if (leap["max_horizontal_speed_meters_per_second"]) {
            sp_attack.leap.max_horizontal_speed_meters_per_second =
                leap["max_horizontal_speed_meters_per_second"].as<float>();
        }
        if (leap["max_rise_meters"]) {
            sp_attack.leap.max_rise_meters = leap["max_rise_meters"].as<float>();
        }
        sp_attack.on_landing_weapon_id = on_landing["weapon"].as<std::uint32_t>();
        sp_attack.leap.attack_lead_ticks = on_landing["lead_ticks"].as<std::uint32_t>();
    } else if (kind == "charge") {
        sp_attack.kind = SpAttackKind::kCharge;
        reject(node, {"id", "name", "kind", "windup", "charge", "contact_weapon"});
        const YAML::Node windup = node["windup"];
        const YAML::Node charge = node["charge"];
        if (!windup || !charge || !node["contact_weapon"]) {
            fail("charge requires windup, charge and contact_weapon");
        }
        reject(windup, {"ticks", "animation"});
        reject(charge, {"speed_meters_per_second", "overshoot_meters",
                        "max_height_difference_meters", "walkable_line"});
        if (windup["ticks"]) {
            sp_attack.charge.windup_ticks = windup["ticks"].as<std::uint32_t>();
        }
        // A raw animation_state: the template belongs to no actor, so there is
        // no `idle` or `chasing` for it to name.
        if (windup["animation"]) {
            sp_attack.charge.windup_animation = windup["animation"].as<std::uint16_t>();
            sp_attack.charge.has_windup_animation = true;
        }
        if (charge["speed_meters_per_second"]) {
            sp_attack.charge.speed_meters_per_second =
                charge["speed_meters_per_second"].as<float>();
        }
        if (charge["overshoot_meters"]) {
            sp_attack.charge.overshoot_meters = charge["overshoot_meters"].as<float>();
        }
        if (charge["max_height_difference_meters"]) {
            sp_attack.charge.max_height_difference_meters =
                charge["max_height_difference_meters"].as<float>();
        }
        if (charge["walkable_line"]) {
            sp_attack.charge.needs_walkable_line = charge["walkable_line"].as<bool>();
        }
        const std::uint32_t contact = node["contact_weapon"].as<std::uint32_t>();
        if (contact > 255u) {
            fail("contact_weapon must be 0-255");
        }
        sp_attack.charge.weapon_id = static_cast<std::uint8_t>(contact);
    } else {
        fail("kind is unsupported: " + kind);
    }
    return sp_attack;
}

std::vector<SpAttackTemplateConfig> load_sp_attack_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory) {
    std::vector<SpAttackTemplateConfig> sp_attacks;
    for (const std::string& file : source.list_yaml_files(directory)) {
        SpAttackTemplateConfig sp_attack = sp_attack_template_from_yaml(
            source.load_yaml(file), file, source.source_kind());
        for (const SpAttackTemplateConfig& existing : sp_attacks) {
            if (existing.sp_attack_template_id == sp_attack.sp_attack_template_id ||
                existing.name == sp_attack.name) {
                throw std::runtime_error("duplicate sp_attack id or name: " + file);
            }
        }
        sp_attacks.push_back(std::move(sp_attack));
    }
    return sp_attacks;
}

std::vector<StatusEffectTemplateConfig> load_status_effect_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory) {
    std::vector<StatusEffectTemplateConfig> statuses;
    for (const std::string& file : source.list_yaml_files(directory)) {
        StatusEffectTemplateConfig status = status_effect_template_from_yaml(
            source.load_yaml(file), file, source.source_kind());
        if (std::any_of(
                statuses.begin(), statuses.end(),
                [&](const StatusEffectTemplateConfig& existing) {
                    return existing.status_effect_id == status.status_effect_id ||
                        existing.name == status.name;
                })) {
            throw std::runtime_error("duplicate status effect id or name: " + status.name);
        }
        if (std::any_of(
                statuses.begin(), statuses.end(),
                [&](const StatusEffectTemplateConfig& existing) {
                    return existing.channel_id == status.channel_id &&
                        existing.channel_name != status.channel_name;
                })) {
            throw std::runtime_error("status channel hash collision: " + status.channel_name);
        }
        statuses.push_back(std::move(status));
    }
    std::sort(
        statuses.begin(), statuses.end(),
        [](const StatusEffectTemplateConfig& lhs,
           const StatusEffectTemplateConfig& rhs) {
            return lhs.status_effect_id < rhs.status_effect_id;
        });
    return statuses;
}

// `referrer` names who asked -- "projectile rocket on_projectile_impact" --
// since an id alone no longer says which file to open.
const ActionGraphTemplateConfig* action_graph_template_from_ref(
    const std::string& id,
    const std::vector<ActionGraphTemplateConfig>& graphs,
    const std::string& referrer) {
    const auto found = std::find_if(
        graphs.begin(),
        graphs.end(),
        [&](const ActionGraphTemplateConfig& graph) { return graph.id == id; });
    if (found == graphs.end()) {
        throw std::runtime_error(
            "unknown action_graph reference: " + id + " from " + referrer);
    }
    return &*found;
}

const ActionTemplateConfig* action_template_from_ref(
    const YAML::Node& node,
    const std::vector<ActionTemplateConfig>& actions,
    const std::string& field) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error(field + " reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    const bool numeric = !value.empty() &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return std::isdigit(ch);
        });
    for (const ActionTemplateConfig& action : actions) {
        if ((numeric && action.definition.action_template_id ==
                            static_cast<std::uint32_t>(std::stoul(value))) ||
            (!numeric && action.name == value)) {
            return &action;
        }
    }
    throw DataLoadError(
        KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_MISSING_TEMPLATE_REFERENCE,
        "unknown " + field + " reference: " + value,
        {},
        field,
        KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_UNKNOWN,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION);
}

KernelWeaponMechanicsDefinition weapon_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    const int authored_id = node["id"].as<int>();
    // 255 is KERNEL_HELD_WEAPON_NONE, what an unarmed player holds.
    //
    // By convention player weapons are 0-127 and every other weapon is
    // 128-254. Nothing here enforces the split: a weapon file does not say
    // who carries it. A weapon id is one byte end to end -- this check,
    // kWeaponIdCount, the snapshot's held weapon, the AI's UINT8_MAX checks --
    // so once there are more than 255 weapons the id has to grow wider and
    // every weapon id has to be re-assigned, which bumps the snapshot schema
    // and the ABI.
    if (authored_id < 0 || authored_id >= static_cast<int>(KERNEL_HELD_WEAPON_NONE)) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_NUMERIC_RANGE,
            "weapon id must be 0 to 254",
            path,
            "id",
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_WEAPON);
    }
    const auto id = static_cast<std::uint8_t>(authored_id);
    reject_unknown_keys(
        node,
        {
            "id",
            "name",
            "weapon_type",
            "magazine_size",
            "reserve_magazines",
            "max_range",
            "pellet_count",
            "pellet_spread",
            "segment_collider",
            "melee_collider",
            "lock_collider",
            "projectile_template",
            "burst_count",
            "burst_spread_degrees",
            "area_effect",
            "beam",
            "fire_action_template",
            "reload_action_template",
            "category",
            "strike_target",
            "strike_lead_ticks",
            "harmless",
            "destroy_when_empty",
            "move_jump",
            "muzzle_height",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_WEAPON,
        id);
    const std::uint16_t magazine_size = node["magazine_size"].as<std::uint16_t>();
    const std::uint16_t reserve_magazines =
        node["reserve_magazines"]
            ? node["reserve_magazines"].as<std::uint16_t>()
            : kDefaultReserveMagazines;
    const std::string type = node["weapon_type"].as<std::string>();
    if (node["strike_target"] && type != "targeted_strike") {
        throw std::runtime_error(
            "strike_target is only supported on targeted_strike weapons: " + path);
    }
    if (node["strike_lead_ticks"] &&
        (type != "targeted_strike" ||
         (node["strike_target"] && node["strike_target"].as<std::string>() != "ground"))) {
        throw std::runtime_error(
            "strike_lead_ticks is only supported on targeted_strike weapons that "
            "strike the ground: " + path);
    }
    if (type == "hitscan" || type == "shotgun") {
        if (node["projectile"] || node["area_effect"] || node["beam"]) {
            throw std::runtime_error(
                "instant weapons must not define projectile, area_effect, or beam");
        }
        if (!node["projectile_template"]) {
            throw std::runtime_error(
                "instant weapon requires projectile_template");
        }
        if (type == "shotgun") {
            KernelWeaponMechanicsDefinition weapon = shotgun_weapon(
                id,
                magazine_size,
                node["max_range"].as<float>(),
                static_cast<std::uint8_t>(node["pellet_count"].as<int>()),
                node["pellet_spread"].as<float>());
            weapon.reserve_magazines = reserve_magazines;
            return weapon;
        }
        KernelWeaponMechanicsDefinition weapon =
            hitscan_weapon(id, magazine_size, node["max_range"].as<float>());
        weapon.reserve_magazines = reserve_magazines;
        return weapon;
    }
    if (type == "projectile") {
        if (node["area_effect"] || node["beam"]) {
            throw std::runtime_error(
                "projectile weapons must not define area_effect or beam");
        }
        if (node["projectile"]) {
            throw std::runtime_error(
                "projectile weapons must use projectile_template, not inline projectile data");
        }
        if (!node["projectile_template"]) {
            throw std::runtime_error(
                "projectile weapon requires projectile_template");
        }
        KernelWeaponMechanicsDefinition weapon{};
        weapon.struct_size = sizeof(KernelWeaponMechanicsDefinition);
        weapon.weapon_id = id;
        weapon.fire_mode = KernelWeaponFireMode_Projectile;
        weapon.magazine_size = magazine_size;
        weapon.reserve_magazines = reserve_magazines;
        weapon.pellet_count =
            node["burst_count"]
                ? static_cast<std::uint8_t>(node["burst_count"].as<int>())
                : 1;
        weapon.pellet_spread =
            node["burst_spread_degrees"] ? node["burst_spread_degrees"].as<float>() : 0.0f;
        return weapon;
    }
    if (type == "targeted_strike") {
        if (node["projectile"] || node["area_effect"] || node["beam"]) {
            throw std::runtime_error(
                "targeted_strike weapons must use projectile_template, not "
                "inline mechanics");
        }
        if (!node["projectile_template"]) {
            throw std::runtime_error(
                "targeted_strike weapon requires projectile_template");
        }
        if (!node["max_range"]) {
            throw std::runtime_error(
                "targeted_strike weapon requires max_range: the farthest "
                "point it may be aimed at");
        }
        KernelWeaponMechanicsDefinition weapon{};
        weapon.struct_size = sizeof(KernelWeaponMechanicsDefinition);
        weapon.weapon_id = id;
        // strike_target: ground (the default, under the reticle) or surface
        // (the first wall or floor along the aim, docs/PLAYER_WEAPON_REVAMP_PLAN.md I3).
        const std::string strike_target =
            node["strike_target"] ? node["strike_target"].as<std::string>() : "ground";
        if (strike_target == "ground") {
            weapon.fire_mode = KernelWeaponFireMode_TargetedStrike;
        } else if (strike_target == "surface") {
            weapon.fire_mode = KernelWeaponFireMode_TargetedStrikeSurface;
        } else if (strike_target == "actor") {
            // The nearest actor its cone locks (I2): the cone is a lock-on
            // weapon's, on lock_collider.
            weapon.fire_mode = KernelWeaponFireMode_TargetedStrikeActor;
            if (!node["lock_collider"]) {
                throw std::runtime_error(
                    "targeted_strike strike_target actor requires lock_collider: " + path);
            }
        } else {
            throw std::runtime_error(
                "targeted_strike strike_target must be ground, surface or actor: " +
                strike_target);
        }
        if (node["lock_collider"] &&
            weapon.fire_mode != KernelWeaponFireMode_TargetedStrikeActor) {
            throw std::runtime_error(
                "lock_collider on a targeted_strike needs strike_target actor: " + path);
        }
        weapon.magazine_size = magazine_size;
        weapon.reserve_magazines = reserve_magazines;
        weapon.max_range = node["max_range"].as<float>();
        weapon.pellet_count = 1;
        // Where a moving target will be this many ticks on: the time from the
        // commit to the blast.
        if (node["strike_lead_ticks"]) {
            const int lead = node["strike_lead_ticks"].as<int>();
            if (lead < 1 || lead > UINT8_MAX) {
                throw std::runtime_error("strike_lead_ticks must be 1 to 255: " + path);
            }
            weapon.strike_lead_ticks = static_cast<std::uint8_t>(lead);
        }
        return weapon;
    }
    if (type == "melee") {
        if (node["projectile"] || node["area_effect"] || node["beam"]) {
            throw std::runtime_error(
                "melee weapons must use melee_collider and projectile_template, "
                "not inline mechanics");
        }
        if (!node["melee_collider"]) {
            throw std::runtime_error("melee weapon requires melee_collider");
        }
        if (!node["projectile_template"]) {
            throw std::runtime_error("melee weapon requires projectile_template");
        }
        KernelWeaponMechanicsDefinition weapon = melee_weapon(id, magazine_size);
        weapon.reserve_magazines = reserve_magazines;
        return weapon;
    }
    if (type == "lock_instant" || type == "lock_missile") {
        if (node["projectile"] || node["area_effect"] || node["beam"]) {
            throw std::runtime_error(
                type + " weapons must use lock_collider and "
                "projectile_template, not inline mechanics");
        }
        if (!node["lock_collider"]) {
            throw std::runtime_error(type + " weapon requires lock_collider");
        }
        if (!node["projectile_template"]) {
            throw std::runtime_error(
                type + " weapon requires projectile_template");
        }
        KernelWeaponMechanicsDefinition weapon = melee_weapon(id, magazine_size);
        weapon.fire_mode = type == "lock_instant"
            ? KernelWeaponFireMode_LockInstant
            : KernelWeaponFireMode_LockMissile;
        weapon.reserve_magazines = reserve_magazines;
        return weapon;
    }
    if (type == "area_effect") {
        if (node["projectile"] || node["area_effect"] || node["beam"]) {
            throw std::runtime_error(
                "area_effect weapons must use projectile_template, not inline mechanics");
        }
        if (!node["projectile_template"]) {
            throw std::runtime_error(
                "area_effect weapon requires projectile_template");
        }
        KernelWeaponMechanicsDefinition weapon =
            area_effect_weapon(id, magazine_size);
        weapon.reserve_magazines = reserve_magazines;
        return weapon;
    }
    if (type == "beam") {
        if (node["projectile"] || node["area_effect"] || node["beam"]) {
            throw std::runtime_error(
                "beam weapons must use projectile_template, not inline mechanics");
        }
        if (!node["projectile_template"]) {
            throw std::runtime_error("beam weapon requires projectile_template");
        }
        KernelWeaponMechanicsDefinition weapon =
            beam_weapon(id, magazine_size);
        weapon.reserve_magazines = reserve_magazines;
        return weapon;
    }
    throw std::runtime_error("unsupported weapon_type: " + type);
}

std::uint16_t entity_type_from_yaml(const YAML::Node& node) {
    const std::string value = node.as<std::string>();
    if (value == "actor") {
        return kEntityTypeActor;
    }
    if (value == "director") {
        return KernelEntityType_Director;
    }
    if (value == "player" || value == "enemy" || value == "agent") {
        return kEntityTypeActor;
    }
    if (value == "projectile") {
        return 3;
    }
    if (value == "area_effect" || value == "explosion") {
        return 4;
    }
    throw std::runtime_error("unsupported collider entity_type: " + value);
}

std::uint16_t actor_type_from_yaml(const YAML::Node& node) {
    if (!node) {
        return KernelActorType_Unknown;
    }
    const std::string value = node.as<std::string>();
    if (value == "player") {
        return kActorTypePlayer;
    }
    if (value == "enemy" || value == "agent") {
        return kActorTypeAgent;
    }
    return KernelActorType_Unknown;
}

std::uint8_t movement_controller_type_from_yaml(const YAML::Node& node) {
    const std::string value = node.as<std::string>();
    if (value == "none") {
        return KernelMovementControllerType_None;
    }
    if (value == "grounded") {
        return KernelMovementControllerType_Grounded;
    }
    if (value == "kinematic") {
        return KernelMovementControllerType_Kinematic;
    }
    if (value == "character") {
        return KernelMovementControllerType_Character;
    }
    if (value == "hover") {
        return KernelMovementControllerType_Hover;
    }
    throw std::runtime_error("unsupported movement controller: " + value);
}

std::uint16_t authored_entity_type_from_yaml(const YAML::Node& node) {
    const std::string value = node.as<std::string>();
    if (value == "actor") {
        return kEntityTypeActor;
    }
    if (value == "director") {
        return KernelEntityType_Director;
    }
    if (value == "prop") {
        return KernelEntityType_Prop;
    }
    throw std::runtime_error("unsupported entity_type: " + value);
}

TriggerBindingConfig trigger_binding_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_kind,
    std::uint32_t template_id,
    bool allow_collision_mask = false,
    bool allow_instigators = false);

std::uint32_t item_capability_from_yaml(const std::string& value);

std::uint8_t camp_from_yaml(const YAML::Node& node) {
    if (!node) {
        return KernelAgentCamp_Unknown;
    }
    const std::string value = node.as<std::string>();
    if (value == "player_side") {
        return KernelAgentCamp_PlayerSide;
    }
    if (value == "enemy_side") {
        return KernelAgentCamp_EnemySide;
    }
    if (value == "neutral") {
        return KernelAgentCamp_Neutral;
    }
    throw std::runtime_error("unsupported camp: " + value);
}

std::uint8_t collider_shape_type_from_yaml(const YAML::Node& node) {
    const std::string value = node.as<std::string>();
    if (value == "aabb") {
        return KernelColliderShapeType_Aabb;
    }
    if (value == "sphere") {
        return KernelColliderShapeType_Sphere;
    }
    if (value == "oriented_box") {
        return KernelColliderShapeType_OrientedBox;
    }
    if (value == "segment") {
        return KernelColliderShapeType_Segment;
    }
    if (value == "cone") {
        return KernelColliderShapeType_Cone;
    }
    if (value == "capsule") {
        return KernelColliderShapeType_Capsule;
    }
    if (value == "cylinder") {
        return KernelColliderShapeType_Cylinder;
    }
    throw std::runtime_error("unsupported collider shape: " + value);
}

std::uint32_t collider_purpose_from_yaml(const YAML::Node& node) {
    const std::string value = node.as<std::string>();
    if (value == "hit") {
        return KernelColliderPurpose_Hit;
    }
    if (value == "damage") {
        return KernelColliderPurpose_Damage;
    }
    if (value == "vision") {
        return KernelColliderPurpose_Vision;
    }
    if (value == "movement") {
        return KernelColliderPurpose_Movement;
    }
    // A trigger volume (ABI 103): a prop's physics.trigger_collider_template,
    // never a physics body.
    if (value == "trigger") {
        return KernelColliderPurpose_Trigger;
    }
    // An actor's bounds (ABI 106): only an actor hit on its bones names one.
    if (value == "bounds") {
        return KernelColliderPurpose_Bounds;
    }
    throw std::runtime_error("unsupported collider purpose: " + value);
}

std::uint32_t collider_layer_from_yaml(const YAML::Node& node) {
    return collision_mask_from_yaml(node);
}

std::uint32_t skeleton_collision_purpose_token_from_yaml(const std::string& token) {
    if (token == "limb") {
        return KernelColliderPurpose_Limb;
    }
    if (token == "hit") {
        return KernelColliderPurpose_Hit;
    }
    if (token == "damage") {
        return KernelColliderPurpose_Damage;
    }
    if (token == "trigger") {
        return KernelColliderPurpose_Trigger;
    }
    // Deliberately no "movement" and no "vision": a bone-carried collider is
    // never the character controller's capsule, and vision is a root-anchored
    // cone. Both would be silently ignored downstream, so reject them here.
    throw std::runtime_error("unsupported limb collider purpose: " + token);
}

// A '|' list, unlike collider templates' single-valued purpose: a limb is
// usually several things at once (a limb that also blocks and can be shot).
std::uint32_t skeleton_collision_purpose_from_yaml(const YAML::Node& node) {
    if (!node) {
        return KernelColliderPurpose_Limb;
    }
    const std::string value = node.as<std::string>();
    std::uint32_t flags = 0;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t separator = value.find('|', start);
        const std::string token = trim_ascii(value.substr(
            start,
            separator == std::string::npos ? std::string::npos
                                           : separator - start));
        if (token.empty()) {
            throw std::runtime_error(
                "empty limb collider purpose token: " + value);
        }
        flags |= skeleton_collision_purpose_token_from_yaml(token);
        if (separator == std::string::npos) {
            break;
        }
        start = separator + 1;
    }
    // Carried by a bone whatever else it is, so the runtime can tell limbs from
    // root-anchored colliders without consulting the bone index.
    return flags | KernelColliderPurpose_Limb;
}

std::uint8_t skeleton_collider_shape_from_yaml(const YAML::Node& node) {
    if (!node) {
        return KernelColliderShapeType_OrientedBox;
    }
    const std::string value = node.as<std::string>();
    if (value == "oriented_box" || value == "box") {
        return KernelColliderShapeType_OrientedBox;
    }
    if (value == "sphere") {
        return KernelColliderShapeType_Sphere;
    }
    throw std::runtime_error("unsupported limb collider shape: " + value);
}

KernelVec4 collider_shape_params_from_yaml(
    std::uint8_t shape_type,
    const YAML::Node& node) {
    if (shape_type == KernelColliderShapeType_Aabb ||
        shape_type == KernelColliderShapeType_OrientedBox) {
        return KernelVec4{
            node["half_extents"]["x"].as<float>(),
            node["half_extents"]["y"].as<float>(),
            node["half_extents"]["z"].as<float>(),
            0.0f,
        };
    }
    if (shape_type == KernelColliderShapeType_Sphere) {
        return KernelVec4{
            node["radius"].as<float>(),
            0.0f,
            0.0f,
            0.0f,
        };
    }
    if (shape_type == KernelColliderShapeType_Segment) {
        // A weapon segment's two endpoints are computed at fire time from the
        // shooter's muzzle, aim, and the weapon's max_range, so the template
        // has no reach of its own to declare -- it used to carry a `length`
        // that duplicated max_range and was never read. `radius` stays: a
        // segment with thickness is a real shape the query could honour.
        return KernelVec4{
            0.0f,
            node["radius"] ? node["radius"].as<float>() : 0.0f,
            0.0f,
            0.0f,
        };
    }
    if (shape_type == KernelColliderShapeType_Cone) {
        return KernelVec4{
            node["range"].as<float>(),
            node["fov_degrees"].as<float>(),
            0.0f,
            0.0f,
        };
    }
    if (shape_type == KernelColliderShapeType_Capsule ||
        shape_type == KernelColliderShapeType_Cylinder) {
        return KernelVec4{
            node["half_height"].as<float>(),
            node["radius"].as<float>(),
            0.0f,
            0.0f,
        };
    }
    return KernelVec4{};
}

// The keys a shape reads. Anything else authored on it would be silently
// dropped -- a sphere's half_extents, a box's radius -- and a number that
// looks like it sizes something but does not is how a tornado's height was
// once authored where nothing read it. So it is refused instead.
void reject_keys_the_shape_does_not_read(
    std::uint8_t shape_type,
    const YAML::Node& node,
    const std::string& file) {
    std::vector<std::string> read;
    switch (shape_type) {
        case KernelColliderShapeType_Aabb:
        case KernelColliderShapeType_OrientedBox:
            read = {"center", "half_extents"};
            break;
        case KernelColliderShapeType_Sphere:
            read = {"center", "radius"};
            break;
        case KernelColliderShapeType_Segment:
            read = {"radius"};
            break;
        case KernelColliderShapeType_Cone:
            read = {"center", "range", "fov_degrees"};
            break;
        case KernelColliderShapeType_Capsule:
            read = {"center", "half_height", "radius"};
            break;
        case KernelColliderShapeType_Cylinder:
            // Centred on whatever carries it: an area effect's overlap is
            // centred on the field, so an offset would be a second answer.
            read = {"half_height", "radius"};
            break;
        default:
            break;
    }
    for (const char* key :
         {"center", "half_extents", "half_height", "radius", "range", "fov_degrees"}) {
        if (node[key] &&
            std::find(read.begin(), read.end(), key) == read.end()) {
            throw std::runtime_error(
                std::string("collider shape ") + node["shape"].as<std::string>() +
                " does not read `" + key + "`: " + file);
        }
    }
}

void apply_default_non_weapon_config(GameServerGameplayConfig* config);
void apply_catalog_player_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config);
void apply_catalog_scene_props_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config,
    const std::string& path,
    std::uint32_t source_kind);
void apply_catalog_director_preload_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config);
void apply_catalog_patrol_config(
    const GameplayConfigSource& source,
    const std::string& base_path,
    const YAML::Node& document,
    GameServerGameplayConfig* config,
    const std::string& path);
MapConfig map_config_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind);
void apply_catalog_world_rule_config(GameServerGameplayConfig* config);
void resolve_agent_skills(GameServerGameplayConfig* config);
void resolve_boss_phases(GameServerGameplayConfig* config);
void resolve_terminals_and_targets(GameServerGameplayConfig* config);
void resolve_riding(GameServerGameplayConfig* config);
BossPhasesConfig boss_phases_from_yaml(const YAML::Node& node, const std::string& name);
void apply_catalog_population_budget_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config,
    const std::string& path,
    std::uint32_t source_kind);
void apply_catalog_spawner_config(
    GameServerGameplayConfig* config,
    const std::string& path,
    std::uint32_t source_kind);
SpawnerConfig spawner_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_id);

// target_source / on_target_lost / repath_ticks, wherever a hunter is tuned:
// a template's behaviors.hunter, or a spawn source's behavior block.
void hunter_tuning_from_yaml(
    const YAML::Node& node,
    const std::string& where,
    AgentHunterTuning* hunter) {
    if (node["target_source"]) {
        const std::string source = node["target_source"].as<std::string>();
        if (source == "nearest_hostile") {
            hunter->target_source = HunterTargetSource::kNearestHostile;
        } else if (source == "inherited") {
            hunter->target_source = HunterTargetSource::kInherited;
        } else {
            throw std::runtime_error(where + " hunter target_source is unsupported: " + source);
        }
    }
    if (node["on_target_lost"]) {
        const std::string lost = node["on_target_lost"].as<std::string>();
        if (lost == "nearest_hostile") {
            hunter->on_target_lost = HunterOnTargetLost::kNearestHostile;
        } else if (lost == "guard") {
            hunter->on_target_lost = HunterOnTargetLost::kGuard;
        } else {
            throw std::runtime_error(where + " hunter on_target_lost is unsupported: " + lost);
        }
    }
    if (node["repath_ticks"]) {
        hunter->repath_ticks = node["repath_ticks"].as<std::uint32_t>();
        if (hunter->repath_ticks == 0u) {
            throw std::runtime_error(where + " hunter repath_ticks must be positive");
        }
    }
}

// A spawn source's `behavior:` block (plan D1; names from
// docs/AI_BEHAVIOR_PLAN.md B8): `type` picks the role its agents run as
// instead of their template's default; `route`, where the source allows one,
// is waypoints in the source's own frame (world space on a spawn_group,
// offsets from the spawn point on a world rule). A route makes them patrol,
// with or without `type: patrol`, and a patrol needs one. Whether the role
// suits the template it spawns is checked once every template is known, in
// validate_gameplay_config.
AgentControllerSpec controller_spec_from_yaml(
    const YAML::Node& node,
    bool allow_route,
    const std::string& where,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_kind,
    std::uint32_t template_id) {
    AgentControllerSpec spec;
    if (!node) {
        return spec;
    }
    if (allow_route) {
        reject_unknown_keys(
            node, {"type", "route", "target_source", "on_target_lost", "repath_ticks"},
            path, source_kind, template_kind, template_id);
    } else {
        reject_unknown_keys(
            node, {"type", "target_source", "on_target_lost", "repath_ticks"},
            path, source_kind, template_kind, template_id);
    }
    if (node["type"]) {
        const std::string type = node["type"].as<std::string>();
        if (type == "sentry") {
            spec.role = AgentControllerRole::kSentry;
        } else if (type == "guard") {
            spec.role = AgentControllerRole::kGuard;
        } else if (type == "patrol") {
            spec.role = AgentControllerRole::kPatrol;
        } else if (type == "squad") {
            throw std::runtime_error(
                where + " behavior.type squad: only a patrol template's squad "
                "makes squad members");
        } else if (type == "hunter") {
            spec.role = AgentControllerRole::kHunter;
        } else if (type == "lock_target") {
            throw std::runtime_error(
                where + " behavior.type lock_target: a spawn source has no target "
                "to give it; set_behavior makes one");
        } else if (type == "follow") {
            throw std::runtime_error(
                where + " behavior.type follow: a spawn source has no owner to give "
                "it; a template defaults to it, and follows its summoner");
        } else if (type == "garrison") {
            throw std::runtime_error(
                where + " behavior.type garrison was renamed (AI behavior plan B8): "
                "guard, or patrol with a route");
        } else {
            throw std::runtime_error(
                where + " behavior.type is unsupported: " + type);
        }
    }
    if (node["target_source"] || node["on_target_lost"] || node["repath_ticks"]) {
        if (spec.role != AgentControllerRole::kHunter) {
            throw std::runtime_error(
                where + " behavior target_source / on_target_lost / repath_ticks "
                "need type: hunter");
        }
        spec.has_hunter = true;
        hunter_tuning_from_yaml(node, where + " behavior", &spec.hunter);
    }
    if (const YAML::Node route = node["route"]) {
        if (!route.IsSequence() || route.size() < 2u) {
            throw std::runtime_error(
                where + " behavior.route needs at least two waypoints");
        }
        for (const YAML::Node& waypoint : route) {
            const KernelVec3 point = vec3_from_yaml(waypoint);
            if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
                !std::isfinite(point.z)) {
                throw std::runtime_error(
                    where + " behavior.route has an invalid waypoint");
            }
            spec.route.push_back(point);
        }
        if (spec.role == AgentControllerRole::kNone) {
            spec.role = AgentControllerRole::kPatrol;
        } else if (spec.role != AgentControllerRole::kPatrol) {
            throw std::runtime_error(where + " behavior.route needs type patrol");
        }
    }
    if (spec.role == AgentControllerRole::kPatrol && spec.route.empty()) {
        throw std::runtime_error(where + " behavior.type patrol needs a route");
    }
    return spec;
}
std::uint32_t collider_template_id_from_ref(
    const YAML::Node& node,
    const ColliderCatalogConfig& colliders);

ColliderCatalogConfig load_collider_catalog_from_source(
    const GameplayConfigSource& source,
    const std::string& directory) {
    ColliderCatalogConfig colliders;
    std::unordered_map<std::string, std::uint32_t> template_ids;
    std::unordered_map<std::uint32_t, std::string> template_names_by_id;
    const std::vector<std::string> files = source.list_yaml_files(directory);
    for (const std::string& file : files) {
        const YAML::Node node = source.load_yaml(file);
        reject_unknown_keys(
            node,
            {
                "id",
                "name",
                "shape",
                "center",
                "half_extents",
                "half_height",
                "radius",
                "range",
                "fov_degrees",
                "lifetime_ticks",
                "purpose",
                "layer",
            },
            file,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_COLLIDER);
        ColliderTemplateConfig collider_template;
        collider_template.name = node["name"].as<std::string>();
        KernelColliderTemplateDefinition& definition =
            collider_template.definition;
        definition.struct_size = sizeof(KernelColliderTemplateDefinition);
        definition.template_id = node["id"].as<std::uint32_t>();
        definition.shape_type = collider_shape_type_from_yaml(node["shape"]);
        reject_keys_the_shape_does_not_read(definition.shape_type, node, file);
        definition.center =
            node["center"] ? vec3_from_yaml(node["center"]) : KernelVec3{};
        definition.shape_params =
            collider_shape_params_from_yaml(definition.shape_type, node);
        definition.lifetime_ticks =
            node["lifetime_ticks"] ? node["lifetime_ticks"].as<std::uint32_t>() : 0u;
        definition.purpose_flags = collider_purpose_from_yaml(node["purpose"]);
        definition.layer_mask = collider_layer_from_yaml(node["layer"]);
        if (template_ids.contains(collider_template.name)) {
            throw std::runtime_error(
                "duplicate collider template name: " + collider_template.name);
        }
        if (template_names_by_id.contains(definition.template_id)) {
            throw DataLoadError(
                KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_TEMPLATE_ID,
                "duplicate collider template id: " +
                    std::to_string(definition.template_id),
                file,
                "id",
                source.source_kind(),
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_COLLIDER,
                definition.template_id);
        }
        template_ids[collider_template.name] = definition.template_id;
        template_names_by_id[definition.template_id] = collider_template.name;
        colliders.templates.push_back(collider_template);
    }
    if (colliders.templates.empty()) {
        throw std::runtime_error(
            "collider template directory is empty: " + directory);
    }
    std::sort(
        colliders.templates.begin(),
        colliders.templates.end(),
        [](const ColliderTemplateConfig& lhs,
           const ColliderTemplateConfig& rhs) {
            return lhs.definition.template_id < rhs.definition.template_id;
        });
    return colliders;
}

ActorTemplateConfig default_player_actor_template() {
    ActorTemplateConfig actor_template;
    actor_template.actor_template_id = 1;
    actor_template.name = "player";
    actor_template.entity_type = kEntityTypeActor;
    actor_template.actor_type = kActorTypePlayer;
    actor_template.collider_template_id = 1;
    actor_template.health = EntityHealthDefinition{100, 100};
    actor_template.hitbox_center = KernelVec3{0.0f, 0.9f, 0.0f};
    actor_template.hitbox_half_extents = KernelVec3{0.35f, 0.9f, 0.35f};
    actor_template.move_speed_meters_per_second = 5.0f;
    actor_template.movement_controller_type = KernelMovementControllerType_Character;
    actor_template.movement_collider_template_id = 10;
    actor_template.weapon_ids[0] = kWeaponIceLance;
    actor_template.weapon_ids[1] = kWeaponShotgunning;
    actor_template.weapon_slot_count = 2;
    actor_template.active_weapon_slot = 0;
    actor_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    actor_template.vision.camp = KernelAgentCamp_PlayerSide;
    return actor_template;
}

ActorTemplateConfig default_sentry_actor_template() {
    ActorTemplateConfig actor_template;
    actor_template.actor_template_id = 2;
    actor_template.name = "sentry_grunt";
    actor_template.entity_type = kEntityTypeActor;
    actor_template.actor_type = kActorTypeAgent;
    actor_template.collider_template_id = 2;
    actor_template.health =
        EntityHealthDefinition{kAgentInitialHp, kAgentInitialHp};
    actor_template.hitbox_center = KernelVec3{0.0f, 0.8f, 0.0f};
    actor_template.hitbox_half_extents = KernelVec3{0.4f, 0.8f, 0.4f};
    actor_template.move_speed_meters_per_second = 2.5f;
    actor_template.movement_controller_type = KernelMovementControllerType_Grounded;
    actor_template.movement_collider_template_id = 11;
    actor_template.weapon_ids[0] = kAgentSpammerWeaponId;
    actor_template.weapon_slot_count = 1;
    actor_template.active_weapon_slot = 0;
    actor_template.animation_idle = 0;
    actor_template.animation_chasing = 0;
    actor_template.sentry.weapon_id = active_weapon_id(actor_template);
    actor_template.sentry.animation_idle = actor_template.animation_idle;
    actor_template.sentry.animation_attack = actor_template.animation_chasing;
    actor_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    actor_template.vision.camp = KernelAgentCamp_EnemySide;
    actor_template.vision.vision_collider_template_id = 9;
    actor_template.vision.max_visible_hostiles = KERNEL_MAX_VISIBLE_HOSTILES;
    actor_template.vision.max_visible_allies = KERNEL_MAX_VISIBLE_ALLIES;
    actor_template.vision.max_visible_neutrals = KERNEL_MAX_VISIBLE_NEUTRALS;
    actor_template.vision.local_forward = KernelVec3{-1.0f, 0.0f, 0.0f};
    actor_template.ai_controller_type = KernelAiControllerType_Sentry;
    actor_template.ai_tick_interval = 1;
    return actor_template;
}

void apply_default_actor_templates(GameServerGameplayConfig* config) {
    config->actor_templates.clear();
    config->actor_templates.push_back(default_player_actor_template());
    config->actor_templates.push_back(default_sentry_actor_template());
    config->entity_templates = config->actor_templates;
    config->player.actor_template_id = 1;
}

std::uint16_t sentry_animation_from_yaml(
    const YAML::Node& node,
    const ActorTemplateConfig& actor_template,
    const std::string& field) {
    const std::string animation_ref = node.as<std::string>();
    if (animation_ref == "idle") {
        return actor_template.animation_idle;
    }
    if (animation_ref == "chasing") {
        return actor_template.animation_chasing;
    }
    try {
        return node.as<std::uint16_t>();
    } catch (const std::exception&) {
        throw std::runtime_error("unsupported sentry " + field + ": " + animation_ref);
    }
}

bool actor_template_has_weapon(
    const ActorTemplateConfig& actor_template,
    std::uint8_t weapon_id) {
    for (std::uint8_t slot = 0; slot < actor_template.weapon_slot_count; ++slot) {
        if (actor_template.weapon_ids[slot] == weapon_id) {
            return true;
        }
    }
    return false;
}

// The `ai:` block's own keys (docs/AI_CONTROLLER_PLAN.md §6.1, renamed by
// docs/AI_BEHAVIOR_PLAN.md B8): the role, and the checks that tie it to
// locomotion and behaviors. perception, locomotion and behaviors.squad are
// read by the parsers below. An entity
// that is not an agent may still say `controller: director`; the agent keys
// that went with `controller:` (sentry / chaser / patrol) are refused with a
// pointer to what replaced them.
void ai_role_from_yaml(
    const YAML::Node& ai,
    ActorTemplateConfig* actor_template,
    const std::string& path,
    std::uint32_t source_kind) {
    const auto reject = [&](const YAML::Node& node,
                            std::initializer_list<const char*> keys) {
        reject_unknown_keys(
            node,
            keys,
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template->actor_template_id);
    };
    const auto fail = [&](const std::string& what) {
        throw std::runtime_error(
            "actor template ai " + what + ": " + actor_template->name);
    };
    if (ai["controller"] &&
        ai["controller"].as<std::string>() == "director") {
        reject(ai, {"controller", "profile", "tick_interval"});
        actor_template->ai_controller_type = kAiControllerTypeDirector;
    } else {
        for (const char* legacy_key : {"controller", "sentry", "chaser", "patrol"}) {
            if (ai[legacy_key]) {
                fail(std::string(legacy_key) +
                     " was replaced (AI plan P1d): controller -> "
                     "default_controller, sentry -> perception, chaser -> "
                     "locomotion, patrol -> behaviors.squad");
            }
        }
        for (const char* renamed_key : {"default_controller", "controllers"}) {
            if (ai[renamed_key]) {
                fail(std::string(renamed_key) +
                     " was renamed (AI behavior plan B8): default_controller -> "
                     "default_behavior, controllers -> behaviors");
            }
        }
        reject(ai, {
            "default_behavior",
            "profile",
            "tick_interval",
            "perception",
            "locomotion",
            "behaviors",
            "skills",
            "remote_command",
            "summon",
        });
        if (const YAML::Node summon = ai["summon"]) {
            // A summon is a player's (docs/SUMMON_FOLLOW_PLAN.md Q5).
            if (actor_template->vision.camp != KernelAgentCamp_PlayerSide) {
                fail("summon is only for a player_side template");
            }
            reject(summon, {"max_per_owner"});
            if (!summon["max_per_owner"]) {
                fail("summon requires max_per_owner");
            }
            actor_template->summon_max_per_owner = summon["max_per_owner"].as<std::uint32_t>();
            if (actor_template->summon_max_per_owner == 0u) {
                fail("summon max_per_owner must be at least 1");
            }
        }
        if (const YAML::Node remote = ai["remote_command"]) {
            // Only what a player can command takes commands (B13).
            if (actor_template->vision.camp != KernelAgentCamp_PlayerSide) {
                fail("remote_command is only for a player_side template");
            }
            reject(remote, {"min_switch_interval_ticks"});
            if (remote["min_switch_interval_ticks"]) {
                actor_template->remote_command_min_switch_interval_ticks =
                    remote["min_switch_interval_ticks"].as<std::uint32_t>();
            }
        }
        if (!ai["default_behavior"]) {
            fail("requires default_behavior");
        }
        const std::string behavior = ai["default_behavior"].as<std::string>();
        if (behavior == "sentry") {
            actor_template->default_controller_role = AgentControllerRole::kSentry;
        } else if (behavior == "guard") {
            actor_template->default_controller_role = AgentControllerRole::kGuard;
        } else if (behavior == "squad") {
            actor_template->default_controller_role = AgentControllerRole::kSquad;
        } else if (behavior == "hunter") {
            actor_template->default_controller_role = AgentControllerRole::kHunter;
        } else if (behavior == "patrol") {
            fail("default_behavior patrol: a template has no route; default to "
                 "guard and give the route where it is spawned");
        } else if (behavior == "lock_target") {
            fail("default_behavior lock_target: a template has no target; "
                 "set_behavior makes one");
        } else if (behavior == "follow") {
            // It follows the player whose peer it carries -- its summoner's.
            if (actor_template->vision.camp != KernelAgentCamp_PlayerSide) {
                fail("default_behavior follow is only for a player_side template");
            }
            actor_template->default_controller_role = AgentControllerRole::kFollow;
        } else if (behavior == "garrison") {
            fail("default_behavior garrison was renamed (AI behavior plan B8): guard");
        } else {
            fail("default_behavior is unsupported: " + behavior);
        }
        const bool sentry =
            actor_template->default_controller_role == AgentControllerRole::kSentry;
        actor_template->ai_controller_type =
            sentry ? KernelAiControllerType_Sentry : KernelAiControllerType_Chaser;

        actor_template->ai_stationary = sentry;
        if (const YAML::Node locomotion = ai["locomotion"]) {
            if (locomotion["stationary"]) {
                actor_template->ai_stationary = locomotion["stationary"].as<bool>();
            }
            if (sentry) {
                for (const auto& entry : locomotion) {
                    const std::string key = entry.first.as<std::string>();
                    if (key != "stationary") {
                        fail("sentry is stationary and takes no locomotion." + key);
                    }
                }
            }
        }
        if (actor_template->ai_stationary != sentry) {
            fail(sentry ? "sentry must be stationary"
                        : "only a sentry may be stationary");
        }
        if (const YAML::Node behaviors = ai["behaviors"]) {
            if (sentry) {
                fail("sentry takes no behaviors block");
            }
            reject(behaviors, {"squad", "guard", "patrol", "hunter", "lock_target", "follow"});
            if (const YAML::Node follow = behaviors["follow"]) {
                reject(follow, {"stop_meters", "resume_meters", "leash_meters", "repath_ticks"});
                AgentFollowTuning& tuning = actor_template->follow;
                if (follow["stop_meters"]) tuning.stop_meters = follow["stop_meters"].as<float>();
                if (follow["resume_meters"]) {
                    tuning.resume_meters = follow["resume_meters"].as<float>();
                }
                if (follow["leash_meters"]) {
                    tuning.leash.leash_meters = follow["leash_meters"].as<float>();
                }
                if (follow["repath_ticks"]) {
                    tuning.repath_ticks = follow["repath_ticks"].as<std::uint32_t>();
                }
                // It walks back from the leash to where it would set off again.
                tuning.leash.leash_resume_meters = tuning.resume_meters;
                if (!std::isfinite(tuning.stop_meters) || !std::isfinite(tuning.resume_meters) ||
                    !std::isfinite(tuning.leash.leash_meters) || tuning.stop_meters <= 0.0f ||
                    tuning.resume_meters <= tuning.stop_meters ||
                    tuning.leash.leash_meters <= tuning.resume_meters ||
                    tuning.repath_ticks == 0u) {
                    fail("behaviors.follow needs 0 < stop_meters < resume_meters < "
                         "leash_meters and repath_ticks of at least 1");
                }
            }
            if (const YAML::Node lock = behaviors["lock_target"]) {
                reject(lock, {"on_target_lost", "give_up_ticks", "repath_ticks",
                              "target_relations"});
                AgentLockTargetTuning& tuning = actor_template->lock_target;
                if (lock["on_target_lost"]) {
                    const std::string lost = lock["on_target_lost"].as<std::string>();
                    if (lost == "guard") {
                        tuning.on_target_lost = LockTargetOnLost::kGuard;
                    } else if (lost == "hunter") {
                        tuning.on_target_lost = LockTargetOnLost::kHunter;
                    } else {
                        fail("behaviors.lock_target on_target_lost is unsupported: " + lost);
                    }
                }
                if (lock["give_up_ticks"]) {
                    tuning.give_up_ticks = lock["give_up_ticks"].as<std::uint32_t>();
                }
                if (lock["repath_ticks"]) {
                    tuning.repath_ticks = lock["repath_ticks"].as<std::uint32_t>();
                    if (tuning.repath_ticks == 0u) {
                        fail("behaviors.lock_target repath_ticks must be positive");
                    }
                }
                if (const YAML::Node relations = lock["target_relations"]) {
                    // Hostile only this round (B9); the list is the format the
                    // other relations will join.
                    if (!relations.IsSequence() || relations.size() == 0u) {
                        fail("behaviors.lock_target target_relations must be a "
                             "non-empty list");
                    }
                    tuning.target_relations = 0u;
                    for (const YAML::Node& relation : relations) {
                        const std::string name = relation.as<std::string>();
                        if (name != "hostile") {
                            fail("behaviors.lock_target target_relations: only "
                                 "hostile is supported, not " + name);
                        }
                        tuning.target_relations |= kLockTargetRelationHostile;
                    }
                }
            }
            if (const YAML::Node hunter = behaviors["hunter"]) {
                reject(hunter, {"target_source", "on_target_lost", "repath_ticks"});
                hunter_tuning_from_yaml(hunter, "actor template " + actor_template->name,
                                        &actor_template->hunter);
            }
            const auto leash_from_yaml = [&](const char* key, AgentLeashTuning* leash) {
                const YAML::Node node = behaviors[key];
                if (!node) {
                    return;
                }
                reject(node, {"leash_meters", "leash_resume_meters"});
                if (node["leash_meters"]) {
                    leash->leash_meters = node["leash_meters"].as<float>();
                }
                if (node["leash_resume_meters"]) {
                    leash->leash_resume_meters = node["leash_resume_meters"].as<float>();
                }
                if (!std::isfinite(leash->leash_meters) ||
                    !std::isfinite(leash->leash_resume_meters) ||
                    leash->leash_meters < 0.0f || leash->leash_resume_meters < 0.0f ||
                    (leash->leash_meters > 0.0f &&
                     leash->leash_resume_meters >= leash->leash_meters)) {
                    fail(std::string("behaviors.") + key +
                         " leash must be non-negative with leash_resume_meters "
                         "below leash_meters");
                }
            };
            leash_from_yaml("guard", &actor_template->guard);
            leash_from_yaml("patrol", &actor_template->patrol);
        }
    }
    if (const YAML::Node skills = ai["skills"]) {
        if (!skills.IsSequence() || skills.size() == 0u ||
            skills.size() > kMaxAgentSkills) {
            fail("skills must list 1 to " + std::to_string(kMaxAgentSkills) + " skills");
        }
        for (const YAML::Node& node : skills) {
            reject(node, {"use", "when", "cooldown_ticks", "weight", "once", "shared",
                          "spread", "shots", "rooted", "turn_lock_ticks"});
            const YAML::Node use = node["use"];
            if (!use || !use["type"] || !use["value"]) {
                fail("skill requires use: {type, value}");
            }
            reject(use, {"type", "value"});
            AgentSkillConfig skill;
            const std::string type = use["type"].as<std::string>();
            if (type == "weapon") {
                skill.type = AgentSkillType::kWeapon;
                skill.weapon_id = use["value"].as<std::uint32_t>();
            } else if (type == "sp_attack") {
                skill.type = AgentSkillType::kSpAttack;
                skill.sp_attack_ref = use["value"].as<std::string>();
            } else if (type == "item") {
                skill.type = AgentSkillType::kItem;
                skill.item_ref = use["value"].as<std::string>();
            } else {
                fail("skill type is unsupported: " + type);
            }
            const auto state_named = [&](const YAML::Node& value) {
                const std::string name = value.as<std::string>();
                if (name == "idle") return AgentSentryState::kIdle;
                if (name == "alert") return AgentSentryState::kAlert;
                if (name == "chasing") return AgentSentryState::kChasing;
                if (name == "attack") return AgentSentryState::kAttack;
                if (name == "search") return AgentSentryState::kSearch;
                if (name == "return") return AgentSentryState::kReturn;
                fail("skill when names an unknown state: " + name);
                return AgentSentryState::kIdle;
            };
            if (const YAML::Node when = node["when"]) {
                // One set of conditions for every skill type (W5b); a band
                // needs a target, which an item used on oneself has not.
                if (skill.type == AgentSkillType::kItem) {
                    reject(when, {"state", "on_state_enter", "on_spawn", "on_damaged",
                                  "hp_below", "missing_status", "status"});
                } else {
                    reject(when, {"range_meters", "state", "on_state_enter", "on_spawn",
                                  "on_damaged", "hp_below", "missing_status", "status"});
                }
                if (const YAML::Node range = when["range_meters"]) {
                    reject(range, {"min", "max"});
                    if (range["min"]) skill.range_min_meters = range["min"].as<float>();
                    if (range["max"]) skill.range_max_meters = range["max"].as<float>();
                }
                if (when["state"]) {
                    skill.when.has_when_state = true;
                    skill.when.when_state = state_named(when["state"]);
                }
                if (when["on_state_enter"]) {
                    skill.when.has_on_state_enter = true;
                    skill.when.on_state_enter = state_named(when["on_state_enter"]);
                }
                if (when["on_spawn"]) skill.when.on_spawn = when["on_spawn"].as<bool>();
                if (when["on_damaged"]) skill.when.on_damaged = when["on_damaged"].as<bool>();
                if (when["hp_below"]) {
                    skill.when.hp_below = when["hp_below"].as<float>();
                    if (!(skill.when.hp_below > 0.0f && skill.when.hp_below <= 1.0f)) {
                        fail("skill when.hp_below must be a share of health in (0, 1]");
                    }
                }
                if (when["missing_status"]) {
                    skill.when.missing_status_ref = when["missing_status"].as<std::string>();
                }
                if (when["status"]) {
                    skill.when.status_ref = when["status"].as<std::string>();
                }
                if (!skill.when.status_ref.empty() && skill.when.status_ref == skill.when.missing_status_ref) {
                    fail("skill when.status and when.missing_status name the same status");
                }
            }
            if ((node["spread"] || node["shots"]) && skill.type != AgentSkillType::kWeapon) {
                fail("only a weapon skill may spread or count its shots");
            }
            if (node["spread"]) skill.spread = node["spread"].as<bool>();
            if (node["rooted"]) skill.rooted = node["rooted"].as<bool>();
            if (node["turn_lock_ticks"]) {
                skill.turn_lock_ticks = node["turn_lock_ticks"].as<std::uint32_t>();
            }
            if (skill.rooted && skill.type != AgentSkillType::kWeapon) {
                fail("only a weapon skill may be rooted");
            }
            if (skill.turn_lock_ticks != 0u && !skill.rooted) {
                fail("skill turn_lock_ticks needs rooted: true");
            }
            if (const YAML::Node shots = node["shots"]) {
                reject(shots, {"base", "per_player", "max"});
                if (!shots["base"] || !shots["max"]) {
                    fail("skill shots needs base and max");
                }
                skill.shots_base = shots["base"].as<std::uint32_t>();
                if (shots["per_player"]) {
                    skill.shots_per_player = shots["per_player"].as<std::uint32_t>();
                }
                skill.shots_max = shots["max"].as<std::uint32_t>();
                // Base 0 is one shot per player: there is always one counted.
                if (skill.shots_base + skill.shots_per_player == 0u ||
                    skill.shots_max == 0u || skill.shots_max < skill.shots_base) {
                    fail("skill shots needs base or per_player above 0, and base <= max");
                }
            }
            if (const YAML::Node shared = node["shared"]) {
                reject(shared, {"group", "max_active", "cooldown_ticks"});
                if (!shared["group"] || !shared["max_active"] || !shared["cooldown_ticks"]) {
                    fail("skill shared needs group, max_active and cooldown_ticks");
                }
                skill.when.shared_group = shared["group"].as<std::string>();
                skill.when.shared_max_active = shared["max_active"].as<std::uint32_t>();
                skill.when.shared_cooldown_ticks = shared["cooldown_ticks"].as<std::uint32_t>();
                if (skill.when.shared_group.empty() || skill.when.shared_max_active == 0u ||
                    skill.when.shared_cooldown_ticks == 0u) {
                    fail("skill shared needs a group name, max_active > 0 and "
                         "cooldown_ticks > 0");
                }
            }
            if (const YAML::Node cooldown = node["cooldown_ticks"]) {
                if (cooldown.IsMap()) {
                    reject(cooldown, {"min", "max"});
                    if (!cooldown["min"] || !cooldown["max"]) {
                        fail("cooldown_ticks as a range needs both min and max");
                    }
                    skill.cooldown_ticks = cooldown["min"].as<std::uint32_t>();
                    skill.cooldown_max_ticks = cooldown["max"].as<std::uint32_t>();
                    if (skill.cooldown_max_ticks < skill.cooldown_ticks) {
                        fail("cooldown_ticks max below its min");
                    }
                } else {
                    skill.cooldown_ticks = cooldown.as<std::uint32_t>();
                }
            }
            if (node["weight"]) {
                skill.weight = node["weight"].as<std::uint32_t>();
            }
            if (node["once"]) {
                skill.when.once = node["once"].as<bool>();
            }
            if (skill.type == AgentSkillType::kItem) {
                const bool event = skill.when.has_event();
                const bool any = event || skill.when.has_continuous();
                if (!any) {
                    fail("item skill " + skill.item_ref + " needs a when: it would be used "
                         "every tick");
                }
                // Only a continuous condition: it holds tick after tick, so
                // something has to stop it being used on every one of them.
                if (!event && skill.cooldown_ticks == 0u && !skill.when.once &&
                    skill.when.missing_status_ref.empty()) {
                    fail("item skill " + skill.item_ref + " holds every tick: give it a "
                         "cooldown_ticks, once, or a missing_status");
                }
            }
            if (!std::isfinite(skill.range_min_meters) ||
                !std::isfinite(skill.range_max_meters) || skill.range_min_meters < 0.0f ||
                skill.range_max_meters < 0.0f ||
                (skill.range_max_meters > 0.0f &&
                 skill.range_max_meters <= skill.range_min_meters) ||
                skill.weight == 0u) {
                fail("skill range must be 0 <= min < max (max 0 = no limit) and "
                     "weight positive");
            }
            actor_template->skills.push_back(std::move(skill));
        }
    }
    if (ai["tick_interval"]) {
        actor_template->ai_tick_interval = ai["tick_interval"].as<std::uint32_t>();
    }
}

AgentSentryConfig sentry_config_from_yaml(
    const YAML::Node& node,
    const ActorTemplateConfig& actor_template,
    const WeaponCatalogConfig& weapons,
    const std::string& path,
    std::uint32_t source_kind) {
    AgentSentryConfig sentry = actor_template.sentry;
    sentry.move_speed_meters_per_second =
        actor_template.move_speed_meters_per_second;
    sentry.sprint_speed_meters_per_second =
        actor_template.movement_sprint_speed_meters_per_second;
    sentry.weapon_id = active_weapon_id(actor_template);
    sentry.animation_idle = actor_template.animation_idle;
    sentry.animation_attack = actor_template.animation_chasing;

    const YAML::Node sentry_node = node ? node["perception"] : YAML::Node{};
    if (sentry_node) {
        if (sentry_node["weapon_id"]) {
            throw std::runtime_error(
                "actor template ai.perception weapon_id was replaced by weapon_slot "
                "(an index into weapon_slots): " + actor_template.name);
        }
        reject_unknown_keys(
            sentry_node,
            {
                "alert_ticks",
                "alert_on_damage_ticks",
                "forget_ticks",
                "ballistic_retry_cooldown_ticks",
                "idle_rotation_interval_ticks",
                "idle_rotation_degrees",
                "animation_idle",
                "animation_attack",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        if (sentry_node["alert_ticks"]) {
            sentry.alert_ticks = sentry_node["alert_ticks"].as<std::uint32_t>();
        }
        if (sentry_node["forget_ticks"]) {
            sentry.forget_ticks = sentry_node["forget_ticks"].as<std::uint32_t>();
        }
        if (sentry_node["alert_on_damage_ticks"]) {
            sentry.alert_on_damage_ticks =
                sentry_node["alert_on_damage_ticks"].as<std::uint32_t>();
        }
        if (sentry_node["ballistic_retry_cooldown_ticks"]) {
            sentry.ballistic_retry_cooldown_ticks =
                sentry_node["ballistic_retry_cooldown_ticks"]
                    .as<std::uint32_t>();
        }
        if (sentry_node["idle_rotation_interval_ticks"]) {
            sentry.patrol_rotation_interval_ticks =
                sentry_node["idle_rotation_interval_ticks"].as<std::uint32_t>();
        }
        if (const YAML::Node degrees = sentry_node["idle_rotation_degrees"]) {
            reject_unknown_keys(
                degrees,
                {"min", "max"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                actor_template.actor_template_id);
            if (degrees["min"]) {
                sentry.patrol_rotation_min_degrees = degrees["min"].as<float>();
            }
            if (degrees["max"]) {
                sentry.patrol_rotation_max_degrees = degrees["max"].as<float>();
            }
        }
        if (sentry_node["animation_idle"]) {
            sentry.animation_idle = sentry_animation_from_yaml(
                sentry_node["animation_idle"],
                actor_template,
                "animation_idle");
        }
        if (sentry_node["animation_attack"]) {
            sentry.animation_attack = sentry_animation_from_yaml(
                sentry_node["animation_attack"],
                actor_template,
                "animation_attack");
        }
    }
    return sentry;
}

AgentSquadTuning squad_tuning_from_yaml(
    const YAML::Node& node,
    const ActorTemplateConfig& actor_template,
    const std::string& path,
    std::uint32_t source_kind) {
    AgentSquadTuning patrol = actor_template.squad;
    const YAML::Node patrol_node =
        node && node["behaviors"] ? node["behaviors"]["squad"] : YAML::Node{};
    if (!patrol_node) {
        return patrol;
    }
    reject_unknown_keys(
        patrol_node,
        {
            "slot_radius_meters",
            "input_magnitude",
            "leash_meters",
            "leash_in_sight_meters",
            "leash_resume_meters",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        actor_template.actor_template_id);
    if (patrol_node["slot_radius_meters"]) {
        patrol.slot_radius_meters =
            patrol_node["slot_radius_meters"].as<float>();
    }
    if (patrol_node["input_magnitude"]) {
        patrol.input_magnitude = patrol_node["input_magnitude"].as<float>();
    }
    if (patrol_node["leash_meters"]) {
        patrol.leash_meters = patrol_node["leash_meters"].as<float>();
    }
    if (patrol_node["leash_resume_meters"]) {
        patrol.leash_resume_meters =
            patrol_node["leash_resume_meters"].as<float>();
    }
    if (patrol_node["leash_in_sight_meters"]) {
        patrol.leash_in_sight_meters =
            patrol_node["leash_in_sight_meters"].as<float>();
        if (!std::isfinite(patrol.leash_in_sight_meters) ||
            patrol.leash_meters <= 0.0f ||
            patrol.leash_in_sight_meters < patrol.leash_meters) {
            throw std::runtime_error(
                "actor template ai.behaviors.squad leash_in_sight_meters needs a "
                "leash_meters and must not be below it: " + actor_template.name);
        }
    }
    return patrol;
}

// ai.locomotion.approach (playtest 2026-12-18 item 21).
void parse_approach(
    const YAML::Node& approach,
    const ActorTemplateConfig& actor_template,
    const std::string& path,
    std::uint32_t source_kind,
    AgentApproachTuning* out) {
    const auto refuse = [&](const std::string& what) {
        throw std::runtime_error(
            "actor template ai.locomotion.approach " + what + ": " + actor_template.name);
    };
    const auto keys = [&](const YAML::Node& node, std::initializer_list<const char*> allowed) {
        if (!node.IsMap()) refuse("blocks must be maps");
        reject_unknown_keys(
            node, allowed, path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
    };
    const auto positive = [&](const YAML::Node& node, const char* key, float* value) {
        if (!node[key]) return;
        *value = node[key].as<float>();
        if (!(*value > 0.0f)) refuse(std::string(key) + " must be above zero");
    };
    const auto float_range = [&](const YAML::Node& node, const char* key, float* min, float* max) {
        if (!node[key]) return;
        const YAML::Node range = node[key];
        if (!range.IsMap() || !range["min"] || !range["max"] || range.size() != 2u) {
            refuse(std::string("needs ") + key + ": {min, max}");
        }
        *min = range["min"].as<float>();
        *max = range["max"].as<float>();
        if (!(*min > 0.0f) || *max < *min) refuse(std::string(key) + " needs 0 < min <= max");
    };
    const auto tick_range = [&](const YAML::Node& node, const char* key,
                                std::uint32_t* min, std::uint32_t* max) {
        if (!node[key]) return;
        const YAML::Node range = node[key];
        if (!range.IsMap() || !range["min"] || !range["max"] || range.size() != 2u) {
            refuse(std::string("needs ") + key + ": {min, max}");
        }
        *min = range["min"].as<std::uint32_t>();
        *max = range["max"].as<std::uint32_t>();
        if (*max < *min) refuse(std::string(key) + " needs min <= max");
    };
    keys(approach, {"weights", "direct_within_meters", "sidestep", "flank"});
    const YAML::Node weights = approach["weights"];
    if (!weights) refuse("needs weights");
    keys(weights, {"direct", "sidestep", "flank"});
    if (weights["direct"]) out->weight_direct = weights["direct"].as<std::uint32_t>();
    if (weights["sidestep"]) out->weight_sidestep = weights["sidestep"].as<std::uint32_t>();
    if (weights["flank"]) out->weight_flank = weights["flank"].as<std::uint32_t>();
    if (out->weight_direct + out->weight_sidestep + out->weight_flank == 0u) {
        refuse("weights must not all be zero");
    }
    positive(approach, "direct_within_meters", &out->direct_within_meters);
    if (const YAML::Node sidestep = approach["sidestep"]) {
        keys(sidestep, {"distance_meters", "apex_meters", "within_meters", "aim_miss_meters",
                        "aim_degrees", "reaction_ticks", "chance", "cooldown_ticks",
                        "max_per_approach", "firing_grace_ticks"});
        AgentSidestepTuning& tuning = out->sidestep;
        float_range(sidestep, "distance_meters", &tuning.distance_min_meters,
                    &tuning.distance_max_meters);
        positive(sidestep, "apex_meters", &tuning.apex_meters);
        positive(sidestep, "within_meters", &tuning.within_meters);
        positive(sidestep, "aim_miss_meters", &tuning.aim_miss_meters);
        float_range(sidestep, "aim_degrees", &tuning.aim_min_degrees, &tuning.aim_max_degrees);
        if (tuning.aim_max_degrees >= 90.0f) refuse("aim_degrees must stay under 90");
        if (sidestep["reaction_ticks"]) {
            tuning.reaction_ticks = sidestep["reaction_ticks"].as<std::uint32_t>();
            if (tuning.reaction_ticks == 0u) refuse("reaction_ticks must be above zero");
        }
        if (sidestep["chance"]) {
            tuning.chance = sidestep["chance"].as<float>();
            if (!(tuning.chance > 0.0f && tuning.chance <= 1.0f)) {
                refuse("chance must be in (0, 1]");
            }
        }
        tick_range(sidestep, "cooldown_ticks", &tuning.cooldown_ticks,
                   &tuning.cooldown_max_ticks);
        if (sidestep["max_per_approach"]) {
            tuning.max_per_approach = sidestep["max_per_approach"].as<std::uint32_t>();
        }
        if (sidestep["firing_grace_ticks"]) {
            tuning.firing_grace_ticks = sidestep["firing_grace_ticks"].as<std::uint32_t>();
            if (tuning.firing_grace_ticks > FiringPlayerTracker::kKeepTicks) {
                refuse("firing_grace_ticks must be at most " +
                       std::to_string(FiringPlayerTracker::kKeepTicks));
            }
        }
    } else if (out->weight_sidestep > 0u) {
        refuse("weights.sidestep needs a sidestep block");
    }
    if (const YAML::Node flank = approach["flank"]) {
        keys(flank, {"radius_meters", "angle_degrees", "arrive_meters"});
        AgentFlankTuning& tuning = out->flank;
        positive(flank, "radius_meters", &tuning.radius_meters);
        float_range(flank, "angle_degrees", &tuning.angle_min_degrees, &tuning.angle_max_degrees);
        if (tuning.angle_max_degrees > 180.0f) refuse("angle_degrees must stay at most 180");
        positive(flank, "arrive_meters", &tuning.arrive_meters);
    } else if (out->weight_flank > 0u) {
        refuse("weights.flank needs a flank block");
    }
    if (out->weight_flank > 0u && !(out->flank.radius_meters > out->direct_within_meters)) {
        refuse("flank.radius_meters must lie past direct_within_meters");
    }
}

AgentChaseTuning chaser_config_from_yaml(
    const YAML::Node& node,
    const ActorTemplateConfig& actor_template,
    const std::string& path,
    std::uint32_t source_kind) {
    AgentChaseTuning chaser = actor_template.chaser;
    const YAML::Node chaser_node = node ? node["locomotion"] : YAML::Node{};
    if (!chaser_node) {
        return chaser;
    }
    for (const char* moved : {"attack_range_meters", "leap", "charge"}) {
        if (chaser_node[moved]) {
            throw std::runtime_error(
                std::string("actor template ai.locomotion.") + moved +
                " moved to ai.skills (AI plan P4): a weapon skill's "
                "when.range_meters, or an sp_attack skill: " + actor_template.name);
        }
    }
    reject_unknown_keys(
        chaser_node,
        {
            "stationary",
            "stop_distance_meters",
            "resume_distance_meters",
            "input_magnitude",
            "spacing_meters",
            "sprint_beyond_meters",
            "retreat",
            "pause",
            "orbit",
            "approach",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        actor_template.actor_template_id);
    if (chaser_node["stop_distance_meters"]) {
        chaser.stop_distance_meters =
            chaser_node["stop_distance_meters"].as<float>();
    }
    if (chaser_node["resume_distance_meters"]) {
        chaser.resume_distance_meters =
            chaser_node["resume_distance_meters"].as<float>();
    }
    if (chaser_node["input_magnitude"]) {
        chaser.input_magnitude = chaser_node["input_magnitude"].as<float>();
    }
    if (chaser_node["spacing_meters"]) {
        chaser.spacing_meters = chaser_node["spacing_meters"].as<float>();
    }
    if (chaser_node["sprint_beyond_meters"]) {
        chaser.sprint_beyond_meters = chaser_node["sprint_beyond_meters"].as<float>();
    }
    if (const YAML::Node pause = chaser_node["pause"]) {
        const auto refuse = [&](const std::string& what) {
            throw std::runtime_error(
                "actor template ai.locomotion.pause " + what + ": " + actor_template.name);
        };
        for (const auto& entry : pause) {
            const std::string key = entry.first.as<std::string>();
            if (key != "every_ticks" && key != "for_ticks") {
                refuse("has an unknown key " + key);
            }
        }
        const auto range = [&](const char* key, std::uint32_t* min, std::uint32_t* max) {
            const YAML::Node node = pause[key];
            if (!node || !node.IsMap() || !node["min"] || !node["max"] || node.size() != 2u) {
                refuse(std::string("needs ") + key + ": {min, max}");
            }
            *min = node["min"].as<std::uint32_t>();
            *max = node["max"].as<std::uint32_t>();
            if (*min == 0u || *max < *min) {
                refuse(std::string(key) + " needs 0 < min <= max");
            }
        };
        range("every_ticks", &chaser.pause.every_min_ticks, &chaser.pause.every_max_ticks);
        range("for_ticks", &chaser.pause.for_min_ticks, &chaser.pause.for_max_ticks);
    }
    if (const YAML::Node orbit = chaser_node["orbit"]) {
        reject_unknown_keys(
            orbit,
            {
                "distance_meters",
                "radius_meters",
                "settle_ticks",
                "retry_ticks",
                "clear_meters",
                "lose_meters",
                "max_height_difference_meters",
                "beside_speed_meters_per_second",
                "turn_degrees_per_second",
                "body_length_meters",
                "body_width_meters",
                "turn_back",
                "close_in_ticks",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
        const auto fail = [&](const std::string& why) {
            throw std::runtime_error("ai.locomotion.orbit " + why + ": " + path);
        };
        if (!orbit["body_length_meters"] || !orbit["body_width_meters"]) {
            fail("needs body_length_meters and body_width_meters");
        }
        AgentOrbitTuning& tuning = chaser.orbit;
        tuning.enabled = true;
        const auto meters = [&](const char* key, float* value) {
            if (orbit[key]) *value = orbit[key].as<float>();
            if (!std::isfinite(*value) || !(*value > 0.0f)) {
                fail(std::string(key) + " must be positive");
            }
        };
        const auto ticks = [&](const char* key, std::uint32_t* value) {
            if (orbit[key]) *value = orbit[key].as<std::uint32_t>();
        };
        meters("distance_meters", &tuning.distance_meters);
        meters("clear_meters", &tuning.clear_meters);
        meters("lose_meters", &tuning.lose_meters);
        meters("max_height_difference_meters", &tuning.max_height_difference_meters);
        meters("beside_speed_meters_per_second", &tuning.beside_speed_meters_per_second);
        meters("turn_degrees_per_second", &tuning.turn_degrees_per_second);
        meters("body_length_meters", &tuning.body_length_meters);
        meters("body_width_meters", &tuning.body_width_meters);
        ticks("settle_ticks", &tuning.settle_ticks);
        ticks("retry_ticks", &tuning.retry_ticks);
        ticks("close_in_ticks", &tuning.close_in_ticks);
        if (const YAML::Node radius = orbit["radius_meters"]) {
            tuning.radius_min_meters = radius["min"].as<float>();
            tuning.radius_max_meters = radius["max"].as<float>();
        }
        // The search reads half-metre cells out to 20 m.
        if (!(tuning.clear_meters < tuning.radius_min_meters) ||
            !(tuning.radius_min_meters <= tuning.distance_meters) ||
            !(tuning.distance_meters <= tuning.radius_max_meters) ||
            !(tuning.radius_max_meters <= 18.0f) ||
            !(tuning.radius_max_meters < tuning.lose_meters)) {
            fail("must keep clear_meters < radius min <= distance_meters <= radius max <= 18, "
                 "and radius max < lose_meters");
        }
        if (tuning.body_length_meters > 6.0f || tuning.body_width_meters > 4.0f) {
            fail("walks no body longer than 6 m or wider than 4 m");
        }
        if (const YAML::Node turn_back = orbit["turn_back"]) {
            tuning.turn_back_min_ticks = turn_back["every_ticks"]["min"].as<std::uint32_t>();
            tuning.turn_back_max_ticks = turn_back["every_ticks"]["max"].as<std::uint32_t>();
            tuning.turn_back_chance = turn_back["chance"].as<float>();
            if (tuning.turn_back_min_ticks == 0u ||
                tuning.turn_back_max_ticks < tuning.turn_back_min_ticks ||
                !(tuning.turn_back_chance >= 0.0f && tuning.turn_back_chance <= 1.0f)) {
                fail("turn_back needs every_ticks min..max from 1 and a chance of 0..1");
            }
        }
        if (chaser_node["retreat"] || chaser_node["approach"] || chaser_node["pause"]) {
            fail("goes with no retreat, approach or pause: each walks its own way");
        }
    }
    if (const YAML::Node retreat = chaser_node["retreat"]) {
        reject_unknown_keys(
            retreat,
            {
                "style",
                "trigger_distance_meters",
                "target_distance_meters",
                "input_magnitude",
                "max_ticks",
                "cooldown_ticks",
                "fire_while_retreating",
                "run_ticks",
                "sprint",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        if (!retreat["trigger_distance_meters"]) {
            throw std::runtime_error(
                "actor template ai.locomotion.retreat requires "
                "trigger_distance_meters: " + actor_template.name);
        }
        AgentRetreatTuning& tuning = chaser.retreat;
        tuning.trigger_distance_meters =
            retreat["trigger_distance_meters"].as<float>();
        // Zero is filled in once the weapon skills are known.
        if (retreat["target_distance_meters"]) {
            tuning.target_distance_meters =
                retreat["target_distance_meters"].as<float>();
        }
        if (retreat["input_magnitude"]) {
            tuning.input_magnitude = retreat["input_magnitude"].as<float>();
        }
        if (retreat["max_ticks"]) {
            tuning.max_ticks = retreat["max_ticks"].as<std::uint32_t>();
        }
        if (retreat["cooldown_ticks"]) {
            tuning.cooldown_ticks = retreat["cooldown_ticks"].as<std::uint32_t>();
        }
        if (retreat["fire_while_retreating"]) {
            tuning.fire_while_retreating =
                retreat["fire_while_retreating"].as<bool>();
        }
        const std::string style =
            retreat["style"] ? retreat["style"].as<std::string>() : "backpedal";
        const auto refuse = [&](const std::string& what) {
            throw std::runtime_error(
                "actor template ai.locomotion.retreat " + what + ": " + actor_template.name);
        };
        if (style == "turn_and_run") {
            tuning.style = AgentRetreatStyle::kTurnAndRun;
            // It runs for a fixed time, then turns back: no distance to back
            // off to, no limit on a retreat that cannot get there, and its
            // back is to whatever it would shoot at.
            for (const char* key : {"target_distance_meters", "max_ticks"}) {
                if (retreat[key]) refuse(std::string("turn_and_run takes no ") + key);
            }
            if (retreat["fire_while_retreating"] && tuning.fire_while_retreating) {
                refuse("turn_and_run cannot fire while retreating: its back is to the target");
            }
            tuning.fire_while_retreating = false;
            if (!retreat["run_ticks"]) refuse("turn_and_run requires run_ticks");
            tuning.run_ticks = retreat["run_ticks"].as<std::uint32_t>();
            if (retreat["sprint"]) tuning.sprint = retreat["sprint"].as<bool>();
        } else if (style == "backpedal") {
            if (retreat["run_ticks"]) refuse("run_ticks is turn_and_run's");
            // A backpedal faces the target: no sprint backwards.
            if (retreat["sprint"]) refuse("sprint is turn_and_run's");
        } else {
            refuse("style must be backpedal or turn_and_run, not " + style);
        }
    }
    if (const YAML::Node approach = chaser_node["approach"]) {
        parse_approach(approach, actor_template, path, source_kind, &chaser.approach);
    }
    return chaser;
}

KernelAgentVisionConfig vision_config_from_yaml(
    const YAML::Node& node,
    const ActorTemplateConfig& actor_template,
    const ColliderCatalogConfig& colliders,
    const std::string& path,
    std::uint32_t source_kind) {
    KernelAgentVisionConfig vision = actor_template.vision;
    vision.struct_size = sizeof(KernelAgentVisionConfig);
    if (!node) {
        return vision;
    }
    reject_unknown_keys(
        node,
        {
            "collider_template",
            "max_visible_hostiles",
            "max_visible_allies",
            "max_visible_neutrals",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        actor_template.actor_template_id);
    if (node["collider_template"]) {
        vision.vision_collider_template_id =
            collider_template_id_from_ref(node["collider_template"], colliders);
    }
    if (node["max_visible_hostiles"]) {
        vision.max_visible_hostiles = node["max_visible_hostiles"].as<std::uint32_t>();
    }
    if (node["max_visible_allies"]) {
        vision.max_visible_allies = node["max_visible_allies"].as<std::uint32_t>();
    }
    if (node["max_visible_neutrals"]) {
        vision.max_visible_neutrals = node["max_visible_neutrals"].as<std::uint32_t>();
    }
    return vision;
}

std::uint32_t actor_collider_template_id_from_yaml(
    const YAML::Node& node,
    const ColliderCatalogConfig& colliders) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error("actor collider_template reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    if (!value.empty() &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;
        })) {
        const std::uint32_t template_id = static_cast<std::uint32_t>(
            std::stoul(value));
        for (const ColliderTemplateConfig& collider_template : colliders.templates) {
            if (collider_template.definition.template_id == template_id) {
                return template_id;
            }
        }
        throw std::runtime_error("unknown actor collider_template id: " + value);
    }
    for (const ColliderTemplateConfig& collider_template : colliders.templates) {
        if (collider_template.name == value) {
            return collider_template.definition.template_id;
        }
    }
    throw std::runtime_error("unknown actor collider_template name: " + value);
}

// An actor's hit volume is its collider_template and nothing else. The live hit
// tests read the collider; the rewound ones, relevance and aim points read the
// Hitbox filled here. They used to be authored separately, as a `hitbox:` block,
// and five rigs drifted apart by a factor of thirty: shot in the rewound window
// a giant was 16 m wide, after it 0.8 m.
//
// An actor whose skeleton colliders are hit volumes is hit on those and only
// those, so its collider_template is its bounds instead: where it is, and which
// actors' bones a rewound shot goes on to test, never something struck itself.
// The two kinds cannot be mixed up -- a hit box on a rig would be struck in the
// gaps between its legs, and bounds on anything else would make it unhittable.
void apply_actor_hit_collider(
    const ColliderCatalogConfig& colliders,
    ActorTemplateConfig* actor_template) {
    const bool boxed = !actor_template->body_boxes.empty();
    if (boxed && actor_template->skeleton.has_collision_flags) {
        throw std::runtime_error(
            "an actor is hit on its skeleton colliders or its body_boxes, not both: " +
            actor_template->name);
    }
    const bool rigged = actor_template->skeleton.has_collision_flags || boxed;
    if (rigged && !boxed &&
        (actor_template->skeleton.collision_flags.purpose_flags &
         KernelColliderPurpose_Hit) == 0u) {
        throw std::runtime_error(
            "skeleton collision_flags must include hit; a rig's colliders are "
            "the actor's hit volumes: " +
            actor_template->name);
    }
    const auto found = std::find_if(
        colliders.templates.begin(),
        colliders.templates.end(),
        [actor_template](const ColliderTemplateConfig& collider_template) {
            return collider_template.definition.template_id ==
                actor_template->collider_template_id;
        });
    const std::uint32_t expected_purpose =
        rigged ? KernelColliderPurpose_Bounds : KernelColliderPurpose_Hit;
    // Hitbox is a centred box and nothing else, so that is all either kind
    // may be.
    if (found == colliders.templates.end() ||
        found->definition.purpose_flags != expected_purpose ||
        found->definition.shape_type != KernelColliderShapeType_Aabb) {
        throw std::runtime_error(
            rigged ? "an actor hit on its skeleton colliders or body_boxes needs a bounds "
                     "aabb as its collider_template: " + actor_template->name
                   : "actor collider_template must be a hit aabb: " +
                    actor_template->name);
    }
    const KernelVec4& box = found->definition.shape_params;
    actor_template->hitbox_center = found->definition.center;
    actor_template->hitbox_half_extents = KernelVec3{box.x, box.y, box.z};
    // The kernel refuses the whole catalog over this; here it can say which.
    for (const KernelBodyBoxDefinition& body : actor_template->body_boxes) {
        const KernelVec3& bounds = found->definition.center;
        const auto outside = [](float center, float half, float bounds_center, float room) {
            return !std::isfinite(center) || !(half > 0.0f) ||
                std::fabs(center - bounds_center) + half > room + 0.001f;
        };
        if (outside(body.center.x, body.half_extents.x, bounds.x, box.x) ||
            outside(body.center.y, body.half_extents.y, bounds.y, box.y) ||
            outside(body.center.z, body.half_extents.z, bounds.z, box.z)) {
            throw std::runtime_error(
                "a body box reaches outside its bounds collider: " + actor_template->name);
        }
    }
}

std::uint64_t uint64_from_yaml(const YAML::Node& node) {
    const std::string value = node.as<std::string>();
    std::size_t consumed = 0u;
    const std::uint64_t parsed = std::stoull(value, &consumed, 0);
    if (consumed != value.size()) {
        throw std::runtime_error("invalid uint64 value: " + value);
    }
    return parsed;
}

// Every *.skeleton_manifest.json in one directory, so adding a rig is a build
// rule plus a file rather than a catalog edit. Listing is sorted, so asset order
// -- and therefore the catalog hash -- does not depend on directory iteration
// order.
constexpr std::string_view kSkeletonManifestSuffix = ".skeleton_manifest.json";
constexpr std::string_view kSkeletonRigSuffix = ".rig.yaml";

std::uint32_t skeleton_bone_index(
    const SkeletonAssetConfig& asset,
    const std::string& name,
    const std::string& field);

// Reads <name>.rig.yaml, the hand-authored half of a rig's description. It says
// what the rig IS -- today, which bones carry colliders and what shape they are.
// Sizes are absent by design: the rigs express a collider's dimensions as the
// bone's own rest scale, so repeating them here would create a second copy that
// can disagree with the skeleton. Gameplay meaning is absent too, because whose
// side an actor is on is not a property of its skeleton.
void load_skeleton_rig(
    const GameplayConfigSource& source,
    const std::string& rig_path,
    SkeletonAssetConfig* asset) {
    const YAML::Node rig = source.load_yaml(rig_path);
    reject_unknown_keys(
        rig,
        {
            "rig_version",
            "skeleton",
            "forward_axis",
            "root_bone",
            "body_bone",
            "knee_hinge_local",
            "legs",
            "colliders",
        },
        rig_path,
        source.source_kind(),
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG,
        asset->skeleton_asset_id);
    const std::uint32_t rig_version = rig["rig_version"]
        ? rig["rig_version"].as<std::uint32_t>()
        : 0u;
    if (rig_version != 2u) {
        throw std::runtime_error("unsupported rig_version: " + rig_path);
    }
    // The file names the rig it describes, so a mis-copied file is caught here
    // rather than silently attaching one rig's colliders to another's bones.
    if (!rig["skeleton"] ||
        rig["skeleton"].as<std::string>() != asset->name) {
        throw std::runtime_error(
            "rig file does not name skeleton " + asset->name + ": " + rig_path);
    }
    if (!rig["forward_axis"] || !rig["root_bone"] || !rig["body_bone"] ||
        !rig["legs"] || !rig["legs"].IsSequence()) {
        throw std::runtime_error(
            "rig requires forward_axis, root_bone, body_bone and legs: " +
            rig_path);
    }
    asset->forward_axis = rig["forward_axis"].as<std::string>();
    if (asset->forward_axis != "positive_z") {
        throw std::runtime_error("unsupported rig forward_axis: " + rig_path);
    }
    asset->root_bone = rig["root_bone"].as<std::string>();
    asset->body_bone = rig["body_bone"].as<std::string>();
    asset->root_bone_index =
        skeleton_bone_index(*asset, asset->root_bone, "root_bone");
    asset->body_bone_index =
        skeleton_bone_index(*asset, asset->body_bone, "body_bone");
    asset->knee_hinge_local = rig["knee_hinge_local"]
        ? vec3_from_yaml(rig["knee_hinge_local"])
        : KernelVec3{0.0f, 0.0f, 1.0f};
    if (!finite_vec3_value(asset->knee_hinge_local) ||
        vec3_length_squared(asset->knee_hinge_local) <= 0.0f) {
        throw std::runtime_error("invalid rig knee_hinge_local: " + rig_path);
    }
    if (rig["legs"].size() == 0u ||
        rig["legs"].size() > KERNEL_MAX_SKELETON_LEGS) {
        throw std::runtime_error("invalid rig leg count: " + rig_path);
    }
    std::unordered_set<std::string> rig_leg_ids;
    for (const YAML::Node& leg_node : rig["legs"]) {
        reject_unknown_keys(
            leg_node,
            {"id", "hip", "knee", "foot", "pole_local"},
            rig_path,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG,
            asset->skeleton_asset_id);
        if (!leg_node["id"] || !leg_node["hip"] || !leg_node["knee"] ||
            !leg_node["foot"]) {
            throw std::runtime_error(
                "rig leg requires id and hip/knee/foot bones: " + rig_path);
        }
        RigLegConfig leg;
        leg.id = leg_node["id"].as<std::string>();
        if (!rig_leg_ids.insert(leg.id).second) {
            throw std::runtime_error("duplicate rig leg id: " + leg.id);
        }
        leg.hip_bone = leg_node["hip"].as<std::string>();
        leg.knee_bone = leg_node["knee"].as<std::string>();
        leg.foot_bone = leg_node["foot"].as<std::string>();
        leg.hip_bone_index =
            skeleton_bone_index(*asset, leg.hip_bone, leg.id + ".hip");
        leg.knee_bone_index =
            skeleton_bone_index(*asset, leg.knee_bone, leg.id + ".knee");
        leg.foot_bone_index =
            skeleton_bone_index(*asset, leg.foot_bone, leg.id + ".foot");
        // The two-bone chain has to actually be a chain in this skeleton. This
        // is now checkable where the claim is made, instead of once per
        // template that happens to use the rig.
        if (asset->bones[leg.knee_bone_index].parent_index !=
                static_cast<std::int32_t>(leg.hip_bone_index) ||
            asset->bones[leg.foot_bone_index].parent_index !=
                static_cast<std::int32_t>(leg.knee_bone_index)) {
            throw std::runtime_error(
                "rig " + asset->name + " leg " + leg.id + " bones " +
                leg.hip_bone + " -> " + leg.knee_bone + " -> " +
                leg.foot_bone + " has invalid two-bone hierarchy");
        }
        leg.pole_local = vec3_from_yaml(leg_node["pole_local"]);
        if (!finite_vec3_value(leg.pole_local) ||
            vec3_length_squared(leg.pole_local) <= 0.0f) {
            throw std::runtime_error(
                "invalid rig pole_local for leg " + leg.id + ": " + rig_path);
        }
        asset->legs.push_back(std::move(leg));
    }
    if (!rig["colliders"]) {
        return;
    }
    if (!rig["colliders"].IsSequence()) {
        throw std::runtime_error("rig colliders must be a sequence: " + rig_path);
    }
    if (rig["colliders"].size() > KERNEL_MAX_SKELETON_COLLIDERS) {
        throw std::runtime_error(
            "rig colliders exceeds " +
            std::to_string(KERNEL_MAX_SKELETON_COLLIDERS) + ": " + rig_path);
    }
    std::unordered_set<std::uint32_t> bone_indices;
    for (const YAML::Node& collider_node : rig["colliders"]) {
        reject_unknown_keys(
            collider_node,
            {"bone", "leg", "shape", "hit_zone"},
            rig_path,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG,
            asset->skeleton_asset_id);
        if (!collider_node["bone"]) {
            throw std::runtime_error(
                "rig collider requires bone: " + rig_path);
        }
        RigColliderConfig collider;
        collider.bone = collider_node["bone"].as<std::string>();
        collider.bone_index =
            skeleton_bone_index(*asset, collider.bone, "colliders.bone");
        // One collider per bone: two would share a bone frame and so occupy the
        // same space, and the runtime keys them by bone.
        if (!bone_indices.insert(collider.bone_index).second) {
            throw std::runtime_error(
                "duplicate rig collider bone: " + collider.bone);
        }
        collider.shape_type =
            skeleton_collider_shape_from_yaml(collider_node["shape"]);
        // Resolved against the entity template's legs when the two are merged:
        // leg indices are template-scoped until the legs themselves move here.
        if (collider_node["leg"]) {
            collider.leg_id = collider_node["leg"].as<std::string>();
        }
        // What being hit here costs, as a multiplier. Belongs to the rig rather
        // than the template because it is a property of which bone this is -- a
        // shin is a shin whoever is wearing it -- while whose side it is on is
        // not. A collider that says nothing inherits the template's default.
        if (collider_node["hit_zone"]) {
            collider.hit_zone = hit_zone_from_yaml(
                collider_node["hit_zone"], rig_path + " " + collider.bone);
            collider.has_hit_zone = true;
        }
        asset->colliders.push_back(std::move(collider));
    }
}

std::vector<SkeletonAssetConfig> load_skeleton_assets_from_directory(
    const GameplayConfigSource& source,
    const std::string& catalog_base_path,
    const YAML::Node& manifest_dir_node) {
    if (!manifest_dir_node || !manifest_dir_node.IsScalar()) {
        throw std::runtime_error("skeleton_manifests_dir must be a scalar");
    }
    const std::string logical_directory =
        manifest_dir_node.as<std::string>();
    const std::string resolved_directory =
        source.resolve_path(catalog_base_path, manifest_dir_node);
    const std::vector<std::string> manifest_paths =
        source.list_files(resolved_directory, kSkeletonManifestSuffix);
    if (manifest_paths.empty()) {
        throw std::runtime_error(
            "skeleton_manifests_dir contains no *" +
            std::string(kSkeletonManifestSuffix) + ": " + logical_directory);
    }

    // Authored rig files live beside the generated ones and are keyed by the
    // basename all three of a rig's files share, so the same scan finds them.
    std::unordered_map<std::string, std::string> rig_paths;
    for (const std::string& rig_path :
         source.list_files(resolved_directory, kSkeletonRigSuffix)) {
        const std::size_t rig_separator = rig_path.find_last_of("/\\");
        const std::string rig_basename = rig_separator == std::string::npos
            ? rig_path
            : rig_path.substr(rig_separator + 1);
        rig_paths.emplace(
            rig_basename.substr(
                0, rig_basename.size() - kSkeletonRigSuffix.size()),
            rig_path);
    }

    std::vector<SkeletonAssetConfig> assets;
    for (const std::string& manifest_path : manifest_paths) {
        // The logical reference is rebuilt from the authored directory and the
        // file's own name rather than from the resolved path, because the
        // filesystem and archive sources resolve to different shapes and
        // entity templates match this string against source_manifest.
        const std::size_t separator = manifest_path.find_last_of("/\\");
        const std::string basename = separator == std::string::npos
            ? manifest_path
            : manifest_path.substr(separator + 1);
        const std::string logical_manifest =
            logical_directory.empty() ? basename
                                      : logical_directory + "/" + basename;
        const YAML::Node manifest = source.load_yaml(manifest_path);
        reject_unknown_keys(
            manifest,
            {
                "manifest_version",
                "asset_id",
                "name",
                "content_hash",
                "runtime_skeleton",
                "bone_count",
                "bones",
            },
            manifest_path,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        // 2 added a per-bone rest pose for clients that build their bone
        // hierarchy from the manifest instead of importing the source mesh.
        // The server ignores it -- it reads the rest pose out of the .ozz --
        // so 1 remains loadable.
        const std::uint32_t manifest_version =
            manifest["manifest_version"]
                ? manifest["manifest_version"].as<std::uint32_t>()
                : 0u;
        if ((manifest_version != 1u && manifest_version != 2u) ||
            !manifest["asset_id"] || !manifest["name"] ||
            !manifest["content_hash"] || !manifest["runtime_skeleton"] ||
            !manifest["bone_count"] || !manifest["bones"] ||
            !manifest["bones"].IsSequence()) {
            throw std::runtime_error(
                "invalid skeleton manifest: " + manifest_path);
        }

        SkeletonAssetConfig asset;
        asset.skeleton_asset_id =
            manifest["asset_id"].as<std::uint32_t>();
        asset.name = manifest["name"].as<std::string>();
        asset.content_hash = uint64_from_yaml(manifest["content_hash"]);
        asset.manifest_reference = logical_manifest;
        const std::string runtime_file =
            manifest["runtime_skeleton"].as<std::string>();
        asset.runtime_reference =
            (std::filesystem::path(logical_manifest).parent_path() /
             runtime_file)
                .lexically_normal()
                .generic_string();
        const std::string runtime_path = source.resolve_path(
            source.parent_path(manifest_path),
            manifest["runtime_skeleton"]);
        asset.runtime_skeleton = source.load_bytes(runtime_path);

        std::uint64_t runtime_hash = 14695981039346656037ull;
        hash_bytes(
            &runtime_hash,
            asset.runtime_skeleton.data(),
            asset.runtime_skeleton.size());
        if (runtime_hash != asset.content_hash) {
            throw std::runtime_error(
                "skeleton content hash mismatch: " + manifest_path);
        }

        const std::uint32_t bone_count =
            manifest["bone_count"].as<std::uint32_t>();
        if (bone_count == 0u || bone_count > 1024u ||
            manifest["bones"].size() != bone_count) {
            throw std::runtime_error(
                "invalid skeleton bone_count: " + manifest_path);
        }
        std::unordered_set<std::string> bone_names;
        asset.bones.reserve(bone_count);
        for (std::uint32_t index = 0u; index < bone_count; ++index) {
            const YAML::Node bone = manifest["bones"][index];
            reject_unknown_keys(
                bone,
                {
                    "index",
                    "name",
                    "parent_index",
                    // manifest_version 2, client-side only.
                    "rest_translation",
                    "rest_rotation",
                    "rest_scale",
                },
                manifest_path,
                source.source_kind(),
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG,
                asset.skeleton_asset_id);
            const std::int32_t parent_index =
                bone["parent_index"].as<std::int32_t>();
            const std::string name = bone["name"].as<std::string>();
            if (bone["index"].as<std::uint32_t>() != index || name.empty() ||
                !bone_names.insert(name).second || parent_index < -1 ||
                parent_index >= static_cast<std::int32_t>(index)) {
                throw std::runtime_error(
                    "invalid skeleton bone entry: " + manifest_path);
            }
            asset.bones.push_back(
                SkeletonManifestBoneConfig{name, parent_index});
        }
        if (asset.skeleton_asset_id == 0u || asset.content_hash == 0u ||
            std::any_of(
                assets.begin(),
                assets.end(),
                [&asset](const SkeletonAssetConfig& candidate) {
                    return candidate.skeleton_asset_id ==
                               asset.skeleton_asset_id ||
                        candidate.name == asset.name ||
                        candidate.manifest_reference ==
                            asset.manifest_reference;
                })) {
            throw std::runtime_error(
                "duplicate or invalid skeleton asset: " + manifest_path);
        }
        // The authored companion to this generated manifest, matched by the
        // basename they share. Optional: a rig that declares no colliders
        // simply has no file.
        const auto rig_entry = rig_paths.find(asset.name);
        if (rig_entry != rig_paths.end()) {
            load_skeleton_rig(source, rig_entry->second, &asset);
        }
        assets.push_back(std::move(asset));
    }
    return assets;
}

std::uint32_t skeleton_bone_index(
    const SkeletonAssetConfig& asset,
    const std::string& name,
    const std::string& field) {
    const auto found = std::find_if(
        asset.bones.begin(),
        asset.bones.end(),
        [&name](const SkeletonManifestBoneConfig& bone) {
            return bone.name == name;
        });
    if (found == asset.bones.end()) {
        throw std::runtime_error(
            "skeleton asset " + asset.name + " missing " + field +
            " bone: " + name);
    }
    return static_cast<std::uint32_t>(
        std::distance(asset.bones.begin(), found));
}

bool is_skeleton_locomotion_diagnostic(std::string_view diagnostic) {
    return diagnostic.find("skeleton") != std::string_view::npos ||
        diagnostic.find("bone") != std::string_view::npos ||
        diagnostic.find("locomotion") != std::string_view::npos ||
        diagnostic.find("gait") != std::string_view::npos ||
        diagnostic.find("foothold") != std::string_view::npos ||
        diagnostic.find("processing_order") != std::string_view::npos;
}

std::uint32_t template_id_for_diagnostic(const YAML::Node& node) {
    if (!node["id"] || !node["id"].IsScalar()) {
        return 0u;
    }
    try {
        return node["id"].as<std::uint32_t>();
    } catch (...) {
        return 0u;
    }
}

[[noreturn]] void throw_skeleton_locomotion_data_error(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    const std::exception& error) {
    const std::string diagnostic = error.what();
    const std::uint32_t template_id = template_id_for_diagnostic(node);
    const bool skeleton_field =
        diagnostic.find("skeleton") != std::string::npos ||
        diagnostic.find("bone") != std::string::npos;
    throw DataLoadError(
        KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_YAML,
        "entity template " + std::to_string(template_id) + ": " +
            diagnostic,
        path,
        skeleton_field ? "skeleton" : "locomotion",
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        template_id);
}

RollingConfig rolling_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_id) {
    reject_unknown_keys(
        node, {"speed_meters_per_second", "min_radius_meters", "max_radius_meters"}, path,
        source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR, template_id);
    RollingConfig rolling;
    rolling.speed_meters_per_second = node["speed_meters_per_second"].as<float>();
    rolling.min_radius_meters = node["min_radius_meters"].as<float>();
    rolling.max_radius_meters = node["max_radius_meters"].as<float>();
    const auto positive = [](float v) { return std::isfinite(v) && v > 0.0f; };
    if (!positive(rolling.speed_meters_per_second) || !positive(rolling.min_radius_meters) ||
        !std::isfinite(rolling.max_radius_meters) ||
        rolling.max_radius_meters < rolling.min_radius_meters) {
        throw std::runtime_error(
            "rolling takes a speed and a min radius above zero, and a max radius no less: " + path);
    }
    return rolling;
}

TrainingTargetConfig training_target_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_id) {
    reject_unknown_keys(
        node, {"status", "restore_ticks", "return_ticks"}, path, source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR, template_id);
    if (!node["status"] || !node["restore_ticks"]) {
        throw std::runtime_error("training_target requires status and restore_ticks: " + path);
    }
    TrainingTargetConfig target;
    target.status_ref = node["status"].as<std::string>();
    target.restore_ticks = node["restore_ticks"].as<std::uint32_t>();
    if (node["return_ticks"]) target.return_ticks = node["return_ticks"].as<std::uint32_t>();
    return target;
}

TerminalMenuConfig terminal_menu_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_id) {
    const auto known = [&](const YAML::Node& at, std::initializer_list<const char*> keys) {
        reject_unknown_keys(
            at, keys, path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR, template_id);
    };
    const auto fail = [&](const std::string& what) {
        throw std::runtime_error("terminal_menu " + what + ": " + path);
    };
    const auto name_of = [&](const YAML::Node& at) {
        const std::string name = at["name"] ? at["name"].as<std::string>() : std::string();
        if (name.empty() || name.size() > GAME_SERVER_MAX_TERMINAL_NAME_BYTES) {
            fail("names are 1 to " + std::to_string(GAME_SERVER_MAX_TERMINAL_NAME_BYTES) +
                 " bytes, unlike \"" + name + "\"");
        }
        return name;
    };
    known(node, {"max_live_enemies", "spawn_distance_meters", "categories"});
    TerminalMenuConfig menu;
    if (node["max_live_enemies"]) menu.max_live_enemies = node["max_live_enemies"].as<std::uint32_t>();
    if (node["spawn_distance_meters"]) {
        menu.spawn_distance_meters = node["spawn_distance_meters"].as<float>();
    }
    const YAML::Node categories = node["categories"];
    // 254: the byte after is the select message's "clear".
    if (!categories || !categories.IsSequence() || categories.size() == 0u ||
        categories.size() > 254u) {
        fail("needs 1 to 254 categories");
    }
    bool squads = false;
    for (const YAML::Node& category_node : categories) {
        known(category_node, {"name", "items", "squads"});
        TerminalCategoryConfig category;
        category.name = name_of(category_node);
        const bool of_items = static_cast<bool>(category_node["items"]);
        const YAML::Node entries = of_items ? category_node["items"] : category_node["squads"];
        if (of_items == static_cast<bool>(category_node["squads"]) || !entries.IsSequence() ||
            entries.size() == 0u || entries.size() > 255u) {
            fail("category " + category.name + " needs 1 to 255 items or squads, not both");
        }
        for (const YAML::Node& entry_node : entries) {
            TerminalEntryConfig entry;
            if (of_items) {
                entry.item_template_ref = entry_node.as<std::string>();
                category.entries.push_back(std::move(entry));
                continue;
            }
            squads = true;
            known(entry_node, {"name", "units", "spacing_meters"});
            entry.name = name_of(entry_node);
            if (entry_node["spacing_meters"]) {
                entry.spacing_meters = entry_node["spacing_meters"].as<float>();
            }
            const YAML::Node units = entry_node["units"];
            if (!(entry.spacing_meters > 0.0f) || !units || !units.IsSequence() ||
                units.size() == 0u) {
                fail("squad " + entry.name + " needs units and a spacing above 0");
            }
            for (const YAML::Node& unit_node : units) {
                known(unit_node, {"entity_template", "count", "mount"});
                TerminalUnitConfig unit;
                if (!unit_node["entity_template"]) fail("squad " + entry.name + " has a unit of nothing");
                unit.entity_template_ref = unit_node["entity_template"].as<std::string>();
                if (unit_node["count"]) unit.count = unit_node["count"].as<std::uint32_t>();
                if (unit_node["mount"]) unit.mount_ref = unit_node["mount"].as<std::string>();
                // So that agent_count cannot wrap.
                if (unit.count == 0u || unit.count > 255u) {
                    fail("squad " + entry.name + " needs 1 to 255 of each unit");
                }
                entry.units.push_back(std::move(unit));
            }
            if (entry.agent_count() > menu.max_live_enemies || entry.agent_count() > 255u) {
                fail("squad " + entry.name + " is over max_live_enemies");
            }
            category.entries.push_back(std::move(entry));
        }
        menu.categories.push_back(std::move(category));
    }
    if (squads != menu.spawns() || squads != (menu.spawn_distance_meters > 0.0f)) {
        fail("has max_live_enemies and spawn_distance_meters if, and only if, it has squads");
    }
    return menu;
}

ActorTemplateConfig actor_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    const WeaponCatalogConfig& weapons,
    const ColliderCatalogConfig& colliders,
    const std::vector<SkeletonAssetConfig>& skeleton_assets) {
    reject_unknown_keys(
        node,
        {
            "id",
            "name",
            "entity_type",
            "actor_type",
            "camp",
            "collider_template",
            "health",
            "force_resistance",
            "immune_to",
            "body_boxes",
            "seat",
            "riding",
            "stagger",
            "knockdown",
            "death_policy",
            "movement",
            "hitbox",
            "weapon_slots",
            "active_weapon_slot",
            "inventory_slot_capacity",
            "inventory_slots",
            "animations",
            "ai",
            "vision",
            "skeleton",
            "locomotion",
            "spawner",
            "boss_phases",
            "training_target",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
    ActorTemplateConfig actor_template;
    actor_template.actor_template_id = node["id"].as<std::uint32_t>();
    actor_template.name = node["name"].as<std::string>();
    actor_template.entity_type = entity_type_from_yaml(node["entity_type"]);
    actor_template.actor_type =
        node["actor_type"] ? actor_type_from_yaml(node["actor_type"])
                           : actor_type_from_yaml(node["entity_type"]);
    actor_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    if (actor_template.actor_type == kActorTypeAgent) {
        actor_template.vision.camp = KernelAgentCamp_EnemySide;
        actor_template.vision.vision_collider_template_id = 9;
        actor_template.vision.max_visible_hostiles = KERNEL_MAX_VISIBLE_HOSTILES;
        actor_template.vision.max_visible_allies = KERNEL_MAX_VISIBLE_ALLIES;
        actor_template.vision.max_visible_neutrals = KERNEL_MAX_VISIBLE_NEUTRALS;
        actor_template.vision.local_forward = KernelVec3{-1.0f, 0.0f, 0.0f};
        actor_template.ai_controller_type = KernelAiControllerType_Sentry;
        actor_template.ai_tick_interval = 1;
    } else if (actor_template.actor_type == kActorTypePlayer) {
        actor_template.vision.camp = KernelAgentCamp_PlayerSide;
    }
    if (node["camp"]) {
        actor_template.vision.camp = camp_from_yaml(node["camp"]);
    }
    if (node["training_target"]) {
        if (actor_template.actor_type != kActorTypeAgent) {
            throw std::runtime_error(
                "training_target takes a prop or an agent: " + actor_template.name);
        }
        actor_template.training_target = training_target_from_yaml(
            node["training_target"], path, source_kind, actor_template.actor_template_id);
    }
    actor_template.collider_template_id =
        actor_collider_template_id_from_yaml(node["collider_template"], colliders);
    if (node["force_resistance"]) {
        actor_template.force_resistance =
            node["force_resistance"].as<float>();
    }
    if (const YAML::Node immune = node["immune_to"]) {
        if (!immune.IsSequence()) {
            throw std::runtime_error(
                "actor immune_to must be a list: " + actor_template.name);
        }
        for (const YAML::Node& effect : immune) {
            const std::string kind = effect.as<std::string>();
            if (kind == "impulse") {
                actor_template.immune_effects |= KERNEL_IMMUNE_EFFECT_IMPULSE;
            } else if (kind == "pull") {
                actor_template.immune_effects |= KERNEL_IMMUNE_EFFECT_PULL;
            } else if (kind == "suspend") {
                actor_template.immune_effects |= KERNEL_IMMUNE_EFFECT_SUSPEND;
            } else if (kind == "paralysis") {
                actor_template.immune_effects |= KERNEL_IMMUNE_EFFECT_PARALYSIS;
            } else if (kind == "trigger_volume") {
                actor_template.immune_effects |= KERNEL_IMMUNE_EFFECT_TRIGGER_VOLUME;
            } else {
                throw std::runtime_error(
                    "actor immune_to takes impulse, pull, suspend, paralysis and "
                    "trigger_volume, not " +
                    kind + ": " + actor_template.name);
            }
        }
    }
    if (const YAML::Node boxes = node["body_boxes"]) {
        if (!boxes.IsSequence() || boxes.size() == 0u ||
            boxes.size() > KERNEL_MAX_BODY_BOXES) {
            throw std::runtime_error(
                "actor body_boxes must list 1 to " +
                std::to_string(KERNEL_MAX_BODY_BOXES) + " boxes: " + actor_template.name);
        }
        for (const YAML::Node& box : boxes) {
            reject_unknown_keys(
                box,
                {"center", "half_extents", "hit_zone"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
            if (!box["center"] || !box["half_extents"]) {
                throw std::runtime_error(
                    "actor body_boxes need center and half_extents: " + actor_template.name);
            }
            KernelBodyBoxDefinition definition{};
            definition.center = vec3_from_yaml(box["center"]);
            definition.half_extents = vec3_from_yaml(box["half_extents"]);
            definition.hit_zone = hit_zone_from_yaml(box["hit_zone"], actor_template.name);
            actor_template.body_boxes.push_back(definition);
        }
    }
    if (const YAML::Node seat = node["seat"]) {
        actor_template.has_seat = true;
        actor_template.seat_offset = vec3_from_yaml(seat);
    }
    if (const YAML::Node riding = node["riding"]) {
        reject_unknown_keys(
            riding,
            {"mount", "rider_status", "mount_status", "thrown_ticks", "summon_weapon",
             "mount_dies_alone"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
        if (!riding["mount"] || !riding["rider_status"] || !riding["mount_status"] ||
            !riding["thrown_ticks"]) {
            throw std::runtime_error(
                "actor riding needs mount, rider_status, mount_status and thrown_ticks: " +
                actor_template.name);
        }
        AgentRidingConfig& config = actor_template.riding;
        config.mount_ref = riding["mount"].as<std::string>();
        config.rider_status_ref = riding["rider_status"].as<std::string>();
        config.mount_status_ref = riding["mount_status"].as<std::string>();
        config.thrown_ticks = riding["thrown_ticks"].as<std::uint32_t>();
        if (riding["summon_weapon"]) {
            config.summon_weapon_id = riding["summon_weapon"].as<std::uint32_t>();
        }
        if (riding["mount_dies_alone"]) {
            config.mount_dies_alone = riding["mount_dies_alone"].as<bool>();
        }
        if (config.mount_ref.empty() || config.thrown_ticks > KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS) {
            throw std::runtime_error("actor riding is invalid: " + actor_template.name);
        }
    }
    if (node["death_policy"]) {
        const std::string policy = node["death_policy"].as<std::string>();
        if (policy == "destroy") {
            actor_template.death_policy = KernelDeathPolicy_Destroy;
        } else if (policy == "dormant") {
            actor_template.death_policy = KernelDeathPolicy_Dormant;
        } else {
            throw std::runtime_error(
                "actor death_policy must be destroy or dormant: " +
                actor_template.name);
        }
    }
    if (const YAML::Node stagger = node["stagger"]) {
        reject_unknown_keys(
            stagger,
            {
                "threshold",
                "per_damage",
                "decay_per_tick",
                "decay_delay_ticks",
                "duration_ticks",
                "immunity_ticks",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
        if (!stagger["threshold"] || !stagger["duration_ticks"]) {
            throw std::runtime_error(
                "actor stagger requires threshold and duration_ticks: " +
                actor_template.name);
        }
        StaggerConfig& config = actor_template.stagger;
        config.threshold = stagger["threshold"].as<float>();
        config.duration_ticks = stagger["duration_ticks"].as<std::uint32_t>();
        if (stagger["per_damage"]) {
            config.per_damage = stagger["per_damage"].as<float>();
        }
        if (stagger["decay_per_tick"]) {
            config.decay_per_tick = stagger["decay_per_tick"].as<float>();
        }
        if (stagger["decay_delay_ticks"]) {
            config.decay_delay_ticks =
                stagger["decay_delay_ticks"].as<std::uint32_t>();
        }
        if (stagger["immunity_ticks"]) {
            config.immunity_ticks = stagger["immunity_ticks"].as<std::uint32_t>();
        }
    }
    if (const YAML::Node knockdown = node["knockdown"]) {
        reject_unknown_keys(
            knockdown,
            {"recovery_ticks"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
        if (!knockdown["recovery_ticks"]) {
            throw std::runtime_error(
                "actor knockdown requires recovery_ticks: " + actor_template.name);
        }
        actor_template.knockdown_recovery_ticks =
            knockdown["recovery_ticks"].as<std::uint32_t>();
    }

    const YAML::Node health = node["health"];
    if (!health) {
        throw std::runtime_error(
            "actor template requires health: " + actor_template.name);
    }
    reject_unknown_keys(
        health,
        {"hp", "max_hp"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        actor_template.actor_template_id);
    actor_template.health.hp = health["hp"].as<std::uint16_t>();
    actor_template.health.max_hp = health["max_hp"].as<std::uint16_t>();

    const YAML::Node movement = node["movement"];
    if (!movement || !movement["controller"] ||
        !movement["move_speed_meters_per_second"] ||
        !movement["collider_template"]) {
        throw std::runtime_error(
            "actor template requires movement controller, speed, and collider: " +
            actor_template.name);
    }
    reject_unknown_keys(
        movement,
        {
            "controller",
            "move_speed_meters_per_second",
            "collider_template",
            "gravity",
            "max_slope_degrees",
            "step_height",
            "ground_probe_distance",
            "ground_snap_distance",
            "max_yaw_degrees_per_second",
            "collision_mask",
            "hover",
            "sprint",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        actor_template.actor_template_id);
    actor_template.move_speed_meters_per_second =
        movement["move_speed_meters_per_second"].as<float>();
    actor_template.movement_controller_type =
        movement_controller_type_from_yaml(movement["controller"]);
    actor_template.movement_collider_template_id =
        actor_collider_template_id_from_yaml(
            movement["collider_template"], colliders);
    if (movement["gravity"]) {
        actor_template.movement_gravity = vec3_from_yaml(movement["gravity"]);
    }
    if (movement["max_slope_degrees"]) {
        actor_template.movement_max_slope_degrees =
            movement["max_slope_degrees"].as<float>();
    }
    if (movement["step_height"]) {
        actor_template.movement_step_height = movement["step_height"].as<float>();
    }
    if (movement["ground_probe_distance"]) {
        actor_template.movement_ground_probe_distance =
            movement["ground_probe_distance"].as<float>();
    }
    if (movement["ground_snap_distance"]) {
        actor_template.movement_ground_snap_distance =
            movement["ground_snap_distance"].as<float>();
    }
    if (movement["max_yaw_degrees_per_second"]) {
        actor_template.movement_max_yaw_degrees_per_second =
            movement["max_yaw_degrees_per_second"].as<float>();
    }
    if (movement["collision_mask"]) {
        actor_template.movement_collision_mask =
            movement_collision_mask_from_yaml(movement["collision_mask"]);
    }
    // `hover:` belongs to `controller: hover` and nothing else: refused on any
    // other controller rather than ignored, and required on this one, because
    // there is no clearance that would be a sensible default for every flier.
    const bool hovers = actor_template.movement_controller_type ==
        KernelMovementControllerType_Hover;
    const YAML::Node hover = movement["hover"];
    if (hover && !hovers) {
        throw std::runtime_error(
            "movement hover requires controller: hover: " + actor_template.name);
    }
    if (hovers) {
        if (!hover || !hover["height_meters"] ||
            !hover["vertical_speed_meters_per_second"]) {
            throw std::runtime_error(
                "controller: hover requires hover with height_meters and "
                "vertical_speed_meters_per_second: " + actor_template.name);
        }
        reject_unknown_keys(
            hover,
            {"height_meters", "vertical_speed_meters_per_second"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        actor_template.movement_hover_height_meters =
            hover["height_meters"].as<float>();
        actor_template.movement_hover_vertical_speed_meters_per_second =
            hover["vertical_speed_meters_per_second"].as<float>();
    }

    // Sprint and its stamina, in ticks like every other duration here
    // (docs/SLIP_SPRINT_STAMINA_PLAN.md §3.2). move_speed_meters_per_second
    // is the run speed.
    if (const YAML::Node sprint = movement["sprint"]) {
        if (!sprint["speed_meters_per_second"] || !sprint["sprint_ticks"] ||
            !sprint["recover_ticks"]) {
            throw std::runtime_error(
                "movement sprint requires speed_meters_per_second, sprint_ticks "
                "and recover_ticks: " + actor_template.name);
        }
        reject_unknown_keys(
            sprint,
            {"speed_meters_per_second", "sprint_ticks", "recover_ticks"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        actor_template.movement_sprint_speed_meters_per_second =
            sprint["speed_meters_per_second"].as<float>();
        actor_template.movement_sprint_ticks =
            sprint["sprint_ticks"].as<std::uint16_t>();
        actor_template.movement_sprint_recover_ticks =
            sprint["recover_ticks"].as<std::uint16_t>();
        const std::uint64_t scale = std::lcm(
            static_cast<std::uint64_t>(actor_template.movement_sprint_ticks),
            static_cast<std::uint64_t>(actor_template.movement_sprint_recover_ticks));
        if (!std::isfinite(actor_template.movement_sprint_speed_meters_per_second) ||
            actor_template.movement_sprint_speed_meters_per_second <= 0.0f ||
            actor_template.movement_sprint_ticks == 0u ||
            actor_template.movement_sprint_recover_ticks == 0u ||
            scale > KERNEL_MAX_STAMINA) {
            throw std::runtime_error(
                "movement sprint needs a positive speed, non-zero sprint_ticks "
                "and recover_ticks, and lcm(sprint_ticks, recover_ticks) <= " +
                std::to_string(KERNEL_MAX_STAMINA) + ": " + actor_template.name);
        }
    }

    // Still a known key, so that an old template is told where its box went
    // rather than only that the key is unknown.
    if (node["hitbox"]) {
        throw std::runtime_error(
            "actor template sets hitbox; its hit volume is its "
            "collider_template: " +
            actor_template.name);
    }

    const YAML::Node weapon_slots = node["weapon_slots"];
    if (!weapon_slots || !weapon_slots.IsSequence()) {
        throw std::runtime_error(
            "actor template requires weapon_slots: " + actor_template.name);
    }
    // A player may start with no weapon at all and play on items alone; an
    // agent always needs one, its controller fires the active slot.
    // Both fill at most every kernel weapon slot (KERNEL_MAX_WEAPON_SLOTS),
    // which is also what a player's weapon container holds.
    const bool is_player = actor_template.actor_type == kActorTypePlayer;
    const std::size_t min_weapon_slots = is_player ? 0u : 1u;
    const std::size_t max_weapon_slots = actor_template.weapon_ids.size();
    if (weapon_slots.size() < min_weapon_slots ||
        weapon_slots.size() > max_weapon_slots) {
        throw std::runtime_error(
            "actor template weapon_slots count must be " +
            std::to_string(min_weapon_slots) + " to " +
            std::to_string(max_weapon_slots) + ": " + actor_template.name);
    }
    actor_template.weapon_slot_count =
        static_cast<std::uint8_t>(weapon_slots.size());
    for (std::size_t index = 0; index < weapon_slots.size(); ++index) {
        const int authored_weapon_id = weapon_slots[index].as<int>();
        if (authored_weapon_id < 0 || authored_weapon_id > UINT8_MAX) {
            throw std::runtime_error(
                "actor template weapon id is out of uint8 range: " +
                actor_template.name);
        }
        const auto weapon_id =
            static_cast<std::uint8_t>(authored_weapon_id);
        if (!weapons.configured[weapon_id]) {
            throw std::runtime_error(
                "actor template references unknown weapon id: " +
                actor_template.name);
        }
        actor_template.weapon_ids[index] = weapon_id;
    }
    actor_template.active_weapon_slot =
        node["active_weapon_slot"]
            ? static_cast<std::uint8_t>(node["active_weapon_slot"].as<int>())
            : 0;
    // With no weapon the only valid active slot is 0, which names none.
    if (actor_template.weapon_slot_count == 0
            ? actor_template.active_weapon_slot != 0
            : actor_template.active_weapon_slot >= actor_template.weapon_slot_count) {
        throw std::runtime_error(
            "actor template active_weapon_slot is out of range: " +
            actor_template.name);
    }

    const bool has_inventory_slot_capacity =
        static_cast<bool>(node["inventory_slot_capacity"]);
    const bool has_inventory_slots = static_cast<bool>(node["inventory_slots"]);
    if (has_inventory_slot_capacity != has_inventory_slots) {
        throw std::runtime_error(
            "actor template inventory_slot_capacity and inventory_slots must "
            "be specified together: " + actor_template.name);
    }
    if (has_inventory_slot_capacity) {
        const std::uint32_t capacity =
            node["inventory_slot_capacity"].as<std::uint32_t>();
        if (capacity == 0 || capacity > UINT16_MAX) {
            throw std::runtime_error(
                "actor template inventory_slot_capacity must be in uint16 "
                "range: " + actor_template.name);
        }
        const YAML::Node inventory_slots = node["inventory_slots"];
        if (!inventory_slots.IsSequence()) {
            throw std::runtime_error(
                "actor template inventory_slots must be a sequence: " +
                actor_template.name);
        }
        if (inventory_slots.size() > capacity) {
            throw std::runtime_error(
                "actor template inventory_slots exceeds capacity: " +
                actor_template.name);
        }
        actor_template.inventory_slot_capacity =
            static_cast<std::uint16_t>(capacity);
        for (const YAML::Node& slot_node : inventory_slots) {
            if (!slot_node || !slot_node.IsMap()) {
                throw std::runtime_error(
                    "actor template inventory slot must be a mapping: " +
                    actor_template.name);
            }
            reject_unknown_keys(
                slot_node,
                {"item_template", "quantity"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                actor_template.actor_template_id);
            if (!slot_node["item_template"] || !slot_node["quantity"]) {
                throw std::runtime_error(
                    "actor template inventory slot requires item_template and "
                    "quantity: " + actor_template.name);
            }
            InventorySlotConfig slot;
            slot.item_template_ref =
                slot_node["item_template"].as<std::string>();
            slot.quantity = slot_node["quantity"].as<std::uint32_t>();
            actor_template.inventory_slots.push_back(std::move(slot));
        }
    }

    const YAML::Node animations = node["animations"];
    if (animations) {
        reject_unknown_keys(
            animations,
            {"idle", "chasing"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        if (animations["idle"]) {
            actor_template.animation_idle =
                animations["idle"].as<std::uint16_t>();
        }
        if (animations["chasing"]) {
            actor_template.animation_chasing =
                animations["chasing"].as<std::uint16_t>();
        }
    }
    const YAML::Node ai = node["ai"];
    if (ai) {
        ai_role_from_yaml(ai, &actor_template, path, source_kind);
    }
    actor_template.sentry =
        sentry_config_from_yaml(ai, actor_template, weapons, path, source_kind);
    actor_template.chaser =
        chaser_config_from_yaml(ai, actor_template, path, source_kind);
    actor_template.squad =
        squad_tuning_from_yaml(ai, actor_template, path, source_kind);
    actor_template.vision = vision_config_from_yaml(
        node["vision"],
        actor_template,
        colliders,
        path,
        source_kind);
    if (node["locomotion"] && !node["skeleton"]) {
        throw std::runtime_error(
            "actor template locomotion requires skeleton: " +
            actor_template.name);
    }
    if (node["skeleton"]) {
        const YAML::Node skeleton = node["skeleton"];
        reject_unknown_keys(
            skeleton,
            {
                "runtime_asset",
                "source_manifest",
                "content_hash",
                "collision_flags",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        if (!skeleton["runtime_asset"] || !skeleton["source_manifest"] ||
            !node["locomotion"]) {
            throw std::runtime_error(
                "skeleton requires runtime_asset, source_manifest and "
                "locomotion: " + actor_template.name);
        }
        SkeletonBindingConfig& binding = actor_template.skeleton;
        binding.runtime_asset =
            skeleton["runtime_asset"].as<std::string>();
        binding.source_manifest =
            skeleton["source_manifest"].as<std::string>();
        const auto asset = std::find_if(
            skeleton_assets.begin(),
            skeleton_assets.end(),
            [&binding](const SkeletonAssetConfig& candidate) {
                return candidate.manifest_reference ==
                           binding.source_manifest &&
                    candidate.runtime_reference == binding.runtime_asset;
            });
        if (asset == skeleton_assets.end()) {
            throw std::runtime_error(
                "unknown skeleton asset/manifest pair: " +
                binding.runtime_asset + " / " + binding.source_manifest);
        }
        if (skeleton["content_hash"] &&
            uint64_from_yaml(skeleton["content_hash"]) !=
                asset->content_hash) {
            throw std::runtime_error(
                "entity template skeleton content_hash mismatch: " +
                actor_template.name);
        }
        binding.enabled = true;
        binding.skeleton_asset_id = asset->skeleton_asset_id;
        binding.content_hash = asset->content_hash;
        binding.bone_count =
            static_cast<std::uint32_t>(asset->bones.size());
        // Bone identity is a fact about the rig, so it is read off the asset
        // rather than re-authored per template. A rig with no .rig.yaml has no
        // legs to walk and is rejected below.
        binding.root_bone = asset->root_bone;
        binding.body_bone = asset->body_bone;
        binding.root_bone_index = asset->root_bone_index;
        binding.body_bone_index = asset->body_bone_index;

        const YAML::Node locomotion = node["locomotion"];
        reject_unknown_keys(
            locomotion,
            {
                "type",
                "input_deadzone",
                "gait",
                "foothold",
                "body",
                "leg_defaults",
                "legs",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        if (!locomotion["type"] || !locomotion["gait"] ||
            !locomotion["foothold"] || !locomotion["legs"] ||
            !locomotion["legs"].IsSequence()) {
            throw std::runtime_error(
                "locomotion requires type, gait, and legs: " +
                actor_template.name);
        }
        if (asset->legs.empty()) {
            throw std::runtime_error(
                "skeleton asset " + asset->name +
                " declares no legs; it needs a .rig.yaml to be walked: " +
                actor_template.name);
        }
        binding.locomotion_type = locomotion["type"].as<std::string>();
        // Which way the model faces is a fact about the rig.
        binding.forward_axis = asset->forward_axis;
        binding.input_deadzone = locomotion["input_deadzone"]
            ? locomotion["input_deadzone"].as<float>()
            : 0.01f;
        if (binding.locomotion_type != "procedural_legged" ||
            binding.forward_axis != "positive_z" ||
            !std::isfinite(binding.input_deadzone) ||
            binding.input_deadzone < 0.0f || binding.input_deadzone >= 1.0f ||
            !std::isfinite(
                actor_template.movement_max_yaw_degrees_per_second) ||
            actor_template.movement_max_yaw_degrees_per_second <= 0.0f ||
            locomotion["legs"].size() == 0u ||
            locomotion["legs"].size() > KERNEL_MAX_SKELETON_LEGS) {
            throw std::runtime_error(
                "unsupported or invalid skeleton locomotion: " +
                actor_template.name);
        }
        // Legged locomotion turns the rig's forward axis to the direction of
        // travel, so the eyes look that way too. Left at the default -x, a
        // legged agent saw 90 degrees off its walk: it turned away from what it
        // walked to and lost sight of it.
        actor_template.vision.local_forward = KernelVec3{0.0f, 0.0f, 1.0f};
        // Per-leg tuning laid over the rig's legs. Defaults first, because all
        // three base rigs use one step height and reach ratio for every leg.
        float default_step_height = 0.0f;
        float default_max_reach_ratio = 0.95f;
        if (locomotion["leg_defaults"]) {
            const YAML::Node leg_defaults = locomotion["leg_defaults"];
            reject_unknown_keys(
                leg_defaults,
                {"step_height_meters", "max_reach_ratio"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                actor_template.actor_template_id);
            default_step_height = leg_defaults["step_height_meters"]
                ? leg_defaults["step_height_meters"].as<float>()
                : default_step_height;
            default_max_reach_ratio = leg_defaults["max_reach_ratio"]
                ? leg_defaults["max_reach_ratio"].as<float>()
                : default_max_reach_ratio;
        }
        // The rig fixes the leg order, so leg indices are the same for every
        // template that walks it. Entries here name a rig leg and may appear in
        // any order; every leg must be tuned exactly once.
        binding.legs.assign(asset->legs.size(), SkeletonLegConfig{});
        for (std::size_t rig_leg = 0u; rig_leg < asset->legs.size();
             ++rig_leg) {
            binding.legs[rig_leg].id = asset->legs[rig_leg].id;
            binding.legs[rig_leg].step_height_meters = default_step_height;
            binding.legs[rig_leg].max_reach_ratio = default_max_reach_ratio;
        }
        std::vector<bool> leg_tuned(asset->legs.size(), false);
        for (const YAML::Node& leg_node : locomotion["legs"]) {
            reject_unknown_keys(
                leg_node,
                {
                    "id",
                    "gait_group",
                    "step_height_meters",
                    "max_reach_ratio",
                },
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                actor_template.actor_template_id);
            if (!leg_node["id"]) {
                throw std::runtime_error(
                    "locomotion leg requires id: " + actor_template.name);
            }
            const std::string leg_id = leg_node["id"].as<std::string>();
            const auto rig_leg = std::find_if(
                asset->legs.begin(),
                asset->legs.end(),
                [&leg_id](const RigLegConfig& candidate) {
                    return candidate.id == leg_id;
                });
            if (rig_leg == asset->legs.end()) {
                throw std::runtime_error(
                    "locomotion leg " + leg_id + " is not a leg of rig " +
                    asset->name + ": " + actor_template.name);
            }
            const std::size_t leg_index = static_cast<std::size_t>(
                std::distance(asset->legs.begin(), rig_leg));
            if (leg_tuned[leg_index]) {
                throw std::runtime_error(
                    "duplicate locomotion leg id: " + leg_id);
            }
            leg_tuned[leg_index] = true;
            SkeletonLegConfig& leg = binding.legs[leg_index];
            leg.gait_group = leg_node["gait_group"]
                ? leg_node["gait_group"].as<std::uint32_t>()
                : 0u;
            leg.step_height_meters = leg_node["step_height_meters"]
                ? leg_node["step_height_meters"].as<float>()
                : default_step_height;
            leg.max_reach_ratio = leg_node["max_reach_ratio"]
                ? leg_node["max_reach_ratio"].as<float>()
                : default_max_reach_ratio;
            if (!std::isfinite(leg.step_height_meters) ||
                !std::isfinite(leg.max_reach_ratio) ||
                leg.step_height_meters < 0.0f ||
                leg.max_reach_ratio <= 0.0f || leg.max_reach_ratio > 1.0f) {
                throw std::runtime_error(
                    "invalid locomotion leg tuning: " + leg_id);
            }
        }
        if (std::find(leg_tuned.begin(), leg_tuned.end(), false) !=
            leg_tuned.end()) {
            throw std::runtime_error(
                "locomotion does not tune every leg of rig " + asset->name +
                ": " + actor_template.name);
        }

        const YAML::Node gait = locomotion["gait"];
        reject_unknown_keys(
            gait,
            {
                "type",
                "step_threshold_meters",
                "step_duration_ticks",
                "max_swinging_legs",
                "processing_order",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        if (!gait["type"] ||
            gait["type"].as<std::string>() != "displacement_threshold" ||
            !gait["step_threshold_meters"] ||
            !gait["step_duration_ticks"] ||
            !gait["max_swinging_legs"] || !gait["processing_order"] ||
            !gait["processing_order"].IsSequence()) {
            throw std::runtime_error(
                "locomotion gait requires displacement_threshold parameters: " +
                actor_template.name);
        }
        binding.step_threshold_meters =
            gait["step_threshold_meters"].as<float>();
        binding.step_duration_ticks =
            gait["step_duration_ticks"].as<std::uint32_t>();
        binding.max_swinging_legs =
            gait["max_swinging_legs"].as<std::uint32_t>();
        std::unordered_set<std::uint32_t> processing_order;
        for (const YAML::Node& leg_ref : gait["processing_order"]) {
            const std::string leg_id = leg_ref.as<std::string>();
            const auto leg = std::find_if(
                binding.legs.begin(),
                binding.legs.end(),
                [&leg_id](const SkeletonLegConfig& candidate) {
                    return candidate.id == leg_id;
                });
            if (leg == binding.legs.end()) {
                throw std::runtime_error(
                    "processing_order references undefined leg: " + leg_id);
            }
            const std::uint32_t leg_index = static_cast<std::uint32_t>(
                std::distance(binding.legs.begin(), leg));
            if (!processing_order.insert(leg_index).second) {
                throw std::runtime_error(
                    "processing_order repeats leg: " + leg_id);
            }
            binding.processing_order.push_back(leg_index);
        }
        if (binding.processing_order.size() != binding.legs.size() ||
            !std::isfinite(binding.step_threshold_meters) ||
            binding.step_threshold_meters <= 0.0f ||
            binding.step_duration_ticks == 0u ||
            binding.max_swinging_legs == 0u ||
            binding.max_swinging_legs > binding.legs.size()) {
            throw std::runtime_error(
                "invalid locomotion gait values: " + actor_template.name);
        }
        for (const SkeletonLegConfig& leg : binding.legs) {
            if (leg.gait_group >= binding.legs.size()) {
                throw std::runtime_error(
                    "locomotion gait_group is out of range: " +
                    actor_template.name);
            }
        }

        const YAML::Node foothold = locomotion["foothold"];
        reject_unknown_keys(
            foothold,
            {
                "query",
                "query_start_height_meters",
                "query_distance_meters",
                "candidate_offsets_meters",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            actor_template.actor_template_id);
        if (!foothold["query"] ||
            foothold["query"].as<std::string>() != "raycast" ||
            !foothold["query_start_height_meters"] ||
            !foothold["query_distance_meters"] ||
            !foothold["candidate_offsets_meters"] ||
            !foothold["candidate_offsets_meters"].IsSequence() ||
            foothold["candidate_offsets_meters"].size() == 0u ||
            foothold["candidate_offsets_meters"].size() >
                KERNEL_MAX_FOOTHOLD_CANDIDATES) {
            throw std::runtime_error(
                "invalid locomotion foothold query: " + actor_template.name);
        }
        binding.foothold_query_type = KernelFootholdQueryType_Raycast;
        binding.foothold_query_start_height_meters =
            foothold["query_start_height_meters"].as<float>();
        binding.foothold_query_distance_meters =
            foothold["query_distance_meters"].as<float>();
        if (!std::isfinite(binding.foothold_query_start_height_meters) ||
            binding.foothold_query_start_height_meters < 0.0f ||
            !std::isfinite(binding.foothold_query_distance_meters) ||
            binding.foothold_query_distance_meters <= 0.0f) {
            throw std::runtime_error(
                "invalid locomotion foothold distances: " +
                actor_template.name);
        }
        for (const YAML::Node& offset_node :
             foothold["candidate_offsets_meters"]) {
            if (!offset_node["x"] || !offset_node["z"]) {
                throw std::runtime_error(
                    "locomotion foothold candidate requires x/z: " +
                    actor_template.name);
            }
            const KernelVec2 offset{
                offset_node["x"].as<float>(),
                offset_node["z"].as<float>(),
            };
            if (!std::isfinite(offset.x) || !std::isfinite(offset.y)) {
                throw std::runtime_error(
                    "non-finite locomotion foothold candidate: " +
                    actor_template.name);
            }
            binding.foothold_candidate_offsets.push_back(offset);
        }

        // Optional body grounding follow. Absent = 0 (physics owns body height
        // and tilt; the legs read the resolved root only as a world anchor).
        const YAML::Node body = locomotion["body"];
        if (body) {
            reject_unknown_keys(
                body,
                {
                    "follow_speed",
                    "slope_alignment",
                    "stance_crouch_meters",
                },
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                actor_template.actor_template_id);
            binding.body_follow_speed =
                body["follow_speed"] ? body["follow_speed"].as<float>() : 0.0f;
            binding.slope_alignment = body["slope_alignment"]
                ? body["slope_alignment"].as<float>()
                : 0.0f;
            binding.stance_crouch_meters = body["stance_crouch_meters"]
                ? body["stance_crouch_meters"].as<float>()
                : 0.0f;
            if (!std::isfinite(binding.body_follow_speed) ||
                binding.body_follow_speed < 0.0f ||
                !std::isfinite(binding.slope_alignment) ||
                binding.slope_alignment < 0.0f ||
                binding.slope_alignment > 1.0f ||
                !std::isfinite(binding.stance_crouch_meters) ||
                binding.stance_crouch_meters < 0.0f) {
                throw std::runtime_error(
                    "invalid locomotion body follow values: " +
                    actor_template.name);
            }
        }

        // What this actor's rig colliders MEAN. The rig file says which bones
        // carry colliders and what shape they are; this says whose side they
        // are on and what may hit them, which is a property of the actor rather
        // than of the skeleton -- the same rig can be a hostile monster or a
        // friendly one. Absent means the actor takes no part in per-bone
        // collision even if its rig describes some.
        if (skeleton["collision_flags"]) {
            const YAML::Node flags = skeleton["collision_flags"];
            reject_unknown_keys(
                flags,
                {"purpose", "layer", "hit_zone"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                actor_template.actor_template_id);
            // layer is required rather than defaulted: this block exists to
            // state whose side these colliders are on, and collider_layer_from_yaml
            // would otherwise quietly answer "damageable" for an author who
            // simply forgot.
            if (!flags["layer"]) {
                throw std::runtime_error(
                    "skeleton collision_flags requires a layer: " +
                    actor_template.name);
            }
            binding.has_collision_flags = true;
            binding.collision_flags.purpose_flags =
                skeleton_collision_purpose_from_yaml(flags["purpose"]);
            binding.collision_flags.layer_mask =
                collider_layer_from_yaml(flags["layer"]);
            // The default for colliders whose rig entry says nothing.
            binding.collision_flags.hit_zone = hit_zone_from_yaml(
                flags["hit_zone"], actor_template.name);
            if (asset->colliders.empty()) {
                throw std::runtime_error(
                    "skeleton collision_flags set but rig " + asset->name +
                    " declares no colliders: " + actor_template.name);
            }
            // The tilt a follower cannot reproduce moves a foot by the tilt
            // times the stance radius, which is metres on these rigs -- so an
            // actor that puts colliders on its bones may not also opt into it.
            // See solve_legged_locomotion_follower_pose.
            if (binding.slope_alignment > 0.0f) {
                throw std::runtime_error(
                    "skeleton colliders require slope_alignment 0, since a "
                    "follower holds an identity tilt: " + actor_template.name);
            }
        }
    }
    // Whether an actor may carry this kind of spawner depends on its AI, which
    // apply_catalog_spawner_config checks once every template is loaded.
    actor_template.spawner = spawner_from_yaml(
        node["spawner"],
        path,
        source_kind,
        actor_template.actor_template_id);
    if (node["boss_phases"]) {
        actor_template.boss_phases =
            boss_phases_from_yaml(node["boss_phases"], actor_template.name);
    }
    // Last, since which kind of collider an actor needs depends on whether its
    // skeleton colliders are hit volumes.
    apply_actor_hit_collider(colliders, &actor_template);
    return actor_template;
}

void boss_reject_keys(const YAML::Node& node, std::initializer_list<const char*> keys,
                      const std::string& what) {
    if (!node || !node.IsMap()) {
        throw std::runtime_error(what + " must be a map");
    }
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (std::none_of(keys.begin(), keys.end(),
                         [&](const char* known) { return key == known; })) {
            throw std::runtime_error(what + " has an unknown key: " + key);
        }
    }
}

BossLocomotionConfig boss_locomotion_from_yaml(const YAML::Node& node) {
    boss_reject_keys(node, {"stop_distance_meters", "resume_distance_meters",
                               "retreat_trigger_meters"}, "boss_phases locomotion");
    BossLocomotionConfig locomotion;
    locomotion.stop_distance_meters = node["stop_distance_meters"].as<float>(0.0f);
    locomotion.resume_distance_meters = node["resume_distance_meters"].as<float>(0.0f);
    locomotion.retreat_trigger_meters = node["retreat_trigger_meters"].as<float>(0.0f);
    if (locomotion.stop_distance_meters < 0.0f ||
        locomotion.resume_distance_meters < locomotion.stop_distance_meters ||
        locomotion.retreat_trigger_meters < 0.0f) {
        throw std::runtime_error("boss_phases locomotion needs 0 <= stop <= resume");
    }
    return locomotion;
}

BossPhasesConfig boss_phases_from_yaml(const YAML::Node& node, const std::string& name) {
    const auto fail = [&](const std::string& what) {
        throw std::runtime_error("boss_phases " + what + ": " + name);
    };
    boss_reject_keys(node, {"hold_status", "portal", "quiet_weapons", "opening",
                               "max_open_portals", "max_live_units", "locomotion", "steps"}, "boss_phases");
    BossPhasesConfig phases;
    if (!node["hold_status"] || !node["steps"] || !node["steps"].IsSequence() ||
        node["steps"].size() == 0u) {
        fail("needs hold_status and steps");
    }
    phases.hold_status_ref = node["hold_status"].as<std::string>();
    if (node["portal"]) phases.portal_ref = node["portal"].as<std::string>();
    if (node["quiet_weapons"]) {
        for (const YAML::Node& weapon : node["quiet_weapons"]) {
            phases.quiet_weapon_ids.push_back(weapon.as<std::uint32_t>());
        }
    }
    if (const YAML::Node opening = node["opening"]) {
        boss_reject_keys(opening, {"status", "weapons"}, "boss_phases opening");
        if (!opening["status"] || !opening["weapons"] || !opening["weapons"].IsSequence() ||
            opening["weapons"].size() == 0u) {
            fail("opening needs status and weapons");
        }
        phases.opening_status_ref = opening["status"].as<std::string>();
        for (const YAML::Node& weapon : opening["weapons"]) {
            phases.opening_weapon_ids.push_back(weapon.as<std::uint32_t>());
        }
    }
    phases.max_open_portals = node["max_open_portals"].as<std::uint32_t>(4u);
    phases.max_live_units = node["max_live_units"].as<std::uint32_t>(0u);
    if (node["locomotion"]) {
        phases.locomotion = boss_locomotion_from_yaml(node["locomotion"]);
        phases.has_locomotion = true;
    }
    float last_below = 1.0f + 1e-6f;
    for (const YAML::Node& step_node : node["steps"]) {
        boss_reject_keys(step_node, {"below", "status", "gate", "hold_ticks",
                                        "hold_retreat_meters", "item", "portals",
                                        "locomotion", "shared"}, "boss_phases step");
        BossPhaseStepConfig step;
        if (!step_node["below"]) fail("step needs below");
        step.below = step_node["below"].as<float>();
        if (!(step.below > 0.0f && step.below < last_below)) {
            fail("steps must fall in (0, 1], each below the last");
        }
        last_below = step.below;
        if (step_node["status"]) step.status_ref = step_node["status"].as<std::string>();
        if (step_node["gate"]) step.gate_ref = step_node["gate"].as<std::string>();
        step.hold_ticks = step_node["hold_ticks"].as<std::uint32_t>(0u);
        step.hold_retreat_meters = step_node["hold_retreat_meters"].as<float>(0.0f);
        if (!step.gate_ref.empty() && step.hold_ticks == 0u) {
            fail("a gate needs hold_ticks to last");
        }
        if (step_node["item"]) step.item_ref = step_node["item"].as<std::string>();
        if (const YAML::Node portals = step_node["portals"]) {
            boss_reject_keys(portals, {"base", "per_player", "max", "every_ticks",
                                          "ring_meters", "units"}, "boss_phases portals");
            step.portals.base = portals["base"].as<std::uint32_t>(0u);
            step.portals.per_player = portals["per_player"].as<std::uint32_t>(0u);
            step.portals.max = portals["max"].as<std::uint32_t>(0u);
            step.portals.every_ticks = portals["every_ticks"].as<std::uint32_t>(0u);
            if (const YAML::Node ring = portals["ring_meters"]) {
                step.portals.ring_min_meters = ring["min"].as<float>();
                step.portals.ring_max_meters = ring["max"].as<float>();
            }
            for (const YAML::Node& unit : portals["units"]) {
                boss_reject_keys(unit, {"entity_template", "count"}, "boss_phases unit");
                step.portals.units.push_back(BossPortalUnitConfig{
                    unit["entity_template"].as<std::string>(), 0u,
                    unit["count"].as<std::uint32_t>(1u)});
            }
            if (step.portals.max == 0u || step.portals.units.empty() ||
                step.portals.ring_min_meters <= 0.0f ||
                step.portals.ring_max_meters < step.portals.ring_min_meters) {
                fail("portals need max > 0, units and 0 < ring min <= max");
            }
        }
        if (step_node["locomotion"]) {
            step.locomotion = boss_locomotion_from_yaml(step_node["locomotion"]);
            step.has_locomotion = true;
        }
        if (const YAML::Node shared = step_node["shared"]) {
            boss_reject_keys(shared, {"group", "max_active", "cooldown_ticks"},
                                "boss_phases shared");
            step.shared_group = shared["group"].as<std::string>();
            step.shared_max_active = shared["max_active"].as<std::uint32_t>();
            step.shared_cooldown_ticks = shared["cooldown_ticks"].as<std::uint32_t>();
            if (step.shared_group.empty() || step.shared_max_active == 0u ||
                step.shared_cooldown_ticks == 0u) {
                fail("shared needs group, max_active > 0, cooldown_ticks > 0");
            }
        }
        phases.steps.push_back(std::move(step));
    }
    return phases;
}

std::uint32_t projectile_template_id_from_ref(
    const YAML::Node& node,
    const std::vector<ProjectileTemplateConfig>& projectile_templates) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error("projectile_template reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    if (!value.empty() &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return std::isdigit(ch);
        })) {
        const std::uint32_t template_id =
            static_cast<std::uint32_t>(std::stoul(value));
        const auto found = std::find_if(
            projectile_templates.begin(),
            projectile_templates.end(),
            [template_id](const ProjectileTemplateConfig& candidate) {
                return candidate.definition.projectile_template_id ==
                    template_id;
            });
        if (found != projectile_templates.end()) return template_id;
        throw std::runtime_error("unknown projectile_template id: " + value);
    }
    const auto found = std::find_if(
        projectile_templates.begin(),
        projectile_templates.end(),
        [&value](const ProjectileTemplateConfig& candidate) {
            return candidate.name == value;
        });
    if (found == projectile_templates.end()) {
        throw std::runtime_error("unknown projectile_template name: " + value);
    }
    return found->definition.projectile_template_id;
}

// A game_rule node's `assault:`. Its templates are resolved with the rule's.
// spawn_group.at: one place, or a sequence of them tried in order --
//   {site: <tag>, index: <n>}      the n-th place stamp sites tagged so (0)
//   {point: <name>}                the place on that point's stamp (stamps.group)
//   {canopy: {layer: <1|2>, near: {x, z}}}  the platform nearest, on its deck
//   {ground: {x, z}}               the ground there
std::vector<GameRuleSpawnAnchor> game_rule_spawn_anchors_from_yaml(
    const YAML::Node& node, const std::string& what) {
    std::vector<GameRuleSpawnAnchor> anchors;
    const auto xz = [&](const YAML::Node& at, float* x, float* z) {
        if (!at || !at.IsMap() || !at["x"] || !at["z"] || at.size() != 2u) {
            throw std::runtime_error(what + " at needs {x, z}");
        }
        *x = at["x"].as<float>();
        *z = at["z"].as<float>();
        if (!std::isfinite(*x) || !std::isfinite(*z)) throw std::runtime_error(what + " at is not finite");
    };
    const auto one = [&](const YAML::Node& entry) {
        if (!entry.IsMap()) throw std::runtime_error(what + " at entries are mappings");
        GameRuleSpawnAnchor anchor;
        if (entry["site"]) {
            for (const auto& key : entry) {
                const std::string name = key.first.as<std::string>();
                if (name != "site" && name != "index") throw std::runtime_error(what + " at.site takes site and index");
            }
            anchor.kind = GameRuleSpawnAnchor::Kind::kSite;
            anchor.site = entry["site"].as<std::string>();
            anchor.index = entry["index"] ? entry["index"].as<std::uint32_t>() : 0u;
            if (anchor.site.empty()) throw std::runtime_error(what + " at.site is empty");
        } else if (entry["point"]) {
            if (entry.size() != 1u) throw std::runtime_error(what + " at.point stands alone");
            anchor.kind = GameRuleSpawnAnchor::Kind::kSite;
            anchor.point = entry["point"].as<std::string>();
            if (anchor.point.empty()) throw std::runtime_error(what + " at.point is empty");
        } else if (entry["canopy"]) {
            const YAML::Node canopy = entry["canopy"];
            if (entry.size() != 1u || !canopy.IsMap() || !canopy["layer"] || !canopy["near"] ||
                canopy.size() != 2u) {
                throw std::runtime_error(what + " at.canopy takes layer and near");
            }
            const std::uint32_t layer = canopy["layer"].as<std::uint32_t>();
            if (layer != 1u && layer != 2u) throw std::runtime_error(what + " at.canopy layer is 1 or 2");
            anchor.kind = GameRuleSpawnAnchor::Kind::kCanopy;
            anchor.layer = static_cast<std::uint8_t>(layer);
            xz(canopy["near"], &anchor.x, &anchor.z);
        } else if (entry["ground"]) {
            if (entry.size() != 1u) throw std::runtime_error(what + " at.ground stands alone");
            anchor.kind = GameRuleSpawnAnchor::Kind::kGround;
            xz(entry["ground"], &anchor.x, &anchor.z);
        } else {
            throw std::runtime_error(what + " at needs site, point, canopy or ground");
        }
        anchors.push_back(std::move(anchor));
    };
    if (node.IsSequence()) {
        for (const YAML::Node& entry : node) one(entry);
    } else {
        one(node);
    }
    if (anchors.empty()) throw std::runtime_error(what + " at is empty");
    return anchors;
}

GameRuleAssaultConfig game_rule_assault_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_id) {
    const auto only = [&](const YAML::Node& part, std::initializer_list<const char*> keys) {
        for (const char* key : keys) {
            if (!part || !part[key]) {
                throw std::runtime_error(std::string("game_rule assault requires ") + key);
            }
        }
    };
    reject_unknown_keys(
        node,
        {"interval_ticks", "max_live", "ring", "count", "seed", "composition", "portal"},
        path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, template_id);
    only(node, {"interval_ticks", "max_live", "ring", "count", "composition"});
    reject_unknown_keys(
        node["ring"], {"min_meters", "max_meters"},
        path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, template_id);
    only(node["ring"], {"min_meters", "max_meters"});
    reject_unknown_keys(
        node["count"], {"min", "max"},
        path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, template_id);
    only(node["count"], {"min", "max"});
    GameRuleAssaultConfig assault;
    assault.authored = true;
    assault.interval_ticks = node["interval_ticks"].as<std::uint32_t>();
    assault.max_live = node["max_live"].as<std::uint32_t>();
    assault.ring_min_meters = node["ring"]["min_meters"].as<float>();
    assault.ring_max_meters = node["ring"]["max_meters"].as<float>();
    assault.count_min = node["count"]["min"].as<std::uint32_t>();
    assault.count_max = node["count"]["max"].as<std::uint32_t>();
    assault.seed = node["seed"] ? node["seed"].as<std::uint32_t>() : 1u;
    if (node["portal"]) {
        assault.portal_ref = node["portal"].as<std::string>();
    }
    for (const YAML::Node& entry_node : node["composition"]) {
        reject_unknown_keys(
            entry_node, {"entity_template", "min", "max"},
            path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, template_id);
        only(entry_node, {"entity_template", "min", "max"});
        SpawnCompositionEntry entry;
        entry.entity_template_ref = entry_node["entity_template"].as<std::string>();
        entry.min_count = entry_node["min"].as<std::uint32_t>();
        entry.max_count = entry_node["max"].as<std::uint32_t>();
        assault.composition.push_back(std::move(entry));
    }
    if (assault.interval_ticks == 0u || assault.count_min == 0u ||
        assault.count_max > assault.max_live ||
        !std::isfinite(assault.ring_max_meters) || !(assault.ring_min_meters > 0.0f) ||
        !(assault.ring_min_meters <= assault.ring_max_meters)) {
        throw std::runtime_error("invalid game_rule assault values");
    }
    const std::string error = validate_spawn_composition(
        assault.composition, assault.count_min, assault.count_max);
    if (!error.empty()) {
        throw std::runtime_error("game_rule assault: " + error);
    }
    return assault;
}

// One of graph.guard_squads, named by `unlock: {type: guards, squad}`:
//   {members: [{entity_template, count}], kind, portal, distance: {min_meters,
//    max_meters}, leash: {meters, ticks}, seed}
GameRuleGuardsConfig game_rule_guards_from_yaml(
    const YAML::Node& node, const std::string& name, const std::string& path,
    std::uint32_t source_kind, std::uint32_t template_id) {
    const auto keys = [&](const YAML::Node& part, std::initializer_list<const char*> allowed) {
        reject_unknown_keys(
            part, allowed, path, source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, template_id);
    };
    const std::string what = "game_rule guard_squads " + name;
    if (!node.IsMap()) throw std::runtime_error(what + " must be a mapping");
    keys(node, {"members", "kind", "portal", "distance", "leash", "seed"});
    if (!node["members"] || !node["members"].IsSequence()) throw std::runtime_error(what + " needs members");
    GameRuleGuardsConfig guards;
    std::uint32_t total = 0;
    for (const YAML::Node& member : node["members"]) {
        keys(member, {"entity_template", "count"});
        if (!member["entity_template"]) throw std::runtime_error(what + " member needs entity_template");
        GameRuleGuardEntry entry;
        entry.entity_template_ref = member["entity_template"].as<std::string>();
        entry.count = member["count"] ? member["count"].as<std::uint32_t>() : 1u;
        if (entry.count == 0u || entry.count > kMaxGameRuleGuards) {
            throw std::runtime_error(what + " member count must be 1.." + std::to_string(kMaxGameRuleGuards));
        }
        total += entry.count;
        guards.members.push_back(std::move(entry));
    }
    if (total == 0u || total > kMaxGameRuleGuards) {
        throw std::runtime_error(what + " holds 1.." + std::to_string(kMaxGameRuleGuards) + " guards");
    }
    if (node["kind"]) {
        guards.kind = node["kind"].as<std::string>();
        if (guards.kind.empty() ||
            !std::all_of(guards.kind.begin(), guards.kind.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
            })) {
            throw std::runtime_error(what + " kind must be lowercase snake_case: " + guards.kind);
        }
        // The client hashes its icons' names the same way (game_server_types.h).
        guards.kind_id = stable_channel_id(guards.kind);
    }
    if (node["portal"]) guards.portal_ref = node["portal"].as<std::string>();
    if (const YAML::Node distance = node["distance"]) {
        keys(distance, {"min_meters", "max_meters"});
        if (distance["min_meters"]) guards.ring_min_meters = distance["min_meters"].as<float>();
        if (distance["max_meters"]) guards.ring_max_meters = distance["max_meters"].as<float>();
    }
    if (const YAML::Node leash = node["leash"]) {
        keys(leash, {"meters", "ticks"});
        if (leash["meters"]) guards.leash_meters = leash["meters"].as<float>();
        if (leash["ticks"]) guards.return_ticks = leash["ticks"].as<std::uint32_t>();
    }
    if (node["seed"]) guards.seed = node["seed"].as<std::uint32_t>();
    // The widest canopy platform is what the ring has to fit on.
    if (!std::isfinite(guards.ring_max_meters) || !std::isfinite(guards.leash_meters) ||
        !(guards.ring_min_meters > 0.0f) || !(guards.ring_min_meters <= guards.ring_max_meters) ||
        !(guards.ring_max_meters < guards.leash_meters) || guards.return_ticks == 0u) {
        throw std::runtime_error(what + " needs 0 < distance min <= max < leash meters and positive leash ticks");
    }
    return guards;
}

// `reward:` {type: items, item, count_by_players: [1p, 2p, 3p, 4p]} or
// {type: reveal}.
GameRuleRewardConfig game_rule_reward_from_yaml(
    const YAML::Node& node, const std::string& what, const std::string& path,
    std::uint32_t source_kind, std::uint32_t template_id) {
    if (!node.IsMap() || !node["type"]) throw std::runtime_error(what + " reward needs a type");
    reject_unknown_keys(
        node, {"type", "item", "count_by_players"}, path, source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, template_id);
    const std::string type = node["type"].as<std::string>();
    GameRuleRewardConfig reward;
    if (type == "reveal") {
        if (node.size() != 1u) throw std::runtime_error(what + " reveal reward takes nothing else");
        reward.type = GameRuleRewardType::kReveal;
        return reward;
    }
    if (type != "items") throw std::runtime_error(what + " reward type must be items or reveal: " + type);
    if (!node["item"]) throw std::runtime_error(what + " items reward needs an item");
    reward.type = GameRuleRewardType::kItems;
    reward.item_ref = node["item"].as<std::string>();
    if (const YAML::Node counts = node["count_by_players"]) {
        if (!counts.IsSequence() || counts.size() != reward.count_by_players.size()) {
            throw std::runtime_error(what + " count_by_players needs 4 counts, for 1 to 4 players");
        }
        for (std::size_t k = 0; k < reward.count_by_players.size(); ++k) {
            reward.count_by_players[k] = counts[k].as<std::uint32_t>();
            if (reward.count_by_players[k] == 0u || reward.count_by_players[k] > kMaxGameRuleRewardItems) {
                throw std::runtime_error(
                    what + " count_by_players must be 1.." + std::to_string(kMaxGameRuleRewardItems));
            }
        }
    }
    return reward;
}

EntityTemplateConfig entity_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    const WeaponCatalogConfig& weapons,
    const ColliderCatalogConfig& colliders,
    const std::vector<ProjectileTemplateConfig>& projectile_templates,
    const std::vector<PropPopulationRuleConfig>& prop_population_rules,
    const std::vector<SkeletonAssetConfig>& skeleton_assets) {
    const std::uint16_t entity_type =
        authored_entity_type_from_yaml(node["entity_type"]);
    if (entity_type == kEntityTypeActor) {
        EntityTemplateConfig entity_template =
            actor_template_from_yaml(
                node,
                path,
                source_kind,
                weapons,
                colliders,
                skeleton_assets);
        entity_template.entity_type = kEntityTypeActor;
        return entity_template;
    }

    if (entity_type == KernelEntityType_Prop) {
        reject_unknown_keys(
            node,
            {
                "id",
                "name",
                "entity_type",
                "server_only",
                "transform",
                "health",
                // A prop is what an impulse actually pushes, so it carries the
                // resistance the same way an actor does.
                "force_resistance",
                "physics",
                "interaction",
                "throw",
                "carry_offset",
                "lifecycle",
                "shelter",
                "portal",
                "loadout",
                "camp",
                "triggers",
                "spawner",
                "terminal_menu",
                "training_target",
                "rolling",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
        EntityTemplateConfig entity_template;
        entity_template.actor_template_id = node["id"].as<std::uint32_t>();
        entity_template.name = node["name"].as<std::string>();
        entity_template.entity_type = KernelEntityType_Prop;
        entity_template.server_only =
            node["server_only"] ? node["server_only"].as<bool>() : false;
        if (node["force_resistance"]) {
            entity_template.force_resistance =
                node["force_resistance"].as<float>();
        }
        entity_template.spawner = spawner_from_yaml(
            node["spawner"],
            path,
            source_kind,
            entity_template.actor_template_id);
        if (node["transform"]) {
            reject_unknown_keys(
                node["transform"],
                {"position"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (node["transform"]["position"]) {
                entity_template.transform_position =
                    vec3_from_yaml(node["transform"]["position"]);
            }
        }
        if (node["health"]) {
            reject_unknown_keys(
                node["health"],
                {"hp", "max_hp"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            entity_template.health.hp = node["health"]["hp"].as<std::uint16_t>();
            entity_template.health.max_hp =
                node["health"]["max_hp"].as<std::uint16_t>();
        }
        if (node["physics"]) {
            reject_unknown_keys(
                node["physics"],
                {"collider_template", "trigger_collider_template"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (node["physics"]["collider_template"]) {
                entity_template.collider_template_id = collider_template_id_from_ref(
                    node["physics"]["collider_template"], colliders);
            }
            if (node["physics"]["trigger_collider_template"]) {
                entity_template.trigger_collider_template_id =
                    collider_template_id_from_ref(
                        node["physics"]["trigger_collider_template"], colliders);
                const auto collider = std::find_if(
                    colliders.templates.begin(),
                    colliders.templates.end(),
                    [&](const ColliderTemplateConfig& candidate) {
                        return candidate.definition.template_id ==
                            entity_template.trigger_collider_template_id;
                    });
                if (collider == colliders.templates.end() ||
                    collider->definition.purpose_flags !=
                        KernelColliderPurpose_Trigger ||
                    (collider->definition.shape_type !=
                         KernelColliderShapeType_Aabb &&
                     collider->definition.shape_type !=
                         KernelColliderShapeType_OrientedBox)) {
                    throw std::runtime_error(
                        "trigger_collider_template must be a box with purpose: "
                        "trigger and nothing else: " + path);
                }
            }
        }
        entity_template.prop.struct_size = sizeof(entity_template.prop);
        entity_template.prop.interaction.struct_size =
            sizeof(entity_template.prop.interaction);
        if (node["lifecycle"]) {
            reject_unknown_keys(
                node["lifecycle"],
                {"lifetime_ticks", "population_group", "importance"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (!node["lifecycle"]["lifetime_ticks"] &&
                !node["lifecycle"]["population_group"]) {
                throw std::runtime_error(
                    "prop lifecycle requires lifetime_ticks or "
                    "population_group: " + path);
            }
            if (node["lifecycle"]["lifetime_ticks"]) {
                entity_template.prop.lifetime_ticks =
                    node["lifecycle"]["lifetime_ticks"].as<std::uint32_t>();
                if (entity_template.prop.lifetime_ticks == 0u) {
                    throw std::runtime_error(
                        "prop lifecycle lifetime_ticks must be positive: " +
                        path);
                }
            }
            if (node["lifecycle"]["population_group"]) {
                entity_template.prop.population_group_id =
                    prop_population_group_id_from_ref(
                        node["lifecycle"]["population_group"],
                        prop_population_rules);
            }
            // Who goes first when the group is full: lower first.
            if (node["lifecycle"]["importance"]) {
                if (!node["lifecycle"]["population_group"]) {
                    throw std::runtime_error(
                        "prop lifecycle importance requires population_group: " +
                        path);
                }
                const int importance = node["lifecycle"]["importance"].as<int>();
                if (importance < 0 || importance > UINT8_MAX) {
                    throw std::runtime_error(
                        "prop lifecycle importance must be 0 to 255: " + path);
                }
                entity_template.prop.importance =
                    static_cast<std::uint8_t>(importance);
            }
        }
        if (node["terminal_menu"]) {
            entity_template.terminal_menu = terminal_menu_from_yaml(
                node["terminal_menu"], path, source_kind, entity_template.actor_template_id);
        }
        if (node["training_target"]) {
            entity_template.training_target = training_target_from_yaml(
                node["training_target"], path, source_kind, entity_template.actor_template_id);
            if (entity_template.health.max_hp == 0u ||
                entity_template.training_target.return_ticks != 0u) {
                throw std::runtime_error(
                    "a prop's training_target needs health and takes no return_ticks: " + path);
            }
        }
        if (node["rolling"]) {
            entity_template.rolling = rolling_from_yaml(
                node["rolling"], path, source_kind, entity_template.actor_template_id);
        }
        // A loadout camp: what a player may pick to fill their inventory.
        if (node["loadout"]) {
            reject_unknown_keys(
                node["loadout"],
                {"options", "weapons"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            const YAML::Node options = node["loadout"]["options"];
            if (!options || !options.IsSequence() || options.size() == 0 ||
                options.size() > kMaxLoadoutOptions) {
                throw std::runtime_error(
                    "loadout options must be a sequence of 1 to " +
                    std::to_string(kMaxLoadoutOptions) + " entries: " + path);
            }
            for (const YAML::Node& option_node : options) {
                if (!option_node.IsMap()) {
                    throw std::runtime_error(
                        "loadout option must be a mapping: " + path);
                }
                reject_unknown_keys(
                    option_node,
                    {"item_template", "quantity"},
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                    entity_template.actor_template_id);
                if (!option_node["item_template"] || !option_node["quantity"]) {
                    throw std::runtime_error(
                        "loadout option requires item_template and quantity: " +
                        path);
                }
                InventorySlotConfig option;
                option.item_template_ref =
                    option_node["item_template"].as<std::string>();
                option.quantity = option_node["quantity"].as<std::uint32_t>();
                entity_template.loadout_options.push_back(std::move(option));
            }
            // Weapon items by name; a player takes at most one per category.
            if (const YAML::Node weapons = node["loadout"]["weapons"]) {
                if (!weapons.IsSequence() || weapons.size() > kMaxLoadoutOptions) {
                    throw std::runtime_error(
                        "loadout weapons must be a sequence of at most " +
                        std::to_string(kMaxLoadoutOptions) + " weapon items: " + path);
                }
                for (const YAML::Node& weapon_node : weapons) {
                    InventorySlotConfig weapon;
                    weapon.item_template_ref = weapon_node.as<std::string>();
                    weapon.quantity = 1;
                    entity_template.loadout_weapon_options.push_back(std::move(weapon));
                }
            }
        }
        // A temporary camp: the stock its occupants take from.
        if (node["camp"]) {
            reject_unknown_keys(
                node["camp"],
                {"stock"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            const YAML::Node stock = node["camp"]["stock"];
            if (!stock || !stock.IsSequence() || stock.size() == 0 ||
                stock.size() > kMaxCampStock) {
                throw std::runtime_error(
                    "camp stock must be a sequence of 1 to " +
                    std::to_string(kMaxCampStock) + " entries: " + path);
            }
            for (const YAML::Node& entry_node : stock) {
                if (!entry_node.IsMap()) {
                    throw std::runtime_error("camp stock entry must be a mapping: " + path);
                }
                reject_unknown_keys(
                    entry_node,
                    {"item_template", "quantity"},
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                    entity_template.actor_template_id);
                if (!entry_node["item_template"] || !entry_node["quantity"]) {
                    throw std::runtime_error(
                        "camp stock entry requires item_template and quantity: " + path);
                }
                InventorySlotConfig entry;
                entry.item_template_ref = entry_node["item_template"].as<std::string>();
                entry.quantity = entry_node["quantity"].as<std::uint32_t>();
                entity_template.camp_stock.push_back(std::move(entry));
            }
        }
        // What going inside this building means: how many it holds, and
        // whether enemies stop seeing the people in it.
        if (node["shelter"]) {
            reject_unknown_keys(
                node["shelter"],
                {"capacity", "hide_occupants_from_vision"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (node["shelter"]["capacity"]) {
                entity_template.shelter_capacity =
                    node["shelter"]["capacity"].as<std::uint32_t>();
                if (entity_template.shelter_capacity == 0u ||
                    entity_template.shelter_capacity >
                        KERNEL_MAX_SHELTER_CAPACITY) {
                    throw std::runtime_error(
                        "shelter capacity must be between 1 and " +
                        std::to_string(KERNEL_MAX_SHELTER_CAPACITY) + ": " +
                        path);
                }
            }
            if (node["shelter"]["hide_occupants_from_vision"]) {
                entity_template.shelter_hides_occupants =
                    node["shelter"]["hide_occupants_from_vision"].as<bool>()
                    ? 1u
                    : 0u;
            }
        }
        if (node["portal"]) {
            const YAML::Node portal = node["portal"];
            reject_unknown_keys(
                portal,
                {
                    "exit_template",
                    "destination",
                    "forward",
                    "arrival_grace_ticks",
                    "arrival_immunity_ticks",
                },
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (entity_template.entity_type != KernelEntityType_Prop) {
                throw std::runtime_error("portal is only supported on props: " + path);
            }
            if (!portal["destination"] || !portal["forward"]) {
                throw std::runtime_error(
                    "portal requires destination and forward: " + path);
            }
            entity_template.portal.struct_size = sizeof(KernelPortalDefinition);
            entity_template.portal.destination = vec3_from_yaml(portal["destination"]);
            KernelVec3 forward = vec3_from_yaml(portal["forward"]);
            const float length = std::sqrt(
                forward.x * forward.x + forward.y * forward.y +
                forward.z * forward.z);
            // Level, or down: an arrival facing up has nowhere to go.
            if (!std::isfinite(length) || length < 0.0001f || forward.y > 0.0f) {
                throw std::runtime_error(
                    "portal forward must be non-zero and level or downward "
                    "(y <= 0): " + path);
            }
            forward.x /= length;
            forward.y /= length;
            forward.z /= length;
            entity_template.portal.forward = forward;
            if (portal["exit_template"]) {
                entity_template.portal_exit_template_ref =
                    portal["exit_template"].as<std::string>();
            }
            if (portal["arrival_grace_ticks"]) {
                entity_template.portal.arrival_grace_ticks =
                    portal["arrival_grace_ticks"].as<std::uint32_t>();
            }
            if (portal["arrival_immunity_ticks"]) {
                entity_template.portal.arrival_immunity_ticks =
                    portal["arrival_immunity_ticks"].as<std::uint32_t>();
            }
        }
        if (node["interaction"]) {
            reject_unknown_keys(
                node["interaction"],
                {"capabilities", "range", "line_of_sight_required",
                 "blocking_mask"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (!node["interaction"]["capabilities"].IsSequence()) {
                throw std::runtime_error(
                    "prop interaction capabilities must be a sequence: " + path);
            }
            for (const YAML::Node& capability :
                 node["interaction"]["capabilities"]) {
                entity_template.prop.interaction.capability_flags |=
                    item_capability_from_yaml(capability.as<std::string>());
            }
            entity_template.prop.interaction.interaction_range =
                node["interaction"]["range"].as<float>();
            entity_template.prop.interaction.line_of_sight_required =
                node["interaction"]["line_of_sight_required"] &&
                    node["interaction"]["line_of_sight_required"].as<bool>()
                ? 1u
                : 0u;
            entity_template.prop.interaction.line_of_sight_blocking_mask =
                node["interaction"]["blocking_mask"]
                ? collision_mask_from_yaml(node["interaction"]["blocking_mask"])
                : 0u;
            require_supported_collision_mask(
                entity_template.prop.interaction.line_of_sight_blocking_mask,
                KERNEL_COLLISION_MASK_ACTOR |
                    KERNEL_COLLISION_MASK_STATIC_WORLD,
                "prop interaction blocking_mask");
        }
        if (node["throw"]) {
            reject_unknown_keys(
                node["throw"],
                {"trajectory_projectile"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (!node["throw"]["trajectory_projectile"]) {
                throw std::runtime_error(
                    "prop throw requires trajectory_projectile: " + path);
            }
            entity_template.prop.throw_trajectory_projectile_template_id =
                projectile_template_id_from_ref(
                    node["throw"]["trajectory_projectile"],
                    projectile_templates);
        }
        if (node["carry_offset"]) {
            const KernelVec3 offset = vec3_from_yaml(node["carry_offset"]);
            entity_template.prop.carry_offset_x = offset.x;
            entity_template.prop.carry_offset_y = offset.y;
            entity_template.prop.carry_offset_z = offset.z;
        }
        if (node["triggers"]) {
            reject_unknown_keys(
                node["triggers"],
                {
                    "on_activated",
                    "on_collision",
                    "on_health_depleted",
                    "on_destroy_entity",
                    "on_enter",
                    "on_overlap",
                    "on_exit",
                },
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                entity_template.actor_template_id);
            if (node["triggers"]["on_activated"]) {
                entity_template.activated_trigger = trigger_binding_from_yaml(
                    node["triggers"]["on_activated"],
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                    entity_template.actor_template_id);
            }
            if (node["triggers"]["on_collision"]) {
                const YAML::Node collision =
                    node["triggers"]["on_collision"];
                if (!collision["collision_mask"]) {
                    throw std::runtime_error(
                        "on_collision requires collision_mask: " + path);
                }
                entity_template.collision_trigger_mask =
                    collision_mask_from_yaml(collision["collision_mask"]);
                require_supported_collision_mask(
                    entity_template.collision_trigger_mask,
                    KERNEL_COLLISION_MASK_ACTOR |
                        KERNEL_COLLISION_MASK_STATIC_WORLD |
                        KERNEL_COLLISION_LAYER_LIMB,
                    "on_collision");
                entity_template.collision_trigger = trigger_binding_from_yaml(
                    collision,
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                    entity_template.actor_template_id,
                    true);
            }
            // A trigger volume's three triggers watch one set of actors, so
            // they share what counts: every one names the same collision_mask
            // and instigators.
            bool volume_trigger_seen = false;
            for (const auto& [key, binding] :
                 std::initializer_list<std::pair<const char*, TriggerBindingConfig*>>{
                     {"on_enter", &entity_template.enter_trigger},
                     {"on_overlap", &entity_template.overlap_trigger},
                     {"on_exit", &entity_template.exit_trigger},
                 }) {
                const YAML::Node trigger = node["triggers"][key];
                if (!trigger) {
                    continue;
                }
                if (!trigger["collision_mask"]) {
                    throw std::runtime_error(
                        std::string(key) + " requires collision_mask: " + path);
                }
                const std::uint32_t mask =
                    collision_mask_from_yaml(trigger["collision_mask"]);
                require_supported_collision_mask(
                    mask, KERNEL_COLLISION_MASK_ACTOR, key);
                if (mask == 0u) {
                    throw std::runtime_error(
                        std::string(key) + " collision_mask names no camp: " + path);
                }
                std::uint32_t instigators = KernelOverlapInstigators_Actors;
                if (trigger["instigators"]) {
                    const std::string value = trigger["instigators"].as<std::string>();
                    if (value == "players") {
                        instigators = KernelOverlapInstigators_Players;
                    } else if (value != "actors") {
                        throw std::runtime_error(
                            std::string(key) +
                            " instigators must be players or actors: " + path);
                    }
                }
                if (volume_trigger_seen &&
                    (mask != entity_template.overlap_trigger_mask ||
                     instigators != entity_template.overlap_trigger_instigators)) {
                    throw std::runtime_error(
                        "on_enter, on_overlap and on_exit must share collision_mask "
                        "and instigators: " + path);
                }
                volume_trigger_seen = true;
                entity_template.overlap_trigger_mask = mask;
                entity_template.overlap_trigger_instigators = instigators;
                *binding = trigger_binding_from_yaml(
                    trigger,
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                    entity_template.actor_template_id,
                    true,
                    true);
            }
            if (volume_trigger_seen &&
                entity_template.trigger_collider_template_id == 0u) {
                throw std::runtime_error(
                    "on_enter, on_overlap and on_exit need "
                    "physics.trigger_collider_template: " + path);
            }
            if (node["triggers"]["on_health_depleted"]) {
                entity_template.health_depleted_trigger =
                    trigger_binding_from_yaml(
                        node["triggers"]["on_health_depleted"],
                        path,
                        source_kind,
                        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                        entity_template.actor_template_id);
            }
            if (node["triggers"]["on_destroy_entity"]) {
                entity_template.destroy_entity_trigger =
                    trigger_binding_from_yaml(
                        node["triggers"]["on_destroy_entity"],
                        path,
                        source_kind,
                        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                        entity_template.actor_template_id);
            }
        }
        return entity_template;
    }

    reject_unknown_keys(
        node,
        {
            "id",
            "name",
            "entity_type",
            "server_only",
            "transform",
            "ai",
            "director",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR);
    EntityTemplateConfig entity_template;
    entity_template.actor_template_id = node["id"].as<std::uint32_t>();
    entity_template.name = node["name"].as<std::string>();
    entity_template.entity_type = KernelEntityType_Director;
    entity_template.server_only =
        node["server_only"] ? node["server_only"].as<bool>() : true;

    if (node["transform"]) {
        reject_unknown_keys(
            node["transform"],
            {"position"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            entity_template.actor_template_id);
        if (node["transform"]["position"]) {
            entity_template.transform_position =
                vec3_from_yaml(node["transform"]["position"]);
        }
    }
    entity_template.director_spawn_position = entity_template.transform_position;

    const YAML::Node ai = node["ai"];
    if (!ai || !ai["controller"]) {
        throw std::runtime_error("director template requires ai.controller: " +
                                 entity_template.name);
    }
    reject_unknown_keys(
        ai,
        {
            "controller",
            "profile",
            "tick_interval",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        entity_template.actor_template_id);
    const std::string controller = ai["controller"].as<std::string>();
    if (controller != "director") {
        throw std::runtime_error("director template requires ai.controller: director");
    }
    entity_template.ai_controller_type = kAiControllerTypeDirector;
    entity_template.ai_tick_interval =
        ai["tick_interval"] ? ai["tick_interval"].as<std::uint32_t>() : 1u;

    const YAML::Node director = node["director"];
    if (!director) {
        throw std::runtime_error("director template requires director block: " +
                                 entity_template.name);
    }
    reject_unknown_keys(
        director,
        {"kind", "spawn", "graph"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        entity_template.actor_template_id);
    const std::string kind =
        director["kind"] ? director["kind"].as<std::string>() : std::string{};
    if (kind != "world_rule" && kind != "game_rule") {
        throw std::runtime_error("unsupported director.kind: " + kind);
    }
    entity_template.director_kind = kind == "world_rule"
        ? AuthoredDirectorKind::kWorldRule
        : AuthoredDirectorKind::kGameRule;
    if (kind == "game_rule") {
        if (director["spawn"] || !director["graph"]) {
            throw std::runtime_error(
                "game_rule director requires graph and must not define spawn: " +
                entity_template.name);
        }
        const YAML::Node graph = director["graph"];
        reject_unknown_keys(
            graph,
            {"nodes", "hold_drops", "assaults", "guard_squads", "altars"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE,
            entity_template.actor_template_id);
        const YAML::Node nodes = graph["nodes"];
        if (!nodes || !nodes.IsSequence() || nodes.size() == 0u ||
            nodes.size() > kMaxGameRuleNodes) {
            throw std::runtime_error(
                "game_rule graph requires 1..64 nodes: " + entity_template.name);
        }
        // graph.hold_drops: {item, count}, put down round every hold that
        // completes, one of each apart, for the players to pick up.
        if (const YAML::Node drops = graph["hold_drops"]) {
            if (!drops.IsMap() || !drops["item"] || !drops["count"]) {
                throw std::runtime_error("game_rule hold_drops needs item and count: " + entity_template.name);
            }
            reject_unknown_keys(
                drops,
                {"item", "count"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE,
                entity_template.actor_template_id);
            entity_template.game_rule_hold_drop_ref = drops["item"].as<std::string>();
            entity_template.game_rule_hold_drop_count = drops["count"].as<std::uint32_t>();
            if (entity_template.game_rule_hold_drop_count == 0u ||
                entity_template.game_rule_hold_drop_count > kMaxGameRuleHoldDrops) {
                throw std::runtime_error("game_rule hold_drops count must be 1..8: " + entity_template.name);
            }
        }
        // graph.assaults: named assaults a node names instead of writing out.
        const YAML::Node assault_presets = graph["assaults"];
        if (assault_presets && !assault_presets.IsMap()) {
            throw std::runtime_error("game_rule assaults must be a mapping: " + entity_template.name);
        }
        // graph.guard_squads: what `unlock: {type: guards, squad}` names.
        std::unordered_map<std::string, GameRuleGuardsConfig> guard_squads;
        if (const YAML::Node squads = graph["guard_squads"]) {
            if (!squads.IsMap()) {
                throw std::runtime_error("game_rule guard_squads must be a mapping: " + entity_template.name);
            }
            for (const auto& squad : squads) {
                const std::string name = squad.first.as<std::string>();
                guard_squads[name] = game_rule_guards_from_yaml(
                    squad.second, name, path, source_kind, entity_template.actor_template_id);
            }
        }
        // `unlock:` {type: hold, ticks, radius, offset}, {type: guards, squad},
        // {type: wait, ticks} or {type: instant}, onto the node.
        const auto read_unlock = [&](const YAML::Node& unlock, const std::string& id, auto* node_config) {
            const std::string what = "game_rule node " + id + " unlock";
            const auto keys = [&](std::initializer_list<const char*> allowed) {
                reject_unknown_keys(
                    unlock, allowed, path, source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, entity_template.actor_template_id);
            };
            if (!unlock.IsMap() || !unlock["type"]) throw std::runtime_error(what + " needs a type");
            const std::string type = unlock["type"].as<std::string>();
            if (type == "hold") {
                keys({"type", "ticks", "radius", "offset"});
                if (!unlock["ticks"] || !unlock["radius"]) {
                    throw std::runtime_error(what + " hold needs ticks and radius");
                }
                node_config->hold_ticks = unlock["ticks"].as<std::uint32_t>();
                node_config->hold_radius = unlock["radius"].as<float>();
                if (unlock["offset"]) node_config->hold_offset = vec3_from_yaml(unlock["offset"]);
                if (node_config->hold_ticks == 0u || !std::isfinite(node_config->hold_radius) ||
                    node_config->hold_radius <= 0.0f) {
                    throw std::runtime_error(what + " hold ticks and radius must be positive");
                }
            } else if (type == "guards") {
                keys({"type", "squad"});
                if (!unlock["squad"]) throw std::runtime_error(what + " guards needs a squad");
                const std::string squad = unlock["squad"].as<std::string>();
                const auto found = guard_squads.find(squad);
                if (found == guard_squads.end()) {
                    throw std::runtime_error(what + " names no guard squad: " + squad);
                }
                node_config->guards = found->second;
            } else if (type == "wait") {
                keys({"type", "ticks"});
                node_config->wait_ticks = unlock["ticks"] ? unlock["ticks"].as<std::uint32_t>() : 0u;
                if (node_config->wait_ticks == 0u) {
                    throw std::runtime_error(what + " wait needs positive ticks");
                }
            } else if (type == "instant") {
                keys({"type"});
            } else {
                throw std::runtime_error(what + " type must be hold, guards, wait or instant: " + type);
            }
        };
        // A name, or {use: <name>, ...} for the named one with the keys given
        // here in place of its own (a seed, say), or one written out.
        const auto read_assault = [&](const YAML::Node& authored, const std::string& id) {
            YAML::Node assault = authored;
            const bool named = assault.IsScalar() || (assault.IsMap() && assault["use"]);
            if (named) {
                const std::string name =
                    (assault.IsScalar() ? assault : assault["use"]).as<std::string>();
                if (!assault_presets || !assault_presets[name]) {
                    throw std::runtime_error("game_rule node " + id + " names no assault: " + name);
                }
                // A clone: assigning into the preset's node writes through
                // to the preset itself.
                YAML::Node merged = YAML::Clone(assault_presets[name]);
                if (assault.IsMap()) {
                    for (const auto& entry : assault) {
                        const std::string key = entry.first.as<std::string>();
                        if (key != "use") merged[key] = YAML::Clone(entry.second);
                    }
                }
                assault = merged;
            }
            return game_rule_assault_from_yaml(
                assault, path, source_kind, entity_template.actor_template_id);
        };
        std::unordered_map<std::string, std::uint32_t> node_ids;
        std::unordered_set<std::string> groups;
        for (std::size_t index = 0u; index < nodes.size(); ++index) {
            const YAML::Node authored = nodes[index];
            reject_unknown_keys(
                authored,
                {"id", "on_activate", "condition", "assault", "patrol_stage", "patrol_combat", "boss", "optional",
                 "unlock", "reward", "next"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE,
                entity_template.actor_template_id);
            if (!authored["id"] || !authored["condition"] ||
                (authored["on_activate"] &&
                 (!authored["on_activate"].IsSequence() ||
                  authored["on_activate"].size() != 1u))) {
                throw std::runtime_error(
                    "game_rule node requires id, condition, and at most one on_activate effect");
            }
            ActorTemplateConfig::GameRuleNodeConfig node_config;
            node_config.node_id = static_cast<std::uint32_t>(index + 1u);
            node_config.id = authored["id"].as<std::string>();
            if (node_config.id.empty() ||
                !node_ids.emplace(node_config.id, node_config.node_id).second) {
                throw std::runtime_error("duplicate or empty game_rule node id");
            }
            if (authored["patrol_stage"]) {
                if (authored["patrol_stage"].as<std::string>() != "last") {
                    throw std::runtime_error(
                        "game_rule patrol_stage must be last: " + node_config.id);
                }
                node_config.patrols_last_stage = true;
            }
            const YAML::Node condition = authored["condition"];
            reject_unknown_keys(
                condition,
                {"type", "group", "count", "ticks", "hold_ticks", "hold_radius", "hold_offset", "hold_reward"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE,
                entity_template.actor_template_id);
            if (!condition["type"]) {
                throw std::runtime_error(
                    "game_rule condition requires type");
            }
            const std::string condition_type =
                condition["type"].as<std::string>();
            if (condition["ticks"] && condition_type != "countdown") {
                throw std::runtime_error("only a countdown condition takes ticks");
            }
            if (condition["hold_ticks"] || condition["hold_radius"] || condition["hold_offset"] ||
                condition["hold_reward"]) {
                if (condition_type != "group_activated" || !condition["hold_ticks"] ||
                    !condition["hold_radius"]) {
                    throw std::runtime_error(
                        "hold_ticks and hold_radius go together, on group_activated");
                }
                node_config.hold_ticks = condition["hold_ticks"].as<std::uint32_t>();
                node_config.hold_radius = condition["hold_radius"].as<float>();
                if (condition["hold_offset"]) {
                    node_config.hold_offset = vec3_from_yaml(condition["hold_offset"]);
                }
                if (condition["hold_reward"]) {
                    node_config.reward.type = GameRuleRewardType::kItems;
                    node_config.reward.item_ref = condition["hold_reward"].as<std::string>();
                    node_config.reward_must_be_weapon = true;
                }
                if (node_config.hold_ticks == 0u || !std::isfinite(node_config.hold_radius) ||
                    node_config.hold_radius <= 0.0f) {
                    throw std::runtime_error("hold_ticks and hold_radius must be positive");
                }
            }
            if (authored["unlock"] || authored["reward"]) {
                if (condition_type != "group_activated") {
                    throw std::runtime_error(
                        "game_rule unlock and reward need a group_activated condition: " + node_config.id);
                }
                if (authored["unlock"] && condition["hold_ticks"]) {
                    throw std::runtime_error(
                        "game_rule node takes unlock or condition.hold_ticks, not both: " + node_config.id);
                }
                if (authored["reward"] && condition["hold_reward"]) {
                    throw std::runtime_error(
                        "game_rule node takes reward or condition.hold_reward, not both: " + node_config.id);
                }
                if (authored["unlock"]) read_unlock(authored["unlock"], node_config.id, &node_config);
                if (authored["reward"]) {
                    node_config.reward = game_rule_reward_from_yaml(
                        authored["reward"], "game_rule node " + node_config.id, path, source_kind,
                        entity_template.actor_template_id);
                }
            }
            if (authored["patrol_combat"]) {
                node_config.patrol_combat = authored["patrol_combat"].as<bool>();
                // The zone is the hold's, or the guards': without one there is
                // nowhere to be.
                if (node_config.patrol_combat && node_config.hold_ticks == 0u &&
                    !node_config.guards.authored()) {
                    throw std::runtime_error(
                        "game_rule patrol_combat needs a hold or guards: " + node_config.id);
                }
            }
            if (authored["optional"]) {
                node_config.optional = authored["optional"].as<bool>();
            }
            if (const YAML::Node boss = authored["boss"]) {
                // The king altar (R3): the fight runs beside a hold.
                if (node_config.hold_ticks == 0u) {
                    throw std::runtime_error("game_rule boss needs a hold: " + node_config.id);
                }
                reject_unknown_keys(
                    boss,
                    {"entity_template", "distance", "time_limit_ticks", "combat_radius", "must_defeat",
                     "exit_gate", "after_charge"},
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE,
                    entity_template.actor_template_id);
                if (!boss["entity_template"] || !boss["time_limit_ticks"]) {
                    throw std::runtime_error(
                        "game_rule boss needs entity_template and time_limit_ticks: " + node_config.id);
                }
                node_config.boss_entity_template_ref = boss["entity_template"].as<std::string>();
                node_config.boss.time_limit_ticks = boss["time_limit_ticks"].as<std::uint32_t>();
                node_config.boss.distance_meters = boss["distance"] ? boss["distance"].as<float>() : 0.0f;
                node_config.boss.combat_radius =
                    boss["combat_radius"] ? boss["combat_radius"].as<float>() : 0.0f;
                if (node_config.boss_entity_template_ref.empty() ||
                    node_config.boss.time_limit_ticks == 0u ||
                    !std::isfinite(node_config.boss.distance_meters) ||
                    node_config.boss.distance_meters < 0.0f ||
                    !std::isfinite(node_config.boss.combat_radius) ||
                    node_config.boss.combat_radius < 0.0f) {
                    throw std::runtime_error(
                        "game_rule boss needs a template, positive time_limit_ticks, and distance and combat_radius of 0 or more: " +
                        node_config.id);
                }
                node_config.boss.must_defeat = boss["must_defeat"] && boss["must_defeat"].as<bool>();
                if (const YAML::Node gate = boss["exit_gate"]) {
                    reject_unknown_keys(
                        gate, {"distance"}, path, source_kind,
                        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, entity_template.actor_template_id);
                    if (!gate["distance"] || !std::isfinite(gate["distance"].as<float>()) ||
                        gate["distance"].as<float>() < 0.0f) {
                        throw std::runtime_error("game_rule boss exit_gate needs a distance of 0 or more: " +
                            node_config.id);
                    }
                    node_config.boss.exit_gate_distance_meters = gate["distance"].as<float>();
                }
                if (const YAML::Node late = boss["after_charge"]) {
                    reject_unknown_keys(
                        late, {"income_share", "assault"}, path, source_kind,
                        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, entity_template.actor_template_id);
                    if (const YAML::Node income = late["income_share"]) {
                        reject_unknown_keys(
                            income, {"start", "step", "every_ticks", "max"}, path, source_kind,
                            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, entity_template.actor_template_id);
                        GameRuleIncomeRampConfig& ramp = node_config.boss.after_charge_income;
                        ramp.authored = true;
                        ramp.start = income["start"] ? income["start"].as<float>() : 0.5f;
                        ramp.step = income["step"] ? income["step"].as<float>() : 0.0f;
                        ramp.every_ticks = income["every_ticks"] ? income["every_ticks"].as<std::uint32_t>() : 0u;
                        ramp.max = income["max"] ? income["max"].as<float>() : ramp.start;
                        if (!std::isfinite(ramp.start) || !std::isfinite(ramp.step) ||
                            !std::isfinite(ramp.max) || ramp.start < 0.0f || ramp.step < 0.0f ||
                            ramp.max < ramp.start || ramp.max > 4.0f ||
                            (ramp.step > 0.0f && ramp.every_ticks == 0u)) {
                            throw std::runtime_error(
                                "game_rule boss after_charge.income_share needs 0 <= start <= max <= 4, "
                                "step >= 0 and every_ticks with a step: " + node_config.id);
                        }
                        if (!node_config.patrol_combat) {
                            throw std::runtime_error(
                                "game_rule boss after_charge.income_share needs patrol_combat: " +
                                node_config.id);
                        }
                    }
                    if (late["assault"]) {
                        node_config.boss.after_charge_assault = game_rule_assault_from_yaml(
                            late["assault"], path, source_kind, entity_template.actor_template_id);
                    }
                }
            }
            if (authored["assault"]) {
                if (condition_type != "countdown" && node_config.hold_ticks == 0u) {
                    throw std::runtime_error(
                        "game_rule assault needs a countdown or a hold: " + node_config.id);
                }
                node_config.assault = read_assault(authored["assault"], node_config.id);
            }
            if (condition_type == "group_eliminated" ||
                condition_type == "group_activated") {
                if (!condition["group"] || condition["count"]) {
                    throw std::runtime_error(
                        condition_type + " requires group and must not define count");
                }
                node_config.condition_type = condition_type == "group_activated"
                    ? kGameRuleConditionGroupActivated
                    : kGameRuleConditionGroupEliminated;
                node_config.group = condition["group"].as<std::string>();
                node_config.group_id = node_config.node_id;
                if (node_config.group.empty() ||
                    !groups.insert(node_config.group).second) {
                    throw std::runtime_error(
                        "duplicate or empty game_rule group");
                }
            } else if (condition_type == "countdown") {
                if (!condition["ticks"] || condition["group"] || condition["count"] ||
                    condition["ticks"].as<std::uint32_t>() == 0u) {
                    throw std::runtime_error(
                        "countdown requires positive ticks and nothing else");
                }
                node_config.condition_type = kGameRuleConditionCountdown;
                node_config.condition_count = condition["ticks"].as<std::uint32_t>();
            } else if (condition_type == "player_count_at_least") {
                if (!condition["count"] || condition["group"]) {
                    throw std::runtime_error(
                        "player_count_at_least requires count and must not define group");
                }
                node_config.condition_type =
                    kGameRuleConditionPlayerCountAtLeast;
                node_config.condition_count =
                    condition["count"].as<std::uint32_t>();
                if (node_config.condition_count == 0u) {
                    throw std::runtime_error(
                        "player_count_at_least count must be greater than zero");
                }
            } else {
                throw std::runtime_error(
                    "unsupported game_rule condition: " + condition_type);
            }
            if (authored["on_activate"]) {
                if (node_config.group.empty()) {
                    throw std::runtime_error(
                        condition_type + " node must not define on_activate");
                }
                const YAML::Node effect = authored["on_activate"][0];
                reject_unknown_keys(
                    effect,
                    {"type", "group", "count", "entity_template", "position", "at", "radius", "seed",
                     "behavior", "mount", "patrol_route"},
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE,
                    entity_template.actor_template_id);
                if (!effect["type"] ||
                    effect["type"].as<std::string>() != "spawn_group" ||
                    !effect["group"] ||
                    effect["group"].as<std::string>() != node_config.group ||
                    !effect["count"] || !effect["entity_template"]) {
                    throw std::runtime_error(
                        "game_rule node requires one matching spawn_group effect");
                }
                node_config.has_spawn_effect = true;
                node_config.spawn_count = effect["count"].as<std::uint32_t>();
                node_config.spawn_entity_template_ref =
                    effect["entity_template"].as<std::string>();
                if (effect["position"] && effect["at"]) {
                    throw std::runtime_error(
                        "game_rule spawn_group takes position or at, not both: " + node_config.id);
                }
                if (effect["mount"]) {
                    node_config.spawn_mount_ref = effect["mount"].as<std::string>();
                }
                node_config.spawn_position = effect["position"]
                    ? vec3_from_yaml(effect["position"])
                    : entity_template.transform_position;
                if (effect["at"]) {
                    node_config.spawn_at = game_rule_spawn_anchors_from_yaml(
                        effect["at"], "game_rule node " + node_config.id);
                }
                node_config.spawn_radius =
                    effect["radius"] ? effect["radius"].as<float>() : 0.0f;
                node_config.spawn_seed =
                    effect["seed"] ? effect["seed"].as<std::uint32_t>() : 1u;
                if (effect["patrol_route"]) {
                    throw std::runtime_error(
                        "game_rule spawn_group patrol_route moved to "
                        "behavior.route: " + entity_template.name);
                }
                node_config.spawn_controller = controller_spec_from_yaml(
                    effect["behavior"],
                    true,
                    "game_rule spawn_group",
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE,
                    entity_template.actor_template_id);
                if (node_config.spawn_count == 0u ||
                    node_config.spawn_entity_template_ref.empty() ||
                    !std::isfinite(node_config.spawn_position.x) ||
                    !std::isfinite(node_config.spawn_position.y) ||
                    !std::isfinite(node_config.spawn_position.z) ||
                    !std::isfinite(node_config.spawn_radius) ||
                    node_config.spawn_radius < 0.0f) {
                    throw std::runtime_error(
                        "invalid game_rule spawn_group values");
                }
            } else if (!node_config.group.empty()) {
                throw std::runtime_error(
                    condition_type + " node requires a matching spawn_group effect");
            }
            if (authored["next"]) {
                if (!authored["next"].IsSequence()) {
                    throw std::runtime_error("game_rule node.next must be a sequence");
                }
                for (const YAML::Node& next : authored["next"]) {
                    node_config.next_refs.push_back(next.as<std::string>());
                }
            }
            entity_template.game_rule_nodes.push_back(std::move(node_config));
        }
        // graph.altars: GameRuleAltarsConfig.
        if (const YAML::Node authored = graph["altars"]) {
            const std::string what = "game_rule altars";
            const auto keys = [&](const YAML::Node& part, std::initializer_list<const char*> allowed) {
                if (!part.IsMap()) throw std::runtime_error(what + " entries are mappings: " + entity_template.name);
                reject_unknown_keys(
                    part, allowed, path, source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE, entity_template.actor_template_id);
            };
            const auto range = [&](const YAML::Node& part, const std::string& name) {
                keys(part, {"min", "max"});
                if (!part["min"] || !part["max"]) throw std::runtime_error(what + " " + name + " needs min and max");
                const GameRuleAltarRange read{part["min"].as<std::uint32_t>(), part["max"].as<std::uint32_t>()};
                if (read.min > read.max || read.max == 0u || read.max > kMaxGameRuleAltars) {
                    throw std::runtime_error(
                        what + " " + name + " needs min <= max, 1.." + std::to_string(kMaxGameRuleAltars));
                }
                return read;
            };
            keys(authored, {"after", "stamp", "site", "total", "total_king_on_canopy", "most_on_ground",
                            "functions", "unlocks"});
            for (const char* key : {"stamp", "site", "total", "functions", "unlocks"}) {
                if (!authored[key]) throw std::runtime_error(what + " needs " + key);
            }
            GameRuleAltarsConfig& altars = entity_template.game_rule_altars;
            if (authored["after"]) {
                const std::string after = authored["after"].as<std::string>();
                const auto found = node_ids.find(after);
                if (found == node_ids.end()) throw std::runtime_error(what + " after names no node: " + after);
                altars.after_node_id = found->second;
            }
            altars.stamp_template_id = authored["stamp"].as<std::uint32_t>();
            altars.site = authored["site"].as<std::string>();
            altars.total = range(authored["total"], "total");
            if (authored["total_king_on_canopy"]) {
                altars.total_king_on_canopy = range(authored["total_king_on_canopy"], "total_king_on_canopy");
            }
            altars.most_on_ground = authored["most_on_ground"]
                ? authored["most_on_ground"].as<std::uint32_t>() : kMaxGameRuleAltars;
            for (const YAML::Node& entry : authored["functions"]) {
                keys(entry, {"id", "entity_template", "count", "rewards", "nearest_entrance"});
                if (!entry["id"] || !entry["entity_template"] || !entry["count"] || !entry["rewards"] ||
                    !entry["rewards"].IsSequence() || entry["rewards"].size() == 0u) {
                    throw std::runtime_error(what + " function needs id, entity_template, count and rewards");
                }
                GameRuleAltarsConfig::Function function;
                function.id = entry["id"].as<std::string>();
                function.entity_template_ref = entry["entity_template"].as<std::string>();
                function.count = range(entry["count"], function.id + " count");
                function.nearest_entrance = entry["nearest_entrance"] && entry["nearest_entrance"].as<bool>();
                std::uint32_t guaranteed = 0;
                for (const YAML::Node& reward_node : entry["rewards"]) {
                    GameRuleAltarsConfig::Reward reward;
                    YAML::Node plain = YAML::Clone(reward_node);
                    if (plain.IsMap() && plain["guaranteed"]) {
                        reward.guaranteed = plain["guaranteed"].as<bool>();
                        plain.remove("guaranteed");
                    }
                    guaranteed += reward.guaranteed ? 1u : 0u;
                    reward.reward = game_rule_reward_from_yaml(
                        plain, what + " " + function.id, path, source_kind, entity_template.actor_template_id);
                    function.rewards.push_back(std::move(reward));
                }
                if (guaranteed > function.count.min) {
                    throw std::runtime_error(
                        what + " " + function.id + " guarantees more rewards than its smallest count");
                }
                altars.functions.push_back(std::move(function));
            }
            for (const YAML::Node& entry : authored["unlocks"]) {
                keys(entry, {"weight", "unlock", "assault", "patrol_combat"});
                if (!entry["unlock"]) throw std::runtime_error(what + " unlocks entry needs unlock");
                GameRuleAltarsConfig::Unlock unlock;
                unlock.weight = entry["weight"] ? entry["weight"].as<std::uint32_t>() : 1u;
                if (unlock.weight == 0u || unlock.weight > 1000u) {
                    throw std::runtime_error(what + " unlocks weight must be 1..1000");
                }
                read_unlock(entry["unlock"], "altars", &unlock.node);
                if (entry["assault"]) {
                    if (unlock.node.hold_ticks == 0u) {
                        throw std::runtime_error(what + " unlocks assault needs a hold");
                    }
                    unlock.node.assault = read_assault(entry["assault"], "altars");
                }
                unlock.node.patrol_combat = entry["patrol_combat"] && entry["patrol_combat"].as<bool>();
                if (unlock.node.patrol_combat && unlock.node.hold_ticks == 0u &&
                    !unlock.node.guards.authored()) {
                    throw std::runtime_error(what + " unlocks patrol_combat needs a hold or guards");
                }
                altars.unlocks.push_back(std::move(unlock));
            }
            if (altars.functions.empty() || altars.unlocks.empty()) {
                throw std::runtime_error(what + " needs functions and unlocks");
            }
            if (nodes.size() + std::max(altars.total.max, altars.total_king_on_canopy.max) > kMaxGameRuleNodes) {
                throw std::runtime_error(what + " and nodes come to more than 64 nodes");
            }
        }
        std::size_t edge_count = 0u;
        for (ActorTemplateConfig::GameRuleNodeConfig& node_config :
             entity_template.game_rule_nodes) {
            std::unordered_set<std::uint32_t> targets;
            for (const std::string& next_ref : node_config.next_refs) {
                const auto found = node_ids.find(next_ref);
                if (found == node_ids.end() || found->second == node_config.node_id ||
                    !targets.insert(found->second).second) {
                    throw std::runtime_error("invalid game_rule edge: " + next_ref);
                }
                node_config.next_node_ids.push_back(found->second);
                ++edge_count;
            }
        }
        if (edge_count > kMaxGameRuleEdges) {
            throw std::runtime_error("game_rule graph exceeds 256 edges");
        }
        std::vector<std::uint8_t> visit(entity_template.game_rule_nodes.size(), 0u);
        const std::function<bool(std::uint32_t)> has_cycle =
            [&](std::uint32_t node_id) {
                std::uint8_t& state = visit[node_id - 1u];
                if (state == 1u) {
                    return true;
                }
                if (state == 2u) {
                    return false;
                }
                state = 1u;
                for (const std::uint32_t next_id :
                     entity_template.game_rule_nodes[node_id - 1u].next_node_ids) {
                    if (has_cycle(next_id)) {
                        return true;
                    }
                }
                state = 2u;
                return false;
            };
        for (const ActorTemplateConfig::GameRuleNodeConfig& node_config :
             entity_template.game_rule_nodes) {
            if (has_cycle(node_config.node_id)) {
                throw std::runtime_error("game_rule graph must be acyclic");
            }
        }
        return entity_template;
    }
    if (director["graph"]) {
        throw std::runtime_error("world_rule director must not define graph");
    }
    const YAML::Node spawn = director["spawn"];
    if (!spawn) {
        throw std::runtime_error("director template requires director.spawn: " +
                                 entity_template.name);
    }
    reject_unknown_keys(
        spawn,
        {
            "target_count",
            "entity_template",
            "radius",
            "seed",
            "position",
            "behavior",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        entity_template.actor_template_id);
    entity_template.director_spawn_target_count =
        spawn["target_count"] ? spawn["target_count"].as<std::uint32_t>() : 0u;
    if (!spawn["entity_template"]) {
        throw std::runtime_error("director.spawn requires entity_template: " +
                                 entity_template.name);
    }
    entity_template.director_spawn_entity_template_ref =
        spawn["entity_template"].as<std::string>();
    entity_template.director_spawn_radius =
        spawn["radius"] ? spawn["radius"].as<float>() : 0.0f;
    entity_template.director_spawn_seed =
        spawn["seed"] ? spawn["seed"].as<std::uint32_t>() : 1u;
    if (spawn["position"]) {
        entity_template.director_spawn_position = vec3_from_yaml(spawn["position"]);
    }
    entity_template.director_spawn_controller = controller_spec_from_yaml(
        spawn["behavior"],
        true,
        "world_rule director.spawn",
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        entity_template.actor_template_id);
    return entity_template;
}

std::uint32_t actor_template_ref_from_yaml(
    const YAML::Node& node,
    const std::vector<ActorTemplateConfig>& actor_templates) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error("actor_template reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    if (!value.empty() &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return std::isdigit(ch);
        })) {
        const std::uint32_t actor_template_id =
            static_cast<std::uint32_t>(std::stoul(value));
        for (const ActorTemplateConfig& actor_template : actor_templates) {
            if (actor_template.actor_template_id == actor_template_id) {
                return actor_template_id;
            }
        }
        throw std::runtime_error("unknown actor_template id: " + value);
    }
    for (const ActorTemplateConfig& actor_template : actor_templates) {
        if (actor_template.name == value) {
            return actor_template.actor_template_id;
        }
    }
    throw std::runtime_error("unknown actor_template name: " + value);
}

std::uint32_t entity_template_ref_from_yaml(
    const YAML::Node& node,
    const std::vector<EntityTemplateConfig>& entity_templates) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error("entity_template reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    if (!value.empty() &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;
        })) {
        const std::uint32_t entity_template_id =
            static_cast<std::uint32_t>(std::stoul(value));
        for (const EntityTemplateConfig& entity_template : entity_templates) {
            if (entity_template.actor_template_id == entity_template_id) {
                return entity_template_id;
            }
        }
        throw std::runtime_error("unknown entity_template id: " + value);
    }
    for (const EntityTemplateConfig& entity_template : entity_templates) {
        if (entity_template.name == value) {
            return entity_template.actor_template_id;
        }
    }
    throw std::runtime_error("unknown entity_template name: " + value);
}

// A spawn source's `mount:`, which its `rider` arrives on: the one the rider's
// own `riding:` block names, or none (0).
std::uint32_t spawn_mount_id(
    const std::string& mount_ref,
    std::uint32_t rider_template_id,
    const std::vector<EntityTemplateConfig>& entity_templates,
    const std::string& where) {
    if (mount_ref.empty()) {
        return 0u;
    }
    for (const EntityTemplateConfig& rider : entity_templates) {
        if (rider.actor_template_id == rider_template_id && rider.riding.mount_ref != mount_ref) {
            throw std::runtime_error(
                where + " mount " + mount_ref + " is not what " + rider.name +
                "'s riding block names");
        }
    }
    return entity_template_ref_from_yaml(YAML::Node(mount_ref), entity_templates);
}

void mirror_first_action(KernelActionTriggerDefinition* trigger);

void resolve_projectile_entity_spawns(
    const std::vector<EntityTemplateConfig>& entity_templates,
    std::vector<ProjectileTemplateConfig>* projectile_templates) {
    for (ProjectileTemplateConfig& projectile : *projectile_templates) {
        KernelActionTriggerDefinition& trigger =
            projectile.definition.mechanics.expired_trigger;
        for (const auto& [index, entity_ref] : projectile.expired_entity_spawns) {
            trigger.actions[index].spawn_entity_template_id =
                entity_template_ref_from_yaml(YAML::Node(entity_ref), entity_templates);
        }
        if (!projectile.expired_entity_spawns.empty()) {
            mirror_first_action(&trigger);
        }
    }
}

std::vector<ActorTemplateConfig> actor_templates_from_entity_templates(
    const std::vector<EntityTemplateConfig>& entity_templates) {
    std::vector<ActorTemplateConfig> actor_templates;
    for (const EntityTemplateConfig& entity_template : entity_templates) {
        if (entity_template.entity_type == kEntityTypeActor) {
            actor_templates.push_back(entity_template);
        }
    }
    return actor_templates;
}

std::vector<ActorTemplateConfig> load_actor_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory,
    const WeaponCatalogConfig& weapons,
    const ColliderCatalogConfig& colliders,
    const std::vector<SkeletonAssetConfig>& skeleton_assets) {
    std::vector<ActorTemplateConfig> actor_templates;
    std::unordered_map<std::uint32_t, std::string> ids;
    std::unordered_map<std::string, std::uint32_t> names;
    const std::vector<std::string> files = source.list_yaml_files(directory);
    for (const std::string& file : files) {
        const YAML::Node node = source.load_yaml(file);
        ActorTemplateConfig actor_template;
        try {
            actor_template = actor_template_from_yaml(
                node,
                file,
                source.source_kind(),
                weapons,
                colliders,
                skeleton_assets);
        } catch (const DataLoadError&) {
            throw;
        } catch (const std::exception& error) {
            if (!is_skeleton_locomotion_diagnostic(error.what())) {
                throw;
            }
            throw_skeleton_locomotion_data_error(
                node, file, source.source_kind(), error);
        }
        if (ids.contains(actor_template.actor_template_id)) {
            throw std::runtime_error("duplicate actor template id: " + file);
        }
        if (names.contains(actor_template.name)) {
            throw std::runtime_error("duplicate actor template name: " + file);
        }
        ids.emplace(actor_template.actor_template_id, file);
        names.emplace(actor_template.name, actor_template.actor_template_id);
        actor_templates.push_back(actor_template);
    }
    if (actor_templates.empty()) {
        throw std::runtime_error("actor template directory is empty: " + directory);
    }
    std::sort(
        actor_templates.begin(),
        actor_templates.end(),
        [](const ActorTemplateConfig& lhs, const ActorTemplateConfig& rhs) {
            return lhs.actor_template_id < rhs.actor_template_id;
        });
    return actor_templates;
}

std::vector<EntityTemplateConfig> load_entity_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory,
    const WeaponCatalogConfig& weapons,
    const ColliderCatalogConfig& colliders,
    const std::vector<ProjectileTemplateConfig>& projectile_templates,
    const std::vector<PropPopulationRuleConfig>& prop_population_rules,
    const std::vector<SkeletonAssetConfig>& skeleton_assets,
    const YAML::Node& scene_director = YAML::Node()) {
    std::vector<EntityTemplateConfig> entity_templates;
    std::unordered_map<std::uint32_t, std::string> ids;
    std::unordered_map<std::string, std::uint32_t> names;
    std::vector<std::pair<std::string, YAML::Node>> inputs;
    for (const std::string& file : source.list_yaml_files(directory)) {
        inputs.emplace_back(file, source.load_yaml(file));
    }
    if (scene_director.IsMap()) {
        inputs.emplace_back(directory + "/<scene game_rule>", scene_director);
    }
    for (const auto& [file, node] : inputs) {
        EntityTemplateConfig entity_template;
        try {
            entity_template = entity_template_from_yaml(
                node,
                file,
                source.source_kind(),
                weapons,
                colliders,
                projectile_templates,
                prop_population_rules,
                skeleton_assets);
        } catch (const DataLoadError&) {
            throw;
        } catch (const std::exception& error) {
            if (!is_skeleton_locomotion_diagnostic(error.what())) {
                throw;
            }
            throw_skeleton_locomotion_data_error(
                node, file, source.source_kind(), error);
        }
        if (ids.contains(entity_template.actor_template_id)) {
            throw std::runtime_error("duplicate entity template id: " + file);
        }
        if (names.contains(entity_template.name)) {
            throw std::runtime_error("duplicate entity template name: " + file);
        }
        ids.emplace(entity_template.actor_template_id, file);
        names.emplace(entity_template.name, entity_template.actor_template_id);
        entity_templates.push_back(entity_template);
    }
    if (entity_templates.empty()) {
        throw std::runtime_error("entity template directory is empty: " + directory);
    }
    std::sort(
        entity_templates.begin(),
        entity_templates.end(),
        [](const EntityTemplateConfig& lhs, const EntityTemplateConfig& rhs) {
            return lhs.actor_template_id < rhs.actor_template_id;
        });
    for (EntityTemplateConfig& entity_template : entity_templates) {
        if (entity_template.entity_type != KernelEntityType_Director) {
            continue;
        }
        if (entity_template.director_kind == AuthoredDirectorKind::kWorldRule) {
            const YAML::Node ref(
                entity_template.director_spawn_entity_template_ref);
            entity_template.director_spawn_entity_template_id =
                entity_template_ref_from_yaml(ref, entity_templates);
            const auto actor_match = std::find_if(
                entity_templates.begin(),
                entity_templates.end(),
                [&](const EntityTemplateConfig& candidate) {
                    return candidate.actor_template_id ==
                               entity_template.director_spawn_entity_template_id &&
                           candidate.entity_type == kEntityTypeActor;
                });
            if (actor_match == entity_templates.end()) {
                throw std::runtime_error(
                    "director.spawn entity_template must reference an actor: " +
                    entity_template.name);
            }
            entity_template.director_spawn_actor_template_id =
                entity_template.director_spawn_entity_template_id;
            continue;
        }
        const auto resolve_assault = [&](GameRuleAssaultConfig* assault) {
            for (SpawnCompositionEntry& entry : assault->composition) {
                entry.entity_template_id = entity_template_ref_from_yaml(
                    YAML::Node(entry.entity_template_ref), entity_templates);
            }
            if (!assault->portal_ref.empty()) {
                assault->portal_template_id = entity_template_ref_from_yaml(
                    YAML::Node(assault->portal_ref), entity_templates);
            }
        };
        const auto resolve_guards = [&](GameRuleGuardsConfig* guards) {
            for (GameRuleGuardEntry& entry : guards->members) {
                entry.entity_template_id = entity_template_ref_from_yaml(
                    YAML::Node(entry.entity_template_ref), entity_templates);
                const auto guard = std::find_if(
                    entity_templates.begin(), entity_templates.end(),
                    [&](const EntityTemplateConfig& candidate) {
                        return candidate.actor_template_id == entry.entity_template_id;
                    });
                // Killed to unlock, as the boss is.
                if (guard == entity_templates.end() || guard->health.max_hp == 0u ||
                    guard->entity_type != KernelEntityType_Actor ||
                    guard->actor_type != KernelActorType_Agent) {
                    throw std::runtime_error(
                        "game_rule guards must be agents with health: " + entry.entity_template_ref);
                }
                entry.max_hp = guard->health.max_hp;
            }
            if (!guards->portal_ref.empty()) {
                guards->portal_template_id = entity_template_ref_from_yaml(
                    YAML::Node(guards->portal_ref), entity_templates);
            }
        };
        for (GameRuleAltarsConfig::Function& function : entity_template.game_rule_altars.functions) {
            function.entity_template_id = entity_template_ref_from_yaml(
                YAML::Node(function.entity_template_ref), entity_templates);
        }
        for (GameRuleAltarsConfig::Unlock& unlock : entity_template.game_rule_altars.unlocks) {
            resolve_assault(&unlock.node.assault);
            resolve_guards(&unlock.node.guards);
        }
        for (ActorTemplateConfig::GameRuleNodeConfig& node :
             entity_template.game_rule_nodes) {
            resolve_assault(&node.assault);
            resolve_assault(&node.boss.after_charge_assault);
            resolve_guards(&node.guards);
            if (!node.boss_entity_template_ref.empty()) {
                node.boss.entity_template_id = entity_template_ref_from_yaml(
                    YAML::Node(node.boss_entity_template_ref), entity_templates);
                const auto boss = std::find_if(
                    entity_templates.begin(), entity_templates.end(),
                    [&](const EntityTemplateConfig& candidate) {
                        return candidate.actor_template_id == node.boss.entity_template_id;
                    });
                // Killed to win: it must have health, and be an agent.
                if (boss == entity_templates.end() || boss->health.max_hp == 0u ||
                    boss->entity_type != KernelEntityType_Actor ||
                    boss->actor_type != KernelActorType_Agent) {
                    throw std::runtime_error(
                        "game_rule boss must be an agent with health: " + node.boss_entity_template_ref);
                }
            }
            if (!node.has_spawn_effect) {
                continue;
            }
            const YAML::Node ref(node.spawn_entity_template_ref);
            node.spawn_entity_template_id =
                entity_template_ref_from_yaml(ref, entity_templates);
            node.spawn_mount_template_id = spawn_mount_id(
                node.spawn_mount_ref, node.spawn_entity_template_id, entity_templates,
                "game_rule spawn_group");
            // Not "must be an agent". A mission can legitimately place
            // something destructible as the objective itself -- a nest, a
            // fabricator, a generator -- and those are props. Two things it
            // must be: destructible, since the node waits on the group being
            // eliminated and a member with no health would stall the mission
            // for ever with nothing to say why; and not a player, which has
            // health and is still never a thing a wave spawns.
            const auto actor_match = std::find_if(
                entity_templates.begin(),
                entity_templates.end(),
                [&](const EntityTemplateConfig& candidate) {
                    return candidate.actor_template_id ==
                               node.spawn_entity_template_id &&
                           // A group to be activated is never eliminated,
                           // so it needs no health.
                           (candidate.health.max_hp > 0u ||
                            node.condition_type == kGameRuleConditionGroupActivated) &&
                           !(candidate.entity_type == KernelEntityType_Actor &&
                             candidate.actor_type == KernelActorType_Player);
                });
            if (actor_match == entity_templates.end()) {
                throw std::runtime_error(
                    "game_rule spawn_group entity_template must reference "
                    "something destructible that is not a player: " +
                    entity_template.name);
            }
        }
    }
    return entity_templates;
}

std::uint32_t collider_template_id_from_ref(
    const YAML::Node& node,
    const ColliderCatalogConfig& colliders) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error("collider template reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    if (!value.empty() &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return std::isdigit(ch);
        })) {
        const std::uint32_t template_id =
            static_cast<std::uint32_t>(std::stoul(value));
        for (const ColliderTemplateConfig& collider_template :
             colliders.templates) {
            if (collider_template.definition.template_id == template_id) {
                return template_id;
            }
        }
        throw std::runtime_error("unknown collider template id: " + value);
    }
    for (const ColliderTemplateConfig& collider_template : colliders.templates) {
        if (collider_template.name == value) {
            return collider_template.definition.template_id;
        }
    }
    throw std::runtime_error("unknown collider template name: " + value);
}

const ColliderTemplateConfig* collider_template_from_id(
    const ColliderCatalogConfig& colliders,
    std::uint32_t template_id) {
    for (const ColliderTemplateConfig& collider_template : colliders.templates) {
        if (collider_template.definition.template_id == template_id) {
            return &collider_template;
        }
    }
    return nullptr;
}

TriggerBindingConfig trigger_binding_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_kind,
    std::uint32_t template_id,
    bool allow_collision_mask,
    bool allow_instigators) {
    if (allow_instigators) {
        reject_unknown_keys(
            node,
            {"action_graph", "parameters", "collision_mask", "instigators"},
            path,
            source_kind,
            template_kind,
            template_id);
    } else if (allow_collision_mask) {
        reject_unknown_keys(
            node,
            {"action_graph", "parameters", "collision_mask"},
            path,
            source_kind,
            template_kind,
            template_id);
    } else {
        reject_unknown_keys(
            node,
            {"action_graph", "parameters"},
            path,
            source_kind,
            template_kind,
            template_id);
    }
    if (!node["action_graph"] || !node["action_graph"].IsScalar() ||
        !node["parameters"] || !node["parameters"].IsMap()) {
        throw std::runtime_error(
            "trigger requires action_graph and parameters map: " + path);
    }
    TriggerBindingConfig binding;
    binding.action_graph_ref = node["action_graph"].as<std::string>();
    for (const auto& entry : node["parameters"]) {
        if (!entry.first.IsScalar()) {
            throw std::runtime_error(
                "trigger parameter names must be scalars: " + path);
        }
        binding.parameters.emplace_back(
            entry.first.as<std::string>(),
            binding_value_from_yaml(entry.second, path));
    }
    return binding;
}

std::uint32_t portable_state_field_id(const std::string& name) {
    std::uint32_t hash = 2166136261u;
    for (const unsigned char ch : name) {
        hash ^= ch;
        hash *= 16777619u;
    }
    return hash == 0u ? 1u : hash;
}

std::uint32_t item_capability_from_yaml(const std::string& value) {
    if (value == "pickupable") return KernelItemCapability_Pickupable;
    if (value == "deployable") return KernelItemCapability_Deployable;
    if (value == "carryable") return KernelItemCapability_Carryable;
    if (value == "consumable") return KernelItemCapability_Consumable;
    if (value == "throwable") return KernelItemCapability_Throwable;
    if (value == "interactable") return KernelItemCapability_Interactable;
    throw std::runtime_error("unknown item capability: " + value);
}

ItemTemplateConfig item_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    const std::vector<EntityTemplateConfig>& entity_templates,
    const std::vector<ProjectileTemplateConfig>& projectile_templates) {
    reject_unknown_keys(
        node,
        {"id", "name", "mode", "max_stack", "capabilities",
         "entity_template", "world_interaction", "throw", "use", "portable_state",
         "triggers", "weapon", "drop_tag"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ITEM);
    if (!node["id"] || !node["name"] || !node["mode"] ||
        !node["max_stack"] || !node["capabilities"]) {
        throw std::runtime_error("item template is missing required fields: " + path);
    }
    ItemTemplateConfig item;
    item.name = node["name"].as<std::string>();
    if (node["weapon"]) {
        item.weapon_ref = node["weapon"].as<std::string>();
    }
    // What a fresh instance is tagged. Only `quest` is authored: a map weapon
    // is tagged where it is placed, not by what it is.
    if (node["drop_tag"]) {
        const std::string tag = node["drop_tag"].as<std::string>();
        if (tag == "quest") {
            item.definition.default_drop_tag = KERNEL_DROP_TAG_QUEST;
        } else if (tag != "none") {
            throw std::runtime_error("item drop_tag must be none or quest: " + path);
        }
    }
    KernelItemTemplateDefinition& definition = item.definition;
    definition.struct_size = sizeof(definition);
    definition.item_template_id = node["id"].as<std::uint32_t>();
    const std::string mode = node["mode"].as<std::string>();
    if (mode == "fungible") {
        definition.item_mode = KernelItemMode_Fungible;
    } else if (mode == "stateful") {
        definition.item_mode = KernelItemMode_Stateful;
    } else {
        throw std::runtime_error("unknown item mode: " + mode);
    }
    definition.max_stack = node["max_stack"].as<std::uint16_t>();
    if (!node["capabilities"].IsSequence()) {
        throw std::runtime_error("item capabilities must be a sequence: " + path);
    }
    for (const YAML::Node& capability : node["capabilities"]) {
        const std::string value = capability.as<std::string>();
        // A client-facing marker (playtest 2026-12-18, item 1): the kernel
        // has no healing capability, the item's trigger does the healing.
        if (value == "healing") {
            item.healing = true;
            continue;
        }
        definition.capability_flags |= item_capability_from_yaml(value);
    }
    if (node["entity_template"]) {
        item.entity_template_ref = node["entity_template"].as<std::string>();
        definition.entity_template_id =
            entity_template_ref_from_yaml(node["entity_template"], entity_templates);
    }
    if (node["world_interaction"]) {
        reject_unknown_keys(
            node["world_interaction"],
            {"range", "line_of_sight_required", "blocking_mask"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ITEM,
            definition.item_template_id);
        definition.interaction_range =
            node["world_interaction"]["range"].as<float>();
        definition.line_of_sight_required =
            node["world_interaction"]["line_of_sight_required"] &&
                node["world_interaction"]["line_of_sight_required"].as<bool>()
            ? 1u
            : 0u;
        definition.line_of_sight_blocking_mask =
            node["world_interaction"]["blocking_mask"]
            ? collision_mask_from_yaml(
                  node["world_interaction"]["blocking_mask"])
            : 0u;
        require_supported_collision_mask(
            definition.line_of_sight_blocking_mask,
            KERNEL_COLLISION_MASK_ACTOR |
                KERNEL_COLLISION_MASK_STATIC_WORLD,
            "item interaction blocking_mask");
    }
    definition.throw_policy.struct_size = sizeof(definition.throw_policy);
    if (node["throw"]) {
        reject_unknown_keys(
            node["throw"],
            {"mode", "trajectory_projectile"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ITEM,
            definition.item_template_id);
        const std::string throw_mode = node["throw"]["mode"]
            ? node["throw"]["mode"].as<std::string>()
            : "none";
        if (throw_mode == "none") {
            definition.throw_policy.mode = KernelItemThrowMode_None;
        } else if (throw_mode == "identity_preserving") {
            definition.throw_policy.mode =
                KernelItemThrowMode_IdentityPreserving;
        } else if (throw_mode == "consume_and_spawn") {
            definition.throw_policy.mode = KernelItemThrowMode_ConsumeAndSpawn;
        } else {
            throw std::runtime_error("unknown item throw mode: " + throw_mode);
        }
        definition.throw_policy.trajectory_projectile_template_id =
            node["throw"]["trajectory_projectile"]
            ? projectile_template_id_from_ref(
                  node["throw"]["trajectory_projectile"],
                  projectile_templates)
            : 0u;
    }
    definition.use_policy.struct_size = sizeof(definition.use_policy);
    if (node["use"]) {
        reject_unknown_keys(
            node["use"],
            {"quantity_cost", "charge_field", "cooldown_ticks",
             "destroy_when_empty"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ITEM,
            definition.item_template_id);
        definition.use_policy.quantity_cost = node["use"]["quantity_cost"]
            ? node["use"]["quantity_cost"].as<std::uint32_t>()
            : 0u;
        definition.use_policy.cooldown_ticks = node["use"]["cooldown_ticks"]
            ? node["use"]["cooldown_ticks"].as<std::uint32_t>()
            : 0u;
        definition.use_policy.destroy_when_empty =
            node["use"]["destroy_when_empty"] &&
                node["use"]["destroy_when_empty"].as<bool>()
            ? 1u
            : 0u;
        if (node["use"]["charge_field"]) {
            item.charge_field_ref =
                node["use"]["charge_field"].as<std::string>();
            definition.use_policy.charge_field_id =
                portable_state_field_id(item.charge_field_ref);
        }
    }
    if (node["portable_state"]) {
        if (!node["portable_state"].IsSequence() ||
            node["portable_state"].size() > KERNEL_MAX_PORTABLE_STATE_FIELDS) {
            throw std::runtime_error("invalid item portable_state: " + path);
        }
        for (const YAML::Node& authored_field : node["portable_state"]) {
            reject_unknown_keys(
                authored_field,
                {"id", "type", "default", "world_projection"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ITEM,
                definition.item_template_id);
            KernelPortableStateFieldDefinition& field =
                definition.portable_state_fields[
                    definition.portable_state_field_count++];
            const std::string field_name = authored_field["id"].as<std::string>();
            field.field_id = portable_state_field_id(field_name);
            const std::string type = authored_field["type"].as<std::string>();
            if (type == "uint32") {
                field.type = KernelPortableStateType_Uint32;
                field.uint32_default =
                    authored_field["default"].as<std::uint32_t>();
            } else if (type == "float") {
                field.type = KernelPortableStateType_Float;
                field.float_default = authored_field["default"].as<float>();
            } else if (type == "bool") {
                field.type = KernelPortableStateType_Bool;
                field.bool_default = authored_field["default"].as<bool>() ? 1u : 0u;
            } else {
                throw std::runtime_error("unknown portable state type: " + type);
            }
            const std::string projection = authored_field["world_projection"]
                ? authored_field["world_projection"].as<std::string>()
                : "none";
            if (projection == "none") {
                field.world_projection = KernelPortableStateProjection_None;
            } else if (projection == "health_current") {
                field.world_projection =
                    KernelPortableStateProjection_HealthCurrent;
            } else {
                throw std::runtime_error(
                    "unknown portable state projection: " + projection);
            }
        }
    }
    definition.item_used_trigger.struct_size =
        sizeof(definition.item_used_trigger);
    if (node["triggers"] && node["triggers"]["on_item_used"]) {
        item.item_used_trigger = trigger_binding_from_yaml(
            node["triggers"]["on_item_used"],
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ITEM,
            definition.item_template_id);
    }
    return item;
}

std::vector<ItemTemplateConfig> load_item_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory,
    const std::vector<EntityTemplateConfig>& entity_templates,
    const std::vector<ProjectileTemplateConfig>& projectile_templates) {
    std::vector<ItemTemplateConfig> items;
    std::unordered_set<std::uint32_t> ids;
    std::unordered_set<std::string> names;
    for (const std::string& file : source.list_yaml_files(directory)) {
        ItemTemplateConfig item = item_template_from_yaml(
            source.load_yaml(file),
            file,
            source.source_kind(),
            entity_templates,
            projectile_templates);
        if (!ids.insert(item.definition.item_template_id).second ||
            !names.insert(item.name).second) {
            throw std::runtime_error("duplicate item template: " + file);
        }
        items.push_back(std::move(item));
    }
    std::sort(
        items.begin(),
        items.end(),
        [](const ItemTemplateConfig& lhs, const ItemTemplateConfig& rhs) {
            return lhs.definition.item_template_id < rhs.definition.item_template_id;
        });
    return items;
}

// `weapon:` on an item template. Binds the weapon and its category, and gives
// the item the two portable state fields the kernel keeps its magazine and
// reserve in, defaulting to a fresh weapon's.
void resolve_weapon_item_templates(
    const WeaponCatalogConfig& weapons,
    std::vector<ItemTemplateConfig>* item_templates) {
    for (ItemTemplateConfig& item : *item_templates) {
        if (item.weapon_ref.empty()) {
            continue;
        }
        std::optional<std::uint8_t> weapon_id;
        for (std::size_t index = 0; index < weapons.names.size(); ++index) {
            if (weapons.configured[index] &&
                (weapons.names[index] == item.weapon_ref ||
                 std::to_string(index) == item.weapon_ref)) {
                weapon_id = static_cast<std::uint8_t>(index);
            }
        }
        if (!weapon_id.has_value()) {
            throw std::runtime_error(
                "item weapon references an unknown weapon: " + item.name);
        }
        if (!weapons.has_category[*weapon_id]) {
            throw std::runtime_error(
                "a weapon an item names needs a category: " + item.name);
        }
        KernelItemTemplateDefinition& definition = item.definition;
        if (definition.portable_state_field_count + 2u >
            KERNEL_MAX_PORTABLE_STATE_FIELDS) {
            throw std::runtime_error(
                "weapon item has no room for its ammo and reserve fields: " +
                item.name);
        }
        for (std::uint32_t index = 0; index < definition.portable_state_field_count;
             ++index) {
            const std::uint32_t field_id =
                definition.portable_state_fields[index].field_id;
            if (field_id == KERNEL_PORTABLE_FIELD_WEAPON_AMMO ||
                field_id == KERNEL_PORTABLE_FIELD_WEAPON_RESERVE) {
                throw std::runtime_error(
                    "weapon_ammo and weapon_reserve are the weapon's own fields: " +
                    item.name);
            }
        }
        const KernelWeaponMechanicsDefinition& weapon =
            weapons.definitions[*weapon_id];
        definition.is_weapon = 1u;
        definition.weapon_id = *weapon_id;
        definition.weapon_category = weapons.categories[*weapon_id];
        definition.use_policy.destroy_when_empty =
            weapons.destroy_when_empty[*weapon_id] ? 1u : 0u;
        for (const auto& [field_id, value] :
             {std::pair{KERNEL_PORTABLE_FIELD_WEAPON_AMMO,
                        static_cast<std::uint32_t>(weapon.magazine_size)},
              std::pair{KERNEL_PORTABLE_FIELD_WEAPON_RESERVE,
                        static_cast<std::uint32_t>(weapon.reserve_magazines)}}) {
            KernelPortableStateFieldDefinition& field =
                definition.portable_state_fields[
                    definition.portable_state_field_count++];
            field = KernelPortableStateFieldDefinition{};
            field.field_id = field_id;
            field.type = KernelPortableStateType_Uint32;
            field.uint32_default = value;
        }
    }
}

void resolve_inventory_item_template_references(
    const std::vector<ItemTemplateConfig>& item_templates,
    std::vector<EntityTemplateConfig>* entity_templates) {
    for (EntityTemplateConfig& entity_template : *entity_templates) {
        for (InventorySlotConfig& weapon : entity_template.loadout_weapon_options) {
            for (const ItemTemplateConfig& candidate : item_templates) {
                if (candidate.name == weapon.item_template_ref ||
                    std::to_string(candidate.definition.item_template_id) ==
                        weapon.item_template_ref) {
                    weapon.item_template_id = candidate.definition.item_template_id;
                }
            }
        }
        for (InventorySlotConfig& entry : entity_template.camp_stock) {
            for (const ItemTemplateConfig& candidate : item_templates) {
                if (candidate.name == entry.item_template_ref ||
                    std::to_string(candidate.definition.item_template_id) ==
                        entry.item_template_ref) {
                    entry.item_template_id = candidate.definition.item_template_id;
                }
            }
        }
        for (InventorySlotConfig& option : entity_template.loadout_options) {
            const auto item = std::find_if(
                item_templates.begin(),
                item_templates.end(),
                [&option](const ItemTemplateConfig& candidate) {
                    return candidate.name == option.item_template_ref ||
                        std::to_string(candidate.definition.item_template_id) ==
                            option.item_template_ref;
                });
            if (item != item_templates.end()) {
                option.item_template_id = item->definition.item_template_id;
            }
        }
        for (InventorySlotConfig& slot : entity_template.inventory_slots) {
            const auto item = std::find_if(
                item_templates.begin(),
                item_templates.end(),
                [&slot](const ItemTemplateConfig& candidate) {
                    return candidate.name == slot.item_template_ref ||
                        std::to_string(candidate.definition.item_template_id) ==
                            slot.item_template_ref;
                });
            if (item != item_templates.end()) {
                slot.item_template_id = item->definition.item_template_id;
            }
        }
    }
}

// `launch: {type: descent, ...}` on a standard projectile. Every rule the
// kernel checks is repeated here so the message names the template.
void read_projectile_launch(
    const YAML::Node& launch,
    KernelProjectileMechanicsDefinition* mechanics,
    const std::string& name,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t projectile_template_id) {
    reject_unknown_keys(
        launch,
        {"type", "elevation_degrees", "height", "fall_ticks", "clear_path"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE,
        projectile_template_id);
    const auto fail = [&name](const std::string& reason) {
        throw std::runtime_error("launch " + reason + ": " + name);
    };
    if (!launch["type"] || launch["type"].as<std::string>() != "descent") {
        fail("type must be descent");
    }
    if (mechanics->projectile_type != KernelProjectileType_Standard) {
        fail("is only supported on standard projectiles");
    }
    if (mechanics->motion_model != KernelProjectileMotionModel_Linear) {
        fail("needs movement_model linear");
    }
    if (mechanics->sync_mode != KernelProjectileSyncMode_ServerSnapshotOnly) {
        fail("needs sync_mode server_snapshot_only");
    }
    if (mechanics->gravity.x != 0.0f || mechanics->gravity.y != 0.0f ||
        mechanics->gravity.z != 0.0f) {
        fail("does not take gravity");
    }

    KernelProjectileLaunchDefinition& definition = mechanics->launch;
    definition = KernelProjectileLaunchDefinition{};
    definition.struct_size = sizeof(KernelProjectileLaunchDefinition);
    definition.launch_type = KernelProjectileLaunchType_Descent;
    // One number is a fixed elevation; a pair is a range picked per launch.
    const YAML::Node elevation = launch["elevation_degrees"];
    if (!elevation) {
        fail("needs elevation_degrees");
    }
    if (elevation.IsSequence()) {
        if (elevation.size() != 2u) {
            fail("elevation_degrees must be one number or [min, max]");
        }
        definition.elevation_min_degrees = elevation[0].as<float>();
        definition.elevation_max_degrees = elevation[1].as<float>();
    } else {
        definition.elevation_min_degrees = elevation.as<float>();
        definition.elevation_max_degrees = definition.elevation_min_degrees;
    }
    if (!std::isfinite(definition.elevation_min_degrees) ||
        !std::isfinite(definition.elevation_max_degrees) ||
        !(definition.elevation_min_degrees > 0.0f) ||
        definition.elevation_min_degrees > definition.elevation_max_degrees ||
        definition.elevation_max_degrees > 90.0f) {
        fail("elevation_degrees must satisfy 0 < min <= max <= 90");
    }
    if (!launch["height"] || !launch["fall_ticks"]) {
        fail("needs height and fall_ticks");
    }
    definition.height = launch["height"].as<float>();
    if (!std::isfinite(definition.height) || !(definition.height > 0.0f)) {
        fail("height must be positive");
    }
    definition.fall_ticks = launch["fall_ticks"].as<std::uint32_t>();
    if (definition.fall_ticks == 0u) {
        fail("fall_ticks must be at least 1");
    }
    // The target sits on the ground; the tick after arrival is the one whose
    // sweep crosses the surface, so the projectile must still be alive then.
    if (mechanics->lifetime_ticks <= definition.fall_ticks) {
        fail("needs lifetime_ticks greater than fall_ticks");
    }
    // Falls round the map's trunks and canopies instead of blowing up on them.
    definition.clear_path =
        launch["clear_path"] && launch["clear_path"].as<bool>() ? 1u : 0u;
}

float positive_area_float_from_yaml(
    const YAML::Node& node,
    float fallback,
    const std::string& what,
    const std::string& template_name) {
    const float value = node ? node.as<float>() : fallback;
    if (!std::isfinite(value) || value <= 0.0f) {
        throw std::runtime_error(
            what + " must be finite and positive: " + template_name);
    }
    return value;
}

// An area effect's reach is its collider's, all of it: a sphere's radius, or a
// cylinder's radius and half height. Nothing about the overlap is authored on
// the projectile, so there is no second number to disagree with the first.
// Only those two shapes are overlaps the field can run, and neither may be
// offset, because the overlap is centred on the field itself.
void area_effect_reach_from_collider(
    const ColliderCatalogConfig& colliders,
    const std::string& template_name,
    KernelProjectileMechanicsDefinition* mechanics) {
    const ColliderTemplateConfig* collider =
        collider_template_from_id(colliders, mechanics->collider_template_id);
    if (collider == nullptr) {
        throw std::runtime_error(
            "area effect needs a collider template: " + template_name);
    }
    const KernelColliderTemplateDefinition& definition = collider->definition;
    if (definition.center.x != 0.0f || definition.center.y != 0.0f ||
        definition.center.z != 0.0f) {
        throw std::runtime_error(
            "an area effect's collider is centred on the field and cannot set "
            "center: " + template_name);
    }
    if (definition.shape_type == KernelColliderShapeType_Sphere) {
        mechanics->area_effect.shape = KernelAreaEffectShape_Sphere;
        mechanics->area_effect.radius = definition.shape_params.x;
        mechanics->area_effect.half_height = 0.0f;
        return;
    }
    if (definition.shape_type == KernelColliderShapeType_Cylinder) {
        mechanics->area_effect.shape = KernelAreaEffectShape_Cylinder;
        mechanics->area_effect.radius = definition.shape_params.y;
        mechanics->area_effect.half_height = definition.shape_params.x;
        return;
    }
    throw std::runtime_error(
        "an area effect's collider must be a sphere or a cylinder: " +
        template_name);
}

// How a travelling field moves. Linear, the default, is the straight line its
// speed draws. ground_follow rides the terrain, and three things about it are
// refused here rather than left to misbehave:
//   - a field that does not travel has nothing to follow;
//   - one whose motion_collision_mask leaves out terrain has nothing to probe,
//     and would hold its spawn height for good;
//   - one that a client both predicts and has corrected by snapshots (hybrid).
//     The correction re-anchors through the straight-line formula, which is
//     wrong for a field that climbs, so only a field the client derives alone
//     (local_predicted_deterministic) or only draws from snapshots
//     (server_snapshot_only) is accepted.
void area_effect_motion_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    const std::string& template_name,
    KernelProjectileMechanicsDefinition* mechanics) {
    const YAML::Node motion = node["motion"];
    mechanics->area_effect.motion = KernelAreaEffectMotion_Linear;
    if (!motion) {
        return;
    }
    reject_unknown_keys(
        motion,
        {"type", "hover_height", "max_slope_degrees", "step_up", "probe_depth"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE);
    const std::string type =
        motion["type"] ? motion["type"].as<std::string>() : "linear";
    if (type == "linear") {
        if (motion.size() > 1u) {
            throw std::runtime_error(
                "a linear area_effect motion takes no settings: " +
                template_name);
        }
        return;
    }
    if (type != "ground_follow") {
        throw std::runtime_error(
            "unsupported area_effect motion " + type + ": " + template_name);
    }
    if (mechanics->speed <= 0.0f) {
        throw std::runtime_error(
            "motion ground_follow needs an area_effect that travels: " +
            template_name);
    }
    if ((mechanics->area_effect.motion_collision_mask &
         KERNEL_COLLISION_LAYER_TERRAIN) == 0u) {
        throw std::runtime_error(
            "motion ground_follow needs terrain in motion_collision_mask: " +
            template_name);
    }
    if (mechanics->sync_mode ==
        KernelProjectileSyncMode_HybridDeterministicThenSnapshot) {
        throw std::runtime_error(
            "motion ground_follow needs sync_mode "
            "local_predicted_deterministic or server_snapshot_only: " +
            template_name);
    }
    if (!motion["hover_height"]) {
        throw std::runtime_error(
            "motion ground_follow needs hover_height: " + template_name);
    }
    mechanics->area_effect.motion = KernelAreaEffectMotion_GroundFollow;
    mechanics->area_effect.hover_height = positive_area_float_from_yaml(
        motion["hover_height"], 0.0f, "hover_height", template_name);
    mechanics->area_effect.max_slope_degrees = positive_area_float_from_yaml(
        motion["max_slope_degrees"], 50.0f, "max_slope_degrees", template_name);
    if (mechanics->area_effect.max_slope_degrees >= 90.0f) {
        throw std::runtime_error(
            "max_slope_degrees must be under 90: " + template_name);
    }
    mechanics->area_effect.step_up = positive_area_float_from_yaml(
        motion["step_up"], 0.5f, "step_up", template_name);
    mechanics->area_effect.probe_depth = positive_area_float_from_yaml(
        motion["probe_depth"], 0.5f, "probe_depth", template_name);
}

// `hit_response: bounce` and its `bounce:`; see KernelProjectileBounceDefinition.
void bounce_from_yaml(
    const YAML::Node& bounce,
    const std::string& path,
    std::uint32_t source_kind,
    const std::string& name,
    KernelProjectileMechanicsDefinition* mechanics) {
    const bool bounces = mechanics->hit_response == KernelProjectileHitResponse_Bounce;
    if (bounces != static_cast<bool>(bounce)) {
        throw std::runtime_error(
            "hit_response: bounce and a bounce: block come together: " + name);
    }
    if (!bounces) return;
    reject_unknown_keys(
        bounce,
        {"contacts", "up_speed", "horizontal_speed"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE);
    mechanics->max_hit_count = bounce["contacts"].as<std::uint32_t>();
    mechanics->bounce.struct_size = sizeof(mechanics->bounce);
    mechanics->bounce.up_speed = bounce["up_speed"].as<float>();
    mechanics->bounce.horizontal_speed = bounce["horizontal_speed"].as<float>();
    const auto positive = [](float v) { return std::isfinite(v) && v > 0.0f; };
    // Every contact is the server's alone to find, and the next hop starts from
    // it, so there is nothing for a client to run ahead on.
    if (mechanics->projectile_type != KernelProjectileType_Standard ||
        mechanics->motion_model != KernelProjectileMotionModel_Parabolic ||
        mechanics->sync_mode != KernelProjectileSyncMode_ServerSnapshotOnly ||
        mechanics->max_hit_count == 0u || !positive(mechanics->bounce.up_speed) ||
        !positive(mechanics->bounce.horizontal_speed) || !(mechanics->gravity.y < 0.0f)) {
        throw std::runtime_error(
            "a bouncing projectile is a standard parabolic one with sync_mode "
            "server_snapshot_only, a downward gravity, and contacts, up_speed and "
            "horizontal_speed above zero: " + name);
    }
}

ProjectileTemplateConfig projectile_template_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    const ColliderCatalogConfig& colliders) {
    reject_unknown_keys(
        node,
        {
            "id",
            "name",
            "type",
            "projectile_type",
            "kind",
            "damage",
            "sync_mode",
            "collider_template",
            "movement_model",
            "hit_response",
            "damage_shape",
            "collision_query",
            "collision_query_mode",
            "speed",
            "lifetime_ticks",
            "damage_behavior",
            "collision_mask",
            "hit_instigator",
            "motion_collision_mask",
            "area_shape",
            "half_height",
            "motion",
            "max_hit_count",
            "gravity",
            "triggers",
            "homing",
            "beam",
            "launch",
            "replication",
            "stagger",
            "bounce",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE);
    ProjectileTemplateConfig projectile_template;
    projectile_template.name = node["name"].as<std::string>();
    KernelProjectileTemplateDefinition& definition =
        projectile_template.definition;
    definition.struct_size = sizeof(KernelProjectileTemplateDefinition);
    definition.projectile_template_id = node["id"].as<std::uint32_t>();
    KernelProjectileMechanicsDefinition& mechanics = definition.mechanics;
    mechanics.struct_size = sizeof(KernelProjectileMechanicsDefinition);
    const std::string removed_radius_key = std::string("explosion_") + "radius";
    if (node[removed_radius_key]) {
        throw std::runtime_error(
            "projectile template must use triggers.on_projectile_impact "
            "instead of removed radius field: " +
            projectile_template.name);
    }
    if (node["collision_query"] && node["collision_query_mode"]) {
        throw std::runtime_error(
            "projectile template must not set both collision_query and collision_query_mode: " +
            projectile_template.name);
    }
    // One key for what a projectile is. `kind` and `projectile_type` were
    // read as aliases of it; a second spelling is a second place to look.
    for (const char* key : {"kind", "projectile_type"}) {
        if (node[key]) {
            throw std::runtime_error(
                std::string("a projectile's kind is `type`, not `") + key +
                "`: " + projectile_template.name);
        }
    }
    mechanics.projectile_type = projectile_type_from_yaml(node["type"]);
    // Optional: left out, the template has no shape, which validation allows
    // only where nothing would read one.
    mechanics.collider_template_id = node["collider_template"]
        ? collider_template_id_from_ref(node["collider_template"], colliders)
        : 0u;
    for (const char* key : {"area_shape", "half_height"}) {
        if (node[key]) {
            // Moved to the collider: a column is `shape: cylinder` with its
            // own radius and half_height (PROJECTILE_COLLIDER_DATA_OWNERSHIP).
            throw std::runtime_error(
                std::string(key) +
                " is authored on the collider template (shape: cylinder), "
                "not the projectile: " + projectile_template.name);
        }
    }
    if (node["replication"]) {
        const std::string replication = node["replication"].as<std::string>();
        if (replication == "derived") {
            mechanics.replication = KernelProjectileReplication_Derived;
        } else if (replication != "replicated") {
            throw std::runtime_error(
                "replication must be replicated or derived: " +
                projectile_template.name);
        }
    }
    // What each hit's damage adds to the target's stagger meter. Left out, it
    // is derived from the damage; 0 is none. Authored here, with the damage,
    // because an impact graph no longer carries the hit's damage.
    if (node["stagger"]) {
        const float stagger = node["stagger"].as<float>();
        if (!std::isfinite(stagger) || stagger < 0.0f) {
            throw std::runtime_error(
                "projectile stagger must be finite and >= 0: " +
                projectile_template.name);
        }
        mechanics.stagger_authored = 1u;
        mechanics.stagger = stagger;
    }
    const bool derived =
        mechanics.replication == KernelProjectileReplication_Derived;
    const std::uint32_t static_collision_mask =
        KERNEL_COLLISION_MASK_ACTOR | KERNEL_COLLISION_MASK_STATIC_WORLD;
    mechanics.collision_mask = collision_mask_from_yaml(
        node["collision_mask"],
        mechanics.projectile_type == KernelProjectileType_AreaEffect
            ? KERNEL_COLLISION_MASK_ACTOR
            : static_collision_mask);
        const std::uint32_t supported_collision_mask =
            KERNEL_COLLISION_LAYER_LIMB |
            (mechanics.projectile_type == KernelProjectileType_AreaEffect
            ? KERNEL_COLLISION_MASK_ACTOR | KERNEL_COLLISION_MASK_PROP
            : mechanics.projectile_type == KernelProjectileType_Beam
                ? static_collision_mask
                : static_collision_mask | KERNEL_COLLISION_LAYER_PROJECTILE);
    require_supported_collision_mask(
        mechanics.collision_mask,
        supported_collision_mask,
        "projectile " + projectile_template.name);
    mechanics.collision_query_mode = collision_query_mode_from_yaml(
        node["collision_query_mode"] ? node["collision_query_mode"]
                                     : node["collision_query"]);
    // Parsed before the area_effect branch below, which returns early. An
    // area effect authors triggers like any other projectile -- rocket_explosion
    // carries the damage-and-impulse graph -- and leaving this after that return
    // dropped them silently, since "triggers" is a known key and so survives
    // reject_unknown_keys either way.
    const YAML::Node triggers = node["triggers"];
    if (triggers) {
        reject_unknown_keys(
            triggers,
            {"on_projectile_impact", "on_expired"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE,
            definition.projectile_template_id);
        if (triggers["on_projectile_impact"]) {
            projectile_template.projectile_impact_trigger =
                trigger_binding_from_yaml(
                    triggers["on_projectile_impact"],
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE,
                    definition.projectile_template_id);
        }
        if (triggers["on_expired"]) {
            projectile_template.expired_trigger =
                trigger_binding_from_yaml(
                    triggers["on_expired"],
                    path,
                    source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE,
                    definition.projectile_template_id);
        }
    }

    if (mechanics.projectile_type == KernelProjectileType_AreaEffect) {
        const YAML::Node damage_behavior = node["damage_behavior"];
        if (!damage_behavior) {
            throw std::runtime_error(
                "area_effect projectile requires damage_behavior: " +
                projectile_template.name);
        }
        reject_unknown_keys(
            damage_behavior,
            {
                "type",
                "damage_interval_ticks",
                "falloff",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE,
            definition.projectile_template_id);
        const std::string damage_type =
            damage_behavior["type"] ? damage_behavior["type"].as<std::string>()
                                    : "";
        if (damage_type != "area_interval") {
            throw std::runtime_error(
                "area_effect projectile requires damage_behavior.type area_interval: " +
                projectile_template.name);
        }
        // Three of the four fields below are the area effect's own to decide,
        // and authoring them silently did nothing: an area effect spawns with
        // zero velocity, so a motion model has nothing to integrate; it always
        // ends on its lifetime; and its damage comes from damage_behavior, not
        // from a shape. Rejecting them says so where it can be read, the same
        // way a key nothing implements is rejected.
        for (const char* overridden :
             {"movement_model", "hit_response", "damage_shape"}) {
            if (node[overridden]) {
                throw std::runtime_error(
                    std::string("area_effect projectile must not author ") +
                    overridden + ": " + projectile_template.name);
            }
        }
        // An area effect expires in simulate_area_effects, which queues no
        // trigger, so a binding here loaded cleanly and never fired. A delay
        // that ends in on_expired belongs on a stationary standard marker.
        if (triggers && triggers["on_expired"]) {
            throw std::runtime_error(
                "on_expired is not supported on area_effect projectiles: " +
                projectile_template.name);
        }
        if (node["launch"]) {
            throw std::runtime_error(
                "launch is only supported on standard projectiles: " +
                projectile_template.name);
        }
        if (derived && node["sync_mode"] &&
            node["sync_mode"].as<std::string>() != "server_snapshot_only") {
            throw std::runtime_error(
                "a derived projectile needs sync_mode server_snapshot_only: " +
                projectile_template.name);
        }
        mechanics.motion_model = KernelProjectileMotionModel_Linear;
        // A field that travels -- a tornado rather than a blast. Zero is the
        // standing behaviour: the effect sits where it was spawned. Read here
        // because this branch returns before the generic speed read below,
        // which is why authoring speed on an area effect used to do nothing at
        // all. The motion model stays linear: a travelling field follows a
        // straight line for now, and homing is deliberately still limited to
        // standard projectiles.
        mechanics.speed = node["speed"] ? node["speed"].as<float>() : 0.0f;
        if (!std::isfinite(mechanics.speed) || mechanics.speed < 0.0f) {
            throw std::runtime_error(
                "area_effect projectile speed must be finite and non-negative: " +
                projectile_template.name);
        }
        // sync_mode is the one that is a real choice. It defaults to
        // server-only, as it always has, but a locally predicted area effect is
        // a shape the kernel implements -- an impact impulse on the local
        // player is predicted only for one it owns -- and forcing the field
        // here made that unreachable from authoring while still accepting the
        // key.
        mechanics.sync_mode = node["sync_mode"]
            ? projectile_sync_mode_from_yaml(node["sync_mode"])
            : KernelProjectileSyncMode_ServerSnapshotOnly;
        mechanics.hit_response = KernelProjectileHitResponse_Destroy;
        mechanics.damage = node["damage"].as<std::uint16_t>();
        // Zero is a field that deals no damage of its own -- a push, a pull --
        // rather than a placeholder 1 its graph is trusted to ignore.
        mechanics.damage_shape = mechanics.damage == 0
            ? KernelProjectileDamageShape_None
            : KernelProjectileDamageShape_DirectHit;
        mechanics.damage_falloff =
            damage_falloff_from_yaml(damage_behavior["falloff"]);
        mechanics.max_hit_count = 1;
        mechanics.area_effect.struct_size =
            sizeof(KernelAreaEffectMechanicsDefinition);
        area_effect_reach_from_collider(
            colliders, projectile_template.name, &mechanics);
        mechanics.area_effect.damage_per_interval = mechanics.damage;
        mechanics.area_effect.damage_interval_ticks =
            damage_behavior["damage_interval_ticks"].as<std::uint32_t>();
        mechanics.area_effect.lifetime_ticks =
            node["lifetime_ticks"].as<std::uint32_t>();
        mechanics.area_effect.collision_mask = mechanics.collision_mask;
        // What stops the effect as it travels, as opposed to collision_mask
        // above, which is who it affects. Absent means nothing stops it: it
        // crosses walls, and no swept query is run for it at all.
        mechanics.area_effect.motion_collision_mask = collision_mask_from_yaml(
            node["motion_collision_mask"], KERNEL_COLLISION_MASK_NONE);
        require_supported_collision_mask(
            mechanics.area_effect.motion_collision_mask,
            KERNEL_COLLISION_MASK_STATIC_WORLD,
            "area_effect motion_collision_mask " + projectile_template.name);
        if (mechanics.area_effect.motion_collision_mask != 0u &&
            mechanics.speed <= 0.0f) {
            throw std::runtime_error(
                "motion_collision_mask needs an area_effect that travels: " +
                projectile_template.name);
        }
        // Off unless authored: an area effect that reaches its own shooter also
        // damages them, so it has to be asked for rather than inherited.
        mechanics.area_effect.hit_instigator = static_cast<std::uint8_t>(
            node["hit_instigator"] && node["hit_instigator"].as<bool>() ? 1 : 0);
        area_effect_motion_from_yaml(
            node, path, source_kind, projectile_template.name, &mechanics);
        return projectile_template;
    }

    if (const ColliderTemplateConfig* collider = collider_template_from_id(
            colliders, mechanics.collider_template_id);
        collider != nullptr &&
        collider->definition.shape_type == KernelColliderShapeType_Cylinder) {
        throw std::runtime_error(
            "a cylinder collider is an area effect's reach only: " +
            projectile_template.name);
    }

    for (const char* key : {"motion"}) {
        if (node[key]) {
            // A standard projectile's flight and a beam's reach are answered
            // by their own fields; these only shape an area effect's field.
            throw std::runtime_error(
                std::string(key) +
                " is only supported on area_effect projectiles: " +
                projectile_template.name);
        }
    }

    if (node["motion_collision_mask"]) {
        // Every other projectile type already answers "what stops me" with its
        // own collision_mask. Only an area effect needs the two questions kept
        // apart, because its collision_mask is spoken for.
        throw std::runtime_error(
            "motion_collision_mask is only supported on area_effect projectiles: " +
            projectile_template.name);
    }
    if (node["hit_instigator"]) {
        // Only the area effect query is authored here. A standard projectile or
        // a beam filters its shooter out somewhere else entirely, so accepting
        // the key on one would be a promise nothing keeps.
        throw std::runtime_error(
            "hit_instigator is only supported on area_effect projectiles: " +
            projectile_template.name);
    }
    const YAML::Node launch = node["launch"];
    mechanics.motion_model = motion_model_from_yaml(node["movement_model"]);
    // A launch rule starts the projectile somewhere only the server decides,
    // so there is nothing for a client to predict: it defaults to, and only
    // accepts, server_snapshot_only.
    mechanics.sync_mode = (launch || derived) && !node["sync_mode"]
        ? static_cast<std::uint8_t>(KernelProjectileSyncMode_ServerSnapshotOnly)
        : projectile_sync_mode_from_yaml(node["sync_mode"]);
    // A derived projectile is drawn from a path every client works out for
    // itself, so what ends it must be something every client has: the static
    // world, never an actor that moves only on the server.
    if (derived) {
        if (mechanics.sync_mode != KernelProjectileSyncMode_ServerSnapshotOnly) {
            throw std::runtime_error(
                "a derived projectile needs sync_mode server_snapshot_only: " +
                projectile_template.name);
        }
        if (mechanics.projectile_type == KernelProjectileType_Beam ||
            mechanics.motion_model == KernelProjectileMotionModel_Homing) {
            throw std::runtime_error(
                "a derived projectile cannot be a beam or homing: " +
                projectile_template.name);
        }
        if ((mechanics.collision_mask &
             ~(KERNEL_COLLISION_LAYER_TERRAIN |
               KERNEL_COLLISION_LAYER_STATIC_OBSTACLE)) != 0u) {
            throw std::runtime_error(
                "a derived projectile may only collide with terrain and "
                "static obstacles: " +
                projectile_template.name);
        }
    }
    mechanics.hit_response = hit_response_from_yaml(node["hit_response"]);
    mechanics.damage_shape = damage_shape_from_yaml(node["damage_shape"]);
    mechanics.damage = node["damage"].as<std::uint16_t>();
    if (launch && node["speed"]) {
        throw std::runtime_error(
            "a projectile with a launch rule derives its speed; do not author "
            "speed: " +
            projectile_template.name);
    }
    mechanics.speed = launch ? 0.0f : node["speed"].as<float>();
    mechanics.lifetime_ticks = node["lifetime_ticks"].as<std::uint32_t>();
    mechanics.gravity = vec3_from_yaml(node["gravity"]);
    if (launch) {
        read_projectile_launch(
            launch,
            &mechanics,
            projectile_template.name,
            path,
            source_kind,
            definition.projectile_template_id);
    }
    if (mechanics.projectile_type == KernelProjectileType_Standard && !launch &&
        !(mechanics.speed > 0.0f) && !is_stationary_marker(mechanics)) {
        throw std::runtime_error(
            "standard projectile speed must be positive; speed 0 is only "
            "accepted for a marker with collision_mask: none, linear motion "
            "and no gravity: " +
            projectile_template.name);
    }
    mechanics.max_hit_count =
        node["max_hit_count"] ? node["max_hit_count"].as<std::uint32_t>() : 1u;
    bounce_from_yaml(node["bounce"], path, source_kind, projectile_template.name, &mechanics);

    if (mechanics.projectile_type == KernelProjectileType_Beam) {
        // Optional: all it may say is how long the beam outlives its last
        // refresh. Its reach is the collider's box -- length along z, width
        // the larger of x and y -- which the kernel reads from it too.
        const YAML::Node beam = node["beam"];
        if (beam) {
            for (const char* key : {"length", "radius"}) {
                if (beam[key]) {
                    throw std::runtime_error(
                        std::string("beam.") + key +
                        " is the collider's (an oriented box's half_extents), "
                        "not the projectile's: " + projectile_template.name);
                }
            }
            reject_unknown_keys(
                beam,
                {"lifetime_ticks"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE,
                definition.projectile_template_id);
        }
        const ColliderTemplateConfig* beam_collider =
            collider_template_from_id(colliders, mechanics.collider_template_id);
        if (beam_collider == nullptr ||
            (beam_collider->definition.shape_type != KernelColliderShapeType_Aabb &&
             beam_collider->definition.shape_type !=
                 KernelColliderShapeType_OrientedBox)) {
            throw std::runtime_error(
                "a beam's collider must be a box: " + projectile_template.name);
        }
        const KernelVec4& box = beam_collider->definition.shape_params;
        mechanics.beam.struct_size = sizeof(KernelBeamMechanicsDefinition);
        mechanics.beam.length = box.z * 2.0f;
        mechanics.beam.radius = std::max(box.x, box.y);
        mechanics.beam.lifetime_ticks =
            beam && beam["lifetime_ticks"] ? beam["lifetime_ticks"].as<std::uint32_t>() : 2u;
        // Derived, not authored. A beam's damage is the template's `damage`
        // read as "per tick", and its targets are the template's
        // `collision_mask` -- beam_system only ever reads these two copies, so
        // deriving them is what stops the block and the template disagreeing.
        mechanics.beam.damage_per_tick = mechanics.damage;
        mechanics.beam.collision_mask = mechanics.collision_mask;
    } else if (node["beam"]) {
        throw std::runtime_error("beam block requires projectile type: beam");
    }

    if (mechanics.motion_model == KernelProjectileMotionModel_Homing) {
        const YAML::Node homing = node["homing"];
        if (!homing) {
            throw std::runtime_error(
                "homing projectile template requires homing block: " +
                projectile_template.name);
        }
        reject_unknown_keys(
            homing,
            {
                "homing_mode",
                "sync_mode",
                "boost_ticks",
                "lock_on_range",
                "lose_target_range",
                "lock_cone_degrees",
                "max_turn_degrees_per_tick",
                "acceleration",
                "max_speed",
            },
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE,
            definition.projectile_template_id);
        mechanics.homing.struct_size =
            sizeof(KernelHomingMechanicsDefinition);
        mechanics.homing.homing_mode =
            homing_mode_from_yaml(homing["homing_mode"]);
        mechanics.homing.sync_mode =
            projectile_sync_mode_from_yaml(
                homing["sync_mode"] ? homing["sync_mode"] : node["sync_mode"]);
        if (mechanics.homing.sync_mode != mechanics.sync_mode) {
            throw std::runtime_error(
                "projectile sync_mode must match homing sync_mode: " +
                projectile_template.name);
        }
        mechanics.homing.boost_ticks =
            homing["boost_ticks"].as<std::uint32_t>();
        mechanics.homing.lock_on_range =
            homing["lock_on_range"].as<float>();
        mechanics.homing.lose_target_range =
            homing["lose_target_range"].as<float>();
        mechanics.homing.lock_cone_degrees =
            homing["lock_cone_degrees"].as<float>();
        mechanics.homing.max_turn_degrees_per_tick =
            homing["max_turn_degrees_per_tick"].as<float>();
        mechanics.homing.acceleration =
            homing["acceleration"].as<float>();
        mechanics.homing.max_speed = homing["max_speed"].as<float>();
    } else if (node["homing"]) {
        throw std::runtime_error(
            "homing block requires movement_model: homing");
    }
    return projectile_template;
}

ProjectileTemplateConfig* projectile_template_from_ref(
    const YAML::Node& node,
    std::vector<ProjectileTemplateConfig>* projectile_templates);

std::string trigger_parameter_value(
    const ProjectileTriggerBindingConfig& binding,
    const ActionGraphParameterConfig& parameter) {
    const auto found = std::find_if(
        binding.parameters.begin(),
        binding.parameters.end(),
        [&](const auto& value) { return value.first == parameter.name; });
    if (found != binding.parameters.end()) {
        return found->second;
    }
    if (parameter.has_default) {
        return parameter.default_value;
    }
    throw std::runtime_error(
        "required action graph parameter is missing: " + parameter.name);
}

const ActionGraphParameterConfig& graph_parameter_named(
    const ActionGraphTemplateConfig& graph,
    const std::string& name) {
    const auto found = std::find_if(
        graph.parameters.begin(),
        graph.parameters.end(),
        [&](const ActionGraphParameterConfig& parameter) {
            return parameter.name == name;
        });
    if (found == graph.parameters.end()) {
        throw std::runtime_error(
            "action references undeclared graph parameter: " + name);
    }
    return *found;
}

// What a binding supplied for a field authored as params.<name>, read whole:
// "12abc" is a typo, not 12.
float bound_float(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const std::string& name) {
    const std::string text =
        trigger_parameter_value(binding, graph_parameter_named(graph, name));
    std::size_t parsed = 0;
    float value = 0.0f;
    try {
        value = std::stof(text, &parsed);
    } catch (const std::exception&) {
        parsed = 0;
    }
    if (parsed == 0 || parsed != text.size() || !std::isfinite(value)) {
        throw std::runtime_error(
            "action graph parameter " + name + " must be a finite number, got " +
            text + ": " + graph.id);
    }
    return value;
}

std::uint32_t bound_uint32(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const std::string& name) {
    const std::string text =
        trigger_parameter_value(binding, graph_parameter_named(graph, name));
    std::size_t parsed = 0;
    unsigned long long value = 0;
    try {
        value = std::stoull(text, &parsed);
    } catch (const std::exception&) {
        parsed = 0;
    }
    if (parsed == 0 || parsed != text.size() || text.front() == '-' ||
        value > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error(
            "action graph parameter " + name +
            " must be a non-negative integer, got " + text + ": " + graph.id);
    }
    return static_cast<std::uint32_t>(value);
}

std::uint8_t compile_possibility(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action) {
    if (action.possibility_parameter.empty()) {
        return action.possibility_percent;
    }
    return possibility_percent_from_text(
        trigger_parameter_value(
            binding, graph_parameter_named(graph, action.possibility_parameter)),
        graph.id);
}

std::uint32_t compile_impulse_lockout(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action) {
    if (action.lockout_ticks_parameter.empty()) {
        return action.lockout_ticks;
    }
    const std::uint32_t lockout =
        bound_uint32(binding, graph, action.lockout_ticks_parameter);
    if (lockout > KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) {
        throw std::runtime_error(
            "apply_impulse lockout_ticks must not exceed " +
            std::to_string(KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) + ": " + graph.id);
    }
    return lockout;
}

std::uint16_t compile_impulse_flags(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action) {
    bool cancel_fall = action.cancel_fall;
    if (!action.cancel_fall_parameter.empty()) {
        const std::string text = trigger_parameter_value(
            binding, graph_parameter_named(graph, action.cancel_fall_parameter));
        if (text != "true" && text != "false") {
            throw std::runtime_error(
                "apply_impulse cancel_fall must be true or false: " + graph.id);
        }
        cancel_fall = text == "true";
    }
    return cancel_fall ? KERNEL_IMPULSE_FLAG_CANCEL_FALL : 0u;
}

// apply_status's strength: the literal, or what the binding supplies. A bound
// 0 is "weigh against nobody", the same as leaving the literal out.
float compile_status_strength(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action) {
    if (action.status_strength_parameter.empty()) {
        return action.status_strength;
    }
    const float strength =
        bound_float(binding, graph, action.status_strength_parameter);
    if (strength < 0.0f) {
        throw std::runtime_error(
            "apply_status strength must be finite and >= 0: " + graph.id);
    }
    return strength;
}

// refill_weapon_reserve's count and percent, literal or bound, with the
// ranges a literal is held to.
void compile_reserve_refill(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action,
    KernelActionDefinition* compiled_action) {
    compiled_action->reserve_refill_count = action.reserve_refill_count;
    compiled_action->reserve_refill_percent = action.reserve_refill_percent;
    if (!action.reserve_refill_count_parameter.empty()) {
        const std::uint32_t count =
            bound_uint32(binding, graph, action.reserve_refill_count_parameter);
        if (count == 0u || count > UINT16_MAX) {
            throw std::runtime_error(
                "refill_weapon_reserve count must be 1 to 65535: " + graph.id);
        }
        compiled_action->reserve_refill_count = static_cast<std::uint16_t>(count);
    }
    if (!action.reserve_refill_percent_parameter.empty()) {
        const std::uint32_t percent =
            bound_uint32(binding, graph, action.reserve_refill_percent_parameter);
        if (percent == 0u || percent > 100u) {
            throw std::runtime_error(
                "refill_weapon_reserve percent must be 1 to 100: " + graph.id);
        }
        compiled_action->reserve_refill_percent = static_cast<std::uint16_t>(percent);
    }
}

// Both trigger compilers -- projectile and entity -- resolve apply_impulse's
// strength identically. A [horizontal, vertical] pair, from the binding or
// the graph's default, is the split reading; a scalar is the radial one. A
// binding never turns a split default radial behind the author's back: it
// overrides a pair with a pair.
void compile_impulse_strength(
    const TriggerBindingConfig& binding,
    const ActionGraphParameterConfig& strength_parameter,
    KernelActionDefinition* compiled_action,
    const char* diagnostic) {
    const auto override_binding = std::find_if(
        binding.parameters.begin(),
        binding.parameters.end(),
        [&](const auto& value) {
            return value.first == strength_parameter.name;
        });
    std::optional<std::array<float, 2>> pair =
        strength_parameter.default_strength_pair;
    if (override_binding != binding.parameters.end()) {
        pair = strength_pair_from_binding_text(
            override_binding->second, binding.action_graph_ref);
        if (!pair.has_value() &&
            strength_parameter.default_strength_pair.has_value()) {
            throw std::runtime_error(
                "apply_impulse strength defaults to [horizontal, vertical]; "
                "a binding must override it with a pair too: " +
                binding.action_graph_ref);
        }
    }
    if (pair.has_value()) {
        compiled_action->impulse_strength_mode =
            KERNEL_IMPULSE_STRENGTH_MODE_SPLIT;
        compiled_action->impulse_strength = (*pair)[0];
        compiled_action->impulse_strength_vertical = (*pair)[1];
        return;
    }
    const std::string strength =
        trigger_parameter_value(binding, strength_parameter);
    std::size_t parsed = 0;
    const float parsed_strength = std::stof(strength, &parsed);
    if (parsed != strength.size() || !std::isfinite(parsed_strength) ||
        parsed_strength <= 0.0f) {
        throw std::runtime_error(diagnostic);
    }
    compiled_action->impulse_strength_mode =
        KERNEL_IMPULSE_STRENGTH_MODE_RADIAL;
    compiled_action->impulse_strength = parsed_strength;
    compiled_action->impulse_strength_vertical = 0.0f;
}

bool event_expression_available(
    std::string_view trigger_name,
    std::string_view expression) {
    if (!expression.starts_with("event.")) {
        return true;
    }
    if (expression == "event.subject" || expression == "event.position") {
        return true;
    }
    if (expression == "event.item") {
        return trigger_name == "on_item_used";
    }
    // A trigger volume's actor is its instigator and its target both, and
    // the direction runs from the volume to it.
    const bool volume_trigger = trigger_name == "on_enter" ||
        trigger_name == "on_overlap" || trigger_name == "on_exit";
    if (expression == "event.target") {
        // on_expired (ABI 110, I2): an actor strike's cast reports the actor
        // it locked; every other expiry reports none, so a graph asking for
        // it there gates on it (when: event.has_target, or a lock_strike,
        // which skips a missing target).
        return trigger_name == "on_activated" ||
            trigger_name == "on_item_used" ||
            trigger_name == "on_collision" ||
            trigger_name == "on_projectile_impact" ||
            trigger_name == "on_expired" ||
            volume_trigger;
    }
    if (expression == "event.instigator") {
        return trigger_name == "on_activated" ||
            trigger_name == "on_item_used" ||
            trigger_name == "on_health_depleted" ||
            trigger_name == "on_destroy_entity" ||
            trigger_name == "on_projectile_impact" ||
            trigger_name == "on_expired" ||
            trigger_name == "on_apply" ||
            trigger_name == "on_tick" ||
            trigger_name == "on_expire" ||
            volume_trigger;
    }
    if (expression == "event.direction") {
        // on_destroy_entity: away from whoever destroyed it, or straight up
        // when nobody did (expiry, eviction), so it is never zero.
        return trigger_name == "on_activated" ||
            trigger_name == "on_item_used" ||
            trigger_name == "on_collision" ||
            trigger_name == "on_projectile_impact" ||
            trigger_name == "on_expired" ||
            trigger_name == "on_destroy_entity" ||
            volume_trigger;
    }
    if (expression == "event.subject_direction") {
        // Only a projectile's own triggers have a subject that was going
        // somewhere to report.
        return trigger_name == "on_projectile_impact" ||
            trigger_name == "on_expired";
    }
    if (expression == "event.subject_position") {
        // Filled in by the projectile, area-effect and melee producers, which
        // all run a projectile template's triggers.
        return trigger_name == "on_projectile_impact" ||
            trigger_name == "on_expired";
    }
    if (expression == "event.surface_normal") {
        // Only an impact strikes a face; an expiry ends in mid-air. Which
        // projectiles may ask is narrower still -- see the spawn_projectile
        // compile in compile_projectile_trigger_binding.
        return trigger_name == "on_projectile_impact";
    }
    return false;
}

void validate_trigger_parameters(
    const TriggerBindingConfig& binding,
    std::string_view trigger_name,
    const ActionGraphTemplateConfig& graph) {
    std::unordered_set<std::string> seen_parameters;
    for (const auto& parameter : binding.parameters) {
        if (!seen_parameters.insert(parameter.first).second ||
            std::none_of(
                graph.parameters.begin(),
                graph.parameters.end(),
                [&](const ActionGraphParameterConfig& declaration) {
                    return declaration.name == parameter.first;
                })) {
            throw std::runtime_error(
                "trigger binding passes undeclared or duplicate parameter: " +
                parameter.first);
        }
        if (!event_expression_available(trigger_name, parameter.second)) {
            throw std::runtime_error(
                std::string(trigger_name) + " does not provide " +
                parameter.second);
        }
    }
    for (const ActionGraphParameterConfig& parameter : graph.parameters) {
        if ((parameter.default_vec3.has_value() ||
             parameter.default_strength_pair.has_value()) &&
            std::none_of(
                binding.parameters.begin(),
                binding.parameters.end(),
                [&](const auto& value) { return value.first == parameter.name; })) {
            continue;
        }
        const std::string value = trigger_parameter_value(binding, parameter);
        if (!event_expression_available(trigger_name, value)) {
            throw std::runtime_error(
                std::string(trigger_name) + " does not provide " + value);
        }
    }
}

void compile_damage_stagger(
    const ActionGraphActionConfig& action,
    KernelActionDefinition* compiled_action) {
    if (action.stagger.has_value()) {
        compiled_action->damage_stagger_authored = 1u;
        compiled_action->damage_stagger = *action.stagger;
    }
}

void mirror_first_action(KernelActionTriggerDefinition* trigger) {
    if (trigger == nullptr || trigger->action_count == 0u) {
        return;
    }
    const KernelActionDefinition& action = trigger->actions[0];
    trigger->action_type = action.action_type;
    trigger->target_source = action.target_source;
    trigger->damage_amount = action.damage_amount;
    trigger->spawn_entity_template_id = action.spawn_entity_template_id;
    trigger->spawn_projectile_template_id = action.spawn_projectile_template_id;
    trigger->position_source = action.position_source;
    trigger->direction_source = action.direction_source;
    trigger->owner_source = action.owner_source;
    trigger->spawn_item_template_id = action.spawn_item_template_id;
    trigger->spawn_item_quantity = action.spawn_item_quantity;
    trigger->health_change_amount = action.health_change_amount;
    trigger->condition_type = action.condition_type;
    trigger->impulse_strength = action.impulse_strength;
    trigger->impulse_direction = action.impulse_direction;
    trigger->impulse_lockout_ticks = action.impulse_lockout_ticks;
    trigger->impulse_strength_mode = action.impulse_strength_mode;
    trigger->impulse_strength_vertical = action.impulse_strength_vertical;
    trigger->impulse_flags = action.impulse_flags;
    trigger->damage_stagger_authored = action.damage_stagger_authored;
    trigger->damage_stagger = action.damage_stagger;
    trigger->status_effect_id = action.status_effect_id;
    trigger->modifier_operation = action.modifier_operation;
    trigger->modifier_value = action.modifier_value;
}

// Both trigger compilers -- projectile and entity -- resolve apply_pull's
// point the same way. The point has to come from the event: a literal anchor
// would be a fixed spot in the world, and a literal heading has nothing to be
// relative to. Whether the event offers the expression at all was already
// checked against the trigger by validate_trigger_parameters.
void compile_pull_action(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphParameterConfig& point_parameter,
    const ActionGraphActionConfig& action,
    KernelActionDefinition* compiled_action) {
    compiled_action->action_type = KernelEntityTriggerActionType_ApplyPull;
    compiled_action->pull_mode = action.pull_mode;
    compiled_action->pull_distance = action.pull_distance_parameter.empty()
        ? action.pull_distance
        : bound_float(binding, graph, action.pull_distance_parameter);
    compiled_action->pull_airtime_ticks =
        action.pull_airtime_ticks_parameter.empty()
        ? action.pull_airtime_ticks
        : bound_uint32(binding, graph, action.pull_airtime_ticks_parameter);
    compiled_action->pull_max_speed = action.pull_max_speed_parameter.empty()
        ? action.pull_max_speed
        : bound_float(binding, graph, action.pull_max_speed_parameter);
    compiled_action->pull_strength = action.pull_strength_parameter.empty()
        ? action.pull_strength
        : bound_float(binding, graph, action.pull_strength_parameter);
    // A literal set was checked at load; this catches the bound ones, which
    // only exist once a binding supplies them.
    if (!pull_is_authorable(
            compiled_action->pull_mode,
            compiled_action->pull_distance,
            compiled_action->pull_airtime_ticks,
            compiled_action->pull_max_speed,
            compiled_action->pull_strength)) {
        throw std::runtime_error(
            "apply_pull needs airtime_ticks in 1.." +
            std::to_string(KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) +
            ", a positive max_speed and strength, and a non-negative "
            "distance with anchor or a non-zero one with direction: " +
            graph.id);
    }
    const bool bound = std::any_of(
        binding.parameters.begin(),
        binding.parameters.end(),
        [&](const auto& value) { return value.first == point_parameter.name; });
    if (!bound && point_parameter.default_vec3.has_value()) {
        throw std::runtime_error(
            "apply_pull anchor/direction must bind to an event expression, "
            "not a vec3 default");
    }
    const std::string point = trigger_parameter_value(binding, point_parameter);
    if (action.pull_mode == KERNEL_PULL_MODE_TO_POINT) {
        if (point == "event.subject_position") {
            compiled_action->position_source =
                KernelEventVec3Source_SubjectPosition;
        } else if (point == "event.position") {
            compiled_action->position_source = KernelEventVec3Source_Position;
        } else {
            throw std::runtime_error(
                "apply_pull anchor must be event.subject_position or "
                "event.position");
        }
        return;
    }
    if (point == "event.direction") {
        compiled_action->direction_source = KernelEventVec3Source_Direction;
    } else if (point == "event.subject_direction") {
        compiled_action->direction_source =
            KernelEventVec3Source_SubjectDirection;
    } else {
        throw std::runtime_error(
            "apply_pull direction must be event.direction or "
            "event.subject_direction");
    }
}

// apply_status's optional direction: an event direction, or a vec3 default
// when the binding leaves it unset.
void compile_status_direction(
    const TriggerBindingConfig& binding,
    const ActionGraphParameterConfig& direction_parameter,
    KernelActionDefinition* compiled_action) {
    compiled_action->status_direction_authored = 1u;
    const bool bound = std::any_of(
        binding.parameters.begin(),
        binding.parameters.end(),
        [&](const auto& value) { return value.first == direction_parameter.name; });
    if (!bound && direction_parameter.default_vec3.has_value()) {
        compiled_action->direction_source = KernelEventVec3Source_Literal;
        compiled_action->impulse_direction = *direction_parameter.default_vec3;
        return;
    }
    const std::string direction = trigger_parameter_value(binding, direction_parameter);
    if (direction == "event.direction") {
        compiled_action->direction_source = KernelEventVec3Source_Direction;
    } else if (direction == "event.subject_direction") {
        compiled_action->direction_source = KernelEventVec3Source_SubjectDirection;
    } else {
        throw std::runtime_error(
            "apply_status direction must be event.direction, "
            "event.subject_direction or a vec3 default");
    }
}

// spawn_projectile's lifetime and repeat, literal or bound, held to the
// limits read_spawn_repeat holds a literal to.
void compile_spawn_repeat(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action,
    KernelActionDefinition* compiled_action) {
    std::uint32_t lifetime = action.spawn_lifetime_ticks;
    if (!action.spawn_lifetime_ticks_parameter.empty()) {
        lifetime = bound_uint32(binding, graph, action.spawn_lifetime_ticks_parameter);
        if (lifetime == 0u) {
            throw std::runtime_error(
                "spawn_projectile lifetime_ticks must be at least 1: " + graph.id);
        }
    }
    std::uint32_t count_min = action.repeat_count_min;
    std::uint32_t count_max = action.repeat_count_max;
    if (!action.repeat_count_parameter.empty()) {
        const std::string text = trigger_parameter_value(
            binding, graph_parameter_named(graph, action.repeat_count_parameter));
        if (!text.empty() && text.front() == '[') {
            const YAML::Node pair = YAML::Load(text);
            count_min = pair[0].as<std::uint32_t>();
            count_max = pair[1].as<std::uint32_t>();
        } else {
            count_min = bound_uint32(binding, graph, action.repeat_count_parameter);
            count_max = count_min;
        }
        if (count_min < 1u || count_min > count_max ||
            count_max > KERNEL_MAX_ACTION_REPEAT) {
            throw std::runtime_error(
                "spawn_projectile repeat count must satisfy 1 <= min <= max <= " +
                std::to_string(KERNEL_MAX_ACTION_REPEAT) + ": " + graph.id);
        }
    }
    float scatter = action.repeat_scatter_radius;
    if (!action.repeat_scatter_radius_parameter.empty()) {
        scatter = bound_float(binding, graph, action.repeat_scatter_radius_parameter);
        if (action.repeat_line) {
            require_repeat_line_spacing(scatter, graph.id);
        } else if (scatter < 0.0f || (action.repeat_cylinder && scatter == 0.0f)) {
            throw std::runtime_error(
                "spawn_projectile repeat scatter_radius must be finite and "
                "non-negative, and positive for a cylinder: " + graph.id);
        }
    }
    const std::uint32_t stagger =
        action.repeat_stagger_lifetime_ticks_parameter.empty()
        ? action.repeat_stagger_lifetime_ticks
        : bound_uint32(binding, graph, action.repeat_stagger_lifetime_ticks_parameter);
    compiled_action->spawn_lifetime_ticks = lifetime;
    compiled_action->repeat_count_min = static_cast<std::uint8_t>(count_min);
    compiled_action->repeat_count_max = static_cast<std::uint8_t>(count_max);
    compiled_action->repeat_scatter_radius = scatter;
    compiled_action->repeat_layout = action.repeat_line
        ? KERNEL_ACTION_REPEAT_LAYOUT_LINE
        : action.repeat_cylinder ? KERNEL_ACTION_REPEAT_LAYOUT_CYLINDER
                                 : KERNEL_ACTION_REPEAT_LAYOUT_DISC;
    compiled_action->repeat_stagger_lifetime_ticks = stagger;
}

void compile_lock_strike(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action,
    const ColliderCatalogConfig& colliders,
    const std::vector<ProjectileTemplateConfig>& projectile_templates,
    KernelActionDefinition* compiled_action);

void compile_projectile_trigger_binding(
    const ProjectileTriggerBindingConfig& binding,
    bool expired,
    const std::vector<ActionGraphTemplateConfig>& action_graph_templates,
    std::vector<ProjectileTemplateConfig>* projectile_templates,
    ProjectileTemplateConfig* projectile_template,
    const std::vector<StatusEffectTemplateConfig>* status_effect_templates,
    const ColliderCatalogConfig* colliders = nullptr) {
    if (binding.action_graph_ref.empty()) {
        return;
    }
    const std::string_view trigger_name =
        expired ? "on_expired" : "on_projectile_impact";
    const ActionGraphTemplateConfig* graph = action_graph_template_from_ref(
        binding.action_graph_ref,
        action_graph_templates,
        "projectile " + projectile_template->name + " " + std::string(trigger_name));
    validate_trigger_parameters(binding, trigger_name, *graph);
    const auto graph_parameter = [&](const std::string& name)
        -> const ActionGraphParameterConfig& {
        const auto found = std::find_if(
            graph->parameters.begin(),
            graph->parameters.end(),
            [&](const ActionGraphParameterConfig& parameter) {
                return parameter.name == name;
            });
        if (found == graph->parameters.end()) {
            throw std::runtime_error(
                "action references undeclared graph parameter: " + name);
        }
        return *found;
    };
    const auto entity_ref_source = [](const std::string& expression)
        -> std::uint8_t {
        if (expression == "self") return KernelEntityRefSource_Self;
        if (expression == "event.subject") return KernelEntityRefSource_EventSubject;
        if (expression == "event.target") return KernelEntityRefSource_EventTarget;
        if (expression == "event.instigator") return KernelEntityRefSource_EventInstigator;
        throw std::runtime_error(
            "action parameter must be an entity reference expression");
    };
    KernelActionTriggerDefinition& compiled =
        expired
        ? projectile_template->definition.mechanics
              .expired_trigger
        : projectile_template->definition.mechanics
              .projectile_impact_trigger;
    compiled.struct_size = sizeof(KernelActionTriggerDefinition);
    compiled.action_count = static_cast<std::uint32_t>(graph->actions.size());
    for (std::size_t index = 0; index < graph->actions.size(); ++index) {
        const ActionGraphActionConfig& action = graph->actions[index];
        KernelActionDefinition& compiled_action = compiled.actions[index];
        compiled_action.condition_type = action.condition_type;
        compiled_action.possibility_percent =
            compile_possibility(binding, *graph, action);
        if (action.action_type == "open_ui") {
            throw std::runtime_error(
                "open_ui is only supported in on_activated: " +
                projectile_template->name);
        }
        if (action.action_type == "refill_weapon_reserve") {
            throw std::runtime_error(
                "refill_weapon_reserve is only supported in on_item_used: " +
                projectile_template->name);
        }
        // A bolt that puts a status on what it strikes, as a thrown prop's
        // on_collision can: the water bubble staff.
        if (action.action_type == "apply_status") {
            if (status_effect_templates == nullptr) {
                throw std::runtime_error(
                    "projectile apply_status needs the catalog's status effects: " +
                    projectile_template->name);
            }
            const std::string status = trigger_parameter_value(
                binding, graph_parameter(action.status_parameter));
            const auto found = std::find_if(
                status_effect_templates->begin(), status_effect_templates->end(),
                [&](const StatusEffectTemplateConfig& candidate) {
                    return candidate.name == status ||
                        std::to_string(candidate.status_effect_id) == status;
                });
            if (found == status_effect_templates->end()) {
                throw std::runtime_error("unknown status effect: " + status);
            }
            compiled_action.action_type = KernelEntityTriggerActionType_ApplyStatus;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compiled_action.status_effect_id = found->status_effect_id;
            compiled_action.status_strength =
                compile_status_strength(binding, *graph, action);
            if (!action.direction_parameter.empty()) {
                compile_status_direction(
                    binding, graph_parameter(action.direction_parameter),
                    &compiled_action);
            }
            continue;
        }
        // An actor strike's cast striking what it locked (ABI 110, I2).
        if (action.action_type == "lock_strike") {
            if (colliders == nullptr) {
                throw std::runtime_error(
                    "lock_strike needs the collider catalog: " + projectile_template->name);
            }
            compile_lock_strike(
                binding, *graph, action, *colliders, *projectile_templates,
                &compiled_action);
            continue;
        }
        if (action.action_type == "teleport") {
            compiled_action.action_type = KernelEntityTriggerActionType_Teleport;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compiled_action.pull_distance = action.pull_distance_parameter.empty()
                ? action.pull_distance
                : bound_float(binding, *graph, action.pull_distance_parameter);
            if (!teleport_is_authorable(compiled_action.pull_distance)) {
                throw std::runtime_error(
                    "teleport distance must be in (0, " +
                    std::to_string(KERNEL_MAX_TELEPORT_DISTANCE) + "]: " + graph->id);
            }
            const std::string heading = trigger_parameter_value(
                binding, graph_parameter(action.direction_parameter));
            if (heading == "event.direction") {
                compiled_action.direction_source = KernelEventVec3Source_Direction;
            } else if (heading == "event.subject_direction") {
                compiled_action.direction_source =
                    KernelEventVec3Source_SubjectDirection;
            } else {
                throw std::runtime_error(
                    "teleport direction must be event.direction or "
                    "event.subject_direction: " + graph->id);
            }
            // The same refusal apply_impulse makes, for the same reason.
            if (compiled_action.direction_source ==
                    KernelEventVec3Source_SubjectDirection &&
                projectile_template->definition.mechanics.speed <= 0.0f) {
                throw std::runtime_error(
                    "event.subject_direction needs a projectile that travels: " +
                    projectile_template->name);
            }
            continue;
        }
        if (action.action_type == "apply_pull") {
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compile_pull_action(
                binding,
                *graph,
                graph_parameter(
                    action.pull_mode == KERNEL_PULL_MODE_TO_POINT
                        ? action.anchor_parameter
                        : action.direction_parameter),
                action,
                &compiled_action);
            // The same refusal apply_impulse makes, for the same reason.
            if (compiled_action.direction_source ==
                    KernelEventVec3Source_SubjectDirection &&
                projectile_template->definition.mechanics.speed <= 0.0f) {
                throw std::runtime_error(
                    "event.subject_direction needs a projectile that travels: " +
                    projectile_template->name);
            }
            continue;
        }
        if (action.action_type == "apply_damage" ||
            action.action_type == "apply_health_change" ||
            action.action_type == "apply_impulse") {
            const std::string target = trigger_parameter_value(
                binding, graph_parameter(action.target_parameter));
            compiled_action.target_source = entity_ref_source(target);
            if (action.action_type == "apply_impulse") {
                compile_impulse_strength(
                    binding,
                    graph_parameter(action.strength_parameter),
                    &compiled_action,
                    "apply_impulse projectile trigger requires positive strength");
                const ActionGraphParameterConfig& direction_parameter =
                    graph_parameter(action.direction_parameter);
                const auto direction_binding = std::find_if(
                    binding.parameters.begin(),
                    binding.parameters.end(),
                    [&](const auto& value) {
                        return value.first == direction_parameter.name;
                    });
                compiled_action.action_type =
                    KernelEntityTriggerActionType_ApplyImpulse;
                if (direction_binding == binding.parameters.end() &&
                    direction_parameter.default_vec3.has_value()) {
                    compiled_action.direction_source =
                        KernelEventVec3Source_Literal;
                    compiled_action.impulse_direction =
                        *direction_parameter.default_vec3;
                } else {
                    const std::string direction = trigger_parameter_value(
                        binding, direction_parameter);
                    if (direction != "event.direction" &&
                        direction != "event.subject_direction") {
                        throw std::runtime_error(
                            "apply_impulse projectile trigger direction must be event.direction, event.subject_direction, or a direction vec3 default");
                    }
                    // Something that never moves -- a resting area effect or a
                    // marker -- has no heading to report, and
                    // the runtime would hand the graph a zero vector that fails
                    // the whole batch. Refusing it here is the reason the
                    // runtime never has to deal with that.
                    if (direction == "event.subject_direction" &&
                        projectile_template->definition.mechanics.speed <= 0.0f) {
                        throw std::runtime_error(
                            "event.subject_direction needs a projectile that travels: " +
                            projectile_template->name);
                    }
                    compiled_action.direction_source =
                        direction == "event.subject_direction"
                            ? KernelEventVec3Source_SubjectDirection
                            : KernelEventVec3Source_Direction;
                }
                compiled_action.impulse_lockout_ticks =
                    compile_impulse_lockout(binding, *graph, action);
                compiled_action.impulse_flags = compile_impulse_flags(binding, *graph, action);
            } else {
                const std::string amount = trigger_parameter_value(
                    binding, graph_parameter(action.amount_parameter));
                std::size_t parsed = 0;
                const long parsed_amount = std::stol(amount, &parsed);
                if (parsed != amount.size() || parsed_amount <= 0 ||
                    parsed_amount > std::numeric_limits<std::uint16_t>::max()) {
                    throw std::runtime_error(
                        "projectile damage action amount must be a positive uint16");
                }
                compiled_action.action_type = action.action_type == "apply_damage"
                    ? KernelEntityTriggerActionType_ApplyDamage
                    : KernelEntityTriggerActionType_ApplyHealthChange;
                if (compiled_action.action_type ==
                    KernelEntityTriggerActionType_ApplyDamage) {
                    compiled_action.damage_amount =
                        static_cast<std::uint16_t>(parsed_amount);
                    compile_damage_stagger(action, &compiled_action);
                } else {
                    compiled_action.health_change_amount =
                        static_cast<std::int32_t>(parsed_amount);
                }
            }
            continue;
        }
        // A marker's delay ending in something that stays: the king's ice
        // cone. Only an expiry, which happens once; the shooter owns it, since
        // the projectile is gone by the time the spawn commits.
        if (action.action_type == "spawn_entity") {
            const std::string owner = trigger_parameter_value(
                binding, graph_parameter(action.owner_parameter));
            const std::string position = trigger_parameter_value(
                binding, graph_parameter(action.position_parameter));
            const bool directed = !action.direction_parameter.empty();
            if (!expired || owner != "event.instigator" ||
                position != "event.position" ||
                (directed && trigger_parameter_value(
                                 binding, graph_parameter(action.direction_parameter)) !=
                                 "event.direction") ||
                !action.item_template_ref.empty() ||
                !action.spawn_placement_parameter.empty() ||
                action.spawn_placement != KERNEL_SPAWN_PLACEMENT_EXACT) {
                throw std::runtime_error(
                    "a projectile's spawn_entity is for on_expired, at "
                    "event.position, owned by event.instigator, facing "
                    "event.direction if anything, with no item or placement: " +
                    projectile_template->name);
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_SpawnEntity;
            compiled_action.position_source = KernelEventVec3Source_Position;
            compiled_action.direction_source = directed
                ? KernelEventVec3Source_Direction
                : KernelEventVec3Source_Position;
            compiled_action.owner_source = KernelEntityRefSource_EventInstigator;
            compiled_action.spawn_lifetime_ticks =
                action.spawn_lifetime_ticks_parameter.empty()
                ? action.spawn_lifetime_ticks
                : bound_uint32(binding, *graph, action.spawn_lifetime_ticks_parameter);
            projectile_template->expired_entity_spawns.emplace_back(
                index,
                trigger_parameter_value(
                    binding, graph_parameter(action.entity_template_parameter)));
            continue;
        }
        if (action.action_type != "spawn_projectile") {
            throw std::runtime_error(
                "projectile trigger requires spawn_projectile actions: " +
                binding.action_graph_ref);
        }
        const std::string projectile_ref = trigger_parameter_value(
            binding,
            graph_parameter(action.projectile_template_parameter));
        const std::string position = trigger_parameter_value(
            binding, graph_parameter(action.position_parameter));
        const std::string direction = trigger_parameter_value(
            binding, graph_parameter(action.direction_parameter));
        if (position != "event.position" ||
            (direction != "event.direction" &&
             direction != "event.surface_normal")) {
            throw std::runtime_error(
                "spawn_projectile trigger must bind position to event.position "
                "and direction to event.direction or event.surface_normal");
        }
        // A face is only ever struck by a standard projectile: an area
        // effect's impacts are all actors, which report no normal, so every
        // spawn it asked for would be dropped.
        if (direction == "event.surface_normal" &&
            projectile_template->definition.mechanics.projectile_type !=
                KernelProjectileType_Standard) {
            throw std::runtime_error(
                "event.surface_normal needs a standard projectile: " +
                projectile_template->name);
        }
        ProjectileTemplateConfig* spawned_projectile =
            projectile_template_from_ref(
                YAML::Node(projectile_ref), projectile_templates);
        compiled_action.action_type =
            KernelEntityTriggerActionType_SpawnProjectile;
        compiled_action.spawn_projectile_template_id =
            spawned_projectile->definition.projectile_template_id;
        compiled_action.position_source = KernelEventVec3Source_Position;
        compiled_action.direction_source = direction == "event.surface_normal"
            ? KernelEventVec3Source_SurfaceNormal
            : KernelEventVec3Source_Direction;
        compile_spawn_repeat(binding, *graph, action, &compiled_action);
    }
    mirror_first_action(&compiled);
}

// A lock_strike, compiled for an entity's triggers or (ABI 110, I2) a
// projectile's. Its volume and its shot are checked here as the kernel will,
// so a bad one names its graph rather than failing the whole catalog there.
void compile_lock_strike(
    const TriggerBindingConfig& binding,
    const ActionGraphTemplateConfig& graph,
    const ActionGraphActionConfig& action,
    const ColliderCatalogConfig& colliders,
    const std::vector<ProjectileTemplateConfig>& projectile_templates,
    KernelActionDefinition* compiled_action) {
    const std::string position = trigger_parameter_value(
        binding, graph_parameter_named(graph, action.position_parameter));
    const std::string direction = action.direction_parameter.empty()
        ? ""
        : trigger_parameter_value(
              binding, graph_parameter_named(graph, action.direction_parameter));
    if (position != "event.position" ||
        (!action.direction_parameter.empty() &&
         direction != "event.direction")) {
        throw std::runtime_error(
            "lock_strike position/direction must bind to "
            "event.position/event.direction: " + binding.action_graph_ref);
    }
    const std::uint32_t collider_id = collider_template_id_from_ref(
        YAML::Node(trigger_parameter_value(
            binding, graph_parameter_named(graph, action.collider_parameter))),
        colliders);
    const auto volume = std::find_if(
        colliders.templates.begin(),
        colliders.templates.end(),
        [collider_id](const ColliderTemplateConfig& candidate) {
            return candidate.definition.template_id == collider_id;
        });
    const bool cone = volume != colliders.templates.end() &&
        volume->definition.shape_type == KernelColliderShapeType_Cone;
    const bool sphere = volume != colliders.templates.end() &&
        volume->definition.shape_type == KernelColliderShapeType_Sphere;
    if ((!cone && !sphere) ||
        (volume->definition.purpose_flags & KernelColliderPurpose_Damage) ==
            0u) {
        throw std::runtime_error(
            "lock_strike collider must be a damage cone or sphere: " +
            binding.action_graph_ref);
    }
    if (cone && action.direction_parameter.empty()) {
        throw std::runtime_error(
            "lock_strike with a cone needs a direction: " +
            binding.action_graph_ref);
    }
    const std::string projectile_ref = trigger_parameter_value(
        binding, graph_parameter_named(graph, action.projectile_template_parameter));
    const auto shot = std::find_if(
        projectile_templates.begin(),
        projectile_templates.end(),
        [&](const ProjectileTemplateConfig& candidate) {
            return candidate.name == projectile_ref ||
                std::to_string(
                    candidate.definition.projectile_template_id) ==
                    projectile_ref;
        });
    if (shot == projectile_templates.end()) {
        throw std::runtime_error(
            "unknown projectile template: " + projectile_ref);
    }
    const std::string mode = action.lock_mode_parameter.empty()
        ? action.lock_mode
        : trigger_parameter_value(
              binding, graph_parameter_named(graph, action.lock_mode_parameter));
    if (mode != "instant" && mode != "missile") {
        throw std::runtime_error(
            "lock_strike mode must be instant or missile, got " + mode +
            ": " + binding.action_graph_ref);
    }
    const KernelProjectileMechanicsDefinition& mechanics =
        shot->definition.mechanics;
    if (mechanics.max_hit_count > KERNEL_MAX_LOCK_ARCS ||
        (mode == "missile" &&
         (mechanics.lifetime_ticks < 1u ||
          mechanics.lifetime_ticks > UINT8_MAX))) {
        throw std::runtime_error(
            "lock_strike shot " + projectile_ref +
            " must lock at most 16 (max_hit_count), and a missile's "
            "lifetime_ticks must be 1..255: " + binding.action_graph_ref);
    }
    const float lift = action.lock_origin_lift_parameter.empty()
        ? action.lock_origin_lift
        : bound_float(binding, graph, action.lock_origin_lift_parameter);
    if (lift < 0.0f || lift > KERNEL_MAX_LOCK_ORIGIN_LIFT) {
        throw std::runtime_error(
            "lock_strike origin_lift must be 0 to 5 m: " +
            binding.action_graph_ref);
    }
    compiled_action->action_type = KernelEntityTriggerActionType_LockStrike;
    compiled_action->lock_collider_template_id = collider_id;
    compiled_action->spawn_projectile_template_id =
        shot->definition.projectile_template_id;
    compiled_action->lock_mode = mode == "missile"
        ? KernelLockStrikeMode_Missile
        : KernelLockStrikeMode_Instant;
    compiled_action->lock_origin_lift = lift;
    const std::uint32_t repeat_count =
        action.lock_repeat_count_parameter.empty()
        ? action.lock_repeat_count
        : bound_uint32(binding, graph, action.lock_repeat_count_parameter);
    const std::uint32_t repeat_interval =
        action.lock_repeat_interval_ticks_parameter.empty()
        ? action.lock_repeat_interval_ticks
        : bound_uint32(
              binding, graph, action.lock_repeat_interval_ticks_parameter);
    // Mirrors the kernel's lock_strike_repeat_is_authorable.
    // A count range is checked below, as the longest run it can pick.
    const bool repeat_ok = action.lock_repeat_count_max != 0u ||
        (repeat_count <= 1u
             ? repeat_interval == 0u
             : repeat_count <= KERNEL_MAX_LOCK_STRIKE_REPEAT &&
                   repeat_interval >= 1u &&
                   repeat_interval * (repeat_count - 1u) <=
                       KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS);
    if (!repeat_ok) {
        throw std::runtime_error(
            "lock_strike repeat must be once (count 0 or 1, interval 0) "
            "or count 2.." + std::to_string(KERNEL_MAX_LOCK_STRIKE_REPEAT) +
            " at least 1 tick apart, all within " +
            std::to_string(KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS) +
            " ticks: " + binding.action_graph_ref);
    }
    compiled_action->lock_repeat_count =
        static_cast<std::uint16_t>(repeat_count);
    compiled_action->lock_repeat_interval_ticks = repeat_interval;
    compiled_action->position_source = KernelEventVec3Source_Position;
    compiled_action->direction_source = action.direction_parameter.empty()
        ? KernelEventVec3Source_Position
        : KernelEventVec3Source_Direction;
    // ABI 110 (I2): a count range in place of the fixed count, and a strike
    // at the event's target alone.
    if (action.lock_repeat_count_max != 0u) {
        const std::uint32_t interval = compiled_action->lock_repeat_interval_ticks;
        if (action.lock_repeat_count_max > 1u &&
            (interval < 1u ||
             interval * (action.lock_repeat_count_max - 1u) >
                 KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS)) {
            throw std::runtime_error(
                "lock_strike repeat count range needs interval_ticks of at least 1, "
                "the longest run within " +
                std::to_string(KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS) +
                " ticks: " + binding.action_graph_ref);
        }
        compiled_action->lock_repeat_count = 0u;
        compiled_action->repeat_count_min = action.lock_repeat_count_min;
        compiled_action->repeat_count_max = action.lock_repeat_count_max;
    }
    if (!action.lock_target_parameter.empty()) {
        if (trigger_parameter_value(
                binding, graph_parameter_named(graph, action.lock_target_parameter)) !=
            "event.target") {
            throw std::runtime_error(
                "lock_strike target must bind to event.target: " +
                binding.action_graph_ref);
        }
        compiled_action->target_source = KernelEntityRefSource_EventTarget;
    }
}

KernelActionTriggerDefinition compile_action_trigger_binding(
    const TriggerBindingConfig& binding,
    std::string_view trigger_name,
    const std::string& owner,
    const std::vector<ActionGraphTemplateConfig>& action_graph_templates,
    const std::vector<EntityTemplateConfig>& entity_templates,
    const std::vector<ProjectileTemplateConfig>* projectile_templates = nullptr,
    const std::vector<ItemTemplateConfig>* item_templates = nullptr,
    const std::vector<StatusEffectTemplateConfig>* status_effect_templates = nullptr,
    const ColliderCatalogConfig* colliders = nullptr) {
    KernelActionTriggerDefinition compiled{};
    if (binding.action_graph_ref.empty()) {
        return compiled;
    }
    const ActionGraphTemplateConfig* graph = action_graph_template_from_ref(
        binding.action_graph_ref,
        action_graph_templates,
        owner + " " + std::string(trigger_name));
    validate_trigger_parameters(binding, trigger_name, *graph);
    const auto graph_parameter = [&](const std::string& name)
        -> const ActionGraphParameterConfig& {
        const auto found = std::find_if(
            graph->parameters.begin(),
            graph->parameters.end(),
            [&](const ActionGraphParameterConfig& parameter) {
                return parameter.name == name;
            });
        if (found == graph->parameters.end()) {
            throw std::runtime_error(
                "action references undeclared graph parameter: " + name);
        }
        return *found;
    };
    const auto entity_ref_source = [](const std::string& expression)
        -> std::uint8_t {
        if (expression == "self") {
            return KernelEntityRefSource_Self;
        }
        if (expression == "event.subject") {
            return KernelEntityRefSource_EventSubject;
        }
        if (expression == "event.target") {
            return KernelEntityRefSource_EventTarget;
        }
        if (expression == "event.instigator") {
            return KernelEntityRefSource_EventInstigator;
        }
        throw std::runtime_error(
            "action parameter must be an entity reference expression");
    };
    const auto status_ref = [&](const std::string& expression) {
        if (status_effect_templates == nullptr) {
            throw std::runtime_error(
                std::string(trigger_name) + " cannot reference status effects in this context");
        }
        const auto found = std::find_if(
            status_effect_templates->begin(), status_effect_templates->end(),
            [&](const StatusEffectTemplateConfig& status) {
                return status.name == expression ||
                    std::to_string(status.status_effect_id) == expression;
            });
        if (found == status_effect_templates->end()) {
            throw std::runtime_error("unknown status effect: " + expression);
        }
        return found->status_effect_id;
    };
    compiled.struct_size = sizeof(KernelActionTriggerDefinition);
    compiled.action_count = static_cast<std::uint32_t>(graph->actions.size());
    for (std::size_t index = 0; index < graph->actions.size(); ++index) {
        const ActionGraphActionConfig& action = graph->actions[index];
        KernelActionDefinition& compiled_action = compiled.actions[index];
        compiled_action.condition_type = action.condition_type;
        compiled_action.possibility_percent =
            compile_possibility(binding, *graph, action);
        if (action.action_type == "spawn_projectile") {
            if (projectile_templates == nullptr) {
                throw std::runtime_error(
                    std::string(trigger_name) +
                    " cannot spawn projectiles in this context");
            }
            const std::string projectile_ref = trigger_parameter_value(
                binding,
                graph_parameter(action.projectile_template_parameter));
            const std::string position = trigger_parameter_value(
                binding,
                graph_parameter(action.position_parameter));
            const std::string direction = trigger_parameter_value(
                binding,
                graph_parameter(action.direction_parameter));
            if (position != "event.position" ||
                direction != "event.direction") {
                throw std::runtime_error(
                    "spawn_projectile requires event position and direction");
            }
            const auto found = std::find_if(
                projectile_templates->begin(),
                projectile_templates->end(),
                [&](const ProjectileTemplateConfig& candidate) {
                    return candidate.name == projectile_ref ||
                        std::to_string(
                            candidate.definition.projectile_template_id) ==
                            projectile_ref;
                });
            if (found == projectile_templates->end()) {
                throw std::runtime_error(
                    "unknown projectile template: " + projectile_ref);
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_SpawnProjectile;
            compiled_action.spawn_projectile_template_id =
                found->definition.projectile_template_id;
            compiled_action.position_source = KernelEventVec3Source_Position;
            compiled_action.direction_source = KernelEventVec3Source_Direction;
            compile_spawn_repeat(binding, *graph, action, &compiled_action);
            continue;
        }
        if (action.action_type == "spawn_entity") {
            const std::string entity_template = trigger_parameter_value(
                binding, graph_parameter(action.entity_template_parameter));
            const std::string position = trigger_parameter_value(
                binding, graph_parameter(action.position_parameter));
            const std::string direction =
                action.direction_parameter.empty()
                ? ""
                : trigger_parameter_value(
                      binding, graph_parameter(action.direction_parameter));
            const std::string owner = trigger_parameter_value(
                binding, graph_parameter(action.owner_parameter));
            if (position != "event.position" ||
                (!action.direction_parameter.empty() &&
                 direction != "event.direction")) {
                throw std::runtime_error(
                    "spawn_entity position/direction must bind to event.position/event.direction");
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_SpawnEntity;
            compiled_action.spawn_entity_template_id =
                entity_template_ref_from_yaml(
                    YAML::Node(entity_template), entity_templates);
            compiled_action.position_source = KernelEventVec3Source_Position;
            if (!action.direction_parameter.empty()) {
                compiled_action.direction_source =
                    KernelEventVec3Source_Direction;
            }
            compiled_action.owner_source = entity_ref_source(owner);
            compiled_action.spawn_lifetime_ticks =
                action.spawn_lifetime_ticks_parameter.empty()
                ? action.spawn_lifetime_ticks
                : bound_uint32(binding, *graph, action.spawn_lifetime_ticks_parameter);
            compiled_action.spawn_placement = action.spawn_placement;
            if (!action.spawn_placement_parameter.empty()) {
                const std::string placement = trigger_parameter_value(
                    binding, graph_parameter(action.spawn_placement_parameter));
                if (placement == "exact") {
                    compiled_action.spawn_placement = KERNEL_SPAWN_PLACEMENT_EXACT;
                } else if (placement == "clear") {
                    compiled_action.spawn_placement = KERNEL_SPAWN_PLACEMENT_CLEAR;
                } else {
                    throw std::runtime_error(
                        "spawn_entity placement must be exact or clear, got " +
                        placement + ": " + graph->id);
                }
            }
            if (!action.item_template_ref.empty()) {
                if (item_templates == nullptr) {
                    throw std::runtime_error(
                        std::string(trigger_name) +
                        " cannot spawn item-backed entities in this context");
                }
                const auto item = std::find_if(
                    item_templates->begin(),
                    item_templates->end(),
                    [&](const ItemTemplateConfig& candidate) {
                        return candidate.name == action.item_template_ref ||
                            std::to_string(
                                candidate.definition.item_template_id) ==
                                action.item_template_ref;
                    });
                if (item == item_templates->end()) {
                    throw std::runtime_error(
                        "unknown item template: " + action.item_template_ref);
                }
                if (item->definition.entity_template_id !=
                        compiled_action.spawn_entity_template_id ||
                    action.quantity > item->definition.max_stack ||
                    (item->definition.item_mode == KernelItemMode_Stateful &&
                     action.quantity != 1u)) {
                    throw std::runtime_error(
                        "spawn_entity item template/quantity does not match entity template policy");
                }
                compiled_action.spawn_item_template_id =
                    item->definition.item_template_id;
                compiled_action.spawn_item_quantity = action.quantity;
            }
            continue;
        }
        if (action.action_type == "apply_impulse") {
            const std::string target = trigger_parameter_value(
                binding, graph_parameter(action.target_parameter));
            compile_impulse_strength(
                binding,
                graph_parameter(action.strength_parameter),
                &compiled_action,
                "apply_impulse strength must be a positive finite float");
            const ActionGraphParameterConfig& direction_parameter =
                graph_parameter(action.direction_parameter);
            const auto direction_binding = std::find_if(
                binding.parameters.begin(),
                binding.parameters.end(),
                [&](const auto& value) {
                    return value.first == direction_parameter.name;
                });
            compiled_action.action_type =
                KernelEntityTriggerActionType_ApplyImpulse;
            compiled_action.target_source = entity_ref_source(target);
            if (direction_binding == binding.parameters.end() &&
                direction_parameter.default_vec3.has_value()) {
                compiled_action.direction_source =
                    KernelEventVec3Source_Literal;
                compiled_action.impulse_direction =
                    *direction_parameter.default_vec3;
            } else {
                const std::string direction = trigger_parameter_value(
                    binding, direction_parameter);
                if (direction != "event.direction") {
                    throw std::runtime_error(
                        "apply_impulse direction must be event.direction or a direction vec3 default");
                }
                compiled_action.direction_source =
                    KernelEventVec3Source_Direction;
            }
            compiled_action.impulse_lockout_ticks =
                compile_impulse_lockout(binding, *graph, action);
            compiled_action.impulse_flags = compile_impulse_flags(binding, *graph, action);
            continue;
        }
        if (action.action_type == "refill_weapon_reserve") {
            // Mirrors the kernel: only an item's use has a user to refill.
            if (trigger_name != "on_item_used") {
                throw std::runtime_error(
                    "refill_weapon_reserve is only supported in on_item_used: " +
                    binding.action_graph_ref);
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_RefillWeaponReserve;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compile_reserve_refill(binding, *graph, action, &compiled_action);
            continue;
        }
        if (action.action_type == "lock_strike") {
            // Mirrors the kernel: an entity's or a projectile's triggers.
            if (colliders == nullptr || projectile_templates == nullptr) {
                throw std::runtime_error(
                    "lock_strike is only supported in an entity's or a projectile's "
                    "triggers: " + binding.action_graph_ref);
            }
            compile_lock_strike(
                binding, *graph, action, *colliders, *projectile_templates,
                &compiled_action);
            continue;
        }
        if (action.action_type == "portal") {
            // Mirrors the kernel: only a portal's volume knows who walked in.
            if (trigger_name != "on_enter" && trigger_name != "on_overlap") {
                throw std::runtime_error(
                    "portal is only supported in on_enter and on_overlap: " +
                    binding.action_graph_ref);
            }
            compiled_action.action_type = KernelEntityTriggerActionType_Portal;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            continue;
        }
        if (action.action_type == "open_ui") {
            // Mirrors the kernel: only an activation has someone asking.
            if (trigger_name != "on_activated") {
                throw std::runtime_error(
                    "open_ui is only supported in on_activated: " +
                    binding.action_graph_ref);
            }
            compiled_action.action_type = KernelEntityTriggerActionType_OpenUi;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compiled_action.ui_id = action.ui_id_parameter.empty()
                ? action.ui_id
                : bound_uint32(binding, *graph, action.ui_id_parameter);
            if (compiled_action.ui_id == 0u) {
                throw std::runtime_error(
                    "open_ui ui_id must be non-zero: " + graph->id);
            }
            continue;
        }
        if (action.action_type == "apply_pull") {
            if (trigger_name == "on_apply" || trigger_name == "on_tick" ||
                trigger_name == "on_expire") {
                throw std::runtime_error(
                    "apply_pull is not supported in a status lifecycle "
                    "trigger: " + binding.action_graph_ref);
            }
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compile_pull_action(
                binding,
                *graph,
                graph_parameter(
                    action.pull_mode == KERNEL_PULL_MODE_TO_POINT
                        ? action.anchor_parameter
                        : action.direction_parameter),
                action,
                &compiled_action);
            continue;
        }
        if (action.action_type == "apply_status" ||
            action.action_type == "remove_status") {
            const std::string target = trigger_parameter_value(
                binding, graph_parameter(action.target_parameter));
            const std::string status = trigger_parameter_value(
                binding, graph_parameter(action.status_parameter));
            compiled_action.action_type = action.action_type == "apply_status"
                ? KernelEntityTriggerActionType_ApplyStatus
                : KernelEntityTriggerActionType_RemoveStatus;
            compiled_action.target_source = entity_ref_source(target);
            compiled_action.status_effect_id = status_ref(status);
            if (action.action_type == "apply_status") {
                compiled_action.status_strength =
                    compile_status_strength(binding, *graph, action);
            }
            if (!action.direction_parameter.empty()) {
                compile_status_direction(
                    binding, graph_parameter(action.direction_parameter),
                    &compiled_action);
            }
            continue;
        }
        if (action.action_type == "apply_suspend_movement") {
            if (trigger_name != "on_apply") {
                throw std::runtime_error(
                    "apply_suspend_movement is only valid in status on_apply");
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_ApplySuspendMovement;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compiled_action.suspend_rise_speed = action.suspend_rise_speed;
            compiled_action.suspend_drift_speed = action.suspend_drift_speed;
            continue;
        }
        if (action.action_type == "apply_hover_movement") {
            if (trigger_name != "on_apply") {
                throw std::runtime_error(
                    "apply_hover_movement is only valid in status on_apply");
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_ApplyHoverMovement;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compiled_action.hover_height_meters = action.hover_height_meters;
            compiled_action.hover_vertical_speed = action.hover_vertical_speed;
            continue;
        }
        if (action.action_type == "apply_slip") {
            if (trigger_name != "on_apply") {
                throw std::runtime_error("apply_slip is only valid in status on_apply");
            }
            compiled_action.action_type = KernelEntityTriggerActionType_ApplySlip;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compiled_action.slip_run_distance_meters = action.slip_run_distance_meters;
            compiled_action.slip_slide_distance_meters = action.slip_slide_distance_meters;
            compiled_action.slip_grace_ticks = action.slip_grace_ticks;
            compiled_action.slip_recover_ticks = action.slip_recover_ticks;
            compiled_action.slip_fall_ticks = action.slip_fall_ticks;
            compiled_action.slip_slide_ticks = action.slip_slide_ticks;
            compiled_action.slip_immune_ticks = action.slip_immune_ticks;
            continue;
        }
        if (action.action_type == "apply_damage_taken") {
            if (trigger_name != "on_apply") {
                throw std::runtime_error(
                    "apply_damage_taken is only valid in status on_apply");
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_ApplyDamageTaken;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            compiled_action.modifier_value = action.damage_taken_multiplier;
            compiled_action.reserve_refill_percent = action.health_floor_percent;
            continue;
        }
        if (action.action_type == "apply_block_actions" ||
            action.action_type == "apply_block_movement" ||
            action.action_type == "apply_untargetable") {
            if (trigger_name != "on_apply") {
                throw std::runtime_error(
                    action.action_type + " is only valid in status on_apply");
            }
            compiled_action.action_type =
                action.action_type == "apply_block_actions"
                ? KernelEntityTriggerActionType_ApplyBlockActions
                : action.action_type == "apply_block_movement"
                ? KernelEntityTriggerActionType_ApplyBlockMovement
                : KernelEntityTriggerActionType_ApplyUntargetable;
            compiled_action.target_source = entity_ref_source(
                trigger_parameter_value(
                    binding, graph_parameter(action.target_parameter)));
            continue;
        }
        if (action.action_type == "apply_speed_modifier") {
            if (trigger_name != "on_apply") {
                throw std::runtime_error(
                    "apply_speed_modifier is only valid in status on_apply");
            }
            const std::string target = trigger_parameter_value(
                binding, graph_parameter(action.target_parameter));
            const std::string operation = trigger_parameter_value(
                binding, graph_parameter(action.operation_parameter));
            const std::string value = trigger_parameter_value(
                binding, graph_parameter(action.value_parameter));
            std::size_t operation_parsed = 0;
            const float modifier_value = std::stof(value, &operation_parsed);
            if (operation_parsed != value.size() ||
                !std::isfinite(modifier_value)) {
                throw std::runtime_error(
                    "apply_speed_modifier value must be a finite float");
            }
            if (operation == "additive") {
                compiled_action.modifier_operation =
                    KernelStatModifierOperation_Additive;
            } else if (operation == "multiplier") {
                compiled_action.modifier_operation =
                    KernelStatModifierOperation_Multiplier;
            } else {
                throw std::runtime_error(
                    "apply_speed_modifier operation must be additive or multiplier");
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_ApplySpeedModifier;
            compiled_action.target_source = entity_ref_source(target);
            compiled_action.modifier_value = modifier_value;
            continue;
        }
        if (action.action_type != "apply_damage" &&
            action.action_type != "apply_health_change") {
            throw std::runtime_error(
                std::string(trigger_name) +
                " requires apply_damage, apply_health_change, or spawn_entity actions: " +
                binding.action_graph_ref);
        }
        const std::string target = trigger_parameter_value(
            binding, graph_parameter(action.target_parameter));
        const std::string amount = trigger_parameter_value(
            binding, graph_parameter(action.amount_parameter));
        std::size_t parsed = 0;
        const long parsed_amount = std::stol(amount, &parsed);
        if (action.action_type == "apply_damage") {
            if (parsed != amount.size() || parsed_amount <= 0 ||
                parsed_amount > std::numeric_limits<std::uint16_t>::max()) {
                throw std::runtime_error(
                    "apply_damage amount must be a positive uint16");
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_ApplyDamage;
            compiled_action.damage_amount =
                static_cast<std::uint16_t>(parsed_amount);
            compile_damage_stagger(action, &compiled_action);
        } else {
            if (parsed != amount.size() || parsed_amount == 0 ||
                parsed_amount <
                    -static_cast<long>(
                        std::numeric_limits<std::uint16_t>::max()) ||
                parsed_amount >
                    static_cast<long>(
                        std::numeric_limits<std::uint16_t>::max())) {
                throw std::runtime_error(
                    "apply_health_change amount must be within signed uint16 range");
            }
            compiled_action.action_type =
                KernelEntityTriggerActionType_ApplyHealthChange;
            compiled_action.health_change_amount =
                static_cast<std::int32_t>(parsed_amount);
        }
        compiled_action.target_source = entity_ref_source(target);
    }
    mirror_first_action(&compiled);
    return compiled;
}

std::vector<ProjectileTemplateConfig> load_projectile_templates_from_source(
    const GameplayConfigSource& source,
    const std::string& directory,
    const ColliderCatalogConfig& colliders,
    const std::vector<ActionGraphTemplateConfig>& action_graph_templates,
    const std::vector<StatusEffectTemplateConfig>* status_effect_templates = nullptr) {
    std::vector<ProjectileTemplateConfig> projectile_templates;
    std::unordered_map<std::uint32_t, std::string> ids;
    std::unordered_map<std::string, std::uint32_t> names;
    const std::vector<std::string> files = source.list_yaml_files(directory);
    for (const std::string& file : files) {
        ProjectileTemplateConfig projectile_template =
            projectile_template_from_yaml(
                source.load_yaml(file),
                file,
                source.source_kind(),
                colliders);
        if (ids.contains(projectile_template.definition.projectile_template_id)) {
            throw std::runtime_error("duplicate projectile template id: " + file);
        }
        if (names.contains(projectile_template.name)) {
            throw std::runtime_error(
                "duplicate projectile template name: " + projectile_template.name);
        }
        ids.emplace(projectile_template.definition.projectile_template_id, file);
        names.emplace(
            projectile_template.name,
            projectile_template.definition.projectile_template_id);
        projectile_templates.push_back(projectile_template);
    }
    if (projectile_templates.empty()) {
        throw std::runtime_error(
            "projectile template directory is empty: " + directory);
    }
    std::sort(
        projectile_templates.begin(),
        projectile_templates.end(),
        [](const ProjectileTemplateConfig& lhs,
           const ProjectileTemplateConfig& rhs) {
            return lhs.definition.projectile_template_id <
                   rhs.definition.projectile_template_id;
    });
    for (ProjectileTemplateConfig& projectile_template : projectile_templates) {
        compile_projectile_trigger_binding(
            projectile_template.projectile_impact_trigger,
            false,
            action_graph_templates,
            &projectile_templates,
            &projectile_template,
            status_effect_templates,
            &colliders);
        compile_projectile_trigger_binding(
            projectile_template.expired_trigger,
            true,
            action_graph_templates,
            &projectile_templates,
            &projectile_template,
            status_effect_templates,
            &colliders);
    }
    for (const ProjectileTemplateConfig& projectile_template : projectile_templates) {
        std::vector<std::uint32_t> visited;
        std::function<void(const ProjectileTemplateConfig*)> visit =
            [&](const ProjectileTemplateConfig* current) {
            const std::uint32_t current_id =
                current->definition.projectile_template_id;
            if (std::find(visited.begin(), visited.end(), current_id) !=
                visited.end()) {
                throw std::runtime_error(
                    "projectile trigger graph reference cycle: " +
                    projectile_template.name);
            }
            visited.push_back(current_id);
            for (const std::uint32_t next_id : {
                     current->definition.mechanics.projectile_impact_trigger
                         .spawn_projectile_template_id,
                     current->definition.mechanics.expired_trigger
                         .spawn_projectile_template_id,
                 }) {
                if (next_id == 0u) {
                    continue;
                }
                visit(projectile_template_from_ref(
                    YAML::Node(std::to_string(next_id)),
                    &projectile_templates));
            }
            visited.pop_back();
        };
        visit(&projectile_template);
    }
    return projectile_templates;
}

ProjectileTemplateConfig* projectile_template_from_ref(
    const YAML::Node& node,
    std::vector<ProjectileTemplateConfig>* projectile_templates) {
    if (!node || !node.IsScalar()) {
        throw std::runtime_error("projectile_template reference must be a scalar");
    }
    const std::string value = node.as<std::string>();
    if (!value.empty() &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return std::isdigit(ch);
        })) {
        const std::uint32_t template_id =
            static_cast<std::uint32_t>(std::stoul(value));
        for (ProjectileTemplateConfig& projectile_template :
             *projectile_templates) {
            if (projectile_template.definition.projectile_template_id == template_id) {
                return &projectile_template;
            }
        }
        throw std::runtime_error("unknown projectile_template id: " + value);
    }
    for (ProjectileTemplateConfig& projectile_template : *projectile_templates) {
        if (projectile_template.name == value) {
            return &projectile_template;
        }
    }
    throw std::runtime_error("unknown projectile_template name: " + value);
}

void apply_weapon_template_references(
    const GameplayConfigSource& source,
    const std::string& directory,
    const ColliderCatalogConfig& colliders,
    std::vector<ProjectileTemplateConfig>* projectile_templates,
    const std::vector<ActionTemplateConfig>& action_templates,
    WeaponCatalogConfig* weapons) {
    const std::vector<std::string> files = source.list_yaml_files(directory);
    for (const std::string& file : files) {
        const YAML::Node document = source.load_yaml(file);
        const auto weapon_id =
            static_cast<std::uint8_t>(document["id"].as<int>());
        if (document["fire_action_template"]) {
            const ActionTemplateConfig* fire_action =
                action_template_from_ref(
                    document["fire_action_template"],
                    action_templates,
                    "fire_action_template");
            if (fire_action->definition.commit_interval_ticks == 0u) {
                throw DataLoadError(
                    KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_NUMERIC_RANGE,
                    "weapon fire_action_template requires "
                    "commit_interval_ticks greater than 0",
                    fire_action->source_path,
                    "commit_interval_ticks",
                    fire_action->source_kind,
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION,
                    fire_action->definition.action_template_id,
                    0,
                    fire_action->commit_interval_line,
                    fire_action->commit_interval_column);
            }
            weapons->definitions[weapon_id].fire_action_template_id =
                fire_action->definition.action_template_id;
        }
        // A weapon that names its own reload owns both the duration and the
        // shape of it: the action template carries commit_offset_ticks (how
        // long the reload takes), but also trigger_mode, flags, and the commit
        // count -- so a shell-at-a-time reload that the player can interrupt is
        // expressible here without a second authoring surface. A weapon that
        // names none falls back to the catalog's shared reload, filled in after
        // this pass.
        if (document["reload_action_template"]) {
            weapons->definitions[weapon_id].reload_action_template_id =
                action_template_from_ref(
                    document["reload_action_template"],
                    action_templates,
                    "reload_action_template")
                    ->definition.action_template_id;
        }
        const std::string type = document["weapon_type"].as<std::string>();
        if (type == "hitscan" || type == "shotgun") {
            if (!document["segment_collider"]) {
                throw std::runtime_error(
                    "instant weapon requires segment_collider: " + file);
            }
            const std::uint32_t template_id =
                collider_template_id_from_ref(document["segment_collider"], colliders);
            weapons->definitions[weapon_id].segment_collider_template_id = template_id;
            weapons->collider_template_ids[weapon_id] = template_id;
            // An instant weapon spawns nothing, but its shot is still described
            // by a projectile template: that is where its damage and its target
            // mask are authored, exactly as they are for a weapon that does
            // spawn something. One place to look for either number, whatever
            // the fire mode.
            //
            // fire_mode stays Hitscan/Shotgun and collider_template_ids keeps
            // the segment above -- only the two authored values are taken.
            ProjectileTemplateConfig* shot_template =
                projectile_template_from_ref(
                    document["projectile_template"],
                    projectile_templates);
            KernelWeaponMechanicsDefinition& instant_weapon =
                weapons->definitions[weapon_id];
            instant_weapon.projectile_template_id =
                shot_template->definition.projectile_template_id;
            instant_weapon.damage = shot_template->definition.mechanics.damage;
            instant_weapon.collision_mask =
                shot_template->definition.mechanics.collision_mask;
            continue;
        }

        if (type == "melee") {
            if (!document["melee_collider"]) {
                throw std::runtime_error(
                    "melee weapon requires melee_collider: " + file);
            }
            // The cone. Both the reach and the angle live on it, which is why
            // a melee weapon authors no max_range: one shape, one place.
            const std::uint32_t template_id =
                collider_template_id_from_ref(document["melee_collider"], colliders);
            weapons->definitions[weapon_id].melee_collider_template_id = template_id;
            weapons->collider_template_ids[weapon_id] = template_id;
            // A melee weapon spawns nothing, exactly as an instant one does
            // not, and its swing is still described by a projectile template
            // for the same reason: damage and target mask are authored in one
            // place whatever the fire mode. max_hit_count and the falloff are
            // read from that template at swing time as well.
            ProjectileTemplateConfig* shot_template =
                projectile_template_from_ref(
                    document["projectile_template"],
                    projectile_templates);
            KernelWeaponMechanicsDefinition& melee =
                weapons->definitions[weapon_id];
            melee.projectile_template_id =
                shot_template->definition.projectile_template_id;
            melee.damage = shot_template->definition.mechanics.damage;
            melee.collision_mask =
                shot_template->definition.mechanics.collision_mask;
            continue;
        }

        if (type == "lock_instant" || type == "lock_missile") {
            // The cone, exactly as a melee weapon's: reach and angle on one
            // collider template, so no max_range.
            const std::uint32_t template_id =
                collider_template_id_from_ref(document["lock_collider"], colliders);
            weapons->definitions[weapon_id].melee_collider_template_id = template_id;
            weapons->collider_template_ids[weapon_id] = template_id;
            ProjectileTemplateConfig* shot_template =
                projectile_template_from_ref(
                    document["projectile_template"],
                    projectile_templates);
            KernelWeaponMechanicsDefinition& lock =
                weapons->definitions[weapon_id];
            lock.projectile_template_id =
                shot_template->definition.projectile_template_id;
            lock.damage = shot_template->definition.mechanics.damage;
            lock.collision_mask =
                shot_template->definition.mechanics.collision_mask;
            // A client draws at most this many arcs for one lock.
            if (shot_template->definition.mechanics.max_hit_count >
                KERNEL_MAX_LOCK_ARCS) {
                throw std::runtime_error(
                    type + " projectile_template max_hit_count is the lock size "
                    "and cannot exceed 16: " + file);
            }
            if (type == "lock_missile") {
                // A missile's longest flight, to the edge of the cone, is the
                // shot's lifetime; it travels as one byte on the wire.
                const std::uint32_t lifetime =
                    shot_template->definition.mechanics.lifetime_ticks;
                if (lifetime == 0u || lifetime > UINT8_MAX) {
                    throw std::runtime_error(
                        "lock_missile projectile_template lifetime_ticks is "
                        "its longest flight and must be 1 to 255: " + file);
                }
                continue;
            }
            // Every commit spends a full lock's worth, M, whether or not M
            // targets were found -- so the magazine has to hold whole locks,
            // or its last commit would be refused for want of ammunition.
            const std::uint32_t max_targets = std::max(
                1u, shot_template->definition.mechanics.max_hit_count);
            const ActionTemplateConfig* fire_action =
                action_template_from_ref(
                    document["fire_action_template"],
                    action_templates,
                    "fire_action_template");
            if (fire_action->definition.ammo_cost_per_commit != max_targets) {
                throw std::runtime_error(
                    "lock_instant fire_action_template ammo_cost_per_commit "
                    "must equal the shot template's max_hit_count: " + file);
            }
            if (lock.magazine_size % max_targets != 0u) {
                throw std::runtime_error(
                    "lock_instant magazine_size must be a multiple of the shot "
                    "template's max_hit_count: " + file);
            }
            continue;
        }

        if (type == "targeted_strike") {
            ProjectileTemplateConfig* strike_template =
                projectile_template_from_ref(
                    document["projectile_template"],
                    projectile_templates);
            const KernelProjectileMechanicsDefinition& mechanics =
                strike_template->definition.mechanics;
            // It appears at a point only the server resolves, so there is
            // nothing a client could predict; and a beam is anchored to its
            // shooter, not to a point.
            if (mechanics.projectile_type == KernelProjectileType_Beam) {
                throw std::runtime_error(
                    "targeted_strike cannot land a beam: " + file);
            }
            if (mechanics.sync_mode != KernelProjectileSyncMode_ServerSnapshotOnly) {
                throw std::runtime_error(
                    "targeted_strike projectile_template needs sync_mode "
                    "server_snapshot_only: " + file);
            }
            KernelWeaponMechanicsDefinition& weapon =
                weapons->definitions[weapon_id];
            weapon.projectile_template_id =
                strike_template->definition.projectile_template_id;
            weapon.damage = mechanics.damage;
            weapon.collision_mask = mechanics.collision_mask;
            weapons->projectile_sync_modes[weapon_id] = mechanics.sync_mode;
            weapons->collider_template_ids[weapon_id] =
                mechanics.collider_template_id;
            // An actor strike locks with its cone, as a lock-on weapon does
            // (I2). The cast is a marker, whose collision_mask must be none,
            // so the lock's side is the strike's own: the hostile side, the
            // one a player's Magic Missile locks too.
            if (weapon.fire_mode == KernelWeaponFireMode_TargetedStrikeActor) {
                const std::uint32_t cone =
                    collider_template_id_from_ref(document["lock_collider"], colliders);
                weapon.melee_collider_template_id = cone;
                weapons->collider_template_ids[weapon_id] = cone;
                weapon.collision_mask = KERNEL_COLLISION_LAYER_HOSTILE_SIDE;
            }
            continue;
        }

        if (type == "projectile" || type == "area_effect" || type == "beam") {
            ProjectileTemplateConfig* projectile_template =
                projectile_template_from_ref(
                    document["projectile_template"],
                    projectile_templates);
            KernelWeaponMechanicsDefinition& weapon =
                weapons->definitions[weapon_id];
            const KernelProjectileTemplateDefinition& definition =
                projectile_template->definition;
            // A launch rule reads its spawn point as a target, but these
            // weapons spawn at the muzzle -- the projectile would fall onto
            // its own shooter. Spawn it from an action graph instead.
            if (definition.mechanics.launch.struct_size != 0u) {
                throw std::runtime_error(
                    "a projectile with a launch rule cannot be fired from "
                    "the muzzle: " + file);
            }
            weapon.fire_mode = KernelWeaponFireMode_Projectile;
            weapon.projectile_template_id = definition.projectile_template_id;
            weapon.damage = definition.mechanics.damage;
            weapon.collision_mask = definition.mechanics.collision_mask;
            weapons->projectile_sync_modes[weapon_id] =
                definition.mechanics.sync_mode;
            weapons->collider_template_ids[weapon_id] =
                definition.mechanics.collider_template_id;
            continue;
        }

        YAML::Node collider_ref;
        if (type == "area_effect") {
            collider_ref = document["area_effect"]["collider_template"];
        } else if (type == "beam") {
            collider_ref = document["beam"]["collider_template"];
        }
        if (!collider_ref) {
            throw std::runtime_error(
                "weapon requires collider_template binding: " + file);
        }
        weapons->collider_template_ids[weapon_id] =
            collider_template_id_from_ref(collider_ref, colliders);
    }

    // A client tells which weapon a remote shooter fired by the fire action in
    // its snapshot -- held_weapon_id reaches players only -- so a lock-on
    // weapon's fire action has to name that weapon alone.
    for (std::size_t lock_id = 0; lock_id < weapons->definitions.size(); ++lock_id) {
        const KernelWeaponMechanicsDefinition& lock = weapons->definitions[lock_id];
        if (!weapons->configured[lock_id] ||
            lock.fire_mode != KernelWeaponFireMode_LockInstant) {
            continue;
        }
        for (std::size_t other = 0; other < weapons->definitions.size(); ++other) {
            if (other != lock_id && weapons->configured[other] &&
                weapons->definitions[other].fire_action_template_id ==
                    lock.fire_action_template_id) {
                throw std::runtime_error(
                    "a lock-on weapon's fire_action_template cannot be shared "
                    "with another weapon: " + weapons->names[lock_id] +
                    " and " + weapons->names[other]);
            }
        }
    }
}

WeaponCatalogConfig load_weapon_catalog_from_source(
    const GameplayConfigSource& source,
    const std::string& directory) {
    WeaponCatalogConfig weapons;
    weapons.projectile_sync_modes.fill(
        KernelProjectileSyncMode_HybridDeterministicThenSnapshot);
    std::array<bool, kWeaponIdCount> seen{};
    const std::vector<std::string> files = source.list_yaml_files(directory);
    for (const std::string& file : files) {
        const YAML::Node document = source.load_yaml(file);
        KernelWeaponMechanicsDefinition weapon =
            weapon_from_yaml(document, file, source.source_kind());
        if (seen[weapon.weapon_id]) {
            throw std::runtime_error("duplicate weapon id: " + file);
        }
        const std::string name =
            document["name"] ? document["name"].as<std::string>()
                             : std::filesystem::path(file).stem().string();
        for (std::size_t index = 0; index < weapons.names.size(); ++index) {
            if (seen[index] && weapons.names[index] == name) {
                throw DataLoadError(
                    KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_TEMPLATE_NAME,
                    "duplicate weapon name: " + name,
                    file,
                    "name",
                    source.source_kind(),
                    KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_WEAPON,
                    weapon.weapon_id);
            }
        }
        // `muzzle_height: 5.4`: how far above its holder's feet the projectile
        // starts; a metre unless it says so.
        if (document["muzzle_height"]) {
            if (weapon.fire_mode != KernelWeaponFireMode_Projectile) {
                throw std::runtime_error(
                    "muzzle_height is only supported on projectile weapons: " + file);
            }
            weapon.muzzle_height = document["muzzle_height"].as<float>();
            if (!(weapon.muzzle_height > 0.0f && weapon.muzzle_height <= 50.0f)) {
                throw std::runtime_error(
                    "muzzle_height must be above 0 and at most 50: " + file);
            }
        }
        // `move_jump: {air_acceleration: 12}`: the jump button jumps with this
        // weapon while it is carried. Whether its shot is a jump at all is
        // the kernel's to check, which resolves it.
        if (const YAML::Node jump = document["move_jump"]) {
            if (weapon.fire_mode != KernelWeaponFireMode_Projectile) {
                throw std::runtime_error(
                    "move_jump is only supported on projectile weapons: " + file);
            }
            if (!jump.IsMap() || jump.size() != 1u || !jump["air_acceleration"]) {
                throw std::runtime_error(
                    "move_jump takes exactly air_acceleration: " + file);
            }
            const int acceleration = jump["air_acceleration"].as<int>();
            if (acceleration < 0 || acceleration > UINT8_MAX) {
                throw std::runtime_error(
                    "move_jump air_acceleration must be 0 to 255: " + file);
            }
            weapon.move_jump = 1u;
            weapon.jump_air_acceleration = static_cast<std::uint8_t>(acceleration);
        }
        seen[weapon.weapon_id] = true;
        weapons.configured[weapon.weapon_id] = true;
        weapons.definitions[weapon.weapon_id] = weapon;
        weapons.projectile_sync_modes[weapon.weapon_id] =
            projectile_sync_mode_from_weapon_yaml(document);
        weapons.names[weapon.weapon_id] = name;
        if (document["category"]) {
            const int category = document["category"].as<int>();
            if (category < 0 ||
                category >= static_cast<int>(KERNEL_WEAPON_CATEGORY_COUNT)) {
                throw std::runtime_error(
                    "weapon category must be 0 to " +
                    std::to_string(KERNEL_WEAPON_CATEGORY_COUNT - 1u) + ": " + file);
            }
            weapons.has_category[weapon.weapon_id] = true;
            weapons.categories[weapon.weapon_id] =
                static_cast<std::uint8_t>(category);
        }
        if (document["harmless"]) {
            weapons.harmless[weapon.weapon_id] = document["harmless"].as<bool>();
        }
        if (document["destroy_when_empty"]) {
            weapons.destroy_when_empty[weapon.weapon_id] =
                document["destroy_when_empty"].as<bool>();
        }
    }
    return weapons;
}

GameServerGameplayConfig load_gameplay_config_from_weapon_template_source(
    const GameplayConfigSource& source,
    const std::string& directory) {
    GameServerGameplayConfig config;
    const std::string action_template_dir = source.resolve_path(
        source.parent_path(directory), YAML::Node("action_templates"));
    config.action_templates =
        load_action_templates_from_source(source, action_template_dir);
    ActionTemplateConfig reload_action;
    reload_action.name = "shared_reload";
    reload_action.definition.struct_size =
        sizeof(KernelActionTemplateDefinition);
    reload_action.definition.action_template_id = 4199u;
    reload_action.definition.trigger_mode = KernelActionTriggerMode_Press;
    reload_action.definition.flags =
        KernelActionTemplateFlag_CancelOnDeath |
        KernelActionTemplateFlag_CancelOnWeaponChange |
        KernelActionTemplateFlag_CancelBeforeFirstCommit;
    reload_action.definition.commit_offset_ticks = 30u;
    reload_action.definition.max_commit_count = 1u;
    config.action_templates.push_back(reload_action);
    config.weapons = load_weapon_catalog_from_source(source, directory);
    apply_default_non_weapon_config(&config);
    config.colliders = load_collider_catalog_from_source(
        source,
        source.default_collider_template_dir_for_weapon_dir(directory));
    const std::string action_graph_template_dir = source.resolve_path(
        source.parent_path(directory), YAML::Node("action_graph_templates"));
    config.action_graph_templates = load_action_graph_templates_from_source(
        source, action_graph_template_dir);
    // The statuses a projectile's trigger may put on what it strikes, from the
    // same sibling layout the action graphs come from.
    const std::string status_effect_template_dir = source.resolve_path(
        source.parent_path(directory), YAML::Node("status_effect_templates"));
    config.status_effect_templates = load_status_effect_templates_from_source(
        source, status_effect_template_dir);
    config.projectile_templates = load_projectile_templates_from_source(
        source,
        source.default_projectile_template_dir_for_weapon_dir(directory),
        config.colliders,
        config.action_graph_templates,
        &config.status_effect_templates);
    apply_weapon_template_references(
        source,
        directory,
        config.colliders,
        &config.projectile_templates,
        config.action_templates,
        &config.weapons);
    // Only where the weapon named none of its own. This used to overwrite every
    // weapon unconditionally, which is why a per-weapon reload had nowhere to
    // live and `reload_ticks` sat in the templates doing nothing.
    for (std::size_t id = 0; id < config.weapons.definitions.size(); ++id) {
        if (config.weapons.configured[id] &&
            config.weapons.definitions[id].reload_action_template_id == 0u) {
            config.weapons.definitions[id].reload_action_template_id =
                reload_action.definition.action_template_id;
        }
    }
    apply_default_actor_templates(&config);
    config.weapons.catalog_hash = compute_gameplay_catalog_hash(config);
    const std::vector<std::string> errors = validate_gameplay_config(config);
    if (!errors.empty()) {
        throw std::runtime_error(errors.front());
    }
    return config;
}

// `terrain:` and the stamps under `stamp_template_dir`, assets read whole.
// A stamp's `sites:`, `per_map_limits:` and `player_barriers:`
// (docs/LEVEL_AUTHORING_TOOLS_PLAN.md §3.2), in the stamp's own frame. Template
// names stay names here: entity templates load after the terrain, and
// resolve_stamp_content_templates turns them into ids.
StampContentConfig stamp_content_from_yaml(
    const YAML::Node& st,
    const terrain::StampAsset& stamp,
    const std::string& file,
    std::uint32_t kind) {
    StampContentConfig content;
    const float edge = static_cast<float>(stamp.cells_x) * 0.3f;
    // The outer 2 m meets the ground around the stamp, so its height is not
    // the stamp's own (plan §8 rule 4).
    constexpr float kRim = 2.0f;
    const auto inside = [&](const KernelVec3& at) {
        return at.x >= kRim && at.x <= edge - kRim && at.z >= kRim && at.z <= edge - kRim &&
            std::isfinite(at.y);
    };
    const auto rotation_of = [&](const YAML::Node& node, KernelQuat fallback, const std::string& what) {
        const int given = (node["rotation"] ? 1 : 0) + (node["yaw_degrees"] ? 1 : 0) + (node["rotation_degrees"] ? 1 : 0);
        if (given > 1) {
            throw std::runtime_error(what + " names more than one of rotation, yaw_degrees and rotation_degrees: " + file);
        }
        if (node["rotation"]) return rotation_from_yaml(node["rotation"], what + " (" + file + ")");
        if (node["yaw_degrees"]) return yaw_rotation(node["yaw_degrees"].as<float>());
        // Unity's Euler angles (roll, pitch, yaw), e.g. a level entrance hatch.
        if (node["rotation_degrees"]) return euler_rotation(euler_from_yaml(node["rotation_degrees"], what + " rotation_degrees (" + file + ")"));
        return fallback;
    };
    if (const YAML::Node sites = st["sites"]) {
        if (!sites.IsSequence()) throw std::runtime_error("stamp sites must be a sequence: " + file);
        content.has_sites = true;
        for (const YAML::Node& site : sites) {
            reject_unknown_keys(site, {"name", "position", "yaw_degrees", "rotation", "rotation_degrees", "grounded", "options"},
                file, kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
            StampSiteDefinition parsed;
            parsed.name = site["name"] ? site["name"].as<std::string>() : std::string{};
            const std::string what = "stamp site " + (parsed.name.empty() ? std::string("(unnamed)") : parsed.name);
            const bool has_position = static_cast<bool>(site["position"]);
            const KernelVec3 position = has_position ? vec3_from_yaml(site["position"]) : KernelVec3{};
            const KernelQuat rotation = rotation_of(site, KernelQuat{0.0f, 0.0f, 0.0f, 1.0f}, what);
            const bool grounded = site["grounded"] ? site["grounded"].as<bool>() : true;
            const YAML::Node options = site["options"];
            if (!options || !options.IsSequence() || options.size() == 0u) {
                throw std::runtime_error(what + " needs at least one option: " + file);
            }
            std::uint64_t total = 0;
            for (const YAML::Node& option : options) {
                reject_unknown_keys(option,
                    {"weight", "entity_template", "tag", "hold_radius", "position", "yaw_degrees", "rotation", "rotation_degrees", "grounded"},
                    file, kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
                StampSiteOptionConfig o;
                o.weight = option["weight"] ? option["weight"].as<std::uint32_t>() : 1u;
                if (o.weight == 0u) throw std::runtime_error(what + " option weight must be at least 1: " + file);
                total += o.weight;
                if (option["entity_template"]) o.entity_template = option["entity_template"].as<std::string>();
                if (option["tag"]) {
                    o.tag = option["tag"].as<std::string>();
                    if (o.tag.empty()) throw std::runtime_error(what + " option tag is empty: " + file);
                }
                if (option["hold_radius"]) {
                    o.hold_radius = option["hold_radius"].as<float>();
                    if (o.tag.empty() || !std::isfinite(o.hold_radius) || o.hold_radius <= 0.0f) {
                        throw std::runtime_error(what + " option hold_radius must be positive and goes with a tag: " + file);
                    }
                }
                const bool marks = !o.entity_template.empty() || !o.tag.empty();
                if (option["position"]) {
                    o.position = vec3_from_yaml(option["position"]);
                } else if (has_position) {
                    o.position = position;
                } else if (marks) {
                    throw std::runtime_error(what + " option needs a position, or the site one: " + file);
                }
                o.rotation = rotation_of(option, rotation, what);
                o.grounded = option["grounded"] ? option["grounded"].as<bool>() : grounded;
                if (marks && !inside(o.position)) {
                    throw std::runtime_error(what + " is outside the stamp or in its 2 m rim: " + file);
                }
                parsed.options.push_back(std::move(o));
            }
            if (total > 0xffffffffu) throw std::runtime_error(what + " weights are too large: " + file);
            content.sites.push_back(std::move(parsed));
        }
    }
    if (const YAML::Node limits = st["per_map_limits"]) {
        if (!limits.IsMap()) throw std::runtime_error("stamp per_map_limits must be a mapping: " + file);
        for (const auto& entry : limits) {
            reject_unknown_keys(entry.second, {"min", "max"}, file, kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
            StampPlacementLimit limit;
            limit.entity_template = entry.first.as<std::string>();
            if (entry.second["min"]) limit.min = entry.second["min"].as<std::uint32_t>();
            if (entry.second["max"]) limit.max = entry.second["max"].as<std::uint32_t>();
            if (limit.min > limit.max) {
                throw std::runtime_error("stamp per_map_limits " + limit.entity_template + " has min over max: " + file);
            }
            content.per_map_limits.push_back(std::move(limit));
        }
    }
    if (const YAML::Node barriers = st["player_barriers"]) {
        if (!barriers.IsSequence()) throw std::runtime_error("stamp player_barriers must be a sequence: " + file);
        for (const YAML::Node& barrier : barriers) {
            content.player_barriers.push_back(player_barrier_from_yaml(barrier, file, kind));
        }
    }
    if (const YAML::Node b = st["biomes"]) {
        if (!b.IsMap()) throw std::runtime_error("stamp biomes must map a biome to its features: " + file);
        content.has_biomes = true;
        for (const auto& entry : b) {
            StampContentConfig::BiomeFeatures bf;
            bf.biome = entry.first.as<std::string>();
            if (!entry.second.IsSequence()) throw std::runtime_error("stamp biomes " + bf.biome + " needs a list of features: " + file);
            for (const YAML::Node& f : entry.second) bf.feature_names.push_back(f.as<std::string>());
            content.biomes.push_back(std::move(bf));
        }
    }
    return content;
}

// Names in the stamps' contents to entity template ids; unknown names refuse
// the catalog, as anywhere else a template is named.
void resolve_stamp_content_templates(GameServerGameplayConfig* config) {
    for (StampContentConfig& content : config->terrain.stamp_contents) {
        for (StampSiteDefinition& site : content.sites) {
            for (StampSiteOptionConfig& option : site.options) {
                if (option.entity_template.empty()) continue;
                option.entity_template_id = entity_template_ref_from_yaml(
                    YAML::Node(option.entity_template), config->entity_templates);
            }
        }
        for (StampPlacementLimit& limit : content.per_map_limits) {
            limit.entity_template_id = entity_template_ref_from_yaml(
                YAML::Node(limit.entity_template), config->entity_templates);
        }
    }
}

// One biome template (`biome_templates/<id>_biome_<name>.yaml`, D7b): the
// ranges the server's roll draws from (terrain::BiomeTemplate). Units: lengths
// in metres (whole metres where the roll draws whole metres), shares and
// fractions in whole percent, angles in whole degrees.
terrain::BiomeTemplate biome_template_from_yaml(const YAML::Node& y, const std::string& file, std::uint32_t kind) {
    namespace terrain = network_example::game_server::terrain;
    const auto fail = [&](const std::string& what) -> terrain::BiomeTemplate {
        throw std::runtime_error("biome template " + what + ": " + file);
    };
    const auto keys = [&](const YAML::Node& n, std::initializer_list<const char*> allowed) {
        reject_unknown_keys(n, allowed, file, kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    };
    const auto pair = [&](const YAML::Node& n, const char* key) {
        const YAML::Node v = n[key];
        if (!v || !v.IsSequence() || v.size() != 2u) fail(std::string(key) + " needs [low, high]");
        return std::pair<double, double>{v[0].as<double>(), v[1].as<double>()};
    };
    const auto whole = [&](double v, const char* key) {
        if (!std::isfinite(v) || v != std::floor(v)) fail(std::string(key) + " takes whole numbers");
        return static_cast<std::int64_t>(v);
    };
    // Whole numbers drawn as they are (percent, metres, degrees, levels).
    const auto ints = [&](const YAML::Node& n, const char* key) {
        const auto [a, b] = pair(n, key);
        return terrain::IntRange{whole(a, key), whole(b, key)};
    };
    // Metres drawn in millimetres.
    const auto mms = [&](const YAML::Node& n, const char* key) {
        const auto [a, b] = pair(n, key);
        return terrain::IntRange{static_cast<std::int64_t>(std::llround(a * 1000.0)), static_cast<std::int64_t>(std::llround(b * 1000.0))};
    };
    // Percent drawn in Q16, as the roll converts a drawn range.
    const auto q16s = [&](const YAML::Node& n, const char* key) {
        const terrain::IntRange p = ints(n, key);
        return terrain::IntRange{static_cast<std::int64_t>(std::llround(p.lo / 100.0 * 65536.0)),
            static_cast<std::int64_t>(std::llround(p.hi / 100.0 * 65536.0))};
    };
    const auto one = [&](const YAML::Node& n, const char* key) {
        if (!n[key]) fail(std::string("needs ") + key);
        return whole(n[key].as<double>(), key);
    };
    const auto metres_mm = [&](const YAML::Node& n, const char* key) {
        if (!n[key]) fail(std::string("needs ") + key);
        return static_cast<std::int64_t>(std::llround(n[key].as<double>() * 1000.0));
    };
    // A fixed percent in Q16, as the roll converts a fixed value.
    const auto fixed_q16 = [&](const YAML::Node& n, const char* key) { return 65536 * one(n, key) / 100; };
    const auto block = [&](const char* key) {
        const YAML::Node n = y[key];
        if (!n || !n.IsMap()) fail(std::string("needs ") + key);
        return n;
    };
    // Module names (biome T2): the built-in modules a template may bind.
    const auto module_id = [&](const std::string& name) -> std::uint8_t {
        if (name == "sand") return terrain::kModuleSand;
        if (name == "ridge") return terrain::kModuleRidge;
        if (name == "plain_steps") return terrain::kModulePlainSteps;
        if (name == "dunes") return terrain::kModuleDunes;
        if (name == "canyon") return terrain::kModuleCanyon;
        if (name == "rock") return terrain::kModuleRock;
        if (name == "canopy") return terrain::kModuleCanopy;
        fail("module " + name + " is not sand, ridge, plain_steps, dunes, canyon, rock or canopy");
        return 0;
    };
    const auto module_list = [&](const YAML::Node& n, const std::string& what) {
        std::vector<std::uint8_t> list;
        if (!n) return list;
        if (!n.IsSequence()) fail(what + " modules must be a list");
        for (const YAML::Node& m : n) {
            const std::uint8_t id = module_id(m.as<std::string>());
            if (std::find(list.begin(), list.end(), id) != list.end()) fail(what + " names module " + m.as<std::string>() + " twice");
            list.push_back(id);
        }
        std::sort(list.begin(), list.end());
        return list;
    };

    keys(y, {"id", "name", "base_level", "modules", "features", "feature_sets", "shares", "blend", "zoning", "sand", "plain_steps", "dunes",
                "ridge", "rock", "canyon", "roads", "forest", "stamps"});
    terrain::BiomeTemplate t;
    if (!y["id"] || !y["name"]) fail("needs id and name");
    const std::int64_t id = y["id"].as<std::int64_t>();
    if (id < 1 || id > 65535) fail("id must be 1-65535");
    t.id = static_cast<std::uint16_t>(id);
    t.name = y["name"].as<std::string>();
    // Names reach the client in char[33] (GameServer_GetSceneTerrainBiome).
    const auto name_fits = [&](const std::string& name, const std::string& what) {
        if (name.empty() || name.size() > terrain::kMaxBiomeNameBytes)
            fail(what + " name must be 1-" + std::to_string(terrain::kMaxBiomeNameBytes) + " bytes: '" + name + "'");
    };
    name_fits(t.name, "biome");
    const std::int64_t base = one(y, "base_level");
    if (base < 0 || base > 255) fail("base_level must be 0-255");
    t.base_level = static_cast<std::uint8_t>(base);
    // Map-wide modules and the features with theirs (biome T2).
    t.modules = module_list(y["modules"], "biome");
    const YAML::Node fl = y["features"];
    if (!fl || !fl.IsSequence() || fl.size() == 0u) fail("needs features");
    if (fl.size() > 127u) fail("has more than 127 features");
    for (const YAML::Node& n : fl) {
        keys(n, {"id", "name", "modules"});
        if (!n["id"] || !n["name"]) fail("a feature needs id and name");
        const std::int64_t fid = n["id"].as<std::int64_t>();
        if (fid < 0 || fid > 126) fail("feature id must be 0-126");
        terrain::BiomeTemplate::Feature f;
        f.id = static_cast<std::uint8_t>(fid);
        f.name = n["name"].as<std::string>();
        name_fits(f.name, "feature");
        f.modules = module_list(n["modules"], "feature " + f.name);
        t.features.push_back(std::move(f));
    }
    const auto feature = [&](const std::string& name) -> std::uint8_t {
        const int fid = terrain::biome_feature_id(t, name);
        if (fid < 0) fail("feature " + name + " is not in features");
        return static_cast<std::uint8_t>(fid);
    };
    // A module's block is there exactly when the template binds the module.
    const auto block_for = [&](const char* key, std::uint8_t module) {
        const bool uses = terrain::biome_uses_module(t, module);
        if (uses && !y[key]) fail(std::string("binds module ") + key + " but has no " + key + " block");
        if (!uses && y[key]) fail(std::string("has a ") + key + " block but no feature or modules entry binds it");
    };
    block_for("sand", terrain::kModuleSand);
    block_for("plain_steps", terrain::kModulePlainSteps);
    block_for("dunes", terrain::kModuleDunes);
    block_for("ridge", terrain::kModuleRidge);
    block_for("rock", terrain::kModuleRock);
    block_for("canyon", terrain::kModuleCanyon);
    block_for("forest", terrain::kModuleCanopy);
    const YAML::Node rules = y["feature_sets"];
    if (!rules || !rules.IsSequence() || rules.size() == 0u) fail("needs feature_sets");
    for (const YAML::Node& r : rules) {
        keys(r, {"from_edge", "sets"});
        terrain::BiomeTemplate::SizeRule rule;
        rule.from_edge_mm = metres_mm(r, "from_edge");
        if (!r["sets"] || !r["sets"].IsSequence()) fail("a feature_sets rule needs sets");
        for (const YAML::Node& set : r["sets"]) {
            keys(set, {"features", "weight"});
            terrain::BiomeTemplate::FeatureSet fs;
            if (!set["features"] || !set["features"].IsSequence()) fail("a set needs features");
            for (const YAML::Node& f : set["features"]) fs.features.push_back(feature(f.as<std::string>()));
            fs.weight = set["weight"] ? static_cast<std::int32_t>(one(set, "weight")) : 1;
            rule.sets.push_back(std::move(fs));
        }
        t.sizes.push_back(std::move(rule));
    }
    const YAML::Node sh = block("shares");
    keys(sh, {"jitter_percent", "floor_percent"});
    t.share_jitter_q16 = fixed_q16(sh, "jitter_percent");
    t.share_floor_q16 = fixed_q16(sh, "floor_percent");
    const YAML::Node bl = block("blend");
    keys(bl, {"region_percent", "width", "region_cap_percent"});
    t.region_pct = ints(bl, "region_percent");
    t.blend_m = ints(bl, "width");
    t.blend_region_cap_pct = one(bl, "region_cap_percent");
    const YAML::Node zo = block("zoning");
    keys(zo, {"bend_percent", "meander_percent", "wavelength_percent", "min_zone_percent"});
    t.line_bend_q16 = fixed_q16(zo, "bend_percent");
    t.meander_pct = ints(zo, "meander_percent");
    t.line_wavelength_pct = ints(zo, "wavelength_percent");
    t.min_zone_q16 = fixed_q16(zo, "min_zone_percent");
    if (const YAML::Node sa = y["sand"]) {
        keys(sa, {"amplitude", "amplitude_divisor", "wavelength"});
        t.sand_amp_mm = mms(sa, "amplitude");
        t.sand_amp_divisor = sa["amplitude_divisor"] ? one(sa, "amplitude_divisor") : 1;
        t.sand_wavelength_m = ints(sa, "wavelength");
    }
    if (const YAML::Node n = y["plain_steps"]) {
        keys(n, {"steps", "steps_max", "wavelength", "wavelength_scale", "cliff_percent"});
        t.plain_steps = ints(n, "steps");
        t.plain_steps_max = n["steps_max"] ? one(n, "steps_max") : t.plain_steps.hi;
        t.plain_wavelength_m = ints(n, "wavelength");
        t.plain_wavelength_scale = n["wavelength_scale"] ? one(n, "wavelength_scale") : 1;
        t.plain_cliff_q16 = q16s(n, "cliff_percent");
    }
    if (const YAML::Node n = y["ridge"]) {
        keys(n, {"wavelength_percent", "levels", "cliff_percent", "run", "curve_percent", "lift", "escarpment_cliff", "escarpment_run"});
        t.ridge_wavelength_pct = ints(n, "wavelength_percent");
        t.ridge_levels = ints(n, "levels");
        t.ridge_cliff_q16 = fixed_q16(n, "cliff_percent");
        t.ridge_run_mm = metres_mm(n, "run");
        // Optional (2026-12-03): absent, v^2 and no plateau, as before.
        if (n["curve_percent"]) t.ridge_curve_q16 = fixed_q16(n, "curve_percent");
        if (n["lift"]) t.ridge_lift = ints(n, "lift");
        if (n["escarpment_cliff"]) t.ridge_esc_cliff = ints(n, "escarpment_cliff");
        if (n["escarpment_run"]) t.ridge_esc_run_mm = metres_mm(n, "escarpment_run");
    }
    if (const YAML::Node n = y["dunes"]) {
        keys(n, {"spacing", "spacing_cap_percent", "height", "height_cap_percent", "variation_percent", "sharpness_percent",
                    "stoss_degrees", "lee_degrees", "wind", "continuity_percent", "warp_percent", "secondary_scale_percent",
                    "secondary_height_percent", "flat_percent"});
        t.dune_spacing_m = ints(n, "spacing");
        t.dune_spacing_cap_pct = one(n, "spacing_cap_percent");
        t.dune_height_mm = mms(n, "height");
        t.dune_height_cap_pct = one(n, "height_cap_percent");
        t.dune_var_q16 = q16s(n, "variation_percent");
        t.dune_sharp_q16 = q16s(n, "sharpness_percent");
        t.dune_stoss_deg = ints(n, "stoss_degrees");
        t.dune_lee_deg = ints(n, "lee_degrees");
        t.dune_wind = ints(n, "wind");
        t.dune_cont_q16 = q16s(n, "continuity_percent");
        t.dune_warp_pct = ints(n, "warp_percent");
        t.dune_sec_scale_q16 = q16s(n, "secondary_scale_percent");
        t.dune_sec_height_q16 = q16s(n, "secondary_height_percent");
        t.dune_flat_q16 = q16s(n, "flat_percent");
    }
    if (const YAML::Node n = y["rock"]) {
        keys(n, {"passage", "strata", "top_percent", "elongation_percent", "radius_max", "radius_max_percent", "radius_min",
                    "height_max", "height_max_percent", "height_min", "skip_one_in", "spacing"});
        t.rock_passage_m = ints(n, "passage");
        t.rock_strata = ints(n, "strata");
        t.rock_top_q16 = q16s(n, "top_percent");
        t.rock_elong_q16 = q16s(n, "elongation_percent");
        t.rock_radius_max_mm = metres_mm(n, "radius_max");
        t.rock_radius_max_pct = one(n, "radius_max_percent");
        t.rock_radius_min_mm = metres_mm(n, "radius_min");
        t.rock_height_max_mm = metres_mm(n, "height_max");
        t.rock_height_max_pct = one(n, "height_max_percent");
        t.rock_height_min_mm = metres_mm(n, "height_min");
        t.rock_skip_one_in = one(n, "skip_one_in");
        if (n["spacing"]) t.rock_spacing_m = ints(n, "spacing");   // absent: 2 x radius_max + passage
    }
    if (const YAML::Node n = y["canyon"]) {
        keys(n, {"min_edge", "large_edge", "count", "count_large", "length_percent", "length_cap", "width", "depth", "bend_percent",
                    "zigzag_amplitude", "zigzag_period"});
        if (n["zigzag_amplitude"]) t.canyon_zig_amp_mm = mms(n, "zigzag_amplitude");
        if (n["zigzag_period"]) t.canyon_zig_period_mm = mms(n, "zigzag_period");
        t.canyon_min_edge_mm = metres_mm(n, "min_edge");
        t.canyon_large_edge_mm = metres_mm(n, "large_edge");
        t.canyon_count = static_cast<std::int32_t>(one(n, "count"));
        t.canyon_count_large = static_cast<std::int32_t>(one(n, "count_large"));
        t.canyon_length_pct = ints(n, "length_percent");
        t.canyon_length_cap_mm = metres_mm(n, "length_cap");
        t.canyon_width_mm = mms(n, "width");
        t.canyon_depth = ints(n, "depth");
        t.canyon_bend_q16 = fixed_q16(n, "bend_percent");
    }
    if (const YAML::Node n = y["roads"]) {
        keys(n, {"spacing", "min", "max", "width", "run", "bend_percent"});
        t.road_spacing_mm = metres_mm(n, "spacing");
        t.road_min = static_cast<std::int32_t>(one(n, "min"));
        t.road_max = static_cast<std::int32_t>(one(n, "max"));
        t.road_width_mm = mms(n, "width");
        t.road_run_mm = metres_mm(n, "run");
        t.road_bend_pct = ints(n, "bend_percent");
    }
    // Giantwood forest (canopy impl plan K7): the enclosed zone and the canopy
    // parameters, each canopy key optional over the built-in default.
    if (const YAML::Node n = y["forest"]) {
        keys(n, {"share_percent", "aspect_max", "min_edge", "canopy"});
        t.forest_share_pct = ints(n, "share_percent");
        if (n["aspect_max"]) t.forest_aspect_max_q16 = std::llround(n["aspect_max"].as<double>() * 65536.0);
        if (n["min_edge"]) t.forest_min_edge_mm = metres_mm(n, "min_edge");
        if (const YAML::Node c = n["canopy"]) {
            if (!c.IsMap()) fail("forest canopy must be a map");
            for (const auto& kv : c) {
                const std::string key = kv.first.as<std::string>();
                const auto fields = terrain::canopy_param_fields();
                const auto it = std::find_if(fields.begin(), fields.end(), [&](const terrain::CanopyParamField& f) { return key == f.key; });
                if (it == fields.end()) fail("forest canopy has no parameter " + key);
                const std::int64_t v = terrain::canopy_param_value(it->unit, kv.second.as<double>());
                if (v < INT32_MIN || v > INT32_MAX) fail("forest canopy " + key + " is out of range");
                t.canopy.*(it->member) = static_cast<std::int32_t>(v);
            }
        }
    }
    // Which stamps may stand on this biome's maps: `any` (untagged ones too)
    // or `tagged_only` (those whose `biomes:` names this biome).
    if (const YAML::Node n = y["stamps"]) {
        const std::string v = n.IsScalar() ? n.as<std::string>() : std::string();
        if (v == "tagged_only") t.stamps_tagged_only = true;
        else if (v != "any") fail("stamps must be any or tagged_only");
    }
    std::string error;
    if (!terrain::validate_biome_template(t, &error)) fail(error);
    return t;
}

// terrain.stamps.group: stamps placed as one figure (terrain_layout.h
// LayoutGroup). Everything is named by its points, so the figure is whatever
// they make it:
//   points: {<name>: {stamp: <id>, x, z, facing: <name>}, ...}
//   tolerance, turn_jitter_degrees, mirror, tries
//   clear_paths: {width, lines: [[<name>, <name>], ...]}
//   between: {radius: [min, max], lines: [[<name>, <name>], ...]}
//   trees: {outline: [<name>, ...], inside: none | {radius: [min, max], spacing}, outside: (the same)}
// short_side, long_side: the map's, metres.
terrain::LayoutGroup layout_group_from_yaml(
    const YAML::Node& node,
    const TerrainCatalogConfig& c,
    double short_side,
    double long_side,
    const std::function<void(const YAML::Node&, std::initializer_list<const char*>)>& keys,
    const std::function<void(const std::string&)>& refuse) {
    const auto fail = [&](const std::string& what) { refuse("stamps group " + what); };
    const auto number = [&](const YAML::Node& n, const std::string& what, double low, double high) {
        const double v = n && n.IsScalar() ? n.as<double>() : std::nan("");
        if (!(v >= low && v <= high)) {
            fail(what + " must be a number within " + std::to_string(low) + ".." + std::to_string(high));
        }
        return v;
    };
    if (!node.IsMap()) fail("must be a mapping");
    keys(node, {"points", "tolerance", "turn_jitter_degrees", "mirror", "tries", "clear_paths", "between", "trees"});
    terrain::LayoutGroup g;
    const YAML::Node points = node["points"];
    if (!points || !points.IsMap() || points.size() == 0u || points.size() > 64u) fail("needs 1 to 64 points, by name");
    for (const auto& entry : points) {
        const YAML::Node& n = entry.second;
        terrain::LayoutGroup::Point p;
        p.name = entry.first.as<std::string>();
        if (!n.IsMap()) fail("point " + p.name + " needs stamp, x and z");
        keys(n, {"stamp", "x", "z", "facing"});
        if (!n["stamp"]) fail("point " + p.name + " needs a stamp");
        const std::uint32_t id = n["stamp"].as<std::uint32_t>();
        const auto it = std::find(c.stamp_template_ids.begin(), c.stamp_template_ids.end(), id);
        if (it == c.stamp_template_ids.end()) {
            fail("point " + p.name + " names stamp " + std::to_string(id) + ", which has no template");
        }
        p.stamp = static_cast<std::uint32_t>(it - c.stamp_template_ids.begin());
        p.x_m = number(n["x"], "point " + p.name + " x", -10000.0, 10000.0);
        p.z_m = number(n["z"], "point " + p.name + " z", -10000.0, 10000.0);
        for (const terrain::LayoutGroup::Point& o : g.points) {
            if (o.name == p.name) fail("has two points named " + p.name);
        }
        g.points.push_back(p);
    }
    const auto point = [&](const YAML::Node& name, const std::string& what) {
        const std::string text = name && name.IsScalar() ? name.as<std::string>() : std::string();
        for (std::size_t i = 0; i < g.points.size(); ++i) {
            if (g.points[i].name == text) return static_cast<std::int32_t>(i);
        }
        fail(what + " names no point: " + text);
        return -1;
    };
    const auto lines = [&](const YAML::Node& list, const std::string& what) {
        std::vector<terrain::LayoutGroup::Line> read;
        if (!list || !list.IsSequence() || list.size() == 0u) fail(what + " needs lines, a list of point pairs");
        for (const YAML::Node& pair : list) {
            if (!pair.IsSequence() || pair.size() != 2u) fail(what + " lines are pairs of points");
            const terrain::LayoutGroup::Line line{point(pair[0], what), point(pair[1], what)};
            if (line.first == line.second) fail(what + " has a line from a point to itself");
            read.push_back(line);
        }
        return read;
    };
    const auto radii = [&](const YAML::Node& n, const std::string& what, double* low, double* high) {
        if (!n) return;
        if (!n.IsSequence() || n.size() != 2u) fail(what + " radius is [min, max]");
        *low = number(n[0], what + " radius", 1.0, 30.0);
        *high = number(n[1], what + " radius", *low, 30.0);
    };
    std::size_t i = 0;
    for (const auto& entry : points) {
        terrain::LayoutGroup::Point& p = g.points[i];
        if (entry.second["facing"]) p.facing = point(entry.second["facing"], "point " + p.name + " facing");
        if (p.facing == static_cast<std::int32_t>(i)) fail("point " + p.name + " faces itself");
        ++i;
    }
    if (node["tolerance"]) g.tolerance_m = number(node["tolerance"], "tolerance", 0.0, 100.0);
    // Sites stand on a 6 m grid: nearer than its half diagonal, a target can
    // have none at all.
    if (g.tolerance_m < 4.3) fail("tolerance must be 4.3 m or more: sites stand on a 6 m grid");
    if (node["turn_jitter_degrees"]) g.turn_jitter_deg = number(node["turn_jitter_degrees"], "turn_jitter_degrees", 0.0, 45.0);
    if (node["mirror"]) g.mirror = node["mirror"].as<bool>();
    if (node["tries"]) g.tries = static_cast<std::int32_t>(number(node["tries"], "tries", 1.0, 10000.0));
    if (const YAML::Node n = node["clear_paths"]) {
        keys(n, {"width", "lines"});
        g.path_width_m = number(n["width"], "clear_paths width", 0.0, 100.0);
        g.paths = lines(n["lines"], "clear_paths");
    }
    if (const YAML::Node n = node["between"]) {
        keys(n, {"radius", "lines"});
        radii(n["radius"], "between", &g.between_radius_min_m, &g.between_radius_max_m);
        g.between = lines(n["lines"], "between");
    }
    if (const YAML::Node n = node["trees"]) {
        keys(n, {"outline", "inside", "outside"});
        const auto side = [&](const YAML::Node& s, const std::string& what, terrain::CanopyTreePlan::Trees* out) {
            if (!s) return;
            if (s.IsScalar()) {
                if (s.as<std::string>() != "none") fail(what + " is none or {radius, spacing}");
                out->none = true;
                return;
            }
            keys(s, {"radius", "spacing"});
            radii(s["radius"], what, &out->radius_min_m, &out->radius_max_m);
            if (s["spacing"]) out->spacing_m = number(s["spacing"], what + " spacing", 1.0, 1000.0);
        };
        side(n["inside"], "trees inside", &g.inside);
        side(n["outside"], "trees outside", &g.outside);
        if (n["outline"]) {
            if (!n["outline"].IsSequence() || n["outline"].size() < 3u) fail("trees outline needs 3 points or more");
            for (const YAML::Node& name : n["outline"]) g.outline.push_back(point(name, "trees outline"));
        } else if (n["inside"]) {
            fail("trees inside needs an outline");
        }
    }
    // It must fit the map one way round at least.
    double low_x = 1e9, high_x = -1e9, low_z = 1e9, high_z = -1e9;
    for (const terrain::LayoutGroup::Point& p : g.points) {
        const double half = c.library.stamps[p.stamp].cells_x * 0.15 + 6.0 - g.tolerance_m;
        low_x = std::min(low_x, p.x_m - half);
        high_x = std::max(high_x, p.x_m + half);
        low_z = std::min(low_z, p.z_m - half);
        high_z = std::max(high_z, p.z_m + half);
    }
    const double wide = std::max(high_x - low_x, high_z - low_z), narrow = std::min(high_x - low_x, high_z - low_z);
    if (narrow > short_side || wide > long_side) {
        fail("is " + std::to_string(wide) + " x " + std::to_string(narrow) + " m with its stamps, more than the map holds");
    }
    return g;
}

TerrainCatalogConfig terrain_catalog_from_yaml(
    const GameplayConfigSource& source,
    const std::string& base_path,
    const YAML::Node& document,
    const std::string& path) {
    namespace terrain = network_example::game_server::terrain;
    const std::uint32_t kind = source.source_kind();
    const YAML::Node t = document["terrain"];
    auto keys = [&](const YAML::Node& node, std::initializer_list<const char*> allowed) {
        reject_unknown_keys(node, allowed, path, kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    };
    auto fail = [&](const std::string& message) -> TerrainCatalogConfig {
        throw std::runtime_error("terrain " + message + ": " + path);
    };
    keys(t, {"map_size", "seed", "recipe", "ground_maps", "stamps", "placements", "terrace", "detail", "layout", "accept",
             "max_retries", "playable_margin", "fallback_recipe", "biome", "grounds"});
    TerrainCatalogConfig c;
    c.enabled = true;
    if (t["seed"]) c.seed = t["seed"].as<std::int32_t>();
    if (c.seed < kTerrainSeedRandom) return fail("seed must be -1 (random) or more");
    const bool random = c.seed == kTerrainSeedRandom;
    if (random && t["recipe"]) {
        return fail("with seed -1 the server generates the map, so there is no recipe to name");
    }
    // A hand-placed map (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G5) names its
    // stamps where they go; the layout's own knobs mean nothing for it.
    const bool placed = static_cast<bool>(t["placements"]);
    if (placed && (t["stamps"] || t["max_retries"] || t["fallback_recipe"])) {
        return fail("with placements the stamps are where they are put: stamps, max_retries and fallback_recipe do not apply");
    }
    if (placed && random) return fail("placements make a fixed map: seed -1 does not apply");
    // A biome's ground is rolled (D7): no painted ground maps, no hand placing.
    const bool biome = static_cast<bool>(t["biome"]);
    std::vector<terrain::BiomeTemplate> biome_templates;   // filled with biome
    if (biome && (t["ground_maps"] || placed)) {
        return fail("with biome the ground is rolled: ground_maps and placements do not apply");
    }
    if (t["grounds"] && !biome) return fail("grounds (the two-tier retry) re-rolls a biome's ground: it needs biome");
    if (!t["map_size"] || (!t["recipe"] && !random) || (!t["ground_maps"] && !biome) || (!t["stamps"] && !placed)) {
        return fail("requires map_size, recipe (unless seed is -1), ground_maps (or biome) and stamps (or placements)");
    }
    keys(t["map_size"], {"x", "z"});
    auto cells = [&](float metres) {
        const long v = std::lround(metres / 0.3f);
        if (!std::isfinite(metres) || metres <= 0.0f || v % terrain::kCellsPerGrid != 0 || std::fabs(v * 0.3f - metres) > 0.01f) {
            fail("map_size must be a positive multiple of 12 m");
        }
        return static_cast<std::int32_t>(v);
    };
    c.base.cells_x = cells(t["map_size"]["x"].as<float>());
    c.base.cells_z = cells(t["map_size"]["z"].as<float>());
    if (t["recipe"]) c.recipe_entry_path = t["recipe"].as<std::string>();
    if (t["max_retries"]) c.max_retries = t["max_retries"].as<std::int32_t>();
    if (t["playable_margin"]) c.playable_margin_meters = t["playable_margin"].as<float>();
    if (c.max_retries < 1) return fail("max_retries must be at least 1");

    auto mm = [](double metres) { return static_cast<std::int32_t>(std::llround(metres * 1000.0)); };
    constexpr double kPi = 3.14159265358979323846;
    if (const YAML::Node n = t["terrace"]) {
        keys(n, {"levels", "level_height", "black", "riser_slope_degrees", "cliff_share", "cliff_width", "cliff_wavelength"});
        terrain::TerraceParams& p = c.base.terrace;
        if (n["levels"]) p.levels = n["levels"].as<std::int32_t>();
        if (n["level_height"]) p.level_height_mm = mm(n["level_height"].as<double>());
        if (n["black"]) p.black_mm = mm(n["black"].as<double>());
        const double slope = n["riser_slope_degrees"] ? n["riser_slope_degrees"].as<double>() : 28.0;
        if (!(slope > 1.0 && slope < 89.0)) fail("riser_slope_degrees must be within (1, 89)");
        p.riser_run_mm = mm(p.level_height_mm / 1000.0 / std::tan(slope * kPi / 180.0));
        if (n["cliff_share"]) p.cliff_share_q16 = std::llround(n["cliff_share"].as<double>() * 65536.0);
        if (n["cliff_width"]) p.cliff_width_mm = mm(n["cliff_width"].as<double>());
        if (n["cliff_wavelength"]) p.cliff_wavelength_mm = mm(n["cliff_wavelength"].as<double>());
    } else {
        c.base.terrace.riser_run_mm = mm(1.2 / std::tan(28.0 * kPi / 180.0));
    }
    if (const YAML::Node n = t["detail"]) {
        keys(n, {"amplitude", "wavelength"});
        if (n["amplitude"]) c.base.detail.amplitude_mm = mm(n["amplitude"].as<double>());
        if (n["wavelength"]) c.base.detail.wavelength_mm = mm(n["wavelength"].as<double>());
    }
    if (const YAML::Node n = t["layout"]) {
        keys(n, {"base_step", "ring_slope_degrees", "min_ring", "max_ring", "center_clear"});
        if (n["center_clear"]) c.layout.center_clear_m = n["center_clear"].as<double>();
        if (n["base_step"]) c.layout.base_step_m = n["base_step"].as<double>();
        if (n["ring_slope_degrees"]) c.layout.ring_slope_deg = n["ring_slope_degrees"].as<double>();
        if (n["min_ring"]) c.layout.min_ring_m = n["min_ring"].as<double>();
        if (n["max_ring"]) c.layout.max_ring_m = n["max_ring"].as<double>();
    }
    c.base.ring_tan_q16 = std::llround(std::tan(c.layout.ring_slope_deg * kPi / 180.0) * 65536.0);
    if (const YAML::Node n = t["accept"]) {
        keys(n, {"min_reach", "max_unreachable_area", "max_seam_breaks", "min_placed"});
        if (n["min_reach"]) c.accept.min_reach_fraction = n["min_reach"].as<double>();
        if (n["max_unreachable_area"]) c.accept.max_unreachable_m2 = n["max_unreachable_area"].as<double>();
        if (n["max_seam_breaks"]) c.accept.max_seam_failures = n["max_seam_breaks"].as<std::uint32_t>();
        if (n["min_placed"]) c.accept.min_placed = n["min_placed"].as<std::int32_t>();
    }

    if (biome) {
        const YAML::Node b = t["biome"];
        keys(b, {"pick"});
        if (!b["pick"] || !b["pick"].IsSequence() || b["pick"].size() == 0) return fail("biome needs a non-empty pick list");
        // The biome templates (D7b): one per file, <id>_biome_<name>.yaml.
        if (!document["biome_template_dir"]) return fail("biome needs the catalog's biome_template_dir");
        std::vector<terrain::BiomeTemplate>& templates = biome_templates;
        for (const std::string& file : source.list_yaml_files(source.resolve_path(base_path, document["biome_template_dir"]))) {
            terrain::BiomeTemplate bt = biome_template_from_yaml(source.load_yaml(file), file, kind);
            const std::string expected = std::to_string(bt.id) + "_biome_" + bt.name;
            if (std::filesystem::path(file).stem().string() != expected) {
                throw std::runtime_error("biome template file must be named " + expected + ".yaml: " + file);
            }
            for (const terrain::BiomeTemplate& other : templates) {
                if (other.id == bt.id || other.name == bt.name) throw std::runtime_error("duplicate biome template " + bt.name + ": " + file);
                // One name, one id across the catalog (biome T2): the
                // exported feature byte indexes one material table.
                for (const auto& f : bt.features)
                    for (const auto& g : other.features)
                        if ((f.id == g.id) != (f.name == g.name))
                            throw std::runtime_error("biome template feature " + f.name + " (id " + std::to_string(f.id) + ") clashes with " +
                                other.name + "'s " + g.name + " (id " + std::to_string(g.id) + "): one name, one id across the catalog: " + file);
            }
            templates.push_back(std::move(bt));
        }
        for (const YAML::Node& p : b["pick"]) {
            keys(p, {"type", "weight"});
            if (!p["type"]) return fail("biome pick needs a type (a biome template's name)");
            const std::string type = p["type"].as<std::string>();
            TerrainCatalogConfig::BiomePick pick;
            const auto found = std::find_if(templates.begin(), templates.end(), [&](const terrain::BiomeTemplate& bt) { return bt.name == type; });
            if (found == templates.end()) return fail("biome pick type " + type + " has no biome template");
            pick.biome = found->id;
            pick.biome_template = *found;
            if (p["weight"]) {
                const std::int64_t w = p["weight"].as<std::int64_t>();
                if (w < 1 || w > 1000000) return fail("biome pick weight must be 1 or more");
                pick.weight = static_cast<std::uint32_t>(w);
            }
            for (const auto& other : c.biome_pick)
                if (other.biome == pick.biome) return fail("biome pick lists " + type + " twice");
            c.biome_pick.push_back(pick);
        }
        // Its base level and the ridges on it must fit the terrace.
        for (const auto& pick : c.biome_pick) {
            const auto& bt = pick.biome_template;
            const std::int64_t top = bt.base_level + std::max<std::int64_t>(bt.ridge_levels.hi, 0) + std::max<std::int64_t>(bt.ridge_lift.hi, 0);
            if (top >= c.base.terrace.levels) {
                return fail("biome " + bt.name + " reaches level " + std::to_string(top) + ": terrace levels must be more");
            }
        }
    }
    if (const YAML::Node g = t["grounds"]) {
        keys(g, {"max", "stamp_retries"});
        if (g["max"]) c.max_grounds = g["max"].as<std::int32_t>();
        if (g["stamp_retries"]) c.stamp_retries_per_ground = g["stamp_retries"].as<std::int32_t>();
        if (c.max_grounds < 1 || c.max_grounds > 64 || c.stamp_retries_per_ground < 1) {
            return fail("grounds needs max within 1..64 and stamp_retries of at least 1");
        }
    }

    // Ground maps, in listed order (the recipe names one by index).
    if (!biome && (!t["ground_maps"].IsSequence() || t["ground_maps"].size() == 0)) return fail("ground_maps must list at least one map");
    for (const YAML::Node& entry : biome ? YAML::Node(YAML::NodeType::Sequence) : t["ground_maps"]) {
        const std::string file = source.resolve_path(base_path, entry);
        terrain::GroundMapAsset g;
        std::string error;
        if (!terrain::parse_ground_map(source.load_bytes(file), std::filesystem::path(file).stem().string(), &g, &error)) {
            fail("ground map " + file + ": " + error);
        }
        c.library.ground_maps.push_back(std::move(g));
    }

    // Stamps: one template per file, `<id>_stamp_<name>.yaml` naming its .hf.
    if (!document["stamp_template_dir"]) return fail("needs stamp_template_dir");
    const std::string dir = source.resolve_path(base_path, document["stamp_template_dir"]);
    struct Loaded { std::uint32_t id; terrain::StampAsset stamp; StampContentConfig content; };
    std::vector<Loaded> stamps;
    for (const std::string& file : source.list_yaml_files(dir)) {
        const YAML::Node st = source.load_yaml(file);
        reject_unknown_keys(st, {"id", "name", "heights", "mesh", "sites", "per_map_limits", "player_barriers", "biomes"}, file, kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!st["id"] || !st["name"] || !st["heights"]) {
            throw std::runtime_error("stamp template requires id, name and heights: " + file);
        }
        const std::uint32_t id = st["id"].as<std::uint32_t>();
        const std::string name = st["name"].as<std::string>();
        const std::string expected = std::to_string(id) + "_stamp_" + name;
        if (std::filesystem::path(file).stem().string() != expected) {
            throw std::runtime_error("stamp file must be named " + expected + ".yaml: " + file);
        }
        for (const Loaded& l : stamps) {
            if (l.id == id) throw std::runtime_error("duplicate stamp id " + std::to_string(id) + ": " + file);
        }
        const std::string heights = source.resolve_path(source.parent_path(file), st["heights"]);
        Loaded l{id, {}, {}};
        std::string error;
        if (!terrain::parse_stamp(source.load_bytes(heights), name, &l.stamp, &error)) {
            throw std::runtime_error("stamp " + heights + ": " + error);
        }
        // Optional: its collision mesh (NKSM), joining the static scene and navmesh.
        if (st["mesh"]) {
            const std::string mesh = source.resolve_path(source.parent_path(file), st["mesh"]);
            if (!terrain::parse_stamp_mesh(source.load_bytes(mesh), l.stamp.cells_x, l.stamp.cells_z, &l.stamp.mesh, &error)) {
                throw std::runtime_error("stamp mesh " + mesh + ": " + error);
            }
        }
        l.content = stamp_content_from_yaml(st, l.stamp, file, kind);
        stamps.push_back(std::move(l));
    }
    std::sort(stamps.begin(), stamps.end(), [](const Loaded& a, const Loaded& b) { return a.id < b.id; });
    // A stamp's biome tags name templates the catalog has (D7c); checked on a
    // biome scene, where the templates are read.
    // Its feature names resolve to the template's catalog feature ids (T2).
    for (Loaded& l : stamps)
        for (auto& bf : l.content.biomes) {
            if (!biome) continue;
            const auto bt = std::find_if(biome_templates.begin(), biome_templates.end(), [&](const terrain::BiomeTemplate& t) { return t.name == bf.biome; });
            if (bt == biome_templates.end())
                throw std::runtime_error("stamp " + l.stamp.name + " names biome " + bf.biome + ", which has no biome template");
            bf.features.clear();
            for (const std::string& name : bf.feature_names) {
                const int id = terrain::biome_feature_id(*bt, name);
                if (id < 0) throw std::runtime_error("stamp " + l.stamp.name + " names feature " + name + ", which biome " + bf.biome + " does not list");
                bf.features.push_back(static_cast<std::uint8_t>(id));
            }
        }
    if (stamps.empty()) return fail("stamp_template_dir holds no stamps");
    for (Loaded& l : stamps) {
        c.stamp_template_ids.push_back(l.id);
        c.stamp_contents.push_back(std::move(l.content));
        c.library.stamps.push_back(std::move(l.stamp));
    }
    if (placed) {
        const YAML::Node list = t["placements"];
        if (!list.IsSequence() || list.size() == 0u) return fail("placements must be a non-empty sequence");
        const double half_x = c.base.cells_x * 0.15, half_z = c.base.cells_z * 0.15;
        std::vector<terrain::FixedPlacement> fixed;
        for (const YAML::Node& n : list) {
            keys(n, {"stamp", "position", "turns", "mirror", "base"});
            if (!n["stamp"] || !n["position"]) return fail("placement needs stamp and position");
            keys(n["position"], {"x", "z"});
            const std::string name = n["stamp"].as<std::string>();
            const auto found = std::find_if(c.library.stamps.begin(), c.library.stamps.end(),
                [&](const terrain::StampAsset& a) { return a.name == name; });
            if (found == c.library.stamps.end()) return fail("placement names stamp " + name + ", which has no template");
            terrain::FixedPlacement f;
            f.stamp = static_cast<std::uint32_t>(found - c.library.stamps.begin());
            // position is the stamp's centre in the map's frame (centred on
            // the origin, like every other position in the scene); the recipe
            // wants its low corner in 0.3 m cells from the map's corner.
            const double cx = n["position"]["x"].as<double>(), cz = n["position"]["z"].as<double>();
            const double edge = found->cells_x * 0.3;
            f.x_cells = static_cast<std::int32_t>(std::llround((cx + half_x - edge / 2.0) / 0.3));
            f.z_cells = static_cast<std::int32_t>(std::llround((cz + half_z - edge / 2.0) / 0.3));
            const std::int32_t turns = n["turns"] ? n["turns"].as<std::int32_t>() : 0;
            if (turns < 0 || turns > 3) return fail("placement turns must be 0..3");
            f.turns = static_cast<std::uint8_t>(turns);
            f.mirror = n["mirror"] ? n["mirror"].as<bool>() : false;
            if (n["base"]) {
                f.has_base = true;
                f.base_cm = static_cast<std::int32_t>(std::llround(n["base"].as<double>() * 100.0));
            }
            fixed.push_back(f);
        }
        c.fixed_placements = std::move(fixed);
        c.layout.stamp_count = static_cast<std::int32_t>(c.fixed_placements->size());
    }
    const YAML::Node st = placed ? YAML::Node(YAML::NodeType::Map) : t["stamps"];
    keys(st, {"count", "min_count", "pool", "density", "min", "max", "min_share", "require", "group"});
    const bool by_area = static_cast<bool>(st["density"]);
    if (!placed && by_area && (st["count"] || st["min_count"])) {
        return fail("stamps takes count / min_count or density (with min, max, min_share), not both");
    }
    if (!by_area && (st["min"] || st["max"] || st["min_share"])) return fail("stamps min, max and min_share go with density");
    if (!placed && !st["count"] && !by_area && !st["require"] && !st["group"]) return fail("stamps requires count, density, require or group");
    // What every map holds (catalog id, how many, how far from each other
    // required stamp); count / density draw more from the pool on top.
    if (const YAML::Node list = st["require"]) {
        if (!list.IsSequence() || list.size() == 0u) return fail("stamps require must be a non-empty sequence");
        std::int64_t total = 0;
        for (const YAML::Node& n : list) {
            keys(n, {"id", "count", "apart", "near", "avoid", "canopy"});
            if (!n["id"]) return fail("stamps require needs a stamp id");
            const std::uint32_t id = n["id"].as<std::uint32_t>();
            const auto it = std::find(c.stamp_template_ids.begin(), c.stamp_template_ids.end(), id);
            if (it == c.stamp_template_ids.end()) return fail("stamps require names stamp " + std::to_string(id) + ", which has no template");
            terrain::RequiredStamp q;
            q.stamp = static_cast<std::uint32_t>(it - c.stamp_template_ids.begin());
            if (n["count"]) q.count = n["count"].as<std::int32_t>();
            if (n["apart"]) q.apart_m = n["apart"].as<double>();
            total += q.count;
            if (q.count < 1 || total > 64 || !std::isfinite(q.apart_m) || q.apart_m < 0.0) {
                return fail("stamps require needs counts of 1 or more (64 in all) and apart of 0 or more");
            }
            for (const terrain::RequiredStamp& o : c.layout.required)
                if (o.stamp == q.stamp) return fail("stamps require lists stamp " + std::to_string(id) + " twice");
            // `near: {id, min, max}`: metres, centre to centre, from a placed
            // one of another required stamp (issue 5: the exit by the king).
            if (const YAML::Node nr = n["near"]) {
                keys(nr, {"id", "min", "max"});
                if (!nr["id"] || !nr["max"]) return fail("stamps require near needs an id and a max");
                const std::uint32_t near_id = nr["id"].as<std::uint32_t>();
                const auto near_it = std::find(c.stamp_template_ids.begin(), c.stamp_template_ids.end(), near_id);
                if (near_it == c.stamp_template_ids.end() || near_id == id) {
                    return fail("stamps require near names stamp " + std::to_string(near_id) + ", which has no template or is its own");
                }
                q.near_stamp = near_it - c.stamp_template_ids.begin();
                if (nr["min"]) q.near_min_m = nr["min"].as<double>();
                q.near_max_m = nr["max"].as<double>();
                if (!std::isfinite(q.near_min_m) || !std::isfinite(q.near_max_m) || q.near_min_m < 0.0 ||
                    q.near_max_m <= q.near_min_m) {
                    return fail("stamps require near needs 0 <= min < max");
                }
            }
            // `avoid: [{id, distance}]`: metres from another required stamp in
            // place of both aparts. On the canopy, where aparts are each
            // stamp's own, it is what keeps two stamps from one platform.
            if (const YAML::Node avoid = n["avoid"]) {
                if (!avoid.IsSequence()) return fail("stamps require avoid must be a sequence");
                for (const YAML::Node& other : avoid) {
                    keys(other, {"id", "distance"});
                    if (!other["id"] || !other["distance"]) return fail("stamps require avoid needs an id and a distance");
                    const std::uint32_t other_id = other["id"].as<std::uint32_t>();
                    const auto other_it = std::find(c.stamp_template_ids.begin(), c.stamp_template_ids.end(), other_id);
                    terrain::RequiredStamp::Avoid v;
                    v.stamp = static_cast<std::uint32_t>(other_it - c.stamp_template_ids.begin());
                    v.distance_m = other["distance"].as<double>();
                    if (other_it == c.stamp_template_ids.end() || other_id == id || !std::isfinite(v.distance_m) || v.distance_m < 0.0) {
                        return fail("stamps require avoid names another stamp with a template, and a distance of 0 or more");
                    }
                    q.avoid.push_back(v);
                }
            }
            c.layout.required.push_back(q);
            if (const YAML::Node up = n["canopy"]) {
                keys(up, {"min", "max", "layer", "min_radius", "apart", "tag"});
                TerrainCatalogConfig::RequiredOnCanopy o;
                o.stamp = q.stamp;
                o.count = q.count;
                if (up["min"]) o.min = up["min"].as<std::int32_t>();
                o.max = up["max"] ? up["max"].as<std::int32_t>() : q.count;
                const std::uint32_t layer = up["layer"] ? up["layer"].as<std::uint32_t>() : 1u;
                if (up["min_radius"]) o.min_radius = up["min_radius"].as<float>();
                if (up["apart"]) o.apart_m = up["apart"].as<float>();
                if (up["tag"]) o.tag = up["tag"].as<std::string>();
                if (o.min < 0 || o.max < 1 || o.min > o.max || o.max > q.count || (layer != 1u && layer != 2u) || o.tag.empty() ||
                    !std::isfinite(o.min_radius) || o.min_radius < 0.0f || !std::isfinite(o.apart_m) || o.apart_m < 0.0f) {
                    return fail("stamps require canopy needs 0 <= min <= max <= count, layer 1 or 2, a tag, and min_radius and apart of 0 or more");
                }
                o.layer = static_cast<std::uint8_t>(layer);
                c.required_on_canopy.push_back(std::move(o));
            }
        }
        for (const terrain::RequiredStamp& q : c.layout.required) {
            if (q.near_stamp < 0) continue;
            const auto measured = std::find_if(c.layout.required.begin(), c.layout.required.end(),
                [&](const terrain::RequiredStamp& o) { return static_cast<std::int64_t>(o.stamp) == q.near_stamp; });
            // Measured from one that stands on the ground, placed before it.
            const bool up = std::any_of(c.required_on_canopy.begin(), c.required_on_canopy.end(),
                [&](const TerrainCatalogConfig::RequiredOnCanopy& o) { return static_cast<std::int64_t>(o.stamp) == q.near_stamp; });
            if (measured == c.layout.required.end() || measured->near_stamp >= 0 || up) {
                return fail("stamps require near must name another required stamp, without a near or a canopy share");
            }
        }
    }
    if (st["group"]) {
        if (st["require"]) return fail("stamps takes require or group, not both");
        c.layout.group = layout_group_from_yaml(
            st["group"], c, 0.3 * std::min(c.base.cells_x, c.base.cells_z), 0.3 * std::max(c.base.cells_x, c.base.cells_z), keys, fail);
        // The trees it speaks of are the canopy's.
        const terrain::LayoutGroup& g = *c.layout.group;
        const bool trees = !g.paths.empty() || !g.between.empty() || st["group"]["trees"];
        const auto has_canopy = [](const TerrainCatalogConfig::BiomePick& pick) {
            return std::any_of(pick.biome_template.features.begin(), pick.biome_template.features.end(), [](const auto& f) {
                return std::find(f.modules.begin(), f.modules.end(), terrain::kModuleCanopy) != f.modules.end();
            });
        };
        if (trees && (c.biome_pick.empty() || !std::all_of(c.biome_pick.begin(), c.biome_pick.end(), has_canopy))) {
            return fail("stamps group clear_paths, between and trees need a biome with the canopy");
        }
    }
    if (!placed) {
    if (by_area) {
        // Counts by usable area (docs/BIOME_FRAMEWORK_SPEC.md §8.2): m2 per stamp.
        c.stamp_density_m2 = st["density"].as<double>();
        if (st["min"]) c.stamp_count_min = st["min"].as<std::int32_t>();
        if (st["max"]) c.stamp_count_max = st["max"].as<std::int32_t>();
        if (st["min_share"]) c.stamp_min_share = st["min_share"].as<double>();
        if (!std::isfinite(c.stamp_density_m2) || c.stamp_density_m2 <= 0.0 || c.stamp_count_min < 0 || c.stamp_count_max < 0 ||
            (c.stamp_count_max > 0 && c.stamp_count_min > c.stamp_count_max) || !std::isfinite(c.stamp_min_share) ||
            c.stamp_min_share <= 0.0 || c.stamp_min_share > 1.0) {
            return fail("stamps needs a positive density, 0 <= min <= max (0 = no bound) and min_share within (0, 1]");
        }
        // What layout gets before a ground's count is known: the upper bound.
        c.layout.stamp_count = c.stamp_count_max > 0 ? c.stamp_count_max : 12;
    } else {
    c.layout.stamp_count = st["count"] ? st["count"].as<std::int32_t>() : 0;
    if (st["min_count"]) c.min_stamp_count = st["min_count"].as<std::int32_t>();
    if (c.layout.stamp_count < 0 || c.min_stamp_count < 0 || c.min_stamp_count > c.layout.stamp_count) {
        return fail("stamps count / min_count out of range");
    }
    }
    if (st["pool"]) {
        for (const YAML::Node& id_node : st["pool"]) {
            const std::uint32_t id = id_node.as<std::uint32_t>();
            const auto it = std::find(c.stamp_template_ids.begin(), c.stamp_template_ids.end(), id);
            if (it == c.stamp_template_ids.end()) fail("stamps pool names stamp " + std::to_string(id) + ", which has no template");
            c.layout.stamp_pool.push_back(static_cast<std::uint32_t>(it - c.stamp_template_ids.begin()));
        }
    }
    }
    if (t["fallback_recipe"]) {
        c.fallback_recipe = source.load_bytes(source.resolve_path(base_path, t["fallback_recipe"]));
    }
    // The recipe's parameters must stand on their own. A biome's ground does
    // not exist until the server rolls it, so only its terrace is checked
    // (by the roll and the recipe parser then).
    if (biome) return c;
    terrain::TerrainRecipe probe = c.base;
    std::string error;
    if (!terrain::validate_recipe(probe, c.library, &error)) fail(error);
    return c;
}

// `over` laid on `base`: mappings merge key by key, anything else replaces.
YAML::Node merge_map_variant_node(const YAML::Node& base, const YAML::Node& over) {
    if (!base || !base.IsMap() || !over.IsMap()) {
        return YAML::Clone(over);
    }
    YAML::Node out = YAML::Clone(base);
    for (const auto& entry : over) {
        const std::string key = entry.first.as<std::string>();
        const YAML::Node& lookup = out;
        const YAML::Node existing = lookup[key];
        out[key] = existing ? merge_map_variant_node(existing, entry.second)
                            : YAML::Clone(entry.second);
    }
    return out;
}

// The keys a map variant or a scene template may set: everything tied to one
// map's coordinates or to how the map is made.
const std::initializer_list<const char*> kMapOverlayKeys = {
    "navigation_mesh",
    "static_collision_scene",
    "terrain",
    "stamp_template_dir",
    "map",
    "player",
    "scene_props",
    "scene_items",
    "agent_routes",
    "preload_directors",
    "patrols",
    "patrol_budget",
    "agent_budget",
    "reinforce_budget",
    "player_barriers",
    "map_edge_barrier",
    "level_gate",
};

// The keys a scene template file may set beyond the map overlay.
const std::initializer_list<const char*> kSceneTemplateFileKeys = {
    "id", "name", "level", "game_rule", "objective", "nests",
    "navigation_mesh", "static_collision_scene", "terrain", "stamp_template_dir",
    "map", "player", "scene_props", "scene_items", "agent_routes", "preload_directors",
    "patrols", "patrol_budget", "agent_budget", "reinforce_budget",
    "player_barriers", "map_edge_barrier", "level_gate", "demo",
};

struct LoadedSceneTemplate {
    SceneTemplateRef ref;
    YAML::Node file;
};

// `scene_template_dir:` (docs/SCENE_TABLE_PLAYABLE_LOOP_PLAN.md L1): one file
// per level, <id>_scene_<name>.yaml, each an overlay with the same keys as a
// map variant plus who it is. Each must say which map it is (terrain:, or
// static_collision_scene:); a level must also say which directors it runs
// (preload_directors:, [] for none, and/or its own game_rule:), so nothing of
// the root's own map -- its mission above all -- leaks into a level. Checked whole here;
// resolved into a config only when asked for one. Sorted by id, which is what
// goes on the wire.
std::vector<LoadedSceneTemplate> read_scene_templates(
    const GameplayConfigSource& source,
    const YAML::Node& document,
    const std::string& path) {
    std::vector<LoadedSceneTemplate> loaded;
    if (!document["scene_template_dir"]) {
        return loaded;
    }
    const std::uint32_t source_kind = source.source_kind();
    const std::string directory =
        source.resolve_path(source.parent_path(path), document["scene_template_dir"]);
    for (const std::string& file : source.list_yaml_files(directory)) {
        const YAML::Node node = source.load_yaml(file);
        if (!node.IsMap()) {
            throw std::runtime_error("scene template must be a mapping: " + file);
        }
        reject_unknown_keys(
            node, kSceneTemplateFileKeys, file, source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!node["id"] || !node["name"]) {
            throw std::runtime_error("scene template needs id and name: " + file);
        }
        const std::uint32_t id = node["id"].as<std::uint32_t>();
        // 0 is the start scene (docs/START_SCENE_PLAN.md).
        if (id > 0xffffu) {
            throw std::runtime_error("scene template id must be 0..65535: " + file);
        }
        const std::string name = node["name"].as<std::string>();
        const bool name_ok = !name.empty() &&
            std::all_of(name.begin(), name.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
            });
        if (!name_ok) {
            throw std::runtime_error(
                "scene template name " + name + " must be lower-case letters, digits and _: " + file);
        }
        // It travels in SCENE_STATE, which gives a name at most 32 bytes.
        if (name.size() > 32u) {
            throw std::runtime_error("scene template name " + name + " is longer than 32: " + file);
        }
        const std::string stem = std::filesystem::path(file).stem().string();
        const std::string expected = std::to_string(id) + "_scene_" + name;
        if (stem != expected) {
            throw std::runtime_error("scene template file must be named " + expected + ".yaml: " + file);
        }
        if (!node["terrain"] && !node["static_collision_scene"]) {
            throw std::runtime_error("scene template " + name + " needs terrain or static_collision_scene: " + file);
        }
        // A level says which directors it runs, so the root's mission never
        // leaks into one. A start scene may play the root's (the test maps do).
        if (node["level"] && !node["preload_directors"] && !node["game_rule"]) {
            throw std::runtime_error("scene template " + name + " needs preload_directors ([] for none) or game_rule: " + file);
        }
        SceneTemplateRef ref;
        ref.id = static_cast<std::uint16_t>(id);
        ref.name = name;
        if (const YAML::Node level = node["level"]) {
            ref.is_level = true;
            reject_unknown_keys(
                level, {"display_name", "description", "debug_graybox"}, file, source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
            // For whoever draws the level: show its bare geometry. The client
            // reads it from the bundle; here it only has to be a bool.
            if (const YAML::Node graybox = level["debug_graybox"]) {
                bool value = false;
                if (!YAML::convert<bool>::decode(graybox, value)) {
                    throw std::runtime_error(
                        "scene template " + name + " level.debug_graybox must be true or false: " + file);
                }
            }
            if (level["display_name"]) ref.display_name = level["display_name"].as<std::string>();
            if (level["description"]) ref.description = level["description"].as<std::string>();
            if (ref.display_name.size() > 63u || ref.description.size() > 255u) {
                throw std::runtime_error("scene template " + name + " level text is too long: " + file);
            }
        }
        ref.overlay_yaml = YAML::Dump(node);
        for (const LoadedSceneTemplate& other : loaded) {
            if (other.ref.id == ref.id || other.ref.name == ref.name) {
                throw std::runtime_error("duplicate scene template id or name: " + file);
            }
        }
        loaded.push_back(LoadedSceneTemplate{std::move(ref), node});
    }
    // Sorted by index, then copied: never std::sort the templates themselves.
    // YAML::Node's assignment does not rebind, it writes through to the node
    // it already refers to (set_ref), so the swaps a sort makes overwrite one
    // template's file with another's. It went unseen while the directory
    // listing (lexical) happened to be id order; "100_..." lists before
    // "1_...", and level_terrain_seed2 then loaded template 102's terrain.
    std::vector<std::size_t> order(loaded.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return loaded[a].ref.id < loaded[b].ref.id;
    });
    std::vector<LoadedSceneTemplate> sorted;
    sorted.reserve(loaded.size());
    for (const std::size_t i : order) sorted.push_back(loaded[i]);
    return sorted;
}

// The catalog root with one scene template laid over it the way a map
// variant is, minus the root's own map selection.
YAML::Node apply_scene_template(
    const YAML::Node& document,
    const std::vector<LoadedSceneTemplate>& templates,
    const std::string& name,
    const std::string& path) {
    const auto chosen = std::find_if(templates.begin(), templates.end(),
        [&](const LoadedSceneTemplate& t) { return t.ref.name == name; });
    if (chosen == templates.end()) {
        throw std::runtime_error("scene template " + name + " does not exist: " + path);
    }
    YAML::Node out(YAML::NodeType::Map);
    for (const auto& entry : document) {
        const std::string key = entry.first.as<std::string>();
        if (key != "map_variant" && key != "map_variants" && key != "scene_template_dir" &&
            key != "start_scene") {
            out[key] = entry.second;
        }
    }
    for (const auto& entry : chosen->file) {
        const std::string key = entry.first.as<std::string>();
        if (key == "id" || key == "name" || key == "level") continue;
        const YAML::Node& lookup = out;
        const YAML::Node existing = lookup[key];
        out[key] = existing ? merge_map_variant_node(existing, entry.second)
                            : YAML::Clone(entry.second);
    }
    return out;
}

// `demo:` on a start scene: what makes a session from it the demo. The player
// template's weapons and inventory are replaced, so joining, reviving and an
// empty loadout pick all give these; unlimited_reserve gives every weapon but
// the destroy_when_empty ones the agents' bottomless 65535. A client loads the same entry as its server, so the
// two agree on all of it. `levels` (applied where the scene templates are
// listed) is what the terminal offers.
void apply_demo_config(
    const YAML::Node& demo,
    const std::string& path,
    std::uint32_t source_kind,
    GameServerGameplayConfig* config) {
    reject_unknown_keys(
        demo, {"weapons", "items", "unlimited_reserve", "levels"}, path, source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    const auto player = std::find_if(
        config->entity_templates.begin(), config->entity_templates.end(),
        [](const EntityTemplateConfig& candidate) { return candidate.name == "player"; });
    if (player == config->entity_templates.end()) {
        throw std::runtime_error("demo needs the player entity template: " + path);
    }
    if (const YAML::Node weapons = demo["weapons"]) {
        // The player's weapons: as many as its weapon container holds.
        if (!weapons.IsSequence() || weapons.size() == 0u ||
            weapons.size() > KERNEL_MAX_WEAPON_SLOTS) {
            throw std::runtime_error(
                "demo.weapons needs 1 to " + std::to_string(KERNEL_MAX_WEAPON_SLOTS) +
                " weapon ids: " + path);
        }
        player->weapon_ids = {};
        for (std::size_t slot = 0; slot < weapons.size(); ++slot) {
            const std::uint32_t id = weapons[slot].as<std::uint32_t>();
            if (id >= config->weapons.configured.size() || !config->weapons.configured[id]) {
                throw std::runtime_error(
                    "demo.weapons names no weapon " + std::to_string(id) + ": " + path);
            }
            player->weapon_ids[slot] = id;
        }
        player->weapon_slot_count = static_cast<std::uint8_t>(weapons.size());
        player->active_weapon_slot = 0u;
    }
    if (const YAML::Node items = demo["items"]) {
        player->inventory_slots.clear();
        for (const YAML::Node& item : items) {
            InventorySlotConfig slot;
            slot.item_template_ref = item["item_template"].as<std::string>();
            slot.quantity = item["quantity"].as<std::uint32_t>();
            player->inventory_slots.push_back(std::move(slot));
        }
    }
    if (demo["unlimited_reserve"] && demo["unlimited_reserve"].as<bool>()) {
        for (std::size_t id = 0; id < config->weapons.definitions.size(); ++id) {
            if (config->weapons.configured[id] &&
                !config->weapons.destroy_when_empty[id]) {
                config->weapons.definitions[id].reserve_magazines = UINT16_MAX;
            }
        }
    }
}

// A scene template's own game_rule: as the director entity template it would
// be in its own file. Parsed by the same code; only that level ever preloads it.
constexpr std::uint32_t kSceneGameRuleDirectorId = 60000u;

YAML::Node scene_game_rule_director(const YAML::Node& document) {
    const YAML::Node graph = document["game_rule"];
    if (!graph) return YAML::Node();
    YAML::Node node(YAML::NodeType::Map);
    node["id"] = kSceneGameRuleDirectorId;
    node["name"] = "scene_game_rule";
    node["entity_type"] = "director";
    node["server_only"] = true;
    node["transform"]["position"]["x"] = 0.0f;
    node["transform"]["position"]["y"] = 0.0f;
    node["transform"]["position"]["z"] = 0.0f;
    node["ai"]["controller"] = "director";
    node["ai"]["profile"] = "game_rule";
    node["ai"]["tick_interval"] = 1;
    node["director"]["kind"] = "game_rule";
    node["director"]["graph"] = graph;
    return node;
}

// `map_variant:` names one of `map_variants:`, whose keys are laid over the
// catalog root before anything else reads it: a mapping merges key by key
// (so a variant's `player: {spawn_position: ...}` keeps the root player's other
// keys), anything else replaces. One catalog then carries every map it can be
// played on and switches between them with one word. `override_name`, when
// set, wins over the file's choice (the recipe cook uses it to always cook
// the terrain variant, whichever one the file plays).
YAML::Node apply_map_variant(
    const YAML::Node& document,
    const std::string& override_name,
    const std::string& path,
    std::uint32_t source_kind) {
    const YAML::Node variants = document["map_variants"];
    const YAML::Node chosen = document["map_variant"];
    if (!variants && !chosen) {
        if (!override_name.empty()) {
            throw std::runtime_error(
                "map variant " + override_name + " requested, but the catalog has no map_variants: " + path);
        }
        return document;
    }
    if (!variants || !variants.IsMap() || variants.size() == 0) {
        throw std::runtime_error("map_variant needs a map_variants mapping: " + path);
    }
    std::string names;
    for (const auto& entry : variants) {
        const std::string name = entry.first.as<std::string>();
        names += (names.empty() ? "" : ", ") + name;
        if (!entry.second.IsMap()) {
            throw std::runtime_error("map_variants " + name + " must be a mapping: " + path);
        }
        // Every variant is checked, not only the one in play, so switching to
        // one does not first reveal that it never loaded.
        reject_unknown_keys(
            entry.second,
            kMapOverlayKeys,
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    }
    if (!chosen && override_name.empty()) {
        throw std::runtime_error("map_variants needs map_variant to pick one of: " + names + ": " + path);
    }
    const std::string name = override_name.empty() ? chosen.as<std::string>() : override_name;
    const YAML::Node variant = variants[name];
    if (!variant) {
        throw std::runtime_error(
            "map_variant " + name + " is not one of map_variants (" + names + "): " + path);
    }
    YAML::Node out(YAML::NodeType::Map);
    for (const auto& entry : document) {
        const std::string key = entry.first.as<std::string>();
        if (key != "map_variant" && key != "map_variants") {
            out[key] = entry.second;
        }
    }
    for (const auto& entry : variant) {
        const std::string key = entry.first.as<std::string>();
        const YAML::Node& lookup = out;
        const YAML::Node existing = lookup[key];
        out[key] = existing ? merge_map_variant_node(existing, entry.second)
                            : YAML::Clone(entry.second);
    }
    return out;
}

// The template a start scene id names, if it can be one.
std::string start_scene_name(
    const std::vector<LoadedSceneTemplate>& templates,
    std::uint32_t id,
    const std::string& path) {
    const auto chosen = std::find_if(templates.begin(), templates.end(),
        [id](const LoadedSceneTemplate& t) { return t.ref.id == id; });
    if (chosen == templates.end()) {
        throw std::runtime_error("start_scene " + std::to_string(id) + " is not a scene template: " + path);
    }
    const YAML::Node terrain = chosen->file["terrain"];
    if (terrain && terrain.IsMap() && terrain["seed"] && terrain["seed"].as<std::int64_t>() < 0) {
        throw std::runtime_error(
            "start_scene " + chosen->ref.name + " is a random terrain (seed -1); a start scene must be "
            "a mesh or a fixed seed, and a random level opens from the camp: " + path);
    }
    return chosen->ref.name;
}

// From catalog_version 20 the map is a scene template (docs/START_SCENE_PLAN.md):
// `start_scene:` names the one slot 0 plays, 0 -- the initial camp -- when it
// is left out, and map variants are gone. Id 0 must exist and is never a
// level. Clients get slot 0 only from the bundle, so the start scene cannot
// be a random (seed -1) terrain: a random level is opened from the camp.
// Returns the start scene's name; empty for a catalog without levels.
std::string resolve_start_scene(
    const YAML::Node& raw,
    const std::vector<LoadedSceneTemplate>& templates,
    const std::string& path) {
    if (raw["map_variant"] || raw["map_variants"]) {
        throw std::runtime_error(
            "map_variant and map_variants are gone in catalog_version 20; "
            "the map is a scene template chosen by start_scene: " + path);
    }
    if (!raw["scene_template_dir"]) {
        if (raw["start_scene"]) {
            throw std::runtime_error("start_scene needs scene_template_dir: " + path);
        }
        return {};
    }
    const auto by_id = [&](std::uint32_t id) {
        return std::find_if(templates.begin(), templates.end(),
            [id](const LoadedSceneTemplate& t) { return t.ref.id == id; });
    };
    const auto camp = by_id(0u);
    if (camp == templates.end()) {
        throw std::runtime_error("scene template 0, the initial camp, is missing: " + path);
    }
    if (camp->ref.is_level) {
        throw std::runtime_error(
            "scene template 0 (" + camp->ref.name + ") is the camp and cannot have a level: block: " + path);
    }
    return start_scene_name(
        templates, raw["start_scene"] ? raw["start_scene"].as<std::uint32_t>() : 0u, path);
}

GameServerGameplayConfig load_gameplay_config_from_catalog_source(
    const GameplayConfigSource& source,
    const std::string& path,
    const std::string& map_variant = {},
    const std::string& scene_template = {},
    std::int32_t start_scene_override = -1) {
    const YAML::Node raw = source.load_yaml(path);
    const std::vector<LoadedSceneTemplate> scene_templates = read_scene_templates(source, raw, path);
    const std::uint32_t raw_version =
        raw["catalog_version"] ? raw["catalog_version"].as<std::uint32_t>() : 0u;
    std::string start_scene;
    if (raw_version >= 20u) {
        start_scene = resolve_start_scene(raw, scene_templates, path);
    } else if (raw["start_scene"]) {
        throw std::runtime_error("start_scene needs catalog_version 20 or later: " + path);
    }
    if (start_scene_override >= 0) {
        // The caller picks slot 0's template (a test, or a server's --scene).
        if (!raw["scene_template_dir"]) {
            throw std::runtime_error("a start scene was asked for, but the catalog has no scene_template_dir: " + path);
        }
        start_scene = start_scene_name(
            scene_templates, static_cast<std::uint32_t>(start_scene_override), path);
    }
    if (!scene_template.empty() || !map_variant.empty()) {
        start_scene.clear();  // asked for a level, or the recipe cook's variant
    }
    const YAML::Node document = !scene_template.empty()
        ? apply_scene_template(raw, scene_templates, scene_template, path)
        : !start_scene.empty()
        ? apply_scene_template(raw, scene_templates, start_scene, path)
        : apply_map_variant(raw, map_variant, path, source.source_kind());
    reject_unknown_keys(
        document,
        {
            "catalog_version",
            "action_template_dir",
            "action_graph_template_dir",
            "status_effect_template_dir",
            "sp_attack_template_dir",
            "reload_action_template",
            "weapon_template_dir",
            "projectile_template_dir",
            "actor_template_dir",
            "entity_template_dir",
            "item_template_dir",
            "collider_template_dir",
            "patrol_template_dir",
            "prop_population_rules",
            "static_collision_scene",
            "skeleton_manifests",
            "skeleton_manifests_dir",
            "player",
            "preload_directors",
            "patrols",
            "patrol_budget",
            "reinforce_budget",
            "agent_budget",
            "navigation_mesh",
            "map",
            "scene_props",
            "scene_items",
            "player_barriers",
            "map_edge_barrier",
            "level_gate",
            "agent_routes",
            "agent_commands",
            "terrain",
            "stamp_template_dir",
            "scene_template_dir",
            "biome_template_dir",
            "game_rule",
            "objective",
            "nests",
            "demo",
        },
        path,
        source.source_kind(),
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    if (document["player"]) {
        reject_unknown_keys(
            document["player"],
            {"actor_template", "entity_template", "fall_death_height", "respawn",
             "spawn_position"},
            path,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (document["player"]["respawn"]) {
            reject_unknown_keys(
                document["player"]["respawn"],
                {"delay_seconds", "height_offset", "invulnerable_seconds",
                 "team_revive_times", "revives_per_player", "max_team_revives"},
                path,
                source.source_kind(),
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        }
    }
    if (document["enemy"]) {
        reject_unknown_keys(
            document["enemy"],
            {
                "actor_template",
                "entity_template",
                "spawn_count",
                "spawn_radius",
                "spawn_seed",
                "spawn_position",
            },
            path,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    }
    if (document["static_collision_scene"]) {
        reject_unknown_keys(
            document["static_collision_scene"],
            {"entry_path", "scene_id", "collider_id", "collision_layer"},
            path,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    }
    const std::uint32_t catalog_version =
        document["catalog_version"] ? document["catalog_version"].as<std::uint32_t>()
                                    : 1u;
    // 20 made the map a scene template: start_scene picks slot 0's (0, the
    // initial camp, by default), map_variant / map_variants are refused, and
    // a template id may be 0 (docs/START_SCENE_PLAN.md).
    // 19 moved scene templates into scene_template_dir, one file per level
    // (read above; a catalog with them must say 19, so an older loader stops
    // on the version rather than an unknown key).
    // 18 added inline scene_templates, since replaced.
    // 17 added map_variant / map_variants (applied above, before this check
    // sees the root). 11 added the optional skeleton.colliders block. 10 replaced the
    // skeleton_manifests list with skeleton_manifests_dir. 8, 9 and 10 stay
    // loadable because nothing else about them changed; a catalog that still
    // carries the old key is caught below with a migration message rather than
    // a bare unknown-key error. The bump exists because this loader rejects
    // unknown keys, so a catalog carrying colliders would otherwise fail
    // an older kernel with a bare field error instead of a version one.
    if (catalog_version != 8u && catalog_version != 9u &&
        catalog_version != 10u && catalog_version != 11u &&
        catalog_version != 12u && catalog_version != 13u &&
        catalog_version != 14u && catalog_version != 15u &&
        catalog_version != 16u && catalog_version != 17u &&
        catalog_version != 18u && catalog_version != 19u &&
        catalog_version != 20u && catalog_version != 21u) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_UNSUPPORTED_CATALOG_VERSION,
            "unsupported catalog_version: " + std::to_string(catalog_version),
            path,
            "catalog_version",
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG,
            0,
            0,
            yaml_line(document["catalog_version"]),
            yaml_column(document["catalog_version"]));
    }
    if (document["scene_template_dir"] && catalog_version < 19u) {
        throw std::runtime_error(
            "scene_template_dir needs catalog_version 19 or later: " + path);
    }
    if (!document["weapon_template_dir"] || !document["projectile_template_dir"] ||
        !document["collider_template_dir"]) {
        throw std::runtime_error(
            "gameplay catalog requires weapon_template_dir and "
            "projectile_template_dir and collider_template_dir: " +
            path);
    }

    const std::string base_path = source.parent_path(path);
    const std::string weapon_template_dir =
        source.resolve_path(base_path, document["weapon_template_dir"]);
    GameServerGameplayConfig config;
    if (document["skeleton_manifests"]) {
        throw DataLoadError(
            KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_YAML,
            "skeleton_manifests was replaced by skeleton_manifests_dir in "
            "catalog_version 10: point it at the directory holding the "
            "*.skeleton_manifest.json files instead of listing them",
            path,
            "skeleton_manifests",
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG,
            0,
            0,
            yaml_line(document["skeleton_manifests"]),
            yaml_column(document["skeleton_manifests"]));
    }
    if (document["skeleton_manifests_dir"]) {
        config.skeleton_assets = load_skeleton_assets_from_directory(
            source,
            base_path,
            document["skeleton_manifests_dir"]);
    }
    if (const YAML::Node commands = document["agent_commands"]) {
        reject_unknown_keys(
            commands, {"peer_cooldown_ticks"}, path, source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG, 0u);
        if (commands["peer_cooldown_ticks"]) {
            config.agent_command_peer_cooldown_ticks =
                commands["peer_cooldown_ticks"].as<std::uint32_t>();
        }
    }
    if (const YAML::Node routes = document["agent_routes"]) {
        if (!routes.IsSequence()) {
            throw std::runtime_error("agent_routes must be a sequence: " + path);
        }
        for (const YAML::Node& node : routes) {
            reject_unknown_keys(
                node, {"id", "name", "waypoints"}, path, source.source_kind(),
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG, 0u);
            if (!node["id"] || !node["name"] || !node["waypoints"]) {
                throw std::runtime_error(
                    "agent_routes entry requires id, name and waypoints: " + path);
            }
            AgentRouteConfig route;
            const std::uint32_t id = node["id"].as<std::uint32_t>();
            route.name = node["name"].as<std::string>();
            // Zero is "no route" on the wire.
            if (id == 0u || id > UINT16_MAX) {
                throw std::runtime_error(
                    "agent_routes " + route.name + " id must be 1..65535");
            }
            route.id = static_cast<std::uint16_t>(id);
            const YAML::Node waypoints = node["waypoints"];
            if (!waypoints.IsSequence() || waypoints.size() < 2u) {
                throw std::runtime_error(
                    "agent_routes " + route.name + " needs at least two waypoints");
            }
            for (const YAML::Node& waypoint : waypoints) {
                const KernelVec3 point = vec3_from_yaml(waypoint);
                if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
                    !std::isfinite(point.z)) {
                    throw std::runtime_error(
                        "agent_routes " + route.name + " has an invalid waypoint");
                }
                route.waypoints.push_back(point);
            }
            for (const AgentRouteConfig& other : config.agent_routes) {
                if (other.id == route.id || other.name == route.name) {
                    throw std::runtime_error(
                        "agent_routes id and name must be unique: " + route.name);
                }
            }
            config.agent_routes.push_back(std::move(route));
        }
    }
    if (document["prop_population_rules"]) {
        config.prop_population_rules = prop_population_rules_from_yaml(
            document["prop_population_rules"],
            path,
            source.source_kind());
    }
    if (document["navigation_mesh"]) {
        const YAML::Node navigation = document["navigation_mesh"];
        reject_unknown_keys(
            navigation,
            {"entry_path"},
            path,
            source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!navigation["entry_path"]) {
            throw std::runtime_error(
                "navigation_mesh requires entry_path: " + path);
        }
        // Path only, the way static_collision_scene does it. The bytes are a
        // generated artifact that exists in the bundle and not in the source
        // tree, so reading them here would make every filesystem catalog load
        // fail on an asset that was never meant to be there.
        config.navigation_mesh.entry_path =
            navigation["entry_path"].as<std::string>();
    }
    if (document["map"]) {
        config.map = map_config_from_yaml(
            document["map"], path, source.source_kind());
    }
    if (document["static_collision_scene"]) {
        const YAML::Node scene = document["static_collision_scene"];
        // With `terrain:` the composed heightfield is the scene, so it names
        // ids and a layer but no mesh; without, a mesh is required.
        const bool terrain = static_cast<bool>(document["terrain"]);
        if (terrain && scene["entry_path"]) {
            throw std::runtime_error(
                "static_collision_scene names no entry_path with terrain: "
                "the generated heightfield is the scene: " +
                path);
        }
        if ((!terrain && !scene["entry_path"]) || !scene["scene_id"] ||
            !scene["collider_id"] || !scene["collision_layer"]) {
            throw std::runtime_error(
                "static_collision_scene requires entry_path, scene_id, "
                "collider_id, and collision_layer: " +
                path);
        }
        if (!terrain) {
            config.static_collision_scene.entry_path =
                scene["entry_path"].as<std::string>();
        }
        config.static_collision_scene.scene_id =
            scene["scene_id"].as<std::uint32_t>();
        config.static_collision_scene.collider_id =
            scene["collider_id"].as<std::uint32_t>();
        config.static_collision_scene.collision_layer =
            scene["collision_layer"].as<std::uint32_t>();
    }
    if (document["terrain"]) {
        config.terrain = terrain_catalog_from_yaml(source, base_path, document, path);
        if (!document["static_collision_scene"]) {
            throw std::runtime_error(
                "terrain needs static_collision_scene (scene_id, collider_id, "
                "collision_layer) for its heightfield: " +
                path);
        }
        if (document["navigation_mesh"]) {
            throw std::runtime_error(
                "navigation_mesh and terrain are exclusive: a generated map's "
                "navmesh is baked from it: " +
                path);
        }
        // playable_bounds follows the map unless authored, and an authored one
        // has to fit inside it. The map is centred on the world origin.
        // From integer mm, so a 216 m map is exactly +-108 m.
        const float half_x = static_cast<float>(config.terrain.base.cells_x * 300 / 2 / 1000.0 - config.terrain.playable_margin_meters);
        const float half_z = static_cast<float>(config.terrain.base.cells_z * 300 / 2 / 1000.0 - config.terrain.playable_margin_meters);
        if (half_x <= 0.0f || half_z <= 0.0f) {
            throw std::runtime_error("terrain playable_margin leaves no map: " + path);
        }
        PlayableBoundsConfig& bounds = config.map.playable_bounds;
        if (!bounds.authored) {
            bounds = PlayableBoundsConfig{true, -half_x, -half_z, half_x, half_z};
        } else if (bounds.min_x < -half_x || bounds.min_z < -half_z || bounds.max_x > half_x || bounds.max_z > half_z) {
            throw std::runtime_error(
                "map playable_bounds reaches outside the terrain: " + path);
        }
    } else if (document["stamp_template_dir"]) {
        throw std::runtime_error("stamp_template_dir is only read with terrain: " + path);
    }
    if (document["action_template_dir"]) {
        const std::string action_template_dir =
            source.resolve_path(base_path, document["action_template_dir"]);
        config.action_templates =
            load_action_templates_from_source(source, action_template_dir);
    }
    if (!document["reload_action_template"]) {
        throw std::runtime_error(
            "gameplay catalog requires reload_action_template: " + path);
    }
    ActionTemplateConfig reload_action = action_template_from_yaml(
        document["reload_action_template"],
        path,
        source.source_kind());
    config.action_templates.push_back(reload_action);
    config.weapons = load_weapon_catalog_from_source(source, weapon_template_dir);
    apply_default_non_weapon_config(&config);
    config.weapons.catalog_version = catalog_version;

    const std::string collider_template_dir =
        source.resolve_path(base_path, document["collider_template_dir"]);
    config.colliders =
        load_collider_catalog_from_source(source, collider_template_dir);
    const std::string projectile_template_dir =
        source.resolve_path(base_path, document["projectile_template_dir"]);
    if (document["action_graph_template_dir"]) {
        const std::string action_graph_template_dir =
            source.resolve_path(base_path, document["action_graph_template_dir"]);
        config.action_graph_templates = load_action_graph_templates_from_source(
            source, action_graph_template_dir);
    }
    if (document["status_effect_template_dir"]) {
        const std::string status_effect_template_dir =
            source.resolve_path(base_path, document["status_effect_template_dir"]);
        config.status_effect_templates =
            load_status_effect_templates_from_source(
                source, status_effect_template_dir);
    }
    config.projectile_templates = load_projectile_templates_from_source(
        source,
        projectile_template_dir,
        config.colliders,
        config.action_graph_templates,
        &config.status_effect_templates);
    apply_weapon_template_references(
        source,
        weapon_template_dir,
        config.colliders,
        &config.projectile_templates,
        config.action_templates,
        &config.weapons);
    // Only where the weapon named none of its own. This used to overwrite every
    // weapon unconditionally, which is why a per-weapon reload had nowhere to
    // live and `reload_ticks` sat in the templates doing nothing.
    for (std::size_t id = 0; id < config.weapons.definitions.size(); ++id) {
        if (config.weapons.configured[id] &&
            config.weapons.definitions[id].reload_action_template_id == 0u) {
            config.weapons.definitions[id].reload_action_template_id =
                reload_action.definition.action_template_id;
        }
    }

    if (document["entity_template_dir"]) {
        const std::string entity_template_dir =
            source.resolve_path(base_path, document["entity_template_dir"]);
        config.entity_templates = load_entity_templates_from_source(
            source,
            entity_template_dir,
            config.weapons,
            config.colliders,
            config.projectile_templates,
            config.prop_population_rules,
            config.skeleton_assets,
            scene_game_rule_director(document));
        config.actor_templates =
            actor_templates_from_entity_templates(config.entity_templates);
        resolve_projectile_entity_spawns(
            config.entity_templates, &config.projectile_templates);
    } else if (document["actor_template_dir"]) {
        const std::string actor_template_dir =
            source.resolve_path(base_path, document["actor_template_dir"]);
        config.actor_templates = load_actor_templates_from_source(
            source,
            actor_template_dir,
            config.weapons,
            config.colliders,
            config.skeleton_assets);
        config.entity_templates = config.actor_templates;
    } else {
        apply_default_actor_templates(&config);
    }

    if (document["item_template_dir"]) {
        const std::string item_template_dir =
            source.resolve_path(base_path, document["item_template_dir"]);
        config.item_templates = load_item_templates_from_source(
            source,
            item_template_dir,
            config.entity_templates,
            config.projectile_templates);
    }
    if (document["demo"]) {
        apply_demo_config(document["demo"], path, source.source_kind(), &config);
    }
    resolve_inventory_item_template_references(
        config.item_templates, &config.entity_templates);
    resolve_weapon_item_templates(config.weapons, &config.item_templates);
    if (document["sp_attack_template_dir"]) {
        config.sp_attack_templates = load_sp_attack_templates_from_source(
            source, source.resolve_path(base_path, document["sp_attack_template_dir"]));
    }
    resolve_agent_skills(&config);
    resolve_boss_phases(&config);
    resolve_riding(&config);
    resolve_terminals_and_targets(&config);
    config.actor_templates =
        actor_templates_from_entity_templates(config.entity_templates);

    apply_catalog_player_config(document, &config);
    resolve_stamp_content_templates(&config);
    apply_catalog_scene_props_config(
        document, &config, path, source.source_kind());
    apply_catalog_director_preload_config(document, &config);
    apply_catalog_patrol_config(source, base_path, document, &config, path);
    if (document["game_rule"]) {
        config.preload_director_template_ids.push_back(kSceneGameRuleDirectorId);
    }
    apply_catalog_world_rule_config(&config);
    apply_catalog_population_budget_config(
        document, &config, path, source.source_kind());
    apply_catalog_spawner_config(&config, path, source.source_kind());
    for (const LoadedSceneTemplate& loaded : scene_templates) {
        config.scene_templates.push_back(loaded.ref);
    }
    if (document["demo"] && document["demo"]["levels"]) {
        const auto levels = document["demo"]["levels"].as<std::vector<std::string>>();
        for (const std::string& name : levels) {
            if (std::none_of(config.scene_templates.begin(), config.scene_templates.end(),
                    [&](const SceneTemplateRef& ref) { return ref.is_level && ref.name == name; })) {
                throw std::runtime_error("demo.levels names no level " + name + ": " + path);
            }
        }
        for (SceneTemplateRef& ref : config.scene_templates) {
            ref.is_level = ref.is_level &&
                std::find(levels.begin(), levels.end(), ref.name) != levels.end();
        }
    }
    if (const YAML::Node objective = document["objective"]) {
        reject_unknown_keys(
            objective, {"defeat_enemies"}, path, source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        const std::uint32_t defeat = objective["defeat_enemies"]
            ? objective["defeat_enemies"].as<std::uint32_t>() : 0u;
        if (defeat == 0u || defeat > 0xffffu) {
            throw std::runtime_error("objective.defeat_enemies must be 1..65535: " + path);
        }
        config.objective.defeat_enemies = defeat;
    }
    if (const YAML::Node nests = document["nests"]) {
        reject_unknown_keys(
            nests, {"entity_template", "max_count"}, path, source.source_kind(),
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!nests["entity_template"] || !nests["max_count"]) {
            throw std::runtime_error("nests needs entity_template and max_count: " + path);
        }
        config.level_nests.entity_template_id =
            entity_template_ref_from_yaml(nests["entity_template"], config.entity_templates);
        config.level_nests.max_count = nests["max_count"].as<std::uint32_t>();
        if (config.level_nests.max_count == 0u) {
            throw std::runtime_error("nests.max_count must be at least 1: " + path);
        }
    }
    if (!scene_template.empty()) {
        // A level's revive pool scales with its party unless the level names a
        // fixed one; the root's -1 does not count as naming one.
        const auto chosen = std::find_if(scene_templates.begin(), scene_templates.end(),
            [&](const LoadedSceneTemplate& t) { return t.ref.name == scene_template; });
        const YAML::Node file_player = chosen->file["player"];
        const YAML::Node file_respawn = file_player ? file_player["respawn"] : YAML::Node();
        PlayerRespawnConfig& respawn = config.player.respawn;
        if (file_respawn && file_respawn.IsMap() && file_respawn["team_revive_times"]) {
            respawn.revives_per_player = 0;
            respawn.max_team_revives = 0;
        } else {
            if (respawn.revives_per_player == 0) respawn.revives_per_player = 5;
            if (respawn.max_team_revives == 0) respawn.max_team_revives = 20;
        }
    }
    config.scene_template = scene_template;
    config.start_scene = start_scene;

    const std::vector<std::string> errors = validate_gameplay_config(config);
    if (!errors.empty()) {
        throw std::runtime_error(errors.front());
    }
    config.weapons.catalog_hash = compute_gameplay_catalog_hash(config);
    return config;
}

// ai.skills resolved against the loadout and the sp_attack templates (AI plan
// P4), into the fields the controllers read: the weapon a sentry fires, the
// leap and the charge. A chaser draws between its weapon skills at runtime
// (P4b); a sentry, which has nothing to draw by, carries exactly one with no
// range. At most one leap and one charge, and the leap swings one of the
// agent's own weapons. sentry.weapon_id is the first weapon skill, and
// chase.attack_range_meters the reach from the stop distance -- what the
// existing hold-band check needs.
// boss_phases names (W5b): statuses, items, units and the door, to ids.
void resolve_boss_phases(GameServerGameplayConfig* config) {
    std::unordered_map<std::string, std::pair<std::uint32_t, std::uint32_t>> shared_groups;
    for (EntityTemplateConfig& boss : config->entity_templates) {
        BossPhasesConfig& phases = boss.boss_phases;
        if (!phases.any()) continue;
        const auto fail = [&](const std::string& what) {
            throw std::runtime_error("boss_phases " + what + ": " + boss.name);
        };
        const auto status_named = [&](const std::string& name) {
            const auto status = std::find_if(
                config->status_effect_templates.begin(), config->status_effect_templates.end(),
                [&](const StatusEffectTemplateConfig& candidate) {
                    return candidate.name == name;
                });
            if (status == config->status_effect_templates.end()) {
                fail("names an unknown status: " + name);
            }
            return status->status_effect_id;
        };
        if (boss.skills.empty()) fail("belong to an agent with ai.skills");
        phases.hold_status_id = status_named(phases.hold_status_ref);
        bool any_portals = false;
        for (BossPhaseStepConfig& step : phases.steps) {
            if (!step.status_ref.empty()) step.status_id = status_named(step.status_ref);
            if (!step.gate_ref.empty()) step.gate_status_id = status_named(step.gate_ref);
            if (!step.item_ref.empty()) {
                const auto item = std::find_if(
                    config->item_templates.begin(), config->item_templates.end(),
                    [&](const ItemTemplateConfig& candidate) {
                        return candidate.name == step.item_ref;
                    });
                if (item == config->item_templates.end() ||
                    (item->definition.capability_flags & KernelItemCapability_Consumable) == 0u) {
                    fail("names an unknown or unusable item: " + step.item_ref);
                }
                step.item_template_id = item->definition.item_template_id;
            }
            for (BossPortalUnitConfig& unit : step.portals.units) {
                unit.entity_template_id = entity_template_ref_from_yaml(
                    YAML::Node(unit.entity_template_ref), config->entity_templates);
            }
            any_portals = any_portals || step.portals.any();
            if (!step.shared_group.empty()) {
                const auto [rule, inserted] = shared_groups.emplace(
                    step.shared_group,
                    std::make_pair(step.shared_max_active, step.shared_cooldown_ticks));
                if (!inserted && rule->second != std::make_pair(
                        step.shared_max_active, step.shared_cooldown_ticks)) {
                    fail("shares group " + step.shared_group + " with another rule");
                }
            }
        }
        if (any_portals) {
            if (phases.portal_ref.empty()) fail("open portals but name no portal");
            phases.portal_template_id = entity_template_ref_from_yaml(
                YAML::Node(phases.portal_ref), config->entity_templates);
        }
        if (!phases.opening_status_ref.empty()) {
            phases.opening_status_id = status_named(phases.opening_status_ref);
        }
        const auto carried = boss.weapon_ids.begin() + boss.weapon_slot_count;
        for (const std::uint32_t weapon : phases.quiet_weapon_ids) {
            if (std::find(boss.weapon_ids.begin(), carried, weapon) == carried) {
                fail("quiet_weapons names a weapon it does not carry: " +
                     std::to_string(weapon));
            }
        }
        for (const std::uint32_t weapon : phases.opening_weapon_ids) {
            if (std::find(boss.weapon_ids.begin(), carried, weapon) == carried) {
                fail("opening names a weapon it does not carry: " + std::to_string(weapon));
            }
        }
    }
}

// actor `riding:`: the mount and the two statuses, to ids.
void resolve_riding(GameServerGameplayConfig* config) {
    for (EntityTemplateConfig& rider : config->entity_templates) {
        AgentRidingConfig& riding = rider.riding;
        if (!riding.any()) continue;
        const auto fail = [&](const std::string& what) {
            throw std::runtime_error("actor riding " + what + ": " + rider.name);
        };
        const auto status_named = [&](const std::string& name) {
            for (const StatusEffectTemplateConfig& status : config->status_effect_templates) {
                if (status.name == name) return status.status_effect_id;
            }
            fail("names an unknown status: " + name);
            return 0u;
        };
        const auto chases = [](const EntityTemplateConfig& agent) {
            return agent.default_controller_role != AgentControllerRole::kNone &&
                agent.default_controller_role != AgentControllerRole::kSentry;
        };
        riding.rider_status_id = status_named(riding.rider_status_ref);
        riding.mount_status_id = status_named(riding.mount_status_ref);
        riding.mount_template_id = entity_template_ref_from_yaml(
            YAML::Node(riding.mount_ref), config->entity_templates);
        const auto mount = std::find_if(
            config->entity_templates.begin(), config->entity_templates.end(),
            [&](const EntityTemplateConfig& candidate) {
                return candidate.actor_template_id == riding.mount_template_id;
            });
        if (!mount->has_seat) fail("names a mount without a seat: " + riding.mount_ref);
        if (!chases(rider) || !chases(*mount)) {
            fail("takes two agents that walk, neither a sentry");
        }
        if (rider.vision.camp != mount->vision.camp) {
            fail("names a mount of another camp: " + riding.mount_ref);
        }
        if (riding.summon_weapon_id != 0u &&
            std::none_of(rider.skills.begin(), rider.skills.end(), [&](const AgentSkillConfig& skill) {
                return skill.type == AgentSkillType::kWeapon &&
                    skill.weapon_id == riding.summon_weapon_id;
            })) {
            fail("summon_weapon is none of its skills: " + std::to_string(riding.summon_weapon_id));
        }
    }
}

void resolve_terminals_and_targets(GameServerGameplayConfig* config) {
    for (EntityTemplateConfig& owner : config->entity_templates) {
        if (TrainingTargetConfig& target = owner.training_target; target.any()) {
            for (const StatusEffectTemplateConfig& status : config->status_effect_templates) {
                if (status.name == target.status_ref) target.status_id = status.status_effect_id;
            }
            if (target.status_id == 0u) {
                throw std::runtime_error(
                    "training_target names an unknown status " + target.status_ref + ": " + owner.name);
            }
        }
        const std::string where = owner.name + " terminal_menu";
        for (TerminalCategoryConfig& category : owner.terminal_menu.categories) {
            for (TerminalEntryConfig& entry : category.entries) {
                if (!entry.item_template_ref.empty()) {
                    for (const ItemTemplateConfig& item : config->item_templates) {
                        if (item.name == entry.item_template_ref) {
                            entry.item_template_id = item.definition.item_template_id;
                        }
                    }
                    if (entry.item_template_id == 0u) {
                        throw std::runtime_error(
                            where + " names an unknown item: " + entry.item_template_ref);
                    }
                }
                for (TerminalUnitConfig& unit : entry.units) {
                    unit.entity_template_id = entity_template_ref_from_yaml(
                        YAML::Node(unit.entity_template_ref), config->entity_templates);
                    unit.mount_template_id = spawn_mount_id(
                        unit.mount_ref, unit.entity_template_id, config->entity_templates, where);
                    const auto agent = std::find_if(
                        config->entity_templates.begin(), config->entity_templates.end(),
                        [&](const EntityTemplateConfig& candidate) {
                            return candidate.actor_template_id == unit.entity_template_id;
                        });
                    if (agent->actor_type != kActorTypeAgent ||
                        agent->vision.camp != KernelAgentCamp_EnemySide) {
                        throw std::runtime_error(
                            where + " squads are of enemy agents, not " + unit.entity_template_ref);
                    }
                }
            }
        }
    }
}

void resolve_agent_skills(GameServerGameplayConfig* config) {
    std::unordered_map<std::string, std::pair<std::uint32_t, std::uint32_t>>
        shared_skill_groups;
    for (EntityTemplateConfig& agent : config->entity_templates) {
        const auto fail = [&](const std::string& what) {
            throw std::runtime_error("actor template ai.skills " + what + ": " + agent.name);
        };
        if (agent.default_controller_role == AgentControllerRole::kNone) {
            if (!agent.skills.empty()) {
                fail("on a template with no agent ai");
            }
            continue;
        }
        if (agent.skills.empty()) {
            fail("are required (AI plan P4)");
        }
        const bool sentry = agent.default_controller_role == AgentControllerRole::kSentry;
        const AgentSkillConfig* weapon = nullptr;
        std::vector<std::uint32_t> weapon_ids;
        bool leap = false;
        bool charge = false;
        AgentLeapTuning leap_tuning = agent.chaser.leap;
        AgentChargeTuning charge_tuning = agent.chaser.charge;
        std::uint32_t leap_weapon_id = 0;
        for (AgentSkillConfig& skill : agent.skills) {
            const auto status_named = [&](const std::string& name) {
                const auto status = std::find_if(
                    config->status_effect_templates.begin(),
                    config->status_effect_templates.end(),
                    [&](const StatusEffectTemplateConfig& candidate) {
                        return candidate.name == name;
                    });
                if (status == config->status_effect_templates.end()) {
                    fail("name an unknown status: " + name);
                }
                return status->status_effect_id;
            };
            if (!skill.when.missing_status_ref.empty()) {
                skill.when.missing_status_id = status_named(skill.when.missing_status_ref);
            }
            if (!skill.when.status_ref.empty()) {
                skill.when.status_id = status_named(skill.when.status_ref);
            }
            if (!skill.when.shared_group.empty()) {
                // One group, one rule: two templates sharing a group must
                // agree on what it allows.
                const auto [rule, inserted] = shared_skill_groups.emplace(
                    skill.when.shared_group,
                    std::make_pair(skill.when.shared_max_active, skill.when.shared_cooldown_ticks));
                if (!inserted && rule->second != std::make_pair(
                        skill.when.shared_max_active, skill.when.shared_cooldown_ticks)) {
                    fail("share skill group " + skill.when.shared_group +
                         " with a different max_active or cooldown_ticks");
                }
            }
            if (skill.type == AgentSkillType::kItem) {
                const auto item = std::find_if(
                    config->item_templates.begin(), config->item_templates.end(),
                    [&](const ItemTemplateConfig& candidate) {
                        return candidate.name == skill.item_ref;
                    });
                if (item == config->item_templates.end()) {
                    fail("name an unknown item: " + skill.item_ref);
                }
                if ((item->definition.capability_flags & KernelItemCapability_Consumable) == 0u ||
                    item->definition.is_weapon != 0u) {
                    fail("name item " + skill.item_ref + ", which cannot be used: it is not "
                         "consumable, or it is a weapon");
                }
                skill.item_template_id = item->definition.item_template_id;
                continue;
            }
            if (skill.type == AgentSkillType::kWeapon) {
                if (weapon != nullptr && sentry) {
                    fail("give a sentry more than one weapon: it has nothing to choose by");
                }
                if (weapon == nullptr) {
                    weapon = &skill;
                }
                weapon_ids.push_back(skill.weapon_id);
                if (skill.weapon_id > UINT8_MAX ||
                    !actor_template_has_weapon(agent, static_cast<std::uint8_t>(skill.weapon_id))) {
                    fail("name weapon " + std::to_string(skill.weapon_id) +
                         ", which is not in weapon_slots");
                }
                if (sentry && (skill.range_min_meters > 0.0f || skill.range_max_meters > 0.0f ||
                               skill.cooldown_ticks != 0u)) {
                    fail("give a sentry's weapon a range or cooldown: a sentry fires at "
                         "whatever it sees");
                }
                if (skill.turn_lock_ticks > weapon_commit_offset_ticks(
                        *config, static_cast<std::uint16_t>(skill.weapon_id))) {
                    fail("lock weapon " + std::to_string(skill.weapon_id) +
                         "'s turn for longer than its wind-up");
                }
                continue;
            }
            if (sentry) {
                fail("give a sentry an sp_attack: it does not move");
            }
            const auto found = std::find_if(
                config->sp_attack_templates.begin(), config->sp_attack_templates.end(),
                [&](const SpAttackTemplateConfig& candidate) {
                    return candidate.name == skill.sp_attack_ref;
                });
            if (found == config->sp_attack_templates.end()) {
                fail("name an unknown sp_attack: " + skill.sp_attack_ref);
            }
            if (!(skill.range_max_meters > 0.0f)) {
                fail("give sp_attack " + skill.sp_attack_ref + " no range: it needs a band");
            }
            // Nothing arms or counts an sp_attack, and a leap reads no state or
            // status: refused here rather than read past.
            if (skill.when.has_event() || skill.when.once || !skill.when.shared_group.empty() ||
                (found->kind == SpAttackKind::kLeap && skill.when.has_continuous())) {
                fail("give sp_attack " + skill.sp_attack_ref + " a condition it does not "
                     "honour: a charge takes when.state, hp_below, status and "
                     "missing_status, a leap only its range");
            }
            if (found->kind == SpAttackKind::kLeap) {
                if (leap) fail("name more than one leap");
                leap = true;
                leap_tuning = found->leap;
                leap_tuning.min_distance_meters = skill.range_min_meters;
                leap_tuning.max_distance_meters = skill.range_max_meters;
                leap_tuning.cooldown_ticks = skill.cooldown_ticks;
                leap_tuning.cooldown_max_ticks = skill.cooldown_max_ticks;
                leap_tuning.on_landing_weapon_id = found->on_landing_weapon_id;
                leap_weapon_id = found->on_landing_weapon_id;
            } else {
                if (charge) fail("name more than one charge");
                charge = true;
                charge_tuning = found->charge;
                charge_tuning.min_distance_meters = skill.range_min_meters;
                charge_tuning.max_distance_meters = skill.range_max_meters;
                charge_tuning.cooldown_ticks = skill.cooldown_ticks;
                charge_tuning.cooldown_max_ticks = skill.cooldown_max_ticks;
                charge_tuning.when = skill.when;
                if (!config->weapons.configured[charge_tuning.weapon_id]) {
                    fail("charge " + skill.sp_attack_ref + " has an unknown contact_weapon");
                }
            }
        }
        // A charge is enough: what it strikes with is the weapon it carries.
        if (weapon == nullptr) {
            if (!charge) fail("need a weapon or a charge");
            if (!actor_template_has_weapon(agent, charge_tuning.weapon_id)) {
                fail("have only a charge, whose contact_weapon is not in weapon_slots");
            }
        }
        // The swing that lands with a leap is one of the agent's own weapons.
        if (leap && std::find(weapon_ids.begin(), weapon_ids.end(), leap_weapon_id) ==
                        weapon_ids.end()) {
            fail("leap on_landing.weapon must be one of the agent's weapon skills");
        }
        // ...and it commits on the landing tick: the swing starts the tick
        // after the controller asks for it, so the ask leads the landing by
        // the swing's commit offset plus one (gingerbread_leap_test).
        if (leap && leap_weapon_id <= UINT8_MAX &&
            config->weapons.configured[leap_weapon_id]) {
            const std::uint32_t fire_action =
                config->weapons.definitions[leap_weapon_id].fire_action_template_id;
            for (const ActionTemplateConfig& action : config->action_templates) {
                if (action.definition.action_template_id == fire_action &&
                    leap_tuning.attack_lead_ticks !=
                        action.definition.commit_offset_ticks + 1u) {
                    fail("leap on_landing.lead_ticks (" +
                         std::to_string(leap_tuning.attack_lead_ticks) +
                         ") must be the swing's commit_offset_ticks plus one (" +
                         std::to_string(action.definition.commit_offset_ticks + 1u) +
                         ") so it commits on the landing tick");
                }
            }
        }
        // Nothing starts on a target the agent cannot see: a band that begins
        // past its vision cone is never used, and a leap or charge only
        // starts on a target in sight, so one reaching past the cone has a
        // dead stretch.
        float vision_reach = 0.0f;
        for (const ColliderTemplateConfig& collider : config->colliders.templates) {
            if (collider.definition.template_id == agent.vision.vision_collider_template_id) {
                vision_reach = collider.definition.shape_params.x;
            }
        }
        if (!sentry && vision_reach > 0.0f) {
            for (const AgentSkillConfig& skill : agent.skills) {
                if (skill.type == AgentSkillType::kItem) continue;
                if (skill.range_min_meters >= vision_reach) {
                    fail("give a skill a band starting at " +
                         std::to_string(skill.range_min_meters) + " m, past its " +
                         std::to_string(vision_reach) + " m vision: it is never in sight");
                }
                if (skill.type == AgentSkillType::kSpAttack &&
                    skill.range_max_meters > vision_reach) {
                    fail("let sp_attack " + skill.sp_attack_ref + " reach " +
                         std::to_string(skill.range_max_meters) + " m, past its " +
                         std::to_string(vision_reach) + " m vision: it only starts on a "
                         "target it sees");
                }
            }
        }
        // AI sprint (docs/SLIP_SPRINT_STAMINA_PLAN.md §5): a chaser closing in,
        // or a turn_and_run running off. Only on the ground and on two
        // character legs: a hover has no gaits, and a legged walker's speed is
        // bound to its swing timing, so neither sprints in this version.
        const auto refuse_sprint = [&](const std::string& what) {
            throw std::runtime_error("actor template ai.locomotion " + what + ": " + agent.name);
        };
        if (agent.chaser.sprint_beyond_meters != 0.0f || agent.chaser.retreat.sprint) {
            if (sentry) refuse_sprint("sprints: a sentry does not move");
            if (agent.movement_sprint_speed_meters_per_second <= 0.0f) {
                refuse_sprint("sprints without movement.sprint");
            }
            if (agent.skeleton.locomotion_type == "procedural_legged") {
                refuse_sprint("sprints on a legged template: its speed is bound to its swing timing");
            }
            if (agent.movement_controller_type == KernelMovementControllerType_Hover) {
                refuse_sprint("sprints on a hover template: it has no gaits");
            }
        }
        if (agent.chaser.sprint_beyond_meters != 0.0f &&
            !(agent.chaser.sprint_beyond_meters > agent.chaser.resume_distance_meters)) {
            refuse_sprint("sprint_beyond_meters must lie past resume_distance_meters, "
                 "or it sprints into its own stop band");
        }
        // A chaser closes to its stop distance and holds; something has to
        // reach from there, or it parks in front of a target it cannot hit.
        float reach = -1.0f;
        if (!sentry) {
            for (const AgentSkillConfig& skill : agent.skills) {
                if (skill.type != AgentSkillType::kWeapon ||
                    skill.range_min_meters > agent.chaser.stop_distance_meters) {
                    continue;
                }
                reach = skill.range_max_meters <= 0.0f || reach == 0.0f
                    ? 0.0f
                    : std::max(reach, skill.range_max_meters);
            }
            // One that orbits stays out there, so a charge that starts from
            // there will do.
            const bool from_orbit = agent.chaser.orbit.enabled && charge &&
                charge_tuning.min_distance_meters <= agent.chaser.orbit.distance_meters &&
                charge_tuning.max_distance_meters >= agent.chaser.orbit.distance_meters;
            if (reach < 0.0f && !from_orbit) {
                fail("leave nothing that reaches from the stop distance (" +
                     std::to_string(agent.chaser.stop_distance_meters) + " m)");
            }
        }
        // Backing off (docs/AI_RANGED_RETREAT_PLAN.md): it has to end up
        // somewhere it holds and shoots from, or it backs off, turns round,
        // closes, and backs off again.
        if (AgentRetreatTuning& retreat = agent.chaser.retreat;
            retreat.trigger_distance_meters != 0.0f) {
            const auto fail = [&](const std::string& what) {
                throw std::runtime_error(
                    "actor template ai.locomotion.retreat " + what + ": " + agent.name);
            };
            if (sentry) {
                fail("on a sentry: it does not move");
            }
            const bool run = retreat.style == AgentRetreatStyle::kTurnAndRun;
            if (agent.skeleton.locomotion_type == "procedural_legged" && !run) {
                fail("on a legged template must be turn_and_run: its body turns to the "
                     "way it walks, so a backpedal turns its back on the target anyway");
            }
            // The furthest any weapon reaches; zero when one is unbounded.
            float weapon_reach = -1.0f;
            for (const AgentSkillConfig& skill : agent.skills) {
                if (skill.type != AgentSkillType::kWeapon) continue;
                weapon_reach = skill.range_max_meters <= 0.0f || weapon_reach == 0.0f
                    ? 0.0f
                    : std::max(weapon_reach, skill.range_max_meters);
            }
            const float resume = agent.chaser.resume_distance_meters;
            if (run) {
                const float trigger = retreat.trigger_distance_meters;
                if (!std::isfinite(trigger) || !(trigger > 0.0f) ||
                    !(trigger < agent.chaser.stop_distance_meters)) {
                    fail("trigger " + std::to_string(trigger) + " m must be above 0 and "
                         "inside the stop distance (" +
                         std::to_string(agent.chaser.stop_distance_meters) + " m)");
                }
                if (!std::isfinite(retreat.input_magnitude) ||
                    !(retreat.input_magnitude > 0.0f) || retreat.input_magnitude > 1.0f ||
                    retreat.run_ticks == 0u) {
                    fail("needs input_magnitude in (0, 1] and run_ticks above 0");
                }
            } else if (retreat.target_distance_meters == 0.0f) {
                retreat.target_distance_meters = weapon_reach > 0.0f
                    ? std::min(0.9f * weapon_reach, resume)
                    : resume;
            }
            // The rest is a backpedal's: the band it backs off through, and that
            // it ends somewhere it can still see and shoot from.
            if (!run) {
                const float trigger = retreat.trigger_distance_meters;
                const float target = retreat.target_distance_meters;
                if (!std::isfinite(trigger) || !std::isfinite(target) ||
                    !std::isfinite(retreat.input_magnitude) || !(trigger > 0.0f) ||
                    !(trigger < agent.chaser.stop_distance_meters) ||
                    !(target >= agent.chaser.stop_distance_meters) || !(target <= resume)) {
                    fail("trigger " + std::to_string(trigger) + " m and target " +
                         std::to_string(target) + " m: they must satisfy trigger < stop (" +
                         std::to_string(agent.chaser.stop_distance_meters) + " m) <= target <= "
                         "resume (" + std::to_string(resume) + " m)");
                }
                if (weapon_reach > 0.0f && target > weapon_reach) {
                    fail("backs off to " + std::to_string(target) + " m, past its furthest "
                         "weapon (" + std::to_string(weapon_reach) + " m)");
                }
                if (vision_reach > 0.0f && target >= vision_reach) {
                    fail("backs off to " + std::to_string(target) + " m, out of its " +
                         std::to_string(vision_reach) + " m vision");
                }
                if (!(retreat.input_magnitude > 0.0f) || retreat.input_magnitude > 1.0f ||
                    retreat.max_ticks == 0u) {
                    fail("needs input_magnitude in (0, 1] and max_ticks above 0");
                }
            }
        }
        agent.sentry.weapon_id = weapon != nullptr
            ? static_cast<std::uint16_t>(weapon->weapon_id)
            : charge_tuning.weapon_id;
        agent.chaser.attack_range_meters = sentry ? 0.0f : std::max(0.0f, reach);
        agent.chaser.leap = leap_tuning;
        agent.chaser.charge = charge_tuning;
    }
}

void apply_default_non_weapon_config(GameServerGameplayConfig* config) {
    config->player = PlayerGameplayDefinition{};
    apply_default_actor_templates(config);
}

KernelPlayerBarrierBox player_barrier_from_yaml(
    const YAML::Node& barrier,
    const std::string& path,
    std::uint32_t source_kind) {
    reject_unknown_keys(
        barrier, {"center", "half_extents", "yaw_degrees"}, path, source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    if (!barrier["center"] || !barrier["half_extents"]) {
        throw std::runtime_error("player barrier needs center and half_extents: " + path);
    }
    KernelPlayerBarrierBox box{};
    box.center = vec3_from_yaml(barrier["center"]);
    box.half_extents = vec3_from_yaml(barrier["half_extents"]);
    const float yaw_degrees =
        barrier["yaw_degrees"] ? barrier["yaw_degrees"].as<float>() : 0.0f;
    box.yaw_radians = yaw_degrees * kDegreesToRadians;
    const auto extent_ok = [](float value) {
        return std::isfinite(value) && value > 0.0f &&
            value <= KERNEL_MAX_PLAYER_BARRIER_HALF_EXTENT;
    };
    if (!finite_vec3_value(box.center) || !std::isfinite(box.yaw_radians) ||
        !extent_ok(box.half_extents.x) || !extent_ok(box.half_extents.y) ||
        !extent_ok(box.half_extents.z)) {
        throw std::runtime_error(
            "player barrier must be finite with half extents in (0, " +
            std::to_string(KERNEL_MAX_PLAYER_BARRIER_HALF_EXTENT) + "]: " + path);
    }
    return box;
}

void apply_catalog_scene_props_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config,
    const std::string& path,
    std::uint32_t source_kind) {
    const YAML::Node props = document["scene_props"];
    if (props && !props.IsSequence()) {
        throw std::runtime_error("scene_props must be a sequence: " + path);
    }
    for (const YAML::Node& prop : props ? props : YAML::Node(YAML::NodeType::Sequence)) {
        reject_unknown_keys(
            prop,
            {"entity_template", "position", "rotation", "grounded"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!prop["entity_template"] || !prop["position"]) {
            throw std::runtime_error(
                "scene prop requires entity_template and position: " + path);
        }
        ScenePropConfig scene_prop;
        scene_prop.entity_template_id = entity_template_ref_from_yaml(
            prop["entity_template"], config->entity_templates);
        scene_prop.position = vec3_from_yaml(prop["position"]);
        if (const YAML::Node rotation = prop["rotation"]) {
            reject_unknown_keys(
                rotation, {"x", "y", "z", "w"}, path, source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
            scene_prop.rotation = rotation_from_yaml(rotation, "scene prop (" + path + ")");
        }
        if (const YAML::Node grounded = prop["grounded"]) {
            scene_prop.grounded = grounded.as<bool>();
        }
        config->scene_props.push_back(scene_prop);
    }
    // Player barriers (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G2).
    if (const YAML::Node barriers = document["player_barriers"]) {
        if (!barriers.IsSequence()) {
            throw std::runtime_error("player_barriers must be a sequence: " + path);
        }
        for (const YAML::Node& barrier : barriers) {
            config->player_barriers.push_back(player_barrier_from_yaml(barrier, path, source_kind));
        }
    }
    if (const YAML::Node edge = document["map_edge_barrier"]) {
        reject_unknown_keys(
            edge, {"enabled", "height", "thickness", "segment", "inset"}, path, source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        MapEdgeBarrierConfig& rule = config->map_edge_barrier;
        // On unless the block says otherwise: `enabled: false` switches the
        // walls off and keeps the rest of the block for switching them back.
        rule.enabled = edge["enabled"] ? edge["enabled"].as<bool>() : true;
        if (edge["height"]) rule.height_meters = edge["height"].as<float>();
        if (edge["thickness"]) rule.thickness_meters = edge["thickness"].as<float>();
        if (edge["segment"]) rule.segment_meters = edge["segment"].as<float>();
        if (edge["inset"]) rule.inset_meters = edge["inset"].as<float>();
        const auto positive = [](float value) { return std::isfinite(value) && value > 0.0f; };
        if (!positive(rule.height_meters) || !positive(rule.thickness_meters) ||
            !positive(rule.segment_meters) || !std::isfinite(rule.inset_meters) ||
            rule.inset_meters < 0.0f) {
            throw std::runtime_error(
                "map_edge_barrier needs positive height, thickness and segment and an "
                "inset of at least 0: " + path);
        }
    }
    if (const YAML::Node gate = document["level_gate"]) {
        reject_unknown_keys(
            gate, {"entrance", "arrival", "arrival_choice"}, path, source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (const YAML::Node choice = gate["arrival_choice"]) {
            reject_unknown_keys(
                choice, {"ground_gate", "flat_hatch", "sky_hatch", "sky_hatch_height", "flat_hatch_height", "flat", "hatch",
                    "stamp_reach_radius"},
                path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
            LevelArrivalParams& p = config->level_gate.arrival_choice;
            const std::string what = "level_gate.arrival_choice";
            if (choice["ground_gate"]) p.ground = euler_from_yaml(choice["ground_gate"], what + ".ground_gate (" + path + ")");
            if (choice["flat_hatch"]) p.flat_hatch = euler_from_yaml(choice["flat_hatch"], what + ".flat_hatch (" + path + ")");
            if (choice["sky_hatch"]) p.sky_hatch = euler_from_yaml(choice["sky_hatch"], what + ".sky_hatch (" + path + ")");
            if (choice["sky_hatch_height"]) p.sky_hatch_height_meters = choice["sky_hatch_height"].as<float>();
            if (choice["flat_hatch_height"]) p.flat_hatch_height_meters = choice["flat_hatch_height"].as<float>();
            if (choice["stamp_reach_radius"]) p.stamp_reach_radius_meters = choice["stamp_reach_radius"].as<float>();
            const auto area = [&](const char* key, float* radius, float* range) {
                const YAML::Node n = choice[key];
                if (!n) return;
                reject_unknown_keys(n, {"radius", "range"}, path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
                if (n["radius"]) *radius = n["radius"].as<float>();
                if (n["range"]) *range = n["range"].as<float>();
            };
            area("flat", &p.flat_radius_meters, &p.flat_range_meters);
            area("hatch", &p.hatch_radius_meters, &p.hatch_range_meters);
            const auto positive = [](float v) { return std::isfinite(v) && v > 0.0f; };
            if (!positive(p.sky_hatch_height_meters) || !positive(p.flat_radius_meters) || !positive(p.hatch_radius_meters) ||
                !positive(p.stamp_reach_radius_meters) || !std::isfinite(p.flat_range_meters) || p.flat_range_meters < 0.0f ||
                !std::isfinite(p.hatch_range_meters) || p.hatch_range_meters < 0.0f ||
                !std::isfinite(p.flat_hatch_height_meters) || p.flat_hatch_height_meters < 0.0f) {
                throw std::runtime_error(what + " needs positive radii and sky_hatch_height, and ranges and flat_hatch_height of at least 0: " + path);
            }
        }
        const auto pose = [&](const char* key, SceneGatePose* out) {
            const YAML::Node node = gate[key];
            if (!node) return;
            reject_unknown_keys(
                node, {"position", "forward", "grounded"}, path, source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
            if (!node["position"] || !node["forward"]) {
                throw std::runtime_error(
                    std::string("level_gate.") + key + " needs position and forward: " + path);
            }
            const KernelVec3 position = vec3_from_yaml(node["position"]);
            KernelVec3 forward = vec3_from_yaml(node["forward"]);
            // A gate stands upright: only its heading counts.
            const float length = std::sqrt(forward.x * forward.x + forward.z * forward.z);
            if (!std::isfinite(position.x) || !std::isfinite(position.y) ||
                !std::isfinite(position.z) || !std::isfinite(length) || length < 0.0001f ||
                !std::isfinite(forward.y) || std::fabs(forward.y) > 0.0001f) {
                throw std::runtime_error(
                    std::string("level_gate.") + key +
                    " needs a finite position and a non-zero level forward (y 0): " + path);
            }
            forward = KernelVec3{forward.x / length, 0.0f, forward.z / length};
            *out = SceneGatePose{true, position, forward};
            if (node["grounded"]) out->grounded = node["grounded"].as<bool>();
        };
        pose("entrance", &config->level_gate.entrance);
        pose("arrival", &config->level_gate.arrival);
    }
    if (const YAML::Node items = document["scene_items"]) {
        if (!items.IsSequence()) {
            throw std::runtime_error("scene_items must be a sequence: " + path);
        }
        for (const YAML::Node& item_node : items) {
            reject_unknown_keys(
                item_node,
                {"item_template", "quantity", "position"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
            if (!item_node["item_template"] || !item_node["position"]) {
                throw std::runtime_error(
                    "scene item requires item_template and position: " + path);
            }
            SceneItemConfig scene_item;
            scene_item.item_template_ref = item_node["item_template"].as<std::string>();
            for (const ItemTemplateConfig& candidate : config->item_templates) {
                if (candidate.name == scene_item.item_template_ref ||
                    std::to_string(candidate.definition.item_template_id) ==
                        scene_item.item_template_ref) {
                    scene_item.item_template_id = candidate.definition.item_template_id;
                }
            }
            scene_item.quantity = item_node["quantity"]
                ? item_node["quantity"].as<std::uint32_t>()
                : 1u;
            scene_item.position = vec3_from_yaml(item_node["position"]);
            config->scene_items.push_back(std::move(scene_item));
        }
    }
}

void apply_catalog_player_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config) {
    const YAML::Node player = document["player"];
    if (!player) {
        return;
    }
    if (player["actor_template"]) {
        config->player.actor_template_id =
            actor_template_ref_from_yaml(player["actor_template"], config->actor_templates);
    }
    if (player["entity_template"]) {
        config->player.actor_template_id =
            entity_template_ref_from_yaml(player["entity_template"], config->entity_templates);
    }
    if (const YAML::Node respawn = player["respawn"]) {
        PlayerRespawnConfig& config_respawn = config->player.respawn;
        if (respawn["delay_seconds"]) {
            config_respawn.delay_seconds = respawn["delay_seconds"].as<float>();
        }
        if (respawn["height_offset"]) {
            config_respawn.height_offset_meters = respawn["height_offset"].as<float>();
        }
        if (respawn["invulnerable_seconds"]) {
            config_respawn.invulnerable_seconds =
                respawn["invulnerable_seconds"].as<float>();
        }
        if (respawn["team_revive_times"]) {
            config_respawn.team_revive_times =
                respawn["team_revive_times"].as<std::int32_t>();
        }
        if (respawn["revives_per_player"]) {
            config_respawn.revives_per_player = respawn["revives_per_player"].as<std::int32_t>();
        }
        if (respawn["max_team_revives"]) {
            config_respawn.max_team_revives = respawn["max_team_revives"].as<std::int32_t>();
        }
        if ((respawn["revives_per_player"] && config_respawn.revives_per_player < 1) ||
            (respawn["max_team_revives"] && config_respawn.max_team_revives < 1)) {
            throw std::runtime_error(
                "player.respawn.revives_per_player and max_team_revives must be at least 1");
        }
        const auto finite_non_negative = [](float value) {
            return std::isfinite(value) && value >= 0.0f;
        };
        if (!finite_non_negative(config_respawn.delay_seconds) ||
            !finite_non_negative(config_respawn.height_offset_meters) ||
            !finite_non_negative(config_respawn.invulnerable_seconds)) {
            throw std::runtime_error(
                "player.respawn times and height must be finite and non-negative");
        }
        if (config_respawn.team_revive_times < -1) {
            throw std::runtime_error(
                "player.respawn.team_revive_times must be -1 (unlimited) or more");
        }
    }
    if (const YAML::Node spawn = player["spawn_position"]) {
        if (!spawn.IsMap() || !spawn["x"] || !spawn["y"] || !spawn["z"]) {
            throw std::runtime_error("player.spawn_position needs x, y and z");
        }
        config->player.spawn_position = vec3_from_yaml(spawn);
        if (!finite_vec3_value(config->player.spawn_position)) {
            throw std::runtime_error("player.spawn_position must be finite");
        }
        config->player.has_spawn_position = true;
    }
    if (const YAML::Node fall = player["fall_death_height"]) {
        config->player.fall_death_height_meters = fall.as<float>();
        if (!std::isfinite(config->player.fall_death_height_meters)) {
            throw std::runtime_error("player.fall_death_height must be finite");
        }
    }
    // A spawn under the floor would kill every player on arrival, and every
    // revive after it.
    if (config->player.has_spawn_position &&
        !(config->player.spawn_position.y > config->player.fall_death_height_meters)) {
        throw std::runtime_error(
            "player.spawn_position must be above player.fall_death_height");
    }
}

void apply_catalog_director_preload_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config) {
    const YAML::Node preload_directors = document["preload_directors"];
    if (!preload_directors) {
        return;
    }
    if (!preload_directors.IsSequence()) {
        throw std::runtime_error("preload_directors must be a sequence");
    }

    std::unordered_set<std::uint32_t> configured_template_ids;
    for (const YAML::Node& ref : preload_directors) {
        const std::uint32_t template_id =
            entity_template_ref_from_yaml(ref, config->entity_templates);
        const auto entity_template = std::find_if(
            config->entity_templates.begin(),
            config->entity_templates.end(),
            [template_id](const EntityTemplateConfig& candidate) {
                return candidate.actor_template_id == template_id;
            });
        if (entity_template == config->entity_templates.end() ||
            entity_template->entity_type != KernelEntityType_Director) {
            throw std::runtime_error(
                "preload_directors must reference director entity templates");
        }
        if (!configured_template_ids.insert(template_id).second) {
            throw std::runtime_error(
                "duplicate preload_directors entity template: " +
                std::to_string(template_id));
        }
        config->preload_director_template_ids.push_back(template_id);
    }
}



// `spawner:` on an entity template: what this thing puts out, and how often.
SpawnerConfig spawner_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t template_id) {
    SpawnerConfig spawner;
    if (!node) {
        return spawner;
    }
    // A requested door has no wave of its own (SpawnerTrigger::kOnRequest):
    // anything that would describe one is refused rather than ignored.
    const bool on_request =
        node["trigger"] && node["trigger"].as<std::string>() == "on_request";
    if (on_request) {
        reject_unknown_keys(
            node,
            {"trigger", "first_wave_delay_ticks", "entry"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            template_id);
    }
    reject_unknown_keys(
        node,
        {
            "trigger",
            "calls_per_alert",
            "seed",
            "interval_ticks",
            "first_wave_delay_ticks",
            "max_live_agents",
            "radius",
            "offset",
            "count",
            "composition",
            "entry",
            "behavior",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        template_id);
    spawner.authored = true;
    spawner.controller = controller_spec_from_yaml(
        node["behavior"],
        false,
        "spawner",
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
        template_id);
    if (node["trigger"]) {
        const std::string trigger = node["trigger"].as<std::string>();
        if (trigger == "interval") {
            spawner.trigger = SpawnerTrigger::kInterval;
        } else if (trigger == "on_alert") {
            spawner.trigger = SpawnerTrigger::kOnAlert;
        } else if (trigger == "on_request") {
            spawner.trigger = SpawnerTrigger::kOnRequest;
        } else {
            throw std::runtime_error(
                "spawner trigger must be interval, on_alert or on_request: " + trigger);
        }
    }
    if (node["first_wave_delay_ticks"]) {
        spawner.first_wave_delay_ticks = node["first_wave_delay_ticks"].as<std::uint32_t>();
    }
    if (node["calls_per_alert"]) {
        // Refused rather than ignored: on a clock it would read as a limit that
        // is not there.
        if (spawner.trigger != SpawnerTrigger::kOnAlert) {
            throw std::runtime_error(
                "spawner calls_per_alert requires trigger: on_alert");
        }
        spawner.calls_per_alert = node["calls_per_alert"].as<std::uint32_t>();
    }
    if (node["offset"]) {
        spawner.offset = vec3_from_yaml(node["offset"]);
    }
    if (node["seed"]) {
        spawner.seed = node["seed"].as<std::uint32_t>();
    }
    if (node["interval_ticks"]) {
        spawner.interval_ticks = node["interval_ticks"].as<std::uint32_t>();
    }
    if (node["max_live_agents"]) {
        spawner.max_live_agents = node["max_live_agents"].as<std::uint32_t>();
    }
    if (node["radius"]) {
        spawner.radius = node["radius"].as<float>();
    }
    // A requested door has nothing of a wave to read; the door is all there is.
    if (!on_request) {
        const YAML::Node count = node["count"];
        if (!count || !count["min"] || !count["max"]) {
            throw std::runtime_error("spawner requires count with min and max");
        }
        reject_unknown_keys(
            count,
            {"min", "max"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            template_id);
        spawner.count_min = count["min"].as<std::uint32_t>();
        spawner.count_max = count["max"].as<std::uint32_t>();
        const YAML::Node composition = node["composition"];
        if (!composition || !composition.IsSequence()) {
            throw std::runtime_error("spawner composition must be a sequence");
        }
        for (const YAML::Node& entry_node : composition) {
            reject_unknown_keys(
                entry_node,
                {"entity_template", "min", "max"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                template_id);
            if (!entry_node["entity_template"] || !entry_node["min"] ||
                !entry_node["max"]) {
                throw std::runtime_error(
                    "spawner composition entry requires entity_template, min and max");
            }
            SpawnCompositionEntry entry;
            // Ref only. The template it names may not be loaded yet, so ids are
            // resolved in apply_catalog_spawner_config once every template exists --
            // the same reason the patrol composition resolves in a catalog pass.
            entry.entity_template_ref = entry_node["entity_template"].as<std::string>();
            entry.min_count = entry_node["min"].as<std::uint32_t>();
            entry.max_count = entry_node["max"].as<std::uint32_t>();
            spawner.composition.push_back(std::move(entry));
        }
    }
    // `entry:` -- how a unit gets out of the carrier. Absent, a wave appears
    // around it the way it always did.
    const YAML::Node entry_node = node["entry"];
    if (entry_node) {
        reject_unknown_keys(
            entry_node,
            {"max_ticks", "stagger_ticks", "movement_collision_mask", "exits", "phasing"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
            template_id);
        spawner.entry.authored = true;
        if (entry_node["max_ticks"]) {
            spawner.entry.max_ticks = entry_node["max_ticks"].as<std::uint32_t>();
        }
        if (entry_node["stagger_ticks"]) {
            spawner.entry.stagger_ticks =
                entry_node["stagger_ticks"].as<std::uint32_t>();
        }
        if (entry_node["movement_collision_mask"]) {
            spawner.entry.movement_collision_mask =
                movement_collision_mask_from_yaml(
                    entry_node["movement_collision_mask"]);
        }
        if (entry_node["phasing"]) {
            // A status name, resolved once the statuses are all loaded.
            spawner.entry.phasing_status_ref = entry_node["phasing"].as<std::string>();
        }
        const YAML::Node exits = entry_node["exits"];
        if (!exits || !exits.IsSequence() || exits.size() == 0) {
            throw std::runtime_error(
                "spawner entry requires exits as a non-empty sequence");
        }
        for (const YAML::Node& exit_node : exits) {
            reject_unknown_keys(
                exit_node,
                {"start", "exit"},
                path,
                source_kind,
                KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR,
                template_id);
            if (!exit_node["start"] || !exit_node["exit"]) {
                throw std::runtime_error(
                    "spawner entry exit requires start and exit");
            }
            SpawnerEntryExit door;
            door.start = vec3_from_yaml(exit_node["start"]);
            door.exit = vec3_from_yaml(exit_node["exit"]);
            spawner.entry.exits.push_back(door);
        }
    }
    return spawner;
}

SpawnAreaConfig patrol_area_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    SpawnAreaConfig area;
    if (!node) {
        throw std::runtime_error("patrol requires an area");
    }
    reject_unknown_keys(
        node,
        {"shape", "center", "radius", "half_extents"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    const std::string shape =
        node["shape"] ? node["shape"].as<std::string>() : "circle";
    if (shape == "rect") {
        area.shape = SpawnAreaShape::kRect;
    } else if (shape == "circle") {
        area.shape = SpawnAreaShape::kCircle;
    } else {
        throw std::runtime_error("patrol area shape must be circle or rect");
    }
    if (node["center"]) {
        area.center = vec3_from_yaml(node["center"]);
    }
    // A circle says radius and a rect says half_extents. Accepting either key
    // for either shape would let a rect be authored with one number and quietly
    // come out with no depth.
    if (area.shape == SpawnAreaShape::kCircle) {
        if (!node["radius"]) {
            throw std::runtime_error("patrol circle area requires radius");
        }
        area.half_extents.x = node["radius"].as<float>();
    } else {
        if (!node["half_extents"]) {
            throw std::runtime_error("patrol rect area requires half_extents");
        }
        area.half_extents = vec3_from_yaml(node["half_extents"]);
    }
    return area;
}

MapConfig map_config_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    reject_unknown_keys(
        node,
        {"playable_bounds"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    MapConfig map;
    const YAML::Node bounds = node["playable_bounds"];
    if (!bounds) {
        return map;
    }
    reject_unknown_keys(
        bounds,
        {"min", "max"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    if (!bounds["min"] || !bounds["max"]) {
        throw std::runtime_error(
            "map playable_bounds requires min and max: " + path);
    }
    // Horizontal only: x and z, and a y would be a height nobody reads.
    const auto corner = [&](const YAML::Node& point, float* x, float* z) {
        reject_unknown_keys(
            point,
            {"x", "z"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!point["x"] || !point["z"]) {
            throw std::runtime_error(
                "map playable_bounds corners require x and z: " + path);
        }
        *x = point["x"].as<float>();
        *z = point["z"].as<float>();
    };
    PlayableBoundsConfig& playable = map.playable_bounds;
    corner(bounds["min"], &playable.min_x, &playable.min_z);
    corner(bounds["max"], &playable.max_x, &playable.max_z);
    if (!std::isfinite(playable.min_x) || !std::isfinite(playable.min_z) ||
        !std::isfinite(playable.max_x) || !std::isfinite(playable.max_z) ||
        playable.min_x >= playable.max_x || playable.min_z >= playable.max_z) {
        throw std::runtime_error(
            "map playable_bounds min must be below max on both x and z: " +
            path);
    }
    playable.authored = true;
    return map;
}

// `where: {mode: around_players, ...}`. `area:` stays the way to author the
// world-anchored mode, so `where:` names nothing else yet.
PatrolAroundPlayersConfig patrol_around_players_from_yaml(
    const YAML::Node& node,
    const std::string& path,
    std::uint32_t source_kind) {
    reject_unknown_keys(
        node,
        {
            "mode",
            "ring",
            "pass_within_meters",
            "exit_spread_degrees",
            "group_radius_meters",
            "groups_per_member",
            "groups_per_player",
            "floor_interval_ticks",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    if (!node["mode"] || node["mode"].as<std::string>() != "around_players") {
        throw std::runtime_error(
            "patrol where mode must be around_players: " + path);
    }
    PatrolAroundPlayersConfig around;
    if (node["ring"]) {
        reject_unknown_keys(
            node["ring"],
            {"min_meters", "max_meters"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (node["ring"]["min_meters"]) {
            around.ring_min_meters = node["ring"]["min_meters"].as<float>();
        }
        if (node["ring"]["max_meters"]) {
            around.ring_max_meters = node["ring"]["max_meters"].as<float>();
        }
    }
    const auto read_float = [&](const char* key, float* out) {
        if (node[key]) {
            *out = node[key].as<float>();
        }
    };
    read_float("pass_within_meters", &around.pass_within_meters);
    read_float("exit_spread_degrees", &around.exit_spread_degrees);
    read_float("group_radius_meters", &around.group_radius_meters);
    read_float("groups_per_member", &around.groups_per_member);
    read_float("groups_per_player", &around.groups_per_player);
    if (node["floor_interval_ticks"]) {
        around.floor_interval_ticks =
            node["floor_interval_ticks"].as<std::uint32_t>();
    }
    return around;
}

// A `composition:` list, ids resolved against templates already loaded.
std::vector<SpawnCompositionEntry> patrol_composition_from_yaml(
    const YAML::Node& composition,
    const GameServerGameplayConfig& config,
    const std::string& path,
    std::uint32_t source_kind) {
    if (!composition || !composition.IsSequence()) {
        throw std::runtime_error("patrol composition must be a sequence");
    }
    std::vector<SpawnCompositionEntry> entries;
    for (const YAML::Node& entry_node : composition) {
        reject_unknown_keys(
            entry_node,
            {"entity_template", "min", "max"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!entry_node["entity_template"] || !entry_node["min"] ||
            !entry_node["max"]) {
            throw std::runtime_error(
                "patrol composition entry requires entity_template, min "
                "and max");
        }
        SpawnCompositionEntry entry;
        entry.entity_template_ref =
            entry_node["entity_template"].as<std::string>();
        entry.entity_template_id = entity_template_ref_from_yaml(
            entry_node["entity_template"], config.entity_templates);
        entry.min_count = entry_node["min"].as<std::uint32_t>();
        entry.max_count = entry_node["max"].as<std::uint32_t>();
        entries.push_back(std::move(entry));
    }
    return entries;
}

// `count: {min, max}`.
void patrol_count_from_yaml(
    const YAML::Node& count,
    const std::string& path,
    std::uint32_t source_kind,
    std::uint32_t* count_min,
    std::uint32_t* count_max) {
    if (!count) {
        throw std::runtime_error("patrol requires count");
    }
    reject_unknown_keys(
        count,
        {"min", "max"},
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    if (!count["min"] || !count["max"]) {
        throw std::runtime_error("patrol count requires min and max");
    }
    *count_min = count["min"].as<std::uint32_t>();
    *count_max = count["max"].as<std::uint32_t>();
}

// `squad_by_group_size:`. Shape only; whether the tiers cover every group size
// is validate_patrol_definition's question.
std::vector<PatrolSquadTier> patrol_squad_tiers_from_yaml(
    const YAML::Node& node,
    const GameServerGameplayConfig& config,
    const std::string& path,
    std::uint32_t source_kind) {
    if (!node.IsSequence() || node.size() == 0) {
        throw std::runtime_error(
            "patrol squad_by_group_size must be a non-empty sequence: " + path);
    }
    std::vector<PatrolSquadTier> tiers;
    for (const YAML::Node& tier_node : node) {
        reject_unknown_keys(
            tier_node,
            {"members", "count", "composition"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        const YAML::Node members = tier_node["members"];
        if (!members || !members["min"]) {
            throw std::runtime_error(
                "patrol squad_by_group_size tier requires members min: " +
                path);
        }
        reject_unknown_keys(
            members,
            {"min", "max"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        PatrolSquadTier tier;
        tier.members_min = members["min"].as<std::uint32_t>();
        if (members["max"]) {
            tier.members_max = members["max"].as<std::uint32_t>();
            // Zero is how the struct spells unbounded; authoring it would
            // read as "no players".
            if (tier.members_max == 0) {
                throw std::runtime_error(
                    "patrol squad_by_group_size members max must not be "
                    "zero; leave it out for unbounded: " +
                    path);
            }
        }
        patrol_count_from_yaml(
            tier_node["count"], path, source_kind, &tier.count_min,
            &tier.count_max);
        tier.composition = patrol_composition_from_yaml(
            tier_node["composition"], config, path, source_kind);
        tiers.push_back(std::move(tier));
    }
    return tiers;
}

// Resolves what a spawner names and collects the templates that carry one.
// Separate from the template parse because a spawner names other templates,
// which may not have been loaded when its own was.
// Whether a wave can actually get out of the carrier it is authored on.
//
// Separate from validate_spawner_config because every question here needs a
// second template: the carrier's own collider, and the capsule and speed of the
// units it puts through the door. A spawner on its own cannot answer them.
//
// The rate is game_server's own 30 Hz. The catalog carries no tick rate -- it is
// a kernel config -- so a walk budget authored in ticks can only be turned into
// metres here by naming it.
std::string validate_spawner_entry_placement(
    const GameServerGameplayConfig& config,
    const EntityTemplateConfig& carrier,
    const std::vector<SpawnCompositionEntry>& units) {
    constexpr float kServerTicksPerSecond = 30.0f;
    const SpawnerEntryConfig& entry = carrier.spawner.entry;
    KernelVec3 carrier_center{};
    float carrier_half_x = 0.0f;
    float carrier_half_z = 0.0f;
    for (const ColliderTemplateConfig& collider : config.colliders.templates) {
        if (collider.definition.template_id != carrier.collider_template_id) {
            continue;
        }
        carrier_center = collider.definition.center;
        carrier_half_x = collider.definition.shape_params.x;
        carrier_half_z = collider.definition.shape_params.z;
    }

    // The worst case across the whole composition: the widest unit has to fit
    // through the gap, and the slowest has to cover the distance in time.
    float widest_radius = 0.0f;
    float slowest_speed = 0.0f;
    for (const SpawnCompositionEntry& composition : units) {
        const auto unit = std::find_if(
            config.entity_templates.begin(),
            config.entity_templates.end(),
            [&composition](const EntityTemplateConfig& candidate) {
                return candidate.actor_template_id == composition.entity_template_id;
            });
        if (unit == config.entity_templates.end()) {
            continue;
        }
        if (slowest_speed == 0.0f ||
            (unit->move_speed_meters_per_second > 0.0f &&
             unit->move_speed_meters_per_second < slowest_speed)) {
            slowest_speed = unit->move_speed_meters_per_second;
        }
        for (const ColliderTemplateConfig& collider : config.colliders.templates) {
            if (collider.definition.template_id !=
                unit->movement_collider_template_id) {
                continue;
            }
            // A capsule carries its radius in y; see collider_template_radius.
            widest_radius = std::max(widest_radius, collider.definition.shape_params.y);
        }
    }
    if (slowest_speed <= 0.0f) {
        return "spawner entry puts out a unit with no movement speed";
    }

    const float clearance = widest_radius + kSpawnerEntryArrivalMeters;
    const float reach = slowest_speed * static_cast<float>(entry.max_ticks) /
        kServerTicksPerSecond;
    for (const SpawnerEntryExit& door : entry.exits) {
        // Outside the carrier's box on at least one horizontal axis, by enough
        // that a unit standing at the exit is clear of it. Restoring the mask
        // while it still overlaps would shove it out sideways, which is the
        // shove the whole walk exists to avoid.
        const float clear_x = std::fabs(door.exit.x - carrier_center.x) -
            (carrier_half_x + clearance);
        const float clear_z = std::fabs(door.exit.z - carrier_center.z) -
            (carrier_half_z + clearance);
        if (clear_x < 0.0f && clear_z < 0.0f) {
            return "spawner entry exit is not clear of the carrier's collider";
        }
        const float dx = door.exit.x - door.start.x;
        const float dz = door.exit.z - door.start.z;
        if (std::sqrt(dx * dx + dz * dz) > reach) {
            return "spawner entry cannot be walked within max_ticks";
        }
    }
    return {};
}

// `reinforce_budget:` and `agent_budget:`, both one ceiling at catalog top
// level beside `patrol_budget:`. Read before the spawner pass, which checks
// every on_alert wave against the reinforce budget.
void apply_catalog_population_budget_config(
    const YAML::Node& document,
    GameServerGameplayConfig* config,
    const std::string& path,
    std::uint32_t source_kind) {
    const auto read_ceiling = [&](const char* key, std::uint32_t* out) {
        const YAML::Node budget = document[key];
        if (!budget) {
            return;
        }
        reject_unknown_keys(
            budget,
            {"max_live_agents"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (budget["max_live_agents"]) {
            *out = budget["max_live_agents"].as<std::uint32_t>();
        }
    };
    read_ceiling(
        "reinforce_budget", &config->reinforce_budget.max_live_agents);
    read_ceiling("agent_budget", &config->agent_budget.max_live_agents);
}

void apply_catalog_spawner_config(
    GameServerGameplayConfig* config,
    const std::string& path,
    std::uint32_t source_kind) {
    (void)path;
    (void)source_kind;
    for (EntityTemplateConfig& entity_template : config->entity_templates) {
        if (!entity_template.spawner.authored) {
            continue;
        }
        for (SpawnCompositionEntry& entry : entity_template.spawner.composition) {
            const auto referenced = std::find_if(
                config->entity_templates.begin(),
                config->entity_templates.end(),
                [&entry](const EntityTemplateConfig& candidate) {
                    return candidate.name == entry.entity_template_ref;
                });
            if (referenced == config->entity_templates.end()) {
                throw std::runtime_error(
                    "spawner composition names an unknown entity_template: " +
                    entry.entity_template_ref);
            }
            entry.entity_template_id = referenced->actor_template_id;
        }
        const std::string error =
            validate_spawner_config(entity_template.spawner);
        if (!error.empty()) {
            throw std::runtime_error(error + ": " + entity_template.name);
        }
        SpawnerEntryConfig& entry = entity_template.spawner.entry;
        if (!entry.phasing_status_ref.empty()) {
            const auto status = std::find_if(
                config->status_effect_templates.begin(),
                config->status_effect_templates.end(),
                [&entry](const StatusEffectTemplateConfig& candidate) {
                    return candidate.name == entry.phasing_status_ref;
                });
            if (status == config->status_effect_templates.end()) {
                throw std::runtime_error(
                    "spawner entry phasing names an unknown status: " +
                    entry.phasing_status_ref);
            }
            entry.phasing_status_id = status->status_effect_id;
        }
        if (entity_template.spawner.trigger == SpawnerTrigger::kOnAlert) {
            // The trigger reads the carrier's sentry state, which only the
            // sentry and chaser controllers keep.
            if (entity_template.entity_type != kEntityTypeActor ||
                entity_template.actor_type != kActorTypeAgent ||
                (entity_template.ai_controller_type !=
                     KernelAiControllerType_Sentry &&
                 entity_template.ai_controller_type !=
                     KernelAiControllerType_Chaser)) {
                throw std::runtime_error(
                    "spawner trigger on_alert requires an agent with a sentry "
                    "or chaser controller: " + entity_template.name);
            }
            const std::uint32_t budget =
                config->reinforce_budget.max_live_agents;
            if (budget == 0u) {
                throw std::runtime_error(
                    "spawner trigger on_alert requires reinforce_budget: " +
                    entity_template.name);
            }
            // Waves are whole, so a budget below one could never let it call.
            if (budget < entity_template.spawner.count_max) {
                throw std::runtime_error(
                    "reinforce_budget is below the largest wave of " +
                    entity_template.name);
            }
        }
        // A requested door's wave is its requester's: each assault that names
        // it is checked against it (validate_gameplay_config).
        if (entity_template.spawner.entry.authored &&
            entity_template.spawner.trigger != SpawnerTrigger::kOnRequest) {
            // Only once the composition's ids are resolved above: this reads the
            // templates the wave is made of.
            const std::string entry_error =
                validate_spawner_entry_placement(
                    *config, entity_template, entity_template.spawner.composition);
            if (!entry_error.empty()) {
                throw std::runtime_error(
                    entry_error + ": " + entity_template.name);
            }
        }
        SpawnerCarrierConfig carrier;
        carrier.entity_template_id = entity_template.actor_template_id;
        carrier.entity_type = entity_template.entity_type;
        carrier.name = entity_template.name;
        carrier.spawner = entity_template.spawner;
        config->spawner_carriers.push_back(std::move(carrier));
    }
}

// Translates every authored director into the form game_server runs it in.
//
// Every one, not just the preloaded ones. Which are active is still decided by
// preload_director_template_ids, but that decision is applied where the
// directors are constructed rather than baked in here -- otherwise rewriting
// the preload list, which is how a test disables a director, would silently do
// nothing because the rules had already been extracted.
void apply_catalog_world_rule_config(GameServerGameplayConfig* config) {
    for (const EntityTemplateConfig& candidate : config->entity_templates) {
        if (candidate.entity_type != KernelEntityType_Director) {
            continue;
        }
        const std::uint32_t template_id = candidate.actor_template_id;
        const auto entity_template = config->entity_templates.begin() +
            (&candidate - config->entity_templates.data());
        if (entity_template->director_kind == AuthoredDirectorKind::kGameRule) {
            GameRuleConfig game_rule;
            game_rule.director_template_id = template_id;
            game_rule.name = entity_template->name;
            game_rule.tick_interval = entity_template->ai_tick_interval == 0u
                ? 1u
                : entity_template->ai_tick_interval;
            const auto resolve_reward = [config](GameRuleRewardConfig* reward, bool must_be_weapon) {
                if (reward->type != GameRuleRewardType::kItems) return;
                const auto item = std::find_if(
                    config->item_templates.begin(), config->item_templates.end(),
                    [&](const ItemTemplateConfig& candidate) {
                        return candidate.name == reward->item_ref &&
                            (!must_be_weapon || candidate.definition.is_weapon != 0u);
                    });
                if (item == config->item_templates.end()) {
                    throw std::runtime_error(
                        (must_be_weapon ? "game_rule hold_reward names no weapon item: "
                                        : "game_rule reward names no item: ") + reward->item_ref);
                }
                reward->item_template_id = item->definition.item_template_id;
                reward->is_weapon = item->definition.is_weapon != 0u;
            };
            for (const ActorTemplateConfig::GameRuleNodeConfig& authored_node :
                 entity_template->game_rule_nodes) {
                GameRuleNodeConfig node;
                node.node_id = authored_node.node_id;
                node.condition_type =
                    authored_node.condition_type ==
                        kGameRuleConditionPlayerCountAtLeast
                    ? GameRuleConditionType::kPlayerCountAtLeast
                    : authored_node.condition_type == kGameRuleConditionGroupActivated
                    ? GameRuleConditionType::kGroupActivated
                    : authored_node.condition_type == kGameRuleConditionCountdown
                    ? GameRuleConditionType::kCountdown
                    : GameRuleConditionType::kGroupEliminated;
                node.condition_group_id = authored_node.group_id;
                node.condition_count = authored_node.condition_count;
                node.next_node_ids = authored_node.next_node_ids;
                node.has_spawn_effect = authored_node.has_spawn_effect;
                node.spawn.group_id = authored_node.group_id;
                node.spawn.count = authored_node.spawn_count;
                node.spawn.entity_template_id =
                    authored_node.spawn_entity_template_id;
                node.spawn.position = authored_node.spawn_position;
                node.spawn.radius = authored_node.spawn_radius;
                node.spawn.seed = authored_node.spawn_seed;
                node.spawn.controller = authored_node.spawn_controller;
                node.spawn.mount_template_id = authored_node.spawn_mount_template_id;
                node.spawn.at = authored_node.spawn_at;
                node.hold_ticks = authored_node.hold_ticks;
                node.hold_radius = authored_node.hold_radius;
                node.hold_offset = authored_node.hold_offset;
                node.wait_ticks = authored_node.wait_ticks;
                node.guards = authored_node.guards;
                node.reward = authored_node.reward;
                resolve_reward(&node.reward, authored_node.reward_must_be_weapon);
                node.assault = authored_node.assault;
                node.patrols_last_stage = authored_node.patrols_last_stage;
                node.patrol_combat = authored_node.patrol_combat;
                node.optional = authored_node.optional;
                node.boss = authored_node.boss;
                game_rule.nodes.push_back(std::move(node));
            }
            game_rule.altars = entity_template->game_rule_altars;
            for (GameRuleAltarsConfig::Function& function : game_rule.altars.functions) {
                for (GameRuleAltarsConfig::Reward& reward : function.rewards) {
                    resolve_reward(&reward.reward, false);
                }
            }
            if (game_rule.altars.authored()) {
                TerrainCatalogConfig& terrain = config->terrain;
                for (TerrainCatalogConfig::RequiredOnCanopy& up : terrain.required_on_canopy) {
                    up.by_altars = up.by_altars ||
                        terrain.stamp_template_ids[up.stamp] == game_rule.altars.stamp_template_id;
                }
            }
            if (!entity_template->game_rule_hold_drop_ref.empty()) {
                const std::string& drop = entity_template->game_rule_hold_drop_ref;
                const auto item = std::find_if(
                    config->item_templates.begin(), config->item_templates.end(),
                    [&drop](const ItemTemplateConfig& candidate) { return candidate.name == drop; });
                if (item == config->item_templates.end()) {
                    throw std::runtime_error("game_rule hold_drops names no item: " + drop);
                }
                game_rule.hold_drop_item_id = item->definition.item_template_id;
                game_rule.hold_drop_count = entity_template->game_rule_hold_drop_count;
            }
            config->game_rules.push_back(std::move(game_rule));
            continue;
        }
        WorldRuleSpawnConfig rule;
        rule.director_template_id = template_id;
        rule.name = entity_template->name;
        rule.tick_interval = entity_template->ai_tick_interval == 0u
            ? 1u
            : entity_template->ai_tick_interval;
        rule.target_count = entity_template->director_spawn_target_count;
        rule.spawn_entity_template_id =
            entity_template->director_spawn_entity_template_id;
        rule.spawn_actor_template_id =
            entity_template->director_spawn_actor_template_id;
        rule.position = entity_template->director_spawn_position;
        rule.radius = entity_template->director_spawn_radius;
        rule.controller = entity_template->director_spawn_controller;
        config->world_rule_spawns.push_back(std::move(rule));
    }
}

// `stages:`, each starting at a share of level_time_ticks. Whether they start
// at 0 and rise is validate_patrol_definition's question.
std::vector<PatrolStageConfig> patrol_stages_from_yaml(
    const YAML::Node& node,
    const YAML::Node& level_time,
    const std::string& path,
    std::uint32_t source_kind) {
    // Read signed, so a negative is refused here rather than wrapped.
    const auto positive = [&path](const YAML::Node& value, const char* key) {
        const std::int64_t read = value.as<std::int64_t>();
        if (read <= 0 || read > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error(
                std::string("patrol ") + key + " must be above zero: " + path);
        }
        return static_cast<std::uint32_t>(read);
    };
    const std::uint32_t level_ticks = positive(level_time, "level_time_ticks");
    if (!node.IsSequence() || node.size() == 0u) {
        throw std::runtime_error(
            "patrol stages must be a non-empty sequence: " + path);
    }
    std::vector<PatrolStageConfig> stages;
    for (const YAML::Node& entry : node) {
        reject_unknown_keys(
            entry,
            {"from_share", "interval_ticks", "live_squads"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (!entry["from_share"] || !entry["interval_ticks"] ||
            !entry["live_squads"]) {
            throw std::runtime_error(
                "patrol stage requires from_share, interval_ticks and "
                "live_squads: " + path);
        }
        const double share = entry["from_share"].as<double>();
        if (!(share >= 0.0 && share <= 1.0)) {
            throw std::runtime_error(
                "patrol stage from_share must be within 0..1: " + path);
        }
        PatrolStageConfig stage;
        stage.from_ticks = static_cast<std::uint64_t>(
            std::llround(share * static_cast<double>(level_ticks)));
        stage.interval_ticks = positive(entry["interval_ticks"], "stage interval_ticks");
        stage.live_squads = positive(entry["live_squads"], "stage live_squads");
        stages.push_back(stage);
    }
    return stages;
}

// `point_budget:` and `squad_cards:` (patrol_budget.h). Shape only; whether
// the curve and the cards are usable is validate_patrol_point_budget's.
PatrolPointBudgetConfig patrol_point_budget_from_yaml(
    const YAML::Node& node,
    const YAML::Node& cards,
    const GameServerGameplayConfig& config,
    const std::string& path,
    std::uint32_t source_kind) {
    const auto reject = [&](const YAML::Node& map, std::initializer_list<const char*> keys) {
        reject_unknown_keys(
            map, keys, path, source_kind, KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    };
    // Read signed, so a negative tick count is refused rather than wrapped.
    const auto ticks = [&path](const YAML::Node& value, const char* key) {
        const std::int64_t read = value.as<std::int64_t>();
        if (read < 0) {
            throw std::runtime_error(
                std::string("patrol ") + key + " must not be negative: " + path);
        }
        return static_cast<std::uint64_t>(read);
    };
    reject(node, {"income", "extra_member_share", "transfer_cap", "bank_points",
                  "max_live_points", "combat"});
    PatrolPointBudgetConfig budget;
    const YAML::Node income = node["income"];
    if (!income || !income.IsSequence() || income.size() == 0u) {
        throw std::runtime_error(
            "patrol point_budget income must be a non-empty sequence: " + path);
    }
    for (const YAML::Node& entry : income) {
        reject(entry, {"at_ticks", "points_per_second", "live_points"});
        if (!entry["at_ticks"] || !entry["points_per_second"] || !entry["live_points"]) {
            throw std::runtime_error(
                "patrol point_budget income key point requires at_ticks, "
                "points_per_second and live_points: " + path);
        }
        budget.income.push_back(PatrolIncomeKeypoint{
            ticks(entry["at_ticks"], "income at_ticks"),
            entry["points_per_second"].as<float>(),
            entry["live_points"].as<float>()});
    }
    const auto read_float = [](const YAML::Node& map, const char* key, float* out) {
        if (map[key]) {
            *out = map[key].as<float>();
        }
    };
    read_float(node, "extra_member_share", &budget.extra_member_share);
    read_float(node, "transfer_cap", &budget.transfer_cap);
    read_float(node, "bank_points", &budget.bank_points);
    read_float(node, "max_live_points", &budget.max_live_points);
    if (const YAML::Node combat = node["combat"]) {
        reject(combat, {"income_share", "exit_ticks", "store_points", "release_share"});
        read_float(combat, "income_share", &budget.combat_income_share);
        read_float(combat, "store_points", &budget.combat_store_points);
        read_float(combat, "release_share", &budget.combat_release_share);
        if (combat["exit_ticks"]) {
            budget.combat_exit_ticks = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(
                    ticks(combat["exit_ticks"], "combat exit_ticks"),
                    std::numeric_limits<std::uint32_t>::max()));
        }
    }

    if (!cards || !cards.IsSequence() || cards.size() == 0u) {
        throw std::runtime_error(
            "patrol point_budget needs squad_cards, a non-empty sequence: " + path);
    }
    const auto mounted = [&](const YAML::Node& member, const std::string& card,
                             SpawnCompositionEntry* entry) {
        if (!member["mount"]) return;
        entry->mount_ref = member["mount"].as<std::string>();
        entry->mount_template_id = spawn_mount_id(
            entry->mount_ref, entry->entity_template_id, config.entity_templates,
            "patrol squad card " + card);
    };
    std::unordered_set<std::string> names;
    for (const YAML::Node& card_node : cards) {
        reject(card_node, {"name", "weight", "from_ticks", "core", "core_points", "fill",
                           "formation_spacing_meters"});
        if (!card_node["name"]) {
            throw std::runtime_error("patrol squad card requires a name: " + path);
        }
        PatrolSquadCard card;
        card.name = card_node["name"].as<std::string>();
        if (card.name.empty() || !names.insert(card.name).second) {
            throw std::runtime_error(
                "patrol squad card names must be unique and not empty: " + path);
        }
        if (card_node["weight"]) {
            card.weight = card_node["weight"].as<std::uint32_t>();
        }
        if (card_node["from_ticks"]) {
            card.from_ticks = ticks(card_node["from_ticks"], "squad card from_ticks");
        }
        if (const YAML::Node core = card_node["core"]) {
            if (!core.IsSequence()) {
                throw std::runtime_error(
                    "patrol squad card core must be a sequence: " + card.name);
            }
            for (const YAML::Node& entry_node : core) {
                reject(entry_node, {"entity_template", "count", "mount"});
                if (!entry_node["entity_template"] || !entry_node["count"]) {
                    throw std::runtime_error(
                        "patrol squad card core entry requires entity_template "
                        "and count: " + card.name);
                }
                SpawnCompositionEntry entry;
                entry.entity_template_ref = entry_node["entity_template"].as<std::string>();
                entry.entity_template_id = entity_template_ref_from_yaml(
                    entry_node["entity_template"], config.entity_templates);
                entry.min_count = entry_node["count"].as<std::uint32_t>();
                entry.max_count = entry.min_count;
                mounted(entry_node, card.name, &entry);
                card.core.push_back(std::move(entry));
            }
            // A core without its price would be free.
            if (!card.core.empty() && !card_node["core_points"]) {
                throw std::runtime_error(
                    "patrol squad card with a core requires core_points: " + card.name);
            }
        }
        read_float(card_node, "core_points", &card.core_points);
        read_float(card_node, "formation_spacing_meters", &card.formation_spacing_meters);
        if (const YAML::Node fill = card_node["fill"]) {
            reject(fill, {"entity_template", "min", "max", "points_each", "mount"});
            if (!fill["entity_template"] || !fill["min"] || !fill["max"] ||
                !fill["points_each"]) {
                throw std::runtime_error(
                    "patrol squad card fill requires entity_template, min, max "
                    "and points_each: " + card.name);
            }
            card.fill.entity_template_ref = fill["entity_template"].as<std::string>();
            card.fill.entity_template_id = entity_template_ref_from_yaml(
                fill["entity_template"], config.entity_templates);
            card.fill.min_count = fill["min"].as<std::uint32_t>();
            card.fill.max_count = fill["max"].as<std::uint32_t>();
            card.fill_points_each = fill["points_each"].as<float>();
            mounted(fill, card.name, &card.fill);
        }
        budget.cards.push_back(std::move(card));
    }
    // Unauthored, a wallet holds the dearest card full, so every card can be
    // bought full by a lone player.
    if (!node["bank_points"]) {
        for (const PatrolSquadCard& card : budget.cards) {
            budget.bank_points = std::max(budget.bank_points, patrol_card_full_cost(card));
        }
    }
    return budget;
}

// One patrol definition, from one file under patrol_template_dir.
PatrolDefinitionConfig patrol_definition_from_yaml(
    const YAML::Node& node,
    const GameServerGameplayConfig& config,
    const std::string& path,
    std::uint32_t source_kind) {
    reject_unknown_keys(
        node,
        {
            "id",
            "name",
            "area",
            "where",
            "squad_by_group_size",
            "seed",
            "interval_ticks",
            "level_time_ticks",
            "stages",
            "max_live_groups",
            "count",
            "composition",
            "formation_spacing_meters",
            "advance_speed_meters_per_second",
            "waypoint_radius_meters",
            "despawn_linger_ticks",
            "despawn_distance_meters",
            "max_detour_ratio",
            "route_attempts",
            "point_budget",
            "squad_cards",
        },
        path,
        source_kind,
        KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
    PatrolDefinitionConfig patrol;
    if (!node["id"] || !node["name"]) {
        throw std::runtime_error("patrol requires id and name");
    }
    patrol.id = node["id"].as<std::uint32_t>();
    patrol.name = node["name"].as<std::string>();
    if (patrol.id == 0) {
        throw std::runtime_error("patrol id must not be zero: " + path);
    }
    if (node["where"]) {
        if (node["area"]) {
            throw std::runtime_error(
                "patrol takes area or where, not both: " + path);
        }
        // Its own ceiling is groups_per_player; a max_live_groups beside it
        // would be read by nothing.
        if (node["max_live_groups"]) {
            throw std::runtime_error(
                "patrol where around_players replaces max_live_groups with "
                "groups_per_player: " +
                path);
        }
        patrol.placement = PatrolPlacementMode::kAroundPlayers;
        patrol.around_players =
            patrol_around_players_from_yaml(node["where"], path, source_kind);
    } else {
        patrol.area = patrol_area_from_yaml(node["area"], path, source_kind);
    }
    if (node["seed"]) {
        patrol.seed = node["seed"].as<std::uint32_t>();
    }
    if (node["interval_ticks"]) {
        patrol.interval_ticks = node["interval_ticks"].as<std::uint32_t>();
    }
    if (node["stages"] || node["level_time_ticks"]) {
        if (!node["stages"] || !node["level_time_ticks"]) {
            throw std::runtime_error(
                "patrol stages and level_time_ticks go together: " + path);
        }
        if (node["interval_ticks"]) {
            throw std::runtime_error(
                "patrol takes interval_ticks or stages, not both: " + path);
        }
        patrol.stages = patrol_stages_from_yaml(
            node["stages"], node["level_time_ticks"], path, source_kind);
        patrol.interval_ticks = patrol.stages.front().interval_ticks;
    }
    if (node["max_live_groups"]) {
        patrol.max_live_groups = node["max_live_groups"].as<std::uint32_t>();
    }
    if (node["formation_spacing_meters"]) {
        patrol.formation_spacing_meters =
            node["formation_spacing_meters"].as<float>();
    }
    if (node["advance_speed_meters_per_second"]) {
        patrol.group.advance_speed_meters_per_second =
            node["advance_speed_meters_per_second"].as<float>();
    }
    if (node["waypoint_radius_meters"]) {
        patrol.group.waypoint_radius_meters =
            node["waypoint_radius_meters"].as<float>();
    }
    if (node["despawn_linger_ticks"]) {
        patrol.despawn_linger_ticks =
            node["despawn_linger_ticks"].as<std::uint32_t>();
    }
    if (node["despawn_distance_meters"]) {
        patrol.despawn_distance_meters =
            node["despawn_distance_meters"].as<float>();
    }
    if (node["max_detour_ratio"]) {
        patrol.max_detour_ratio = node["max_detour_ratio"].as<float>();
    }
    if (node["route_attempts"]) {
        patrol.route_attempts = node["route_attempts"].as<std::uint32_t>();
    }
    if (node["point_budget"] || node["squad_cards"]) {
        if (!node["point_budget"] || !node["squad_cards"]) {
            throw std::runtime_error(
                "patrol point_budget and squad_cards go together: " + path);
        }
        if (!node["where"]) {
            throw std::runtime_error(
                "patrol point_budget needs where mode around_players: " + path);
        }
        if (node["count"] || node["composition"] || node["squad_by_group_size"] ||
            node["stages"] || node["level_time_ticks"] || node["interval_ticks"]) {
            throw std::runtime_error(
                "patrol point_budget replaces count, composition, "
                "squad_by_group_size, stages, level_time_ticks and "
                "interval_ticks: " + path);
        }
        patrol.trigger = PatrolSpawnTrigger::kPointBudget;
        patrol.point_budget = patrol_point_budget_from_yaml(
            node["point_budget"], node["squad_cards"], config, path, source_kind);
        // The envelope across cards, for anything that reads the band.
        patrol.count_min = std::numeric_limits<std::uint32_t>::max();
        patrol.count_max = 0;
        for (const PatrolSquadCard& card : patrol.point_budget.cards) {
            patrol.count_min = std::min(
                patrol.count_min, patrol_card_agents(card, card.fill.min_count));
            patrol.count_max = std::max(
                patrol.count_max, patrol_card_agents(card, card.fill.max_count));
        }
    } else if (node["squad_by_group_size"]) {
        if (node["count"] || node["composition"]) {
            throw std::runtime_error(
                "patrol takes squad_by_group_size or count and composition, "
                "not both: " +
                path);
        }
        patrol.squad_tiers = patrol_squad_tiers_from_yaml(
            node["squad_by_group_size"], config, path, source_kind);
        // The envelope across tiers, so anything still reading the
        // definition-wide band sees a bound that holds for every tier.
        patrol.count_min = patrol.squad_tiers.front().count_min;
        patrol.count_max = patrol.squad_tiers.front().count_max;
        for (const PatrolSquadTier& tier : patrol.squad_tiers) {
            patrol.count_min = std::min(patrol.count_min, tier.count_min);
            patrol.count_max = std::max(patrol.count_max, tier.count_max);
        }
    } else {
        patrol_count_from_yaml(
            node["count"], path, source_kind, &patrol.count_min,
            &patrol.count_max);
        patrol.composition = patrol_composition_from_yaml(
            node["composition"], config, path, source_kind);
    }
    // Unsatisfiable here means a catalog that does not load, rather than a
    // squad that quietly comes out the wrong size at run time.
    const std::string error = validate_patrol_definition(patrol);
    if (!error.empty()) {
        throw std::runtime_error(error + ": " + patrol.name);
    }
    return patrol;
}

void apply_catalog_patrol_config(
    const GameplayConfigSource& source,
    const std::string& base_path,
    const YAML::Node& document,
    GameServerGameplayConfig* config,
    const std::string& path) {
    const std::uint32_t source_kind = source.source_kind();
    const YAML::Node budget = document["patrol_budget"];
    if (budget) {
        reject_unknown_keys(
            budget,
            {"max_live_agents"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        if (budget["max_live_agents"]) {
            config->patrol_budget.max_live_agents =
                budget["max_live_agents"].as<std::uint32_t>();
        }
    }
    // Every definition is parsed and validated, listed or not: switching one
    // off in `patrols:` must not hide that it no longer loads.
    std::vector<PatrolDefinitionConfig> definitions;
    if (document["patrol_template_dir"]) {
        const std::string directory =
            source.resolve_path(base_path, document["patrol_template_dir"]);
        for (const std::string& file : source.list_yaml_files(directory)) {
            PatrolDefinitionConfig patrol = patrol_definition_from_yaml(
                source.load_yaml(file), *config, file, source_kind);
            // The file names the definition it holds, so a copied file whose
            // id was never changed is caught here rather than as a duplicate
            // somewhere else.
            const std::string stem =
                std::filesystem::path(file).stem().string();
            const std::string expected =
                std::to_string(patrol.id) + "_patrol_" + patrol.name;
            if (stem != expected) {
                throw std::runtime_error(
                    "patrol file must be named " + expected + ".yaml: " + file);
            }
            for (const PatrolDefinitionConfig& existing : definitions) {
                if (existing.id == patrol.id) {
                    throw std::runtime_error(
                        "duplicate patrol id " + std::to_string(patrol.id) +
                        ": " + file);
                }
            }
            definitions.push_back(std::move(patrol));
        }
    }
    const YAML::Node patrols = document["patrols"];
    if (!patrols) {
        return;
    }
    if (!patrols.IsSequence()) {
        throw std::runtime_error("patrols must be a sequence: " + path);
    }
    std::unordered_set<std::uint32_t> listed_ids;
    for (const YAML::Node& entry : patrols) {
        if (entry["id"] || entry["name"]) {
            throw std::runtime_error(
                "patrols lists ids now; each definition is a file under "
                "patrol_template_dir: " +
                path);
        }
        reject_unknown_keys(
            entry,
            {"ids"},
            path,
            source_kind,
            KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG);
        const YAML::Node ids = entry["ids"];
        if (!ids || !ids.IsSequence()) {
            throw std::runtime_error(
                "patrols entry requires an ids sequence: " + path);
        }
        // Listed order is run order.
        for (const YAML::Node& id_node : ids) {
            const std::uint32_t id = id_node.as<std::uint32_t>();
            if (!listed_ids.insert(id).second) {
                throw std::runtime_error(
                    "patrol id " + std::to_string(id) +
                    " is listed twice: " + path);
            }
            const auto found = std::find_if(
                definitions.begin(),
                definitions.end(),
                [id](const PatrolDefinitionConfig& definition) {
                    return definition.id == id;
                });
            if (found == definitions.end()) {
                throw std::runtime_error(
                    "patrol id " + std::to_string(id) +
                    " is listed but no file under patrol_template_dir "
                    "defines it: " +
                    path);
            }
            config->patrols.push_back(*found);
        }
    }
}


}  // namespace

KernelQuat euler_rotation(const EulerDegrees& e) {
    const auto axis = [](float degrees, float x, float y, float z) {
        const float h = degrees * kDegreesToRadians * 0.5f, s = std::sin(h);
        return KernelQuat{x * s, y * s, z * s, std::cos(h)};
    };
    const auto multiply = [](const KernelQuat& a, const KernelQuat& b) {
        return KernelQuat{
            a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    };
    return multiply(axis(e.yaw, 0, 1, 0), multiply(axis(e.pitch, 1, 0, 0), axis(e.roll, 0, 0, 1)));
}

std::uint64_t compute_gameplay_catalog_hash(const WeaponCatalogConfig& weapons) {
    std::uint64_t hash = kFnvOffsetBasis;
    hash_scalar(&hash, weapons.catalog_version);
    for (std::size_t index = 0; index < weapons.definitions.size(); ++index) {
        if (!weapons.configured[index]) {
            continue;
        }
        const auto canonical_index = static_cast<std::uint32_t>(index);
        hash_scalar(&hash, canonical_index);
        hash_string(&hash, weapons.names[index]);
        hash_scalar(&hash, weapons.projectile_sync_modes[index]);
        hash_scalar(&hash, weapons.collider_template_ids[index]);
        hash_scalar(&hash, weapons.has_category[index]);
        hash_scalar(&hash, weapons.categories[index]);
        hash_scalar(&hash, weapons.harmless[index]);
        hash_scalar(&hash, weapons.destroy_when_empty[index]);
        hash_weapon(&hash, weapons.definitions[index]);
    }
    return hash == 0 ? kFnvOffsetBasis : hash;
}

std::uint64_t compute_gameplay_catalog_hash(
    const GameServerGameplayConfig& config) {
    std::uint64_t hash = compute_gameplay_catalog_hash(config.weapons);
    std::vector<PropPopulationRuleConfig> prop_population_rules =
        config.prop_population_rules;
    std::sort(
        prop_population_rules.begin(),
        prop_population_rules.end(),
        [](const PropPopulationRuleConfig& lhs,
           const PropPopulationRuleConfig& rhs) {
            return lhs.definition.population_group_id <
                rhs.definition.population_group_id;
        });
    for (const PropPopulationRuleConfig& rule : prop_population_rules) {
        hash_string(&hash, rule.name);
        hash_scalar(&hash, rule.definition.population_group_id);
        hash_scalar(&hash, rule.definition.max_alive);
        hash_scalar(&hash, rule.definition.cleanup_runs_on_destroy);
    }
    std::vector<ActionGraphTemplateConfig> action_graph_templates =
        config.action_graph_templates;
    std::sort(
        action_graph_templates.begin(),
        action_graph_templates.end(),
        [](const ActionGraphTemplateConfig& lhs,
           const ActionGraphTemplateConfig& rhs) {
            return lhs.id < rhs.id;
        });
    for (const ActionGraphTemplateConfig& graph : action_graph_templates) {
        hash_string(&hash, graph.id);
        for (const ActionGraphParameterConfig& parameter : graph.parameters) {
            hash_string(&hash, parameter.name);
            hash_scalar(&hash, parameter.has_default);
            hash_string(&hash, parameter.default_value);
            hash_scalar(&hash, parameter.default_strength_pair.has_value());
            if (parameter.default_strength_pair.has_value()) {
                hash_scalar(&hash, (*parameter.default_strength_pair)[0]);
                hash_scalar(&hash, (*parameter.default_strength_pair)[1]);
            }
            hash_scalar(&hash, parameter.default_vec3.has_value());
            if (parameter.default_vec3.has_value()) {
                hash_scalar(&hash, parameter.default_vec3->x);
                hash_scalar(&hash, parameter.default_vec3->y);
                hash_scalar(&hash, parameter.default_vec3->z);
            }
        }
        for (const ActionGraphActionConfig& action : graph.actions) {
            hash_string(&hash, action.action_type);
            hash_string(&hash, action.projectile_template_parameter);
            hash_string(&hash, action.entity_template_parameter);
            hash_string(&hash, action.position_parameter);
            hash_string(&hash, action.direction_parameter);
            hash_string(&hash, action.owner_parameter);
            hash_string(&hash, action.target_parameter);
            hash_string(&hash, action.amount_parameter);
            hash_string(&hash, action.strength_parameter);
            hash_string(&hash, action.status_parameter);
            hash_string(&hash, action.operation_parameter);
            hash_string(&hash, action.value_parameter);
            hash_scalar(&hash, action.lockout_ticks);
            hash_string(&hash, action.lockout_ticks_parameter);
            hash_scalar(&hash, action.cancel_fall ? 1u : 0u);
            hash_string(&hash, action.cancel_fall_parameter);
            hash_scalar(&hash, action.stagger.has_value());
            hash_scalar(&hash, action.stagger.value_or(0.0f));
            hash_string(&hash, action.item_template_ref);
            hash_scalar(&hash, action.quantity);
            hash_scalar(&hash, action.condition_type);
            hash_scalar(&hash, action.possibility_percent);
            hash_string(&hash, action.possibility_parameter);
            hash_scalar(&hash, action.spawn_lifetime_ticks);
            hash_scalar(&hash, action.repeat_count_min);
            hash_scalar(&hash, action.repeat_count_max);
            hash_float(&hash, action.repeat_scatter_radius);
            hash_scalar(&hash, action.repeat_line);
            hash_scalar(&hash, action.repeat_cylinder);
            hash_scalar(&hash, action.repeat_stagger_lifetime_ticks);
            hash_string(&hash, action.anchor_parameter);
            hash_scalar(&hash, action.pull_mode);
            hash_float(&hash, action.pull_distance);
            hash_scalar(&hash, action.pull_airtime_ticks);
            hash_float(&hash, action.pull_max_speed);
            hash_scalar(&hash, action.ui_id);
            hash_scalar(&hash, action.spawn_placement);
            hash_float(&hash, action.pull_strength);
            hash_string(&hash, action.pull_distance_parameter);
            hash_string(&hash, action.pull_airtime_ticks_parameter);
            hash_string(&hash, action.pull_max_speed_parameter);
            hash_string(&hash, action.pull_strength_parameter);
            hash_string(&hash, action.ui_id_parameter);
            hash_string(&hash, action.spawn_placement_parameter);
            hash_float(&hash, action.status_strength);
            hash_string(&hash, action.status_strength_parameter);
            hash_string(&hash, action.reserve_refill_count_parameter);
            hash_string(&hash, action.reserve_refill_percent_parameter);
            hash_string(&hash, action.spawn_lifetime_ticks_parameter);
            hash_string(&hash, action.repeat_count_parameter);
            hash_string(&hash, action.repeat_scatter_radius_parameter);
            hash_string(&hash, action.repeat_stagger_lifetime_ticks_parameter);
            hash_scalar(&hash, action.reserve_refill_count);
            hash_scalar(&hash, action.reserve_refill_percent);
            hash_float(&hash, action.damage_taken_multiplier);
            hash_scalar(&hash, action.health_floor_percent);
            hash_string(&hash, action.collider_parameter);
            hash_string(&hash, action.lock_mode);
            hash_string(&hash, action.lock_mode_parameter);
            hash_float(&hash, action.lock_origin_lift);
            hash_string(&hash, action.lock_origin_lift_parameter);
            hash_scalar(&hash, action.lock_repeat_count);
            hash_scalar(&hash, action.lock_repeat_interval_ticks);
            hash_string(&hash, action.lock_repeat_count_parameter);
            hash_string(&hash, action.lock_repeat_interval_ticks_parameter);
        }
    }
    std::vector<StatusEffectTemplateConfig> status_effect_templates =
        config.status_effect_templates;
    std::sort(
        status_effect_templates.begin(), status_effect_templates.end(),
        [](const StatusEffectTemplateConfig& lhs,
           const StatusEffectTemplateConfig& rhs) {
            return lhs.status_effect_id < rhs.status_effect_id;
        });
    for (const StatusEffectTemplateConfig& status : status_effect_templates) {
        hash_scalar(&hash, status.status_effect_id);
        hash_string(&hash, status.name);
        hash_scalar(&hash, status.channel_id);
        hash_string(&hash, status.channel_name);
        hash_scalar(&hash, status.duration_ticks);
        hash_scalar(&hash, status.interval_ticks);
        hash_scalar(&hash, status.replacement_policy);
        hash_scalar(&hash, status.max_stacks);
        hash_scalar(&hash, status.refresh_on_stack);
        const auto hash_trigger = [&](const TriggerBindingConfig& trigger) {
            hash_string(&hash, trigger.action_graph_ref);
            for (const auto& parameter : trigger.parameters) {
                hash_string(&hash, parameter.first);
                hash_string(&hash, parameter.second);
            }
        };
        hash_trigger(status.on_apply_trigger);
        hash_trigger(status.on_tick_trigger);
        hash_trigger(status.on_expire_trigger);
    }
    std::vector<ActionTemplateConfig> action_templates = config.action_templates;
    std::sort(
        action_templates.begin(),
        action_templates.end(),
        [](const ActionTemplateConfig& lhs, const ActionTemplateConfig& rhs) {
            return lhs.definition.action_template_id <
                   rhs.definition.action_template_id;
        });
    for (const ActionTemplateConfig& action_template : action_templates) {
        hash_string(&hash, action_template.name);
        hash_action_template(&hash, action_template.definition);
    }
    std::vector<ItemTemplateConfig> item_templates = config.item_templates;
    std::sort(
        item_templates.begin(),
        item_templates.end(),
        [](const ItemTemplateConfig& lhs, const ItemTemplateConfig& rhs) {
            return lhs.definition.item_template_id <
                rhs.definition.item_template_id;
        });
    for (const ItemTemplateConfig& item : item_templates) {
        const KernelItemTemplateDefinition& definition = item.definition;
        hash_string(&hash, item.name);
        hash_scalar(&hash, definition.item_template_id);
        hash_scalar(&hash, definition.item_mode);
        hash_scalar(&hash, definition.max_stack);
        hash_scalar(&hash, definition.capability_flags);
        hash_scalar(&hash, definition.entity_template_id);
        hash_float(&hash, definition.interaction_range);
        hash_scalar(&hash, definition.line_of_sight_required);
        hash_scalar(&hash, definition.line_of_sight_blocking_mask);
        hash_scalar(&hash, definition.throw_policy.mode);
        hash_scalar(
            &hash,
            definition.throw_policy.trajectory_projectile_template_id);
        hash_scalar(&hash, definition.use_policy.quantity_cost);
        hash_scalar(&hash, definition.use_policy.charge_field_id);
        hash_scalar(&hash, definition.use_policy.cooldown_ticks);
        hash_scalar(&hash, definition.use_policy.destroy_when_empty);
        hash_scalar(&hash, definition.is_weapon);
        hash_scalar(&hash, definition.weapon_id);
        hash_scalar(&hash, definition.weapon_category);
        hash_scalar(&hash, definition.default_drop_tag);
        hash_scalar(&hash, definition.portable_state_field_count);
        for (std::uint32_t index = 0;
             index < definition.portable_state_field_count;
             ++index) {
            const KernelPortableStateFieldDefinition& field =
                definition.portable_state_fields[index];
            hash_scalar(&hash, field.field_id);
            hash_scalar(&hash, field.type);
            hash_scalar(&hash, field.world_projection);
            hash_scalar(&hash, field.uint32_default);
            hash_float(&hash, field.float_default);
            hash_scalar(&hash, field.bool_default);
        }
        hash_string(&hash, item.item_used_trigger.action_graph_ref);
        for (const auto& parameter : item.item_used_trigger.parameters) {
            hash_string(&hash, parameter.first);
            hash_string(&hash, parameter.second);
        }
    }
    hash_scalar(&hash, config.player.actor_template_id);
    hash_scalar(&hash, static_cast<std::uint32_t>(config.scene_props.size()));
    hash_scalar(&hash, static_cast<std::uint32_t>(config.scene_items.size()));
    for (const SceneItemConfig& scene_item : config.scene_items) {
        hash_scalar(&hash, scene_item.item_template_id);
        hash_scalar(&hash, scene_item.quantity);
        hash_float(&hash, scene_item.position.x);
        hash_float(&hash, scene_item.position.y);
        hash_float(&hash, scene_item.position.z);
    }
    for (const ScenePropConfig& scene_prop : config.scene_props) {
        hash_scalar(&hash, scene_prop.entity_template_id);
        hash_float(&hash, scene_prop.position.x);
        hash_float(&hash, scene_prop.position.y);
        hash_float(&hash, scene_prop.position.z);
        hash_float(&hash, scene_prop.rotation.x);
        hash_float(&hash, scene_prop.rotation.y);
        hash_float(&hash, scene_prop.rotation.z);
        hash_float(&hash, scene_prop.rotation.w);
        hash_scalar(&hash, static_cast<std::uint32_t>(scene_prop.grounded));
    }
    // Barriers are predicted against, so both ends must agree on them.
    hash_scalar(&hash, static_cast<std::uint32_t>(config.player_barriers.size()));
    for (const KernelPlayerBarrierBox& box : config.player_barriers) {
        hash_float(&hash, box.center.x);
        hash_float(&hash, box.center.y);
        hash_float(&hash, box.center.z);
        hash_float(&hash, box.half_extents.x);
        hash_float(&hash, box.half_extents.y);
        hash_float(&hash, box.half_extents.z);
        hash_float(&hash, box.yaw_radians);
    }
    {
        const LevelArrivalParams& p = config.level_gate.arrival_choice;
        for (const EulerDegrees* e : {&p.ground, &p.flat_hatch, &p.sky_hatch}) {
            hash_float(&hash, e->roll);
            hash_float(&hash, e->pitch);
            hash_float(&hash, e->yaw);
        }
        for (const float v : {p.sky_hatch_height_meters, p.flat_hatch_height_meters, p.flat_radius_meters, p.flat_range_meters, p.hatch_radius_meters,
                 p.hatch_range_meters, p.stamp_reach_radius_meters}) {
            hash_float(&hash, v);
        }
    }
    for (const SceneGatePose* gate : {&config.level_gate.entrance, &config.level_gate.arrival}) {
        hash_scalar(&hash, static_cast<std::uint32_t>(gate->authored));
        hash_float(&hash, gate->position.x);
        hash_float(&hash, gate->position.y);
        hash_float(&hash, gate->position.z);
        hash_float(&hash, gate->forward.x);
        hash_float(&hash, gate->forward.z);
    }
    hash_scalar(&hash, static_cast<std::uint32_t>(config.map_edge_barrier.enabled));
    hash_float(&hash, config.map_edge_barrier.height_meters);
    hash_float(&hash, config.map_edge_barrier.thickness_meters);
    hash_float(&hash, config.map_edge_barrier.segment_meters);
    hash_float(&hash, config.map_edge_barrier.inset_meters);
    hash_float(&hash, config.player.respawn.delay_seconds);
    hash_float(&hash, config.player.respawn.height_offset_meters);
    hash_float(&hash, config.player.respawn.invulnerable_seconds);
    hash_scalar(&hash, config.player.respawn.team_revive_times);
    hash_scalar(&hash, config.player.respawn.revives_per_player);
    hash_scalar(&hash, config.player.respawn.max_team_revives);
    hash_scalar(&hash, config.objective.defeat_enemies);
    hash_scalar(&hash, config.level_nests.entity_template_id);
    hash_scalar(&hash, config.level_nests.max_count);
    hash_scalar(&hash, config.player.has_spawn_position);
    hash_float(&hash, config.player.spawn_position.x);
    hash_float(&hash, config.player.spawn_position.y);
    hash_float(&hash, config.player.spawn_position.z);
    hash_float(&hash, config.player.fall_death_height_meters);
    hash_scalar(
        &hash,
        static_cast<std::uint32_t>(
            config.preload_director_template_ids.size()));
    for (const std::uint32_t template_id :
         config.preload_director_template_ids) {
        hash_scalar(&hash, template_id);
    }
    hash_scalar(&hash, config.agent_command_peer_cooldown_ticks);
    hash_scalar(&hash, static_cast<std::uint32_t>(config.agent_routes.size()));
    for (const AgentRouteConfig& route : config.agent_routes) {
        hash_scalar(&hash, static_cast<std::uint32_t>(route.id));
        hash_string(&hash, route.name);
        hash_scalar(&hash, static_cast<std::uint32_t>(route.waypoints.size()));
        for (const KernelVec3& waypoint : route.waypoints) {
            hash_vec3(&hash, waypoint);
        }
    }
    for (const PatrolDefinitionConfig& patrol : config.patrols) {
        hash_scalar(&hash, patrol.id);
        hash_string(&hash, patrol.name);
        hash_scalar(&hash, static_cast<std::uint32_t>(patrol.area.shape));
        hash_vec3(&hash, patrol.area.center);
        hash_vec3(&hash, patrol.area.half_extents);
        hash_scalar(&hash, patrol.seed);
        hash_scalar(&hash, static_cast<std::uint32_t>(patrol.trigger));
        hash_scalar(&hash, patrol.interval_ticks);
        hash_scalar(&hash, static_cast<std::uint32_t>(patrol.stages.size()));
        for (const PatrolStageConfig& stage : patrol.stages) {
            hash_scalar(&hash, stage.from_ticks);
            hash_scalar(&hash, stage.interval_ticks);
            hash_scalar(&hash, stage.live_squads);
        }
        hash_scalar(&hash, patrol.max_live_groups);
        hash_scalar(&hash, static_cast<std::uint32_t>(patrol.composition_mode));
        hash_scalar(&hash, patrol.count_min);
        hash_scalar(&hash, patrol.count_max);
        hash_float(&hash, patrol.formation_spacing_meters);
        hash_float(&hash, patrol.group.advance_speed_meters_per_second);
        hash_float(&hash, patrol.group.waypoint_radius_meters);
        hash_scalar(&hash, patrol.despawn_linger_ticks);
        hash_float(&hash, patrol.despawn_distance_meters);
        hash_float(&hash, patrol.max_detour_ratio);
        hash_scalar(&hash, patrol.route_attempts);
        for (const SpawnCompositionEntry& entry : patrol.composition) {
            hash_string(&hash, entry.entity_template_ref);
            hash_scalar(&hash, entry.entity_template_id);
            hash_scalar(&hash, entry.min_count);
            hash_scalar(&hash, entry.max_count);
        }
        hash_scalar(&hash, static_cast<std::uint32_t>(patrol.placement));
        const PatrolAroundPlayersConfig& around = patrol.around_players;
        hash_float(&hash, around.ring_min_meters);
        hash_float(&hash, around.ring_max_meters);
        hash_float(&hash, around.pass_within_meters);
        hash_float(&hash, around.exit_spread_degrees);
        hash_float(&hash, around.group_radius_meters);
        hash_float(&hash, around.groups_per_member);
        hash_float(&hash, around.groups_per_player);
        hash_scalar(&hash, around.floor_interval_ticks);
        const PatrolPointBudgetConfig& points = patrol.point_budget;
        hash_scalar(&hash, static_cast<std::uint32_t>(points.income.size()));
        for (const PatrolIncomeKeypoint& key : points.income) {
            hash_scalar(&hash, key.at_ticks);
            hash_float(&hash, key.points_per_second);
            hash_float(&hash, key.live_points);
        }
        hash_float(&hash, points.extra_member_share);
        hash_float(&hash, points.transfer_cap);
        hash_float(&hash, points.bank_points);
        hash_float(&hash, points.max_live_points);
        hash_float(&hash, points.combat_income_share);
        hash_scalar(&hash, points.combat_exit_ticks);
        hash_float(&hash, points.combat_store_points);
        hash_float(&hash, points.combat_release_share);
        hash_scalar(&hash, static_cast<std::uint32_t>(points.cards.size()));
        for (const PatrolSquadCard& card : points.cards) {
            hash_string(&hash, card.name);
            hash_scalar(&hash, card.weight);
            hash_scalar(&hash, card.from_ticks);
            hash_float(&hash, card.core_points);
            hash_float(&hash, card.fill_points_each);
            hash_scalar(&hash, static_cast<std::uint32_t>(card.core.size()));
            for (const SpawnCompositionEntry& entry : card.core) {
                hash_scalar(&hash, entry.entity_template_id);
                hash_scalar(&hash, entry.min_count);
                hash_scalar(&hash, entry.mount_template_id);
            }
            hash_float(&hash, card.formation_spacing_meters);
            hash_scalar(&hash, card.fill.mount_template_id);
            hash_scalar(&hash, card.fill.entity_template_id);
            hash_scalar(&hash, card.fill.min_count);
            hash_scalar(&hash, card.fill.max_count);
        }
        hash_scalar(&hash, static_cast<std::uint32_t>(patrol.squad_tiers.size()));
        for (const PatrolSquadTier& tier : patrol.squad_tiers) {
            hash_scalar(&hash, tier.members_min);
            hash_scalar(&hash, tier.members_max);
            hash_scalar(&hash, tier.count_min);
            hash_scalar(&hash, tier.count_max);
            hash_scalar(&hash, static_cast<std::uint32_t>(tier.composition.size()));
            for (const SpawnCompositionEntry& entry : tier.composition) {
                hash_string(&hash, entry.entity_template_ref);
                hash_scalar(&hash, entry.entity_template_id);
                hash_scalar(&hash, entry.min_count);
                hash_scalar(&hash, entry.max_count);
            }
        }
    }
    const PlayableBoundsConfig& playable = config.map.playable_bounds;
    hash_scalar(&hash, playable.authored ? 1u : 0u);
    hash_float(&hash, playable.min_x);
    hash_float(&hash, playable.min_z);
    hash_float(&hash, playable.max_x);
    hash_float(&hash, playable.max_z);
    for (const GameRuleConfig& rule : config.game_rules) {
        hash_scalar(&hash, rule.director_template_id);
        hash_string(&hash, rule.name);
        hash_scalar(&hash, rule.tick_interval);
        for (const GameRuleNodeConfig& node : rule.nodes) {
            hash_scalar(&hash, node.node_id);
            hash_scalar(&hash, static_cast<std::uint32_t>(node.condition_type));
            hash_scalar(&hash, node.condition_group_id);
            hash_scalar(&hash, node.condition_count);
            for (const std::uint32_t next : node.next_node_ids) {
                hash_scalar(&hash, next);
            }
            hash_scalar(&hash, node.has_spawn_effect ? 1u : 0u);
            hash_scalar(&hash, node.spawn.group_id);
            hash_scalar(&hash, node.spawn.count);
            hash_scalar(&hash, node.spawn.entity_template_id);
            hash_vec3(&hash, node.spawn.position);
            hash_float(&hash, node.spawn.radius);
            hash_scalar(&hash, node.spawn.seed);
            hash_game_rule_hold(&hash, node.hold_ticks, node.hold_radius, node.assault);
            hash_scalar(&hash, node.wait_ticks);
            hash_scalar(&hash, node.patrols_last_stage ? 1u : 0u);
            hash_scalar(&hash, node.patrol_combat ? 1u : 0u);
            hash_game_rule_altar(&hash, node.guards, node.reward);
            hash_scalar(&hash, node.boss.entity_template_id);
            hash_float(&hash, node.boss.distance_meters);
            hash_scalar(&hash, node.boss.time_limit_ticks);
            hash_float(&hash, node.boss.combat_radius);
            hash_game_rule_boss_extra(&hash, node.boss);
            hash_scalar(&hash, node.optional ? 1u : 0u);
            for (const SpawnCompositionEntry& entry : node.boss.after_charge_assault.composition) {
                hash_scalar(&hash, entry.entity_template_id);
            }
        }
        hash_game_rule_altars(&hash, rule.altars);
        hash_scalar(&hash, rule.hold_drop_item_id);
        hash_scalar(&hash, rule.hold_drop_count);
    }
    for (const WorldRuleSpawnConfig& rule : config.world_rule_spawns) {
        hash_scalar(&hash, rule.director_template_id);
        hash_string(&hash, rule.name);
        hash_scalar(&hash, rule.spawn_entity_template_id);
        hash_scalar(&hash, rule.spawn_actor_template_id);
        hash_scalar(&hash, rule.target_count);
        hash_vec3(&hash, rule.position);
        hash_float(&hash, rule.radius);
        hash_scalar(&hash, rule.tick_interval);
    }
    hash_scalar(&hash, config.patrol_budget.max_live_agents);
    hash_scalar(&hash, config.reinforce_budget.max_live_agents);
    hash_scalar(&hash, config.agent_budget.max_live_agents);
    hash_string(&hash, config.navigation_mesh.entry_path);
    hash_scalar(
        &hash,
        static_cast<std::uint32_t>(config.navigation_mesh.artifact.size()));
    hash_string(&hash, config.static_collision_scene.entry_path);
    if (config.terrain.enabled) {
        hash_string(&hash, config.terrain.recipe_entry_path);
        hash_scalar(&hash, terrain::terrain_library_hash(config.terrain.library));
        if (config.terrain.fixed_placements.has_value()) {
            for (const terrain::FixedPlacement& f : *config.terrain.fixed_placements) {
                hash_scalar(&hash, f.stamp);
                hash_scalar(&hash, static_cast<std::uint32_t>(f.x_cells));
                hash_scalar(&hash, static_cast<std::uint32_t>(f.z_cells));
                hash_scalar(&hash, static_cast<std::uint32_t>(f.turns) | (f.mirror ? 0x100u : 0u) |
                    (f.has_base ? 0x200u : 0u));
                hash_scalar(&hash, static_cast<std::uint32_t>(f.base_cm));
            }
        }
        // Stamp barriers are predicted against; their sites decide what a
        // level holds. Both ends must read the same.
        for (const StampContentConfig& content : config.terrain.stamp_contents) {
            hash_scalar(&hash, static_cast<std::uint32_t>(content.has_sites));
            hash_scalar(&hash, static_cast<std::uint32_t>(content.sites.size()));
            for (const StampSiteDefinition& site : content.sites) {
                hash_scalar(&hash, static_cast<std::uint32_t>(site.options.size()));
                for (const StampSiteOptionConfig& option : site.options) {
                    hash_scalar(&hash, option.weight);
                    hash_scalar(&hash, option.entity_template_id);
                    hash_float(&hash, option.position.x);
                    hash_float(&hash, option.position.y);
                    hash_float(&hash, option.position.z);
                    hash_float(&hash, option.rotation.x);
                    hash_float(&hash, option.rotation.y);
                    hash_float(&hash, option.rotation.z);
                    hash_float(&hash, option.rotation.w);
                    hash_scalar(&hash, static_cast<std::uint32_t>(option.grounded));
                }
            }
            for (const StampPlacementLimit& limit : content.per_map_limits) {
                hash_scalar(&hash, limit.entity_template_id);
                hash_scalar(&hash, limit.min);
                hash_scalar(&hash, limit.max);
            }
            for (const KernelPlayerBarrierBox& box : content.player_barriers) {
                hash_float(&hash, box.center.x);
                hash_float(&hash, box.center.y);
                hash_float(&hash, box.center.z);
                hash_float(&hash, box.half_extents.x);
                hash_float(&hash, box.half_extents.y);
                hash_float(&hash, box.half_extents.z);
                hash_float(&hash, box.yaw_radians);
            }
        }
    }
    hash_scalar(&hash, config.static_collision_scene.scene_id);
    hash_scalar(&hash, config.static_collision_scene.collider_id);
    hash_scalar(&hash, config.static_collision_scene.collision_layer);
    // The templates as written, in file order (the order is their wire id):
    // two builds that would load a level differently disagree here, even
    // though neither resolves a template to load the catalog.
    hash_scalar(&hash, static_cast<std::uint32_t>(config.scene_templates.size()));
    for (const SceneTemplateRef& scene : config.scene_templates) {
        hash_scalar(&hash, scene.id);
        hash_string(&hash, scene.name);
        hash_string(&hash, scene.overlay_yaml);
    }
    hash_string(&hash, config.scene_template);
    hash_string(&hash, config.start_scene);
    std::vector<SkeletonAssetConfig> skeleton_assets = config.skeleton_assets;
    std::sort(
        skeleton_assets.begin(),
        skeleton_assets.end(),
        [](const SkeletonAssetConfig& lhs, const SkeletonAssetConfig& rhs) {
            return lhs.skeleton_asset_id < rhs.skeleton_asset_id;
        });
    for (const SkeletonAssetConfig& asset : skeleton_assets) {
        hash_scalar(&hash, asset.skeleton_asset_id);
        hash_scalar(&hash, asset.content_hash);
        hash_scalar(
            &hash,
            static_cast<std::uint32_t>(asset.bones.size()));
        // The authored .rig.yaml is not covered by content_hash, which is the
        // .ozz bytes alone, so it has to be folded in here or a rig edit would
        // reuse a cached bundle.
        hash_string(&hash, asset.forward_axis);
        hash_string(&hash, asset.root_bone);
        hash_string(&hash, asset.body_bone);
        hash_vec3(&hash, asset.knee_hinge_local);
        hash_scalar(&hash, static_cast<std::uint32_t>(asset.legs.size()));
        for (const RigLegConfig& leg : asset.legs) {
            hash_string(&hash, leg.id);
            hash_scalar(&hash, leg.hip_bone_index);
            hash_scalar(&hash, leg.knee_bone_index);
            hash_scalar(&hash, leg.foot_bone_index);
            hash_vec3(&hash, leg.pole_local);
        }
        hash_scalar(
            &hash,
            static_cast<std::uint32_t>(asset.colliders.size()));
        for (const RigColliderConfig& collider : asset.colliders) {
            hash_string(&hash, collider.bone);
            hash_string(&hash, collider.leg_id);
            hash_scalar(&hash, collider.bone_index);
            hash_scalar(&hash, collider.shape_type);
            hash_scalar(&hash, collider.hit_zone);
            hash_scalar(&hash, collider.has_hit_zone ? 1u : 0u);
        }
    }
    std::vector<ActorTemplateConfig> actor_templates = config.actor_templates;
    std::sort(
        actor_templates.begin(),
        actor_templates.end(),
        [](const ActorTemplateConfig& lhs, const ActorTemplateConfig& rhs) {
            return lhs.actor_template_id < rhs.actor_template_id;
        });
    for (const ActorTemplateConfig& actor_template : actor_templates) {
        hash_actor_template(&hash, actor_template);
    }
    std::vector<EntityTemplateConfig> entity_templates = config.entity_templates;
    std::sort(
        entity_templates.begin(),
        entity_templates.end(),
        [](const EntityTemplateConfig& lhs, const EntityTemplateConfig& rhs) {
            return lhs.actor_template_id < rhs.actor_template_id;
        });
    for (const EntityTemplateConfig& entity_template : entity_templates) {
        hash_actor_template(&hash, entity_template);
    }
    std::vector<ColliderTemplateConfig> templates = config.colliders.templates;
    std::sort(
        templates.begin(),
        templates.end(),
        [](const ColliderTemplateConfig& lhs, const ColliderTemplateConfig& rhs) {
            return lhs.definition.template_id < rhs.definition.template_id;
        });
    for (const ColliderTemplateConfig& collider_template : templates) {
        hash_collider_template(&hash, collider_template);
    }
    std::vector<ProjectileTemplateConfig> projectile_templates =
        config.projectile_templates;
    std::sort(
        projectile_templates.begin(),
        projectile_templates.end(),
        [](const ProjectileTemplateConfig& lhs,
           const ProjectileTemplateConfig& rhs) {
            return lhs.definition.projectile_template_id <
                   rhs.definition.projectile_template_id;
        });
    for (const ProjectileTemplateConfig& projectile_template : projectile_templates) {
        hash_projectile_template(&hash, projectile_template);
    }
    return hash == 0 ? kFnvOffsetBasis : hash;
}

GameServerGameplayConfig default_game_server_gameplay_config() {
    return load_gameplay_config_from_catalog_file(kDefaultGameplayCatalogPath);
}

GameServerGameplayConfig default_game_server_gameplay_config(std::uint16_t start_scene) {
    return load_start_scene_config_from_catalog_file(kDefaultGameplayCatalogPath, start_scene);
}

GameServerGameplayConfig load_gameplay_config_from_weapon_template_directory(
    const std::string& directory) {
    const FilesystemGameplayConfigSource source;
    return load_gameplay_config_from_weapon_template_source(source, directory);
}

GameServerGameplayConfig load_gameplay_config_from_catalog_file(
    const std::string& path) {
    const FilesystemGameplayConfigSource source;
    return load_gameplay_config_from_catalog_source(source, path);
}

GameServerGameplayConfig load_gameplay_config_from_bundle_memory(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path,
    const std::string& map_variant) {
    const MemoryZipGameplayConfigSource source(bundle_bytes, bundle_size);
    return load_gameplay_config_from_catalog_source(source, entry_path, map_variant);
}

GameServerGameplayConfig load_scene_template_config_from_bundle_memory(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path,
    const std::string& scene_template) {
    if (scene_template.empty()) {
        throw std::runtime_error("scene template name is empty: " + entry_path);
    }
    const MemoryZipGameplayConfigSource source(bundle_bytes, bundle_size);
    return load_gameplay_config_from_catalog_source(source, entry_path, {}, scene_template);
}

GameServerGameplayConfig load_start_scene_config_from_bundle_memory(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path,
    std::uint16_t start_scene) {
    const MemoryZipGameplayConfigSource source(bundle_bytes, bundle_size);
    return load_gameplay_config_from_catalog_source(source, entry_path, {}, {}, start_scene);
}

GameServerGameplayConfig load_start_scene_config_from_catalog_file(
    const std::string& path,
    std::uint16_t start_scene) {
    const FilesystemGameplayConfigSource source;
    return load_gameplay_config_from_catalog_source(source, path, {}, {}, start_scene);
}

GameServerGameplayConfig load_scene_template_config_from_catalog_file(
    const std::string& path,
    const std::string& scene_template) {
    if (scene_template.empty()) {
        throw std::runtime_error("scene template name is empty: " + path);
    }
    const FilesystemGameplayConfigSource source;
    return load_gameplay_config_from_catalog_source(source, path, {}, scene_template);
}

// The file counterpart of load_gameplay_bundle_entry_bytes. A catalog names
// its scene and its navmesh relative to itself, which inside the bundle means
// relative to the archive root; on disk it means relative to the catalog file.
// The two agree because the bake writes mesh_assets/jolt and mesh_assets/recast
// and the bundle genrule copies them to the same place.
std::vector<std::uint8_t> load_gameplay_catalog_file_entry_bytes(
    const std::string& catalog_path,
    const std::string& entry_path) {
    if (catalog_path.empty() || entry_path.empty()) {
        throw std::runtime_error("gameplay catalog entry request is empty");
    }
    const FilesystemGameplayConfigSource source;
    std::filesystem::path resolved = entry_path;
    if (resolved.is_relative()) {
        resolved =
            std::filesystem::path(source.parent_path(catalog_path)) / resolved;
    }
    return source.load_bytes(resolved.lexically_normal().string());
}

std::vector<std::uint8_t> load_gameplay_bundle_entry_bytes(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path) {
    if (bundle_bytes == nullptr || bundle_size == 0 || entry_path.empty()) {
        throw std::runtime_error("gameplay bundle entry request is empty");
    }
    const std::string normalized_entry = normalize_archive_path(entry_path);
    struct ZipStreamCloser {
        void operator()(struct zip_t* zip) const { zip_stream_close(zip); }
    };
    std::unique_ptr<struct zip_t, ZipStreamCloser> archive(zip_stream_open(
        reinterpret_cast<const char*>(bundle_bytes),
        bundle_size,
        0,
        'r'));
    if (!archive) {
        throw std::runtime_error("failed to open gameplay catalog bundle");
    }
    const ssize_t total_entries = zip_entries_total(archive.get());
    for (ssize_t index = 0; index < total_entries; ++index) {
        if (zip_entry_openbyindex(
                archive.get(), static_cast<std::size_t>(index)) != 0) {
            throw std::runtime_error("failed to open gameplay bundle entry");
        }
        const char* entry_name = zip_entry_name(archive.get());
        const bool matches = entry_name != nullptr &&
            normalize_archive_path(entry_name) == normalized_entry;
        if (!matches) {
            zip_entry_close(archive.get());
            continue;
        }
        if (zip_entry_issymlink(archive.get()) || zip_entry_isdir(archive.get())) {
            throw std::runtime_error(
                "gameplay bundle collision entry is not a regular file: " +
                normalized_entry);
        }
        const unsigned long long entry_size = zip_entry_size(archive.get());
        if (entry_size > KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES) {
            throw std::runtime_error(
                "gameplay bundle collision entry exceeds size limit: " +
                normalized_entry);
        }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(entry_size));
        if (!bytes.empty()) {
            const ssize_t read_size = zip_entry_noallocread(
                archive.get(), bytes.data(), bytes.size());
            if (read_size != static_cast<ssize_t>(bytes.size())) {
                throw std::runtime_error(
                    "failed to read gameplay bundle entry: " + normalized_entry);
            }
        }
        zip_entry_close(archive.get());
        return bytes;
    }
    throw DataLoadError(
        KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_MISSING_BUNDLE_ENTRY,
        "missing collision asset in bundle: " + normalized_entry,
        normalized_entry,
        {},
        KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE);
}

const AgentRouteConfig* find_agent_route(
    const GameServerGameplayConfig& config,
    std::uint16_t id) {
    for (const AgentRouteConfig& route : config.agent_routes) {
        if (route.id == id) return &route;
    }
    return nullptr;
}

const ActorTemplateConfig* find_actor_template(
    const GameServerGameplayConfig& config,
    std::uint32_t actor_template_id) {
    for (const ActorTemplateConfig& actor_template : config.actor_templates) {
        if (actor_template.actor_template_id == actor_template_id) {
            return &actor_template;
        }
    }
    return nullptr;
}

std::uint32_t weapon_charge_ticks(
    const GameServerGameplayConfig& config,
    std::uint16_t weapon_id) {
    if (weapon_id > UINT8_MAX || !config.weapons.configured[weapon_id]) {
        return 0u;
    }
    const std::uint32_t fire_action =
        config.weapons.definitions[weapon_id].fire_action_template_id;
    for (const ActionTemplateConfig& action : config.action_templates) {
        if (action.definition.action_template_id == fire_action) {
            return action.definition.trigger_mode == KernelActionTriggerMode_Charge
                ? action.definition.commit_offset_ticks
                : 0u;
        }
    }
    return 0u;
}

std::uint32_t weapon_commit_offset_ticks(
    const GameServerGameplayConfig& config,
    std::uint16_t weapon_id) {
    if (weapon_id > UINT8_MAX || !config.weapons.configured[weapon_id]) {
        return 0u;
    }
    const std::uint32_t fire_action =
        config.weapons.definitions[weapon_id].fire_action_template_id;
    for (const ActionTemplateConfig& action : config.action_templates) {
        if (action.definition.action_template_id == fire_action) {
            return action.definition.commit_offset_ticks;
        }
    }
    return 0u;
}

std::uint8_t active_weapon_id(const ActorTemplateConfig& actor_template) {
    if (actor_template.weapon_slot_count == 0 ||
        actor_template.active_weapon_slot >= actor_template.weapon_slot_count) {
        return 0;
    }
    return static_cast<std::uint8_t>(
        actor_template.weapon_ids[actor_template.active_weapon_slot]);
}

// Where derived projectiles may come from and what they may lead to. A client
// derives a chain from its root, so the root must be something it is sent
// and whose every input it holds: a stationary marker a targeted strike
// landed (spawned with no launch salt). Below the root everything is derived
// and ends on the static world, so no link depends on an actor.
void validate_derived_projectiles(
    const GameServerGameplayConfig& config,
    std::vector<std::string>* errors) {
    const auto find = [&config](std::uint32_t id) -> const ProjectileTemplateConfig* {
        for (const ProjectileTemplateConfig& candidate : config.projectile_templates) {
            if (candidate.definition.projectile_template_id == id) {
                return &candidate;
            }
        }
        return nullptr;
    };
    const auto is_derived = [](const ProjectileTemplateConfig& projectile) {
        return projectile.definition.mechanics.replication ==
            KernelProjectileReplication_Derived;
    };
    std::vector<std::uint32_t> strike_roots;
    for (std::size_t id = 0; id < config.weapons.definitions.size(); ++id) {
        if (!config.weapons.configured[id]) {
            continue;
        }
        const KernelWeaponMechanicsDefinition& weapon = config.weapons.definitions[id];
        const ProjectileTemplateConfig* fired = find(weapon.projectile_template_id);
        if (fired != nullptr && is_derived(*fired)) {
            errors->push_back(
                "a weapon cannot fire a derived projectile; it needs a "
                "replicated root: " + fired->name);
        }
        if (weapon.fire_mode == KernelWeaponFireMode_TargetedStrike ||
            weapon.fire_mode == KernelWeaponFireMode_TargetedStrikeSurface ||
            weapon.fire_mode == KernelWeaponFireMode_TargetedStrikeActor) {
            strike_roots.push_back(weapon.projectile_template_id);
        }
    }

    for (const ProjectileTemplateConfig& parent : config.projectile_templates) {
        const KernelProjectileMechanicsDefinition& mechanics =
            parent.definition.mechanics;
        const bool parent_derived = is_derived(parent);
        const bool strike_root =
            std::find(strike_roots.begin(), strike_roots.end(),
                      parent.definition.projectile_template_id) !=
                strike_roots.end() &&
            is_stationary_marker(mechanics);
        for (const KernelActionTriggerDefinition* trigger :
             {&mechanics.expired_trigger, &mechanics.projectile_impact_trigger}) {
            const bool impact = trigger == &mechanics.projectile_impact_trigger;
            for (std::uint32_t index = 0;
                 index < trigger->action_count &&
                 index < KERNEL_MAX_ACTION_GRAPH_ACTIONS;
                 ++index) {
                const KernelActionDefinition& action = trigger->actions[index];
                if (action.action_type !=
                    KernelEntityTriggerActionType_SpawnProjectile) {
                    continue;
                }
                const ProjectileTemplateConfig* child =
                    find(action.spawn_projectile_template_id);
                if (child == nullptr) {
                    continue;
                }
                if (parent_derived && !is_derived(*child)) {
                    errors->push_back(
                        "a derived projectile may only spawn derived ones: " +
                        parent.name + " -> " + child->name);
                }
                if (!is_derived(*child)) {
                    continue;
                }
                if (!parent_derived && !strike_root) {
                    errors->push_back(
                        "a derived projectile must descend from a stationary "
                        "marker a targeted_strike weapon lands: " +
                        parent.name + " -> " + child->name);
                }
                // An area effect's impact fires once per target it finds --
                // a fact only the server has.
                if (impact && mechanics.projectile_type ==
                                  KernelProjectileType_AreaEffect) {
                    errors->push_back(
                        "an area effect's impact cannot spawn a derived "
                        "projectile: " + parent.name + " -> " + child->name);
                }
            }
        }
    }

    // Entity and item triggers are not a root anyone derives from.
    const auto binds_derived = [&](const TriggerBindingConfig& binding) {
        for (const auto& parameter : binding.parameters) {
            for (const ProjectileTemplateConfig& candidate :
                 config.projectile_templates) {
                if (is_derived(candidate) && parameter.second == candidate.name) {
                    return true;
                }
            }
        }
        return false;
    };
    for (const EntityTemplateConfig& entity : config.entity_templates) {
        for (const TriggerBindingConfig* binding : {
                 &entity.activated_trigger,
                 &entity.collision_trigger,
                 &entity.health_depleted_trigger,
                 &entity.destroy_entity_trigger,
             }) {
            if (binds_derived(*binding)) {
                errors->push_back(
                    "an entity trigger cannot spawn a derived projectile: " +
                    entity.name);
            }
        }
    }
    for (const ItemTemplateConfig& item : config.item_templates) {
        if (binds_derived(item.item_used_trigger)) {
            errors->push_back(
                "an item trigger cannot spawn a derived projectile: " + item.name);
        }
    }
}

// Whether a spawn source's behavior suits the template it spawns (plan
// D1, §6.4). A sentry is for a stationary template, everything else for one
// that moves. The parser has already tied routes to patrol.
void validate_controller_spec(
    const GameServerGameplayConfig& config,
    const AgentControllerSpec& spec,
    std::uint32_t template_id,
    const std::string& where,
    std::vector<std::string>* errors) {
    if (spec.empty()) {
        return;
    }
    const ActorTemplateConfig* actor_template =
        find_actor_template(config, template_id);
    if (actor_template == nullptr ||
        actor_template->default_controller_role == AgentControllerRole::kNone) {
        errors->push_back(where + " behavior names a template with no ai");
        return;
    }
    const AgentControllerRole role = spec.role != AgentControllerRole::kNone
        ? spec.role
        : !spec.route.empty() ? AgentControllerRole::kPatrol
                              : actor_template->default_controller_role;
    const bool sentry_template =
        actor_template->default_controller_role == AgentControllerRole::kSentry;
    if (role == AgentControllerRole::kSentry && !sentry_template) {
        errors->push_back(
            where + " behavior sentry on a template that moves: " +
            actor_template->name);
    }
    if (role != AgentControllerRole::kSentry && sentry_template) {
        errors->push_back(
            where + " behavior " +
            (role == AgentControllerRole::kPatrol   ? "patrol"
             : role == AgentControllerRole::kSquad  ? "squad"
             : role == AgentControllerRole::kHunter ? "hunter"
                                                    : "guard") +
            " on a sentry template: " + actor_template->name);
    }
    if (!spec.route.empty() && role != AgentControllerRole::kPatrol) {
        errors->push_back(
            where + " behavior.route needs a patrol: " + actor_template->name);
    }
}

std::vector<std::string> validate_gameplay_config(
    const GameServerGameplayConfig& config) {
    std::vector<std::string> errors;
    for (const GameRuleConfig& rule : config.game_rules) {
        std::vector<GameRuleNodeConfig> nodes = rule.nodes;
        if (rule.altars.authored()) {
            const std::string why = validate_altars(config, rule.altars);
            if (!why.empty()) errors.push_back("game_rule " + rule.name + " altars: " + why);
            for (const GameRuleAltarsConfig::Unlock& unlock : rule.altars.unlocks) nodes.push_back(unlock.node);
        }
        for (const GameRuleNodeConfig& node : nodes) {
            for (const GameRuleSpawnAnchor& anchor : node.spawn.at) {
                if (anchor.point.empty()) continue;
                const auto& group = config.terrain.layout.group;
                if (!group.has_value() || std::none_of(group->points.begin(), group->points.end(),
                        [&](const terrain::LayoutGroup::Point& p) { return p.name == anchor.point; })) {
                    errors.push_back("game_rule " + rule.name + " spawn_group.at names no point of terrain stamps.group: " + anchor.point);
                }
            }
            validate_controller_spec(
                config, node.spawn.controller, node.spawn.entity_template_id,
                "game_rule " + rule.name + " spawn_group", &errors);
            AgentControllerSpec charge;
            charge.role = AgentControllerRole::kLockTarget;
            for (const SpawnCompositionEntry& entry : node.assault.composition) {
                validate_controller_spec(
                    config, charge, entry.entity_template_id,
                    "game_rule " + rule.name + " assault", &errors);
            }
            // The door is the portal's, the units the node's: only together can
            // they say whether every unit gets out.
            const auto check_portal = [&](std::uint32_t template_id, const std::string& ref,
                                          const std::vector<SpawnCompositionEntry>& units,
                                          const std::string& what) {
                if (template_id == 0u) return;
                const auto portal = std::find_if(
                    config.entity_templates.begin(), config.entity_templates.end(),
                    [template_id](const EntityTemplateConfig& candidate) {
                        return candidate.actor_template_id == template_id;
                    });
                if (portal == config.entity_templates.end() || !portal->spawner.authored ||
                    portal->spawner.trigger != SpawnerTrigger::kOnRequest) {
                    errors.push_back(
                        "game_rule " + rule.name + " " + what + " portal is not a spawner "
                        "with trigger on_request: " + ref);
                    return;
                }
                const std::string placement = validate_spawner_entry_placement(config, *portal, units);
                if (!placement.empty()) {
                    errors.push_back(
                        "game_rule " + rule.name + " " + what + " portal " + ref + ": " + placement);
                }
            };
            check_portal(
                node.assault.portal_template_id, node.assault.portal_ref, node.assault.composition, "assault");
            std::vector<SpawnCompositionEntry> guards;
            for (const GameRuleGuardEntry& entry : node.guards.members) {
                guards.push_back({entry.entity_template_ref, entry.entity_template_id, entry.count, entry.count});
            }
            check_portal(node.guards.portal_template_id, node.guards.portal_ref, guards, "guards");
        }
    }
    for (const WorldRuleSpawnConfig& rule : config.world_rule_spawns) {
        validate_controller_spec(
            config, rule.controller,
            rule.spawn_entity_template_id != 0u ? rule.spawn_entity_template_id
                                                : rule.spawn_actor_template_id,
            "world_rule " + rule.name, &errors);
    }
    for (const SpawnerCarrierConfig& carrier : config.spawner_carriers) {
        for (const SpawnCompositionEntry& entry : carrier.spawner.composition) {
            validate_controller_spec(
                config, carrier.spawner.controller, entry.entity_template_id,
                "spawner on " + carrier.name, &errors);
        }
    }
    // A squad makes every member squad; the definition names no behavior.
    const AgentControllerSpec patrol_member{AgentControllerRole::kSquad, {}};
    for (const PatrolDefinitionConfig& patrol : config.patrols) {
        for (const SpawnCompositionEntry& entry : patrol.composition) {
            validate_controller_spec(
                config, patrol_member, entry.entity_template_id,
                "patrol " + patrol.name, &errors);
        }
        // Tiered, the mix is in the tiers and `composition` is empty.
        for (const PatrolSquadTier& tier : patrol.squad_tiers) {
            for (const SpawnCompositionEntry& entry : tier.composition) {
                validate_controller_spec(
                    config, patrol_member, entry.entity_template_id,
                    "patrol " + patrol.name, &errors);
            }
        }
        // Point-budget, it is in the cards.
        for (const PatrolSquadCard& card : patrol.point_budget.cards) {
            for (const SpawnCompositionEntry& entry : card.core) {
                validate_controller_spec(
                    config, patrol_member, entry.entity_template_id,
                    "patrol " + patrol.name, &errors);
            }
            // A mount walks the route for its rider.
            std::vector<SpawnCompositionEntry> entries = card.core;
            entries.push_back(card.fill);
            for (const SpawnCompositionEntry& entry : entries) {
                if (entry.mount_template_id == 0u) continue;
                validate_controller_spec(
                    config, patrol_member, entry.mount_template_id,
                    "patrol " + patrol.name, &errors);
            }
            if (card.fill.entity_template_id != 0u) {
                validate_controller_spec(
                    config, patrol_member, card.fill.entity_template_id,
                    "patrol " + patrol.name, &errors);
            }
        }
    }
    std::vector<std::uint32_t> prop_population_rule_ids;
    std::vector<std::string> prop_population_rule_names;
    for (const PropPopulationRuleConfig& rule :
         config.prop_population_rules) {
        if (rule.definition.struct_size <
                sizeof(KernelPropPopulationRuleDefinition) ||
            rule.definition.population_group_id == 0u ||
            rule.definition.max_alive == 0u ||
            rule.definition.max_alive > 256u || rule.name.empty() ||
            std::find(
                prop_population_rule_ids.begin(),
                prop_population_rule_ids.end(),
                rule.definition.population_group_id) !=
                prop_population_rule_ids.end() ||
            std::find(
                prop_population_rule_names.begin(),
                prop_population_rule_names.end(),
                rule.name) != prop_population_rule_names.end()) {
            errors.push_back("prop population rule must be valid and unique");
        }
        prop_population_rule_ids.push_back(
            rule.definition.population_group_id);
        prop_population_rule_names.push_back(rule.name);
    }
    for (const EntityTemplateConfig& entity_template :
         config.entity_templates) {
        if (!std::isfinite(entity_template.force_resistance) ||
            entity_template.force_resistance < 0.0f) {
            errors.push_back("force_resistance must be finite and non-negative");
        }
        if (!stagger_profile_is_authorable(
                entity_template.stagger.threshold,
                entity_template.stagger.per_damage,
                entity_template.stagger.decay_per_tick,
                entity_template.stagger.duration_ticks,
                entity_template.stagger.immunity_ticks)) {
            errors.push_back(
                "stagger threshold, per_damage and decay_per_tick must be finite and non-negative, and a positive threshold needs duration_ticks and immunity_ticks within KERNEL_MAX_STAGGER_TICKS: " +
                entity_template.name);
        }
        if (entity_template.knockdown_recovery_ticks >
            KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS) {
            errors.push_back(
                "knockdown recovery_ticks must be within KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS: " +
                entity_template.name);
        }
        if (entity_template.entity_type != KernelEntityType_Prop &&
            (entity_template.prop.lifetime_ticks != 0u ||
             entity_template.prop.population_group_id != 0u)) {
            errors.push_back("only prop templates may declare lifecycle");
        }
        if (entity_template.prop.importance != 0u &&
            entity_template.prop.population_group_id == 0u) {
            errors.push_back("prop lifecycle importance requires a population group");
        }
        if (entity_template.prop.population_group_id != 0u &&
            std::find(
                prop_population_rule_ids.begin(),
                prop_population_rule_ids.end(),
                entity_template.prop.population_group_id) ==
                prop_population_rule_ids.end()) {
            errors.push_back(
                "prop lifecycle must reference a valid population group");
        }
    }
    for (const ItemTemplateConfig& item : config.item_templates) {
        if (item.definition.entity_template_id == 0u) {
            continue;
        }
        const auto entity_template = std::find_if(
            config.entity_templates.begin(),
            config.entity_templates.end(),
            [&](const EntityTemplateConfig& candidate) {
                return candidate.actor_template_id ==
                    item.definition.entity_template_id;
            });
        if (entity_template != config.entity_templates.end() &&
            (entity_template->prop.lifetime_ticks != 0u ||
             entity_template->prop.population_group_id != 0u)) {
            errors.push_back(
                "item-backed prop must not declare lifecycle or population");
        }
        // A thrown prop is only ever swept against the world through its
        // on_collision binding. Without terrain in that mask nothing lands
        // it: it falls through the ground for good, cannot be picked up, and
        // the item is lost (measured, thrown_potion_test).
        if (item.definition.is_weapon != 0u &&
            (item.definition.item_mode != KernelItemMode_Stateful ||
             (item.definition.capability_flags &
              (KernelItemCapability_Consumable | KernelItemCapability_Throwable)) != 0u)) {
            errors.push_back(
                "weapon item must be stateful and neither consumable nor "
                "throwable: " + item.name);
        }
        if (entity_template != config.entity_templates.end() &&
            item.definition.throw_policy.mode ==
                KernelItemThrowMode_IdentityPreserving &&
            (entity_template->collision_trigger_mask &
             KERNEL_COLLISION_LAYER_TERRAIN) == 0u) {
            errors.push_back(
                "throwable item prop needs on_collision with terrain in its "
                "collision_mask, or a throw never lands: " + item.name);
        }
    }
    for (const SceneItemConfig& scene_item : config.scene_items) {
        const auto item = std::find_if(
            config.item_templates.begin(),
            config.item_templates.end(),
            [&scene_item](const ItemTemplateConfig& candidate) {
                return candidate.definition.item_template_id == scene_item.item_template_id;
            });
        if (item == config.item_templates.end() ||
            item->definition.entity_template_id == 0u || scene_item.quantity == 0u ||
            scene_item.quantity > item->definition.max_stack ||
            !std::isfinite(scene_item.position.x) ||
            !std::isfinite(scene_item.position.y) ||
            !std::isfinite(scene_item.position.z)) {
            errors.push_back(
                "scene item must name an item with a world prop, a quantity within "
                "its max_stack, at a finite position: " + scene_item.item_template_ref);
        }
    }
    for (const ScenePropConfig& scene_prop : config.scene_props) {
        const auto entity_template = std::find_if(
            config.entity_templates.begin(),
            config.entity_templates.end(),
            [&scene_prop](const EntityTemplateConfig& candidate) {
                return candidate.actor_template_id == scene_prop.entity_template_id;
            });
        // A training target is a fixture of the map, whether prop or agent.
        if (entity_template == config.entity_templates.end() ||
            (entity_template->entity_type != KernelEntityType_Prop &&
             !entity_template->training_target.any()) ||
            !std::isfinite(scene_prop.position.x) ||
            !std::isfinite(scene_prop.position.y) ||
            !std::isfinite(scene_prop.position.z)) {
            errors.push_back("scene prop must name a prop template at a finite position");
        }
    }
    for (const EntityTemplateConfig& entity_template : config.entity_templates) {
        for (const InventorySlotConfig& weapon : entity_template.loadout_weapon_options) {
            const auto item = std::find_if(
                config.item_templates.begin(),
                config.item_templates.end(),
                [&weapon](const ItemTemplateConfig& candidate) {
                    return candidate.definition.item_template_id ==
                        weapon.item_template_id;
                });
            if (item == config.item_templates.end() ||
                item->definition.is_weapon == 0u) {
                errors.push_back(
                    "loadout weapon must name a weapon item: " +
                    entity_template.name + " " + weapon.item_template_ref);
            }
        }
        for (const InventorySlotConfig& option : entity_template.loadout_options) {
            const auto item = std::find_if(
                config.item_templates.begin(),
                config.item_templates.end(),
                [&option](const ItemTemplateConfig& candidate) {
                    return candidate.definition.item_template_id ==
                        option.item_template_id;
                });
            if (item != config.item_templates.end() &&
                item->definition.is_weapon != 0u) {
                errors.push_back(
                    "a weapon item is offered under loadout weapons, not options: " +
                    entity_template.name + " " + option.item_template_ref);
            }
            // A loadout is replayed on every respawn; a quest item handed out
            // again each time would never be the one of a kind it is.
            if (item != config.item_templates.end() &&
                item->definition.default_drop_tag != KERNEL_DROP_TAG_NONE) {
                errors.push_back(
                    "a quest item cannot be a loadout option: " +
                    entity_template.name + " " + option.item_template_ref);
            }
        }
        if (!entity_template.camp_stock.empty() &&
            (entity_template.entity_type != KernelEntityType_Prop ||
             entity_template.shelter_capacity == 0u)) {
            // Only those inside see the stock, so a camp nobody can enter
            // would hold it for no one.
            errors.push_back(
                "camp stock needs a prop template with a shelter: " +
                entity_template.name);
        }
        for (const InventorySlotConfig& entry : entity_template.camp_stock) {
            const auto item = std::find_if(
                config.item_templates.begin(),
                config.item_templates.end(),
                [&entry](const ItemTemplateConfig& candidate) {
                    return candidate.definition.item_template_id ==
                        entry.item_template_id;
                });
            if (item == config.item_templates.end()) {
                errors.push_back(
                    "camp stock entry must reference a valid item: " +
                    entity_template.name + " " + entry.item_template_ref);
                continue;
            }
            if (entry.quantity == 0 ||
                entry.quantity > item->definition.max_stack ||
                (item->definition.item_mode == KernelItemMode_Stateful &&
                 entry.quantity != 1)) {
                errors.push_back(
                    "camp stock quantity must be 1 to the item's max_stack: " +
                    entity_template.name + " " + entry.item_template_ref);
            }
            // What a camp hands out is a consumable resource, never a quest
            // item or a map weapon (D22).
            if (item->definition.default_drop_tag != KERNEL_DROP_TAG_NONE) {
                errors.push_back(
                    "a quest item cannot be camp stock: " +
                    entity_template.name + " " + entry.item_template_ref);
            }
        }
        if (!entity_template.loadout_options.empty() &&
            entity_template.entity_type != KernelEntityType_Prop) {
            errors.push_back(
                "only prop templates may offer a loadout: " + entity_template.name);
        }
        for (const InventorySlotConfig& option : entity_template.loadout_options) {
            const auto item = std::find_if(
                config.item_templates.begin(),
                config.item_templates.end(),
                [&option](const ItemTemplateConfig& candidate) {
                    return candidate.definition.item_template_id ==
                        option.item_template_id;
                });
            if (item == config.item_templates.end()) {
                errors.push_back(
                    "loadout option must reference a valid item: " +
                    entity_template.name + " " + option.item_template_ref);
                continue;
            }
            if (option.quantity == 0 ||
                option.quantity > item->definition.max_stack ||
                (item->definition.item_mode == KernelItemMode_Stateful &&
                 option.quantity != 1)) {
                errors.push_back(
                    "loadout option quantity must be 1 to the item's max_stack: " +
                    entity_template.name + " " + option.item_template_ref);
            }
        }
        if (entity_template.prop.throw_trajectory_projectile_template_id != 0u &&
            (entity_template.collision_trigger_mask &
             KERNEL_COLLISION_LAYER_TERRAIN) == 0u) {
            errors.push_back(
                "throwable prop needs on_collision with terrain in its "
                "collision_mask, or a throw never lands: " +
                entity_template.name);
        }
    }
    const StaticCollisionSceneConfig& static_scene =
        config.static_collision_scene;
    const bool has_static_scene = !static_scene.entry_path.empty() ||
        static_scene.scene_id != 0u || static_scene.collider_id != 0u ||
        static_scene.collision_layer != 0u;
    if (has_static_scene &&
        ((static_scene.entry_path.empty() && !config.terrain.enabled) || static_scene.scene_id == 0u ||
         static_scene.collider_id == 0u ||
         static_scene.collision_layer != KERNEL_STATIC_COLLISION_LAYER_TERRAIN)) {
        errors.push_back("static collision scene must be valid");
    }
    std::vector<std::uint32_t> action_template_ids;
    std::vector<std::string> action_template_names;
    for (const ActionTemplateConfig& action_template : config.action_templates) {
        if (action_template.name.empty() ||
            !valid_action_template_definition(action_template.definition)) {
            errors.push_back("action template must be valid");
        }
        if (std::find(
                action_template_ids.begin(),
                action_template_ids.end(),
                action_template.definition.action_template_id) !=
            action_template_ids.end()) {
            errors.push_back("action template id must be unique");
        }
        if (std::find(
                action_template_names.begin(),
                action_template_names.end(),
                action_template.name) != action_template_names.end()) {
            errors.push_back("action template name must be unique");
        }
        action_template_ids.push_back(action_template.definition.action_template_id);
        action_template_names.push_back(action_template.name);
    }
    for (std::size_t index = 0; index < config.weapons.definitions.size(); ++index) {
        if (!config.weapons.configured[index]) {
            continue;
        }
        const KernelWeaponMechanicsDefinition& weapon =
            config.weapons.definitions[index];
        if (weapon.weapon_id != index) {
            errors.push_back("weapon id must match catalog index");
        }
        if (!validate_weapon_mechanics(weapon)) {
            errors.push_back("weapon mechanics must be valid");
        }
        if (weapon.fire_action_template_id != 0u &&
            std::find(
                action_template_ids.begin(),
                action_template_ids.end(),
                weapon.fire_action_template_id) == action_template_ids.end()) {
            errors.push_back("weapon action template reference must be valid");
        }
        if (weapon.reload_action_template_id == 0u ||
            std::find(
                action_template_ids.begin(),
                action_template_ids.end(),
                weapon.reload_action_template_id) == action_template_ids.end()) {
            errors.push_back("weapon reload action template reference must be valid");
        }
        if (config.weapons.projectile_sync_modes[index] >
            KernelProjectileSyncMode_ServerSnapshotOnly) {
            errors.push_back("projectile sync mode must be valid");
        }
        // A targeted strike lands a marker, which collides with nothing and
        // so has no collider to bind.
        if (config.weapons.collider_template_ids[index] == 0 &&
            weapon.fire_mode != KernelWeaponFireMode_TargetedStrike &&
            weapon.fire_mode != KernelWeaponFireMode_TargetedStrikeSurface &&
            weapon.fire_mode != KernelWeaponFireMode_TargetedStrikeActor) {
            errors.push_back("weapon collider template binding must be valid");
        }
    }
    if (config.actor_templates.empty()) {
        errors.push_back("actor templates must not be empty");
    }
    std::vector<std::uint32_t> actor_template_ids;
    std::vector<std::string> actor_template_names;
    for (const ActorTemplateConfig& actor_template : config.actor_templates) {
        if (actor_template.actor_template_id == 0 || actor_template.name.empty() ||
            actor_template.entity_type != kEntityTypeActor ||
            (actor_template.actor_type != kActorTypePlayer &&
             actor_template.actor_type != kActorTypeAgent) ||
            actor_template.collider_template_id == 0 ||
            actor_template.health.hp == 0 ||
            actor_template.health.max_hp == 0 ||
            actor_template.health.hp > actor_template.health.max_hp ||
            actor_template.move_speed_meters_per_second <= 0.0f ||
            actor_template.movement_controller_type >
                KernelMovementControllerType_Hover ||
            (actor_template.movement_controller_type ==
                 KernelMovementControllerType_Hover &&
             (!std::isfinite(actor_template.movement_hover_height_meters) ||
              actor_template.movement_hover_height_meters <= 0.0f ||
              !std::isfinite(
                  actor_template.movement_hover_vertical_speed_meters_per_second) ||
              actor_template.movement_hover_vertical_speed_meters_per_second <=
                  0.0f)) ||
            actor_template.movement_controller_type ==
                KernelMovementControllerType_None ||
            actor_template.movement_collider_template_id == 0u ||
            actor_template.movement_max_slope_degrees <= 0.0f ||
            actor_template.movement_max_slope_degrees >= 90.0f ||
            actor_template.movement_step_height < 0.0f ||
            actor_template.movement_ground_probe_distance <= 0.0f ||
            actor_template.movement_ground_snap_distance < 0.0f ||
            (actor_template.skeleton.enabled &&
             (!std::isfinite(
                  actor_template.movement_max_yaw_degrees_per_second) ||
              actor_template.movement_max_yaw_degrees_per_second <= 0.0f)) ||
            actor_template.hitbox_half_extents.x <= 0.0f ||
            actor_template.hitbox_half_extents.y <= 0.0f ||
            actor_template.hitbox_half_extents.z <= 0.0f ||
            // Only a player may be unarmed, and then slot 0 names nothing.
            (actor_template.weapon_slot_count == 0 &&
             actor_template.actor_type != kActorTypePlayer) ||
            actor_template.weapon_slot_count > actor_template.weapon_ids.size() ||
            (actor_template.weapon_slot_count == 0
                 ? actor_template.active_weapon_slot != 0
                 : actor_template.active_weapon_slot >=
                       actor_template.weapon_slot_count)) {
            errors.push_back("actor template must be valid");
        }
        for (std::uint8_t slot = 0; slot < actor_template.weapon_slot_count; ++slot) {
            const std::uint32_t weapon_id = actor_template.weapon_ids[slot];
            if (weapon_id > UINT8_MAX ||
                !config.weapons.configured[weapon_id]) {
                errors.push_back("actor template weapon slot must reference a valid weapon");
            }
        }
        const bool has_inventory = actor_template.inventory_slot_capacity != 0 ||
            !actor_template.inventory_slots.empty();
        if (has_inventory && actor_template.actor_type != kActorTypePlayer) {
            errors.push_back("only player actor templates may configure inventory");
        }
        if (has_inventory &&
            (actor_template.inventory_slot_capacity == 0 ||
             actor_template.inventory_slots.size() >
                 actor_template.inventory_slot_capacity)) {
            errors.push_back("actor template inventory capacity must be valid");
        }
        for (const InventorySlotConfig& slot : actor_template.inventory_slots) {
            const auto item = std::find_if(
                config.item_templates.begin(),
                config.item_templates.end(),
                [&slot](const ItemTemplateConfig& candidate) {
                    return candidate.definition.item_template_id ==
                        slot.item_template_id;
                });
            if (item == config.item_templates.end()) {
                errors.push_back(
                    "actor template inventory slot must reference a valid item");
                continue;
            }
            if (slot.quantity == 0 ||
                slot.quantity > item->definition.max_stack ||
                (item->definition.item_mode == KernelItemMode_Stateful &&
                 slot.quantity != 1)) {
                errors.push_back("actor template inventory quantity must be valid");
            }
        }
        if (actor_template.actor_type == kActorTypeAgent &&
            (actor_template.sentry.weapon_id > UINT8_MAX ||
             !config.weapons.configured[actor_template.sentry.weapon_id] ||
             !actor_template_has_weapon(
                 actor_template,
                 static_cast<std::uint8_t>(
                     actor_template.sentry.weapon_id)) ||
             actor_template.sentry.alert_ticks == 0 ||
             actor_template.sentry.forget_ticks == 0 ||
             actor_template.sentry.ballistic_retry_cooldown_ticks == 0 ||
             actor_template.sentry.patrol_rotation_interval_ticks == 0 ||
             actor_template.sentry.patrol_rotation_min_degrees <= 0.0f ||
             actor_template.sentry.patrol_rotation_max_degrees <
                 actor_template.sentry.patrol_rotation_min_degrees)) {
            errors.push_back("agent sentry actor template must be valid");
        }
        if (actor_template.actor_type == kActorTypeAgent &&
            actor_template.ai_controller_type == KernelAiControllerType_Chaser &&
            (!std::isfinite(actor_template.chaser.stop_distance_meters) ||
             !std::isfinite(actor_template.chaser.resume_distance_meters) ||
             !std::isfinite(actor_template.chaser.input_magnitude) ||
             actor_template.chaser.stop_distance_meters < 0.0f ||
             // Equal thresholds make the agent start and stop on alternating
             // ticks once it arrives.
             actor_template.chaser.resume_distance_meters <=
                 actor_template.chaser.stop_distance_meters ||
             actor_template.chaser.input_magnitude <= 0.0f ||
             actor_template.chaser.input_magnitude > 1.0f ||
             !std::isfinite(actor_template.chaser.spacing_meters) ||
             actor_template.chaser.spacing_meters < 0.0f ||
             !std::isfinite(actor_template.chaser.attack_range_meters) ||
             // Zero is the no-gate default, so only a negative one is wrong.
             actor_template.chaser.attack_range_meters < 0.0f ||
             // Holding persists out to resume_distance, so a resume beyond the
             // attack range leaves a band where the agent has stopped chasing
             // and cannot yet attack: it parks and does nothing until the
             // target walks far enough to restart the chase. Only checked when
             // a range is authored at all -- zero means no gate and no band.
             (actor_template.chaser.attack_range_meters > 0.0f &&
              actor_template.chaser.resume_distance_meters >
                  actor_template.chaser.attack_range_meters) ||
             !std::isfinite(actor_template.sentry.move_speed_meters_per_second) ||
             actor_template.sentry.move_speed_meters_per_second <= 0.0f)) {
            errors.push_back("agent chaser actor template must be valid");
        }
        // A leap is opt-in: max_distance_meters zero leaves the rest unread.
        if (const AgentLeapTuning& leap = actor_template.chaser.leap;
            actor_template.actor_type == kActorTypeAgent &&
            actor_template.ai_controller_type == KernelAiControllerType_Chaser &&
            leap.max_distance_meters != 0.0f &&
            (!std::isfinite(leap.min_distance_meters) ||
             !std::isfinite(leap.max_distance_meters) ||
             !std::isfinite(leap.landing_distance_meters) ||
             !std::isfinite(leap.apex_meters) ||
             !std::isfinite(leap.max_horizontal_speed_meters_per_second) ||
             !std::isfinite(leap.max_rise_meters) ||
             leap.max_rise_meters < 0.0f ||
             leap.landing_distance_meters < 0.0f ||
             // It has to cover ground: a band that starts at or inside the
             // landing distance leaps backwards, or not at all.
             leap.min_distance_meters <= leap.landing_distance_meters ||
             leap.max_distance_meters <= leap.min_distance_meters ||
             // Landing outside the attack range means walking after all.
             (actor_template.chaser.attack_range_meters > 0.0f &&
              leap.landing_distance_meters >
                  actor_template.chaser.attack_range_meters) ||
             leap.apex_meters < 0.0f ||
             leap.max_horizontal_speed_meters_per_second < 0.0f ||
             // Nothing to work its airtime out from.
             (leap.apex_meters == 0.0f &&
              leap.max_horizontal_speed_meters_per_second == 0.0f) ||
             leap.attack_lead_ticks > KERNEL_MAX_IMPULSE_LOCKOUT_TICKS)) {
            errors.push_back("agent chaser leap must be valid");
        }
        // A charge is opt-in the same way. Its weapon has to be one the agent
        // carries: the kernel strikes with the loadout's own definition, and
        // refuses a charge with any other.
        if (const AgentChargeTuning& charge = actor_template.chaser.charge;
            actor_template.actor_type == kActorTypeAgent &&
            actor_template.ai_controller_type == KernelAiControllerType_Chaser &&
            charge.max_distance_meters != 0.0f &&
            (!std::isfinite(charge.min_distance_meters) ||
             !std::isfinite(charge.max_distance_meters) ||
             !std::isfinite(charge.speed_meters_per_second) ||
             !std::isfinite(charge.overshoot_meters) ||
             charge.min_distance_meters < 0.0f ||
             charge.max_distance_meters <= charge.min_distance_meters ||
             !(charge.speed_meters_per_second > 0.0f) ||
             charge.overshoot_meters < 0.0f ||
             !std::isfinite(charge.max_height_difference_meters) ||
             charge.max_height_difference_meters < 0.0f ||
             charge.windup_ticks > KERNEL_MAX_IMPULSE_LOCKOUT_TICKS ||
             !actor_template_has_weapon(actor_template, charge.weapon_id))) {
            errors.push_back("agent chaser charge must be valid");
        }
        if (actor_template.vision.struct_size < sizeof(KernelAgentVisionConfig) ||
            actor_template.vision.camp > KernelAgentCamp_Neutral) {
            errors.push_back("actor template vision must be valid");
        }
        if (std::find(
                actor_template_ids.begin(),
                actor_template_ids.end(),
                actor_template.actor_template_id) != actor_template_ids.end()) {
            errors.push_back("actor template id must be unique");
        }
        if (std::find(
                actor_template_names.begin(),
                actor_template_names.end(),
                actor_template.name) != actor_template_names.end()) {
            errors.push_back("actor template name must be unique");
        }
        actor_template_ids.push_back(actor_template.actor_template_id);
        actor_template_names.push_back(actor_template.name);
    }
    const ActorTemplateConfig* player_actor =
        find_actor_template(config, config.player.actor_template_id);
    if (player_actor == nullptr || player_actor->entity_type != kEntityTypeActor ||
        player_actor->actor_type != kActorTypePlayer) {
        errors.push_back("player actor template must reference a player actor");
    }
    if (config.colliders.templates.empty() || !config.colliders.bindings.empty()) {
        errors.push_back("collider catalog must include templates and no bindings");
    }
    std::vector<std::uint32_t> collider_template_ids;
    for (const ColliderTemplateConfig& collider_template :
         config.colliders.templates) {
        const KernelColliderTemplateDefinition& definition =
            collider_template.definition;
        if (definition.struct_size < sizeof(KernelColliderTemplateDefinition) ||
            definition.template_id == 0 ||
            definition.shape_type > KernelColliderShapeType_Cylinder ||
            definition.purpose_flags == 0 ||
            definition.layer_mask == 0 ||
            (definition.shape_type == KernelColliderShapeType_Aabb &&
             (definition.shape_params.x <= 0.0f ||
              definition.shape_params.y <= 0.0f ||
              definition.shape_params.z <= 0.0f)) ||
            (definition.shape_type == KernelColliderShapeType_OrientedBox &&
             (definition.shape_params.x <= 0.0f ||
              definition.shape_params.y <= 0.0f ||
              definition.shape_params.z <= 0.0f)) ||
            (definition.shape_type == KernelColliderShapeType_Sphere &&
             definition.shape_params.x <= 0.0f) ||
            // A segment carries only an optional thickness: its reach and the
            // lifetime of the instance built from it are decided at fire time,
            // not authored here.
            (definition.shape_type == KernelColliderShapeType_Segment &&
             definition.shape_params.y < 0.0f) ||
            // Mirrors the kernel-side cone check: vision and melee are the
            // two consumers that resolve a cone as a bounding query plus an
            // angle test, and nothing honours any other purpose on one.
            (definition.shape_type == KernelColliderShapeType_Cone &&
             ((definition.purpose_flags &
               (KernelColliderPurpose_Vision | KernelColliderPurpose_Damage)) == 0u ||
              definition.shape_params.x <= 0.0f ||
              definition.shape_params.y <= 0.0f ||
              definition.shape_params.y > 360.0f))) {
            errors.push_back("collider template must be valid");
        } else if (definition.shape_type == KernelColliderShapeType_Capsule &&
                   (definition.shape_params.x <= 0.0f ||
                    definition.shape_params.y <= 0.0f ||
                    definition.lifetime_ticks != 0u ||
                    (definition.purpose_flags &
                     KernelColliderPurpose_Movement) == 0u)) {
            errors.push_back("collider template must be valid");
        } else if (definition.shape_type == KernelColliderShapeType_Cylinder &&
                   (definition.shape_params.x <= 0.0f ||
                    definition.shape_params.y <= 0.0f ||
                    definition.lifetime_ticks != 0u ||
                    definition.purpose_flags != KernelColliderPurpose_Damage)) {
            // Mirrors the kernel: an area effect's reach, never a body.
            errors.push_back("collider template must be valid");
        }
        collider_template_ids.push_back(definition.template_id);
    }
    for (const ActorTemplateConfig& actor_template : config.actor_templates) {
        if (std::find(
                collider_template_ids.begin(),
                collider_template_ids.end(),
                actor_template.collider_template_id) == collider_template_ids.end()) {
            errors.push_back("actor template collider must reference a valid template");
        }
        const auto movement_collider = std::find_if(
            config.colliders.templates.begin(),
            config.colliders.templates.end(),
            [&](const ColliderTemplateConfig& collider_template) {
                return collider_template.definition.template_id ==
                    actor_template.movement_collider_template_id;
            });
        if (movement_collider == config.colliders.templates.end() ||
            movement_collider->definition.shape_type !=
                KernelColliderShapeType_Capsule ||
            (movement_collider->definition.purpose_flags &
             KernelColliderPurpose_Movement) == 0u ||
            movement_collider->definition.lifetime_ticks != 0u) {
            errors.push_back(
                "actor movement must reference a persistent capsule movement collider");
        }
        if (actor_template.vision.vision_collider_template_id == 0u) {
            continue;
        }
        const auto vision_collider = std::find_if(
            config.colliders.templates.begin(),
            config.colliders.templates.end(),
            [&](const ColliderTemplateConfig& collider_template) {
                return collider_template.definition.template_id ==
                    actor_template.vision.vision_collider_template_id;
            });
        if (vision_collider == config.colliders.templates.end() ||
            vision_collider->definition.shape_type != KernelColliderShapeType_Cone ||
            (vision_collider->definition.purpose_flags & KernelColliderPurpose_Vision) == 0u) {
            errors.push_back(
                "actor template vision must reference a cone vision collider");
        }
    }
    if (config.projectile_templates.empty()) {
        errors.push_back("projectile templates must not be empty");
    }
    std::vector<std::uint32_t> projectile_template_ids;
    std::vector<std::string> projectile_template_names;
    // The shots an instant or melee weapon describes and never spawns: their
    // template carries damage, mask and hit count, and no shape -- the weapon's
    // segment or cone is the shape.
    std::vector<std::uint32_t> unspawned_shot_ids;
    for (std::size_t id = 0; id < config.weapons.definitions.size(); ++id) {
        const KernelWeaponMechanicsDefinition& weapon = config.weapons.definitions[id];
        if (config.weapons.configured[id] &&
            (weapon.fire_mode == KernelWeaponFireMode_Hitscan ||
             weapon.fire_mode == KernelWeaponFireMode_Shotgun ||
             weapon.fire_mode == KernelWeaponFireMode_Melee ||
             weapon.fire_mode == KernelWeaponFireMode_LockInstant ||
             weapon.fire_mode == KernelWeaponFireMode_LockMissile)) {
            unspawned_shot_ids.push_back(weapon.projectile_template_id);
        }
    }
    // And the shots a lock_strike strikes with -- an entity's, or (ABI 110)
    // a projectile's: nothing spawns them either. Named by the binding, not
    // the graph, so found binding by binding.
    const auto note_lock_strike_shots = [&](const TriggerBindingConfig* binding) {
        const auto graph = std::find_if(
            config.action_graph_templates.begin(),
            config.action_graph_templates.end(),
            [binding](const ActionGraphTemplateConfig& candidate) {
                return !binding->action_graph_ref.empty() &&
                       candidate.id == binding->action_graph_ref;
            });
        if (graph == config.action_graph_templates.end()) {
            return;
        }
        for (const ActionGraphActionConfig& action : graph->actions) {
            if (action.action_type != "lock_strike") {
                continue;
            }
            std::string shot_ref;
            for (const auto& [name, value] : binding->parameters) {
                if (name == action.projectile_template_parameter) {
                    shot_ref = value;
                }
            }
            for (const ProjectileTemplateConfig& candidate :
                 config.projectile_templates) {
                if (!shot_ref.empty() &&
                    (candidate.name == shot_ref ||
                     std::to_string(
                         candidate.definition.projectile_template_id) ==
                         shot_ref)) {
                    unspawned_shot_ids.push_back(
                        candidate.definition.projectile_template_id);
                }
            }
        }
    };
    for (const EntityTemplateConfig& entity_template : config.entity_templates) {
        for (const TriggerBindingConfig* binding : {
                 &entity_template.activated_trigger,
                 &entity_template.collision_trigger,
                 &entity_template.health_depleted_trigger,
                 &entity_template.destroy_entity_trigger,
                 &entity_template.enter_trigger,
                 &entity_template.overlap_trigger,
                 &entity_template.exit_trigger,
             }) {
            note_lock_strike_shots(binding);
        }
    }
    for (const ProjectileTemplateConfig& projectile : config.projectile_templates) {
        note_lock_strike_shots(&projectile.projectile_impact_trigger);
        note_lock_strike_shots(&projectile.expired_trigger);
    }
    for (const ProjectileTemplateConfig& projectile_template :
         config.projectile_templates) {
        const KernelProjectileTemplateDefinition& definition =
            projectile_template.definition;
        const KernelProjectileMechanicsDefinition& mechanics =
            definition.mechanics;
        if (definition.struct_size < sizeof(KernelProjectileTemplateDefinition) ||
            definition.projectile_template_id == 0 ||
            projectile_template.name.empty() ||
            mechanics.struct_size < sizeof(KernelProjectileMechanicsDefinition) ||
            mechanics.projectile_type > KernelProjectileType_Beam ||
            mechanics.motion_model > KernelProjectileMotionModel_Homing ||
            mechanics.sync_mode > KernelProjectileSyncMode_ServerSnapshotOnly ||
            mechanics.hit_response > KernelProjectileHitResponse_Attach ||
            mechanics.hit_response == KernelProjectileHitResponse_Attach ||
            (mechanics.damage_shape != KernelProjectileDamageShape_DirectHit &&
             mechanics.damage_shape != KernelProjectileDamageShape_None &&
             mechanics.damage_shape != KernelProjectileDamageShape_PiercingSegment) ||
            mechanics.damage_falloff > KernelProjectileDamageFalloff_Linear ||
            mechanics.collision_query_mode > KernelProjectileCollisionQueryMode_Ray ||
            (mechanics.damage_shape == KernelProjectileDamageShape_None
                 ? mechanics.damage != 0
                 : mechanics.damage == 0) ||
            // No collider, no collision: a template may leave it out only
            // when nothing it does would read one.
            (mechanics.collider_template_id == 0u
                 ? mechanics.collision_mask != KERNEL_COLLISION_MASK_NONE &&
                       std::find(
                           unspawned_shot_ids.begin(),
                           unspawned_shot_ids.end(),
                           definition.projectile_template_id) ==
                           unspawned_shot_ids.end()
                 : std::find(
                       collider_template_ids.begin(),
                       collider_template_ids.end(),
                       mechanics.collider_template_id) ==
                       collider_template_ids.end()) ||
            (mechanics.projectile_type == KernelProjectileType_Standard &&
             ((mechanics.speed <= 0.0f && !is_stationary_marker(mechanics) &&
               mechanics.launch.struct_size == 0u) ||
              mechanics.lifetime_ticks == 0 ||
              mechanics.max_hit_count == 0)) ||
            (mechanics.projectile_type == KernelProjectileType_AreaEffect &&
             (mechanics.area_effect.struct_size <
                  sizeof(KernelAreaEffectMechanicsDefinition) ||
              mechanics.area_effect.radius <= 0.0f ||
              mechanics.area_effect.damage_interval_ticks == 0 ||
              mechanics.area_effect.lifetime_ticks == 0)) ||
            (mechanics.projectile_type == KernelProjectileType_Beam &&
             (mechanics.beam.struct_size < sizeof(KernelBeamMechanicsDefinition) ||
              mechanics.beam.length <= 0.0f ||
              mechanics.beam.radius <= 0.0f ||
              mechanics.beam.damage_per_tick == 0 ||
              mechanics.beam.lifetime_ticks == 0)) ||
            (mechanics.motion_model != KernelProjectileMotionModel_Homing
                 ? mechanics.homing.struct_size != 0
                 : mechanics.homing.struct_size <
                           sizeof(KernelHomingMechanicsDefinition) ||
                       mechanics.homing.homing_mode !=
                           KernelHomingMode_FireAndForget ||
                       mechanics.homing.sync_mode >
                           KernelProjectileSyncMode_ServerSnapshotOnly ||
                       mechanics.homing.lock_on_range <= 0.0f ||
                       mechanics.homing.lose_target_range <
                           mechanics.homing.lock_on_range ||
                       mechanics.homing.lock_cone_degrees <= 0.0f ||
                       mechanics.homing.lock_cone_degrees > 180.0f ||
                       mechanics.homing
                               .max_turn_degrees_per_tick <= 0.0f ||
                       mechanics.homing.acceleration <= 0.0f ||
                       mechanics.homing.max_speed <= 0.0f)) {
            errors.push_back("projectile template must be valid");
        }
        const auto projectile_collider = std::find_if(
            config.colliders.templates.begin(),
            config.colliders.templates.end(),
            [&](const ColliderTemplateConfig& collider_template) {
                return collider_template.definition.template_id ==
                    mechanics.collider_template_id;
            });
        if (projectile_collider != config.colliders.templates.end() &&
            projectile_collider->definition.shape_type == KernelColliderShapeType_Cone) {
            errors.push_back("projectile template must not reference cone collider");
        }
        if (std::find(
                projectile_template_ids.begin(),
                projectile_template_ids.end(),
                definition.projectile_template_id) !=
            projectile_template_ids.end()) {
            errors.push_back("projectile template id must be unique");
        }
        if (std::find(
                projectile_template_names.begin(),
                projectile_template_names.end(),
                projectile_template.name) != projectile_template_names.end()) {
            errors.push_back("projectile template name must be unique");
        }
        projectile_template_ids.push_back(definition.projectile_template_id);
        projectile_template_names.push_back(projectile_template.name);
    }
    for (std::size_t id = 0; id < config.weapons.definitions.size(); ++id) {
        if (!config.weapons.configured[id]) {
            continue;
        }
        const KernelWeaponMechanicsDefinition& weapon =
            config.weapons.definitions[id];
        if ((weapon.fire_mode == KernelWeaponFireMode_Projectile ||
             weapon.fire_mode == KernelWeaponFireMode_TargetedStrike ||
             weapon.fire_mode == KernelWeaponFireMode_TargetedStrikeSurface ||
             weapon.fire_mode == KernelWeaponFireMode_TargetedStrikeActor) &&
            std::find(
                projectile_template_ids.begin(),
                projectile_template_ids.end(),
                weapon.projectile_template_id) ==
                projectile_template_ids.end()) {
            errors.push_back(
                "projectile weapon must reference a valid projectile template");
        }
    }
    validate_derived_projectiles(config, &errors);
    return errors;
}

KernelCombatStateDefinition make_combat_state_from_actor_template(
    const GameServerGameplayConfig& config,
    const ActorTemplateConfig& actor_template);

KernelGameplayCatalogStorage build_kernel_gameplay_catalog(
    const GameServerGameplayConfig& config) {
    KernelGameplayCatalogStorage storage;
    storage.skeleton_asset_bytes.reserve(config.skeleton_assets.size());
    storage.skeleton_assets.reserve(config.skeleton_assets.size());
    for (const SkeletonAssetConfig& authored_asset : config.skeleton_assets) {
        storage.skeleton_asset_bytes.push_back(
            authored_asset.runtime_skeleton);
    }
    for (std::size_t index = 0u;
         index < config.skeleton_assets.size();
         ++index) {
        const SkeletonAssetConfig& authored_asset =
            config.skeleton_assets[index];
        const std::vector<std::uint8_t>& bytes =
            storage.skeleton_asset_bytes[index];
        storage.skeleton_assets.push_back(KernelSkeletonAssetDefinition{
            sizeof(KernelSkeletonAssetDefinition),
            authored_asset.skeleton_asset_id,
            authored_asset.content_hash,
            bytes.data(),
            static_cast<std::uint32_t>(bytes.size()),
            static_cast<std::uint32_t>(authored_asset.bones.size()),
        });
    }
    for (const ActorTemplateConfig& actor_template : config.actor_templates) {
        KernelActorTemplateDefinition definition{};
        definition.struct_size = sizeof(KernelActorTemplateDefinition);
        definition.actor_template_id = actor_template.actor_template_id;
        definition.entity_type = actor_template.entity_type;
        definition.actor_type = actor_template.actor_type;
        definition.collider_template_id = actor_template.collider_template_id;
        definition.vision = actor_template.vision;
        definition.vision.struct_size = sizeof(KernelAgentVisionConfig);
        storage.actor_templates.push_back(definition);
    }

    const std::vector<EntityTemplateConfig>& entity_templates =
        config.entity_templates.empty() ? config.actor_templates : config.entity_templates;
    for (const EntityTemplateConfig& authored_template : entity_templates) {
        KernelEntityTemplateDefinition entity_template{};
        entity_template.struct_size = sizeof(KernelEntityTemplateDefinition);
        entity_template.entity_template_id = authored_template.actor_template_id;
        entity_template.entity_type = authored_template.entity_type;
        entity_template.actor_type = authored_template.actor_type;
        entity_template.actor_template_id =
            authored_template.entity_type == kEntityTypeActor
                ? authored_template.actor_template_id
                : 0u;
        entity_template.collider_template_id = authored_template.collider_template_id;
        entity_template.ai.struct_size = sizeof(KernelEntityAiDefinition);
        entity_template.movement.struct_size = sizeof(KernelMovementDefinition);
        entity_template.movement.controller_type =
            authored_template.movement_controller_type;
        entity_template.movement.movement_collider_template_id =
            authored_template.movement_collider_template_id;
        entity_template.movement.gravity = authored_template.movement_gravity;
        entity_template.movement.max_slope_degrees =
            authored_template.movement_max_slope_degrees;
        entity_template.movement.step_height =
            authored_template.movement_step_height;
        entity_template.movement.ground_probe_distance =
            authored_template.movement_ground_probe_distance;
        entity_template.movement.ground_snap_distance =
            authored_template.movement_ground_snap_distance;
        entity_template.movement.max_yaw_degrees_per_second =
            authored_template.movement_max_yaw_degrees_per_second;
        entity_template.movement.movement_collision_mask =
            authored_template.movement_collision_mask;
        entity_template.movement.hover_height_meters =
            authored_template.movement_hover_height_meters;
        entity_template.movement.hover_vertical_speed_meters_per_second =
            authored_template.movement_hover_vertical_speed_meters_per_second;
        entity_template.force_resistance =
            authored_template.force_resistance;
        entity_template.immune_effects = authored_template.immune_effects;
        entity_template.body_box_count =
            static_cast<std::uint32_t>(authored_template.body_boxes.size());
        std::copy(
            authored_template.body_boxes.begin(),
            authored_template.body_boxes.end(),
            entity_template.body_boxes);
        entity_template.has_seat = authored_template.has_seat ? 1u : 0u;
        entity_template.seat_offset = authored_template.seat_offset;
        entity_template.stagger_threshold = authored_template.stagger.threshold;
        entity_template.stagger_per_damage = authored_template.stagger.per_damage;
        entity_template.stagger_decay_per_tick =
            authored_template.stagger.decay_per_tick;
        entity_template.stagger_decay_delay_ticks =
            authored_template.stagger.decay_delay_ticks;
        entity_template.stagger_ticks = authored_template.stagger.duration_ticks;
        entity_template.stagger_immunity_ticks =
            authored_template.stagger.immunity_ticks;
        entity_template.knockdown_recovery_ticks =
            authored_template.knockdown_recovery_ticks;
        entity_template.shelter_capacity = authored_template.shelter_capacity;
        entity_template.shelter_hides_occupants =
            authored_template.shelter_hides_occupants;
        entity_template.death_policy = authored_template.death_policy;
        entity_template.activated_trigger = compile_action_trigger_binding(
            authored_template.activated_trigger,
            "on_activated",
            "entity " + authored_template.name,
            config.action_graph_templates,
            config.entity_templates,
            &config.projectile_templates,
            nullptr,
            &config.status_effect_templates,
            &config.colliders);
        entity_template.collision_trigger = compile_action_trigger_binding(
            authored_template.collision_trigger,
            "on_collision",
            "entity " + authored_template.name,
            config.action_graph_templates,
            config.entity_templates,
            &config.projectile_templates,
            nullptr,
            &config.status_effect_templates,
            &config.colliders);
        entity_template.collision_trigger_mask =
            authored_template.collision_trigger_mask;
        entity_template.trigger_collider_template_id =
            authored_template.trigger_collider_template_id;
        entity_template.overlap_trigger_mask = authored_template.overlap_trigger_mask;
        entity_template.portal = authored_template.portal;
        if (!authored_template.portal_exit_template_ref.empty()) {
            const auto exit = std::find_if(
                config.entity_templates.begin(),
                config.entity_templates.end(),
                [&](const EntityTemplateConfig& candidate) {
                    return candidate.name == authored_template.portal_exit_template_ref;
                });
            if (exit == config.entity_templates.end() ||
                exit->entity_type != KernelEntityType_Prop ||
                exit->portal.struct_size != 0u) {
                throw std::runtime_error(
                    "portal exit_template must name a prop that is not a "
                    "portal: " + authored_template.name);
            }
            entity_template.portal.exit_entity_template_id = exit->actor_template_id;
        }
        entity_template.overlap_trigger_instigators =
            authored_template.overlap_trigger_instigators;
        for (const auto& [name, authored, compiled] :
             std::initializer_list<std::tuple<
                 const char*,
                 const TriggerBindingConfig*,
                 KernelActionTriggerDefinition*>>{
                 {"on_enter", &authored_template.enter_trigger,
                  &entity_template.enter_trigger},
                 {"on_overlap", &authored_template.overlap_trigger,
                  &entity_template.overlap_trigger},
                 {"on_exit", &authored_template.exit_trigger,
                  &entity_template.exit_trigger},
             }) {
            *compiled = compile_action_trigger_binding(
                *authored,
                name,
                "entity " + authored_template.name,
                config.action_graph_templates,
                config.entity_templates,
                &config.projectile_templates,
                nullptr,
                &config.status_effect_templates,
                &config.colliders);
            // Mirrors the kernel: only a portal has somewhere to send it.
            for (std::uint32_t index = 0; index < compiled->action_count; ++index) {
                if (compiled->actions[index].action_type ==
                        KernelEntityTriggerActionType_Portal &&
                    authored_template.portal.struct_size == 0u) {
                    throw std::runtime_error(
                        "portal needs the template's portal block: " +
                        authored_template.name);
                }
            }
        }
        entity_template.health_depleted_trigger = compile_action_trigger_binding(
            authored_template.health_depleted_trigger,
            "on_health_depleted",
            "entity " + authored_template.name,
            config.action_graph_templates,
            config.entity_templates,
            &config.projectile_templates,
            nullptr,
            &config.status_effect_templates,
            &config.colliders);
        entity_template.destroy_entity_trigger = compile_action_trigger_binding(
            authored_template.destroy_entity_trigger,
            "on_destroy_entity",
            "entity " + authored_template.name,
            config.action_graph_templates,
            config.entity_templates,
            &config.projectile_templates,
            nullptr,
            &config.status_effect_templates,
            &config.colliders);
        // Mirrors the kernel's refusal, with a name: a group whose cleanup runs
        // on_destroy must not spawn into any population group from it, or one
        // eviction could spawn the next without end.
        const auto population_rule = std::find_if(
            config.prop_population_rules.begin(),
            config.prop_population_rules.end(),
            [&](const PropPopulationRuleConfig& rule) {
                return rule.definition.population_group_id ==
                    authored_template.prop.population_group_id;
            });
        if (authored_template.prop.population_group_id != 0u &&
            population_rule != config.prop_population_rules.end() &&
            population_rule->definition.cleanup_runs_on_destroy != 0u) {
            const KernelActionTriggerDefinition& on_destroy =
                entity_template.destroy_entity_trigger;
            for (std::uint32_t index = 0; index < on_destroy.action_count;
                 ++index) {
                const KernelActionDefinition& action = on_destroy.actions[index];
                if (action.action_type !=
                    KernelEntityTriggerActionType_SpawnEntity) {
                    continue;
                }
                const auto spawned = std::find_if(
                    entity_templates.begin(),
                    entity_templates.end(),
                    [&](const EntityTemplateConfig& candidate) {
                        return candidate.actor_template_id ==
                            action.spawn_entity_template_id;
                    });
                if (spawned != entity_templates.end() &&
                    spawned->prop.population_group_id != 0u) {
                    throw std::runtime_error(
                        "population group " + population_rule->name +
                        " runs on_destroy on cleanup, so " +
                        authored_template.name +
                        "'s on_destroy_entity may not spawn " + spawned->name +
                        ", which is in a population group");
                }
            }
        }
        if (authored_template.skeleton.enabled) {
            entity_template.skeleton.struct_size =
                sizeof(KernelSkeletonBindingDefinition);
            entity_template.skeleton.skeleton_asset_id =
                authored_template.skeleton.skeleton_asset_id;
            entity_template.skeleton.skeleton_content_hash =
                authored_template.skeleton.content_hash;
            entity_template.skeleton.bone_count =
                authored_template.skeleton.bone_count;
            entity_template.skeleton.root_bone_index =
                authored_template.skeleton.root_bone_index;
            entity_template.skeleton.body_bone_index =
                authored_template.skeleton.body_bone_index;
            entity_template.skeleton.leg_count =
                static_cast<std::uint32_t>(
                    authored_template.skeleton.legs.size());
            entity_template.skeleton.processing_order_count =
                static_cast<std::uint32_t>(
                    authored_template.skeleton.processing_order.size());
            entity_template.skeleton.input_deadzone =
                authored_template.skeleton.input_deadzone;
            entity_template.skeleton.step_threshold_meters =
                authored_template.skeleton.step_threshold_meters;
            entity_template.skeleton.step_duration_ticks =
                authored_template.skeleton.step_duration_ticks;
            entity_template.skeleton.max_swinging_legs =
                authored_template.skeleton.max_swinging_legs;
            entity_template.skeleton.body_follow_speed =
                authored_template.skeleton.body_follow_speed;
            entity_template.skeleton.slope_alignment =
                authored_template.skeleton.slope_alignment;
            entity_template.skeleton.stance_crouch_meters =
                authored_template.skeleton.stance_crouch_meters;
            entity_template.skeleton.foothold_query_type =
                authored_template.skeleton.foothold_query_type;
            entity_template.skeleton.foothold_query_start_height_meters =
                authored_template.skeleton
                    .foothold_query_start_height_meters;
            entity_template.skeleton.foothold_query_distance_meters =
                authored_template.skeleton.foothold_query_distance_meters;
            entity_template.skeleton.foothold_candidate_count =
                static_cast<std::uint32_t>(
                    authored_template.skeleton
                        .foothold_candidate_offsets.size());
            for (std::uint32_t candidate = 0u;
                 candidate <
                     entity_template.skeleton.foothold_candidate_count;
                 ++candidate) {
                entity_template.skeleton.foothold_candidate_offsets[candidate] =
                    authored_template.skeleton
                        .foothold_candidate_offsets[candidate];
            }
            // Merge point: bones and bend geometry come from the rig, gait
            // grouping and step tuning from the template. The rig fixes the leg
            // order, so leg_index means the same thing on both sides.
            const auto rig_asset = std::find_if(
                config.skeleton_assets.begin(),
                config.skeleton_assets.end(),
                [&authored_template](const SkeletonAssetConfig& candidate) {
                    return candidate.skeleton_asset_id ==
                        authored_template.skeleton.skeleton_asset_id;
                });
            for (std::uint32_t leg_index = 0u;
                 rig_asset != config.skeleton_assets.end() &&
                 leg_index < entity_template.skeleton.leg_count &&
                 leg_index < rig_asset->legs.size();
                 ++leg_index) {
                const SkeletonLegConfig& leg =
                    authored_template.skeleton.legs[leg_index];
                const RigLegConfig& rig_leg = rig_asset->legs[leg_index];
                entity_template.skeleton.legs[leg_index] =
                    KernelSkeletonLegDefinition{
                        leg_index,
                        rig_leg.hip_bone_index,
                        rig_leg.knee_bone_index,
                        rig_leg.foot_bone_index,
                        leg.gait_group,
                        rig_leg.pole_local,
                        // One rig value fanned out: the ABI keeps mid_axis per
                        // leg, but it is read in the knee's own frame and these
                        // legs are copies of one limb.
                        rig_asset->knee_hinge_local,
                        leg.step_height_meters,
                        leg.max_reach_ratio,
                    };
                entity_template.skeleton.processing_order[leg_index] =
                    authored_template.skeleton.processing_order[leg_index];
            }
            // Merge point: the rig says WHICH bones carry colliders and what
            // shape they are, the template says what they MEAN. Neither half
            // can be authored without the other, so a template that sets
            // collision_flags on a rig with no colliders was rejected at parse.
            if (authored_template.skeleton.has_collision_flags) {
                if (rig_asset != config.skeleton_assets.end()) {
                    const SkeletonCollisionFlagsConfig& flags =
                        authored_template.skeleton.collision_flags;
                    entity_template.skeleton.collider_count =
                        static_cast<std::uint32_t>(rig_asset->colliders.size());
                    for (std::uint32_t collider_index = 0u;
                         collider_index <
                             entity_template.skeleton.collider_count;
                         ++collider_index) {
                        const RigColliderConfig& collider =
                            rig_asset->colliders[collider_index];
                        // Resolved inside the rig: it owns both the collider's
                        // leg reference and the leg order that indexes it.
                        std::uint32_t leg_index = KERNEL_MAX_SKELETON_LEGS;
                        if (!collider.leg_id.empty()) {
                            const auto leg = std::find_if(
                                rig_asset->legs.begin(),
                                rig_asset->legs.end(),
                                [&collider](const RigLegConfig& candidate) {
                                    return candidate.id == collider.leg_id;
                                });
                            if (leg != rig_asset->legs.end()) {
                                leg_index = static_cast<std::uint32_t>(
                                    std::distance(rig_asset->legs.begin(), leg));
                            }
                        }
                        entity_template.skeleton.colliders[collider_index] =
                            KernelSkeletonColliderDefinition{
                                collider.bone_index,
                                leg_index,
                                collider.shape_type,
                                0u,
                                collider.has_hit_zone ? collider.hit_zone
                                                      : flags.hit_zone,
                                flags.purpose_flags,
                                flags.layer_mask,
                            };
                    }
                }
            }
        }

        if (authored_template.entity_type == kEntityTypeActor) {
            entity_template.component_flags =
                KERNEL_ENTITY_COMPONENT_TRANSFORM |
                KERNEL_ENTITY_COMPONENT_VELOCITY |
                KERNEL_ENTITY_COMPONENT_HEALTH |
                KERNEL_ENTITY_COMPONENT_HITBOX |
                KERNEL_ENTITY_COMPONENT_WEAPON_STATE;
            entity_template.animation_state = 0;
            entity_template.combat =
                make_combat_state_from_actor_template(config, authored_template);
            entity_template.vision = authored_template.vision;
            entity_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
            if (authored_template.actor_type == kActorTypeAgent) {
                entity_template.component_flags |=
                    KERNEL_ENTITY_COMPONENT_AGENT_RUNTIME |
                    KERNEL_ENTITY_COMPONENT_SENTRY_RUNTIME;
                entity_template.ai.controller_type =
                    authored_template.ai_controller_type == KernelAiControllerType_None
                        ? KernelAiControllerType_Sentry
                        : authored_template.ai_controller_type;
                entity_template.ai.tick_interval =
                    authored_template.ai_tick_interval == 0u
                        ? 1u
                        : authored_template.ai_tick_interval;
            }
        } else if (authored_template.entity_type == KernelEntityType_Director) {
            // Neither kind of director is a kernel entity any more, so no
            // director template is sent at all. The authored graph is compiled
            // into config.game_rules, and the world rule into
            // config.world_rule_spawns, both of which game_server runs itself.
            continue;
        } else if (authored_template.entity_type == KernelEntityType_Prop) {
            entity_template.prop = authored_template.prop;
            entity_template.component_flags = KERNEL_ENTITY_COMPONENT_TRANSFORM;
            if (authored_template.server_only) {
                entity_template.component_flags |= KERNEL_ENTITY_COMPONENT_SERVER_ONLY;
            }
            if (authored_template.health.max_hp != 0u) {
                entity_template.component_flags |= KERNEL_ENTITY_COMPONENT_HEALTH;
                entity_template.combat.hp = authored_template.health.hp;
                entity_template.combat.max_hp = authored_template.health.max_hp;
            }
            if (authored_template.collider_template_id != 0u) {
                entity_template.component_flags |= KERNEL_ENTITY_COMPONENT_HITBOX;
                entity_template.combat.hitbox_center = authored_template.hitbox_center;
                entity_template.combat.hitbox_half_extents =
                    authored_template.hitbox_half_extents;
            }
        }
        if (authored_template.skeleton.enabled) {
            entity_template.component_flags |=
                KERNEL_ENTITY_COMPONENT_SKELETON;
        }
        storage.entity_templates.push_back(entity_template);
    }
    for (const ProjectileTemplateConfig& projectile_template :
         config.projectile_templates) {
        storage.projectile_templates.push_back(projectile_template.definition);
    }
    for (const ColliderTemplateConfig& collider_template :
         config.colliders.templates) {
        storage.collider_templates.push_back(collider_template.definition);
    }
    for (const ActionTemplateConfig& action_template : config.action_templates) {
        storage.action_templates.push_back(action_template.definition);
    }
    for (const ItemTemplateConfig& authored_item : config.item_templates) {
        KernelItemTemplateDefinition item = authored_item.definition;
        item.item_used_trigger = compile_action_trigger_binding(
            authored_item.item_used_trigger,
            "on_item_used",
            "item " + authored_item.name,
            config.action_graph_templates,
            config.entity_templates,
            &config.projectile_templates,
            &config.item_templates,
            &config.status_effect_templates);
        storage.item_templates.push_back(item);
    }
    const auto compile_status_trigger = [&](const TriggerBindingConfig& binding,
                                            const char* trigger_name,
                                            const std::string& owner) {
        KernelActionTriggerDefinition trigger = compile_action_trigger_binding(
            binding,
            trigger_name,
            owner,
            config.action_graph_templates,
            config.entity_templates,
            nullptr,
            nullptr,
            &config.status_effect_templates);
        for (std::uint32_t index = 0u; index < trigger.action_count; ++index) {
            const KernelActionDefinition& action = trigger.actions[index];
            const std::uint8_t action_type = action.action_type;
            const bool damage_or_health =
                action_type == KernelEntityTriggerActionType_ApplyDamage ||
                action_type == KernelEntityTriggerActionType_ApplyHealthChange;
            const bool speed_modifier =
                action_type == KernelEntityTriggerActionType_ApplySpeedModifier;
            const bool block_actions =
                action_type == KernelEntityTriggerActionType_ApplyBlockActions ||
                action_type == KernelEntityTriggerActionType_ApplySuspendMovement ||
                action_type == KernelEntityTriggerActionType_ApplyHoverMovement ||
                action_type == KernelEntityTriggerActionType_ApplySlip ||
                action_type == KernelEntityTriggerActionType_ApplyBlockMovement ||
                action_type == KernelEntityTriggerActionType_ApplyUntargetable ||
                action_type == KernelEntityTriggerActionType_ApplyDamageTaken;
            if (!damage_or_health && !speed_modifier && !block_actions) {
                throw std::runtime_error(
                    "status lifecycle action graph only allows damage, health change, and on_apply speed modifiers or action blocks");
            }
            if (speed_modifier && std::string_view(trigger_name) != "on_apply") {
                throw std::runtime_error(
                    "apply_speed_modifier is only allowed in status on_apply");
            }
            if (block_actions && std::string_view(trigger_name) != "on_apply") {
                throw std::runtime_error(
                    "apply_block_actions, apply_block_movement, "
                    "apply_suspend_movement, apply_hover_movement, "
                    "apply_untargetable and apply_damage_taken are only allowed "
                    "in status on_apply");
            }
            if (block_actions &&
                action.target_source != KernelEntityRefSource_Self &&
                action.target_source != KernelEntityRefSource_EventSubject) {
                throw std::runtime_error(
                    "status action block or suspension target must be self or "
                    "event.subject");
            }
            if (speed_modifier &&
                action.target_source != KernelEntityRefSource_Self &&
                action.target_source != KernelEntityRefSource_EventSubject) {
                throw std::runtime_error(
                    "status speed modifier target must be self or event.subject");
            }
        }
        return trigger;
    };
    for (const StatusEffectTemplateConfig& authored_status :
         config.status_effect_templates) {
        KernelStatusEffectDefinition status{};
        status.struct_size = sizeof(KernelStatusEffectDefinition);
        status.status_effect_id = authored_status.status_effect_id;
        status.channel_id = authored_status.channel_id;
        status.duration_ticks = authored_status.duration_ticks;
        status.interval_ticks = authored_status.interval_ticks;
        status.replacement_policy = authored_status.replacement_policy;
        status.on_apply_trigger = compile_status_trigger(
            authored_status.on_apply_trigger,
            "on_apply",
            "status_effect " + authored_status.name);
        status.on_tick_trigger = compile_status_trigger(
            authored_status.on_tick_trigger,
            "on_tick",
            "status_effect " + authored_status.name);
        status.on_expire_trigger = compile_status_trigger(
            authored_status.on_expire_trigger,
            "on_expire",
            "status_effect " + authored_status.name);
        status.max_stacks = authored_status.replacement_policy ==
                KernelStatusEffectReplacementPolicy_Stack
            ? authored_status.max_stacks
            : 0u;
        status.refresh_on_stack = authored_status.refresh_on_stack ? 1u : 0u;

        const std::uint32_t stack_scale =
            std::max<std::uint32_t>(1u, authored_status.max_stacks);
        const auto validate_scaled_trigger =
            [&](const KernelActionTriggerDefinition& trigger,
                const char* trigger_name) {
                for (std::uint32_t index = 0u;
                     index < trigger.action_count;
                     ++index) {
                    const KernelActionDefinition& action =
                        trigger.actions[index];
                    const bool scale_amount =
                        std::string_view(trigger_name) != "on_apply";
                    if (scale_amount &&
                        action.action_type ==
                            KernelEntityTriggerActionType_ApplyDamage &&
                        static_cast<std::uint64_t>(action.damage_amount) *
                                stack_scale >
                            UINT16_MAX) {
                        throw std::runtime_error(
                            "stacked status damage overflows uint16");
                    }
                    if (scale_amount &&
                        action.action_type ==
                            KernelEntityTriggerActionType_ApplyHealthChange) {
                        const std::int64_t scaled =
                            static_cast<std::int64_t>(
                                action.health_change_amount) *
                            stack_scale;
                        if (scaled < INT32_MIN || scaled > INT32_MAX) {
                            throw std::runtime_error(
                                "stacked status health change overflows int32");
                        }
                    }
                    if (action.action_type ==
                        KernelEntityTriggerActionType_ApplySpeedModifier) {
                        const double scaled =
                            action.modifier_operation ==
                                    KernelStatModifierOperation_Additive
                                ? static_cast<double>(action.modifier_value) *
                                    stack_scale
                                : std::pow(
                                      static_cast<double>(
                                          action.modifier_value),
                                      stack_scale);
                        if (!std::isfinite(scaled) ||
                            std::abs(scaled) >
                                std::numeric_limits<float>::max()) {
                            throw std::runtime_error(
                                "stacked status speed modifier is not finite");
                        }
                    }
                }
            };
        validate_scaled_trigger(status.on_apply_trigger, "on_apply");
        validate_scaled_trigger(status.on_tick_trigger, "on_tick");
        validate_scaled_trigger(status.on_expire_trigger, "on_expire");
        storage.status_effects.push_back(status);
    }
    for (const PropPopulationRuleConfig& authored_rule :
         config.prop_population_rules) {
        storage.prop_population_rules.push_back(authored_rule.definition);
    }
    storage.definition.struct_size = sizeof(storage.definition);
    storage.definition.catalog_version = config.weapons.catalog_version;
    storage.definition.catalog_hash = config.weapons.catalog_hash;
    storage.definition.actor_templates = storage.actor_templates.data();
    storage.definition.actor_template_count =
        static_cast<std::uint32_t>(storage.actor_templates.size());
    storage.definition.entity_templates = storage.entity_templates.data();
    storage.definition.entity_template_count =
        static_cast<std::uint32_t>(storage.entity_templates.size());
    storage.definition.projectile_templates =
        storage.projectile_templates.data();
    storage.definition.projectile_template_count =
        static_cast<std::uint32_t>(storage.projectile_templates.size());
    storage.definition.collider_templates = storage.collider_templates.data();
    storage.definition.collider_template_count =
        static_cast<std::uint32_t>(storage.collider_templates.size());
    storage.definition.action_templates = storage.action_templates.data();
    storage.definition.action_template_count =
        static_cast<std::uint32_t>(storage.action_templates.size());
    storage.definition.item_templates = storage.item_templates.data();
    storage.definition.item_template_count =
        static_cast<std::uint32_t>(storage.item_templates.size());
    storage.definition.prop_population_rules =
        storage.prop_population_rules.data();
    storage.definition.prop_population_rule_count =
        static_cast<std::uint32_t>(storage.prop_population_rules.size());
    storage.definition.status_effects = storage.status_effects.data();
    storage.definition.status_effect_count =
        static_cast<std::uint32_t>(storage.status_effects.size());
    storage.definition.skeleton_assets = storage.skeleton_assets.data();
    storage.definition.skeleton_asset_count =
        static_cast<std::uint32_t>(storage.skeleton_assets.size());
    for (std::size_t weapon_id = 0;
         weapon_id < config.weapons.definitions.size();
         ++weapon_id) {
        if (config.weapons.configured[weapon_id]) {
            storage.weapon_definitions.push_back(
                config.weapons.definitions[weapon_id]);
        }
    }
    storage.definition.weapon_definitions = storage.weapon_definitions.data();
    storage.definition.weapon_definition_count =
        static_cast<std::uint32_t>(storage.weapon_definitions.size());
    return storage;
}

bool load_kernel_gameplay_catalog(
    KernelHandle* kernel,
    const GameServerGameplayConfig& config) {
    if (kernel == nullptr || config.weapons.catalog_hash == 0) {
        return false;
    }
    KernelGameplayCatalogStorage storage = build_kernel_gameplay_catalog(config);
    return Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr);
}

KernelCombatStateDefinition make_combat_state_from_actor_template(
    const GameServerGameplayConfig& config,
    const ActorTemplateConfig& actor_template) {
    KernelCombatStateDefinition combat_state{};
    combat_state.struct_size = sizeof(KernelCombatStateDefinition);
    combat_state.hp = actor_template.health.hp;
    combat_state.max_hp = actor_template.health.max_hp;
    combat_state.active_weapon_slot = actor_template.active_weapon_slot;
    combat_state.weapon_slot_count = actor_template.weapon_slot_count;
    combat_state.collider_template_id = actor_template.collider_template_id;
    combat_state.move_speed_meters_per_second =
        actor_template.move_speed_meters_per_second;
    combat_state.sprint_speed_meters_per_second =
        actor_template.movement_sprint_speed_meters_per_second;
    combat_state.stamina_sprint_ticks = actor_template.movement_sprint_ticks;
    combat_state.stamina_recover_ticks =
        actor_template.movement_sprint_recover_ticks;
    combat_state.hitbox_center = actor_template.hitbox_center;
    combat_state.hitbox_half_extents = actor_template.hitbox_half_extents;
    for (std::uint8_t slot = 0; slot < actor_template.weapon_slot_count; ++slot) {
        const std::uint32_t weapon_id = actor_template.weapon_ids[slot];
        const KernelWeaponMechanicsDefinition& weapon =
            config.weapons.definitions[weapon_id];
        combat_state.weapon_ids[slot] = weapon_id;
        combat_state.ammo[slot] = weapon.magazine_size;
        combat_state.reserve_magazines[slot] = weapon.reserve_magazines;
    }
    return combat_state;
}

KernelCombatStateDefinition make_player_combat_state(
    const GameServerGameplayConfig& config) {
    const ActorTemplateConfig* actor_template =
        find_actor_template(config, config.player.actor_template_id);
    if (actor_template == nullptr) {
        return KernelCombatStateDefinition{};
    }
    return make_combat_state_from_actor_template(config, *actor_template);
}


std::uint32_t item_portable_state_field_id(const std::string& name) {
    return portable_state_field_id(name);
}

}  // namespace network_example::game_server
