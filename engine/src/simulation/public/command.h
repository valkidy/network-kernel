#ifndef SIMULATION_PUBLIC_COMMAND_H_
#define SIMULATION_PUBLIC_COMMAND_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "kernel/public/kernel_types.h"
#include "world/public/components.h"

namespace network_example::simulation {

enum class CommandId : std::uint8_t {
    kUnknown = 0,
    kCreateEntity,
    kDestroyEntity,
    kSubmitPlayerInput,
    kSetEntityTransform,
    kSetEntityVelocity,
    kSetEntityState,
    kSetEntityActorTemplate,
    kSetEntityHealth,
    kActivateEntity,
    kCreateInventoryContainer,
    kCreateInventoryItem,
    kCreateWorldItem,
    kSubmitGameplayRequest,
    kSetEntityShelter,
    kStartEntityLeap,
    kStartEntityCharge,
};

enum class CommandSource : std::uint8_t {
    kInternal = 0,
    kPlayerInput,
    kAi,
    kControlPlane,
    kTest,
};

struct CreateEntity {
    KernelServerEntityCreateInfo create_info{};
    NetId director_net_id = 0;
    std::uint32_t gameplay_group_id = 0;
    std::uint32_t spawn_batch_id = 0;
};

struct DestroyEntity {
    NetId net_id = 0;
    std::uint32_t reason = 0;
};

struct SubmitPlayerInput {
    NetId net_id = 0;
    KernelPlayerInput input{};
};

struct SetEntityTransform {
    NetId net_id = 0;
    KernelVec3 position{};
    KernelQuat rotation{};
};

struct SetEntityVelocity {
    NetId net_id = 0;
    KernelVec3 velocity{};
};

struct SetEntityState {
    NetId net_id = 0;
    std::uint16_t animation_state = 0;
    std::uint32_t visual_flags = 0;
};

struct SetEntityActorTemplate {
    NetId net_id = 0;
    std::uint32_t actor_template_id = 0;
};

struct ActivateEntity {
    KernelServerEntityActivateInfo activate_info{};
};

struct CreateInventoryContainer {
    std::uint32_t owner_entity_id = 0;
    std::uint32_t slot_capacity = 0;
};

struct CreateInventoryItem {
    std::uint32_t item_template_id = 0;
    std::uint32_t quantity = 0;
    KernelInventoryContainerId container_id = 0;
};

struct CreateWorldItem {
    std::uint32_t item_template_id = 0;
    std::uint32_t quantity = 0;
    KernelVec3 position{};
};

struct SubmitGameplayRequest {
    KernelGameplayRequest request{};
};

// shelter_net_id 0 takes the actor out of whatever building it is in.
struct SetEntityShelter {
    NetId net_id = 0;
    NetId shelter_net_id = 0;
};

// See Kernel_ServerEnqueueEntityLeap.
struct StartEntityLeap {
    NetId net_id = 0;
    KernelVec3 destination{};
    std::uint32_t airtime_ticks = 0;
    std::uint32_t fall_ticks = 0;
    float apex_meters = 0.0f;
};

// See Kernel_ServerEnqueueEntityCharge.
struct StartEntityCharge {
    NetId net_id = 0;
    KernelVec3 direction{};
    float speed_meters_per_second = 0.0f;
    std::uint32_t duration_ticks = 0;
    std::uint8_t weapon_id = 0;
};

struct Command {
    CommandId id = CommandId::kUnknown;
    CommandSource source = CommandSource::kInternal;
    std::uint64_t completion_token = 0;
    CreateEntity create_entity{};
    DestroyEntity destroy_entity{};
    SubmitPlayerInput submit_player_input{};
    SetEntityTransform set_entity_transform{};
    SetEntityVelocity set_entity_velocity{};
    SetEntityState set_entity_state{};
    SetEntityActorTemplate set_entity_actor_template{};
    ActivateEntity activate_entity{};
    CreateInventoryContainer create_inventory_container{};
    CreateInventoryItem create_inventory_item{};
    CreateWorldItem create_world_item{};
    SubmitGameplayRequest submit_gameplay_request{};
    SetEntityShelter set_entity_shelter{};
    StartEntityLeap start_entity_leap{};
    StartEntityCharge start_entity_charge{};
};

struct CommandResult {
    bool ok = false;
    NetId net_id = 0;
    KernelInventoryContainerId inventory_container_id = 0;
    KernelItemInstanceId item_instance_id = 0;
};

class CommandQueue {
public:
    static constexpr std::size_t kDefaultCapacity = 2048;
    static constexpr std::size_t kWarningThreshold = 1536;
    // On top of kDefaultCapacity, per networked entity: a server AI sends an
    // input, a state and sometimes a transform for each agent every tick.
    static constexpr std::size_t kPerEntityCapacity = 4;

    bool enqueue(
        const Command& command,
        std::size_t capacity = kDefaultCapacity) {
        if (commands_.size() >= capacity) {
            return false;
        }
        commands_.push_back(command);
        return true;
    }

    std::span<const Command> commands() const {
        return commands_;
    }

    std::size_t size() const {
        return commands_.size();
    }

    void clear() {
        commands_.clear();
    }

private:
    std::vector<Command> commands_;
};

}  // namespace network_example::simulation

#endif  // SIMULATION_PUBLIC_COMMAND_H_
