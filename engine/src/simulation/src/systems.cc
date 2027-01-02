#include "simulation/src/systems.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <entt/entt.hpp>
#include <glm/gtc/quaternion.hpp>

#include "kernel/src/kernel.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/collision_filter.h"
#include "simulation/public/movement_solver.h"
#include "simulation/src/item_gameplay_system.h"

namespace network_example {

bool execute_status_lifecycle_trigger(
    KernelEngine& engine,
    NetId target,
    NetId source,
    PeerId source_peer,
    std::uint32_t status_instance_id,
    std::uint16_t stack_count,
    TriggerEventType event_type,
    const std::optional<CompiledActionGraphBinding>& binding,
    std::uint64_t server_time_us);

namespace {

constexpr PeerId kLocalListenPeerId = 1;

bool is_server_mode(KernelMode mode) {
    return mode == KernelMode_DedicatedServer || mode == KernelMode_ListenServer;
}

std::uint64_t collision_pair_key(NetId subject, NetId target) {
    return (static_cast<std::uint64_t>(subject) << 32u) |
        static_cast<std::uint64_t>(target);
}

std::uint64_t action_trigger_request_id(
    std::uint32_t server_tick,
    TriggerEventType event_type,
    NetId subject,
    NetId related_entity,
    std::uint32_t sequence,
    std::uint32_t discriminator = 0u) {
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&hash](std::uint32_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    mix(server_tick);
    mix(subject);
    mix(related_entity);
    mix(sequence);
    mix(discriminator);
    mix(static_cast<std::uint32_t>(event_type));
    return hash;
}

World::ActionGraphDedupKey action_graph_dedup_key(
    const ActionGraphCommandBatch& batch) {
    return World::ActionGraphDedupKey{
        batch.provenance.requester_peer != 0u
            ? batch.provenance.requester_peer
            : batch.provenance.owner_peer,
        batch.provenance.request_id,
        batch.event.type,
        batch.sequence,
    };
}

class ActionGraphDedupTransaction {
public:
    explicit ActionGraphDedupTransaction(World& world) : world_(world) {}

    ~ActionGraphDedupTransaction() {
        if (!active_) {
            return;
        }
        for (const World::ActionGraphDedupKey& key : reservations_) {
            world_.cancel_action_graph_batch(key);
        }
        world_.release_action_graph_batch_capacity(capacity_remaining_);
    }

    bool is_reserved(const World::ActionGraphDedupKey& key) const {
        return std::find(reservations_.begin(), reservations_.end(), key) !=
            reservations_.end();
    }

    bool reserve_all(
        const std::vector<const ActionGraphCommandBatch*>& batches) {
        std::vector<World::ActionGraphDedupKey> new_keys;
        new_keys.reserve(batches.size());
        for (const ActionGraphCommandBatch* batch : batches) {
            if (batch == nullptr) {
                return false;
            }
            const World::ActionGraphDedupKey key =
                action_graph_dedup_key(*batch);
            if (world_.action_graph_batch_processed(
                    key.requester_peer,
                    key.request_id,
                    key.event_type,
                    key.sequence) ||
                is_reserved(key) ||
                std::find(new_keys.begin(), new_keys.end(), key) !=
                    new_keys.end()) {
                continue;
            }
            new_keys.push_back(key);
        }
        if (!world_.reserve_action_graph_batch_capacity(new_keys.size())) {
            return false;
        }
        capacity_remaining_ += new_keys.size();
        for (const ActionGraphCommandBatch* batch : batches) {
            if (!reserve(action_graph_dedup_key(*batch))) {
                return false;
            }
        }
        return true;
    }

    bool reserve(const World::ActionGraphDedupKey& key) {
        const World::ActionGraphDedupReservationResult result =
            world_.reserve_action_graph_batch(key);
        if (result == World::ActionGraphDedupReservationResult::kRejected) {
            return false;
        }
        if (result == World::ActionGraphDedupReservationResult::kReserved) {
            reservations_.push_back(key);
            if (capacity_remaining_ > 0u) {
                --capacity_remaining_;
            }
        }
        return true;
    }

    bool commit(std::uint32_t committed_tick) {
        for (const World::ActionGraphDedupKey& key : reservations_) {
            if (!world_.commit_action_graph_batch(key, committed_tick)) {
                return false;
            }
        }
        world_.release_action_graph_batch_capacity(capacity_remaining_);
        active_ = false;
        return true;
    }

private:
    World& world_;
    std::vector<World::ActionGraphDedupKey> reservations_;
    std::size_t capacity_remaining_ = 0u;
    bool active_ = true;
};

glm::vec3 from_kernel_vec3(const KernelVec3& value) {
    return glm::vec3{value.x, value.y, value.z};
}

KernelVec3 to_kernel_vec3(const glm::vec3& value) {
    return KernelVec3{value.x, value.y, value.z};
}

bool same_vec3(const KernelVec3& lhs, const KernelVec3& rhs) {
    return lhs.x == rhs.x && lhs.y == rhs.y && lhs.z == rhs.z;
}

glm::quat from_kernel_quat(const KernelQuat& value) {
    return glm::quat{value.w, value.x, value.y, value.z};
}

glm::vec3 normalized_direction_or_zero(const glm::vec3& direction) {
    const float length_squared = glm::dot(direction, direction);
    if (!std::isfinite(length_squared) || length_squared <= 0.00000001f) {
        return glm::vec3{0.0f};
    }
    return direction / std::sqrt(length_squared);
}

KernelQuat yaw_rotation_from_direction(const glm::vec3& direction) {
    const glm::vec3 horizontal =
        normalized_direction_or_zero(glm::vec3{direction.x, 0.0f, direction.z});
    if (horizontal == glm::vec3{0.0f}) {
        return KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    }
    const float yaw = std::atan2(horizontal.x, horizontal.z);
    const glm::quat rotation =
        glm::angleAxis(yaw, glm::vec3{0.0f, 1.0f, 0.0f});
    return KernelQuat{
        rotation.x,
        rotation.y,
        rotation.z,
        rotation.w,
    };
}

const KernelActorTemplateDefinition* find_actor_template(
    const std::vector<KernelActorTemplateDefinition>& templates,
    std::uint32_t actor_template_id) {
    const auto found = std::find_if(
        templates.begin(),
        templates.end(),
        [actor_template_id](const KernelActorTemplateDefinition& actor_template) {
            return actor_template.actor_template_id == actor_template_id;
        });
    return found == templates.end() ? nullptr : &*found;
}

const KernelEntityTemplateDefinition* find_entity_template(
    const std::vector<KernelEntityTemplateDefinition>& templates,
    std::uint32_t entity_template_id) {
    const auto found = std::find_if(
        templates.begin(),
        templates.end(),
        [entity_template_id](const KernelEntityTemplateDefinition& entity_template) {
            return entity_template.entity_template_id == entity_template_id;
        });
    return found == templates.end() ? nullptr : &*found;
}

// Whether `entity_template_id` makes an actor on the player's side, by the
// camp its template's vision carries (copied from its actor template).
bool spawns_player_side_actor(
    const std::vector<KernelEntityTemplateDefinition>& entity_templates,
    std::uint32_t entity_template_id) {
    const KernelEntityTemplateDefinition* entity_template =
        find_entity_template(entity_templates, entity_template_id);
    return entity_template != nullptr &&
        entity_template->entity_type == KernelEntityType_Actor &&
        entity_template->vision.struct_size >= sizeof(KernelAgentVisionConfig) &&
        entity_template->vision.camp == KernelAgentCamp_PlayerSide;
}

std::optional<CompiledActionGraphBinding> compile_entity_trigger_binding(
    const KernelActionTriggerDefinition& trigger,
    TriggerEventType event_type) {
    return compile_action_trigger_definition(event_type, trigger);
}

void recompute_speed(World& world, entt::entity entity) {
    if (!world.registry().all_of<MovementState>(entity)) {
        return;
    }
    MovementState& movement = world.registry().get<MovementState>(entity);
    const StatusEffectState* status =
        world.registry().try_get<StatusEffectState>(entity);
    float multiplier = 1.0f;
    float additive = 0.0f;
    if (status != nullptr) {
        for (const SpeedModifier& modifier : status->speed_modifiers) {
            multiplier *= modifier.multiplier;
            additive += modifier.additive;
        }
    }
    movement.speed_multiplier = multiplier;
    movement.speed_additive = additive;
    movement.speed_meters_per_second =
        movement.base_speed_meters_per_second * multiplier + additive;
}

// A command that would strike an actor nothing may strike. A status's own
// lifecycle batches are exempt: those are the actor's own statuses running
// their course (a damage tick among them is discarded where all damage is).
bool strikes_untargetable(
    const World& world,
    const ActionGraphCommandBatch& batch,
    const ActionGraphCommand& command) {
    if (batch.provenance.status_instance_id != 0u) {
        return false;
    }
    NetId target = 0u;
    if (const auto* damage = std::get_if<ActionApplyDamageCommand>(&command)) {
        target = damage->target;
    } else if (const auto* health =
                   std::get_if<ActionApplyHealthChangeCommand>(&command)) {
        target = health->target;
    } else if (const auto* impulse =
                   std::get_if<ActionApplyImpulseCommand>(&command)) {
        target = impulse->target;
    } else if (const auto* pull = std::get_if<ActionApplyPullCommand>(&command)) {
        target = pull->target;
    } else if (const auto* status = std::get_if<ActionApplyStatusCommand>(&command)) {
        target = status->target;
    }
    if (target == 0u) {
        return false;
    }
    const std::optional<entt::entity> entity = world.find_entity(target);
    return entity.has_value() && status_untargetable(world, *entity);
}

// An apply_status whose authored strength does not strictly exceed the
// target's force_resistance: the status never lands, as an impulse that
// strong would not move it. Weighed on the authored number, so who is
// affected cannot depend on where anyone stands.
bool resisted_status(const World& world, const ActionGraphCommand& command) {
    const auto* status = std::get_if<ActionApplyStatusCommand>(&command);
    if (status == nullptr || status->strength <= 0.0f) {
        return false;
    }
    const std::optional<entt::entity> entity = world.find_entity(status->target);
    if (!entity.has_value()) {
        return false;
    }
    const ForceResistance* resistance =
        world.registry().try_get<ForceResistance>(*entity);
    return resistance != nullptr &&
        (!std::isfinite(resistance->value) || status->strength <= resistance->value);
}

bool immune_to_effect(const World& world, entt::entity entity, std::uint32_t effect) {
    const EffectImmunity* immunity = world.registry().try_get<EffectImmunity>(entity);
    return immunity != nullptr && (immunity->effects & effect) != 0u;
}

bool immune_status(const World& world, const ActionGraphCommand& command) {
    const auto* status = std::get_if<ActionApplyStatusCommand>(&command);
    if (status == nullptr) {
        return false;
    }
    const std::optional<entt::entity> entity = world.find_entity(status->target);
    return entity.has_value() &&
        immune_to_status(world, *entity, status->status_effect_id);
}

// The active instance a status-bound command belongs to, or null. On_apply
// always runs with its instance already active, so null is a broken batch.
ActiveStatusEffect* find_status_instance(
    World& world, entt::entity target, std::uint32_t instance_id) {
    StatusEffectState* state = world.registry().try_get<StatusEffectState>(target);
    if (state == nullptr) {
        return nullptr;
    }
    for (ActiveStatusEffect& candidate : state->active) {
        if (candidate.instance_id == instance_id) {
            return &candidate;
        }
    }
    return nullptr;
}

void advance_status_revision(StatusEffectState& state) {
    ++state.revision;
    if (state.revision == 0u) {
        ++state.revision;
    }
}

struct PreparedStatusLifecycle {
    std::optional<ActionGraphCommandBatch> batch;
};

bool prepare_status_lifecycle_trigger(
    KernelEngine& engine,
    NetId target,
    NetId source,
    PeerId source_peer,
    std::uint32_t status_instance_id,
    std::uint16_t stack_count,
    TriggerEventType event_type,
    const std::optional<CompiledActionGraphBinding>& binding,
    PreparedStatusLifecycle* out_prepared,
    const glm::vec3& direction = glm::vec3{0.0f}) {
    if (out_prepared == nullptr || target == 0u || source == 0u ||
        status_instance_id == 0u || stack_count == 0u || stack_count > 32u) {
        return false;
    }
    out_prepared->batch.reset();
    if (!binding.has_value()) {
        return true;
    }
    TriggerEvent event;
    event.type = event_type;
    event.subject = target;
    event.instigator = source;
    event.target = target;
    event.direction = direction;
    ActionExecutionProvenance provenance;
    provenance.request_id = action_trigger_request_id(
        engine.current_tick(),
        event_type,
        target,
        source,
        status_instance_id,
        stack_count);
    provenance.action_instance_id = status_instance_id;
    provenance.status_instance_id = status_instance_id;
    provenance.server_tick = engine.current_tick();
    provenance.instigator = source;
    provenance.owner_peer = source_peer;
    provenance.authority_source =
        ActionAuthoritySource::kAuthoritativeSimulation;
    ActionGraphCommandBatch batch{
        event, provenance, status_instance_id, {}};
    std::string error;
    if (!evaluate_action_graph(
            *binding,
            target,
            event,
            provenance,
            &batch.commands,
            &error)) {
        return false;
    }
    World& world = engine.simulation_world();
    batch.commands.erase(
        std::remove_if(
            batch.commands.begin(),
            batch.commands.end(),
            [&](const ActionGraphCommand& command) {
                NetId side_effect_target = 0u;
                if (const auto* damage =
                        std::get_if<ActionApplyDamageCommand>(&command)) {
                    side_effect_target = damage->target;
                } else if (const auto* health =
                               std::get_if<ActionApplyHealthChangeCommand>(&command)) {
                    side_effect_target = health->target;
                } else if (const auto* modifier =
                               std::get_if<ActionApplySpeedModifierCommand>(&command)) {
                    if (event_type != TriggerEventType::kStatusApplied ||
                        modifier->target != target) {
                        side_effect_target = 0u;
                    } else {
                        side_effect_target = modifier->target;
                    }
                } else if (const auto* block =
                               std::get_if<ActionApplyBlockActionsCommand>(&command)) {
                    side_effect_target =
                        event_type == TriggerEventType::kStatusApplied &&
                            block->target == target
                        ? block->target
                        : 0u;
                } else if (const auto* suspend =
                               std::get_if<ActionApplySuspendMovementCommand>(&command)) {
                    side_effect_target =
                        event_type == TriggerEventType::kStatusApplied &&
                            suspend->target == target
                        ? suspend->target
                        : 0u;
                } else if (const auto* hover =
                               std::get_if<ActionApplyHoverMovementCommand>(&command)) {
                    side_effect_target =
                        event_type == TriggerEventType::kStatusApplied &&
                            hover->target == target
                        ? hover->target
                        : 0u;
                } else if (const auto* slip =
                               std::get_if<ActionApplySlipCommand>(&command)) {
                    side_effect_target =
                        event_type == TriggerEventType::kStatusApplied &&
                            slip->target == target
                        ? slip->target
                        : 0u;
                } else if (const auto* untargetable =
                               std::get_if<ActionApplyUntargetableCommand>(&command)) {
                    side_effect_target =
                        event_type == TriggerEventType::kStatusApplied &&
                            untargetable->target == target
                        ? untargetable->target
                        : 0u;
                } else if (const auto* damage_taken =
                               std::get_if<ActionApplyDamageTakenCommand>(&command)) {
                    side_effect_target =
                        event_type == TriggerEventType::kStatusApplied &&
                            damage_taken->target == target
                        ? damage_taken->target
                        : 0u;
                } else {
                    side_effect_target = 0u;
                }
                if (side_effect_target == 0u) {
                    return false;
                }
                const std::optional<entt::entity> entity =
                    world.find_entity(side_effect_target);
                return !entity.has_value() ||
                    !world.registry().all_of<NetworkIdentity>(*entity);
            }),
        batch.commands.end());
    const bool scale_amount =
        event_type == TriggerEventType::kStatusTick ||
        event_type == TriggerEventType::kStatusExpired;
    for (ActionGraphCommand& command : batch.commands) {
        // Status damage never staggers unless its graph says so: a burn tick
        // derived from damage would refill the meter every tick and pin the
        // target in place for the whole status duration.
        if (auto* damage = std::get_if<ActionApplyDamageCommand>(&command);
            damage != nullptr && damage->stagger < 0.0f) {
            damage->stagger = 0.0f;
        }
        if (auto* damage = std::get_if<ActionApplyDamageCommand>(&command);
            damage != nullptr && scale_amount) {
            const std::uint32_t scaled =
                static_cast<std::uint32_t>(damage->amount) * stack_count;
            if (scaled > UINT16_MAX) {
                return false;
            }
            damage->amount = static_cast<std::uint16_t>(scaled);
        } else if (auto* health =
                       std::get_if<ActionApplyHealthChangeCommand>(&command);
                   health != nullptr && scale_amount) {
            const std::int64_t scaled =
                static_cast<std::int64_t>(health->amount) * stack_count;
            if (scaled < INT32_MIN || scaled > INT32_MAX) {
                return false;
            }
            health->amount = static_cast<std::int32_t>(scaled);
        } else if (auto* modifier =
                       std::get_if<ActionApplySpeedModifierCommand>(&command)) {
            const double scaled =
                modifier->operation == KernelStatModifierOperation_Additive
                    ? static_cast<double>(modifier->value) * stack_count
                    : std::pow(
                          static_cast<double>(modifier->value), stack_count);
            if (!std::isfinite(scaled) ||
                std::abs(scaled) > std::numeric_limits<float>::max()) {
                return false;
            }
            modifier->value = static_cast<float>(scaled);
        }
    }
    for (const ActionGraphCommand& command : batch.commands) {
        if (!std::holds_alternative<ActionApplyDamageCommand>(command) &&
            !std::holds_alternative<ActionApplyHealthChangeCommand>(command) &&
            !std::holds_alternative<ActionApplySpeedModifierCommand>(command) &&
            !std::holds_alternative<ActionApplyBlockActionsCommand>(command) &&
            !std::holds_alternative<ActionApplySuspendMovementCommand>(command) &&
            !std::holds_alternative<ActionApplyHoverMovementCommand>(command) &&
            !std::holds_alternative<ActionApplySlipCommand>(command) &&
            !std::holds_alternative<ActionApplyUntargetableCommand>(command) &&
            !std::holds_alternative<ActionApplyDamageTakenCommand>(command)) {
            return false;
        }
        if (const auto* slip = std::get_if<ActionApplySlipCommand>(&command);
            slip != nullptr &&
            (event_type != TriggerEventType::kStatusApplied ||
             slip->target != target)) {
            return false;
        }
        if (const auto* hover =
                std::get_if<ActionApplyHoverMovementCommand>(&command);
            hover != nullptr &&
            (event_type != TriggerEventType::kStatusApplied ||
             hover->target != target)) {
            return false;
        }
        if (const auto* untargetable =
                std::get_if<ActionApplyUntargetableCommand>(&command);
            untargetable != nullptr &&
            (event_type != TriggerEventType::kStatusApplied ||
             untargetable->target != target)) {
            return false;
        }
        if (const auto* damage_taken =
                std::get_if<ActionApplyDamageTakenCommand>(&command);
            damage_taken != nullptr &&
            (event_type != TriggerEventType::kStatusApplied ||
             damage_taken->target != target)) {
            return false;
        }
        if (const auto* suspend =
                std::get_if<ActionApplySuspendMovementCommand>(&command);
            suspend != nullptr &&
            (event_type != TriggerEventType::kStatusApplied ||
             suspend->target != target)) {
            return false;
        }
        // Held on the instance this on_apply belongs to, so only that event
        // and only its own subject: there is nothing else to hold it on.
        if (const auto* block =
                std::get_if<ActionApplyBlockActionsCommand>(&command);
            block != nullptr &&
            (event_type != TriggerEventType::kStatusApplied ||
             block->target != target)) {
            return false;
        }
        if (const auto* modifier =
                std::get_if<ActionApplySpeedModifierCommand>(&command);
            modifier != nullptr &&
            (event_type != TriggerEventType::kStatusApplied ||
             modifier->target != target)) {
            return false;
        }
    }
    out_prepared->batch = std::move(batch);
    return true;
}

bool execute_action_graph_commands(
    KernelEngine& engine,
    World& world,
    DamagePipeline* damage_pipeline,
    const std::vector<KernelEntityTemplateDefinition>& entity_templates,
    const ActionGraphCommandBatch& batch,
    std::uint64_t server_time_us,
    ActionGraphDedupTransaction* transaction = nullptr) {
    if (damage_pipeline == nullptr || batch.provenance.request_id == 0u) {
        return false;
    }
    if (world.action_graph_batch_processed(
            batch.provenance.requester_peer != 0u
                ? batch.provenance.requester_peer
                : batch.provenance.owner_peer,
            batch.provenance.request_id,
            batch.event.type,
            batch.sequence)) {
        return true;
    }
    // Out of reach is out of reach however the command got here: an event
    // queued before the target became untargetable, a graph that names it
    // outright. A status too weak for its target is dropped the same way, so
    // the rest of the batch -- the hit's damage -- still lands. Copied only
    // when something is actually dropped.
    const auto dropped = [&](const ActionGraphCommand& command) {
        return strikes_untargetable(world, batch, command) ||
            resisted_status(world, command) || immune_status(world, command);
    };
    std::vector<ActionGraphCommand> reachable;
    const bool drops_any =
        std::any_of(batch.commands.begin(), batch.commands.end(), dropped);
    if (drops_any) {
        for (const ActionGraphCommand& command : batch.commands) {
            if (!dropped(command)) {
                reachable.push_back(command);
            }
        }
    }
    const std::vector<ActionGraphCommand>& commands =
        drops_any ? reachable : batch.commands;
    std::vector<ActionGraphCommandBatch> lifecycle_batches;
    lifecycle_batches.reserve(commands.size());
    std::vector<std::uint32_t> planned_status_instance_ids(
        commands.size(), 0u);
    std::unordered_map<
        NetId,
        std::unordered_map<std::uint32_t, std::uint32_t>> projected_statuses;
    const auto projected_for = [&](NetId target)
        -> std::unordered_map<std::uint32_t, std::uint32_t>& {
        auto [found, inserted] = projected_statuses.try_emplace(target);
        if (inserted) {
            const std::optional<entt::entity> entity = world.find_entity(target);
            const StatusEffectState* state = entity.has_value()
                ? world.registry().try_get<StatusEffectState>(*entity)
                : nullptr;
            if (state != nullptr) {
                for (const ActiveStatusEffect& active : state->active) {
                    found->second[active.channel_id] = active.status_effect_id;
                }
            }
        }
        return found->second;
    };
    for (std::size_t index = 0; index < commands.size(); ++index) {
        const ActionGraphCommand& command = commands[index];
        if (const auto* apply_status =
                std::get_if<ActionApplyStatusCommand>(&command)) {
            const RuntimeStatusEffectTemplate* status_template =
                world.find_status_effect_template(apply_status->status_effect_id);
            if (status_template == nullptr) {
                return false;
            }
            auto& projected = projected_for(apply_status->target);
            projected[status_template->channel_id] =
                status_template->status_effect_id;
            if (projected.size() > kMaxActiveStatusEffects) {
                return false;
            }
        } else if (const auto* remove_status =
                       std::get_if<ActionRemoveStatusCommand>(&command)) {
            auto& projected = projected_for(remove_status->target);
            std::erase_if(
                projected,
                [&](const auto& entry) {
                    return entry.second == remove_status->status_effect_id;
                });
        }
    }
    for (std::size_t index = 0; index < commands.size(); ++index) {
        const ActionGraphCommand& command = commands[index];
        if (const auto* damage =
                std::get_if<ActionApplyDamageCommand>(&command)) {
            const std::optional<entt::entity> target =
                world.find_entity(damage->target);
            if (damage->source == 0u || !target.has_value() ||
                !world.registry().all_of<NetworkIdentity>(*target)) {
                return false;
            }
            continue;
        }
        if (const auto* health_change =
                std::get_if<ActionApplyHealthChangeCommand>(&command)) {
            const std::optional<entt::entity> target =
                world.find_entity(health_change->target);
            if (health_change->source == 0u || !target.has_value() ||
                !world.registry().all_of<NetworkIdentity>(*target)) {
                return false;
            }
            continue;
        }
        if (const auto* impulse =
                std::get_if<ActionApplyImpulseCommand>(&command)) {
            const std::optional<entt::entity> target =
                world.find_entity(impulse->target);
            if (impulse->source == 0u || !target.has_value() ||
                !impulse_strength_is_authorable(
                    impulse->strength_mode,
                    impulse->strength,
                    impulse->vertical_strength) ||
                !std::isfinite(impulse->direction.x) ||
                !std::isfinite(impulse->direction.y) ||
                !std::isfinite(impulse->direction.z) ||
                glm::dot(impulse->direction, impulse->direction) <= 0.0f) {
                return false;
            }
            // A target it cannot move is skipped when the batch is applied,
            // not refused here: the rest of the batch still runs.
            continue;
        }
        if (const auto* open_ui = std::get_if<ActionOpenUiCommand>(&command)) {
            if (open_ui->ui_id == 0u ||
                !world.find_entity(open_ui->target).has_value()) {
                return false;
            }
            continue;
        }
        if (const auto* strike = std::get_if<ActionLockStrikeCommand>(&command)) {
            if (!engine.lock_strike_is_runnable(*strike)) {
                return false;
            }
            continue;
        }
        if (const auto* teleport = std::get_if<ActionTeleportCommand>(&command)) {
            if (!world.find_entity(teleport->target).has_value() ||
                !teleport_is_authorable(teleport->distance)) {
                return false;
            }
            continue;
        }
        if (const auto* portal = std::get_if<ActionPortalCommand>(&command)) {
            const std::optional<entt::entity> source =
                world.find_entity(portal->source);
            if (!source.has_value() ||
                !world.registry().all_of<PortalLink>(*source) ||
                !world.find_entity(portal->target).has_value()) {
                return false;
            }
            continue;
        }
        if (const auto* refill =
                std::get_if<ActionRefillWeaponReserveCommand>(&command)) {
            if ((refill->count == 0u) == (refill->percent == 0u) ||
                refill->percent > 100u ||
                !world.find_entity(refill->target).has_value()) {
                return false;
            }
            continue;
        }
        if (const auto* pull = std::get_if<ActionApplyPullCommand>(&command)) {
            if (!world.find_entity(pull->target).has_value() ||
                !pull_is_authorable(
                    pull->mode, pull->distance, pull->airtime_ticks,
                    pull->max_speed, pull->strength) ||
                !std::isfinite(pull->point.x) ||
                !std::isfinite(pull->point.y) ||
                !std::isfinite(pull->point.z)) {
                return false;
            }
            continue;
        }
        if (const auto* projectile =
                std::get_if<ActionSpawnProjectileCommand>(&command)) {
            if (world.find_projectile_template(
                    projectile->projectile_template_id) == nullptr ||
                !std::isfinite(projectile->position.x) ||
                !std::isfinite(projectile->position.y) ||
                !std::isfinite(projectile->position.z) ||
                !std::isfinite(projectile->direction.x) ||
                !std::isfinite(projectile->direction.y) ||
                !std::isfinite(projectile->direction.z) ||
                glm::dot(projectile->direction, projectile->direction) == 0.0f) {
                return false;
            }
            continue;
        }
        if (const auto* apply_status =
                std::get_if<ActionApplyStatusCommand>(&command)) {
            const std::optional<entt::entity> target =
                world.find_entity(apply_status->target);
            const RuntimeStatusEffectTemplate* status_template =
                world.find_status_effect_template(apply_status->status_effect_id);
            if (apply_status->source == 0u || !target.has_value() ||
                status_template == nullptr) {
                return false;
            }
            const StatusEffectState* state =
                world.registry().try_get<StatusEffectState>(*target);
            const ActiveStatusEffect* same_status = nullptr;
            if (state != nullptr) {
                const auto found = std::find_if(
                    state->active.begin(),
                    state->active.end(),
                    [&](const ActiveStatusEffect& active) {
                        return active.channel_id == status_template->channel_id &&
                            active.status_effect_id ==
                                status_template->status_effect_id;
                    });
                same_status = found == state->active.end() ? nullptr : &*found;
            }
            PeerId source_peer = apply_status->provenance.owner_peer;
            const std::optional<entt::entity> source_entity =
                world.find_entity(apply_status->source);
            if (source_entity.has_value() &&
                world.registry().all_of<NetworkIdentity>(*source_entity)) {
                source_peer =
                    world.registry().get<NetworkIdentity>(*source_entity).owner_peer;
            }
            if (same_status != nullptr &&
                status_template->replacement_policy ==
                    KernelStatusEffectReplacementPolicy_Refresh) {
                continue;
            }
            if (same_status != nullptr &&
                status_template->replacement_policy ==
                    KernelStatusEffectReplacementPolicy_Stack) {
                if (same_status->stack_count >= status_template->max_stacks) {
                    continue;
                }
                PreparedStatusLifecycle prepared_stack;
                if (!prepare_status_lifecycle_trigger(
                        engine,
                        apply_status->target,
                        apply_status->source,
                        source_peer,
                        same_status->instance_id,
                        static_cast<std::uint16_t>(
                            same_status->stack_count + 1u),
                        TriggerEventType::kStatusApplied,
                        status_template->on_apply_binding,
                        &prepared_stack,
                        apply_status->direction)) {
                    return false;
                }
                if (prepared_stack.batch.has_value()) {
                    lifecycle_batches.push_back(std::move(*prepared_stack.batch));
                }
                continue;
            }
            if (state != nullptr) {
                for (const ActiveStatusEffect& active : state->active) {
                    if (active.channel_id != status_template->channel_id) {
                        continue;
                    }
                    const RuntimeStatusEffectTemplate* old_template =
                        world.find_status_effect_template(active.status_effect_id);
                    PreparedStatusLifecycle prepared;
                    if (old_template != nullptr &&
                        !prepare_status_lifecycle_trigger(
                            engine,
                            apply_status->target,
                            active.source,
                            active.source_peer,
                            active.instance_id,
                            active.stack_count,
                            TriggerEventType::kStatusExpired,
                            old_template->on_expire_binding,
                            &prepared)) {
                        return false;
                    }
                    if (prepared.batch.has_value()) {
                        lifecycle_batches.push_back(std::move(*prepared.batch));
                    }
                }
            }
            const std::uint32_t planned_instance_id =
                world.allocate_status_instance_id();
            planned_status_instance_ids[index] = planned_instance_id;
            PreparedStatusLifecycle prepared_apply;
            if (!prepare_status_lifecycle_trigger(
                    engine,
                    apply_status->target,
                    apply_status->source,
                    source_peer,
                    planned_instance_id,
                    1u,
                    TriggerEventType::kStatusApplied,
                    status_template->on_apply_binding,
                    &prepared_apply,
                    apply_status->direction)) {
                return false;
            }
            if (prepared_apply.batch.has_value()) {
                lifecycle_batches.push_back(std::move(*prepared_apply.batch));
            }
            continue;
        }
        if (const auto* remove_status =
                std::get_if<ActionRemoveStatusCommand>(&command)) {
            const std::optional<entt::entity> target =
                world.find_entity(remove_status->target);
            if (remove_status->source == 0u || !target.has_value() ||
                world.find_status_effect_template(remove_status->status_effect_id) == nullptr) {
                return false;
            }
            const StatusEffectState* state =
                world.registry().try_get<StatusEffectState>(*target);
            if (state != nullptr) {
                for (const ActiveStatusEffect& active : state->active) {
                    if (active.status_effect_id != remove_status->status_effect_id) {
                        continue;
                    }
                    const RuntimeStatusEffectTemplate* status_template =
                        world.find_status_effect_template(active.status_effect_id);
                    PreparedStatusLifecycle prepared;
                    if (status_template != nullptr &&
                        !prepare_status_lifecycle_trigger(
                            engine,
                            remove_status->target,
                            active.source,
                            active.source_peer,
                            active.instance_id,
                            active.stack_count,
                            TriggerEventType::kStatusExpired,
                            status_template->on_expire_binding,
                            &prepared)) {
                        return false;
                    }
                    if (prepared.batch.has_value()) {
                        lifecycle_batches.push_back(std::move(*prepared.batch));
                    }
                }
            }
            continue;
        }
        if (const auto* block =
                std::get_if<ActionApplyBlockActionsCommand>(&command)) {
            if (block->source == 0u || block->status_instance_id == 0u ||
                !world.find_entity(block->target).has_value()) {
                return false;
            }
            continue;
        }
        if (const auto* untargetable =
                std::get_if<ActionApplyUntargetableCommand>(&command)) {
            if (untargetable->source == 0u ||
                untargetable->status_instance_id == 0u ||
                !world.find_entity(untargetable->target).has_value()) {
                return false;
            }
            continue;
        }
        if (const auto* damage_taken =
                std::get_if<ActionApplyDamageTakenCommand>(&command)) {
            if (damage_taken->source == 0u ||
                damage_taken->status_instance_id == 0u ||
                !world.find_entity(damage_taken->target).has_value() ||
                !damage_taken_is_authorable(
                    damage_taken->multiplier, damage_taken->health_floor_percent)) {
                return false;
            }
            continue;
        }
        if (const auto* slip = std::get_if<ActionApplySlipCommand>(&command)) {
            if (slip->source == 0u || slip->status_instance_id == 0u ||
                !world.find_entity(slip->target).has_value() ||
                !slip_distance_is_authorable(slip->run_distance_meters) ||
                !slip_slide_is_authorable(slip->slide_distance_meters, slip->slide_ticks) ||
                !slip_ticks_are_authorable(slip->grace_ticks) ||
                !slip_ticks_are_authorable(slip->recover_ticks) ||
                !slip_ticks_are_authorable(slip->fall_ticks) ||
                !slip_ticks_are_authorable(slip->immune_ticks)) {
                return false;
            }
            continue;
        }
        if (const auto* hover =
                std::get_if<ActionApplyHoverMovementCommand>(&command)) {
            if (hover->source == 0u || hover->status_instance_id == 0u ||
                !world.find_entity(hover->target).has_value() ||
                !hover_height_is_authorable(hover->height_meters) ||
                !hover_speed_is_authorable(hover->vertical_speed)) {
                return false;
            }
            continue;
        }
        if (const auto* suspend =
                std::get_if<ActionApplySuspendMovementCommand>(&command)) {
            if (suspend->source == 0u || suspend->status_instance_id == 0u ||
                !world.find_entity(suspend->target).has_value() ||
                !suspend_speed_is_authorable(suspend->rise_speed) ||
                !std::isfinite(suspend->drift_velocity.x) ||
                !std::isfinite(suspend->drift_velocity.z)) {
                return false;
            }
            continue;
        }
        if (const auto* modifier =
                std::get_if<ActionApplySpeedModifierCommand>(&command)) {
            const std::optional<entt::entity> target =
                world.find_entity(modifier->target);
            if (modifier->source == 0u || !target.has_value() ||
                modifier->status_instance_id == 0u ||
                (modifier->operation != KernelStatModifierOperation_Additive &&
                 modifier->operation != KernelStatModifierOperation_Multiplier) ||
                !std::isfinite(modifier->value)) {
                return false;
            }
            continue;
        }
        const auto* spawn = std::get_if<ActionSpawnEntityCommand>(&command);
        const std::optional<entt::entity> owner = spawn == nullptr
            ? std::nullopt
            : world.find_entity(spawn->owner);
        const KernelEntityTemplateDefinition* entity_template = spawn == nullptr
            ? nullptr
            : find_entity_template(entity_templates, spawn->entity_template_id);
        if (spawn == nullptr ||
            entity_template == nullptr ||
            !owner.has_value() ||
            !world.registry().all_of<NetworkIdentity>(*owner) ||
            !std::isfinite(spawn->position.x) ||
            !std::isfinite(spawn->position.y) ||
            !std::isfinite(spawn->position.z)) {
            return false;
        }
        if (spawn->item_template_id != 0u) {
            const KernelItemTemplateDefinition* item_template =
                engine.item_store().find_template(spawn->item_template_id);
            if (item_template == nullptr || spawn->quantity == 0u ||
                item_template->entity_template_id != spawn->entity_template_id ||
                spawn->quantity > item_template->max_stack ||
                (item_template->item_mode == KernelItemMode_Stateful &&
                 spawn->quantity != 1u)) {
                return false;
            }
        } else if (spawn->quantity != 0u) {
            return false;
        }
    }
    std::optional<ActionGraphDedupTransaction> owned_transaction;
    ActionGraphDedupTransaction* active_transaction = transaction;
    if (active_transaction == nullptr) {
        owned_transaction.emplace(world);
        active_transaction = &*owned_transaction;
    }
    std::vector<const ActionGraphCommandBatch*> batches_to_reserve;
    batches_to_reserve.reserve(1u + lifecycle_batches.size());
    batches_to_reserve.push_back(&batch);
    for (const ActionGraphCommandBatch& lifecycle_batch : lifecycle_batches) {
        batches_to_reserve.push_back(&lifecycle_batch);
    }
    if (!active_transaction->reserve_all(batches_to_reserve)) {
        return false;
    }
    // The ground a line of spawns has reached (settle_line_spawn).
    float line_ground_y = 0.0f;
    for (std::size_t index = 0; index < commands.size(); ++index) {
        const ActionGraphCommand& command = commands[index];
        if (const auto* damage =
                std::get_if<ActionApplyDamageCommand>(&command)) {
            const std::optional<entt::entity> target =
                world.find_entity(damage->target);
            if (!target.has_value() ||
                !world.registry().all_of<Health>(*target)) {
                continue;
            }
            DamageRequest request = damage_request_at(
                damage->provenance.server_tick,
                static_cast<std::uint32_t>(index),
                damage->source,
                damage->target,
                damage->provenance.owner_peer,
                0u,
                damage->amount,
                server_time_us,
                batch.event.position);
            request.stagger = damage->stagger;
            if (!damage_pipeline->submit_damage_request(request)) {
                return false;
            }
            continue;
        }
        if (const auto* health_change =
                std::get_if<ActionApplyHealthChangeCommand>(&command)) {
            const std::optional<entt::entity> target_entity =
                world.find_entity(health_change->target);
            if (!target_entity.has_value() ||
                !world.registry().all_of<Health>(*target_entity)) {
                continue;
            }
            if (health_change->amount < 0) {
                const std::uint16_t damage_amount =
                    static_cast<std::uint16_t>(-health_change->amount);
                if (!damage_pipeline->submit_damage_request(damage_request_at(
                        health_change->provenance.server_tick,
                        static_cast<std::uint32_t>(index),
                        health_change->source,
                        health_change->target,
                        health_change->provenance.owner_peer,
                        0u,
                        damage_amount,
                        server_time_us,
                        batch.event.position))) {
                    return false;
                }
                continue;
            }
            const entt::entity target = *world.find_entity(health_change->target);
            Health& health = world.registry().get<Health>(target);
            if (health.hp == 0u || health.hp >= health.max_hp) {
                continue;
            }
            const std::uint32_t increased = std::min<std::uint32_t>(
                static_cast<std::uint32_t>(health.max_hp - health.hp),
                static_cast<std::uint32_t>(health_change->amount));
            health.hp = static_cast<std::uint16_t>(health.hp + increased);
            engine.queue_health_changed_event(
                health_change->target,
                health_change->provenance.owner_peer,
                static_cast<std::int32_t>(increased),
                server_time_us);
            continue;
        }
        if (const auto* projectile =
                std::get_if<ActionSpawnProjectileCommand>(&command)) {
            glm::vec3 spawn_position = projectile->position;
            if (projectile->line_index != 0u &&
                !settle_line_spawn(
                    world.collision_world(),
                    projectile->line_index,
                    projectile->line_origin,
                    &line_ground_y,
                    &spawn_position)) {
                continue;
            }
            if (!spawn_action_graph_projectile(
                    world,
                    projectile->projectile_template_id,
                    projectile->provenance.owner_peer,
                    projectile->provenance.instigator,
                    projectile->provenance.action_instance_id,
                    spawn_position,
                    projectile->direction,
                    projectile->provenance.server_tick,
                    engine.fixed_delta_seconds(),
                    projectile->lifetime_ticks,
                    projectile->extra_lifetime_ticks,
                    projectile->provenance.launch_salt)) {
                return false;
            }
            continue;
        }
        if (const auto* apply_status =
                std::get_if<ActionApplyStatusCommand>(&command)) {
            const entt::entity target = *world.find_entity(apply_status->target);
            StatusEffectState& status_state =
                world.registry().get_or_emplace<StatusEffectState>(target);
            const RuntimeStatusEffectTemplate* status_template =
                world.find_status_effect_template(apply_status->status_effect_id);
            if (status_template == nullptr) {
                return false;
            }
            const std::uint32_t duration_ticks = apply_status->duration_ticks != 0u
                ? apply_status->duration_ticks
                : status_template->duration_ticks;
            PeerId source_peer = apply_status->provenance.owner_peer;
            const std::optional<entt::entity> source_entity =
                world.find_entity(apply_status->source);
            if (source_entity.has_value() &&
                world.registry().all_of<NetworkIdentity>(*source_entity)) {
                source_peer =
                    world.registry().get<NetworkIdentity>(*source_entity).owner_peer;
            }
            auto same_status = std::find_if(
                status_state.active.begin(),
                status_state.active.end(),
                [&](const ActiveStatusEffect& active) {
                    return active.channel_id == status_template->channel_id &&
                        active.status_effect_id ==
                            status_template->status_effect_id;
                });
            if (same_status != status_state.active.end() &&
                status_template->replacement_policy ==
                    KernelStatusEffectReplacementPolicy_Refresh) {
                same_status->source = apply_status->source;
                same_status->source_peer = source_peer;
                same_status->expire_tick =
                    engine.current_tick() + duration_ticks;
                advance_status_revision(status_state);
                engine.queue_status_effect_presentation(
                    apply_status->target,
                    same_status->status_effect_id,
                    same_status->instance_id,
                    KernelRemoteActionPresentationEventType_StatusUpdated,
                    same_status->stack_count);
                engine.publish_status_effect_state(apply_status->target);
                continue;
            }
            if (same_status != status_state.active.end() &&
                status_template->replacement_policy ==
                    KernelStatusEffectReplacementPolicy_Stack) {
                if (same_status->stack_count >= status_template->max_stacks) {
                    if (!status_template->refresh_on_stack) {
                        continue;
                    }
                    same_status->source = apply_status->source;
                    same_status->source_peer = source_peer;
                    same_status->expire_tick =
                        engine.current_tick() + duration_ticks;
                    advance_status_revision(status_state);
                    engine.queue_status_effect_presentation(
                        apply_status->target,
                        same_status->status_effect_id,
                        same_status->instance_id,
                        KernelRemoteActionPresentationEventType_StatusUpdated,
                        same_status->stack_count);
                    engine.publish_status_effect_state(apply_status->target);
                    continue;
                }
                const std::uint16_t next_stack_count =
                    static_cast<std::uint16_t>(same_status->stack_count + 1u);
                PreparedStatusLifecycle prepared_stack;
                if (!prepare_status_lifecycle_trigger(
                        engine,
                        apply_status->target,
                        apply_status->source,
                        source_peer,
                        same_status->instance_id,
                        next_stack_count,
                        TriggerEventType::kStatusApplied,
                        status_template->on_apply_binding,
                        &prepared_stack,
                        apply_status->direction)) {
                    return false;
                }
                same_status->source = apply_status->source;
                same_status->source_peer = source_peer;
                same_status->stack_count = next_stack_count;
                same_status->applied_direction = apply_status->direction;
                if (status_template->refresh_on_stack) {
                    same_status->expire_tick =
                        engine.current_tick() + duration_ticks;
                }
                if (prepared_stack.batch.has_value() &&
                    !execute_action_graph_commands(
                        engine,
                        world,
                        damage_pipeline,
                        entity_templates,
                        *prepared_stack.batch,
                        server_time_us,
                        active_transaction)) {
                    return false;
                }
                advance_status_revision(status_state);
                engine.queue_status_effect_presentation(
                    apply_status->target,
                    same_status->status_effect_id,
                    same_status->instance_id,
                    KernelRemoteActionPresentationEventType_StatusUpdated,
                    same_status->stack_count);
                engine.publish_status_effect_state(apply_status->target);
                continue;
            }
            std::vector<ActiveStatusEffect> replaced;
            for (const ActiveStatusEffect& old_status : status_state.active) {
                if (old_status.channel_id == status_template->channel_id) {
                    replaced.push_back(old_status);
                }
            }
            if (status_state.active.size() - replaced.size() + 1u >
                kMaxActiveStatusEffects) {
                return false;
            }
            std::vector<PreparedStatusLifecycle> prepared_expire(replaced.size());
            for (std::size_t replaced_index = 0u;
                 replaced_index < replaced.size();
                 ++replaced_index) {
                const ActiveStatusEffect& old_status = replaced[replaced_index];
                const RuntimeStatusEffectTemplate* old_template =
                    world.find_status_effect_template(old_status.status_effect_id);
                if (old_template != nullptr &&
                    !prepare_status_lifecycle_trigger(
                        engine,
                        apply_status->target,
                        old_status.source,
                        old_status.source_peer,
                        old_status.instance_id,
                        old_status.stack_count,
                        TriggerEventType::kStatusExpired,
                        old_template->on_expire_binding,
                        &prepared_expire[replaced_index])) {
                    return false;
                }
            }
            const std::uint32_t applied_tick = engine.current_tick();
            const std::uint32_t instance_id = planned_status_instance_ids[index];
            ActiveStatusEffect active{
                instance_id,
                status_template->status_effect_id,
                status_template->channel_id,
                apply_status->source,
                source_peer,
                applied_tick,
                applied_tick + duration_ticks,
                status_template->interval_ticks == 0u
                    ? 0u
                    : applied_tick + status_template->interval_ticks,
                1u,
            };
            active.applied_direction = apply_status->direction;
            PreparedStatusLifecycle prepared_apply;
            if (!prepare_status_lifecycle_trigger(
                    engine,
                    apply_status->target,
                    apply_status->source,
                    source_peer,
                    instance_id,
                    1u,
                    TriggerEventType::kStatusApplied,
                    status_template->on_apply_binding,
                    &prepared_apply,
                    apply_status->direction)) {
                return false;
            }
            for (PreparedStatusLifecycle& prepared : prepared_expire) {
                if (prepared.batch.has_value() &&
                    !execute_action_graph_commands(
                        engine,
                        world,
                        damage_pipeline,
                        entity_templates,
                        *prepared.batch,
                        server_time_us,
                        active_transaction)) {
                    return false;
                }
            }
            for (const ActiveStatusEffect& old_status : replaced) {
                status_state.speed_modifiers.erase(
                    std::remove_if(
                        status_state.speed_modifiers.begin(),
                        status_state.speed_modifiers.end(),
                        [&](const SpeedModifier& modifier) {
                            return modifier.status_instance_id ==
                                old_status.instance_id;
                        }),
                    status_state.speed_modifiers.end());
            }
            status_state.active.erase(
                std::remove_if(
                    status_state.active.begin(),
                    status_state.active.end(),
                    [&](const ActiveStatusEffect& old_status) {
                        return old_status.channel_id == status_template->channel_id;
                    }),
                status_state.active.end());
            recompute_speed(world, target);
            status_state.active.push_back(active);
            std::sort(
                status_state.active.begin(), status_state.active.end(),
                [](const ActiveStatusEffect& lhs, const ActiveStatusEffect& rhs) {
                    return lhs.instance_id < rhs.instance_id;
                });
            if (prepared_apply.batch.has_value() &&
                !execute_action_graph_commands(
                    engine,
                    world,
                    damage_pipeline,
                    entity_templates,
                    *prepared_apply.batch,
                    server_time_us,
                    active_transaction)) {
                return false;
            }
            advance_status_revision(status_state);
            for (const ActiveStatusEffect& old_status : replaced) {
                engine.queue_status_effect_presentation(
                    apply_status->target,
                    old_status.status_effect_id,
                    old_status.instance_id,
                    KernelRemoteActionPresentationEventType_StatusRemoved,
                    old_status.stack_count);
            }
            engine.queue_status_effect_presentation(
                apply_status->target,
                active.status_effect_id,
                active.instance_id,
                KernelRemoteActionPresentationEventType_StatusApplied,
                active.stack_count);
            engine.publish_status_effect_state(apply_status->target);
            continue;
        }
        if (const auto* remove_status =
                std::get_if<ActionRemoveStatusCommand>(&command)) {
            const entt::entity target = *world.find_entity(remove_status->target);
            StatusEffectState* status_state =
                world.registry().try_get<StatusEffectState>(target);
            if (status_state == nullptr) {
                continue;
            }
            std::vector<ActiveStatusEffect> removed;
            for (const ActiveStatusEffect& active : status_state->active) {
                if (active.status_effect_id == remove_status->status_effect_id) {
                    removed.push_back(active);
                }
            }
            std::vector<PreparedStatusLifecycle> prepared_expire(removed.size());
            for (std::size_t removed_index = 0u;
                 removed_index < removed.size();
                 ++removed_index) {
                const ActiveStatusEffect& active = removed[removed_index];
                const RuntimeStatusEffectTemplate* status_template =
                    world.find_status_effect_template(active.status_effect_id);
                if (status_template != nullptr &&
                    !prepare_status_lifecycle_trigger(
                        engine,
                        remove_status->target,
                        active.source,
                        active.source_peer,
                        active.instance_id,
                        active.stack_count,
                        TriggerEventType::kStatusExpired,
                        status_template->on_expire_binding,
                        &prepared_expire[removed_index])) {
                    return false;
                }
            }
            if (removed.empty()) {
                continue;
            }
            for (const ActiveStatusEffect& active : removed) {
                status_state->speed_modifiers.erase(
                    std::remove_if(
                        status_state->speed_modifiers.begin(),
                        status_state->speed_modifiers.end(),
                        [&](const SpeedModifier& modifier) {
                            return modifier.status_instance_id == active.instance_id;
                        }),
                    status_state->speed_modifiers.end());
            }
            status_state->active.erase(
                std::remove_if(
                    status_state->active.begin(),
                    status_state->active.end(),
                    [&](const ActiveStatusEffect& active) {
                        return active.status_effect_id ==
                            remove_status->status_effect_id;
                    }),
                status_state->active.end());
            recompute_speed(world, target);
            for (PreparedStatusLifecycle& prepared : prepared_expire) {
                if (prepared.batch.has_value() &&
                    !execute_action_graph_commands(
                        engine,
                        world,
                        damage_pipeline,
                        entity_templates,
                        *prepared.batch,
                        server_time_us,
                        active_transaction)) {
                    return false;
                }
            }
            advance_status_revision(*status_state);
            for (const ActiveStatusEffect& active : removed) {
                engine.queue_status_effect_presentation(
                    remove_status->target,
                    active.status_effect_id,
                    active.instance_id,
                    KernelRemoteActionPresentationEventType_StatusRemoved,
                    active.stack_count);
            }
            engine.publish_status_effect_state(remove_status->target);
            continue;
        }
        if (const auto* modifier =
                std::get_if<ActionApplySpeedModifierCommand>(&command)) {
            const entt::entity target = *world.find_entity(modifier->target);
            if (!world.registry().all_of<EntityKind, MovementState>(target) ||
                world.registry().get<EntityKind>(target).type != EntityType::kActor) {
                continue;
            }
            StatusEffectState& status_state =
                world.registry().get_or_emplace<StatusEffectState>(target);
            if (std::none_of(
                    status_state.active.begin(),
                    status_state.active.end(),
                    [&](const ActiveStatusEffect& active) {
                        return active.instance_id == modifier->status_instance_id;
                    })) {
                return false;
            }
            auto found = std::find_if(
                status_state.speed_modifiers.begin(),
                status_state.speed_modifiers.end(),
                [&](const SpeedModifier& existing) {
                    return existing.status_instance_id == modifier->status_instance_id;
                });
            if (found == status_state.speed_modifiers.end()) {
                status_state.speed_modifiers.push_back(SpeedModifier{
                    modifier->status_instance_id,
                    modifier->operation == KernelStatModifierOperation_Additive
                        ? modifier->value : 0.0f,
                    modifier->operation == KernelStatModifierOperation_Multiplier
                        ? modifier->value : 1.0f,
                });
            } else if (modifier->operation == KernelStatModifierOperation_Additive) {
                found->additive = modifier->value;
                found->multiplier = 1.0f;
            } else {
                found->additive = 0.0f;
                found->multiplier = modifier->value;
            }
            recompute_speed(world, target);
            continue;
        }
        if (const auto* suspend =
                std::get_if<ActionApplySuspendMovementCommand>(&command)) {
            const entt::entity target = *world.find_entity(suspend->target);
            // Never an occupant, for the reason apply_pull gives.
            if (world.registry().get<EntityKind>(target).type != EntityType::kActor ||
                !world.registry().all_of<MovementState>(target) ||
                world.registry().all_of<Sheltered>(target)) {
                continue;
            }
            ActiveStatusEffect* active =
                find_status_instance(world, target, suspend->status_instance_id);
            if (active == nullptr) {
                return false;
            }
            active->suspends_movement = true;
            active->suspend_rise_speed = suspend->rise_speed;
            active->suspend_drift_velocity = suspend->drift_velocity;
            // The suspension replaces whatever was moving the actor: a
            // knockback in flight is over, and the ground lets go of it.
            world.registry().remove<ImpulseLockout, LeapLockout, ChargeLockout>(target);
            world.registry().emplace_or_replace<HeldInSuspension>(target);
            world.registry().get_or_emplace<ReplicationState>(target).visual_flags |=
                kVisualFlagSuspended;
            // The rise is the authority's alone, as a knockback's flight is:
            // the anchor lets a client draw it instead of waiting on snapshots.
            engine.queue_actor_impulse(
                suspend->target,
                world.registry().get<Transform>(target).position.y);
            MovementState& movement = world.registry().get<MovementState>(target);
            movement.ground_state = MovementState::GroundState::kAirborne;
            movement.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
            movement.supporting_entity_net_id = 0u;
            movement.supporting_collider_id = 0u;
            movement.has_controller_height = false;
            continue;
        }
        if (const auto* hover =
                std::get_if<ActionApplyHoverMovementCommand>(&command)) {
            const entt::entity target = *world.find_entity(hover->target);
            if (world.registry().get<EntityKind>(target).type != EntityType::kActor ||
                !world.registry().all_of<MovementState>(target)) {
                continue;
            }
            ActiveStatusEffect* active =
                find_status_instance(world, target, hover->status_instance_id);
            if (active == nullptr) {
                return false;
            }
            // Only recorded here. Unlike a suspension it takes nothing away
            // on the spot -- a knockback in flight keeps flying, a sheltered
            // occupant stays put -- because the movement step decides each
            // tick whether the hover is the thing moving it
            // (docs/PLAYER_HOVER_PLAN.md §2.1).
            active->hovers = true;
            active->hover_height_meters = hover->height_meters;
            active->hover_vertical_speed = hover->vertical_speed;
            continue;
        }
        if (const auto* slip = std::get_if<ActionApplySlipCommand>(&command)) {
            const entt::entity target = *world.find_entity(slip->target);
            if (world.registry().get<EntityKind>(target).type != EntityType::kActor ||
                !world.registry().all_of<MovementState>(target)) {
                continue;
            }
            ActiveStatusEffect* active =
                find_status_instance(world, target, slip->status_instance_id);
            if (active == nullptr) {
                return false;
            }
            // Only recorded here, as a hover is: the movement step fills the
            // meter and decides each tick whether it slips.
            active->slips = true;
            active->slip_run_distance_meters = slip->run_distance_meters;
            active->slip_slide_distance_meters = slip->slide_distance_meters;
            active->slip_grace_ticks = slip->grace_ticks;
            active->slip_recover_ticks = slip->recover_ticks;
            active->slip_fall_ticks = slip->fall_ticks;
            active->slip_slide_ticks = slip->slide_ticks;
            active->slip_immune_ticks = slip->immune_ticks;
            world.registry().get_or_emplace<SlipState>(target);
            continue;
        }
        if (const auto* block =
                std::get_if<ActionApplyBlockActionsCommand>(&command)) {
            const entt::entity target = *world.find_entity(block->target);
            if (world.registry().get<EntityKind>(target).type != EntityType::kActor) {
                continue;
            }
            ActiveStatusEffect* active =
                find_status_instance(world, target, block->status_instance_id);
            if (active == nullptr) {
                return false;
            }
            if (block->movement) {
                active->blocks_movement = true;
            } else {
                active->blocks_actions = true;
            }
            continue;
        }
        if (const auto* untargetable =
                std::get_if<ActionApplyUntargetableCommand>(&command)) {
            const entt::entity target = *world.find_entity(untargetable->target);
            if (world.registry().get<EntityKind>(target).type != EntityType::kActor) {
                continue;
            }
            ActiveStatusEffect* active = find_status_instance(
                world, target, untargetable->status_instance_id);
            if (active == nullptr) {
                return false;
            }
            active->untargetable = true;
            continue;
        }
        if (const auto* damage_taken =
                std::get_if<ActionApplyDamageTakenCommand>(&command)) {
            const entt::entity target = *world.find_entity(damage_taken->target);
            // Props too: one with health settles its damage as an actor does.
            if (!world.registry().all_of<Health>(target)) {
                continue;
            }
            ActiveStatusEffect* active = find_status_instance(
                world, target, damage_taken->status_instance_id);
            if (active == nullptr) {
                return false;
            }
            // Only recorded here: damage settlement reads it off every
            // standing instance (damage_taken_modifier).
            active->modifies_damage_taken = true;
            active->damage_taken_multiplier = damage_taken->multiplier;
            active->health_floor_percent = damage_taken->health_floor_percent;
            continue;
        }
        if (const auto* refill =
                std::get_if<ActionRefillWeaponReserveCommand>(&command)) {
            // From what the target holds now, not when the item was used: a
            // weapon swapped or a reserve filled in between refills nothing
            // past the template's own count.
            const entt::entity target = *world.find_entity(refill->target);
            WeaponState* weapon = world.registry().try_get<WeaponState>(target);
            const WeaponTuning* tuning =
                world.registry().try_get<WeaponTuning>(target);
            if (weapon == nullptr || tuning == nullptr) {
                continue;
            }
            const std::uint16_t amount = weapon_reserve_refill_amount(
                *weapon, *tuning, refill->count, refill->percent);
            weapon->reserve_magazines[weapon->active_weapon_slot] =
                static_cast<std::uint16_t>(
                    weapon->reserve_magazines[weapon->active_weapon_slot] +
                    amount);
            continue;
        }
        if (const auto* teleport = std::get_if<ActionTeleportCommand>(&command)) {
            EntityStateSystem{}.teleport(
                engine, teleport->target, teleport->direction, teleport->distance);
            continue;
        }
        if (const auto* portal = std::get_if<ActionPortalCommand>(&command)) {
            EntityStateSystem{}.send_through_portal(
                engine, portal->source, portal->target);
            continue;
        }
        if (const auto* strike = std::get_if<ActionLockStrikeCommand>(&command)) {
            engine.execute_lock_strike(world, damage_pipeline, *strike, server_time_us);
            continue;
        }
        if (const auto* open_ui = std::get_if<ActionOpenUiCommand>(&command)) {
            // The kernel only says it was asked. Which interface that is, and
            // whether the actor goes inside, is game_server's to act on.
            const entt::entity target = *world.find_entity(open_ui->target);
            const NetworkIdentity* identity =
                world.registry().try_get<NetworkIdentity>(target);
            engine.queue_ui_opened(
                open_ui->source,
                identity == nullptr ? 0u : identity->owner_peer,
                open_ui->ui_id,
                open_ui->target);
            continue;
        }
        if (const auto* pull = std::get_if<ActionApplyPullCommand>(&command)) {
            const entt::entity target = *world.find_entity(pull->target);
            // Actors only: a prop in flight moves in a straight line without
            // gravity, so there is no airtime that lands it anywhere. Never an
            // occupant: a building's terrain-only mask would let the flight
            // carry it out through the walls with the shelter still on it.
            if (world.registry().get<EntityKind>(target).type !=
                    EntityType::kActor ||
                world.registry().any_of<Sheltered, Riding>(target) ||
                immune_to_effect(world, target, KERNEL_IMMUNE_EFFECT_PULL)) {
                continue;
            }
            const glm::vec3 position =
                world.registry().get<Transform>(target).position;
            const MovementState* movement_state =
                world.registry().try_get<MovementState>(target);
            const glm::vec3 launch = pull_launch_velocity(
                position,
                pull_destination(
                    pull->mode, position, pull->point, pull->distance),
                pull->airtime_ticks,
                engine.fixed_delta_seconds(),
                movement_state != nullptr ? movement_state->gravity.y : -9.81f,
                pull->max_speed);
            // Weighed on the authored strength, not the launch: the launch is
            // worked out per target, so weighing it would let where a target
            // stands decide whether it is moved at all. Strictly greater, as
            // apply_impulse is.
            const float resistance = world.registry().all_of<ForceResistance>(target)
                ? world.registry().get<ForceResistance>(target).value
                : 0.0f;
            if (!std::isfinite(resistance) || pull->strength <= resistance) {
                continue;
            }
            // Replaced, not added to: what the target was already doing --
            // running at the thrower, falling, an earlier knockback, a leap --
            // is not allowed to carry it past where it is being put.
            world.registry().get_or_emplace<Velocity>(target).linear = launch;
            world.registry().remove<LeapLockout, ChargeLockout>(target);
            // The flight is ticks current+1 .. current+airtime, and a lockout
            // owns ticks before until_tick, so +1 covers the landing tick
            // itself. One more for margin: landing releases it anyway.
            world.registry().emplace_or_replace<ImpulseLockout>(
                target,
                ImpulseLockout{
                    engine.current_tick() + pull->airtime_ticks + 2u,
                    engine.current_tick()});
            engine.queue_actor_impulse(pull->target, position.y);
            MovementState& movement =
                world.registry().get_or_emplace<MovementState>(target);
            movement.ground_state = MovementState::GroundState::kAirborne;
            movement.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
            movement.supporting_entity_net_id = 0u;
            movement.supporting_collider_id = 0u;
            movement.has_controller_height = false;
            continue;
        }
        if (const auto* impulse =
                std::get_if<ActionApplyImpulseCommand>(&command)) {
            const entt::entity target = *world.find_entity(impulse->target);
            // Not an occupant, for the reason apply_pull gives above, nor a
            // rider, which only its mount moves.
            if (world.registry().any_of<Sheltered, Riding>(target) ||
                immune_to_effect(world, target, KERNEL_IMMUNE_EFFECT_IMPULSE)) {
                continue;
            }
            // What an impulse can move at all: any actor, and a prop only
            // while it stands in the world -- not one being carried, and
            // nothing else (a projectile, a marker). No graph narrows this;
            // who is tested is the owner's collision_mask, and who among
            // these is moved is the strength against force_resistance below.
            const EntityKind& kind = world.registry().get<EntityKind>(target);
            const bool movable = kind.type == EntityType::kActor ||
                (kind.type == EntityType::kProp &&
                 world.registry().all_of<PropWorldMode>(target) &&
                 world.registry().get<PropWorldMode>(target).mode !=
                     PropMode::kCarrying);
            if (!movable) {
                continue;
            }
            const glm::vec3 direction =
                glm::normalize(impulse->direction);
            const float resistance = world.registry().all_of<ForceResistance>(target)
                ? world.registry().get<ForceResistance>(target).value
                : 0.0f;
            const float effective_strength = impulse_effective_strength(
                impulse->strength_mode,
                impulse->strength,
                impulse->vertical_strength);
            if (!std::isfinite(resistance) || effective_strength <= resistance) {
                continue;
            }
            // A leap is over the moment anything else moves it: the velocity
            // below no longer lands where the leap was solved to, and the
            // knockback, not the leap, is what owns the flight now.
            world.registry().remove<LeapLockout, ChargeLockout>(target);
            Velocity& velocity = world.registry().get_or_emplace<Velocity>(target);
            velocity.linear = velocity_after_impulse(
                impulse->flags,
                velocity.linear,
                impulse_velocity_delta(
                    impulse->strength_mode,
                    direction,
                    impulse->strength,
                    impulse->vertical_strength));
            if (impulse->lockout_ticks > 0u) {
                // Re-arming from zero rather than extending: a second impulse
                // during a lockout should grant its own full duration, not the
                // remainder of the first one's.
                world.registry().emplace_or_replace<ImpulseLockout>(
                    target,
                    ImpulseLockout{
                        engine.current_tick() + impulse->lockout_ticks,
                        engine.current_tick()});
            }
            if (kind.type == EntityType::kActor) {
                // Only a locked-out flight is the authority's alone to steer;
                // without the lockout the controller overwrites it next tick,
                // and there is nothing for a client to replay.
                if (impulse->lockout_ticks > 0u) {
                    engine.queue_actor_impulse(
                        impulse->target,
                        world.registry().get<Transform>(target).position.y);
                }
                MovementState& movement =
                    world.registry().get_or_emplace<MovementState>(target);
                movement.ground_state = MovementState::GroundState::kAirborne;
                movement.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
                movement.supporting_entity_net_id = 0u;
                movement.supporting_collider_id = 0u;
                movement.has_controller_height = false;
            } else if (kind.type == EntityType::kProp) {
                PropWorldMode& mode =
                    world.registry().get_or_emplace<PropWorldMode>(target);
                mode.mode = PropMode::kInFlight;
                world.registry().remove<CarriedBy>(target);
                const Transform& transform = world.registry().get<Transform>(target);
                world.registry().emplace_or_replace<ThrownPropMotion>(
                    target,
                    ThrownPropMotion{
                        ProjectileMotionModel::kLinear,
                        0u,
                        transform.position,
                        velocity.linear,
                        glm::vec3{0.0f, -9.81f, 0.0f},
                        transform.position,
                    });
                if (world.registry().all_of<ItemInstanceRef>(target)) {
                    engine.item_store().set_world_mode(
                        world.registry().get<ItemInstanceRef>(target).item_instance_id,
                        KernelWorldItemMode_InFlight);
                }
                for (ColliderInstance& collider :
                     world.collider_registry().mutable_instances()) {
                    if (collider.entity_net_id == impulse->target) {
                        collider.enabled = true;
                        engine.set_physics_collider_enabled(
                            collider.collider_id, true);
                    }
                }
                engine.queue_prop_state_change(impulse->target);
            }
            continue;
        }
        const ActionSpawnEntityCommand& spawn =
            std::get<ActionSpawnEntityCommand>(command);
        const entt::entity owner = *world.find_entity(spawn.owner);
        KernelServerEntityCreateInfo create_info{};
        create_info.struct_size = sizeof(create_info);
        create_info.entity_template_id = spawn.entity_template_id;
        create_info.owner_peer =
            world.registry().get<NetworkIdentity>(owner).owner_peer;
        // A player-side actor spawned by something that is nobody's -- a
        // bottle out of an inventory -- is whoever set the graph off: a
        // thrown bottle's collision carries its thrower's peer
        // (docs/SUMMON_FOLLOW_PLAN.md E1). Only a player-side actor: an enemy
        // a bottle spawns stays nobody's, or its thrower could not lock onto
        // it (lock-on skips what its own peer owns).
        if (create_info.owner_peer == 0u && spawn.provenance.owner_peer != 0u &&
            spawns_player_side_actor(entity_templates, spawn.entity_template_id)) {
            create_info.owner_peer = spawn.provenance.owner_peer;
        }
        create_info.position = to_kernel_vec3(spawn.position);
        create_info.rotation = yaw_rotation_from_direction(spawn.direction);
        NetId spawned_net_id = 0;
        if (!EntityLifecycleSystem{}.create_entity(
                engine, create_info, &spawned_net_id, false)) {
            return false;
        }
        // Placed by its own hit volume, so it is created first, where it was
        // asked for, and moved once that volume can be swept; nothing is
        // published in between.
        // The spawn's own lifetime replaces the template's (E3).
        if (spawn.lifetime_ticks != 0u) {
            if (const std::optional<entt::entity> spawned =
                    world.find_entity(spawned_net_id)) {
                world.registry().emplace_or_replace<EntityLifetime>(
                    *spawned, EntityLifetime{spawn.lifetime_ticks});
            }
        }
        if (spawn.placement == KERNEL_SPAWN_PLACEMENT_CLEAR) {
            if (const std::optional<glm::vec3> clear = find_clear_spawn_spot(
                    world,
                    spawned_net_id,
                    spawn.position,
                    spawn.direction,
                    spawn.owner)) {
                (void)EntityStateSystem{}.set_transform(
                    engine,
                    spawned_net_id,
                    to_kernel_vec3(*clear),
                    create_info.rotation);
            }
        }
        if (spawn.item_template_id != 0u) {
            const auto item_id = engine.item_store().create_world_item(
                spawn.item_template_id,
                spawn.quantity,
                spawned_net_id,
                KernelWorldItemMode_Placed);
            const std::optional<entt::entity> spawned =
                world.find_entity(spawned_net_id);
            if (!item_id.has_value() || !spawned.has_value()) {
                EntityLifecycleSystem{}.destroy_entity(
                    engine, spawned_net_id, KernelDespawnReason_Destroyed);
                return false;
            }
            world.registry().emplace_or_replace<ItemTemplateRef>(
                *spawned, ItemTemplateRef{spawn.item_template_id});
            world.registry().emplace_or_replace<ItemInstanceRef>(
                *spawned, ItemInstanceRef{*item_id});
            world.registry().emplace_or_replace<PropWorldMode>(
                *spawned, PropWorldMode{PropMode::kPlaced});
            const ItemInstanceRecord* item =
                engine.item_store().find_item(*item_id);
            if (item == nullptr ||
                !ItemGameplaySystem{}.decorate_item_prop(
                    engine, spawned_net_id, *item)) {
                EntityLifecycleSystem{}.destroy_entity(
                    engine, spawned_net_id, KernelDespawnReason_Destroyed);
                return false;
            }
            engine.queue_prop_state_change(spawned_net_id);
        }
    }
    if (transaction == nullptr &&
        !owned_transaction->commit(engine.current_tick())) {
        return false;
    }
    return true;
}

AiControllerType to_ai_controller_type(std::uint32_t controller_type) {
    if (controller_type == KernelAiControllerType_Sentry) {
        return AiControllerType::kSentry;
    }
    if (controller_type == KernelAiControllerType_Chaser) {
        return AiControllerType::kChaser;
    }
    return AiControllerType::kNone;
}

std::uint32_t live_agent_count(World& world) {
    std::uint32_t count = 0;
    auto actor_view = world.registry().view<const EntityKind>();
    for (const entt::entity entity : actor_view) {
        const EntityKind& kind = actor_view.get<const EntityKind>(entity);
        if (kind.type == EntityType::kActor && kind.actor_type == ActorType::kAgent) {
            ++count;
        }
    }
    return count;
}

std::uint32_t live_player_count(World& world) {
    std::uint32_t count = 0u;
    auto view = world.registry().view<const EntityKind>();
    for (const entt::entity entity : view) {
        const EntityKind& kind = view.get<const EntityKind>(entity);
        if (kind.type == EntityType::kActor &&
            kind.actor_type == ActorType::kPlayer) {
            ++count;
        }
    }
    return count;
}

const ai::AIValue* intent_param(
    const ai::ScopedIntent& intent,
    const char* key) {
    const auto found = intent.params.find(key);
    return found == intent.params.end() ? nullptr : &found->second;
}

std::optional<std::uint32_t> uint32_param(
    const ai::ScopedIntent& intent,
    const char* key) {
    const ai::AIValue* value = intent_param(intent, key);
    if (value == nullptr) {
        return std::nullopt;
    }
    if (const auto* typed = std::get_if<std::uint32_t>(value)) {
        return *typed;
    }
    if (const auto* typed = std::get_if<int>(value); typed != nullptr && *typed >= 0) {
        return static_cast<std::uint32_t>(*typed);
    }
    return std::nullopt;
}

std::optional<float> float_param(
    const ai::ScopedIntent& intent,
    const char* key) {
    const ai::AIValue* value = intent_param(intent, key);
    if (value == nullptr) {
        return std::nullopt;
    }
    if (const auto* typed = std::get_if<float>(value)) {
        return *typed;
    }
    if (const auto* typed = std::get_if<std::uint32_t>(value)) {
        return static_cast<float>(*typed);
    }
    if (const auto* typed = std::get_if<int>(value)) {
        return static_cast<float>(*typed);
    }
    return std::nullopt;
}

void materialize_ai_runtime(
    entt::registry& registry,
    entt::entity entity,
    const KernelEntityAiDefinition& ai) {
    if (ai.controller_type == KernelAiControllerType_None) {
        return;
    }
    registry.emplace_or_replace<AgentRuntime>(
        entity,
        AgentRuntime{
            ai.ai_profile_id,
            to_ai_controller_type(ai.controller_type),
            ai.tick_interval == 0u ? 1u : ai.tick_interval,
            0u,
            ai.blackboard_id,
        });
}

KernelEntityLifecycleEventType lifecycle_type_for_despawn_reason(
    std::uint32_t reason) {
    if (reason == KernelDespawnReason_OutOfRange) {
        return KernelEntityLifecycleEventType_OutOfRange;
    }
    if (reason == KernelDespawnReason_Destroyed) {
        return KernelEntityLifecycleEventType_Destroyed;
    }
    return KernelEntityLifecycleEventType_Despawned;
}

}  // namespace

bool immune_to_status(
    const World& world, entt::entity entity, std::uint32_t status_effect_id) {
    const bool riding = world.registry().all_of<Riding>(entity);
    if (!riding && !world.registry().all_of<EffectImmunity>(entity)) {
        return false;
    }
    const RuntimeStatusEffectTemplate* status =
        world.find_status_effect_template(status_effect_id);
    if (status == nullptr || !status->on_apply_binding.has_value()) {
        return false;
    }
    return std::any_of(
        status->on_apply_binding->graph.actions.begin(),
        status->on_apply_binding->graph.actions.end(),
        [&](const ActionGraphAction& action) {
            const auto* block = std::get_if<ActionApplyBlockActionsDefinition>(&action);
            // Whatever would hold, root, slip or slow a rider: its mount moves
            // it, and it must not carry one of these off when it is thrown.
            if (riding &&
                ((block != nullptr && block->movement) ||
                 std::holds_alternative<ActionApplySuspendMovementDefinition>(action) ||
                 std::holds_alternative<ActionApplyHoverMovementDefinition>(action) ||
                 std::holds_alternative<ActionApplySlipDefinition>(action) ||
                 std::holds_alternative<ActionApplySpeedModifierDefinition>(action))) {
                return true;
            }
            if (std::holds_alternative<ActionApplySuspendMovementDefinition>(action)) {
                return immune_to_effect(world, entity, KERNEL_IMMUNE_EFFECT_SUSPEND);
            }
            return block != nullptr && block->movement &&
                immune_to_effect(world, entity, KERNEL_IMMUNE_EFFECT_PARALYSIS);
        });
}

bool execute_action_graph_command_batch(
    KernelEngine& engine,
    const ActionGraphCommandBatch& batch,
    std::uint64_t server_time_us) {
    return execute_action_graph_commands(
        engine,
        engine.simulation_world(),
        &engine.damage_pipeline(),
        engine.authored_entity_templates(),
        batch,
        server_time_us);
}

bool execute_status_lifecycle_trigger(
    KernelEngine& engine,
    NetId target,
    NetId source,
    PeerId source_peer,
    std::uint32_t status_instance_id,
    std::uint16_t stack_count,
    TriggerEventType event_type,
    const std::optional<CompiledActionGraphBinding>& binding,
    std::uint64_t server_time_us) {
    PreparedStatusLifecycle prepared;
    if (!prepare_status_lifecycle_trigger(
            engine,
            target,
            source,
            source_peer,
            status_instance_id,
            stack_count,
            event_type,
            binding,
            &prepared)) {
        return false;
    }
    if (!prepared.batch.has_value()) {
        return true;
    }
    return execute_action_graph_commands(
        engine,
        engine.simulation_world(),
        &engine.damage_pipeline(),
        engine.authored_entity_templates(),
        *prepared.batch,
        server_time_us);
}

void settle_status_suspensions(KernelEngine& engine) {
    for (const auto& [net_id, floor_y] : settle_status_suspensions(
             engine.simulation_world(),
             engine.current_tick(),
             engine.fixed_delta_seconds())) {
        engine.queue_actor_impulse(net_id, floor_y);
    }
}

void simulate_status_effects(KernelEngine& engine, std::uint64_t server_time_us) {
    World& world = engine.simulation_world();
    std::vector<NetId> target_ids;
    const auto view = world.registry().view<NetworkIdentity, StatusEffectState>();
    target_ids.reserve(view.size_hint());
    for (const entt::entity entity : view) {
        target_ids.push_back(view.get<NetworkIdentity>(entity).net_id);
    }
    std::sort(target_ids.begin(), target_ids.end());
    const std::uint32_t current_tick = engine.current_tick();
    for (const NetId target_id : target_ids) {
        const std::optional<entt::entity> entity = world.find_entity(target_id);
        if (!entity.has_value()) {
            continue;
        }
        StatusEffectState& state = world.registry().get<StatusEffectState>(*entity);
        std::sort(
            state.active.begin(), state.active.end(),
            [](const ActiveStatusEffect& lhs, const ActiveStatusEffect& rhs) {
                return lhs.instance_id < rhs.instance_id;
            });
        bool active_set_changed = false;
        for (std::size_t index = 0u; index < state.active.size();) {
            const ActiveStatusEffect active = state.active[index];
            const RuntimeStatusEffectTemplate* status_template =
                world.find_status_effect_template(active.status_effect_id);
            if (status_template == nullptr) {
                state.active.erase(state.active.begin() + index);
                state.speed_modifiers.erase(
                    std::remove_if(
                        state.speed_modifiers.begin(),
                        state.speed_modifiers.end(),
                        [&](const SpeedModifier& modifier) {
                            return modifier.status_instance_id == active.instance_id;
                        }),
                    state.speed_modifiers.end());
                active_set_changed = true;
                engine.queue_status_effect_presentation(
                    target_id,
                    active.status_effect_id,
                    active.instance_id,
                    KernelRemoteActionPresentationEventType_StatusRemoved,
                    active.stack_count);
                continue;
            }
            if (current_tick >= active.expire_tick) {
                PreparedStatusLifecycle prepared_expire;
                if (!prepare_status_lifecycle_trigger(
                        engine,
                        target_id,
                        active.source,
                        active.source_peer,
                        active.instance_id,
                        active.stack_count,
                        TriggerEventType::kStatusExpired,
                        status_template->on_expire_binding,
                        &prepared_expire)) {
                    ++index;
                    continue;
                }
                state.speed_modifiers.erase(
                    std::remove_if(
                        state.speed_modifiers.begin(),
                        state.speed_modifiers.end(),
                        [&](const SpeedModifier& modifier) {
                            return modifier.status_instance_id == active.instance_id;
                        }),
                    state.speed_modifiers.end());
                state.active.erase(state.active.begin() + index);
                recompute_speed(world, *entity);
                if (prepared_expire.batch.has_value() &&
                    !execute_action_graph_commands(
                        engine,
                        world,
                        &engine.damage_pipeline(),
                        engine.authored_entity_templates(),
                        *prepared_expire.batch,
                        server_time_us)) {
                    return;
                }
                active_set_changed = true;
                engine.queue_status_effect_presentation(
                    target_id,
                    active.status_effect_id,
                    active.instance_id,
                    KernelRemoteActionPresentationEventType_StatusRemoved,
                    active.stack_count);
                continue;
            }
            if (status_template->interval_ticks != 0u &&
                current_tick >= active.next_tick) {
                if (!execute_status_lifecycle_trigger(
                        engine,
                        target_id,
                        active.source,
                        active.source_peer,
                        active.instance_id,
                        active.stack_count,
                        TriggerEventType::kStatusTick,
                        status_template->on_tick_binding,
                        server_time_us)) {
                    return;
                }
                state.active[index].next_tick =
                    active.next_tick + status_template->interval_ticks;
            }
            ++index;
        }
        recompute_speed(world, *entity);
        if (active_set_changed) {
            advance_status_revision(state);
            engine.publish_status_effect_state(target_id);
        }
    }
}

bool EntityLifecycleSystem::create_entity(
    KernelEngine& engine,
    const KernelServerEntityCreateInfo& create_info,
    NetId* out_net_id,
    bool publish_snapshot,
    const PortalPlacement* portal_placement) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) ||
        out_net_id == nullptr ||
        create_info.struct_size < sizeof(KernelServerEntityCreateInfo)) {
        return false;
    }

    EntityType type = static_cast<EntityType>(create_info.entity_type);
    ActorType actor_type = static_cast<ActorType>(create_info.actor_type);
    NetId net_id = 0;
    const KernelEntityTemplateDefinition* entity_template = nullptr;
    if (create_info.entity_template_id != 0u) {
        entity_template =
            find_entity_template(engine.entity_templates_, create_info.entity_template_id);
        if (entity_template == nullptr) {
            return false;
        }
        type = static_cast<EntityType>(entity_template->entity_type);
        actor_type = static_cast<ActorType>(entity_template->actor_type);
        net_id = engine.world_.spawn_entity(
            type,
            actor_type,
            create_info.owner_peer,
            from_kernel_vec3(create_info.position));
    } else if (type == EntityType::kActor && actor_type == ActorType::kPlayer) {
        net_id = engine.world_.spawn_player(
            create_info.owner_peer,
            from_kernel_vec3(create_info.position));
    } else if (type == EntityType::kActor && actor_type == ActorType::kAgent) {
        net_id = engine.world_.spawn_enemy(from_kernel_vec3(create_info.position));
    } else {
        return false;
    }

    const std::optional<entt::entity> entity = engine.world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    if (entity_template != nullptr) {
        entt::registry& registry = engine.world_.registry();
        registry.emplace_or_replace<EntityTemplateRef>(
            *entity,
            entity_template->entity_template_id);
        if (type == EntityType::kProp) {
            registry.emplace_or_replace<PropWorldMode>(
                *entity,
                PropWorldMode{PropMode::kPlaced});
            // A deployable's side is whoever deployed it, not its template: the
            // same ice block is cover for a player and cover for an agent.
            // owner_peer survives every hop of a spawn chain -- a thrown bottle
            // hands its own to the block it spawns on impact -- and is zero for
            // exactly the server-driven agents, which have no peer.
            registry.emplace_or_replace<GameplaySide>(
                *entity,
                GameplaySide{
                    create_info.owner_peer != 0u
                        ? kCollisionLayerPlayerSide
                        : kCollisionLayerHostileSide});
            if (entity_template->prop.lifetime_ticks != 0u ||
                entity_template->prop.population_group_id != 0u) {
                registry.emplace_or_replace<PropLifecycle>(
                    *entity,
                    PropLifecycle{
                        engine.tick_loop_.current_tick(),
                        entity_template->prop.population_group_id,
                        entity_template->prop.importance,
                    });
            }
            if (entity_template->prop.lifetime_ticks != 0u) {
                registry.emplace_or_replace<EntityLifetime>(
                    *entity, EntityLifetime{entity_template->prop.lifetime_ticks});
            }
        }
        if (type == EntityType::kActor && actor_type == ActorType::kPlayer) {
            registry.emplace_or_replace<PlayerTag>(*entity);
        } else if (type == EntityType::kActor && actor_type == ActorType::kAgent) {
            registry.emplace_or_replace<AgentTag>(*entity);
        }
        if ((entity_template->component_flags & KERNEL_ENTITY_COMPONENT_SERVER_ONLY) !=
            0u) {
            registry.emplace_or_replace<ServerOnly>(*entity);
        }
        if ((entity_template->component_flags & KERNEL_ENTITY_COMPONENT_VELOCITY) !=
            0u) {
            registry.get_or_emplace<Velocity>(*entity);
        }
        registry.emplace_or_replace<ForceResistance>(
            *entity,
            ForceResistance{entity_template->force_resistance});
        if (entity_template->immune_effects != 0u) {
            registry.emplace_or_replace<EffectImmunity>(
                *entity, EffectImmunity{entity_template->immune_effects});
        } else {
            registry.remove<EffectImmunity>(*entity);
        }
        apply_stagger_profile(engine.world_, *entity, *entity_template);
        apply_knockdown_profile(engine.world_, *entity, *entity_template);
        registry.emplace_or_replace<DeathBehavior>(
            *entity,
            DeathBehavior{static_cast<DeathPolicy>(entity_template->death_policy)});
        if ((entity_template->component_flags & KERNEL_ENTITY_COMPONENT_HEALTH) !=
            0u) {
            registry.emplace_or_replace<Health>(
                *entity,
                Health{
                    entity_template->combat.hp,
                    entity_template->combat.max_hp,
                });
            MovementState& movement = registry.get_or_emplace<MovementState>(*entity);
            movement.base_speed_meters_per_second =
                entity_template->combat.move_speed_meters_per_second;
            movement.speed_meters_per_second =
                entity_template->combat.move_speed_meters_per_second;
            (void)movement_solver::apply_combat_sprint(
                registry, *entity, entity_template->combat);
            movement.controller_type = static_cast<MovementState::ControllerType>(
                entity_template->movement.controller_type);
            movement.movement_collider_template_id =
                entity_template->movement.movement_collider_template_id;
            movement.gravity = from_kernel_vec3(entity_template->movement.gravity);
            movement.max_slope_degrees =
                entity_template->movement.max_slope_degrees;
            movement.step_height = entity_template->movement.step_height;
            movement.ground_probe_distance =
                entity_template->movement.ground_probe_distance;
            movement.ground_snap_distance =
                entity_template->movement.ground_snap_distance;
            movement.movement_collision_mask =
                entity_template->movement.movement_collision_mask;
            movement.hover_height_meters =
                entity_template->movement.hover_height_meters;
            movement.hover_vertical_speed_meters_per_second =
                entity_template->movement.hover_vertical_speed_meters_per_second;
            movement.locomotion_owns_height =
                entity_template->skeleton.body_follow_speed > 0.0f;
        }
        if ((entity_template->component_flags &
            KERNEL_ENTITY_COMPONENT_WEAPON_STATE) != 0u) {
            WeaponState& weapon = registry.get_or_emplace<WeaponState>(*entity);
            weapon.active_weapon_slot =
                entity_template->combat.active_weapon_slot;
            weapon.weapon_slot_count =
                entity_template->combat.weapon_slot_count;
            for (std::size_t slot = 0; slot < kWeaponSlotCount; ++slot) {
                weapon.weapon_ids[slot] =
                    entity_template->combat.weapon_ids[slot];
                weapon.ammo[slot] = entity_template->combat.ammo[slot];
                weapon.reserve_magazines[slot] =
                    entity_template->combat.reserve_magazines[slot];
            }
            registry.get_or_emplace<WeaponTuning>(*entity);
        }
        if ((entity_template->component_flags & KERNEL_ENTITY_COMPONENT_HITBOX) !=
            0u) {
            registry.emplace_or_replace<Hitbox>(
                *entity,
                Hitbox{
                    from_kernel_vec3(entity_template->combat.hitbox_center),
                    from_kernel_vec3(entity_template->combat.hitbox_half_extents),
                    entity_template->collider_template_id,
                });
        }
        if ((entity_template->component_flags &
             KERNEL_ENTITY_COMPONENT_AGENT_RUNTIME) != 0u) {
            materialize_ai_runtime(registry, *entity, entity_template->ai);
        }
        if ((entity_template->component_flags &
             KERNEL_ENTITY_COMPONENT_SENTRY_RUNTIME) != 0u) {
            registry.get_or_emplace<AgentSentryRuntime>(*entity);
        }
        if (const std::optional<CompiledActionGraphBinding> binding =
                compile_entity_trigger_binding(
                    entity_template->activated_trigger,
                    TriggerEventType::kActivated)) {
            registry.emplace_or_replace<OnActivatedTriggerTag>(*entity);
            registry.emplace_or_replace<ActionGraphActivatedBinding>(
                *entity,
                ActionGraphActivatedBinding{*binding});
        }
        if (const std::optional<CompiledActionGraphBinding> binding =
                compile_entity_trigger_binding(
                    entity_template->collision_trigger,
                    TriggerEventType::kCollision)) {
            registry.emplace_or_replace<OnCollisionTriggerTag>(*entity);
            registry.emplace_or_replace<ActionGraphCollisionBinding>(
                *entity,
                ActionGraphCollisionBinding{
                    *binding,
                    entity_template->collision_trigger_mask});
        }
        if (const std::optional<CompiledActionGraphBinding> binding =
                compile_entity_trigger_binding(
                    entity_template->health_depleted_trigger,
                    TriggerEventType::kHealthDepleted)) {
            registry.emplace_or_replace<OnHealthDepletedTriggerTag>(*entity);
            registry.emplace_or_replace<ActionGraphHealthDepletedBinding>(
                *entity,
                ActionGraphHealthDepletedBinding{*binding});
        }
        if (const std::optional<CompiledActionGraphBinding> binding =
                compile_entity_trigger_binding(
                    entity_template->destroy_entity_trigger,
                    TriggerEventType::kDestroyEntity)) {
            registry.emplace_or_replace<OnDestroyEntityTriggerTag>(*entity);
            registry.emplace_or_replace<ActionGraphDestroyEntityBinding>(
                *entity,
                ActionGraphDestroyEntityBinding{*binding});
        }
        if (entity_template->trigger_collider_template_id != 0u &&
            type == EntityType::kProp) {
            OverlapTriggerVolume volume{};
            volume.collider_template_id =
                entity_template->trigger_collider_template_id;
            volume.collision_mask = entity_template->overlap_trigger_mask;
            volume.players_only = entity_template->overlap_trigger_instigators ==
                KernelOverlapInstigators_Players;
            volume.on_enter = compile_entity_trigger_binding(
                entity_template->enter_trigger, TriggerEventType::kEnter);
            volume.on_overlap = compile_entity_trigger_binding(
                entity_template->overlap_trigger, TriggerEventType::kOverlap);
            volume.on_exit = compile_entity_trigger_binding(
                entity_template->exit_trigger, TriggerEventType::kExit);
            registry.emplace_or_replace<OverlapTriggerVolume>(
                *entity, std::move(volume));
        }
        if (entity_template->actor_template_id != 0u) {
            registry.emplace_or_replace<ActorTemplateRef>(
                *entity,
                entity_template->actor_template_id);
        }
        if (entity_template->vision.struct_size >=
            sizeof(KernelAgentVisionConfig) &&
            !engine.server_set_entity_vision_config(net_id, entity_template->vision)) {
            return false;
        }
    }
    if (entity_template == nullptr &&
        type == EntityType::kActor &&
        actor_type == ActorType::kAgent) {
        entt::registry& registry = engine.world_.registry();
        registry.emplace_or_replace<AgentRuntime>(
            *entity,
            AgentRuntime{
                0u,
                AiControllerType::kSentry,
                1u,
                0u,
                0u,
            });
        registry.get_or_emplace<AgentSentryRuntime>(*entity);
    }
    if (create_info.actor_template_id != 0u) {
        if (find_actor_template(engine.actor_templates_, create_info.actor_template_id) ==
            nullptr) {
            return false;
        }
        engine.world_.registry().emplace_or_replace<ActorTemplateRef>(
            *entity,
            create_info.actor_template_id);
    }
    Transform& transform = engine.world_.registry().get<Transform>(*entity);
    transform.rotation = from_kernel_quat(create_info.rotation);
    ReplicationState& replication =
        engine.world_.registry().get_or_emplace<ReplicationState>(*entity);
    replication.animation_state = create_info.animation_state;
    replication.visual_flags = create_info.visual_flags;
    engine.materialize_entity_collider(net_id);
    if (type == EntityType::kActor) {
        engine.register_actor_for_first_physics(net_id);
    }

    *out_net_id = net_id;
    engine.push_event(
        KernelEventType_EntitySpawned,
        net_id,
        create_info.owner_peer,
        static_cast<std::uint32_t>(type));
    if (entity_template != nullptr &&
        entity_template->prop.population_group_id != 0u) {
        enforce_prop_population_limit(
            engine, entity_template->prop.population_group_id, net_id);
    }
    // A portal comes with its exit, standing at the destination from the
    // portal's first tick (ABI 103). The exit is the portal's: nothing but
    // the portal going takes it away. After the population limit, so a portal
    // that evicts the oldest does not set its exit aside for one about to go.
    if (entity_template != nullptr && type == EntityType::kProp &&
        entity_template->portal.struct_size != 0u) {
        const KernelPortalDefinition& portal = entity_template->portal;
        // A server-placed portal goes where the server says; the rest of its
        // behaviour is the template's.
        PortalLink link{
            0u,
            portal_placement != nullptr ? portal_placement->destination
                                        : from_kernel_vec3(portal.destination),
            portal_placement != nullptr ? portal_placement->forward
                                        : from_kernel_vec3(portal.forward),
            portal.arrival_grace_ticks,
            portal.arrival_immunity_ticks,
        };
        if (portal.exit_entity_template_id != 0u) {
            KernelServerEntityCreateInfo exit_info{};
            exit_info.struct_size = sizeof(exit_info);
            exit_info.entity_template_id = portal.exit_entity_template_id;
            exit_info.owner_peer = create_info.owner_peer;
            exit_info.position = to_kernel_vec3(link.destination);
            exit_info.rotation = portal_placement != nullptr && portal_placement->exit_rotation
                ? *portal_placement->exit_rotation
                : yaw_rotation_from_direction(link.forward);
            // Nothing may be created between the portal and its exit: the
            // exit's net id is the portal's plus one, and clients pair them
            // by it (portal_test pins it).
            NetId exit_net_id = 0;
            if (create_entity(engine, exit_info, &exit_net_id, false)) {
                link.exit_net_id = exit_net_id;
                // Two portals of one template share a destination; their
                // exits stand side by side, and each sends its arrivals to
                // its own.
                if (const std::optional<glm::vec3> clear = find_clear_exit_spot(
                        engine.world_, exit_net_id, link.destination, link.forward)) {
                    if (*clear != link.destination) {
                        (void)EntityStateSystem{}.set_transform(
                            engine, exit_net_id, to_kernel_vec3(*clear),
                            exit_info.rotation);
                    }
                    link.destination = *clear;
                }
            }
        }
        if (const std::optional<entt::entity> portal_entity =
                engine.world_.find_entity(net_id)) {
            engine.world_.registry().emplace_or_replace<PortalLink>(
                *portal_entity, link);
        }
    }
    if (publish_snapshot) {
        engine.publish_snapshot();
    }
    return true;
}

bool ActivationSystem::activate_entity(
    KernelEngine& engine,
    const KernelServerEntityActivateInfo& activate_info) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) ||
        activate_info.struct_size < sizeof(KernelServerEntityActivateInfo) ||
        activate_info.request_id == 0u || activate_info.subject_net_id == 0u ||
        activate_info.instigator_net_id == 0u) {
        return false;
    }
    const std::optional<entt::entity> subject =
        engine.world_.find_entity(activate_info.subject_net_id);
    const std::optional<entt::entity> instigator =
        engine.world_.find_entity(activate_info.instigator_net_id);
    if (!subject.has_value() || !instigator.has_value() ||
        !engine.world_.registry().all_of<
            OnActivatedTriggerTag,
            ActionGraphActivatedBinding,
            NetworkIdentity,
            Transform>(*subject) ||
        !engine.world_.registry().all_of<
            NetworkIdentity,
            EntityKind,
            Transform>(*instigator) ||
        engine.world_.registry().get<EntityKind>(*instigator).type !=
            EntityType::kActor) {
        return false;
    }
    const NetworkIdentity& instigator_identity =
        engine.world_.registry().get<NetworkIdentity>(*instigator);
    if (engine.world_.action_graph_batch_processed(
            instigator_identity.owner_peer,
            activate_info.request_id,
            TriggerEventType::kActivated,
            0u)) {
        return true;
    }
    if (activate_info.target_net_id != 0u &&
        !engine.world_.find_entity(activate_info.target_net_id).has_value()) {
        return false;
    }

    const Transform& subject_transform =
        engine.world_.registry().get<Transform>(*subject);
    const Transform& instigator_transform =
        engine.world_.registry().get<Transform>(*instigator);
    const glm::vec3 offset =
        subject_transform.position - instigator_transform.position;
    const glm::vec3 direction = glm::length(offset) > 0.0001f
        ? glm::normalize(offset)
        : glm::vec3{1.0f, 0.0f, 0.0f};
    const TriggerEvent event{
        TriggerEventType::kActivated,
        activate_info.subject_net_id,
        activate_info.instigator_net_id,
        activate_info.target_net_id,
        subject_transform.position,
        direction,
        std::nullopt,
    };
    const NetworkIdentity& subject_identity =
        engine.world_.registry().get<NetworkIdentity>(*subject);
    const ActionExecutionProvenance provenance{
        activate_info.request_id,
        activate_info.action_instance_id,
        engine.tick_loop_.current_tick(),
        activate_info.instigator_net_id,
        subject_identity.owner_peer,
        0u,
        ActionAuthoritySource::kAuthoritativeSimulation,
        instigator_identity.owner_peer,
    };
    const ActionGraphActivatedBinding& activated =
        engine.world_.registry().get<ActionGraphActivatedBinding>(*subject);
    std::vector<ActionGraphQueuedTrigger> queued_triggers{
        ActionGraphQueuedTrigger{
            activated.binding,
            activate_info.subject_net_id,
            event,
            provenance,
            0u,
        },
    };
    std::vector<ActionGraphCommandBatch> command_batches;
    if (!dispatch_action_graph_triggers(
            &queued_triggers, &command_batches, nullptr) ||
        command_batches.size() != 1u) {
        return false;
    }

    if (!execute_action_graph_commands(
            engine,
            engine.world_,
            &engine.damage_pipeline_,
            engine.entity_templates_,
            command_batches.front(),
            engine.current_server_time_us())) {
        return false;
    }
    return true;
}

void CollisionTriggerSystem::update(
    KernelEngine& engine,
    std::uint64_t server_time_us) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) ||
        engine.physics_world_ == nullptr) {
        engine.active_prop_collision_pairs_.clear();
        return;
    }

    struct CollisionFact {
        NetId subject = 0;
        NetId target = 0;
        PeerId owner_peer = 0;
        glm::vec3 position{0.0f};
        glm::vec3 direction{0.0f};
        CompiledActionGraphBinding binding;
    };
    std::vector<CollisionFact> entered_collisions;
    std::unordered_set<std::uint64_t> current_pairs;
    auto view = engine.world_.registry().view<
        NetworkIdentity,
        EntityKind,
        PropWorldMode,
        Velocity,
        OnCollisionTriggerTag,
        ActionGraphCollisionBinding>();
    for (const entt::entity entity : view) {
        const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
        const EntityKind& kind = view.get<EntityKind>(entity);
        if (kind.type != EntityType::kProp) {
            continue;
        }
        PropWorldMode& mode = view.get<PropWorldMode>(entity);
        if (mode.mode != PropMode::kInFlight) {
            continue;
        }
        const ActionGraphCollisionBinding& collision_binding =
            view.get<ActionGraphCollisionBinding>(entity);
        glm::vec3 collision_direction =
            normalized_direction_or_zero(view.get<Velocity>(entity).linear);
        // Whose throw this is. A prop out of an inventory is nobody's, so what
        // its collision sets off -- a bottle's blast -- was nobody's too, and
        // the thrower's client drew that blast on the world timeline, well
        // after the bottle it predicts had landed (W6). Only the owner changes:
        // the instigator stays zero, so the blast still hits its thrower.
        PeerId collision_owner_peer = identity.owner_peer;
        if (const ThrownPropMotion* motion =
                engine.world_.registry().try_get<ThrownPropMotion>(entity);
            motion != nullptr && motion->thrower_net_id != 0u) {
            if (const std::optional<entt::entity> thrower =
                    engine.world_.find_entity(motion->thrower_net_id);
                thrower.has_value() &&
                engine.world_.registry().all_of<NetworkIdentity>(*thrower)) {
                const PeerId thrower_peer =
                    engine.world_.registry().get<NetworkIdentity>(*thrower).owner_peer;
                if (thrower_peer != 0u) {
                    collision_owner_peer = thrower_peer;
                }
            }
        }
        if (const ThrownPropMotion* motion =
                engine.world_.registry().try_get<ThrownPropMotion>(entity)) {
            const Transform& transform =
                engine.world_.registry().get<Transform>(entity);
            const glm::vec3 swept_direction = normalized_direction_or_zero(
                transform.position - motion->previous_position);
            if (swept_direction != glm::vec3{0.0f}) {
                collision_direction = swept_direction;
            }
        }
        std::unordered_set<NetId> seen_targets;
        std::optional<std::pair<physics::CollisionHit, std::uint32_t>>
            static_contact;
        for (const ColliderInstance& collider :
             engine.world_.collider_registry().instances()) {
            if (collider.entity_net_id != identity.net_id || !collider.enabled ||
                (collider.purpose_flags & KernelColliderPurpose_Hit) == 0u ||
                collider.shape_type == ColliderShapeType::kSegment ||
                collider.shape_type == ColliderShapeType::kCone) {
                continue;
            }
            physics::OverlapRequest request{};
            request.shape.type = collider.shape_type == ColliderShapeType::kSphere
                ? physics::CollisionShapeType::kSphere
                : collider.shape_type == ColliderShapeType::kCapsule
                    ? physics::CollisionShapeType::kCapsule
                    : physics::CollisionShapeType::kBox;
            request.shape.half_extents = collider.half_extents;
            request.shape.radius = collider.radius;
            request.shape.capsule_half_height = collider.capsule_half_height;
            physics::CollisionQueryFilter filter = collision_filter_from_mask(
                collision_binding.collision_mask);
            filter.ignored_entity_net_id = identity.net_id;
            std::vector<physics::CollisionHit> hits;
            const ThrownPropMotion* thrown_motion =
                engine.world_.registry().try_get<ThrownPropMotion>(entity);
            if (thrown_motion != nullptr) {
                const Transform& transform =
                    engine.world_.registry().get<Transform>(entity);
                const glm::vec3 previous_center =
                    thrown_motion->previous_position +
                    transform.rotation * collider.local_center;
                const glm::vec3 displacement =
                    collider.world_center - previous_center;
                if (glm::dot(displacement, displacement) > 0.00000001f) {
                    physics::ShapeCastRequest request{};
                    request.shape.type =
                        collider.shape_type == ColliderShapeType::kSphere
                        ? physics::CollisionShapeType::kSphere
                        : collider.shape_type == ColliderShapeType::kCapsule
                            ? physics::CollisionShapeType::kCapsule
                            : physics::CollisionShapeType::kBox;
                    request.shape.half_extents = collider.half_extents;
                    request.shape.radius = collider.radius;
                    request.shape.capsule_half_height =
                        collider.capsule_half_height;
                    request.start = previous_center;
                    request.rotation = collider.world_rotation;
                    request.displacement = displacement;
                    request.filter = filter;
                    hits = engine.physics_world_->shape_cast_all(request);
                }
            }
            // The filter holds one ignored entity and the prop itself takes it,
            // so the thrower is dropped here. Before the empty check, so a cast
            // that only found the thrower still falls through to the overlap.
            const NetId thrower_net_id =
                thrown_motion != nullptr ? thrown_motion->thrower_net_id : 0u;
            const auto drop_thrower = [thrower_net_id](
                                          std::vector<physics::CollisionHit>* found) {
                if (thrower_net_id == 0u) {
                    return;
                }
                std::erase_if(*found, [thrower_net_id](const physics::CollisionHit& hit) {
                    return hit.identity.entity_net_id == thrower_net_id;
                });
            };
            drop_thrower(&hits);
            if (hits.empty()) {
                physics::OverlapRequest request{};
                request.shape.type =
                    collider.shape_type == ColliderShapeType::kSphere
                    ? physics::CollisionShapeType::kSphere
                    : collider.shape_type == ColliderShapeType::kCapsule
                        ? physics::CollisionShapeType::kCapsule
                        : physics::CollisionShapeType::kBox;
                request.shape.half_extents = collider.half_extents;
                request.shape.radius = collider.radius;
                request.shape.capsule_half_height =
                    collider.capsule_half_height;
                request.position = collider.world_center;
                request.rotation = collider.world_rotation;
                request.filter = filter;
                hits = engine.physics_world_->overlap_all(request);
                drop_thrower(&hits);
                for (physics::CollisionHit& hit : hits) {
                    hit.fraction = 1.0f;
                }
            }
            for (const physics::CollisionHit& hit : hits) {
                if (!is_actor_hit(hit.identity.kind)) {
                    const auto hit_key = std::tuple{
                        hit.fraction,
                        hit.distance,
                        collider.collider_id,
                        static_cast<std::uint8_t>(hit.identity.kind),
                        hit.identity.collider_id,
                        hit.subshape_id,
                    };
                    if (!static_contact.has_value()) {
                        static_contact = std::pair{hit, collider.collider_id};
                    } else {
                        const physics::CollisionHit& current =
                            static_contact->first;
                        const auto current_key = std::tuple{
                            current.fraction,
                            current.distance,
                            static_contact->second,
                            static_cast<std::uint8_t>(current.identity.kind),
                            current.identity.collider_id,
                            current.subshape_id,
                        };
                        if (hit_key < current_key) {
                            static_contact =
                                std::pair{hit, collider.collider_id};
                        }
                    }
                    continue;
                }
                if (hit.identity.entity_net_id == 0u ||
                    !seen_targets.insert(hit.identity.entity_net_id).second) {
                    continue;
                }
                const std::uint64_t pair = collision_pair_key(
                    identity.net_id, hit.identity.entity_net_id);
                current_pairs.insert(pair);
                if (!engine.active_prop_collision_pairs_.contains(pair)) {
                    entered_collisions.push_back(CollisionFact{
                        identity.net_id,
                        hit.identity.entity_net_id,
                        collision_owner_peer,
                        hit.position,
                        collision_direction == glm::vec3{0.0f}
                            ? hit.normal
                            : collision_direction,
                        collision_binding.binding,
                    });
                }
            }
        }
        if (static_contact.has_value()) {
            if (const ThrownPropMotion* motion =
                    engine.world_.registry().try_get<ThrownPropMotion>(entity)) {
                Transform& transform =
                    engine.world_.registry().get<Transform>(entity);
                const glm::vec3 displacement =
                    transform.position - motion->previous_position;
                transform.position = motion->previous_position +
                    displacement *
                        std::clamp(static_contact->first.fraction, 0.0f, 1.0f);
                engine.world_.registry().remove<ThrownPropMotion>(entity);
            }
            mode.mode = PropMode::kPlaced;
            view.get<Velocity>(entity).linear = glm::vec3{0.0f};
            if (engine.world_.registry().all_of<ItemInstanceRef>(entity)) {
                const ItemInstanceRef& ref =
                    engine.world_.registry().get<ItemInstanceRef>(entity);
                engine.item_store_.set_world_mode(
                    ref.item_instance_id,
                    KernelWorldItemMode_Placed);
            }
            engine.queue_prop_state_change(identity.net_id);
            entered_collisions.push_back(CollisionFact{
                identity.net_id,
                0u,
                collision_owner_peer,
                static_contact->first.position,
                collision_direction == glm::vec3{0.0f}
                    ? static_contact->first.normal
                    : collision_direction,
                collision_binding.binding,
            });
        }
    }
    std::sort(
        entered_collisions.begin(),
        entered_collisions.end(),
        [](const CollisionFact& lhs, const CollisionFact& rhs) {
            return lhs.subject != rhs.subject
                ? lhs.subject < rhs.subject
                : lhs.target < rhs.target;
        });
    engine.active_prop_collision_pairs_ = std::move(current_pairs);

    std::vector<ActionGraphQueuedTrigger> queued_triggers;
    queued_triggers.reserve(entered_collisions.size());
    for (const CollisionFact& collision : entered_collisions) {
        if (engine.next_action_graph_sequence_ == 0u) {
            engine.next_action_graph_sequence_ = 1u;
        }
        const std::uint32_t sequence = engine.next_action_graph_sequence_++;
        const TriggerEvent event{
            TriggerEventType::kCollision,
            collision.subject,
            0u,
            collision.target,
            collision.position,
            collision.direction,
            std::nullopt,
        };
        const ActionExecutionProvenance provenance{
            action_trigger_request_id(
                engine.tick_loop_.current_tick(),
                TriggerEventType::kCollision,
                collision.subject,
                collision.target,
                sequence),
            0u,
            engine.tick_loop_.current_tick(),
            0u,
            collision.owner_peer,
            0u,
            ActionAuthoritySource::kAuthoritativeSimulation,
        };
        queued_triggers.push_back(ActionGraphQueuedTrigger{
            collision.binding,
            collision.subject,
            event,
            provenance,
            sequence,
        });
    }
    std::vector<ActionGraphCommandBatch> command_batches;
    if (!dispatch_action_graph_triggers(
            &queued_triggers, &command_batches, nullptr)) {
        return;
    }
    for (const ActionGraphCommandBatch& batch : command_batches) {
        (void)execute_action_graph_commands(
            engine,
            engine.world_,
            &engine.damage_pipeline_,
            engine.entity_templates_,
            batch,
            server_time_us);
    }
}

void OverlapTriggerSystem::update(
    KernelEngine& engine,
    std::uint64_t server_time_us) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) ||
        engine.physics_world_ == nullptr) {
        return;
    }
    World& world = engine.world_;
    entt::registry& registry = world.registry();

    // Whether an actor found in a volume counts. Sheltered and dead actors
    // never do, whatever the volume says: losing either is leaving.
    const auto qualifies = [&](const OverlapTriggerVolume& volume,
                               bool portal,
                               const physics::CollisionHit& hit) {
        if ((hit.identity.gameplay_category & volume.collision_mask) == 0u) {
            return false;
        }
        const std::optional<entt::entity> actor =
            world.find_entity(hit.identity.entity_net_id);
        if (!actor.has_value() || !registry.all_of<EntityKind>(*actor)) {
            return false;
        }
        const EntityKind& kind = registry.get<EntityKind>(*actor);
        if (kind.type != EntityType::kActor ||
            (volume.players_only && kind.actor_type != ActorType::kPlayer) ||
            registry.all_of<Sheltered>(*actor) ||
            (!portal &&
             immune_to_effect(world, *actor, KERNEL_IMMUNE_EFFECT_TRIGGER_VOLUME))) {
            return false;
        }
        // Just arrived through a portal, or held back by the server: no portal
        // takes it yet.
        if (portal) {
            if (registry.all_of<PortalBlocked>(*actor)) {
                return false;
            }
            if (const PortalArrivalGrace* grace =
                    registry.try_get<PortalArrivalGrace>(*actor);
                grace != nullptr && engine.current_tick() < grace->until_tick) {
                return false;
            }
        }
        const Health* health = registry.try_get<Health>(*actor);
        return health == nullptr || health->max_hp == 0u || health->hp != 0u;
    };

    // Which side of an open-backed portal an actor that has just touched its
    // gate came from: where it stood a tick ago, as a fast one is first seen
    // already past the middle.
    const auto came_from_behind = [&](const Transform& portal, NetId net_id) {
        const std::optional<entt::entity> actor = world.find_entity(net_id);
        if (!actor.has_value() || !registry.all_of<Transform>(*actor)) {
            return false;
        }
        glm::vec3 before = registry.get<Transform>(*actor).position;
        if (const Velocity* velocity = registry.try_get<Velocity>(*actor)) {
            before -= velocity->linear * engine.fixed_delta_seconds();
        }
        return glm::dot(before - portal.position,
                        portal.rotation * glm::vec3{0.0f, 0.0f, 1.0f}) > 0.0f;
    };

    struct OverlapFact {
        TriggerEventType type = TriggerEventType::kEnter;
        NetId subject = 0;
        NetId actor = 0;
        PeerId owner_peer = 0;
        const CompiledActionGraphBinding* binding = nullptr;
    };
    std::vector<OverlapFact> facts;
    auto view = registry.view<NetworkIdentity, Transform, OverlapTriggerVolume>();
    for (const entt::entity entity : view) {
        const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
        OverlapTriggerVolume& volume = view.get<OverlapTriggerVolume>(entity);
        // A footprint only (a portal exit's): nothing to run, nothing to ask.
        if (!volume.on_enter.has_value() && !volume.on_overlap.has_value() &&
            !volume.on_exit.has_value()) {
            continue;
        }
        const bool portal = registry.all_of<PortalLink>(entity);
        // Nothing solid behind the gate: one can come at it from there.
        bool open_back = portal;
        for (const std::uint32_t index :
             world.collider_registry().entity_collider_indices(identity.net_id)) {
            const ColliderInstance& collider =
                world.collider_registry().instances()[index];
            open_back = open_back &&
                (!collider.enabled ||
                 collider.purpose_flags == KernelColliderPurpose_Trigger);
        }
        std::vector<NetId> now;
        std::vector<NetId> touching;
        std::vector<NetId> from_behind;
        for (const std::uint32_t index :
             world.collider_registry().entity_collider_indices(identity.net_id)) {
            const ColliderInstance& collider =
                world.collider_registry().instances()[index];
            if (!collider.enabled ||
                collider.collider_template_id != volume.collider_template_id ||
                collider.purpose_flags != KernelColliderPurpose_Trigger) {
                continue;
            }
            physics::OverlapRequest request{};
            request.shape.type = physics::CollisionShapeType::kBox;
            request.shape.half_extents = collider.half_extents;
            request.position = collider.world_center;
            request.rotation = collider.world_rotation;
            // The body an actor walks with, not its hit volume: an actor is in
            // the volume when it stands in it.
            request.filter.collision_mask =
                physics::collision_layer_bit(physics::CollisionLayer::kActorMovement);
            request.filter.object_kind_mask =
                1u << static_cast<std::uint32_t>(
                    physics::CollisionObjectKind::kActorMovement);
            request.filter.ignored_entity_net_id = identity.net_id;
            for (const physics::CollisionHit& hit :
                 engine.physics_world_->overlap_all(request)) {
                const NetId actor = hit.identity.entity_net_id;
                if (open_back) {
                    touching.push_back(actor);
                    const bool behind =
                        std::binary_search(
                            volume.touching.begin(), volume.touching.end(), actor)
                        ? std::binary_search(
                              volume.from_behind.begin(), volume.from_behind.end(), actor)
                        : came_from_behind(view.get<Transform>(entity), actor);
                    if (behind) {
                        from_behind.push_back(actor);
                        continue;
                    }
                }
                if (qualifies(volume, portal, hit)) {
                    now.push_back(actor);
                }
            }
        }
        const auto sort_unique = [](std::vector<NetId>* ids) {
            std::sort(ids->begin(), ids->end());
            ids->erase(std::unique(ids->begin(), ids->end()), ids->end());
        };
        sort_unique(&now);
        sort_unique(&touching);
        sort_unique(&from_behind);
        volume.touching = std::move(touching);
        volume.from_behind = std::move(from_behind);

        const auto add = [&](TriggerEventType type,
                             NetId actor,
                             const std::optional<CompiledActionGraphBinding>& binding) {
            if (binding.has_value()) {
                facts.push_back(OverlapFact{
                    type, identity.net_id, actor, identity.owner_peer, &*binding});
            }
        };
        // Leaving, whether it walked out or stopped qualifying. One that no
        // longer exists runs nothing: there is no one to run it on.
        for (const NetId actor : volume.inside) {
            if (!std::binary_search(now.begin(), now.end(), actor) &&
                world.find_entity(actor).has_value()) {
                add(TriggerEventType::kExit, actor, volume.on_exit);
            }
        }
        for (const NetId actor : now) {
            add(std::binary_search(volume.inside.begin(), volume.inside.end(), actor)
                    ? TriggerEventType::kOverlap
                    : TriggerEventType::kEnter,
                actor,
                std::binary_search(volume.inside.begin(), volume.inside.end(), actor)
                    ? volume.on_overlap
                    : volume.on_enter);
        }
        volume.inside = std::move(now);
    }
    // Exits first, so a graph that hands something back on the way out runs
    // before one that takes it on the way in; then by volume and actor.
    const auto order = [](TriggerEventType type) {
        return type == TriggerEventType::kExit ? 0
            : type == TriggerEventType::kEnter ? 1
                                               : 2;
    };
    std::stable_sort(
        facts.begin(),
        facts.end(),
        [&order](const OverlapFact& lhs, const OverlapFact& rhs) {
            if (order(lhs.type) != order(rhs.type)) {
                return order(lhs.type) < order(rhs.type);
            }
            return lhs.subject != rhs.subject
                ? lhs.subject < rhs.subject
                : lhs.actor < rhs.actor;
        });

    std::vector<ActionGraphQueuedTrigger> queued_triggers;
    queued_triggers.reserve(facts.size());
    for (const OverlapFact& fact : facts) {
        const std::optional<entt::entity> subject = world.find_entity(fact.subject);
        const std::optional<entt::entity> actor = world.find_entity(fact.actor);
        if (!subject.has_value() || !actor.has_value() ||
            !registry.all_of<Transform>(*subject) ||
            !registry.all_of<Transform, NetworkIdentity>(*actor)) {
            continue;
        }
        const glm::vec3 actor_position = registry.get<Transform>(*actor).position;
        glm::vec3 direction = normalized_direction_or_zero(
            actor_position - registry.get<Transform>(*subject).position);
        if (direction == glm::vec3{0.0f}) {
            direction = glm::vec3{1.0f, 0.0f, 0.0f};
        }
        if (engine.next_action_graph_sequence_ == 0u) {
            engine.next_action_graph_sequence_ = 1u;
        }
        const std::uint32_t sequence = engine.next_action_graph_sequence_++;
        const TriggerEvent event{
            fact.type,
            fact.subject,
            fact.actor,
            fact.actor,
            actor_position,
            direction,
            std::nullopt,
        };
        const ActionExecutionProvenance provenance{
            action_trigger_request_id(
                engine.tick_loop_.current_tick(),
                fact.type,
                fact.subject,
                fact.actor,
                sequence),
            0u,
            engine.tick_loop_.current_tick(),
            fact.actor,
            fact.owner_peer,
            0u,
            ActionAuthoritySource::kAuthoritativeSimulation,
            registry.get<NetworkIdentity>(*actor).owner_peer,
        };
        queued_triggers.push_back(ActionGraphQueuedTrigger{
            *fact.binding,
            fact.subject,
            event,
            provenance,
            sequence,
        });
    }
    if (queued_triggers.empty()) {
        return;
    }
    std::vector<ActionGraphCommandBatch> command_batches;
    if (!dispatch_action_graph_triggers(
            &queued_triggers, &command_batches, nullptr)) {
        return;
    }
    for (const ActionGraphCommandBatch& batch : command_batches) {
        (void)execute_action_graph_commands(
            engine,
            engine.world_,
            &engine.damage_pipeline_,
            engine.entity_templates_,
            batch,
            server_time_us);
    }
}

bool EntityLifecycleSystem::destroy_entity(
    KernelEngine& engine,
    NetId net_id,
    std::uint32_t reason) const {
    return destroy_entity_with_context(
        engine, net_id, reason, 0u, 0u, nullptr);
}

bool EntityLifecycleSystem::destroy_aimed_pickup(
    KernelEngine& engine,
    NetId net_id,
    NetId picker_net_id) const {
    return destroy_entity_with_context(
        engine, net_id, KernelDespawnReason_AimedPickup, picker_net_id, 0u, nullptr);
}

namespace {

// Whether cleanup -- expiry or eviction -- runs a member's on_destroy_entity
// graph, by its population group's rule. No group, or no rule, does not.
bool cleanup_runs_on_destroy(
    const KernelEngine& engine,
    std::uint32_t population_group_id) {
    if (population_group_id == 0u) {
        return false;
    }
    const auto rule = std::find_if(
        engine.prop_population_rules().begin(),
        engine.prop_population_rules().end(),
        [population_group_id](const KernelPropPopulationRuleDefinition& candidate) {
            return candidate.population_group_id == population_group_id;
        });
    return rule != engine.prop_population_rules().end() &&
        rule->cleanup_runs_on_destroy != 0u;
}

}  // namespace

void EntityLifecycleSystem::update_entity_lifetimes(
    KernelEngine& engine) const {
    struct Expiry {
        NetId net_id = 0;
        bool actor = false;
        std::uint32_t population_group_id = 0;
        bool operator<(const Expiry& other) const { return net_id < other.net_id; }
    };
    std::vector<Expiry> expired;
    entt::registry& registry = engine.world_.registry();
    auto view = registry.view<NetworkIdentity, EntityLifetime>();
    for (const entt::entity entity : view) {
        EntityLifetime& lifetime = view.get<EntityLifetime>(entity);
        if (lifetime.remaining_ticks == 0u) {
            continue;
        }
        --lifetime.remaining_ticks;
        if (lifetime.remaining_ticks == 0u) {
            const EntityKind* kind = registry.try_get<EntityKind>(entity);
            const PropLifecycle* lifecycle = registry.try_get<PropLifecycle>(entity);
            expired.push_back(Expiry{
                view.get<NetworkIdentity>(entity).net_id,
                kind != nullptr && kind->type == EntityType::kActor,
                lifecycle == nullptr ? 0u : lifecycle->population_group_id,
            });
        }
    }
    std::sort(expired.begin(), expired.end());
    for (const Expiry& expiry : expired) {
        // Lifecycle expiry is resource cleanup and bypasses gameplay
        // on_destroy_entity graphs, unless a prop's group opts in (a building
        // that throws its occupants clear as it folds away). The catalog keeps
        // such a graph from spawning into any group, so this cannot cascade.
        //
        // An actor goes as Destroyed: the client reads that, for an actor, as
        // a kill -- a splat where it stood and its model gone at once, as for
        // an enemy killed -- which is what a summon running out should look
        // like. A prop goes as Expired, because the client reads a prop
        // Destroyed as broken and shatters it.
        (void)destroy_entity_with_context(
            engine,
            expiry.net_id,
            expiry.actor ? KernelDespawnReason_Destroyed : KernelDespawnReason_Expired,
            0u,
            0u,
            nullptr,
            !expiry.actor && cleanup_runs_on_destroy(engine, expiry.population_group_id));
    }
}

void EntityLifecycleSystem::reclaim_fallen_entities(
    KernelEngine& engine,
    std::uint64_t server_time_us,
    std::vector<ConfirmedDamage>* health_depleted) const {
    entt::registry& registry = engine.world_.registry();
    const std::uint32_t tick = engine.tick_loop_.current_tick();
    std::vector<ConfirmedDamage> deaths;
    std::vector<std::pair<NetId, std::uint32_t>> props;
    std::vector<NetId> actors;
    auto view = registry.view<NetworkIdentity, EntityKind, Transform>();
    for (const entt::entity entity : view) {
        const glm::vec3& position = view.get<Transform>(entity).position;
        // Written so a NaN height fails it: a position that is not a number
        // has left the map as surely as one below it.
        if (position.y >= engine.fall_death_height()) {
            continue;
        }
        // A carried prop is where its carrier is, and goes down with it: the
        // carrier's death drops it, and it is judged on its own after that.
        if (registry.all_of<CarriedBy>(entity)) {
            continue;
        }
        const NetId net_id = view.get<NetworkIdentity>(entity).net_id;
        const EntityType type = view.get<EntityKind>(entity).type;
        if (type == EntityType::kProp) {
            const PropLifecycle* lifecycle =
                registry.try_get<PropLifecycle>(entity);
            props.emplace_back(
                net_id,
                lifecycle == nullptr ? 0u : lifecycle->population_group_id);
            continue;
        }
        if (type != EntityType::kActor) {
            continue;
        }
        Health* health = registry.try_get<Health>(entity);
        if (health == nullptr || health->max_hp == 0u) {
            // Nothing to kill, so nothing to revive either -- except a player,
            // whose net id its session is anchored on.
            if (!registry.all_of<PlayerTag>(entity)) {
                actors.push_back(net_id);
            }
            continue;
        }
        // Already dead: a dormant corpse keeps falling until its revive moves
        // it, and must not die again on every tick of the way.
        if (health->hp == 0u) {
            continue;
        }
        // The void ignores invulnerability and shelter alike: nothing that
        // left the map may stay alive below it.
        const std::uint16_t hp_before = health->hp;
        health->hp = 0u;
        engine.events_.push_back(KernelEvent{
            KernelEventType_HealthChanged,
            tick,
            net_id,
            0u,
            0u,
            server_time_us,
            server_time_us,
            -static_cast<std::int32_t>(hp_before),
        });
        ConfirmedDamage death{};
        death.server_tick = tick;
        death.target_net_id = net_id;
        death.damage = hp_before;
        death.hit_time_us = server_time_us;
        death.hit_position = position;
        deaths.push_back(death);
    }
    std::sort(
        deaths.begin(),
        deaths.end(),
        [](const ConfirmedDamage& left, const ConfirmedDamage& right) {
            return left.target_net_id < right.target_net_id;
        });
    health_depleted->insert(
        health_depleted->end(), deaths.begin(), deaths.end());
    std::sort(props.begin(), props.end());
    for (const auto& [net_id, population_group_id] : props) {
        // Cleanup, not a kill: the same rule as a prop that ran out of
        // lifetime, so a bottle lost off the edge does not burst down there.
        (void)destroy_entity_with_context(
            engine,
            net_id,
            KernelDespawnReason_Expired,
            0u,
            0u,
            nullptr,
            cleanup_runs_on_destroy(engine, population_group_id));
    }
    std::sort(actors.begin(), actors.end());
    for (const NetId net_id : actors) {
        (void)destroy_entity(engine, net_id, KernelDespawnReason_Destroyed);
    }
}

void EntityLifecycleSystem::enforce_prop_population_limit(
    KernelEngine& engine,
    std::uint32_t population_group_id,
    NetId spawned_net_id) const {
    const auto rule = std::find_if(
        engine.prop_population_rules_.begin(),
        engine.prop_population_rules_.end(),
        [population_group_id](
            const KernelPropPopulationRuleDefinition& candidate) {
            return candidate.population_group_id == population_group_id;
        });
    if (rule == engine.prop_population_rules_.end()) {
        return;
    }
    // The member just spawned counts towards the cap but is never the one
    // evicted: whoever put it down wants it, and a low-importance newcomer
    // would otherwise remove itself on the tick it appeared. Of the rest, the
    // lowest importance goes first and the oldest within it.
    std::size_t alive = 0;
    std::vector<std::tuple<std::uint8_t, std::uint32_t, NetId>> candidates;
    auto view = engine.world_.registry().view<NetworkIdentity, PropLifecycle>();
    for (const entt::entity entity : view) {
        const PropLifecycle& lifecycle = view.get<PropLifecycle>(entity);
        if (lifecycle.population_group_id != population_group_id) {
            continue;
        }
        ++alive;
        const NetId net_id = view.get<NetworkIdentity>(entity).net_id;
        if (net_id == spawned_net_id) {
            continue;
        }
        candidates.emplace_back(
            lifecycle.importance,
            lifecycle.spawn_tick,
            net_id);
    }
    std::sort(candidates.begin(), candidates.end());
    std::size_t next = 0;
    while (alive > rule->max_alive && next < candidates.size()) {
        const NetId evicted = std::get<2>(candidates[next]);
        ++next;
        --alive;
        // Capacity eviction is resource cleanup and bypasses gameplay
        // on_destroy_entity graphs to prevent spawn cascades, unless the group
        // opts in -- which the catalog allows only when no member's graph
        // spawns into any group, so there is no cascade to prevent.
        (void)destroy_entity_with_context(
            engine,
            evicted,
            KernelDespawnReason_CapacityEvicted,
            0u,
            0u,
            nullptr,
            rule->cleanup_runs_on_destroy != 0u);
    }
}

void EntityLifecycleSystem::process_health_depleted(
    KernelEngine& engine,
    const std::vector<ConfirmedDamage>& health_depleted,
    std::uint64_t server_time_us) const {
    std::vector<ActionGraphQueuedTrigger> queued_triggers;
    queued_triggers.reserve(health_depleted.size());
    for (const ConfirmedDamage& damage : health_depleted) {
        const std::optional<entt::entity> subject =
            engine.world_.find_entity(damage.target_net_id);
        if (!subject.has_value() ||
            !engine.world_.registry().all_of<
                NetworkIdentity,
                OnHealthDepletedTriggerTag,
                ActionGraphHealthDepletedBinding>(*subject)) {
            continue;
        }
        const NetworkIdentity& identity =
            engine.world_.registry().get<NetworkIdentity>(*subject);
        const ActionGraphHealthDepletedBinding& binding =
            engine.world_.registry().get<ActionGraphHealthDepletedBinding>(*subject);
        const TriggerEvent event{
            TriggerEventType::kHealthDepleted,
            damage.target_net_id,
            damage.source_net_id,
            0u,
            damage.hit_position,
            glm::vec3{0.0f},
            std::nullopt,
        };
        const ActionExecutionProvenance provenance{
            action_trigger_request_id(
                engine.tick_loop_.current_tick(),
                TriggerEventType::kHealthDepleted,
                damage.target_net_id,
                damage.source_net_id,
                damage.sequence_id),
            0u,
            engine.tick_loop_.current_tick(),
            damage.source_net_id,
            identity.owner_peer,
            damage.source_code,
            ActionAuthoritySource::kAuthoritativeSimulation,
        };
        queued_triggers.push_back(ActionGraphQueuedTrigger{
            binding.binding,
            damage.target_net_id,
            event,
            provenance,
            damage.sequence_id,
        });
    }

    std::vector<ActionGraphCommandBatch> command_batches;
    if (!dispatch_action_graph_triggers(
            &queued_triggers, &command_batches, nullptr)) {
        return;
    }
    for (const ActionGraphCommandBatch& batch : command_batches) {
        (void)execute_action_graph_commands(
            engine,
            engine.world_,
            &engine.damage_pipeline_,
            engine.entity_templates_,
            batch,
            server_time_us);
    }
}

bool EntityLifecycleSystem::stays_dormant_on_death(
    const entt::registry& registry,
    entt::entity entity) {
    const DeathBehavior* behavior = registry.try_get<DeathBehavior>(entity);
    const DeathPolicy policy =
        behavior == nullptr ? DeathPolicy::kDefault : behavior->policy;
    if (policy == DeathPolicy::kDefault) {
        return registry.all_of<PlayerTag>(entity);
    }
    return policy == DeathPolicy::kDormant;
}

void EntityLifecycleSystem::enter_death_state(
    KernelEngine& engine,
    const std::vector<ConfirmedDamage>& health_depleted) const {
    entt::registry& registry = engine.world_.registry();
    for (const ConfirmedDamage& damage : health_depleted) {
        const std::optional<entt::entity> entity =
            engine.world_.find_entity(damage.target_net_id);
        // An on_health_depleted graph ran first and may have healed it.
        if (!entity.has_value() || !registry.all_of<Health>(*entity) ||
            registry.get<Health>(*entity).hp != 0u) {
            continue;
        }
        engine.push_event(
            KernelEventType_EntityDied,
            damage.target_net_id,
            damage.source_peer,
            damage.source_net_id);
        // A hit scheduled against this life -- a lock-on missile still in
        // flight -- must not land on the next one, however soon a revive
        // comes. Dropping it here, at the death, means no respawn delay has to
        // be tuned against the longest flight.
        engine.damage_pipeline_.cancel_pending_for_target(damage.target_net_id);
        // What it had in its hands falls where it was held. The dead make no
        // requests, so left carried it would stay out of everyone's reach
        // until a revive -- or for good, with none to come.
        ItemGameplaySystem{}.drop_carried_props(engine, damage.target_net_id);
        // A corpse holds still. The knockback and the stagger that killed it
        // would otherwise carry it on, and a dormant one keeps both into its
        // next life. Status effects run out on their own: their removal fires
        // on_expire graphs, which is the revive's business, not the death's.
        registry.remove<ImpulseLockout, LeapLockout, ChargeLockout>(*entity);
        clear_stagger(engine.world_, *entity);
        if (Velocity* velocity = registry.try_get<Velocity>(*entity)) {
            velocity->linear.x = 0.0f;
            velocity->linear.z = 0.0f;
        }
    }
}

void EntityLifecycleSystem::destroy_dead_entities(
    KernelEngine& engine,
    const std::vector<ConfirmedDamage>& health_depleted) const {
    std::vector<NetId> dead_entities;
    auto view = engine.world_.registry().view<NetworkIdentity, Health>();
    for (const entt::entity entity : view) {
        const Health& health = view.get<Health>(entity);
        if (health.max_hp > 0u && health.hp == 0u &&
            !stays_dormant_on_death(engine.world_.registry(), entity)) {
            dead_entities.push_back(view.get<NetworkIdentity>(entity).net_id);
        }
    }
    std::sort(dead_entities.begin(), dead_entities.end());
    for (const NetId net_id : dead_entities) {
        const auto cause = std::find_if(
            health_depleted.begin(),
            health_depleted.end(),
            [net_id](const ConfirmedDamage& damage) {
                return damage.target_net_id == net_id;
            });
        const NetId instigator = cause == health_depleted.end()
            ? 0u
            : cause->source_net_id;
        const std::uint8_t source_code = cause == health_depleted.end()
            ? 0u
            : cause->source_code;
        const glm::vec3* position = cause == health_depleted.end()
            ? nullptr
            : &cause->hit_position;
        (void)destroy_entity_with_context(
            engine,
            net_id,
            KernelDespawnReason_Destroyed,
            instigator,
            source_code,
            position);
    }
}

bool EntityLifecycleSystem::destroy_entity_with_context(
    KernelEngine& engine,
    NetId net_id,
    std::uint32_t reason,
    NetId instigator,
    std::uint8_t source_code,
    const glm::vec3* event_position,
    bool execute_destroy_graph) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) || net_id == 0) {
        return false;
    }
    std::uint16_t entity_type = 0;
    std::uint16_t actor_type = 0;
    const std::optional<entt::entity> entity = engine.world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    // Whoever is inside comes out first, while the building still stands: the
    // way out is looked for around it, and its on_destroy graph -- which runs
    // only after it is gone -- finds them outside, free to be hit and knocked
    // away. Done here rather than by whoever asked for the destroy, so no
    // despawn reason (expiry and eviction included) can leave an occupant shut
    // inside a building that no longer exists.
    std::vector<NetId> occupants;
    for (const auto [occupant, identity, sheltered] :
         engine.world_.registry().view<NetworkIdentity, Sheltered>().each()) {
        (void)occupant;
        if (sheltered.shelter_net_id == net_id) {
            occupants.push_back(identity.net_id);
        }
    }
    std::sort(occupants.begin(), occupants.end());
    for (const NetId occupant : occupants) {
        (void)EntityStateSystem{}.set_shelter(engine, occupant, 0u);
    }
    // A portal takes its exit with it, for the same reason: whatever the
    // portal's going looks like on a client, the exit's looks the same.
    if (const PortalLink* link =
            engine.world_.registry().try_get<PortalLink>(*entity);
        link != nullptr && link->exit_net_id != 0u) {
        const NetId exit_net_id = link->exit_net_id;
        if (engine.world_.find_entity(exit_net_id).has_value()) {
            (void)destroy_entity_with_context(
                engine,
                exit_net_id,
                reason,
                instigator,
                source_code,
                nullptr,
                execute_destroy_graph);
        }
    }
    glm::vec3 position = event_position == nullptr
        ? glm::vec3{0.0f}
        : *event_position;
    if (engine.world_.registry().all_of<Transform>(*entity) &&
        event_position == nullptr) {
        position = engine.world_.registry().get<Transform>(*entity).position;
    }
    glm::vec3 direction{0.0f};
    if (instigator != 0u && engine.world_.registry().all_of<Transform>(*entity)) {
        const std::optional<entt::entity> instigator_entity =
            engine.world_.find_entity(instigator);
        if (instigator_entity.has_value() &&
            engine.world_.registry().all_of<Transform>(*instigator_entity)) {
            const glm::vec3 offset =
                engine.world_.registry().get<Transform>(*entity).position -
                engine.world_.registry().get<Transform>(*instigator_entity).position;
            if (glm::length(offset) > 0.0001f) {
                direction = glm::normalize(offset);
            }
        }
    }
    // Nobody did it -- expiry, eviction, a server-side removal -- so there is
    // no away-from-the-attacker to report. Straight up stands in, rather than
    // a zero vector that would refuse every spawn_projectile in the graph: a
    // building's on_destroy blast has to go off however the building went.
    if (direction == glm::vec3{0.0f}) {
        direction = glm::vec3{0.0f, 1.0f, 0.0f};
    }
    PeerId owner_peer = 0u;
    if (engine.world_.registry().all_of<NetworkIdentity>(*entity)) {
        owner_peer =
            engine.world_.registry().get<NetworkIdentity>(*entity).owner_peer;
    }
    if (engine.world_.registry().all_of<EntityKind>(*entity)) {
        const EntityKind& kind = engine.world_.registry().get<EntityKind>(*entity);
        entity_type = static_cast<std::uint16_t>(kind.type);
        actor_type = static_cast<std::uint16_t>(kind.actor_type);
    }
    KernelItemInstanceId world_item_id = 0u;
    if (engine.world_.registry().all_of<ItemInstanceRef>(*entity)) {
        const KernelItemInstanceId candidate =
            engine.world_.registry().get<ItemInstanceRef>(*entity)
                .item_instance_id;
        const ItemInstanceRecord* item = engine.item_store_.find_item(candidate);
        if (item != nullptr && !item->terminal &&
            item->residency.kind == KernelItemResidency_World &&
            item->residency.prop_entity_id == net_id) {
            world_item_id = candidate;
        }
    }
    std::vector<ActionGraphQueuedTrigger> queued_triggers;
    if (execute_destroy_graph &&
        engine.world_.registry().all_of<
            OnDestroyEntityTriggerTag,
            ActionGraphDestroyEntityBinding>(*entity)) {
        const ActionGraphDestroyEntityBinding& binding =
            engine.world_.registry().get<ActionGraphDestroyEntityBinding>(*entity);
        queued_triggers.push_back(ActionGraphQueuedTrigger{
            binding.binding,
            net_id,
            TriggerEvent{
                TriggerEventType::kDestroyEntity,
                net_id,
                instigator,
                0u,
                position,
                direction,
                std::nullopt,
            },
            ActionExecutionProvenance{
                action_trigger_request_id(
                    engine.tick_loop_.current_tick(),
                    TriggerEventType::kDestroyEntity,
                    net_id,
                    instigator,
                    reason),
                0u,
                engine.tick_loop_.current_tick(),
                instigator,
                owner_peer,
                source_code,
                ActionAuthoritySource::kAuthoritativeSimulation,
            },
            reason,
        });
    }
    if (engine.physics_world_ != nullptr) {
        engine.physics_world_->remove_character(net_id);
    }
    if (!engine.world_.destroy(net_id)) {
        return false;
    }
    if (world_item_id != 0u) {
        (void)engine.item_store_.terminate(world_item_id);
    }
    // What it owned goes with it: a camp's stock vanishes with the camp (D7).
    // Its occupants are already out, and the next inventory flush tells
    // their clients the container is closed.
    for (const KernelInventoryContainerId container_id :
         engine.item_store_.containers_for_owner(net_id)) {
        (void)engine.item_store_.destroy_container(container_id);
        engine.synced_weapon_revisions_.erase(container_id);
    }
    engine.pending_first_physics_actors_.erase(net_id);
    engine.vision_configs_.erase(net_id);
    engine.vision_states_.erase(net_id);
    // Only an aimed pickup names who did it on the wire: every client flies
    // the prop to that actor's hand.
    const NetId despawn_instigator =
        reason == KernelDespawnReason_AimedPickup ? instigator : 0u;
    if (engine.config_.mode == KernelMode_ListenServer &&
        engine.listen_server_transport_ != nullptr) {
        engine.send_entity_despawn(
            kLocalListenPeerId, net_id, reason, despawn_instigator);
    }
    for (KernelEngine::PeerSession& session : engine.peer_sessions_) {
        if (session.relevant_entities.erase(net_id) > 0) {
            engine.send_entity_despawn(
                session.peer, net_id, reason, despawn_instigator);
        }
    }
    engine.push_event(KernelEventType_EntityDestroyed, net_id, 0, reason);
    engine.lifecycle_events_.push_back(KernelEntityLifecycleEvent{
        lifecycle_type_for_despawn_reason(reason),
        engine.tick_loop_.current_tick(),
        net_id,
        reason,
        entity_type,
        actor_type,
        0,
        despawn_instigator,
    });
    std::vector<ActionGraphCommandBatch> command_batches;
    if (dispatch_action_graph_triggers(
            &queued_triggers, &command_batches, nullptr)) {
        for (const ActionGraphCommandBatch& batch : command_batches) {
            (void)execute_action_graph_commands(
                engine,
                engine.world_,
                &engine.damage_pipeline_,
                engine.entity_templates_,
                batch,
                engine.current_server_time_us());
        }
    }
    engine.publish_snapshot();
    return true;
}

bool EntityStateSystem::set_actor_template(
    KernelEngine& engine,
    NetId net_id,
    std::uint32_t actor_template_id) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) || net_id == 0 ||
        actor_template_id == 0u ||
        find_actor_template(engine.actor_templates_, actor_template_id) == nullptr) {
        return false;
    }
    const std::optional<entt::entity> entity = engine.world_.find_entity(net_id);
    if (!entity.has_value() ||
        !engine.world_.registry().all_of<EntityKind>(*entity) ||
        engine.world_.registry().get<EntityKind>(*entity).type != EntityType::kActor) {
        return false;
    }
    engine.world_.registry().emplace_or_replace<ActorTemplateRef>(
        *entity,
        actor_template_id);
    const KernelEntityTemplateDefinition* authored_entity_template = nullptr;
    for (const KernelEntityTemplateDefinition& candidate :
         engine.entity_templates_) {
        if (candidate.entity_type == KernelEntityType_Actor &&
            candidate.actor_template_id == actor_template_id) {
            authored_entity_template = &candidate;
            break;
        }
    }
    if (authored_entity_template != nullptr) {
        MovementState& movement =
            engine.world_.registry().get_or_emplace<MovementState>(*entity);
        movement.controller_type = static_cast<MovementState::ControllerType>(
            authored_entity_template->movement.controller_type);
        movement.movement_collider_template_id =
            authored_entity_template->movement.movement_collider_template_id;
        movement.gravity =
            from_kernel_vec3(authored_entity_template->movement.gravity);
        movement.max_slope_degrees =
            authored_entity_template->movement.max_slope_degrees;
        movement.step_height = authored_entity_template->movement.step_height;
        movement.ground_probe_distance =
            authored_entity_template->movement.ground_probe_distance;
        movement.ground_snap_distance =
            authored_entity_template->movement.ground_snap_distance;
        movement.movement_collision_mask =
            authored_entity_template->movement.movement_collision_mask;
        movement.hover_height_meters =
            authored_entity_template->movement.hover_height_meters;
        movement.hover_vertical_speed_meters_per_second =
            authored_entity_template->movement
                .hover_vertical_speed_meters_per_second;
        movement.locomotion_owns_height =
            authored_entity_template->skeleton.body_follow_speed > 0.0f;
        // A player is spawned bare and only ever gets its template here, so
        // anything per-template that combat reads has to be applied here too.
        apply_stagger_profile(
            engine.world_, *entity, *authored_entity_template);
        apply_knockdown_profile(
            engine.world_, *entity, *authored_entity_template);
        movement.ground_state = MovementState::GroundState::kAirborne;
        movement.has_last_queried_position = false;
        // Respawn moves the body without the controller; its remembered anchor
        // belongs to the old position.
        movement.has_controller_height = false;
        movement.landed_this_tick = false;
        if (engine.physics_world_ != nullptr) {
            engine.physics_world_->remove_character(net_id);
        }
    }
    engine.materialize_entity_collider(net_id);
    if (engine.config_.mode == KernelMode_ListenServer &&
        engine.listen_server_transport_ != nullptr &&
        engine.local_listen_session_.relevant_entities.find(net_id) !=
            engine.local_listen_session_.relevant_entities.end()) {
        engine.send_entity_template_update(
            kLocalListenPeerId,
            net_id,
            actor_template_id);
    }
    if (is_server_mode(engine.config_.mode)) {
        for (const KernelEngine::PeerSession& session : engine.peer_sessions_) {
            if (session.welcomed &&
                session.relevant_entities.find(net_id) !=
                    session.relevant_entities.end()) {
                engine.send_entity_template_update(
                    session.peer,
                    net_id,
                    actor_template_id);
            }
        }
    }
    engine.rebuild_render_states();
    return true;
}

bool EntityStateSystem::set_transform(
    KernelEngine& engine,
    NetId net_id,
    const KernelVec3& position,
    const KernelQuat& rotation,
    bool tell_clients) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode)) {
        return false;
    }
    const std::optional<entt::entity> entity = engine.world_.find_entity(net_id);
    if (!entity.has_value() ||
        !engine.world_.registry().all_of<Transform>(*entity)) {
        return false;
    }
    Transform& transform = engine.world_.registry().get<Transform>(*entity);
    const glm::vec3 previous_position = transform.position;
    transform.position = from_kernel_vec3(position);
    transform.rotation = from_kernel_quat(rotation);
    // An authoritative teleport is the one mover the character controller does
    // not perform itself, so its remembered vertical anchor now describes the
    // position the entity just left. Drop it and let the next step re-resolve.
    // Only if it moved: the AI re-aims an agent every tick by writing back the
    // position it read with a new rotation, and dropping the anchor for that
    // seated a legged rig's capsule at its body height -- buried, and stalled
    // against its own depenetration a few metres into a route.
    if (transform.position != previous_position &&
        engine.world_.registry().all_of<MovementState>(*entity)) {
        engine.world_.registry().get<MovementState>(*entity)
            .has_controller_height = false;
    }
    // Clients otherwise blend across the jump -- a slide across the map for an
    // interval -- and keep replaying a knockback anchor from before it.
    if (tell_clients && transform.position != previous_position &&
        engine.world_.registry().all_of<EntityKind>(*entity) &&
        engine.world_.registry().get<EntityKind>(*entity).type ==
            EntityType::kActor) {
        engine.queue_actor_teleport(net_id, KERNEL_ACTOR_TELEPORT_CODE_PLACED, 0u);
    }
    // This entity's colliders, not every collider in the world. The AI enqueues
    // one of these per agent per tick to re-aim it, and the full sweep is
    // O(every collider), so the pair used to cost agents times colliders.
    engine.sync_entity_colliders_from_world(net_id);
    if (engine.world_.registry().all_of<EntityKind>(*entity) &&
        engine.world_.registry().get<EntityKind>(*entity).type == EntityType::kProp) {
        engine.queue_prop_state_change(net_id);
    }
    return true;
}

namespace {

// How far a building's hit volumes reach from its origin across the ground: the
// footprint an occupant has to be set down clear of.
float shelter_footprint_radius(const World& world, NetId shelter_net_id) {
    float radius = 0.0f;
    for (const ColliderInstance& collider : world.collider_registry().instances()) {
        if (collider.entity_net_id != shelter_net_id ||
            (collider.purpose_flags & KernelColliderPurpose_Hit) == 0u) {
            continue;
        }
        const float reach =
            collider.shape_type == ColliderShapeType::kAabb ||
                collider.shape_type == ColliderShapeType::kOrientedBox
            ? std::sqrt(
                  collider.half_extents.x * collider.half_extents.x +
                  collider.half_extents.z * collider.half_extents.z)
            : collider.radius;
        const glm::vec3 offset = collider.local_center;
        radius = std::max(
            radius,
            reach + std::sqrt(offset.x * offset.x + offset.z * offset.z));
    }
    return radius;
}

}  // namespace

bool EntityStateSystem::start_leap(
    KernelEngine& engine,
    NetId net_id,
    const KernelVec3& destination,
    std::uint32_t airtime_ticks,
    std::uint32_t fall_ticks,
    float apex_meters) const {
    // How far above and below the destination the ground under it is looked
    // for: the caller names a spot near a target's feet, not a floor height.
    constexpr float kLeapGroundProbeMeters = 4.0f;
    // One step cannot be told apart from its own arming tick, which is the
    // one tick a landing does not release on.
    if (airtime_ticks < 2u || airtime_ticks > KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) {
        return false;
    }
    if (fall_ticks > 0u &&
        (airtime_ticks < fall_ticks || airtime_ticks - fall_ticks < 2u ||
         !std::isfinite(apex_meters) || !(apex_meters > 0.0f))) {
        return false;
    }
    glm::vec3 to = from_kernel_vec3(destination);
    if (!std::isfinite(to.x) || !std::isfinite(to.y) || !std::isfinite(to.z)) {
        return false;
    }
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (!entity.has_value() ||
        !registry.all_of<EntityKind, Transform, Velocity, MovementState>(*entity) ||
        registry.get<EntityKind>(*entity).type != EntityType::kActor ||
        // An AI move. A player's flight would need its own prediction.
        registry.all_of<PlayerTag>(*entity) ||
        registry.any_of<Sheltered, Riding>(*entity) ||
        registry.any_of<LeapLockout, ChargeLockout>(*entity) ||
        registry.all_of<HeldInSuspension>(*entity) ||
        active_suspension(world, *entity) != nullptr ||
        // Downed by a status (paralysis): it does not move itself.
        status_blocks_movement(world, *entity)) {
        return false;
    }
    if (const Health* health = registry.try_get<Health>(*entity);
        health != nullptr && health->max_hp > 0u && health->hp == 0u) {
        return false;
    }
    // A knockback in flight or the recovery after it: the actor is not its
    // own to move.
    if (const ImpulseLockout* lockout = registry.try_get<ImpulseLockout>(*entity);
        lockout != nullptr && engine.current_tick() < lockout->until_tick) {
        return false;
    }
    MovementState& movement = registry.get<MovementState>(*entity);
    if (movement.controller_type != MovementState::ControllerType::kCharacter ||
        movement.ground_state != MovementState::GroundState::kGrounded ||
        !(movement.gravity.y < 0.0f)) {
        return false;
    }
    const Transform& transform = registry.get<Transform>(*entity);
    const float probe_from = to.y + kLeapGroundProbeMeters;
    const std::optional<float> ground = ground_height_below(
        world,
        net_id,
        glm::vec3{to.x, probe_from, to.z},
        transform.rotation,
        2.0f * kLeapGroundProbeMeters,
        true);
    // A probe that starts inside something -- under a roof, in a building --
    // hits it at once, and that is not a floor to land on.
    if (!ground.has_value() || *ground >= probe_from - 0.01f) {
        return false;
    }
    to.y = *ground;
    const std::uint32_t tick = engine.current_tick();
    const LeapArc arc = leap_arc(
        transform.position,
        to,
        airtime_ticks,
        fall_ticks,
        apex_meters,
        movement.gravity.y,
        engine.fixed_delta_seconds());
    // A launch that does not rise on its first step -- a drop off a ledge
    // given too little airtime -- is caught by the ground it stands on and
    // slides off along it instead of flying the arc it was solved for.
    if (arc.launch.y + arc.gravity_y * engine.fixed_delta_seconds() <= 0.0f) {
        return false;
    }
    // An arc through a wall -- a target up a cliff it stands at the foot of --
    // loses its horizontal speed on the first step and goes straight up.
    if (!leap_arc_clear(
            world, net_id, transform.position, to, arc, transform.rotation,
            airtime_ticks, engine.fixed_delta_seconds())) {
        return false;
    }
    registry.get<Velocity>(*entity).linear = arc.launch;
    // Commands drain ahead of movement, so this tick's step is the flight's
    // first and step N lands on tick + N - 1. Two past that for the ceiling,
    // as apply_pull leaves: landing releases it anyway.
    registry.emplace_or_replace<LeapLockout>(
        *entity,
        LeapLockout{
            tick + airtime_ticks - 1u, tick + airtime_ticks + 1u, tick, to.y,
            arc.gravity_y, arc.fall_gravity_y, tick + arc.rise_ticks - 1u});
    movement.ground_state = MovementState::GroundState::kAirborne;
    movement.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
    movement.supporting_entity_net_id = 0u;
    movement.supporting_collider_id = 0u;
    movement.has_controller_height = false;
    // The floor queued is where it stands, not where it lands: the flush
    // reads a leap's landing height off the lockout, and if a knockback ends
    // the leap later this same tick, the queue keeps this first floor -- the
    // ground the knockback struck it on.
    engine.queue_actor_impulse(net_id, transform.position.y);
    return true;
}

bool EntityStateSystem::mount(
    KernelEngine& engine,
    NetId rider_net_id,
    NetId mount_net_id,
    std::uint32_t thrown_recovery_ticks) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) ||
        rider_net_id == 0u || mount_net_id == 0u || rider_net_id == mount_net_id ||
        thrown_recovery_ticks > KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS) {
        return false;
    }
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::uint32_t tick = engine.current_tick();
    // What both have to be: an agent that is its own to move.
    const auto free_agent = [&](std::optional<entt::entity> entity) {
        if (!entity.has_value() ||
            !registry.all_of<EntityKind, Transform, Velocity, MovementState>(*entity) ||
            registry.get<EntityKind>(*entity).type != EntityType::kActor ||
            registry.all_of<PlayerTag>(*entity) ||
            registry.any_of<Sheltered, Riding, LeapLockout, ChargeLockout,
                            HeldInSuspension>(*entity) ||
            active_suspension(world, *entity) != nullptr ||
            is_staggered(world, *entity, tick) || is_slipping(world, *entity)) {
            return false;
        }
        const Health* health = registry.try_get<Health>(*entity);
        const ImpulseLockout* lockout = registry.try_get<ImpulseLockout>(*entity);
        return !(health != nullptr && health->max_hp > 0u && health->hp == 0u) &&
            !(lockout != nullptr && tick < lockout->until_tick);
    };
    const std::optional<entt::entity> rider = world.find_entity(rider_net_id);
    const std::optional<entt::entity> mount = world.find_entity(mount_net_id);
    if (!free_agent(rider) || !free_agent(mount) || !seat_of(engine, *mount).has_value()) {
        return false;
    }
    for (const auto [other, carried, seated] :
         registry.view<CarriedBy, Riding>().each()) {
        (void)other;
        (void)seated;
        if (carried.carrier_entity_id == mount_net_id ||
            carried.carrier_entity_id == rider_net_id) {
            return false;
        }
    }
    registry.emplace_or_replace<CarriedBy>(*rider, CarriedBy{mount_net_id});
    Riding& riding =
        registry.emplace_or_replace<Riding>(*rider, Riding{thrown_recovery_ticks});
    for (const ColliderInstance& collider : world.collider_registry().instances()) {
        if (collider.entity_net_id == mount_net_id &&
            (collider.purpose_flags & KernelColliderPurpose_Movement) != 0u) {
            riding.mount_radius = std::max(riding.mount_radius, collider.radius);
        }
    }
    clear_stagger(world, *rider);
    engine.queue_prop_state_change(rider_net_id);
    settle_riders(engine);
    return true;
}

std::optional<glm::vec3> EntityStateSystem::seat_of(
    const KernelEngine& engine, entt::entity mount) const {
    const EntityTemplateRef* template_ref =
        engine.world_.registry().try_get<EntityTemplateRef>(mount);
    const KernelEntityTemplateDefinition* entity_template = template_ref == nullptr
        ? nullptr
        : find_entity_template(
              engine.entity_templates_, template_ref->entity_template_id);
    if (entity_template == nullptr || entity_template->has_seat == 0u) {
        return std::nullopt;
    }
    return from_kernel_vec3(entity_template->seat_offset);
}

void EntityStateSystem::settle_riders(KernelEngine& engine) const {
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::uint32_t tick = engine.current_tick();
    std::vector<std::pair<NetId, entt::entity>> riders;
    for (const auto [entity, identity, riding] :
         registry.view<NetworkIdentity, Riding>().each()) {
        (void)riding;
        riders.emplace_back(identity.net_id, entity);
    }
    std::sort(riders.begin(), riders.end());
    for (const auto& [rider_net_id, rider] : riders) {
        Riding& riding = registry.get<Riding>(rider);
        Transform& transform = registry.get<Transform>(rider);
        Velocity& velocity = registry.get<Velocity>(rider);
        MovementState& movement = registry.get<MovementState>(rider);
        const NetId mount_net_id = registry.get<CarriedBy>(rider).carrier_entity_id;
        const std::optional<entt::entity> mount = world.find_entity(mount_net_id);
        const std::optional<glm::vec3> seat =
            mount.has_value() ? seat_of(engine, *mount) : std::nullopt;
        const auto dead = [&registry](entt::entity entity) {
            const Health* health = registry.try_get<Health>(entity);
            return health != nullptr && health->max_hp > 0u && health->hp == 0u;
        };
        if (seat.has_value()) {
            const Transform& carrier = registry.get<Transform>(*mount);
            riding.mount_position = carrier.position;
            riding.mount_rotation = carrier.rotation;
            transform.position = carrier.position + carrier.rotation * *seat;
            transform.rotation = carrier.rotation;
            velocity.linear = registry.get<Velocity>(*mount).linear;
            movement.ground_state = MovementState::GroundState::kGrounded;
            movement.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
            movement.supporting_entity_net_id = mount_net_id;
            movement.supporting_collider_id = 0u;
            // Nothing its own steps remembered holds up here.
            movement.has_controller_height = false;
            movement.has_last_queried_position = false;
            movement.has_idle_anchor = false;
            if (!dead(rider) && !dead(*mount) && !is_staggered(world, *mount, tick) &&
                !is_slipping(world, *mount)) {
                engine.sync_entity_colliders_from_world(rider_net_id);
                continue;
            }
        }
        // Thrown. Beside the mount, not behind it, where a long one's own body
        // still is; at the mount's feet when nothing round it is clear.
        const std::uint32_t recovery_ticks = riding.thrown_recovery_ticks;
        const glm::vec3 center = riding.mount_position;
        const glm::vec3 side = riding.mount_rotation * glm::vec3{0.0f, 0.0f, 1.0f};
        const float footprint = riding.mount_radius;
        registry.remove<Riding, CarriedBy>(rider);
        if (mount.has_value()) {
            engine.sync_entity_colliders_from_world(mount_net_id);
        }
        if (!dead(rider)) {
            transform.position =
                find_clear_standing_spot(world, rider_net_id, center, footprint, side)
                    .value_or(center);
            if (recovery_ticks != 0u) {
                ImpulseLockout down{tick + 1u + recovery_ticks, tick, /*recovering=*/true};
                down.from_mount = true;
                registry.emplace_or_replace<ImpulseLockout>(rider, down);
            }
        }
        velocity.linear = glm::vec3{0.0f};
        movement.supporting_entity_net_id = 0u;
        engine.sync_entity_colliders_from_world(rider_net_id);
        engine.queue_prop_state_change(rider_net_id);
    }
}

bool EntityStateSystem::start_charge(
    KernelEngine& engine,
    NetId net_id,
    const KernelVec3& direction,
    float speed_meters_per_second,
    std::uint32_t duration_ticks,
    std::uint8_t weapon_id) const {
    if (duration_ticks < 1u || duration_ticks > KERNEL_MAX_IMPULSE_LOCKOUT_TICKS ||
        !std::isfinite(speed_meters_per_second) || !(speed_meters_per_second > 0.0f)) {
        return false;
    }
    glm::vec3 heading{direction.x, 0.0f, direction.z};
    if (!std::isfinite(heading.x) || !std::isfinite(heading.z) ||
        glm::dot(heading, heading) <= 0.000001f) {
        return false;
    }
    heading = glm::normalize(heading);
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (!entity.has_value() ||
        !registry.all_of<EntityKind, Transform, Velocity, MovementState>(*entity) ||
        registry.get<EntityKind>(*entity).type != EntityType::kActor ||
        // An AI move, as a leap is: a player's would need its own prediction.
        registry.all_of<PlayerTag>(*entity) ||
        registry.any_of<Sheltered, Riding>(*entity) ||
        registry.any_of<LeapLockout, ChargeLockout>(*entity) ||
        registry.all_of<HeldInSuspension>(*entity) ||
        active_suspension(world, *entity) != nullptr ||
        // Downed by a status (paralysis): it does not move itself.
        status_blocks_movement(world, *entity)) {
        return false;
    }
    if (const Health* health = registry.try_get<Health>(*entity);
        health != nullptr && health->max_hp > 0u && health->hp == 0u) {
        return false;
    }
    const std::uint32_t tick = engine.current_tick();
    if (const ImpulseLockout* lockout = registry.try_get<ImpulseLockout>(*entity);
        lockout != nullptr && tick < lockout->until_tick) {
        return false;
    }
    if (is_staggered(world, *entity, tick)) {
        return false;
    }
    const MovementState& movement = registry.get<MovementState>(*entity);
    if (movement.controller_type != MovementState::ControllerType::kCharacter ||
        movement.ground_state != MovementState::GroundState::kGrounded) {
        return false;
    }
    // The contact is a melee weapon the actor carries: its cone, its shot
    // template's damage, stagger and impact graph.
    const WeaponTuning* tuning = registry.try_get<WeaponTuning>(*entity);
    if (tuning == nullptr || !tuning->configured[weapon_id] ||
        tuning->definitions[weapon_id].mode != WeaponFireMode::kMelee ||
        !(tuning->definitions[weapon_id].melee_range > 0.0f)) {
        return false;
    }
    const glm::vec3 velocity = heading * speed_meters_per_second;
    Velocity& current = registry.get<Velocity>(*entity);
    current.linear.x = velocity.x;
    current.linear.z = velocity.z;
    // Commands drain ahead of movement, so this tick's step is the run's
    // first and step N is on tick + N - 1.
    registry.emplace_or_replace<ChargeLockout>(
        *entity,
        ChargeLockout{velocity, tick + duration_ticks - 1u, tick, weapon_id, tick, {}});
    return true;
}

bool EntityStateSystem::set_shelter(
    KernelEngine& engine,
    NetId net_id,
    NetId shelter_net_id) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) || net_id == 0u) {
        return false;
    }
    // Out of the building it is in. A lambda rather than a free function so it
    // shares this system's access to the engine.
    const auto leave_shelter = [&engine, net_id](entt::entity entity) {
        World& world = engine.world_;
        entt::registry& registry = world.registry();
        const Sheltered sheltered = registry.get<Sheltered>(entity);
        glm::vec3 exit = sheltered.entry_position;
        if (const std::optional<entt::entity> shelter =
                world.find_entity(sheltered.shelter_net_id);
            shelter.has_value() && registry.all_of<Transform>(*shelter)) {
            const glm::vec3 center = registry.get<Transform>(*shelter).position;
            if (const std::optional<glm::vec3> spot = find_clear_standing_spot(
                    world,
                    net_id,
                    center,
                    shelter_footprint_radius(world, sheltered.shelter_net_id),
                    sheltered.entry_position - center)) {
                exit = *spot;
            }
        }
        // Out first, mask second. The other way round, the building is solid to
        // the actor while it still stands inside it, and the next step pushes it
        // out along whichever axis is shortest.
        registry.get<Transform>(entity).position = exit;
        if (Velocity* velocity = registry.try_get<Velocity>(entity)) {
            velocity->linear = glm::vec3{0.0f};
        }
        MovementState& movement = registry.get<MovementState>(entity);
        movement.has_controller_height = false;
        engine.sync_entity_colliders_from_world(net_id);
        movement.movement_collision_mask = sheltered.previous_movement_collision_mask;
        registry.remove<Sheltered>(entity);
        engine.push_event(
            KernelEventType_ShelterChanged,
            net_id,
            registry.get<NetworkIdentity>(entity).owner_peer,
            0u,
            sheltered.shelter_net_id);
    };
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (!entity.has_value() ||
        !registry.all_of<NetworkIdentity, EntityKind, Transform, MovementState>(
            *entity) ||
        registry.get<EntityKind>(*entity).type != EntityType::kActor) {
        return false;
    }
    if (const Sheltered* current = registry.try_get<Sheltered>(*entity)) {
        if (shelter_net_id == 0u) {
            leave_shelter(*entity);
            return true;
        }
        // Already in this one is nothing to do; in another, it has to come
        // out of that one first.
        return current->shelter_net_id == shelter_net_id;
    }
    if (shelter_net_id == 0u) {
        return false;
    }

    // Who may go in. The dead do not; neither does an actor in the middle of
    // a knockback, whose flight the authority is still steering.
    if (const Health* health = registry.try_get<Health>(*entity);
        health != nullptr && health->max_hp > 0u && health->hp == 0u) {
        return false;
    }
    if (const ImpulseLockout* lockout = registry.try_get<ImpulseLockout>(*entity);
        lockout != nullptr && engine.current_tick() < lockout->until_tick) {
        return false;
    }
    // Nor one in the middle of a leap or a charge, for the same reason.
    if (registry.any_of<LeapLockout, ChargeLockout>(*entity)) {
        return false;
    }
    // Nor one held in a status suspension, for the same reason.
    if (registry.all_of<HeldInSuspension>(*entity)) {
        return false;
    }
    const std::optional<entt::entity> shelter = world.find_entity(shelter_net_id);
    if (!shelter.has_value() ||
        !registry.all_of<EntityKind, Transform>(*shelter) ||
        registry.get<EntityKind>(*shelter).type != EntityType::kProp) {
        return false;
    }
    std::uint32_t capacity = KERNEL_SHELTER_CAPACITY;
    if (registry.all_of<EntityTemplateRef>(*shelter)) {
        const KernelEntityTemplateDefinition* building_template =
            find_entity_template(
                engine.entity_templates_,
                registry.get<EntityTemplateRef>(*shelter).entity_template_id);
        if (building_template != nullptr &&
            building_template->shelter_capacity != 0u) {
            capacity = building_template->shelter_capacity;
        }
    }
    // Seats are bits, capacity is at most KERNEL_MAX_SHELTER_CAPACITY (64).
    std::uint64_t taken_seats = 0u;
    for (const auto [occupant, sheltered] : registry.view<Sheltered>().each()) {
        (void)occupant;
        if (sheltered.shelter_net_id == shelter_net_id &&
            sheltered.seat < KERNEL_MAX_SHELTER_CAPACITY) {
            taken_seats |= std::uint64_t{1} << sheltered.seat;
        }
    }
    std::uint32_t seat = 0u;
    while (seat < capacity && (taken_seats & (std::uint64_t{1} << seat)) != 0u) {
        ++seat;
    }
    if (seat >= capacity) {
        return false;
    }

    Transform& transform = registry.get<Transform>(*entity);
    MovementState& movement = registry.get<MovementState>(*entity);
    // What it carries stays outside, where it stood.
    ItemGameplaySystem{}.drop_carried_props(engine, net_id, transform.position);
    registry.emplace_or_replace<Sheltered>(
        *entity,
        Sheltered{
            shelter_net_id,
            transform.position,
            movement.movement_collision_mask,
            static_cast<std::uint8_t>(seat)});
    // Mask first, move second, for the reverse of leave_shelter's reason: the
    // building must already have stopped blocking the actor when it arrives
    // inside, or the next step pushes it straight back out.
    movement.movement_collision_mask = KERNEL_MOVEMENT_LAYER_TERRAIN;
    transform.position = registry.get<Transform>(*shelter).position;
    movement.has_controller_height = false;
    if (Velocity* velocity = registry.try_get<Velocity>(*entity)) {
        velocity->linear = glm::vec3{0.0f};
    }
    clear_stagger(world, *entity);
    engine.sync_entity_colliders_from_world(net_id);
    engine.push_event(
        KernelEventType_ShelterChanged,
        net_id,
        registry.get<NetworkIdentity>(*entity).owner_peer,
        shelter_net_id,
        0u);
    return true;
}

// A portal sending an actor through (ABI 103): the actor arrives at the destination as if it
// had stood there all along -- nothing it was doing comes with it.
void EntityStateSystem::send_through_portal(
    KernelEngine& engine,
    NetId portal_net_id,
    NetId target_net_id) const {
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::optional<entt::entity> portal = world.find_entity(portal_net_id);
    const std::optional<entt::entity> target = world.find_entity(target_net_id);
    if (!portal.has_value() || !target.has_value() ||
        !registry.all_of<PortalLink>(*portal) ||
        !registry.all_of<EntityKind, Transform>(*target) ||
        registry.get<EntityKind>(*target).type != EntityType::kActor) {
        return;
    }
    const Health* health = registry.try_get<Health>(*target);
    if ((health != nullptr && health->max_hp != 0u && health->hp == 0u) ||
        registry.any_of<Sheltered, PortalBlocked>(*target)) {
        return;
    }
    const PortalLink link = registry.get<PortalLink>(*portal);
    // What it carries stays at the portal, as it stays outside a building.
    ItemGameplaySystem{}.drop_carried_props(
        engine, target_net_id, registry.get<Transform>(*target).position);
    // A level forward is the way it faces on arrival; straight down has no
    // heading, so it keeps its own.
    const glm::vec3 level{link.forward.x, 0.0f, link.forward.z};
    const KernelQuat rotation = glm::dot(level, level) > 0.000001f
        ? yaw_rotation_from_direction(level)
        : [&registry, &target]() {
              const glm::quat& own = registry.get<Transform>(*target).rotation;
              return KernelQuat{own.x, own.y, own.z, own.w};
          }();
    (void)set_transform(
        engine, target_net_id, to_kernel_vec3(link.destination), rotation);
    // So clients turn the arrival's camera and cut its interpolation here.
    const EntityTemplateRef* portal_template =
        registry.try_get<EntityTemplateRef>(*portal);
    engine.queue_actor_teleport(
        target_net_id,
        portal_template == nullptr ? 0u : portal_template->entity_template_id,
        portal_net_id);
    // The same reset a revive gives: nothing it was doing comes with it.
    registry.remove<ImpulseLockout, LeapLockout, ChargeLockout>(*target);
    clear_stagger(world, *target);
    if (Velocity* velocity = registry.try_get<Velocity>(*target)) {
        velocity->linear = glm::vec3{0.0f};
    }
    const std::uint32_t now = engine.current_tick();
    if (link.arrival_grace_ticks != 0u) {
        registry.emplace_or_replace<PortalArrivalGrace>(
            *target, PortalArrivalGrace{now + link.arrival_grace_ticks});
    }
    if (link.arrival_immunity_ticks != 0u) {
        DamageImmunity& immunity =
            registry.get_or_emplace<DamageImmunity>(*target, DamageImmunity{0u});
        immunity.until_tick =
            std::max(immunity.until_tick, now + link.arrival_immunity_ticks);
    }
}

void EntityStateSystem::teleport(
    KernelEngine& engine,
    NetId target_net_id,
    const glm::vec3& direction,
    float distance) const {
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::optional<entt::entity> target = world.find_entity(target_net_id);
    if (engine.physics_world_ == nullptr || !target.has_value() ||
        !registry.all_of<EntityKind, Transform>(*target) ||
        registry.get<EntityKind>(*target).type != EntityType::kActor ||
        registry.all_of<Sheltered>(*target)) {
        return;
    }
    const Health* health = registry.try_get<Health>(*target);
    if (health != nullptr && health->max_hp != 0u && health->hp == 0u) {
        return;
    }
    glm::vec3 destination{0.0f};
    if (!movement_solver::teleport_destination(
            *engine.physics_world_, world, target_net_id, direction, distance,
            &destination)) {
        return;
    }
    const glm::quat& own = registry.get<Transform>(*target).rotation;
    (void)set_transform(
        engine, target_net_id, to_kernel_vec3(destination),
        KernelQuat{own.x, own.y, own.z, own.w});
    // Not a portal (template zero): clients cut interpolation, nothing more.
    engine.queue_actor_teleport(target_net_id, 0u, 0u);
    if (Velocity* velocity = registry.try_get<Velocity>(*target)) {
        velocity->linear = glm::vec3{0.0f};
    }
}

bool EntityStateSystem::revive(
    KernelEngine& engine,
    NetId net_id,
    float lift_meters,
    std::uint32_t invulnerable_ticks) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) || net_id == 0 ||
        !std::isfinite(lift_meters) || lift_meters < 0.0f) {
        return false;
    }
    World& world = engine.world_;
    entt::registry& registry = world.registry();
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (!entity.has_value() || !registry.all_of<Health, Transform>(*entity)) {
        return false;
    }
    Health& health = registry.get<Health>(*entity);
    if (health.max_hp == 0u || health.hp != 0u) {
        return false;
    }

    // Whatever the death left on it. enter_death_state already cleared the
    // first two; a revive does not assume nothing re-armed them since.
    registry.remove<ImpulseLockout, LeapLockout, ChargeLockout>(*entity);
    clear_stagger(world, *entity);
    if (Velocity* velocity = registry.try_get<Velocity>(*entity)) {
        velocity->linear = glm::vec3{0.0f};
    }
    // Status effects ran on while it lay dead. They are dropped rather than
    // expired: on_expire is an effect running its course, and these did not.
    if (StatusEffectState* status = registry.try_get<StatusEffectState>(*entity);
        status != nullptr && !status->active.empty()) {
        for (const ActiveStatusEffect& active : status->active) {
            engine.queue_status_effect_presentation(
                net_id,
                active.status_effect_id,
                active.instance_id,
                KernelRemoteActionPresentationEventType_StatusRemoved,
                active.stack_count);
        }
        status->active.clear();
        status->speed_modifiers.clear();
        recompute_speed(world, *entity);
        advance_status_revision(*status);
        engine.publish_status_effect_state(net_id);
    }

    health.hp = health.max_hp;
    if (invulnerable_ticks != 0u) {
        registry.emplace_or_replace<DamageImmunity>(
            *entity,
            DamageImmunity{engine.current_tick() + invulnerable_ticks});
    } else {
        registry.remove<DamageImmunity>(*entity);
    }

    Transform& transform = registry.get<Transform>(*entity);
    transform.position.y += available_lift(
        world, net_id, transform.position, transform.rotation, lift_meters);
    // The same reset set_actor_template gives a respawn: the controller did not
    // make this move, so nothing it remembers about the old spot still holds.
    if (MovementState* movement = registry.try_get<MovementState>(*entity)) {
        movement->ground_state = MovementState::GroundState::kAirborne;
        movement->has_last_queried_position = false;
        movement->has_controller_height = false;
        movement->landed_this_tick = false;
    }
    if (engine.physics_world_ != nullptr) {
        engine.physics_world_->remove_character(net_id);
    }
    // Also what turns its colliders back on: they were disabled at hp 0.
    engine.sync_entity_colliders_from_world(net_id);
    return true;
}

bool EntityStateSystem::set_velocity(
    KernelEngine& engine,
    NetId net_id,
    const KernelVec3& velocity) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode)) {
        return false;
    }
    const std::optional<entt::entity> entity = engine.world_.find_entity(net_id);
    if (!entity.has_value() ||
        !engine.world_.registry().all_of<Velocity>(*entity)) {
        return false;
    }
    // The gate lives here rather than in each AI controller on purpose: every
    // controller writes velocity every tick, so a knockback that is not
    // refused at this one seam is erased by whichever controller is next to
    // ship, and the next author has to rediscover the rule.
    const ImpulseLockout* lockout =
        engine.world_.registry().try_get<ImpulseLockout>(*entity);
    if (lockout != nullptr && engine.current_tick() < lockout->until_tick) {
        return false;
    }
    // So is a leap, whose landing is solved from the velocity it was given,
    // and a charge, whose run is the authority's to hold.
    if (engine.world_.registry().any_of<LeapLockout, ChargeLockout>(*entity)) {
        return false;
    }
    // A status suspension is the authority's to steer in the same way.
    if (active_suspension(engine.world_, *entity) != nullptr) {
        return false;
    }
    engine.world_.registry().get<Velocity>(*entity).linear =
        from_kernel_vec3(velocity);
    if (engine.world_.registry().all_of<EntityKind>(*entity) &&
        engine.world_.registry().get<EntityKind>(*entity).type == EntityType::kProp) {
        engine.queue_prop_state_change(net_id);
    }
    return true;
}

bool EntityStateSystem::set_state(
    KernelEngine& engine,
    NetId net_id,
    std::uint16_t animation_state,
    std::uint32_t visual_flags) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode)) {
        return false;
    }
    const std::optional<entt::entity> entity = engine.world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    ReplicationState& replication =
        engine.world_.registry().get_or_emplace<ReplicationState>(*entity);
    replication.animation_state = animation_state;
    replication.visual_flags = visual_flags;
    return true;
}

bool MovementSystem::submit_player_input(
    KernelEngine& engine,
    NetId net_id,
    const KernelPlayerInput& input) const {
    if (!engine.running_ || !is_server_mode(engine.config_.mode) || net_id == 0) {
        return false;
    }
    const std::optional<entt::entity> entity = engine.world_.find_entity(net_id);
    if (!entity.has_value() ||
        !engine.world_.registry().all_of<NetworkIdentity, Transform, WeaponState, Hitbox>(
            *entity)) {
        return false;
    }

    engine.pending_inputs_.push_back(QueuedInput{
        0,
        input,
        engine.tick_loop_.current_tick(),
        engine.current_server_time_us(),
        true,
        net_id,
    });
    return true;
}

}  // namespace network_example
