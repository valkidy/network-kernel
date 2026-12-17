#include "game_server/src/spawner_director.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <spdlog/spdlog.h>

#include "kernel/src/kernel_api_internal.h"

namespace network_example::game_server {
namespace {

constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};
constexpr std::size_t kInitialQueriedEntities = 64;
constexpr std::size_t kMaxQueriedEntities = 8192;

// An authored offset, turned by the carrier's rotation and placed where the
// carrier is standing. Written out rather than pulled from glm because this is
// the only rotation game_server does, and the identity case -- every carrier
// placed unrotated today -- has to cost nothing.
KernelVec3 carrier_world_point(
    const KernelServerEntityState& carrier,
    const KernelVec3& local) {
    const float x = carrier.rotation.x;
    const float y = carrier.rotation.y;
    const float z = carrier.rotation.z;
    const float w = carrier.rotation.w;
    // v + 2 * cross(q.xyz, cross(q.xyz, v) + w * v)
    const float tx = 2.0f * (y * local.z - z * local.y);
    const float ty = 2.0f * (z * local.x - x * local.z);
    const float tz = 2.0f * (x * local.y - y * local.x);
    return KernelVec3{
        carrier.position.x + local.x + w * tx + (y * tz - z * ty),
        carrier.position.y + local.y + w * ty + (z * tx - x * tz),
        carrier.position.z + local.z + w * tz + (x * ty - y * tx),
    };
}

// Whether the kernel still knows this net id at all. Deliberately not a check
// on `valid`: an entity created this tick is not valid until physics finalises
// it, so a ceiling that treated "not yet valid" as "dead" would let a nest put
// out a fresh wave on the tick after every wave, forever. The query returns
// false only when the entity is gone, which is the question being asked.
bool entity_alive(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    return Kernel_ServerGetEntityState(kernel, net_id, &state);
}

// The server's rate, which every tick count in the catalog is written at.
constexpr float kServerTicksPerSecond = 30.0f;

// A wave's composition drawn into one template id per unit, in the order they
// leave: every unit of the first entry, then the second's, and so on.
std::vector<std::uint32_t> drawn_template_ids(
    const std::vector<SpawnCompositionEntry>& composition,
    std::uint32_t count,
    std::uint64_t* random_state) {
    const std::vector<std::uint32_t> drawn =
        draw_spawn_composition(composition, count, random_state);
    std::vector<std::uint32_t> template_ids;
    for (std::size_t entry = 0; entry < drawn.size(); ++entry) {
        template_ids.insert(
            template_ids.end(), drawn[entry], composition[entry].entity_template_id);
    }
    return template_ids;
}

}  // namespace

std::uint32_t spawner_crossing_ticks(
    const SpawnerEntryExit& door,
    const SpawnerUnitBody* body,
    std::uint32_t hold_ticks,
    std::uint32_t fallback_ticks) {
    if (body == nullptr || !(body->move_speed_meters_per_second > 0.0f)) {
        return hold_ticks + fallback_ticks;
    }
    // The plane is through the carrier's origin, square to the walk, so how
    // far behind it a unit starts is the start's distance along the walk to
    // the origin. A door that starts in front of its plane (the nest's, at the
    // origin itself) still has a body's radius to clear.
    const float walk_x = door.exit.x - door.start.x;
    const float walk_z = door.exit.z - door.start.z;
    const float walk = std::sqrt(walk_x * walk_x + walk_z * walk_z);
    const float behind = walk > 0.0001f
        ? std::max(0.0f, -(door.start.x * walk_x + door.start.z * walk_z) / walk)
        : 0.0f;
    const float seconds =
        (behind + body->radius_meters) / body->move_speed_meters_per_second;
    return hold_ticks +
        static_cast<std::uint32_t>(std::ceil(seconds * kServerTicksPerSecond)) + 1u;
}

KernelVec3 spawner_member_exit(const SpawnerEntryExit& door, std::uint32_t member) {
    if (member == 0u) {
        return door.exit;
    }
    // Sideways is horizontal and square to the walk; a door authored with no
    // horizontal run has no sideways, and takes the carrier's z.
    float side_x = -(door.exit.z - door.start.z);
    float side_z = door.exit.x - door.start.x;
    const float length = std::sqrt(side_x * side_x + side_z * side_z);
    if (length > 0.0001f) {
        side_x /= length;
        side_z /= length;
    } else {
        side_x = 0.0f;
        side_z = 1.0f;
    }
    // 1, 2, 3, 4, ... -> +1, -1, +2, -2, ...
    const float rank = static_cast<float>((member + 1u) / 2u);
    const float sign = (member % 2u) == 1u ? 1.0f : -1.0f;
    const float offset = sign * rank * kSpawnerExitSpacingMeters;
    return KernelVec3{
        door.exit.x + side_x * offset,
        door.exit.y,
        door.exit.z + side_z * offset};
}

std::uint32_t spawner_free_exit_slot(const std::vector<std::uint32_t>& held) {
    std::uint32_t slot = 0;
    while (std::find(held.begin(), held.end(), slot) != held.end()) {
        ++slot;
    }
    return slot;
}

KernelQuat choose_carrier_door_rotation(
    const SpawnerConfig& spawner,
    const KernelVec3& at,
    std::uint32_t turns,
    const std::function<bool(const KernelVec3& start, const KernelVec3& exit)>& walkable) {
    if (!spawner.entry.authored || spawner.entry.exits.empty() || turns == 0u) {
        return kIdentityRotation;
    }
    const std::uint32_t slots = std::max(
        1u, spawner.max_live_agents != 0u ? spawner.max_live_agents : spawner.count_max);
    const auto door_count = static_cast<std::uint32_t>(spawner.entry.exits.size());
    KernelServerEntityState carrier{};
    carrier.position = at;
    KernelQuat best = kIdentityRotation;
    std::uint32_t best_open = 0;
    for (std::uint32_t turn = 0; turn < turns; ++turn) {
        const float half = 3.14159265358979f * static_cast<float>(turn) / static_cast<float>(turns);
        carrier.rotation = KernelQuat{0.0f, std::sin(half), 0.0f, std::cos(half)};
        std::uint32_t open = 0;
        for (std::uint32_t slot = 0; slot < slots; ++slot) {
            const SpawnerEntryExit& door = spawner.entry.exits[slot % door_count];
            if (walkable(
                    carrier_world_point(carrier, door.start),
                    carrier_world_point(carrier, spawner_member_exit(door, slot / door_count)))) {
                ++open;
            }
        }
        if (open > best_open) {
            best_open = open;
            best = carrier.rotation;
        }
        if (open == slots) break;
    }
    return best;
}

std::string validate_spawner_config(const SpawnerConfig& spawner) {
    if (spawner.trigger == SpawnerTrigger::kOnRequest) {
        // A door and nothing else: who comes out is the requester's.
        if (!spawner.entry.authored) {
            return "spawner trigger on_request requires an entry";
        }
        if (spawner.first_wave_delay_ticks == 0u) {
            return "spawner trigger on_request requires first_wave_delay_ticks: "
                   "the open door is the warning";
        }
    } else {
        const std::string composition_error = validate_spawn_composition(
            spawner.composition, spawner.count_min, spawner.count_max);
        if (!composition_error.empty()) {
            return "spawner " + composition_error;
        }
        if (spawner.radius <= 0.0f) {
            return "spawner radius must be positive";
        }
        if (spawner.interval_ticks == 0u) {
            return "spawner interval must be at least one tick";
        }
    }
    if (spawner.trigger == SpawnerTrigger::kOnAlert &&
        spawner.first_wave_delay_ticks != 0u) {
        return "spawner first_wave_delay_ticks does not apply to on_alert";
    }
    // A ceiling below the smallest wave can never be satisfied, so the spawner
    // would fire once and then be permanently blocked -- which reads as a nest
    // that stopped working rather than as a misconfiguration.
    if (spawner.max_live_agents != 0u &&
        spawner.max_live_agents < spawner.count_max) {
        return "spawner ceiling is below the largest wave it would draw";
    }
    if (!std::isfinite(spawner.offset.x) || !std::isfinite(spawner.offset.y) ||
        !std::isfinite(spawner.offset.z)) {
        return "spawner offset must be finite";
    }
    if (spawner.trigger == SpawnerTrigger::kOnAlert) {
        // A call for help arrives where the fight is, not through a door: the
        // walk-out holds a unit for the walk, which is the wrong moment to be
        // holding it.
        if (spawner.entry.authored) {
            return "spawner trigger on_alert cannot have an entry";
        }
        // Unbounded calls with no ceiling of its own leave only the shared
        // reinforce budget between one carrier and the whole of it.
        if (spawner.calls_per_alert == 0u && spawner.max_live_agents == 0u) {
            return "spawner with unbounded calls_per_alert requires "
                   "max_live_agents";
        }
    }
    if (spawner.entry.authored) {
        if (spawner.entry.exits.empty()) {
            return "spawner entry requires at least one exit";
        }
        if (spawner.entry.max_ticks == 0u) {
            return "spawner entry max_ticks must be at least one tick";
        }
        // Zero is the kernel's "engine default", which here means the carrier
        // goes on blocking the unit it just put inside itself: it would stand in
        // the doorway until the timeout and then be released where it started.
        // An entry that cannot be walked is a misconfiguration, not a style.
        if (spawner.entry.movement_collision_mask == 0u) {
            return "spawner entry movement_collision_mask must name the layers "
                   "that still block a unit on its way out";
        }
        if ((spawner.entry.movement_collision_mask &
             ~static_cast<std::uint32_t>(KERNEL_MOVEMENT_MASK_SUPPORTED)) != 0u) {
            return "spawner entry movement_collision_mask names a movement "
                   "layer the kernel does not have";
        }
    }
    return {};
}

SpawnerDirector::SpawnerDirector(
    std::vector<SpawnerCarrierConfig> carriers,
    std::uint32_t reinforce_max_live_agents,
    std::vector<SpawnerUnitBody> unit_bodies)
    : carriers_(std::move(carriers)),
      unit_bodies_(std::move(unit_bodies)),
      reinforce_max_live_agents_(reinforce_max_live_agents) {
    for (const SpawnerCarrierConfig& carrier : carriers_) {
        // A caller is found by its own alert signal, never by query: walking
        // every actor each tick to find the few that might call would cost the
        // whole population for nothing.
        if (carrier.spawner.trigger != SpawnerTrigger::kInterval) {
            continue;
        }
        if (std::find(
                queried_entity_types_.begin(),
                queried_entity_types_.end(),
                carrier.entity_type) == queried_entity_types_.end()) {
            queried_entity_types_.push_back(carrier.entity_type);
        }
    }
}

SpawnerTrigger SpawnerDirector::trigger_of(const Instance& instance) const {
    const SpawnerCarrierConfig* carrier = carrier_for(instance.entity_template_id);
    return carrier == nullptr ? SpawnerTrigger::kInterval
                              : carrier->spawner.trigger;
}

bool SpawnerDirector::is_alert_carrier(std::uint32_t entity_template_id) const {
    const SpawnerCarrierConfig* carrier = carrier_for(entity_template_id);
    return carrier != nullptr &&
        carrier->spawner.trigger == SpawnerTrigger::kOnAlert;
}

const SpawnerUnitBody* SpawnerDirector::body_of(
    std::uint32_t entity_template_id) const {
    const auto found = std::find_if(
        unit_bodies_.begin(),
        unit_bodies_.end(),
        [entity_template_id](const SpawnerUnitBody& body) {
            return body.entity_template_id == entity_template_id;
        });
    return found == unit_bodies_.end() ? nullptr : &*found;
}

const SpawnerCarrierConfig* SpawnerDirector::carrier_for(
    std::uint32_t entity_template_id) const {
    const auto found = std::find_if(
        carriers_.begin(),
        carriers_.end(),
        [entity_template_id](const SpawnerCarrierConfig& candidate) {
            return candidate.entity_template_id == entity_template_id;
        });
    return found == carriers_.end() ? nullptr : &*found;
}

void SpawnerDirector::tick(
    KernelHandle* kernel,
    const std::vector<AlertSignal>& alerts,
    AgentBudget* agent_budget) {
    if (kernel == nullptr || carriers_.empty()) {
        return;
    }
    // Requested doors first: each has stood open as a warning for seconds
    // already, and a door that closes empty after that reads as a bug. Then
    // clocks before callers: when the server is nearly full, a call for help
    // is the first thing to give way.
    tick_requested_carriers(kernel, agent_budget);
    tick_interval_carriers(kernel, agent_budget);
    tick_alert_carriers(kernel, alerts, agent_budget);
}

void SpawnerDirector::tick_interval_carriers(
    KernelHandle* kernel, AgentBudget* agent_budget) {
    if (queried_entity_types_.empty()) {
        return;
    }
    // Discover carriers. Only the entity types some carrier actually uses are
    // queried, so a catalog with no spawners does no work at all and one with
    // only nests never walks the actor list.
    std::vector<std::uint32_t> live_carriers;
    for (const std::uint16_t entity_type : queried_entity_types_) {
        if (query_buffer_.size() < kInitialQueriedEntities) {
            query_buffer_.resize(kInitialQueriedEntities);
        }
        while (true) {
            for (KernelServerEntityState& state : query_buffer_) {
                state.struct_size = sizeof(KernelServerEntityState);
            }
            const std::uint32_t count = Kernel_ServerQueryEntities(
                kernel,
                entity_type,
                query_buffer_.data(),
                static_cast<std::uint32_t>(query_buffer_.size()));
            // The query reports what it wrote, never what it had, so a full
            // buffer is indistinguishable from a truncated one.
            if (count >= query_buffer_.size() &&
                query_buffer_.size() < kMaxQueriedEntities) {
                query_buffer_.resize(query_buffer_.size() * 2);
                continue;
            }
            for (std::uint32_t index = 0; index < count; ++index) {
                const KernelServerEntityState& state = query_buffer_[index];
                // Clocks only. A caller of the same entity type turns up in
                // this query too, and an instance made here would start it on
                // an interval countdown -- holding its first call back by a
                // whole interval. Callers are made by the alert pass.
                const SpawnerCarrierConfig* found =
                    carrier_for(state.entity_template_id);
                if (state.valid == 0u || found == nullptr ||
                    found->spawner.trigger != SpawnerTrigger::kInterval ||
                    !bounds_.contains(state.position.x)) {
                    continue;
                }
                live_carriers.push_back(state.net_id);
                const auto existing = std::find_if(
                    instances_.begin(),
                    instances_.end(),
                    [&state](const Instance& instance) {
                        return instance.carrier_net_id == state.net_id;
                    });
                if (existing != instances_.end()) {
                    continue;
                }
                Instance instance;
                instance.carrier_net_id = state.net_id;
                instance.entity_template_id = state.entity_template_id;
                // Staggered by one interval rather than firing the tick it is
                // discovered, so a nest does not empty itself the instant it
                // appears -- or by first_wave_delay_ticks, where it says.
                const SpawnerConfig& discovered = found->spawner;
                instance.ticks_until_spawn = discovered.first_wave_delay_ticks != 0u
                    ? discovered.first_wave_delay_ticks
                    : discovered.interval_ticks;
                instances_.push_back(std::move(instance));
            }
            break;
        }
    }

    // A carrier that is gone takes its rule with it. What it put out stays.
    instances_.erase(
        std::remove_if(
            instances_.begin(),
            instances_.end(),
            [this, &live_carriers](const Instance& instance) {
                // Only clocks are discovered by query; a caller's instance is
                // the alert pass's to retire.
                return trigger_of(instance) == SpawnerTrigger::kInterval &&
                    std::find(
                        live_carriers.begin(),
                        live_carriers.end(),
                        instance.carrier_net_id) == live_carriers.end();
            }),
        instances_.end());

    for (Instance& instance : instances_) {
        const SpawnerCarrierConfig* carrier =
            carrier_for(instance.entity_template_id);
        if (carrier == nullptr) {
            continue;
        }
        const SpawnerConfig& spawner = carrier->spawner;
        if (spawner.trigger != SpawnerTrigger::kInterval) {
            continue;
        }

        // Counted every tick, so a nest held at its ceiling for a while puts
        // out its next wave as soon as there is room rather than waiting out a
        // fresh interval on top.
        if (instance.ticks_until_spawn > 0) {
            --instance.ticks_until_spawn;
        }

        instance.spawned_net_ids.erase(
            std::remove_if(
                instance.spawned_net_ids.begin(),
                instance.spawned_net_ids.end(),
                [kernel](std::uint32_t net_id) {
                    return !entity_alive(kernel, net_id);
                }),
            instance.spawned_net_ids.end());

        if (instance.ticks_until_spawn > 0) {
            continue;
        }

        KernelServerEntityState carrier_state{};
        carrier_state.struct_size = sizeof(carrier_state);
        if (!Kernel_ServerGetEntityState(
                kernel, instance.carrier_net_id, &carrier_state) ||
            carrier_state.valid == 0u) {
            continue;
        }

        std::uint64_t random_state =
            static_cast<std::uint64_t>(spawner.seed) * 0x9e3779b97f4a7c15ull +
            static_cast<std::uint64_t>(instance.carrier_net_id) *
                0xbf58476d1ce4e5b9ull +
            static_cast<std::uint64_t>(instance.spawn_ordinal);
        std::uint32_t count =
            next_in_range(&random_state, spawner.count_min, spawner.count_max);
        if (spawner.max_live_agents != 0u) {
            const auto live =
                static_cast<std::uint32_t>(instance.spawned_net_ids.size());
            const std::uint32_t room =
                live >= spawner.max_live_agents ? 0u
                                                : spawner.max_live_agents - live;
            // Whole waves only. A wave cannot be trimmed to fit: the
            // composition's minimums are assigned before anything is drawn, so
            // asking for fewer units than the floors sum to returns the floors
            // anyway -- the trim would be silently ignored and the ceiling
            // exceeded. So the nest waits for room for a legal wave instead.
            count = std::min(count, room);
            if (count < spawner.count_min) {
                continue;
            }
        }
        if (agent_budget != nullptr) {
            count = std::min(count, agent_budget->room());
            if (count < spawner.count_min) {
                continue;
            }
        }

        const std::uint32_t created = emit_wave(
            kernel, &instance, *carrier, carrier_state,
            drawn_template_ids(spawner.composition, count, &random_state),
            spawner.controller, &random_state);
        if (created == 0u) {
            continue;
        }
        if (agent_budget != nullptr) {
            agent_budget->spend(created);
        }
        instance.ticks_until_spawn = spawner.interval_ticks;
    }
}

void SpawnerDirector::tick_alert_carriers(
    KernelHandle* kernel,
    const std::vector<AlertSignal>& alerts,
    AgentBudget* agent_budget) {
    // The shared budget counts what callers put out, for as long as it lives
    // -- not for as long as its caller does. A caller dying must not hand its
    // share back, or killing callers one by one would let the next caller
    // stack another wave on top of the survivors.
    const auto prune = [kernel](std::vector<std::uint32_t>* net_ids) {
        net_ids->erase(
            std::remove_if(
                net_ids->begin(),
                net_ids->end(),
                [kernel](std::uint32_t net_id) {
                    return !entity_alive(kernel, net_id);
                }),
            net_ids->end());
    };
    prune(&reinforce_live_net_ids_);
    prune(&cannot_call_net_ids_);

    // Every alert instance counts down every tick, engaged or not: the gap
    // between calls carries across engagements, so a caller flickering in and
    // out of alert cannot call on every flicker.
    for (Instance& instance : instances_) {
        if (trigger_of(instance) != SpawnerTrigger::kOnAlert) {
            continue;
        }
        if (instance.ticks_until_spawn > 0) {
            --instance.ticks_until_spawn;
        }
    }
    // A caller that is gone takes its rule with it. What it put out stays, and
    // stays counted against the shared budget above.
    instances_.erase(
        std::remove_if(
            instances_.begin(),
            instances_.end(),
            [this, kernel](const Instance& instance) {
                return trigger_of(instance) == SpawnerTrigger::kOnAlert &&
                    !entity_alive(kernel, instance.carrier_net_id);
            }),
        instances_.end());

    if (alerts.empty()) {
        return;
    }
    // In net id order, so who is served first when the budget is short does
    // not depend on the order agents happen to sit in the manager's list.
    std::vector<const AlertSignal*> ordered;
    ordered.reserve(alerts.size());
    for (const AlertSignal& signal : alerts) {
        ordered.push_back(&signal);
    }
    std::sort(
        ordered.begin(),
        ordered.end(),
        [](const AlertSignal* left, const AlertSignal* right) {
            return left->net_id < right->net_id;
        });

    for (const AlertSignal* signal : ordered) {
        const SpawnerCarrierConfig* carrier =
            carrier_for(signal->entity_template_id);
        if (carrier == nullptr ||
            carrier->spawner.trigger != SpawnerTrigger::kOnAlert) {
            continue;
        }
        const SpawnerConfig& spawner = carrier->spawner;
        auto found = std::find_if(
            instances_.begin(),
            instances_.end(),
            [signal](const Instance& candidate) {
                return candidate.carrier_net_id == signal->net_id;
            });
        if (found == instances_.end()) {
            // First engagement: the rule starts here, and a first call is not
            // made to wait out an interval -- the moment of spotting someone
            // is the moment to call.
            Instance instance;
            instance.carrier_net_id = signal->net_id;
            instance.entity_template_id = signal->entity_template_id;
            instances_.push_back(std::move(instance));
            found = instances_.end() - 1;
        }
        Instance& instance = *found;
        if (signal->engagement_started) {
            instance.calls_this_engagement = 0;
            instance.refused_this_engagement = false;
        }
        if (instance.refused_this_engagement) {
            continue;
        }

        // Plan B: only with the target in sight. An engagement outlives sight
        // by up to two forget windows, and calling for help at empty ground in
        // that tail reads as a bug.
        if (!signal->sees_target || instance.ticks_until_spawn > 0) {
            continue;
        }
        if (spawner.calls_per_alert != 0u &&
            instance.calls_this_engagement >= spawner.calls_per_alert) {
            continue;
        }
        if (std::find(
                cannot_call_net_ids_.begin(),
                cannot_call_net_ids_.end(),
                signal->net_id) != cannot_call_net_ids_.end()) {
            continue;
        }

        instance.spawned_net_ids.erase(
            std::remove_if(
                instance.spawned_net_ids.begin(),
                instance.spawned_net_ids.end(),
                [kernel](std::uint32_t net_id) {
                    return !entity_alive(kernel, net_id);
                }),
            instance.spawned_net_ids.end());

        std::uint64_t random_state =
            static_cast<std::uint64_t>(spawner.seed) * 0x9e3779b97f4a7c15ull +
            static_cast<std::uint64_t>(instance.carrier_net_id) *
                0xbf58476d1ce4e5b9ull +
            static_cast<std::uint64_t>(instance.spawn_ordinal);
        std::uint32_t count =
            next_in_range(&random_state, spawner.count_min, spawner.count_max);
        // Two ceilings, the caller's own and the shared one, and waves stay
        // whole under both: a wave cannot be trimmed, for the reason the
        // interval path gives. Refused for room, the caller gives up for the
        // rest of this engagement and tries again in the next: help that turns
        // up long after the moment it was called for reads as a random spawn,
        // not as an answer. Neither the count nor the gap is spent, so the next
        // engagement calls as if the refused one never happened.
        const auto room_under = [](std::uint32_t ceiling, std::size_t live) {
            if (ceiling == 0u) {
                return UINT32_MAX;
            }
            return live >= ceiling
                ? 0u
                : ceiling - static_cast<std::uint32_t>(live);
        };
        count = std::min(
            count,
            room_under(spawner.max_live_agents, instance.spawned_net_ids.size()));
        count = std::min(
            count,
            room_under(reinforce_max_live_agents_, reinforce_live_net_ids_.size()));
        if (agent_budget != nullptr) {
            count = std::min(count, agent_budget->room());
        }
        if (count < spawner.count_min) {
            instance.refused_this_engagement = true;
            continue;
        }

        KernelServerEntityState carrier_state{};
        carrier_state.struct_size = sizeof(carrier_state);
        if (!Kernel_ServerGetEntityState(
                kernel, instance.carrier_net_id, &carrier_state) ||
            carrier_state.valid == 0u) {
            continue;
        }
        const std::uint32_t created = emit_wave(
            kernel, &instance, *carrier, carrier_state,
            drawn_template_ids(spawner.composition, count, &random_state),
            spawner.controller, &random_state);
        if (created == 0u) {
            continue;
        }
        if (agent_budget != nullptr) {
            agent_budget->spend(created);
        }
        ++instance.calls_this_engagement;
        instance.ticks_until_spawn = spawner.interval_ticks;
    }
}

std::uint32_t SpawnerDirector::emit_wave(
    KernelHandle* kernel,
    Instance* instance,
    const SpawnerCarrierConfig& carrier,
    const KernelServerEntityState& carrier_state,
    const std::vector<std::uint32_t>& template_ids,
    const AgentControllerSpec& controller,
    std::uint64_t* random_state,
    std::uint32_t* longest_crossing) {
    const SpawnerConfig& spawner = carrier.spawner;
    const bool calls_for_help = spawner.trigger == SpawnerTrigger::kOnAlert;
    SpawnAreaConfig area;
    area.shape = SpawnAreaShape::kCircle;
    area.half_extents.x = spawner.radius;

    const auto count = static_cast<std::uint32_t>(template_ids.size());
    const bool walks_out =
        spawner.entry.authored && !spawner.entry.exits.empty();
    // Slots held by units this carrier has lost come free first.
    std::vector<std::pair<std::uint32_t, std::uint32_t>>& exit_slots =
        instance->exit_slots;
    exit_slots.erase(
        std::remove_if(
            exit_slots.begin(),
            exit_slots.end(),
            [instance](const std::pair<std::uint32_t, std::uint32_t>& held) {
                return std::find(
                           instance->spawned_net_ids.begin(),
                           instance->spawned_net_ids.end(),
                           held.first) == instance->spawned_net_ids.end();
            }),
        exit_slots.end());
    std::vector<std::uint32_t> held_slots;
    held_slots.reserve(exit_slots.size() + count);
    for (const std::pair<std::uint32_t, std::uint32_t>& held : exit_slots) {
        held_slots.push_back(held.second);
    }
    std::uint32_t created = 0;
    if (longest_crossing != nullptr) {
        *longest_crossing = 0u;
    }
    {
        for (const std::uint32_t template_id : template_ids) {
            // Doors are dealt round robin over the slots, so a carrier
            // that names two of them puts half its units through each
            // rather than queueing everyone at the first. Slots are dealt
            // across every unit still alive, not per wave: a guard's post
            // is where it was released, so a slot reused while its last
            // holder stands there makes two guards fight over one post.
            const std::uint32_t slot =
                walks_out ? spawner_free_exit_slot(held_slots) : 0u;
            const std::uint32_t door_count =
                walks_out ? static_cast<std::uint32_t>(spawner.entry.exits.size()) : 1u;
            const SpawnerEntryExit* door = walks_out
                ? &spawner.entry.exits[slot % door_count]
                : nullptr;
            KernelServerEntityCreateInfo create_info{};
            create_info.struct_size = sizeof(create_info);
            create_info.owner_peer = 0;
            create_info.entity_template_id = template_id;
            // Around wherever the carrier is now, not where it was placed:
            // a nest that has been knocked across the floor should emit
            // from where it ended up. A carrier with doors puts them at the
            // authored start instead, which is inside itself. Only a door-
            // less carrier draws a place, so only it needs random_state.
            create_info.position = door != nullptr || random_state == nullptr
                ? carrier_world_point(
                      carrier_state, door != nullptr ? door->start : spawner.offset)
                : sample_area(
                      area,
                      carrier_world_point(carrier_state, spawner.offset),
                      random_state);
            // Facing the way the carrier faces, so a unit walking out is
            // already pointed at the door rather than turning on the spot.
            create_info.rotation =
                door != nullptr ? carrier_state.rotation : kIdentityRotation;
            std::uint32_t net_id = 0;
            if (!Kernel_ServerCreateEntity(kernel, &create_info, &net_id) ||
                net_id == 0) {
                spdlog::warn(
                    "spawner unit failed carrier={} template_id={}",
                    carrier.name,
                    template_id);
                continue;
            }
            if (!controller.empty()) {
                spawned_controllers_.push_back(
                    SpawnedControllerSpec{net_id, controller, instance->carrier_net_id});
            }
            if (door != nullptr) {
                // Before the next Kernel_Update, so the unit's very first
                // physics tick already runs under the entry mask. Set any
                // later it would spend that tick blocked by the carrier it
                // is standing inside, and be shoved out through the wall.
                if (Kernel_ServerSetEntityMovementCollisionMask(
                        kernel,
                        net_id,
                        spawner.entry.movement_collision_mask)) {
                    SpawnerEntryRequest request;
                    request.net_id = net_id;
                    // Its own exit: doors are dealt round robin over the
                    // slots, so this is the slot's place at its door.
                    request.exit = carrier_world_point(
                        carrier_state,
                        spawner_member_exit(*door, slot / door_count));
                    held_slots.push_back(slot);
                    exit_slots.emplace_back(net_id, slot);
                    request.hold_ticks =
                        created * spawner.entry.stagger_ticks;
                    request.max_ticks = spawner.entry.max_ticks;
                    pending_entries_.push_back(request);
                    const std::uint32_t crossing = spawner_crossing_ticks(
                        *door, body_of(template_id), request.hold_ticks,
                        spawner.entry.max_ticks);
                    if (longest_crossing != nullptr) {
                        *longest_crossing = std::max(*longest_crossing, crossing);
                    }
                    // On the tick it is made, before anything can aim at
                    // it: a unit still behind a portal's plane is somewhere
                    // else. Failing it is worth a line and no more -- the
                    // unit still walks out, only it can be shot doing so.
                    if (spawner.entry.phasing_status_id != 0u &&
                        !Kernel_ServerApplyStatusEffect(
                            kernel, net_id, spawner.entry.phasing_status_id, crossing)) {
                        spdlog::warn(
                            "spawner phasing failed carrier={} net_id={}",
                            carrier.name,
                            net_id);
                    }
                } else {
                    // No request, so nothing will drive or release it: it is
                    // an ordinary unit that happens to be standing in the
                    // carrier, and the carrier pushes it out. Worth a line,
                    // because that is a visible difference.
                    spdlog::warn(
                        "spawner entry mask failed carrier={} net_id={}",
                        carrier.name,
                        net_id);
                }
            }
            instance->spawned_net_ids.push_back(net_id);
            if (calls_for_help) {
                reinforce_live_net_ids_.push_back(net_id);
            }
            // Anything a spawner put out may not call for help itself, or one
            // caller's wave of callers would chain. Kept only for units that
            // could call at all, so the list stays the size of the problem.
            if (is_alert_carrier(create_info.entity_template_id)) {
                cannot_call_net_ids_.push_back(net_id);
            }
            ++created;
        }
    }

    if (created == 0) {
        return 0;
    }
    ++instance->spawn_ordinal;
    spawned_unit_count_ += created;
    spdlog::info(
        "spawner emitted carrier={} net_id={} units={} live={}",
        carrier.name,
        instance->carrier_net_id,
        created,
        instance->spawned_net_ids.size());
    return created;
}

const std::vector<SpawnerCarrierConfig>& SpawnerDirector::carriers() const {
    return carriers_;
}

const std::vector<SpawnerDirector::Instance>& SpawnerDirector::instances() const {
    return instances_;
}

std::uint32_t SpawnerDirector::spawned_unit_count() const {
    return spawned_unit_count_;
}

std::uint32_t SpawnerDirector::reinforce_live_count() const {
    return static_cast<std::uint32_t>(reinforce_live_net_ids_.size());
}

std::vector<SpawnedControllerSpec> SpawnerDirector::take_spawned_controllers() {
    return std::exchange(spawned_controllers_, {});
}

std::vector<SpawnerEntryRequest> SpawnerDirector::take_pending_entries() {
    std::vector<SpawnerEntryRequest> taken = std::move(pending_entries_);
    pending_entries_.clear();
    return taken;
}

bool SpawnerDirector::request_wave(KernelHandle* kernel, SpawnerWaveRequest request) {
    if (kernel == nullptr || request.carrier_net_id == 0u ||
        request.entity_template_ids.empty()) {
        return false;
    }
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    if (!Kernel_ServerGetEntityState(kernel, request.carrier_net_id, &state)) {
        return false;
    }
    const SpawnerCarrierConfig* carrier = carrier_for(state.entity_template_id);
    if (carrier == nullptr || carrier->spawner.trigger != SpawnerTrigger::kOnRequest ||
        std::any_of(instances_.begin(), instances_.end(), [&](const Instance& instance) {
            return instance.carrier_net_id == request.carrier_net_id;
        })) {
        return false;
    }
    Instance instance;
    instance.carrier_net_id = request.carrier_net_id;
    instance.entity_template_id = state.entity_template_id;
    instance.ticks_until_spawn = carrier->spawner.first_wave_delay_ticks;
    instance.requested = true;
    instance.requested_template_ids = std::move(request.entity_template_ids);
    instance.requested_controller = std::move(request.controller);
    instances_.push_back(std::move(instance));
    return true;
}

bool SpawnerDirector::cancel_request(KernelHandle* kernel, std::uint32_t carrier_net_id) {
    const auto found = std::find_if(
        instances_.begin(), instances_.end(), [carrier_net_id](const Instance& instance) {
            return instance.requested && instance.carrier_net_id == carrier_net_id;
        });
    if (found == instances_.end() || found->wave_out) {
        return false;
    }
    instances_.erase(found);
    if (kernel != nullptr) {
        (void)Kernel_ServerDestroyEntity(kernel, carrier_net_id, KernelDespawnReason_Expired);
    }
    return true;
}

bool SpawnerDirector::take_request_outcome(
    std::uint32_t carrier_net_id, SpawnerRequestOutcome* out) {
    const auto found = std::find_if(
        request_outcomes_.begin(), request_outcomes_.end(),
        [carrier_net_id](const SpawnerRequestOutcome& outcome) {
            return outcome.carrier_net_id == carrier_net_id;
        });
    if (found == request_outcomes_.end()) {
        return false;
    }
    if (out != nullptr) {
        *out = std::move(*found);
    }
    request_outcomes_.erase(found);
    return true;
}

void SpawnerDirector::tick_requested_carriers(
    KernelHandle* kernel, AgentBudget* agent_budget) {
    // Untaken outcomes age out: whoever asked has had its chance.
    for (SpawnerRequestOutcome& outcome : request_outcomes_) {
        if (outcome.ticks_left > 0u) --outcome.ticks_left;
    }
    std::erase_if(request_outcomes_, [](const SpawnerRequestOutcome& outcome) {
        return outcome.ticks_left == 0u;
    });
    std::vector<std::uint32_t> closed;
    for (Instance& instance : instances_) {
        if (!instance.requested) {
            continue;
        }
        const SpawnerCarrierConfig* carrier = carrier_for(instance.entity_template_id);
        KernelServerEntityState carrier_state{};
        carrier_state.struct_size = sizeof(carrier_state);
        const bool standing = carrier != nullptr &&
            Kernel_ServerGetEntityState(kernel, instance.carrier_net_id, &carrier_state);
        if (!standing) {
            // Removed by something else. A wave not yet out goes with it,
            // and whoever asked hears it came to nothing.
            if (!instance.wave_out) {
                request_outcomes_.push_back(SpawnerRequestOutcome{
                    instance.carrier_net_id, {}, kSpawnerRequestOutcomeKeepTicks});
            }
            closed.push_back(instance.carrier_net_id);
            continue;
        }
        if (instance.wave_out) {
            // Open until the last unit is through, then gone. The client
            // closes the door on the removal; nothing else tells it.
            if (instance.ticks_until_removed > 0u) {
                --instance.ticks_until_removed;
            }
            if (instance.ticks_until_removed == 0u) {
                (void)Kernel_ServerDestroyEntity(
                    kernel, instance.carrier_net_id, KernelDespawnReason_Expired);
                closed.push_back(instance.carrier_net_id);
            }
            continue;
        }
        if (instance.ticks_until_spawn > 0u) {
            --instance.ticks_until_spawn;
        }
        if (instance.ticks_until_spawn > 0u) {
            continue;
        }
        // Whole waves, as everywhere: room was there when the door opened,
        // but something else may have taken it while it stood. Then it closes
        // empty rather than putting out part of what it promised.
        const auto count = static_cast<std::uint32_t>(instance.requested_template_ids.size());
        std::uint32_t crossing = 0u;
        const std::uint32_t created =
            (agent_budget != nullptr && agent_budget->room() < count) || carrier_state.valid == 0u
            ? 0u
            : emit_wave(
                  kernel, &instance, *carrier, carrier_state,
                  instance.requested_template_ids, instance.requested_controller,
                  nullptr, &crossing);
        if (agent_budget != nullptr) {
            agent_budget->spend(created);
        }
        const std::size_t made = instance.spawned_net_ids.size();
        request_outcomes_.push_back(SpawnerRequestOutcome{
            instance.carrier_net_id,
            std::vector<std::uint32_t>(
                instance.spawned_net_ids.end() - static_cast<std::ptrdiff_t>(std::min<std::size_t>(created, made)),
                instance.spawned_net_ids.end()),
            kSpawnerRequestOutcomeKeepTicks});
        if (created == 0u) {
            spdlog::info("spawner request closed empty carrier={}", instance.carrier_net_id);
            (void)Kernel_ServerDestroyEntity(
                kernel, instance.carrier_net_id, KernelDespawnReason_Expired);
            closed.push_back(instance.carrier_net_id);
            continue;
        }
        instance.wave_out = true;
        instance.ticks_until_removed = std::max<std::uint32_t>(1u, crossing);
        instance.requested_template_ids.clear();
    }
    std::erase_if(instances_, [&closed](const Instance& instance) {
        return instance.requested &&
            std::find(closed.begin(), closed.end(), instance.carrier_net_id) != closed.end();
    });
}

}  // namespace network_example::game_server
