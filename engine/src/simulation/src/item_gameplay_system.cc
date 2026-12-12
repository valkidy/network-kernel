#include "simulation/src/item_gameplay_system.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "kernel/src/kernel.h"
#include "physics/public/physics_world.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/collision_filter.h"
#include "simulation/public/simulation.h"
#include "simulation/src/systems.h"

namespace network_example {
namespace {

// A refill is admitted only when it would refill something, so an item used
// with no active weapon, or with that weapon's reserve already full, is
// refused before the item is spent rather than spent on nothing.
bool refill_has_room(
    const World& world,
    const ActionRefillWeaponReserveCommand& refill) {
    const std::optional<entt::entity> target = world.find_entity(refill.target);
    if (!target.has_value()) {
        return false;
    }
    const WeaponState* weapon = world.registry().try_get<WeaponState>(*target);
    const WeaponTuning* tuning = world.registry().try_get<WeaponTuning>(*target);
    return weapon != nullptr && tuning != nullptr &&
        weapon_reserve_refill_amount(
            *weapon, *tuning, refill.count, refill.percent) != 0u;
}

enum class GameplayRequestContext {
    kInvalid,
    kInventoryItem,
    kPlacedItem,
    kCarryingItem,
    kPlacedProp,
    kCarryingProp,
};

constexpr glm::vec3 kThrowMuzzleOffset{0.0f, 1.0f, 0.0f};

std::optional<glm::vec3> throw_origin(
    KernelEngine& engine,
    NetId instigator_net_id) {
    const std::optional<entt::entity> actor =
        engine.simulation_world().find_entity(instigator_net_id);
    if (!actor.has_value() ||
        !engine.simulation_world().registry().all_of<Transform>(*actor)) {
        return std::nullopt;
    }
    return engine.simulation_world().registry().get<Transform>(*actor).position +
        kThrowMuzzleOffset;
}

bool begin_thrown_prop_motion(
    KernelEngine& engine,
    entt::entity prop,
    const glm::vec3& origin,
    const glm::vec3& direction,
    std::uint32_t trajectory_projectile_template_id,
    NetId thrower_net_id) {
    const RuntimeProjectileTemplate* trajectory =
        engine.simulation_world().find_projectile_template(
            trajectory_projectile_template_id);
    if (trajectory == nullptr ||
        trajectory->projectile_type != ProjectileType::kStandard ||
        (trajectory->motion_model != ProjectileMotionModel::kLinear &&
         trajectory->motion_model != ProjectileMotionModel::kParabolic) ||
        !std::isfinite(trajectory->speed) || trajectory->speed <= 0.0f ||
        !std::isfinite(trajectory->gravity.x) ||
        !std::isfinite(trajectory->gravity.y) ||
        !std::isfinite(trajectory->gravity.z)) {
        return false;
    }
    const glm::vec3 initial_velocity = direction * trajectory->speed;
    entt::registry& registry = engine.simulation_world().registry();
    registry.get<Transform>(prop).position = origin;
    registry.emplace_or_replace<Velocity>(
        prop, Velocity{initial_velocity});
    registry.emplace_or_replace<ThrownPropMotion>(
        prop,
        ThrownPropMotion{
            trajectory->motion_model,
            0u,
            origin,
            initial_velocity,
            trajectory->gravity,
            origin,
            thrower_net_id,
        });
    return true;
}

bool valid_domain_action(std::uint8_t action) {
    return action >= KernelDomainAction_Consume &&
        action <= KernelDomainAction_Transfer;
}

bool action_allowed_in_context(
    GameplayRequestContext context,
    std::uint8_t action) {
    switch (context) {
        case GameplayRequestContext::kInventoryItem:
            return action == KernelDomainAction_Consume ||
                action == KernelDomainAction_Place ||
                action == KernelDomainAction_Throw;
        case GameplayRequestContext::kPlacedItem:
            return action == KernelDomainAction_Pickup ||
                action == KernelDomainAction_Carry ||
                action == KernelDomainAction_Activate;
        case GameplayRequestContext::kCarryingItem:
        case GameplayRequestContext::kCarryingProp:
            return action == KernelDomainAction_Place ||
                action == KernelDomainAction_Throw;
        case GameplayRequestContext::kPlacedProp:
            return action == KernelDomainAction_Carry ||
                action == KernelDomainAction_Activate;
        case GameplayRequestContext::kInvalid:
            return false;
    }
    return false;
}

std::uint32_t required_capability(
    GameplayRequestContext context,
    std::uint8_t action) {
    switch (action) {
        case KernelDomainAction_Consume:
            return KernelItemCapability_Consumable;
        case KernelDomainAction_Pickup:
            return KernelItemCapability_Pickupable;
        case KernelDomainAction_Throw:
            return KernelItemCapability_Throwable;
        case KernelDomainAction_Place:
            return context == GameplayRequestContext::kInventoryItem
                ? KernelItemCapability_Deployable
                : KernelItemCapability_Carryable;
        case KernelDomainAction_Carry:
            return KernelItemCapability_Carryable;
        case KernelDomainAction_Activate:
            return KernelItemCapability_Interactable;
        default:
            return 0u;
    }
}

KernelGameplayRequestOutcome outcome_for(
    const KernelGameplayRequest& request) {
    KernelGameplayRequestOutcome outcome{};
    outcome.struct_size = sizeof(outcome);
    outcome.requester_peer = request.requester_peer;
    outcome.request_id = request.request_id;
    outcome.status = KernelGameplayRequestStatus_Rejected;
    outcome.graph_outcome = KernelGameplayGraphOutcome_NotSubmitted;
    outcome.rejection_reason = KernelGameplayRequestRejection_InvalidRequest;
    outcome.item_instance_id = request.selected_item_instance_id;
    outcome.domain_action = valid_domain_action(request.domain_action)
        ? request.domain_action
        : KernelDomainAction_None;
    return outcome;
}

const KernelEntityTemplateDefinition* find_entity_template(
    const KernelEngine& engine,
    std::uint32_t id) {
    const auto found = std::find_if(
        engine.authored_entity_templates().begin(),
        engine.authored_entity_templates().end(),
        [id](const KernelEntityTemplateDefinition& candidate) {
            return candidate.entity_template_id == id;
        });
    return found == engine.authored_entity_templates().end() ? nullptr : &*found;
}

bool actor_owns_item(
    const KernelEngine& engine,
    const ItemInstanceRecord& item,
    std::uint32_t actor) {
    if (item.residency.kind != KernelItemResidency_Inventory) {
        return false;
    }
    const InventoryContainerRecord* container =
        engine.item_store().find_container(item.residency.container_id);
    return container != nullptr && container->owner_entity_id == actor;
}

bool within_range(
    const KernelEngine& engine,
    std::uint32_t actor_id,
    std::uint32_t target_id,
    float range) {
    const std::optional<entt::entity> actor =
        engine.simulation_world().find_entity(actor_id);
    const std::optional<entt::entity> target =
        engine.simulation_world().find_entity(target_id);
    if (!actor.has_value() || !target.has_value() || range <= 0.0f ||
        !engine.simulation_world().registry().all_of<Transform>(*actor) ||
        !engine.simulation_world().registry().all_of<Transform>(*target)) {
        return false;
    }
    const glm::vec3 delta =
        engine.simulation_world().registry().get<Transform>(*target).position -
        engine.simulation_world().registry().get<Transform>(*actor).position;
    return glm::dot(delta, delta) <= range * range;
}

bool placement_within_range(
    const KernelEngine& engine,
    std::uint32_t actor_id,
    const KernelVec3& position,
    float range) {
    const std::optional<entt::entity> actor =
        engine.simulation_world().find_entity(actor_id);
    if (!actor.has_value() ||
        !engine.simulation_world().registry().all_of<Transform>(*actor) ||
        !std::isfinite(position.x) || !std::isfinite(position.y) ||
        !std::isfinite(position.z)) {
        return false;
    }
    const glm::vec3 requested{position.x, position.y, position.z};
    const glm::vec3 delta = requested -
        engine.simulation_world().registry().get<Transform>(*actor).position;
    return glm::dot(delta, delta) <= range * range;
}

bool placement_is_clear(
    const KernelEngine& engine,
    const KernelVec3& placement,
    NetId ignored_entity = 0u) {
    const glm::vec3 point{placement.x, placement.y, placement.z};
    if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
        !std::isfinite(point.z)) {
        return false;
    }
    constexpr glm::vec3 kPlacementClearance{0.25f};
    for (const ColliderInstance& collider :
         engine.simulation_world().collider_registry().instances()) {
        if (!collider.enabled || collider.entity_net_id == ignored_entity) {
            continue;
        }
        const glm::vec3 minimum =
            collider.world_bounds.center - collider.world_bounds.half_extents -
            kPlacementClearance;
        const glm::vec3 maximum =
            collider.world_bounds.center + collider.world_bounds.half_extents +
            kPlacementClearance;
        if (point.x >= minimum.x && point.x <= maximum.x &&
            point.y >= minimum.y && point.y <= maximum.y &&
            point.z >= minimum.z && point.z <= maximum.z) {
            return false;
        }
    }
    if (engine.has_static_collision_scene() && engine.physics_world() != nullptr) {
        physics::RayCastRequest ground{};
        ground.origin = point + glm::vec3{0.0f, 0.5f, 0.0f};
        ground.direction = glm::vec3{0.0f, -1.0f, 0.0f};
        ground.max_distance = 1.0f;
        ground.filter.collision_mask =
            physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
            physics::collision_layer_bit(
                physics::CollisionLayer::kStaticObstacle);
        ground.filter.object_kind_mask =
            (1u << static_cast<std::uint32_t>(
                physics::CollisionObjectKind::kTerrain)) |
            (1u << static_cast<std::uint32_t>(
                physics::CollisionObjectKind::kStaticObstacle));
        physics::CollisionHit hit{};
        if (!engine.physics_world()->ray_cast_closest(ground, &hit)) {
            return false;
        }
    }
    return true;
}

void set_prop_collision_enabled(
    KernelEngine& engine,
    NetId prop_entity_id,
    bool enabled) {
    for (ColliderInstance& collider :
         engine.simulation_world().collider_registry().mutable_instances()) {
        if (collider.entity_net_id != prop_entity_id) {
            continue;
        }
        collider.enabled = enabled;
        engine.set_physics_collider_enabled(collider.collider_id, enabled);
    }
}

bool has_line_of_sight(
    const KernelEngine& engine,
    std::uint32_t actor_id,
    std::uint32_t target_id,
    std::uint32_t blocking_mask) {
    const physics::PhysicsWorld* physics_world = engine.physics_world();
    if (physics_world == nullptr) return true;
    const std::optional<entt::entity> actor =
        engine.simulation_world().find_entity(actor_id);
    const std::optional<entt::entity> target =
        engine.simulation_world().find_entity(target_id);
    if (!actor.has_value() || !target.has_value()) return false;
    // Both ends stand off the ground: an actor's and a resting prop's
    // positions are at ground level, so a line between them grazed the ground
    // in between, and any slope or bump refused a pickup from a few metres
    // (aim + T, 2026-12-11). The actor sees from chest height -- where a shot
    // leaves it -- and looks at a point just above the target's base.
    constexpr float kSightOriginLift = 1.0f;
    constexpr float kSightTargetLift = 0.5f;
    const glm::vec3 origin =
        engine.simulation_world().registry().get<Transform>(*actor).position +
        glm::vec3(0.0f, kSightOriginLift, 0.0f);
    const glm::vec3 destination =
        engine.simulation_world().registry().get<Transform>(*target).position +
        glm::vec3(0.0f, kSightTargetLift, 0.0f);
    const glm::vec3 displacement = destination - origin;
    const float distance = glm::length(displacement);
    if (distance == 0.0f) return true;
    physics::RayCastRequest ray;
    ray.origin = origin;
    ray.direction = displacement / distance;
    ray.max_distance = distance;
    ray.filter = collision_filter_from_mask(blocking_mask);
    ray.filter.ignored_entity_net_id = actor_id;
    const std::vector<physics::CollisionHit> hits =
        physics_world->ray_cast_all(ray);
    return hits.empty() || hits.front().identity.entity_net_id == target_id;
}

bool decorate_item_prop_impl(
    KernelEngine& engine,
    std::uint32_t prop_id,
    const ItemInstanceRecord& item) {
    const std::optional<entt::entity> entity =
        engine.simulation_world().find_entity(prop_id);
    if (!entity.has_value()) return false;
    entt::registry& registry = engine.simulation_world().registry();
    registry.emplace_or_replace<ItemTemplateRef>(
        *entity,
        ItemTemplateRef{item.item_template_id});
    registry.emplace_or_replace<ItemInstanceRef>(
        *entity,
        ItemInstanceRef{item.item_instance_id});
    registry.emplace_or_replace<PropWorldMode>(
        *entity,
        PropWorldMode{static_cast<PropMode>(item.residency.world_mode)});
    for (const KernelPortableStateFieldDefinition& field : item.portable_state) {
        if (field.world_projection !=
            KernelPortableStateProjection_HealthCurrent) {
            continue;
        }
        if (!registry.all_of<Health>(*entity)) {
            return false;
        }
        Health& health = registry.get<Health>(*entity);
        health.hp = static_cast<std::uint16_t>(std::min<std::uint32_t>(
            field.uint32_default,
            health.max_hp));
    }
    return true;
}

std::optional<std::uint32_t> spawn_prop(
    KernelEngine& engine,
    const KernelItemTemplateDefinition& item_template,
    const KernelVec3& position) {
    if (item_template.entity_template_id == 0) return std::nullopt;
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_template_id = item_template.entity_template_id;
    create.position = position;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t prop_id = 0;
    if (!EntityLifecycleSystem{}.create_entity(
            engine, create, &prop_id, false)) {
        return std::nullopt;
    }
    return prop_id;
}

void reject(
    KernelGameplayRequestOutcome* outcome,
    KernelGameplayRequestRejectionReason reason) {
    outcome->status = KernelGameplayRequestStatus_Rejected;
    outcome->rejection_reason = static_cast<std::uint8_t>(reason);
}

// Whether the weapon container already holds a weapon of `weapon_id`. A
// second one is refused: the input selects weapons by id, so it could never
// be drawn, and taking it as a refill would reset the staff's cooldown.
bool holds_weapon_id(
    const ItemStore& items,
    const InventoryContainerRecord& container,
    std::uint32_t weapon_id) {
    for (const KernelItemInstanceId id : container.slots) {
        const ItemInstanceRecord* held = id == 0u ? nullptr : items.find_item(id);
        const KernelItemTemplateDefinition* definition =
            held == nullptr ? nullptr : items.find_template(held->item_template_id);
        if (definition != nullptr && definition->is_weapon != 0u &&
            definition->weapon_id == weapon_id) {
            return true;
        }
    }
    return false;
}

// The weapon a new one replaces: none while the container has an empty slot
// (the new one goes there), else the one in the taker's hand, else the first.
KernelItemInstanceId weapon_to_swap_out(
    const InventoryContainerRecord& container,
    const WeaponState* weapon) {
    if (std::find(container.slots.begin(), container.slots.end(), 0u) !=
        container.slots.end()) {
        return 0u;
    }
    if (weapon != nullptr && weapon->active_weapon_slot < weapon->weapon_slot_count &&
        weapon->active_weapon_slot < kWeaponSlotCount) {
        const KernelItemInstanceId in_hand = weapon->item_ids[weapon->active_weapon_slot];
        if (in_hand != 0u &&
            std::find(container.slots.begin(), container.slots.end(), in_hand) !=
                container.slots.end()) {
            return in_hand;
        }
    }
    return container.slots.empty() ? 0u : container.slots.front();
}

const WeaponState* weapon_state_of(World& world, NetId net_id) {
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    return entity.has_value() ? world.registry().try_get<WeaponState>(*entity) : nullptr;
}

class ScopeTransferTransaction {
public:
    ScopeTransferTransaction(
        KernelEngine& engine,
        const KernelGameplayRequestOutcome* outcome)
        : engine_(engine), outcome_(outcome) {}

    bool claim(KernelItemInstanceId item_instance_id, NetId prop_entity_id) {
        if (armed_) return false;
        checkpoint_ = engine_.scope_transfer_publication_checkpoint();
        if (!engine_.claim_scope_transfer(item_instance_id, prop_entity_id)) {
            return false;
        }
        item_instance_id_ = item_instance_id;
        prop_entity_id_ = prop_entity_id;
        armed_ = true;
        return true;
    }

    ~ScopeTransferTransaction() {
        if (!armed_) return;
        engine_.finish_scope_transfer(
            item_instance_id_,
            prop_entity_id_,
            outcome_ != nullptr &&
                outcome_->status == KernelGameplayRequestStatus_Committed,
            checkpoint_);
    }

private:
    KernelEngine& engine_;
    const KernelGameplayRequestOutcome* outcome_ = nullptr;
    KernelItemInstanceId item_instance_id_ = 0;
    NetId prop_entity_id_ = 0;
    std::pair<std::size_t, std::size_t> checkpoint_{};
    bool armed_ = false;
};

std::optional<ActionGraphCommandBatch> prepare_item_graph_batch(
    KernelEngine& engine,
    const KernelGameplayRequest& request,
    const ItemInstanceRecord& item,
    const KernelItemTemplateDefinition& item_template,
    std::uint8_t domain_action,
    std::uint32_t quantity) {
    if (item_template.item_used_trigger.struct_size <
        sizeof(KernelActionTriggerDefinition)) {
        return std::nullopt;
    }
    const auto binding = compile_action_trigger_definition(
        TriggerEventType::kItemUsed,
        item_template.item_used_trigger);
    if (!binding.has_value()) return std::nullopt;
    const std::optional<entt::entity> actor =
        engine.simulation_world().find_entity(request.instigator_net_id);
    if (!actor.has_value()) return std::nullopt;
    glm::vec3 position =
        engine.simulation_world().registry().get<Transform>(*actor).position;
    if (domain_action == KernelDomainAction_Throw) {
        position += kThrowMuzzleOffset;
    }
    const TriggerEvent event{
        TriggerEventType::kItemUsed,
        0u,
        request.instigator_net_id,
        request.target_net_id,
        position,
        glm::vec3{
            request.throw_direction.x,
            request.throw_direction.y,
            request.throw_direction.z},
        std::nullopt,
        ItemUsedPayload{
            item.item_instance_id,
            item.item_template_id,
            domain_action,
            quantity,
        },
    };
    const ActionExecutionProvenance provenance{
        request.request_id,
        static_cast<std::uint32_t>(request.request_id),
        engine.current_tick(),
        request.instigator_net_id,
        request.requester_peer,
        0u,
        ActionAuthoritySource::kAuthoritativeSimulation,
        request.requester_peer,
    };
    std::vector<ActionGraphCommand> commands;
    if (!evaluate_action_graph(
            *binding,
            0u,
            event,
            provenance,
            &commands,
            nullptr)) {
        return std::nullopt;
    }
    for (const ActionGraphCommand& command : commands) {
        if (const auto* refill =
                std::get_if<ActionRefillWeaponReserveCommand>(&command);
            refill != nullptr &&
            !refill_has_room(engine.simulation_world(), *refill)) {
            return std::nullopt;
        }
        const auto* damage = std::get_if<ActionApplyDamageCommand>(&command);
        const auto* health_change =
            std::get_if<ActionApplyHealthChangeCommand>(&command);
        if (damage != nullptr || health_change != nullptr) {
            const NetId target_id = damage != nullptr
                ? damage->target
                : health_change->target;
            const std::optional<entt::entity> target =
                engine.simulation_world().find_entity(target_id);
            if (!target.has_value() ||
                !engine.simulation_world().registry().all_of<Health>(*target)) {
                return std::nullopt;
            }
        }
    }
    return ActionGraphCommandBatch{
        event,
        provenance,
        0u,
        std::move(commands),
    };
}

}  // namespace

bool ItemGameplaySystem::decorate_item_prop(
    KernelEngine& engine,
    std::uint32_t prop_id,
    const ItemInstanceRecord& item) const {
    return decorate_item_prop_impl(engine, prop_id, item);
}

bool ItemGameplaySystem::submit_request(
    KernelEngine& engine,
    const KernelGameplayRequest& request) const {
    if (request.struct_size < sizeof(KernelGameplayRequest) ||
        request.request_id == 0 || request.instigator_net_id == 0) {
        return false;
    }
    const auto duplicate = std::find_if(
        engine.processed_gameplay_requests_.begin(),
        engine.processed_gameplay_requests_.end(),
        [&](const KernelGameplayRequestOutcome& candidate) {
            return candidate.requester_peer == request.requester_peer &&
                candidate.request_id == request.request_id;
        });
    if (duplicate != engine.processed_gameplay_requests_.end()) {
        engine.queue_gameplay_request_outcome(*duplicate);
        return true;
    }

    KernelGameplayRequestOutcome outcome = outcome_for(request);
    if (!valid_domain_action(request.domain_action)) {
        reject(&outcome, KernelGameplayRequestRejection_InvalidRequest);
        engine.processed_gameplay_requests_.push_back(outcome);
        engine.queue_gameplay_request_outcome(outcome);
        return true;
    }
    const std::optional<entt::entity> instigator =
        engine.world_.find_entity(request.instigator_net_id);
    if (!instigator.has_value()) {
        reject(&outcome, KernelGameplayRequestRejection_UnknownInstigator);
    } else if (!engine.world_.registry().all_of<NetworkIdentity>(*instigator) ||
               engine.world_.registry().get<NetworkIdentity>(*instigator)
                       .owner_peer != request.requester_peer) {
        reject(&outcome, KernelGameplayRequestRejection_NotAuthorized);
    } else if (const Health* health =
                   engine.world_.registry().try_get<Health>(*instigator);
               health != nullptr && health->max_hp > 0u && health->hp == 0u) {
        reject(&outcome, KernelGameplayRequestRejection_InstigatorDead);
    } else if (const Sheltered* sheltered =
                   engine.world_.registry().try_get<Sheltered>(*instigator);
               sheltered != nullptr &&
               request.domain_action != KernelDomainAction_Transfer &&
               (request.domain_action != KernelDomainAction_Activate ||
                request.target_net_id != sheltered->shelter_net_id)) {
        // From inside, the things to ask are to activate the building again,
        // which is how an occupant asks to come out, and to take from its
        // stock.
        reject(&outcome, KernelGameplayRequestRejection_InstigatorSheltered);
    } else {
        ScopeTransferTransaction transfer_transaction(engine, &outcome);
        ItemInstanceRecord* item = request.selected_item_instance_id == 0
            ? nullptr
            : engine.item_store_.find_item(request.selected_item_instance_id);
        std::optional<entt::entity> target =
            request.target_net_id == 0
            ? std::nullopt
            : engine.world_.find_entity(request.target_net_id);
        if (request.target_net_id != 0u && !target.has_value()) {
            reject(&outcome, KernelGameplayRequestRejection_UnknownTarget);
            goto record_outcome;
        }
        if (item == nullptr && target.has_value() &&
            engine.world_.registry().all_of<ItemInstanceRef>(*target)) {
            const ItemInstanceRef& ref =
                engine.world_.registry().get<ItemInstanceRef>(*target);
            item = engine.item_store_.find_item(ref.item_instance_id);
            outcome.item_instance_id = ref.item_instance_id;
        }
        if (request.selected_item_instance_id != 0u && item == nullptr) {
            reject(&outcome, KernelGameplayRequestRejection_UnknownItem);
            goto record_outcome;
        }

        if (request.domain_action == KernelDomainAction_Transfer) {
            // Out of a camp's stock (K9, D7): only from the building the
            // instigator is inside, only onto itself.
            if (item == nullptr || request.selected_item_instance_id == 0u ||
                item->terminal ||
                item->residency.kind != KernelItemResidency_Inventory) {
                reject(&outcome, KernelGameplayRequestRejection_UnknownItem);
                goto record_outcome;
            }
            const InventoryContainerRecord* stock =
                engine.item_store_.find_container(item->residency.container_id);
            const Sheltered* inside =
                engine.world_.registry().try_get<Sheltered>(*instigator);
            if (stock == nullptr || inside == nullptr ||
                inside->shelter_net_id == 0u ||
                stock->owner_entity_id != inside->shelter_net_id) {
                reject(&outcome, KernelGameplayRequestRejection_NotAuthorized);
                goto record_outcome;
            }
            const KernelItemTemplateDefinition* definition =
                engine.item_store_.find_template(item->item_template_id);
            if (definition == nullptr) {
                reject(&outcome, KernelGameplayRequestRejection_UnknownItem);
                goto record_outcome;
            }
            const std::uint32_t quantity = request.requested_quantity == 0u
                ? item->quantity
                : request.requested_quantity;
            if (quantity > item->quantity) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidQuantity);
                goto record_outcome;
            }
            const bool weapon_item = definition->is_weapon != 0u;
            if (weapon_item &&
                !engine.world_.registry().all_of<PlayerTag>(*instigator)) {
                reject(&outcome, KernelGameplayRequestRejection_NotAuthorized);
                goto record_outcome;
            }
            const InventoryContainerRecord* own = weapon_item
                ? engine.item_store_.find_weapon_container_for_owner(
                      request.instigator_net_id)
                : engine.item_store_.find_container_for_owner(
                      request.instigator_net_id);
            if (own == nullptr) {
                reject(&outcome, KernelGameplayRequestRejection_InventoryFull);
                goto record_outcome;
            }
            // Four weapons, any kind, one of each: a full container gives up
            // the one in hand, which goes down where the taker went in,
            // which is where it comes out (D11).
            if (weapon_item && holds_weapon_id(engine.item_store_, *own, definition->weapon_id)) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
                goto record_outcome;
            }
            if (const KernelItemInstanceId out = weapon_item
                    ? weapon_to_swap_out(*own, weapon_state_of(engine.world_, request.instigator_net_id))
                    : 0u;
                out != 0u) {
                const KernelVec3 entry{
                    inside->entry_position.x,
                    inside->entry_position.y,
                    inside->entry_position.z};
                std::uint32_t swapped_prop = 0;
                if (!engine.server_drop_inventory_item(out, entry, &swapped_prop)) {
                    reject(&outcome, KernelGameplayRequestRejection_InventoryFull);
                    goto record_outcome;
                }
            }
            const KernelInventoryContainerId own_id = own->inventory_container_id;
            const auto taken = engine.item_store_.transfer_to_container(
                item->item_instance_id, quantity, own_id);
            if (!taken.has_value()) {
                reject(&outcome, KernelGameplayRequestRejection_InventoryFull);
                goto record_outcome;
            }
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.item_instance_id = *taken;
            outcome.committed_quantity = quantity;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }

        const KernelItemTemplateDefinition* item_template = item == nullptr
            ? nullptr
            : engine.item_store_.find_template(item->item_template_id);
        const std::uint8_t action = request.domain_action;
        GameplayRequestContext context = GameplayRequestContext::kInvalid;
        float interaction_range = 0.0f;
        std::uint32_t capabilities = 0;
        bool line_of_sight_required = false;
        std::uint32_t line_of_sight_blocking_mask = 0;
        if (item != nullptr && item_template != nullptr) {
            capabilities = item_template->capability_flags;
            interaction_range = item_template->interaction_range;
            line_of_sight_required = item_template->line_of_sight_required != 0;
            line_of_sight_blocking_mask =
                item_template->line_of_sight_blocking_mask;
            if (item->residency.kind == KernelItemResidency_Inventory) {
                if (!actor_owns_item(engine, *item, request.instigator_net_id)) {
                    reject(&outcome, KernelGameplayRequestRejection_NotAuthorized);
                    goto record_outcome;
                }
                context = GameplayRequestContext::kInventoryItem;
            } else if (item->residency.kind == KernelItemResidency_World &&
                       item->residency.world_mode ==
                           KernelWorldItemMode_Carrying) {
                if (item->residency.carrier_entity_id !=
                    request.instigator_net_id) {
                    reject(&outcome, KernelGameplayRequestRejection_Claimed);
                    goto record_outcome;
                }
                context = GameplayRequestContext::kCarryingItem;
            } else if (item->residency.kind == KernelItemResidency_World &&
                       item->residency.world_mode == KernelWorldItemMode_Placed) {
                context = GameplayRequestContext::kPlacedItem;
            } else {
                reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
                goto record_outcome;
            }
        } else if (target.has_value() &&
                   engine.world_.registry().all_of<EntityTemplateRef>(*target)) {
            const std::uint32_t entity_template_id =
                engine.world_.registry().get<EntityTemplateRef>(*target)
                    .entity_template_id;
            const KernelEntityTemplateDefinition* entity_template =
                find_entity_template(engine, entity_template_id);
            if (entity_template != nullptr &&
                entity_template->entity_type == KernelEntityType_Prop) {
                capabilities = entity_template->prop.interaction.capability_flags;
                interaction_range =
                    entity_template->prop.interaction.interaction_range;
                line_of_sight_required =
                    entity_template->prop.interaction.line_of_sight_required != 0;
                line_of_sight_blocking_mask =
                    entity_template->prop.interaction
                        .line_of_sight_blocking_mask;
                const PropWorldMode* mode =
                    engine.world_.registry().try_get<PropWorldMode>(*target);
                if (mode != nullptr &&
                    mode->mode == PropMode::kCarrying) {
                    const CarriedBy* carried =
                        engine.world_.registry().try_get<CarriedBy>(*target);
                    if (carried == nullptr ||
                        carried->carrier_entity_id != request.instigator_net_id) {
                        reject(&outcome, KernelGameplayRequestRejection_Claimed);
                        goto record_outcome;
                    }
                    context = GameplayRequestContext::kCarryingProp;
                } else if (mode != nullptr &&
                           mode->mode == PropMode::kPlaced) {
                    context = GameplayRequestContext::kPlacedProp;
                }
            }
        }

        if (!action_allowed_in_context(context, action)) {
            reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
            goto record_outcome;
        }
        const std::uint32_t required =
            required_capability(context, action);
        if (required != 0u && (capabilities & required) == 0u) {
            reject(&outcome, KernelGameplayRequestRejection_MissingCapability);
            goto record_outcome;
        }
        if (line_of_sight_required && target.has_value() &&
            !has_line_of_sight(
                engine,
                request.instigator_net_id,
                request.target_net_id,
                line_of_sight_blocking_mask)) {
            reject(&outcome, KernelGameplayRequestRejection_LineOfSight);
            goto record_outcome;
        }
        if (action != KernelDomainAction_Consume &&
            action != KernelDomainAction_Place &&
            action != KernelDomainAction_Throw &&
            (!target.has_value() ||
             !within_range(
                 engine,
                 request.instigator_net_id,
                 request.target_net_id,
                 interaction_range))) {
            reject(&outcome, KernelGameplayRequestRejection_OutOfRange);
            goto record_outcome;
        }
        if ((action == KernelDomainAction_Pickup ||
             action == KernelDomainAction_Carry ||
             action == KernelDomainAction_Place ||
             action == KernelDomainAction_Throw) &&
            !transfer_transaction.claim(
                item == nullptr ? 0u : item->item_instance_id,
                target.has_value() ? request.target_net_id : 0u)) {
            reject(&outcome, KernelGameplayRequestRejection_Claimed);
            goto record_outcome;
        }

        if (action == KernelDomainAction_Activate) {
            if ((capabilities & KernelItemCapability_Interactable) == 0 ||
                !target.has_value()) {
                reject(&outcome, KernelGameplayRequestRejection_MissingCapability);
                goto record_outcome;
            }
            KernelServerEntityActivateInfo activate{};
            activate.struct_size = sizeof(activate);
            activate.subject_net_id = request.target_net_id;
            activate.instigator_net_id = request.instigator_net_id;
            activate.target_net_id = request.target_net_id;
            activate.action_instance_id =
                static_cast<std::uint32_t>(request.request_id);
            activate.request_id = request.request_id;
            if (!ActivationSystem{}.activate_entity(engine, activate)) {
                reject(&outcome, KernelGameplayRequestRejection_GraphRejected);
                goto record_outcome;
            }
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.graph_outcome = KernelGameplayGraphOutcome_Succeeded;
            outcome.prop_entity_id = request.target_net_id;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }

        if (item == nullptr && target.has_value() &&
            action == KernelDomainAction_Carry) {
            if ((capabilities & KernelItemCapability_Carryable) == 0) {
                reject(&outcome, KernelGameplayRequestRejection_MissingCapability);
                goto record_outcome;
            }
            engine.world_.registry().emplace_or_replace<CarriedBy>(
                *target,
                CarriedBy{request.instigator_net_id});
            engine.world_.registry().emplace_or_replace<PropWorldMode>(
                *target,
                PropWorldMode{PropMode::kCarrying});
            engine.world_.registry().get_or_emplace<Velocity>(*target).linear =
                glm::vec3{0.0f};
            set_prop_collision_enabled(engine, request.target_net_id, false);
            engine.queue_prop_state_change(request.target_net_id);
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.prop_entity_id = request.target_net_id;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }
        if (item == nullptr && target.has_value() &&
            (action == KernelDomainAction_Place ||
             action == KernelDomainAction_Throw)) {
            if (!placement_within_range(
                    engine,
                    request.instigator_net_id,
                    request.placement_position,
                    4.0f) && action == KernelDomainAction_Place) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidPlacement);
                goto record_outcome;
            }
            if (action == KernelDomainAction_Place) {
                if (!placement_is_clear(
                        engine, request.placement_position, request.target_net_id)) {
                    reject(
                        &outcome,
                        KernelGameplayRequestRejection_InvalidPlacement);
                    goto record_outcome;
                }
                engine.world_.registry().get<Transform>(*target).position = glm::vec3{
                    request.placement_position.x,
                    request.placement_position.y,
                    request.placement_position.z};
                engine.world_.registry().emplace_or_replace<PropWorldMode>(
                    *target,
                    PropWorldMode{PropMode::kPlaced});
                set_prop_collision_enabled(engine, request.target_net_id, true);
            } else {
                glm::vec3 direction{
                    request.throw_direction.x,
                    request.throw_direction.y,
                    request.throw_direction.z};
                if ((capabilities & KernelItemCapability_Throwable) == 0 ||
                    !std::isfinite(direction.x) ||
                    !std::isfinite(direction.y) ||
                    !std::isfinite(direction.z) ||
                    glm::dot(direction, direction) == 0.0f) {
                    reject(&outcome, KernelGameplayRequestRejection_MissingCapability);
                    goto record_outcome;
                }
                direction = glm::normalize(direction);
                const EntityTemplateRef& template_ref =
                    engine.world_.registry().get<EntityTemplateRef>(*target);
                const KernelEntityTemplateDefinition* entity_template =
                    find_entity_template(engine, template_ref.entity_template_id);
                const std::optional<glm::vec3> origin =
                    throw_origin(engine, request.instigator_net_id);
                if (entity_template == nullptr || !origin.has_value() ||
                    !begin_thrown_prop_motion(
                        engine,
                        *target,
                        *origin,
                        direction,
                        entity_template->prop
                            .throw_trajectory_projectile_template_id,
                        request.instigator_net_id)) {
                    reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
                    goto record_outcome;
                }
                engine.world_.registry().emplace_or_replace<PropWorldMode>(
                    *target,
                    PropWorldMode{PropMode::kInFlight});
                set_prop_collision_enabled(engine, request.target_net_id, true);
            }
            engine.world_.registry().remove<CarriedBy>(*target);
            engine.queue_prop_state_change(request.target_net_id);
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.prop_entity_id = request.target_net_id;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }

        if (item == nullptr || item_template == nullptr) {
            reject(&outcome, KernelGameplayRequestRejection_UnknownItem);
            goto record_outcome;
        }

        if (action == KernelDomainAction_Consume) {
            std::optional<ActionGraphCommandBatch> item_graph_batch;
            if (item_template->item_used_trigger.struct_size >=
                sizeof(KernelActionTriggerDefinition)) {
                const auto binding = compile_action_trigger_definition(
                    TriggerEventType::kItemUsed,
                    item_template->item_used_trigger);
                if (!binding.has_value()) {
                    reject(&outcome, KernelGameplayRequestRejection_GraphRejected);
                    goto record_outcome;
                }
                const glm::vec3 position =
                    engine.world_.registry().get<Transform>(*instigator).position;
                const TriggerEvent event{
                    TriggerEventType::kItemUsed,
                    0u,
                    request.instigator_net_id,
                    request.target_net_id,
                    position,
                    glm::vec3{
                        request.throw_direction.x,
                        request.throw_direction.y,
                        request.throw_direction.z},
                    std::nullopt,
                    ItemUsedPayload{
                        item->item_instance_id,
                        item->item_template_id,
                        KernelDomainAction_Consume,
                        item_template->use_policy.quantity_cost,
                    },
                };
                const ActionExecutionProvenance provenance{
                    request.request_id,
                    static_cast<std::uint32_t>(request.request_id),
                    engine.tick_loop_.current_tick(),
                    request.instigator_net_id,
                    request.requester_peer,
                    0u,
                    ActionAuthoritySource::kAuthoritativeSimulation,
                    request.requester_peer,
                };
                std::vector<ActionGraphCommand> commands;
                if (!evaluate_action_graph(
                        *binding,
                        0u,
                        event,
                        provenance,
                        &commands,
                        nullptr)) {
                    reject(&outcome, KernelGameplayRequestRejection_GraphRejected);
                    goto record_outcome;
                }
                for (const ActionGraphCommand& command : commands) {
                    if (const auto* refill =
                            std::get_if<ActionRefillWeaponReserveCommand>(
                                &command);
                        refill != nullptr &&
                        !refill_has_room(engine.world_, *refill)) {
                        reject(
                            &outcome,
                            KernelGameplayRequestRejection_GraphRejected);
                        goto record_outcome;
                    }
                    const auto* damage =
                        std::get_if<ActionApplyDamageCommand>(&command);
                    const auto* health_change =
                        std::get_if<ActionApplyHealthChangeCommand>(&command);
                    if (damage != nullptr || health_change != nullptr) {
                        const NetId target_id = damage != nullptr
                            ? damage->target
                            : health_change->target;
                        const std::optional<entt::entity> target =
                            engine.world_.find_entity(target_id);
                        if (!target.has_value() ||
                            !engine.world_.registry().all_of<Health>(
                                *target)) {
                            reject(
                                &outcome,
                                KernelGameplayRequestRejection_GraphRejected);
                            goto record_outcome;
                        }
                    }
                }
                item_graph_batch = ActionGraphCommandBatch{
                    event,
                    provenance,
                    0u,
                    std::move(commands),
                };
            }
            const auto consumed = engine.item_store_.consume(
                item->item_instance_id,
                engine.tick_loop_.current_tick());
            if (!consumed.has_value()) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidQuantity);
                goto record_outcome;
            }
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.committed_quantity = consumed->committed_quantity;
            if (item_graph_batch.has_value()) {
                outcome.graph_outcome = execute_action_graph_command_batch(
                    engine,
                    *item_graph_batch,
                    engine.current_server_time_us())
                    ? KernelGameplayGraphOutcome_Succeeded
                    : KernelGameplayGraphOutcome_FailedAfterCommit;
            } else {
                outcome.graph_outcome =
                    KernelGameplayGraphOutcome_NotSubmitted;
            }
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }

        if (action == KernelDomainAction_Pickup) {
            // A weapon goes to the weapon container, into any empty slot,
            // and only a player picks one up (design D13).
            const bool weapon_item = item_template->is_weapon != 0u;
            if (weapon_item) {
                const std::optional<entt::entity> picker =
                    engine.world_.find_entity(request.instigator_net_id);
                if (!picker.has_value() ||
                    !engine.world_.registry().all_of<PlayerTag>(*picker)) {
                    reject(&outcome, KernelGameplayRequestRejection_NotAuthorized);
                    goto record_outcome;
                }
            }
            const InventoryContainerRecord* container = weapon_item
                ? engine.item_store_.find_weapon_container_for_owner(
                      request.instigator_net_id)
                : engine.item_store_.find_container_for_owner(
                      request.instigator_net_id);
            if (container == nullptr) {
                reject(&outcome, KernelGameplayRequestRejection_InventoryFull);
                goto record_outcome;
            }
            // Four weapons, any kind, one of each. A full container gives up
            // the one in hand, to the picker's feet (D11) or, in the air, the
            // ground below them. Its magazine is written back to it when the
            // loadout is rebuilt, after this request.
            if (weapon_item &&
                holds_weapon_id(engine.item_store_, *container, item_template->weapon_id)) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
                goto record_outcome;
            }
            KernelItemInstanceId swapped_out = weapon_item
                ? weapon_to_swap_out(*container, weapon_state_of(engine.world_, request.instigator_net_id))
                : 0u;
            std::uint32_t swapped_prop = 0;
            if (swapped_out != 0u) {
                const ItemInstanceRecord* held =
                    engine.item_store_.find_item(swapped_out);
                const KernelItemTemplateDefinition* held_template = held == nullptr
                    ? nullptr
                    : engine.item_store_.find_template(held->item_template_id);
                const std::optional<entt::entity> picker =
                    engine.world_.find_entity(request.instigator_net_id);
                glm::vec3 feet =
                    engine.world_.registry().get<Transform>(*picker).position;
                // Off the ground, to the ground below: a world prop does not
                // fall, so at the feet it would hang there. Standing, the feet
                // are where it goes, whatever is stood on.
                if (const MovementState* movement =
                        engine.world_.registry().try_get<MovementState>(*picker);
                    movement != nullptr &&
                    movement->ground_state == MovementState::GroundState::kAirborne) {
                    feet = engine.grounded_drop_point(feet);
                }
                const auto prop = held_template == nullptr
                    ? std::optional<std::uint32_t>{}
                    : spawn_prop(
                          engine,
                          *held_template,
                          KernelVec3{feet.x, feet.y, feet.z});
                if (!prop.has_value() ||
                    !engine.item_store_.move_to_world(
                        swapped_out, *prop, KernelWorldItemMode_Placed)) {
                    if (prop.has_value()) {
                        EntityLifecycleSystem{}.destroy_entity(
                            engine, *prop, KernelDespawnReason_Destroyed);
                    }
                    reject(&outcome, KernelGameplayRequestRejection_InventoryFull);
                    goto record_outcome;
                }
                swapped_prop = *prop;
                (void)decorate_item_prop(
                    engine, swapped_prop, *engine.item_store_.find_item(swapped_out));
            }
            // Re-read: dropping the old weapon touched the container.
            container = engine.item_store_.find_container(
                container->inventory_container_id);
            const KernelItemInstanceId source_item_id = item->item_instance_id;
            const std::uint32_t source_quantity = item->quantity;
            const std::vector<KernelPortableStateFieldDefinition>
                portable_state_before = item->portable_state;
            if (target.has_value() &&
                engine.world_.registry().all_of<Health>(*target)) {
                const std::uint16_t hp =
                    engine.world_.registry().get<Health>(*target).hp;
                for (KernelPortableStateFieldDefinition& field :
                     item->portable_state) {
                    if (field.world_projection ==
                        KernelPortableStateProjection_HealthCurrent) {
                        field.uint32_default = hp;
                    }
                }
            }
            const auto inventory_item =
                engine.item_store_.transfer_world_to_inventory(
                    source_item_id,
                    container->inventory_container_id);
            if (!inventory_item.has_value()) {
                ItemInstanceRecord* source =
                    engine.item_store_.find_item(source_item_id);
                if (source != nullptr && !source->terminal) {
                    source->portable_state = portable_state_before;
                }
                // Put the swapped-out weapon back where it was.
                if (swapped_out != 0u &&
                    engine.item_store_.move_to_inventory(
                        swapped_out, container->inventory_container_id)) {
                    EntityLifecycleSystem{}.destroy_entity(
                        engine, swapped_prop, KernelDespawnReason_Destroyed);
                }
                reject(&outcome, KernelGameplayRequestRejection_InventoryFull);
                goto record_outcome;
            }
            // From afar it goes out as an aimed pickup naming the picker, so
            // every client can fly it to their hand; at the feet it is simply
            // gone, as before.
            if ((request.flags & KERNEL_GAMEPLAY_REQUEST_FLAG_AIMED_PICKUP) != 0u) {
                EntityLifecycleSystem{}.destroy_aimed_pickup(
                    engine, request.target_net_id, request.instigator_net_id);
            } else {
                EntityLifecycleSystem{}.destroy_entity(
                    engine,
                    request.target_net_id,
                    KernelDespawnReason_Destroyed);
            }
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.item_instance_id = *inventory_item;
            outcome.committed_quantity = source_quantity;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }

        if (action == KernelDomainAction_Carry) {
            if ((capabilities & KernelItemCapability_Carryable) == 0 ||
                !engine.item_store_.set_world_mode(
                    item->item_instance_id,
                    KernelWorldItemMode_Carrying,
                    request.instigator_net_id)) {
                reject(&outcome, KernelGameplayRequestRejection_Claimed);
                goto record_outcome;
            }
            engine.world_.registry().emplace_or_replace<CarriedBy>(
                *target,
                CarriedBy{request.instigator_net_id});
            engine.world_.registry().emplace_or_replace<PropWorldMode>(
                *target,
                PropWorldMode{PropMode::kCarrying});
            engine.world_.registry().get_or_emplace<Velocity>(*target).linear =
                glm::vec3{0.0f};
            set_prop_collision_enabled(engine, request.target_net_id, false);
            engine.queue_prop_state_change(request.target_net_id);
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.prop_entity_id = request.target_net_id;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }

        if (action == KernelDomainAction_Place) {
            if (!placement_within_range(
                    engine,
                    request.instigator_net_id,
                    request.placement_position,
                    4.0f) ||
                !placement_is_clear(
                    engine,
                    request.placement_position,
                    item->residency.kind == KernelItemResidency_World
                        ? item->residency.prop_entity_id
                        : 0u)) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidPlacement);
                goto record_outcome;
            }
            if (item->residency.kind == KernelItemResidency_World) {
                const std::optional<entt::entity> prop =
                    engine.world_.find_entity(item->residency.prop_entity_id);
                if (!prop.has_value()) {
                    reject(&outcome, KernelGameplayRequestRejection_StaleReference);
                    goto record_outcome;
                }
                Transform& transform =
                    engine.world_.registry().get<Transform>(*prop);
                transform.position = glm::vec3{
                    request.placement_position.x,
                    request.placement_position.y,
                    request.placement_position.z};
                engine.item_store_.set_world_mode(
                    item->item_instance_id,
                    KernelWorldItemMode_Placed);
                engine.world_.registry().emplace_or_replace<PropWorldMode>(
                    *prop,
                    PropWorldMode{PropMode::kPlaced});
                engine.world_.registry().remove<CarriedBy>(*prop);
                set_prop_collision_enabled(
                    engine, item->residency.prop_entity_id, true);
                outcome.prop_entity_id = item->residency.prop_entity_id;
                engine.queue_prop_state_change(item->residency.prop_entity_id);
            } else {
                const std::uint32_t quantity = request.requested_quantity == 0u
                    ? item->quantity
                    : request.requested_quantity;
                if (quantity == 0u || quantity > item->quantity ||
                    (item_template->item_mode == KernelItemMode_Stateful &&
                     quantity != 1u)) {
                    reject(
                        &outcome,
                        KernelGameplayRequestRejection_InvalidQuantity);
                    goto record_outcome;
                }
                const KernelInventoryContainerId source_container_id =
                    item->residency.container_id;
                const auto prop_id = spawn_prop(
                    engine,
                    *item_template,
                    request.placement_position);
                if (!prop_id.has_value()) {
                    reject(&outcome, KernelGameplayRequestRejection_InvalidPlacement);
                    goto record_outcome;
                }
                KernelItemInstanceId placed_id = item->item_instance_id;
                const bool whole_stack = quantity == item->quantity;
                if (whole_stack) {
                    if (!engine.item_store_.move_to_world(
                            placed_id,
                            *prop_id,
                            KernelWorldItemMode_Placed)) {
                        EntityLifecycleSystem{}.destroy_entity(
                            engine, *prop_id, KernelDespawnReason_Destroyed);
                        reject(
                            &outcome,
                            KernelGameplayRequestRejection_InvalidPlacement);
                        goto record_outcome;
                    }
                } else {
                    const auto split = engine.item_store_.split_to_world(
                        placed_id,
                        quantity,
                        *prop_id,
                        KernelWorldItemMode_Placed);
                    if (!split.has_value()) {
                        EntityLifecycleSystem{}.destroy_entity(
                            engine, *prop_id, KernelDespawnReason_Destroyed);
                        reject(
                            &outcome,
                            KernelGameplayRequestRejection_InvalidQuantity);
                        goto record_outcome;
                    }
                    placed_id = *split;
                }
                item = engine.item_store_.find_item(placed_id);
                if (!decorate_item_prop(engine, *prop_id, *item)) {
                    (void)engine.item_store_.move_to_inventory(
                        placed_id, source_container_id);
                    EntityLifecycleSystem{}.destroy_entity(
                        engine, *prop_id, KernelDespawnReason_Destroyed);
                    reject(
                        &outcome,
                        KernelGameplayRequestRejection_InvalidPlacement);
                    goto record_outcome;
                }
                outcome.prop_entity_id = *prop_id;
                outcome.item_instance_id = placed_id;
                outcome.committed_quantity = quantity;
            }
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }

        if (action == KernelDomainAction_Throw) {
            if ((capabilities & KernelItemCapability_Throwable) == 0) {
                reject(&outcome, KernelGameplayRequestRejection_MissingCapability);
                goto record_outcome;
            }
            glm::vec3 direction{
                request.throw_direction.x,
                request.throw_direction.y,
                request.throw_direction.z};
            if (!std::isfinite(direction.x) || !std::isfinite(direction.y) ||
                !std::isfinite(direction.z) || glm::dot(direction, direction) == 0.0f) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidRequest);
                goto record_outcome;
            }
            direction = glm::normalize(direction);
            if (item_template->throw_policy.mode ==
                KernelItemThrowMode_ConsumeAndSpawn) {
                if (item->residency.kind != KernelItemResidency_Inventory) {
                    reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
                    goto record_outcome;
                }
                const std::uint32_t quantity = request.requested_quantity == 0
                    ? 1u
                    : request.requested_quantity;
                const auto graph_batch = prepare_item_graph_batch(
                    engine,
                    request,
                    *item,
                    *item_template,
                    KernelDomainAction_Throw,
                    quantity);
                if (!graph_batch.has_value()) {
                    reject(&outcome, KernelGameplayRequestRejection_GraphRejected);
                    goto record_outcome;
                }
                const auto consumed = engine.item_store_.consume_quantity(
                    item->item_instance_id,
                    quantity,
                    engine.tick_loop_.current_tick());
                if (!consumed.has_value()) {
                    reject(&outcome, KernelGameplayRequestRejection_InvalidQuantity);
                    goto record_outcome;
                }
                outcome.status = KernelGameplayRequestStatus_Committed;
                outcome.committed_quantity = consumed->committed_quantity;
                outcome.graph_outcome = execute_action_graph_command_batch(
                    engine,
                    *graph_batch,
                    engine.current_server_time_us())
                    ? KernelGameplayGraphOutcome_Succeeded
                    : KernelGameplayGraphOutcome_FailedAfterCommit;
                outcome.rejection_reason = KernelGameplayRequestRejection_None;
                goto record_outcome;
            }
            if (item_template->throw_policy.mode !=
                KernelItemThrowMode_IdentityPreserving) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
                goto record_outcome;
            }
            std::uint32_t prop_id = item->residency.prop_entity_id;
            const std::optional<glm::vec3> origin =
                throw_origin(engine, request.instigator_net_id);
            if (!origin.has_value()) {
                reject(&outcome, KernelGameplayRequestRejection_UnknownInstigator);
                goto record_outcome;
            }
            if (item->residency.kind == KernelItemResidency_Inventory) {
                const std::uint32_t quantity = request.requested_quantity == 0
                    ? 1u
                    : request.requested_quantity;
                if (quantity == 0u || quantity > item->quantity ||
                    (item_template->item_mode == KernelItemMode_Stateful &&
                     quantity != 1u)) {
                    reject(&outcome, KernelGameplayRequestRejection_InvalidQuantity);
                    goto record_outcome;
                }
                const KernelInventoryContainerId source_container_id =
                    item->residency.container_id;
                const KernelVec3 position{
                    origin->x,
                    origin->y,
                    origin->z};
                const auto spawned = spawn_prop(engine, *item_template, position);
                if (!spawned.has_value()) {
                    reject(&outcome, KernelGameplayRequestRejection_InvalidPlacement);
                    goto record_outcome;
                }
                prop_id = *spawned;
                KernelItemInstanceId thrown_id = item->item_instance_id;
                if (quantity < item->quantity) {
                    const auto split = engine.item_store_.split_to_world(
                        item->item_instance_id,
                        quantity,
                        prop_id,
                        KernelWorldItemMode_InFlight);
                    if (!split.has_value()) {
                        EntityLifecycleSystem{}.destroy_entity(
                            engine, prop_id, KernelDespawnReason_Destroyed);
                        reject(&outcome, KernelGameplayRequestRejection_InvalidQuantity);
                        goto record_outcome;
                    }
                    thrown_id = *split;
                } else if (quantity == item->quantity) {
                    if (!engine.item_store_.move_to_world(
                            item->item_instance_id,
                            prop_id,
                            KernelWorldItemMode_InFlight)) {
                        EntityLifecycleSystem{}.destroy_entity(
                            engine, prop_id, KernelDespawnReason_Destroyed);
                        reject(&outcome, KernelGameplayRequestRejection_InvalidQuantity);
                        goto record_outcome;
                    }
                } else {
                    reject(&outcome, KernelGameplayRequestRejection_InvalidQuantity);
                    goto record_outcome;
                }
                item = engine.item_store_.find_item(thrown_id);
                if (!decorate_item_prop(engine, prop_id, *item)) {
                    (void)engine.item_store_.move_to_inventory(
                        thrown_id, source_container_id);
                    EntityLifecycleSystem{}.destroy_entity(
                        engine, prop_id, KernelDespawnReason_Destroyed);
                    reject(
                        &outcome,
                        KernelGameplayRequestRejection_InvalidPlacement);
                    goto record_outcome;
                }
                outcome.item_instance_id = thrown_id;
                outcome.committed_quantity = quantity;
            } else {
                engine.item_store_.set_world_mode(
                    item->item_instance_id,
                    KernelWorldItemMode_InFlight);
                const std::optional<entt::entity> prop =
                    engine.world_.find_entity(prop_id);
                engine.world_.registry().remove<CarriedBy>(*prop);
                engine.world_.registry().emplace_or_replace<PropWorldMode>(
                    *prop,
                    PropWorldMode{PropMode::kInFlight});
            }
            const std::optional<entt::entity> prop =
                engine.world_.find_entity(prop_id);
            if (!prop.has_value() ||
                !begin_thrown_prop_motion(
                    engine,
                    *prop,
                    *origin,
                    direction,
                    item_template->throw_policy
                        .trajectory_projectile_template_id,
                    request.instigator_net_id)) {
                reject(&outcome, KernelGameplayRequestRejection_InvalidContext);
                goto record_outcome;
            }
            set_prop_collision_enabled(engine, prop_id, true);
            engine.queue_prop_state_change(prop_id);
            outcome.status = KernelGameplayRequestStatus_Committed;
            outcome.prop_entity_id = prop_id;
            outcome.rejection_reason = KernelGameplayRequestRejection_None;
            goto record_outcome;
        }
    }

record_outcome:
    // An item that takes the hands ends a weapon action under way: a throw
    // mid-charge or mid-beam goes, and the charge or beam stops. Picking up
    // and activating do not take the hands.
    if (outcome.status == KernelGameplayRequestStatus_Committed &&
        (request.domain_action == KernelDomainAction_Throw ||
         request.domain_action == KernelDomainAction_Consume ||
         request.domain_action == KernelDomainAction_Place ||
         request.domain_action == KernelDomainAction_Carry)) {
        if (const std::optional<entt::entity> hands =
                engine.world_.find_entity(request.instigator_net_id)) {
            engine.world_.registry().emplace_or_replace<PendingActionInterrupt>(
                *hands,
                PendingActionInterrupt{static_cast<std::uint16_t>(
                    KernelLocalActionResultReason_ItemAction)});
        }
    }
    // An AI agent using an item (AI plan P5) has nobody to read the outcome
    // and no client to replay it: game_server submits it, never polls, and
    // may do it every few seconds per agent. Both lists are only cleared on
    // reset, so recording these would grow them -- and the duplicate scan
    // above with them -- for as long as the server ran. Anything else an
    // agent asks, and every refusal, is still recorded.
    if (outcome.status == KernelGameplayRequestStatus_Committed &&
        request.domain_action == KernelDomainAction_Consume) {
        if (const std::optional<entt::entity> instigator =
                engine.world_.find_entity(request.instigator_net_id);
            instigator.has_value() &&
            engine.world_.registry().all_of<AgentRuntime>(*instigator)) {
            return true;
        }
    }
    engine.processed_gameplay_requests_.push_back(outcome);
    engine.queue_gameplay_request_outcome(outcome);
    return true;
}

std::vector<entt::entity> ItemGameplaySystem::carried_by(
    KernelEngine& engine, NetId carrier_net_id) const {
    std::vector<entt::entity> carried;
    auto view = engine.world_.registry().view<CarriedBy, PropWorldMode>();
    for (const entt::entity entity : view) {
        if (view.get<CarriedBy>(entity).carrier_entity_id == carrier_net_id &&
            view.get<PropWorldMode>(entity).mode == PropMode::kCarrying) {
            carried.push_back(entity);
        }
    }
    return carried;
}

void ItemGameplaySystem::drop_carried_props(
    KernelEngine& engine,
    NetId carrier_net_id,
    const glm::vec3& position) const {
    for (const entt::entity entity : carried_by(engine, carrier_net_id)) {
        set_down_carried_prop(engine, entity, position);
    }
}

void ItemGameplaySystem::drop_carried_props(
    KernelEngine& engine,
    NetId carrier_net_id) const {
    for (const entt::entity entity : carried_by(engine, carrier_net_id)) {
        if (!engine.world_.registry().all_of<Transform>(entity)) continue;
        // Where it is held: the carrier's position plus the carry offset,
        // as of the last carry update.
        const glm::vec3 held = engine.world_.registry().get<Transform>(entity).position;
        set_down_carried_prop(engine, entity, engine.grounded_drop_point(held));
    }
}

void ItemGameplaySystem::set_down_carried_prop(
    KernelEngine& engine,
    entt::entity entity,
    const glm::vec3& position) const {
    if (!engine.world_.registry().all_of<NetworkIdentity, Transform>(entity)) {
        return;
    }
    const NetId prop_net_id =
        engine.world_.registry().get<NetworkIdentity>(entity).net_id;
    engine.world_.registry().get<Transform>(entity).position = position;
    if (const ItemInstanceRef* item =
            engine.world_.registry().try_get<ItemInstanceRef>(entity)) {
        engine.item_store_.set_world_mode(
            item->item_instance_id, KernelWorldItemMode_Placed);
    }
    engine.world_.registry().emplace_or_replace<PropWorldMode>(
        entity, PropWorldMode{PropMode::kPlaced});
    engine.world_.registry().remove<CarriedBy>(entity);
    set_prop_collision_enabled(engine, prop_net_id, true);
    engine.queue_prop_state_change(prop_net_id);
}

void ItemGameplaySystem::update_carried_props(KernelEngine& engine) const {
    auto view = engine.world_.registry().view<
        Transform,
        CarriedBy,
        EntityTemplateRef,
        PropWorldMode>();
    for (const entt::entity entity : view) {
        const PropWorldMode& mode = view.get<PropWorldMode>(entity);
        if (mode.mode != PropMode::kCarrying) continue;
        const CarriedBy& carried = view.get<CarriedBy>(entity);
        const std::optional<entt::entity> carrier =
            engine.world_.find_entity(carried.carrier_entity_id);
        if (!carrier.has_value() ||
            !engine.world_.registry().all_of<Transform>(*carrier)) {
            continue;
        }
        const EntityTemplateRef& template_ref =
            view.get<EntityTemplateRef>(entity);
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(engine, template_ref.entity_template_id);
        const glm::vec3 offset = entity_template == nullptr
            ? glm::vec3{0.0f}
            : glm::vec3{
                  entity_template->prop.carry_offset_x,
                  entity_template->prop.carry_offset_y,
                  entity_template->prop.carry_offset_z};
        view.get<Transform>(entity).position =
            engine.world_.registry().get<Transform>(*carrier).position + offset;
    }
}

}  // namespace network_example
