#ifndef KERNEL_SRC_KERNEL_H_
#define KERNEL_SRC_KERNEL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kernel/src/derived_chain_presenter.h"
#include "kernel/public/kernel_types.h"
#include "kernel/src/kernel_api_internal.h"
#include "kernel/src/kernel_rpc.h"
#include "kernel/src/skeleton_presentation.h"
#include "kernel/src/legged_locomotion.h"
#include "kernel/src/tick_loop.h"
#include "physics/public/physics_world.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/command.h"
#include "simulation/public/item_system.h"
#include "simulation/public/movement_solver.h"
#include "simulation/public/simulation.h"
#include "simulation/src/systems.h"
#include "sync/public/history_buffer.h"
#include "sync/public/snapshot.h"
#include "transport/public/itransport.h"
#include "world/public/world.h"

namespace network_example {

class EntityLifecycleSystem;
class EntityStateSystem;
class ItemGameplaySystem;
class ActivationSystem;
class CollisionTriggerSystem;
class OverlapTriggerSystem;
class ListenServerTransport;
class MovementSystem;
struct EntityDespawnPacket;
struct EntitySpawnPacket;
struct PropStateChangeBatchPacket;
struct StatusEffectStatePacket;
struct PropStateChangeRecord;
struct EntityTemplateUpdatePacket;
struct InventoryDeltaBatchPacket;
struct InventorySnapshotPagePacket;
struct InventoryContainerClosedPacket;
struct InventorySnapshotRequestPacket;
struct LocalActionResultBatchPacket;
struct LocomotionStepBatchPacket;
struct ActorImpulseBatchPacket;
struct ActorTeleportBatchPacket;
struct ProjectileSpawnBatchPacket;
struct RemoteActionPresentationBatchPacket;
struct WelcomePacket;

namespace simulation {
class Dispatcher;
}  // namespace simulation

// A remote actor's knockback as its ActorImpulseRecord announced it: the
// authoritative state at the end of `tick`, and the flight that follows from
// it. end_tick is when the authority hands the actor back to its controller --
// the lockout's expiry, or the tick the flight comes back down to floor_y if
// that is sooner.
struct RemoteKnockbackAnchor {
    std::uint32_t tick = 0;
    std::uint32_t end_tick = 0;
    glm::vec3 position{0.0f};
    glm::vec3 velocity{0.0f};
    float gravity_y = 0.0f;
    float floor_y = 0.0f;
    // A leap: floor_y is where it lands, floored only on the way down, and
    // end_tick is its landing exactly.
    bool leap = false;
    // A leap whose fall has a gravity of its own, from turn_tick on. Equal to
    // gravity_y for every other flight.
    float fall_gravity_y = 0.0f;
    std::uint32_t turn_tick = 0;
};

class KernelEngine {
public:
    explicit KernelEngine(KernelConfig config);

    World& simulation_world() { return world_; }
    const World& simulation_world() const { return world_; }
    ItemStore& item_store() { return item_store_; }
    const ItemStore& item_store() const { return item_store_; }
    const std::vector<KernelPropPopulationRuleDefinition>& prop_population_rules()
        const {
        return prop_population_rules_;
    }
    void queue_prop_state_change(NetId net_id);
    // An actor was knocked back this tick. floor_y is where it stood when
    // struck; the rest of its anchor is read at the end of the tick.
    void queue_actor_impulse(NetId net_id, float floor_y);
    // A portal moved this actor this tick (packet schema 32).
    void queue_actor_teleport(
        NetId net_id,
        std::uint32_t portal_entity_template_id,
        NetId portal_net_id);
    // An action graph's lock_strike (docs/LOCK_STRIKE_ACTION_PLAN.md): whether
    // its ids and numbers can run here -- the batch preflight's question --
    // and running it on `world`, striking through `damage_pipeline`.
    bool lock_strike_is_runnable(const ActionLockStrikeCommand& command) const;
    void execute_lock_strike(
        World& world,
        DamagePipeline* damage_pipeline,
        const ActionLockStrikeCommand& command,
        std::uint64_t server_time_us);
    // A building's graph asked for its interface: KernelEventType_UiOpened.
    void queue_ui_opened(
        NetId building_net_id,
        PeerId actor_peer,
        std::uint32_t ui_id,
        NetId actor_net_id);
    bool claim_scope_transfer(
        KernelItemInstanceId item_instance_id,
        NetId prop_entity_id);
    std::pair<std::size_t, std::size_t> scope_transfer_publication_checkpoint()
        const;
    void finish_scope_transfer(
        KernelItemInstanceId item_instance_id,
        NetId prop_entity_id,
        bool committed,
        std::pair<std::size_t, std::size_t> publication_checkpoint);
    const physics::PhysicsWorld* physics_world() const {
        return physics_world_.get();
    }
    physics::PhysicsWorld* mutable_physics_world() {
        return physics_world_.get();
    }
    // Enables or disables an entity collider's body in the authoritative
    // physics world. Writers outside the collider sync go through here rather
    // than through mutable_physics_world(), because the sync skips bodies whose
    // state it believes it already wrote, and a write it did not see would
    // leave it believing the wrong thing.
    void set_physics_collider_enabled(std::uint32_t collider_id, bool enabled);
    // Any static scene slot, the camp's (slot 0) or a level's.
    bool has_static_collision_scene() const;
    DamagePipeline& damage_pipeline() { return damage_pipeline_; }
    std::uint32_t current_tick() const { return tick_loop_.current_tick(); }
    float fixed_delta_seconds() const {
        return tick_loop_.fixed_delta_seconds();
    }
    const std::vector<KernelEntityTemplateDefinition>& authored_entity_templates()
        const { return entity_templates_; }

    bool start_client(const char* address);
    bool start_client_catalog_sync(
        const char* address,
        const KernelGameplayCatalogSyncClientConfig& config);
    bool start_listen_server(std::uint16_t port);
    bool start_dedicated_server(std::uint16_t port);
    bool set_physics_config(const KernelPhysicsConfig& config);
    bool set_session_rules(const KernelSessionRulesConfig& config);
    bool set_static_collision_scene(
        const KernelStaticCollisionSceneConfig& config);
    bool add_static_scene_slot(const KernelStaticSceneSlotConfig& config);
    bool remove_static_scene_slot(std::uint32_t slot);
    bool set_static_scene_player_barriers(
        const KernelStaticScenePlayerBarriersConfig& config);
    bool set_gameplay_catalog_sync_bundle(
        const KernelGameplayCatalogSyncServerConfig& config,
        KernelGameplayCatalogManifest* out_manifest);
    bool get_gameplay_catalog_sync_status(
        KernelGameplayCatalogSyncStatus* out_status) const;
    bool request_gameplay_catalog_bundle();
    bool copy_gameplay_catalog_bundle(
        std::uint8_t* out_bundle,
        std::uint32_t out_capacity,
        std::uint32_t* out_bundle_size) const;
    bool continue_client_handshake();
    bool invoke_rpc(
        std::string_view request_json,
        std::uint64_t* out_request_id);
    bool poll_rpc_response(
        std::uint64_t request_id,
        char* out_response_json,
        std::uint32_t response_json_capacity,
        std::uint32_t* out_response_json_size);

    void update(float delta_seconds);
    void submit_player_input(PeerId local_player_id, const KernelPlayerInput& input);
    bool load_gameplay_catalog(const KernelGameplayCatalogDefinition& catalog);
    bool load_gameplay_catalog_with_static_collision_scene(
        const KernelGameplayCatalogDefinition& catalog,
        const KernelStaticCollisionSceneConfig& scene_config,
        bool* out_static_scene_rejected);

    std::uint32_t get_render_states(
        RenderEntityState* out_states,
        std::uint32_t max_states);
    std::uint32_t get_render_states_at_time(
        std::uint64_t client_render_time_us,
        RenderEntityState* out_states,
        std::uint32_t max_states);
    std::uint32_t get_skeleton_render_states(
        KernelSkeletonRenderState* out_states,
        std::uint32_t max_states,
        KernelBoneLocalTransform* out_bone_transforms,
        std::uint32_t max_bone_transforms,
        KernelSkeletonRenderStateResult* out_result);
    std::uint32_t get_skeleton_render_states_at_time(
        std::uint64_t client_render_time_us,
        KernelSkeletonRenderState* out_states,
        std::uint32_t max_states,
        KernelBoneLocalTransform* out_bone_transforms,
        std::uint32_t max_bone_transforms,
        KernelSkeletonRenderStateResult* out_result);
    std::uint32_t get_skeleton_bind_pose(
        std::uint32_t skeleton_asset_id,
        std::uint64_t skeleton_content_hash,
        KernelBoneLocalTransform* out_bone_transforms,
        std::uint32_t max_bone_transforms);
    std::uint32_t poll_events(KernelEvent* out_events, std::uint32_t max_events);
    std::uint32_t poll_entity_lifecycle_events(
        KernelEntityLifecycleEvent* out_events,
        std::uint32_t max_events);
    std::uint32_t poll_local_action_results(
        KernelLocalActionResult* out_results,
        std::uint32_t max_results);
    std::uint32_t poll_remote_action_presentation_events(
        KernelRemoteActionPresentationEvent* out_events,
        std::uint32_t max_events);
    std::uint32_t query_status_effects(
        NetId entity_net_id,
        KernelStatusEffectView* out_effects,
        std::uint32_t max_effects) const;
    bool get_benchmark_stats(KernelBenchmarkStats* out_stats) const;
    bool get_network_stats(KernelNetworkStats* out_stats) const;
    std::uint32_t server_query_damage_records(
        KernelDamageRecord* out_records,
        std::uint32_t max_records) const;
    void remember_damage_source_shooters();
    NetId attacker_of(NetId source_net_id) const;
    std::uint32_t poll_debug_records(
        const KernelDebugRecordFilter* filter,
        KernelDebugInfo* out_records,
        std::uint32_t max_records);
    std::uint32_t query_collider_shapes(
        const KernelColliderShapeQuery* query,
        KernelColliderShapeView* out_shapes,
        std::uint32_t max_shapes) const;
    std::uint32_t query_vision_state(
        const KernelVisionStateQuery* query,
        KernelVisionStateView* out_states,
        std::uint32_t max_states) const;
    std::uint32_t get_projectile_templates(
        KernelProjectileTemplateDefinition* out_templates,
        std::uint32_t max_templates) const;
    bool get_action_template(
        std::uint32_t action_template_id,
        KernelActionTemplateDefinition* out_definition) const;
    std::uint32_t get_actor_templates(
        KernelActorTemplateDefinition* out_templates,
        std::uint32_t max_templates) const;
    std::uint32_t get_collider_templates(
        KernelColliderTemplateDefinition* out_templates,
        std::uint32_t max_templates) const;
    std::uint32_t get_collider_bindings(
        KernelColliderBindingDefinition* out_bindings,
        std::uint32_t max_bindings) const;
    KernelLocalPlayerInfo local_player_info() const;
    bool local_weapon_state(KernelLocalWeaponState* out_state) const;
    bool local_shelter_state(KernelLocalShelterState* out_state) const;
    // The ui_id the building template's on_activated graph names with
    // open_ui, or 0 when it names none.
    std::uint32_t building_ui_id(std::uint32_t entity_template_id) const;
    bool server_create_entity(
        const KernelServerEntityCreateInfo& create_info,
        NetId* out_net_id);
    // exit_rotation: the exit prop's rotation; null turns it to forward's yaw.
    bool server_create_portal(
        const KernelServerPortalCreateInfo& create_info,
        NetId* out_net_id,
        NetId* out_exit_net_id,
        const KernelQuat* exit_rotation = nullptr);
    bool server_activate_entity(
        const KernelServerEntityActivateInfo& activate_info);
    bool server_clear_inventory_container(KernelInventoryContainerId container_id);
    bool server_create_inventory_container(
        std::uint32_t owner_entity_id,
        std::uint32_t slot_capacity,
        KernelInventoryContainerId* out_container_id);
    bool server_create_inventory_item(
        std::uint32_t item_template_id,
        std::uint32_t quantity,
        KernelInventoryContainerId container_id,
        KernelItemInstanceId* out_item_instance_id);
    bool server_create_world_item(
        std::uint32_t item_template_id,
        std::uint32_t quantity,
        const KernelVec3& position,
        KernelItemInstanceId* out_item_instance_id,
        std::uint32_t* out_prop_entity_id);
    bool server_submit_gameplay_request(const KernelGameplayRequest& request);
    void queue_status_effect_presentation(
        NetId target,
        std::uint32_t status_effect_id,
        std::uint32_t status_instance_id,
        std::uint8_t event_type =
            KernelRemoteActionPresentationEventType_StatusApplied,
        std::uint16_t stack_count = 1u);
    void publish_status_effect_state(NetId target);
    void queue_health_changed_event(
        NetId net_id,
        PeerId source_peer,
        std::int32_t health_delta,
        std::uint64_t event_time_us);
    bool submit_gameplay_request(const KernelGameplayRequest& request);
    // Weapon containers (ABI 101): an owner's loadout is what its weapon
    // container holds. See sync_weapon_loadouts.
    // Drop tags (K12); see Kernel_ServerSetItemDropTag.
    bool server_set_item_drop_tag(KernelItemInstanceId id, std::uint8_t drop_tag);
    bool server_clear_untagged_items(KernelInventoryContainerId container_id);
    bool server_drop_inventory_item(
        KernelItemInstanceId id,
        const KernelVec3& position,
        std::uint32_t* out_prop_entity_id);
    // Where something let go of at `point` comes to rest: on the terrain
    // beneath it, or at the point when there is none in reach.
    glm::vec3 grounded_drop_point(const glm::vec3& point) const;
    bool server_drop_tagged_items(
        std::uint32_t owner_entity_id,
        const KernelVec3* position,
        std::uint32_t* out_dropped_count);
    bool server_create_stock_container(
        std::uint32_t owner_entity_id,
        std::uint32_t slot_capacity,
        KernelInventoryContainerId* out_container_id);
    bool server_create_weapon_container(
        std::uint32_t owner_entity_id,
        KernelInventoryContainerId* out_container_id);
    // Rebuilds the WeaponState of every owner whose weapon container changed
    // since the last call. Cheap when nothing did; called after anything that
    // can move a weapon item and at the start of every tick.
    void sync_weapon_loadouts();
    // Copies each equipped weapon's magazine and reserve onto its item: the
    // reserve always, the magazine only once the weapon is out of hand (the
    // snapshot already reports the one in hand). End of every tick.
    void write_back_weapon_states();
    // Game messages; see Kernel_SendGameMessage.
    bool send_game_message(
        std::uint32_t message_type,
        const std::uint8_t* payload,
        std::uint32_t payload_size);
    std::uint32_t poll_game_messages(
        KernelGameMessage* out_messages,
        std::uint32_t max_messages);
    bool server_send_game_message(
        PeerId peer,
        std::uint32_t message_type,
        const std::uint8_t* payload,
        std::uint32_t payload_size);
    std::uint32_t server_poll_game_messages(
        KernelGameMessage* out_messages,
        std::uint32_t max_messages);
    // Agent commands; see Kernel_SubmitAgentCommand.
    bool submit_agent_command(const KernelAgentCommand& command);
    std::uint32_t poll_agent_command_outcomes(
        KernelAgentCommandOutcome* out_outcomes,
        std::uint32_t max_outcomes);
    std::uint32_t server_poll_agent_commands(
        KernelAgentCommand* out_commands,
        std::uint32_t max_commands);
    bool server_send_agent_command_outcome(const KernelAgentCommandOutcome& outcome);
    bool get_item_instance(
        KernelItemInstanceId id,
        KernelItemInstanceView* out_view) const;
    bool get_inventory_container(
        KernelInventoryContainerId id,
        KernelInventoryContainerView* out_view) const;
    std::uint32_t copy_owned_inventory_containers(
        std::uint32_t owner_entity_id,
        KernelInventoryContainerView* out_containers,
        std::uint32_t max_containers) const;
    std::uint32_t copy_inventory_slots(
        KernelInventoryContainerId id,
        KernelItemInstanceView* out_items,
        std::uint32_t max_items) const;
    void forget_gameplay_requests_of(PeerId peer);
    void queue_gameplay_request_outcome(const KernelGameplayRequestOutcome& outcome);
    // The most outcomes a dedicated server keeps for Kernel_PollGameplayRequestOutcomes.
    static constexpr std::size_t kMaxQueuedGameplayRequestOutcomes = 4096;
    std::uint32_t poll_gameplay_request_outcomes(
        KernelGameplayRequestOutcome* out_outcomes,
        std::uint32_t max_outcomes);
    bool get_gameplay_request_outcome(
        std::uint32_t requester_peer,
        std::uint64_t request_id,
        KernelGameplayRequestOutcome* out_outcome) const;
    std::uint32_t poll_inventory_deltas(
        KernelInventoryContainerId id,
        KernelInventoryDelta* out_deltas,
        std::uint32_t max_deltas);
    bool server_destroy_entity(NetId net_id, std::uint32_t reason);
    bool server_enqueue_entity_lifecycle(
        std::uint32_t command_source,
        const KernelEntityLifecycleCommand& command);
    bool server_set_entity_transform(
        NetId net_id,
        const KernelVec3& position,
        const KernelQuat& rotation);
    bool server_set_entity_velocity(NetId net_id, const KernelVec3& velocity);
    bool server_set_entity_state(
        NetId net_id,
        std::uint16_t animation_state,
        std::uint32_t visual_flags);
    bool server_set_entity_health(NetId net_id, std::uint16_t hp);
    bool server_revive_entity(
        NetId net_id,
        float lift_meters,
        std::uint32_t invulnerable_ticks);
    bool server_set_entity_movement_collision_mask(
        NetId net_id,
        std::uint32_t movement_collision_mask);
    bool server_set_fall_death_height(float height_meters);
    bool server_apply_status_effect(
        NetId net_id,
        std::uint32_t status_effect_id,
        std::uint32_t duration_ticks);
    bool server_remove_status_effect(NetId net_id, std::uint32_t status_effect_id);
    bool server_mount_entity(
        NetId rider_net_id,
        NetId mount_net_id,
        std::uint32_t thrown_recovery_ticks);
    bool server_set_entity_portal_blocked(NetId net_id, bool blocked);
    float fall_death_height() const { return fall_death_height_; }
    bool server_submit_entity_input(NetId net_id, const KernelPlayerInput& input);
    bool server_enqueue_entity_transform(
        std::uint32_t command_source,
        NetId net_id,
        const KernelVec3& position,
        const KernelQuat& rotation);
    bool server_enqueue_entity_velocity(
        std::uint32_t command_source,
        NetId net_id,
        const KernelVec3& velocity);
    bool server_enqueue_entity_state(
        std::uint32_t command_source,
        NetId net_id,
        std::uint16_t animation_state,
        std::uint32_t visual_flags);
    bool server_enqueue_entity_input(
        std::uint32_t command_source,
        NetId net_id,
        const KernelPlayerInput& input);
    bool server_enqueue_entity_shelter(
        std::uint32_t command_source,
        NetId net_id,
        NetId shelter_net_id);
    bool server_enqueue_entity_charge(
        std::uint32_t command_source,
        NetId net_id,
        const KernelVec3& direction,
        float speed_meters_per_second,
        std::uint32_t duration_ticks,
        std::uint8_t weapon_id);
    bool server_enqueue_entity_leap(
        std::uint32_t command_source,
        NetId net_id,
        const KernelVec3& destination,
        std::uint32_t airtime_ticks,
        std::uint32_t fall_ticks,
        float apex_meters);
    bool server_set_entity_combat_state(
        NetId net_id,
        const KernelCombatStateDefinition& combat_state);
    bool server_set_entity_actor_template(
        NetId net_id,
        std::uint32_t actor_template_id);
    bool server_set_entity_vision_config(
        NetId net_id,
        const KernelAgentVisionConfig& vision_config);
    bool server_clear_entity_vision_config(NetId net_id);
    bool server_set_entity_weapon_mechanics(
        NetId net_id,
        const KernelWeaponMechanicsDefinition& weapon_mechanics);
    bool server_clear_entity_weapon_mechanics(
        NetId net_id,
        std::uint8_t weapon_id);
    bool server_get_entity_weapon_mechanics(
        NetId net_id,
        std::uint8_t weapon_id,
        KernelWeaponMechanicsDefinition* out_weapon_mechanics) const;
    bool get_catalog_weapon_definition(
        std::uint8_t weapon_id,
        KernelWeaponMechanicsDefinition* out_definition) const;
    bool client_query_lock_targets(
        std::uint8_t weapon_id,
        KernelVec3 origin,
        KernelVec3 aim,
        std::uint32_t action_instance_id,
        std::uint16_t commit_index,
        KernelLockSelection* out_selection) const;
    std::uint32_t poll_lock_strike_events(
        KernelLockStrikeEvent* out_events,
        std::uint32_t max_events);
    std::uint32_t get_lock_missiles(
        KernelLockMissileView* out_missiles,
        std::uint32_t max_missiles) const;
    bool server_get_homing_state(
        NetId net_id,
        KernelHomingState* out_state) const;
    bool server_get_entity_state(
        NetId net_id,
        KernelServerEntityState* out_state) const;
    bool server_get_projectile_launch_position(
        NetId net_id,
        KernelVec3* out_position) const;
    // Whether a server-side projectile is derived, and so never sent.
    bool is_derived_projectile(NetId net_id) const;
    // Whether a server-side projectile is a stationary marker: it never
    // moves, so after its spawn record there is nothing to put in a snapshot.
    bool is_stationary_marker_projectile(NetId net_id) const;
    bool server_get_entity_aim_point(
        NetId net_id,
        KernelVec3* out_position) const;
    std::uint32_t server_query_entities(
        EntityType entity_type_filter,
        KernelServerEntityState* out_states,
        std::uint32_t max_states) const;

private:
    friend class EntityLifecycleSystem;
    friend class EntityStateSystem;
    friend class ActivationSystem;
    friend class ItemGameplaySystem;
    friend class CollisionTriggerSystem;
    friend class OverlapTriggerSystem;
    friend class MovementSystem;
    friend class KernelRpcDispatcher;
    friend class KernelRpcWorldHandlers;
    friend class simulation::Dispatcher;

    struct ByteTokenBucket {
        std::uint64_t tokens = 0;
        std::uint64_t refill_remainder = 0;
        std::uint64_t last_refill_time_us = 0;
        bool initialized = false;
    };

    struct PeerSession {
        PeerId peer = 0;
        NetId player = 0;
        std::uint32_t last_processed_input_seq = 0;
        bool welcomed = false;
        std::unordered_set<NetId> relevant_entities;
        // Which player this is, 1..N: the lowest number no other session held
        // when this one was created (RenderEntityState::player_number). Freed
        // with the session.
        std::uint8_t player_number = 0;
        std::uint32_t action_instance_high_water = 0;
        std::uint32_t active_action_instance_id = 0;
        std::uint32_t active_action_template_id = 0;
        std::uint16_t active_action_binding_id = 0;
        std::uint16_t active_action_commit_count = 0;
        std::unordered_map<std::uint32_t, KernelLocalActionResult>
            recent_action_results;
        std::vector<std::uint32_t> recent_action_result_order;
        std::vector<KernelLocalActionResult> pending_action_results;
        // Whose turn it is in the agent and projectile sections. The stamp
        // is the send sequence at which this session last received that net
        // id, and zero means never sent, so a newcomer always outranks
        // everything already being served. Keyed on net id rather than on a
        // position in the relevant list: entities enter and leave that list
        // constantly, and an index would hand every entity behind the change
        // somebody else's turn.
        std::uint64_t snapshot_send_sequence = 0;
        // One queue for everything, not one per snapshot section. Sections used
        // to be served in a fixed order, so whichever came first took the whole
        // budget and the ones behind it got nothing -- with a crowd of agents
        // relevant, no projectile ever reached the client.
        std::unordered_map<NetId, std::uint64_t> last_sent_sequence;
        std::unordered_map<KernelInventoryContainerId, std::uint64_t>
            inventory_revisions;
        std::uint32_t pending_clock_sync_nonce = 0;
        std::uint64_t pending_clock_sync_server_time_us = 0;
        // Steady-clock time the pending ping left, for the round trip. The
        // server clock only moves a tick at a time, so it measured rtt in
        // whole ticks. Zero when unset; rtt then falls back to tick time.
        std::uint64_t pending_clock_sync_wall_time_us = 0;
        std::uint64_t last_clock_sync_sent_server_time_us = 0;
        std::uint64_t last_clock_sync_rtt_us = 0;
        std::uint64_t last_clock_sync_jitter_us = 0;
        std::int64_t clock_offset_us = 0;
        bool has_clock_sync = false;
        ByteTokenBucket remote_presentation_budget;
        KernelPlayerInput latest_movement_input{};
        std::uint32_t last_received_input_seq = 0;
        std::uint64_t last_movement_input_server_time_us = 0;
        bool has_received_input = false;
        bool has_movement_input = false;
        std::unordered_set<NetId> out_of_range_projectiles;
        // State the transport refused to take for this session. Each of these
        // is sent only when it changes, so a refusal left the client on the
        // old value until the next change; they are offered again instead.
        // A prop is rebuilt from its current state when it is retried.
        std::unordered_set<NetId> prop_state_retries;
        bool status_effect_state_retry = false;
    };

    // A step, addressed to the entity whose leg took it. The event itself is
    // entity-agnostic, so replication has to carry the net id alongside it.
    struct PendingLocomotionStep {
        NetId net_id = 0;
        LocomotionStepEvent event;
        // Updates this step has waited without becoming applicable. Staleness
        // is measured in how long it has been HELD, never in how old its tick
        // is: a baseline is an already-finished step and is therefore ancient
        // by construction, so a tick-age window would throw it away before the
        // follower ever reached a tick on which to apply it.
        std::uint32_t held_updates = 0;
    };

    struct ClientReplicatedEntity {
        NetId net_id = 0;
        EntityType type = EntityType::kUnknown;
        ActorType actor_type = ActorType::kUnknown;
        PeerId owner_peer = 0;
        // The actor this entity was fired by, from the projectile spawn batch.
        // A beam hangs off it: its origin and aim are not replicated, so the
        // shooter is the only thing that says where it starts and points.
        NetId owner_net_id = 0;
        // The cast a projectile came from, from its spawn batch. A compact
        // snapshot record does not name it and a stationary marker is in no
        // snapshot at all, so this is what the render state reports.
        std::uint32_t action_instance_id = 0;
        std::uint32_t actor_template_id = 0;
        std::uint32_t entity_template_id = 0;
        std::uint32_t projectile_template_id = 0;
        std::uint32_t collider_template_id = 0;
        std::uint32_t item_template_id = 0;
        KernelItemInstanceId item_instance_id = 0;
        std::uint8_t world_item_mode = KernelWorldItemMode_Placed;
        NetId carrier_entity_id = 0;
        glm::vec3 position{0.0f, 0.0f, 0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 velocity{0.0f, 0.0f, 0.0f};
        // Last replicated aim, kept so a beam whose shooter has dropped out of
        // this snapshot still has an aim to hang off.
        glm::vec3 aim_direction{1.0f, 0.0f, 0.0f};
        std::uint32_t snapshot_tick = 0;
        std::uint16_t hp = 0;
        std::uint16_t max_hp = 0;
        bool hp_known = false;
        std::uint32_t prop_state_tick = 0;
        std::uint8_t prop_state_fields = 0;
        bool has_prop_state = false;
        // Where a thrown prop's flight was last anchored, and when. A throw is
        // closed-form on the server -- projectile_position_at over spawn,
        // velocity, gravity and age -- and the reliable prop-state record the
        // throw emits carries that initial condition on its own channel, off
        // the snapshot budget. Kept apart from `position`/`velocity`, which the
        // render pass overwrites with whatever the last snapshot sampled: the
        // anchor has to survive those writes to be worth anything.
        glm::vec3 thrown_anchor_position{0.0f, 0.0f, 0.0f};
        glm::vec3 thrown_anchor_velocity{0.0f, 0.0f, 0.0f};
        std::uint32_t thrown_anchor_tick = 0;
        bool has_thrown_anchor = false;
        // The tick a flight ended on the authority -- it landed, was caught or
        // was placed -- kept alongside the anchor so the flight is still drawn
        // until the render instant reaches that tick. The record announcing it
        // arrives a full interpolation delay before the drawing does; applying
        // it on arrival cut the throw short and jumped the prop onto its
        // landing spot.
        std::uint32_t thrown_flight_end_tick = 0;
        bool has_thrown_flight_end = false;
        // The tick a server-only projectile was spawned on, so it is not drawn
        // before the world timeline reaches it (has_spawn_tick set). For a
        // prop, its lifecycle spawn from the spawn packet, reported in its
        // render state only; has_spawn_tick stays false.
        std::uint32_t spawn_tick = 0;
        bool has_spawn_tick = false;
        // An actor's building and seat as of the last snapshot that carried
        // it, so a frame drawn without a fresh record does not show an
        // occupant standing outside.
        NetId shelter_net_id = 0;
        std::uint8_t shelter_seat = 0;
        // What a player holds, as of the last record that said (schema 28).
        bool has_held_weapon = false;
        std::uint8_t held_weapon_id = KERNEL_HELD_WEAPON_NONE;
        // A player's number, as of the last record that carried it (schema 33).
        std::uint8_t player_number = 0;
        bool active = false;
    };

    // A despawn held back until the render instant reaches its tick; see
    // handle_client_despawn.
    struct DeferredDespawn {
        NetId net_id = 0;
        std::uint32_t server_tick = 0;
        std::uint32_t reason = 0;
        NetId instigator_net_id = 0;
    };

    struct PendingPredictionInput {
        KernelPlayerInput input{};
        std::uint32_t prediction_tick = 0;
        // This input pressed InputButton_MoveJump, rather than held it.
        bool jump_pressed = false;
    };

    struct ClientEntityTombstone {
        std::uint32_t tick = 0;
        std::uint32_t reason = KernelDespawnReason_Destroyed;
    };

    struct PredictedProjectile {
        std::uint64_t entity_id = 0;
        NetId net_id = 0;
        PeerId owner_peer = 0;
        std::uint32_t input_seq = 0;
        std::uint32_t action_instance_id = 0;
        std::uint32_t spawn_tick = 0;
        std::uint32_t age_ticks = 0;
        glm::vec3 position{0.0f, 0.0f, 0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 velocity{0.0f, 0.0f, 0.0f};
        glm::vec3 spawn_position{0.0f, 0.0f, 0.0f};
        glm::vec3 initial_velocity{0.0f, 0.0f, 0.0f};
        glm::vec3 gravity{0.0f, 0.0f, 0.0f};
        ProjectileMotionModel motion_model = ProjectileMotionModel::kLinear;
        std::uint32_t max_lifetime_ticks = 0;
        std::uint32_t projectile_template_id = 0;
        std::uint32_t collider_template_id = 0;
        std::uint8_t sync_mode = KernelProjectileSyncMode_HybridDeterministicThenSnapshot;
        glm::vec3 correction_offset{0.0f, 0.0f, 0.0f};
        bool bound = false;
        bool locally_terminated = false;
        // Ticks since the authority's spawn tick, counted the way it counts
        // them. age_ticks cannot stand in: a snapshot re-bases the flight and
        // restarts it. Only a standard projectile ends on it; an area effect
        // and a beam have their lifetimes kept by other systems.
        std::uint32_t lifetime_elapsed_ticks = 0;
        bool ends_on_lifetime = false;
        // Hidden because it went into another actor's drawn hit volume, and
        // still flown underneath: until lifetime_elapsed_ticks reaches this,
        // the authority's despawn is expected. If it has not come by then the
        // authority saw a miss, and the projectile is shown again where it
        // has flown to since.
        bool hidden_by_actor_hit = false;
        std::uint32_t actor_hit_reveal_tick = 0;
        bool actor_hit_prediction_spent = false;
        // Ground followers only. Ticks left before it starts: one whose spawn
        // record arrives before the render timeline has reached its spawn tick
        // waits, hidden and unmoved, until it has -- so it is drawn on the
        // timeline the actors it pulls are drawn on.
        std::uint32_t hold_ticks = 0;
        // Which commit of its action and which pellet of that commit it is,
        // as the authority's spawn record names them (packet schema 31): a
        // held or burst fire puts every shot under one action instance id,
        // and only these tell its shots apart.
        std::uint16_t commit_index = 0;
        std::uint8_t burst_index = 0;
    };

    // One throw this client requested, from the request until the prop it
    // became is gone or back on the world timeline. Times are microseconds on
    // the prediction timeline (prediction_timeline_now_us), which counts in
    // server ticks as the prediction does.
    struct PredictedThrow {
        std::uint64_t request_id = 0;
        // Its own until the outcome names the prop; then the prop's, so that
        // the view Unity keeps for it is the one the prop is drawn in when
        // it is handed back.
        std::uint64_t entity_id = 0;
        NetId net_id = 0;
        std::uint32_t item_template_id = 0;
        ProjectileMotionModel motion_model = ProjectileMotionModel::kParabolic;
        glm::vec3 gravity{0.0f, 0.0f, 0.0f};
        glm::vec3 origin{0.0f, 0.0f, 0.0f};
        glm::vec3 velocity{0.0f, 0.0f, 0.0f};
        std::uint64_t start_us = 0;
        std::uint64_t submitted_client_us = 0;
        // Where this client saw it strike, until the authority says where
        // the flight ended.
        bool landed = false;
        std::uint64_t landed_us = 0;
        glm::vec3 landed_position{0.0f, 0.0f, 0.0f};
        // Client local time the landing was on screen; for the gap log.
        std::uint64_t landed_client_us = 0;
        // Whether the authority's blast has been matched to this landing.
        bool blast_reported = false;
        std::uint64_t swept_until_us = 0;
        // Whether the curve has been re-based on the authority's anchor.
        bool anchored = false;
        glm::vec3 correction_offset{0.0f, 0.0f, 0.0f};
    };

    // An own throw whose prop the authority has removed, kept briefly so a
    // blast arriving after the despawn can still be matched to its landing
    // for the gap log (W6 follow-up measurement).
    struct RecentOwnThrowEnd {
        bool valid = false;
        NetId net_id = 0;
        bool landed = false;
        bool blast_reported = false;
        glm::vec3 landed_position{0.0f, 0.0f, 0.0f};
        std::uint64_t landed_client_us = 0;
        std::uint64_t ended_client_us = 0;
    };

    struct VisionRuntimeState {
        KernelVisionStateView view{};
        bool has_last_seen_target = false;
    };

    struct ReceiveSequenceState {
        std::uint32_t last_sequence = 0;
        std::uint64_t received_count = 0;
    };

    struct GameplayCatalogTransfer {
        std::size_t offset = 0;
    };

    // One primary-fire commit this client predicted, charged against the
    // magazine until a snapshot's last_processed_input_seq reaches the input
    // that caused it. Keyed by input rather than by tick because that is the
    // one clock both sides agree on: the server consumes inputs in order, and a
    // snapshot says exactly how far it got.
    struct PredictedAmmoSpend {
        std::uint32_t input_seq = 0;
        std::uint32_t action_instance_id = 0;
        std::uint8_t weapon_id = 0;
        std::uint16_t cost = 0;
    };

    // The own player's weapon block from the newest owner snapshot that carried
    // one. A snapshot without the block leaves it alone: the block is missing
    // because the server had nothing to report, not because the value changed.
    struct AuthoritativeLocalWeapon {
        bool valid = false;
        std::uint32_t server_tick = 0;
        std::uint8_t active_weapon_slot = 0;
        std::uint8_t flags = 0;
        std::uint16_t ammo = 0;
        // The weapon in hand by id (schema 28), for a client with no loadout
        // of its own to turn the slot into one; KERNEL_HELD_WEAPON_NONE if
        // the record did not say.
        std::uint8_t held_weapon_id = KERNEL_HELD_WEAPON_NONE;
    };

    // Unacknowledged spends are bounded by the input window the server has not
    // caught up with, which is a handful of snapshots. The cap only matters if
    // acknowledgement stops altogether, and then the oldest are the least true.
    static constexpr std::size_t kMaxPredictedAmmoSpends = 256;

    struct OutstandingPredictedAction {
        std::uint32_t action_instance_id = 0;
        std::uint64_t last_activity_us = 0;
        std::uint16_t confirmed_commit_count = 0;
        std::uint16_t binding_id = 0;
        std::uint8_t weapon_id = 0;
        std::uint32_t action_template_id = 0;
        std::uint32_t primary_gate_before = 0;
        std::uint32_t last_authoritative_commit_tick = 0;
        std::uint16_t ammo_before = 0;
        NetId active_effect_before = 0;
        std::uint32_t pending_authoritative_tick = 0;
        bool terminal_correction = false;
    };

    struct PendingRemotePresentation {
        std::uint32_t batch_server_tick = 0;
        std::uint32_t expire_tick = 0;
        KernelRemoteActionPresentationEvent event{};
        // Client local time the batch arrived, for the stale diagnostics.
        std::uint64_t received_client_us = 0;
    };

    // Why remote presentation records go stale (W4). Counted per window and
    // written to the log once a window that dropped anything closes; the
    // public KernelNetworkStats only carries the total.
    struct RemotePresentationStaleDiagnostics {
        static constexpr std::size_t kEventTypes = 8;
        std::uint64_t window_start_us = 0;
        bool window_started = false;
        // Dropped on arrival: the newest snapshot was already past expiry.
        std::array<std::uint32_t, kEventTypes> arrival_dropped{};
        std::uint32_t arrival_max_late_ticks = 0;
        // How far the batch's own tick trailed the newest snapshot.
        std::uint32_t arrival_max_batch_age_ticks = 0;
        // Dropped while waiting for render time to reach them.
        std::array<std::uint32_t, kEventTypes> pending_dropped{};
        std::uint32_t pending_max_late_ticks = 0;
        std::uint64_t pending_max_wait_us = 0;
        // Released in time, and the smallest margin any had left.
        std::uint32_t released = 0;
        std::uint32_t released_min_margin_ticks = UINT32_MAX;
        // How unevenly the host drains: the widest gap between two releases
        // in client time, and the largest render-time step between them.
        bool has_last_release = false;
        std::uint64_t last_release_client_us = 0;
        std::uint64_t last_release_render_server_us = 0;
        std::uint64_t release_max_gap_us = 0;
        std::uint64_t release_max_render_step_us = 0;
    };

    struct RemotePresentationDedup {
        std::uint32_t actor_net_id = 0;
        std::uint32_t action_instance_id = 0;
        std::uint32_t status_instance_id = 0;
        std::uint16_t stack_count = 0;
        std::uint16_t commit_index = 0;
        std::uint8_t event_type = 0;
        std::uint32_t event_tick = 0;
        std::uint32_t expire_tick = 0;
    };

    struct PendingFirstPhysicsActor {
        std::uint32_t spawn_tick = 0;
        bool warning_reported = false;
    };

    void push_event(
        KernelEventType type,
        NetId net_id = 0,
        PeerId peer_id = 0,
        std::uint32_t code = 0,
        NetId related_net_id = 0);
    void register_actor_for_first_physics(NetId net_id);
    bool is_actor_pending_first_physics(NetId net_id) const;
    void filter_pending_first_physics_actors(WorldSnapshot* snapshot) const;
    void reset_runtime_state(KernelMode mode);
    bool prepare_server_physics(
        std::unique_ptr<physics::PhysicsWorld>* out_world);
    void clear_client_action_sync_state();
    void poll_transport();
    void poll_client_transport();
    void send_gameplay_catalog_manifest_request();
    void handle_server_gameplay_catalog_manifest_request(
        const TransportEvent& transport_event);
    void handle_server_gameplay_catalog_bundle_request(
        const TransportEvent& transport_event);
    void handle_client_gameplay_catalog_manifest(
        const TransportEvent& transport_event);
    void handle_client_gameplay_catalog_bundle_chunk(
        const TransportEvent& transport_event);
    void handle_client_gameplay_catalog_sync_error(
        const TransportEvent& transport_event);
    void pump_gameplay_catalog_transfers();
    void fail_gameplay_catalog_sync(KernelGameplayCatalogSyncError error);
    void handle_server_disconnect(const TransportEvent& transport_event);
    void handle_client_disconnect(PeerId peer);
    void handle_client_reliable_event(const TransportEvent& transport_event);
    void handle_client_status_effect_state(
        const StatusEffectStatePacket& packet);
    void handle_client_local_action_results(
        const LocalActionResultBatchPacket& packet);
    void handle_client_remote_action_presentation(
        const TransportEvent& transport_event);
    void handle_client_projectile_spawn_batch(
        const ProjectileSpawnBatchPacket& packet);
    void handle_client_template_update(const EntityTemplateUpdatePacket& packet);
    void handle_client_ping_pong(const TransportEvent& transport_event);
    void handle_server_ping_pong(const TransportEvent& transport_event);
    bool apply_welcome(const WelcomePacket& welcome);
    void apply_client_clock_offset_sample(std::int64_t sample_offset_us);
    void handle_client_spawn(const EntitySpawnPacket& packet);
    void handle_client_despawn(const EntityDespawnPacket& packet);
    void clear_client_session();
    void simulate_tick();
    void update_legged_locomotion(
        const std::vector<QueuedInput>& movement_inputs,
        float fixed_delta_seconds);
    // Drives the legs of entities this kernel only ever sees through snapshots.
    // It never grounds or gaits them: it replays the steps the authority took,
    // which arrive through enqueue_replicated_locomotion_step. Stepping happens
    // in server-tick space against roots read out of the snapshot buffer, so the
    // poses it records line up with the roots presentation will compose them
    // onto, exactly as they do on the authoritative side.
    void update_follower_locomotion();
    void step_follower_locomotion_tick(std::uint32_t server_tick);
    // Hands a replicated step to the follower path. Steps whose tick has not
    // been reached yet are held; ones already in the past are applied on the
    // next stepped tick, which resumes the swing mid-arc rather than replaying
    // it late.
    void enqueue_replicated_locomotion_step(
        NetId net_id,
        const LocomotionStepEvent& event);
    void finalize_simulated_projectile_destructions(
        std::size_t first_event,
        std::size_t last_event,
        const std::vector<NetId>& actors_before_tick);
    bool enqueue_simulation_command(const simulation::Command& command);
    std::size_t simulation_command_capacity() const;
    std::size_t drain_simulation_commands();
    void record_simulation_tick_cost(
        std::uint64_t cost_us,
        std::size_t queue_depth,
        std::size_t processed_command_count);
    void release_presentable_events();
    void release_remote_action_presentation_events();
    void report_remote_presentation_stale_diagnostics();
    void report_own_throw_end(NetId net_id);
    void report_own_throw_blast(
        NetId blast_net_id,
        std::uint32_t projectile_template_id,
        const glm::vec3& spawn_position);
    void broadcast_combat_events(std::size_t first_event, std::size_t last_event);
    void advance_predicted_projectile_corrections(float delta_seconds);
    // W6: a throw this client makes is drawn on its own timeline -- the one
    // its player is drawn on -- from the moment it is requested, not a round
    // trip and an interpolation delay later on the world timeline.
    std::uint64_t prediction_timeline_now_us() const;
    void begin_predicted_throw(const KernelGameplayRequest& request);
    void handle_predicted_throw_outcome(const KernelGameplayRequestOutcome& outcome);
    void advance_predicted_throws(float fixed_delta_seconds);
    bool predicted_throw_position(
        const PredictedThrow& predicted_throw,
        std::uint64_t time_us,
        glm::vec3* out_position,
        glm::vec3* out_velocity) const;
    void append_predicted_throw_render_states();
    bool is_predicted_throw_net_id(NetId net_id) const;
    void advance_local_presentation(float delta_seconds);
    glm::vec3 predicted_local_simulation_position(
        std::uint64_t client_time_us) const;
    glm::vec3 predicted_local_render_position() const;
    void rebuild_render_states();
    bool render_states_from_snapshot() const;
    void rebuild_render_states_at_time(std::uint64_t client_render_time_us);
    void rebuild_skeleton_presentation_at_time(
        std::uint64_t client_render_time_us,
        bool host_time = true);
    std::size_t skeleton_pose_history_capacity() const;
    void rebuild_render_states_from_world();
    void rebuild_render_states_from_snapshot(std::uint64_t client_render_time_us);
    void report_render_state_overflow_if_needed();
    void handle_client_snapshot(WorldSnapshot snapshot);
    void resolve_client_beam_geometry(WorldSnapshot* snapshot) const;
    void store_client_snapshot(WorldSnapshot snapshot);
    bool client_snapshot_entity_is_tombstoned(
        NetId net_id,
        std::uint32_t snapshot_tick) const;
    bool snapshot_entity_has_required_metadata(const EntitySnapshot& entity) const;
    bool prepare_static_collision_scene(
        const KernelStaticCollisionSceneConfig& config,
        std::vector<std::uint8_t>* out_scene) const;
    void commit_static_collision_scene(
        std::vector<std::uint8_t> scene,
        const KernelStaticCollisionSceneConfig& config);
    // Loads every occupied slot, and every slot's player barriers, into
    // `world`; false (with the first error) if one does not load.
    bool load_static_scene_slots(
        physics::PhysicsWorld* world,
        std::string* error) const;
    // Puts `slot`'s player barriers into `world`, replacing any already there.
    bool load_player_barriers(
        physics::PhysicsWorld* world,
        std::uint32_t slot,
        std::string* error) const;
    // Takes `count` barrier bodies of `slot` out of `world`.
    static void remove_player_barriers(
        physics::PhysicsWorld* world,
        std::uint32_t slot,
        std::size_t count);
    void diagnose_client_snapshot_metadata_waits();
    std::uint32_t local_knockdown_recovery_ticks() const;
    void adopt_authoritative_impulse_lockout(
        const EntitySnapshot& authoritative,
        std::uint32_t snapshot_tick);
    void adopt_authoritative_suspension(const EntitySnapshot& authoritative);
    void adopt_authoritative_hover(const EntitySnapshot& authoritative);
    void reconcile_local_prediction(const WorldSnapshot& snapshot);
    void apply_authoritative_local_weapon(const WorldSnapshot& snapshot);
    void record_predicted_ammo_spend(
        std::uint32_t input_seq,
        std::uint32_t action_instance_id,
        std::uint8_t weapon_id,
        std::uint16_t cost);
    void drop_predicted_ammo_spends(
        std::uint32_t action_instance_id,
        std::uint32_t keep_count);
    void reconcile_predicted_projectiles(const WorldSnapshot& snapshot);
    bool emit_client_input_for_tick();
    void process_client_input_command(PeerId peer, const KernelPlayerInput& input);
    bool cache_server_movement_input(
        PeerSession* session,
        const KernelPlayerInput& input,
        std::uint64_t received_server_time_us);
    std::vector<QueuedInput> build_effective_movement_inputs(
        std::uint64_t server_time_us);
    void acknowledge_simulated_movement_inputs(
        const std::vector<QueuedInput>& inputs);
    void predict_local_input(const KernelPlayerInput& input);
    bool prepare_prediction_physics();
    bool build_local_character_movement_config(
        movement_solver::CharacterMovementConfig* out_config);
    bool sync_prediction_actor_proxies(
        const WorldSnapshot& snapshot,
        std::uint32_t prediction_tick);
    bool step_local_character_prediction(
        const KernelPlayerInput& input,
        std::uint32_t prediction_tick,
        bool jump_pressed = false);
    void fail_client_prediction(std::string_view diagnostic);
    bool predict_local_action(const KernelPlayerInput& input);
    void predict_local_projectile(const KernelPlayerInput& input);
    KernelPlayerInput prepare_client_input(const KernelPlayerInput& input);
    std::uint64_t client_local_action_time_us() const;
    std::uint64_t current_server_time_us() const;
    std::uint64_t convert_client_action_time_to_server_time(
        PeerId peer,
        std::uint64_t client_action_time_us,
        std::uint64_t received_server_time_us) const;
    std::uint64_t uncompensated_action_time_us(const QueuedInput& queued_input) const;
    std::uint64_t clamp_compensated_action_time_us(
        std::uint64_t action_server_time_us,
        std::uint64_t received_server_time_us) const;
    std::uint64_t compensated_action_time_us(const QueuedInput& queued_input) const;
    bool client_render_server_time_us(
        std::uint64_t client_render_time_us,
        std::uint64_t* out_server_time_us) const;
    std::uint64_t render_target_server_time_us(
        std::uint64_t client_render_time_us) const;
    std::uint32_t ground_follower_render_tick(std::uint32_t server_now_tick) const;
    // A snapshot for server_tick arrived at client_time_us (the clock that clock
    // sync is learnt on). Sizes the interpolation delay.
    void note_client_snapshot_arrival(std::uint32_t server_tick, std::uint64_t client_time_us);
    // How far behind the clock-sync estimate of the server's present the world
    // timeline is drawn.
    std::uint64_t interpolation_delay_us() const;
    void advance_render_clock(
        std::uint64_t client_render_time_us,
        bool host_time = true);
    std::uint32_t copy_render_states_at_time(
        std::uint64_t client_render_time_us,
        bool host_time,
        RenderEntityState* out_states,
        std::uint32_t max_states);
    bool build_interpolated_snapshot(
        std::uint64_t client_render_time_us,
        WorldSnapshot* out_snapshot) const;
    bool build_interpolated_snapshot_for_server_time(
        std::uint64_t target_server_time_us,
        WorldSnapshot* out_snapshot) const;
    void append_predicted_local_render_state();
    void append_predicted_projectile_render_states();
    void advance_predicted_projectiles(float fixed_delta_seconds);
    std::uint32_t local_prediction_server_tick(std::uint32_t snapshot_tick) const;
    std::uint32_t rewind_tick_for_input(const QueuedInput& queued_input) const;
    std::uint64_t entity_id_for_net_id(NetId net_id);
    std::uint64_t allocate_predicted_entity_id();
    bool has_predicted_projectile_net_id(NetId net_id) const;
    // A shot this client predicted that no spawn or snapshot has named yet
    // (no net id), by the commit and pellet it was predicted as.
    PredictedProjectile* find_unspawned_prediction(
        PeerId owner_peer,
        std::uint32_t action_instance_id,
        std::uint16_t commit_index,
        std::uint8_t burst_index);
    // The one unnamed prediction of an action, when it has exactly one: a
    // snapshot names no commit or pellet, so it can bind only that.
    PredictedProjectile* find_sole_unspawned_prediction(
        PeerId owner_peer,
        std::uint32_t action_instance_id);
    PredictedProjectile* find_predicted_projectile_by_net_id(NetId net_id);
    // Whether this commit of the action already has its shots here, predicted
    // or built from the authority's spawns.
    bool has_projectiles_of_commit(
        PeerId owner_peer,
        std::uint32_t action_instance_id,
        std::uint16_t commit_index) const;
    void publish_snapshot();
    // The whole world at this tick, before any session's filter. Built once per
    // snapshot interval and handed to every session's build_relevant_snapshot:
    // building it per session cost sessions x entities on every interval.
    WorldSnapshot build_shared_world_snapshot(std::uint32_t server_time_ms) const;
    WorldSnapshot build_relevant_snapshot(
        const PeerSession& session,
        const WorldSnapshot& world_snapshot) const;
    // Builds its own world snapshot; for callers with one session to ask about.
    WorldSnapshot build_relevant_snapshot(
        const PeerSession& session,
        std::uint32_t server_time_ms) const;
    bool is_entity_relevant_to_session(
        const PeerSession& session,
        const EntitySnapshot& entity,
        const EntitySnapshot* player_entity) const;
    void sync_session_relevance(
        PeerSession* session,
        const WorldSnapshot& snapshot);
    bool is_dormant_placed_prop(NetId net_id) const;
    float entity_bounding_radius(NetId net_id) const;
    // False when the transport refused the spawn, which then has to be offered
    // again: nothing else will ever tell the session the entity exists.
    bool send_entity_spawn(PeerId peer, const EntitySnapshot& entity);
    bool send_projectile_spawn_batch(PeerId peer, const EntitySnapshot& entity);
    bool send_entity_despawn(
        PeerId peer,
        NetId net_id,
        std::uint32_t reason,
        NetId instigator_net_id = 0);
    void send_entity_template_update(
        PeerId peer,
        NetId net_id,
        std::uint32_t actor_template_id);
    void drop_unannounced_entities(
        const PeerSession& session,
        WorldSnapshot* snapshot) const;
    WorldSnapshot build_snapshot_send_set(
        PeerSession& session,
        const WorldSnapshot& relevant_snapshot,
        std::size_t byte_budget) const;
    void send_client_handshake();
    void send_clock_sync_ping(
        PeerSession* session,
        std::uint64_t server_time_us);
    void send_due_clock_sync_pings(std::uint64_t server_time_us);
    void send_reliable_event(PeerId peer, const KernelEvent& event);
    void send_status_effect_state(PeerSession* session, NetId target);
    void send_gameplay_request_outcome(
        PeerId peer,
        const KernelGameplayRequestOutcome& outcome);
    void flush_network_gameplay_request_outcomes();
    void flush_inventory_replication();
    bool send_inventory_snapshot(
        PeerSession* session,
        KernelInventoryContainerId container_id);
    // Who sees a container (K9): its owner, and whoever is inside the
    // building that owns it -- a camp's stock goes to its occupants only.
    bool can_observe_container(
        const PeerSession& session,
        const InventoryContainerRecord& container) const;
    std::vector<KernelInventoryContainerId> observed_containers(
        const PeerSession& session) const;
    bool send_inventory_container_closed(
        PeerSession* session,
        KernelInventoryContainerId container_id);
    void handle_client_inventory_container_closed(
        const InventoryContainerClosedPacket& packet);
    bool send_inventory_delta_batch(
        PeerSession* session,
        KernelInventoryContainerId container_id,
        std::span<const KernelInventoryDelta> deltas);
    void handle_client_inventory_delta_batch(
        const InventoryDeltaBatchPacket& packet);
    void handle_client_inventory_snapshot_page(
        const InventorySnapshotPagePacket& packet);
    // The render transform of a prop in flight, evaluated from its throw
    // anchor rather than read from the snapshot. False when the prop is not in
    // flight, has no anchor, or its template names no throw trajectory -- the
    // caller then falls back to the replicated sample. The render instant is a
    // server time, not a tick, so the prop moves every frame rather than once
    // per server tick.
    bool thrown_prop_render_transform(
        const ClientReplicatedEntity& replicated,
        std::uint64_t render_server_time_us,
        glm::vec3* out_position,
        glm::vec3* out_velocity) const;
    void handle_client_prop_state_change_batch(
        const PropStateChangeBatchPacket& packet);
    void handle_client_actor_impulse_batch(const ActorImpulseBatchPacket& packet);
    void handle_client_actor_teleport_batch(const ActorTeleportBatchPacket& packet);
    bool is_prop_in_flight_on_client(const ClientReplicatedEntity& entity) const;
    void release_deferred_flight_despawns();
    bool is_anchored_in_flight_prop(NetId net_id) const;
    std::uint32_t prop_throw_trajectory_template_id(
        std::uint32_t entity_template_id,
        std::uint32_t item_template_id) const;
    void request_inventory_snapshot(
        KernelInventoryContainerId container_id,
        std::uint64_t client_revision);
    void broadcast_reliable_event(const KernelEvent& event);
    void flush_prop_state_changes();
    void retry_status_effect_states();
    void flush_actor_impulses();
    void flush_actor_teleports();
    bool make_prop_state_change_record(
        NetId net_id,
        PropStateChangeRecord* out_record) const;
    // Flushes the steps this tick's solve committed to every session the
    // stepping entity is relevant to, and seeds a session that has just started
    // seeing an entity with where its feet currently are.
    void flush_locomotion_steps();
    // Which of the waiting lock records this snapshot carries: oldest first,
    // within kSnapshotLockRecordBudgetBytes, into the sending_* lists; the
    // rest wait for the next snapshot, and one past 255 ticks is dropped
    // (docs/LOCK_STRIKE_ACTION_PLAN.md D14).
    void choose_lock_records_to_send();
    // This session's share of the records being sent (D13): a weapon's
    // missiles whose shooter it sees, its own included; a graph's missiles
    // and strikes any of whose targets it sees, or whose origin is within its
    // player's relevance distance -- which also covers a strike that locked
    // nobody, and one whose targets died before its record's turn (D14).
    void lock_records_for(const PeerSession& session, WorldSnapshot* out) const;
    void handle_client_lock_missiles(const WorldSnapshot& snapshot);
    void handle_client_lock_strikes(const WorldSnapshot& snapshot);
    // A graph's strikes whose launch the render clock has reached, as lock
    // strike events for Unity to poll, alongside a weapon's.
    void release_graph_lock_strikes();
    void send_locomotion_steps(
        PeerSession* session,
        const LocomotionStepBatchPacket& packet);
    void send_locomotion_baseline(PeerSession* session, NetId net_id);
    void handle_client_locomotion_step_batch(
        const LocomotionStepBatchPacket& packet);
    void send_prop_state_changes(
        PeerSession* session,
        const PropStateChangeBatchPacket& packet);
    void prepare_server_action_intent(PeerSession* session, KernelPlayerInput* input);
    void finalize_server_action_outcomes(
        const std::vector<ActionOutcome>& outcomes);
    void queue_local_action_result(
        PeerSession* session,
        const KernelLocalActionResult& result);
    void flush_local_action_results(PeerSession* session);
    void queue_remote_presentation_from_events(
        std::size_t first_event,
        std::size_t last_event,
        const std::vector<NetId>& actors_before_tick);
    void queue_server_remote_presentation(
        const KernelRemoteActionPresentationEvent& event);
    void flush_remote_action_presentation(
        PeerSession* session,
        const std::vector<KernelRemoteActionPresentationEvent>& events);
    PeerSession* result_session_for_peer(PeerId peer);
    std::uint32_t next_packet_sequence(PeerId destination);
    void record_received_packet_sequence(const TransportEvent& transport_event);
    void record_sent_packet(
        std::uint32_t packet_size,
        SendMode mode,
        ChannelId channel);
    void record_packet_deserialization_cost(std::uint64_t cost_us);
    bool network_stats_enabled() const;
    bool detailed_network_stats_enabled() const;
    void refill_byte_token_bucket(
        ByteTokenBucket* bucket,
        std::uint64_t bytes_per_second,
        std::uint64_t now_us) const;
    void queue_hit_debug_records(
        const std::vector<ConfirmedDamage>& ready_damage);
    void handle_server_handshake(const TransportEvent& transport_event);
    void handle_server_session_message(const TransportEvent& transport_event);
    void handle_client_session_message(const TransportEvent& transport_event);
    PeerSession* find_session(PeerId peer);
    const PeerSession* find_session(PeerId peer) const;
    // The lowest player number no current session holds, or 0 when all 255
    // are taken.
    std::uint8_t lowest_free_player_number() const;
    // The number of the session that owns `peer`, the listen host's own
    // included, or 0.
    std::uint8_t player_number_for_peer(PeerId peer) const;
    void remove_session(PeerId peer);
    void materialize_entity_collider(NetId net_id);
    void materialize_entity_movement_collider(NetId net_id);
    void materialize_entity_trigger_collider(NetId net_id);
    // One collider per body box of an actor hit on those (ABI 117).
    void materialize_entity_body_boxes(NetId net_id);
    void sync_prediction_body_boxes(
        NetId net_id,
        const KernelEntityTemplateDefinition& entity_template,
        std::uint32_t layer_mask,
        physics::CollisionObjectKind kind,
        physics::CollisionLayer layer,
        const glm::vec3& root_position,
        const glm::quat& root_rotation,
        std::unordered_map<NetId, std::vector<std::uint32_t>>* proxies);
    void retire_prediction_body_boxes(
        const std::unordered_set<NetId>& current,
        std::unordered_map<NetId, std::vector<std::uint32_t>>* proxies);
    // Registers (or refreshes) one collider per bone the rig ares, from the
    // pose the solve just produced. Best-effort by contract: an actor whose
    // skeleton, template or solve is unavailable simply contributes no limbs.
    void materialize_entity_limb_colliders(
        NetId net_id,
        const KernelSkeletonBindingDefinition& skeleton,
        const RuntimeSkeletonAsset& skeleton_asset,
        const LocomotionState& locomotion_state);
    // How far this actor's bones reach outside its bounds, in metres; zero or
    // less when they all fit. Records the worst seen and warns once per actor.
    void check_limbs_inside_bounds(NetId net_id);
    // The same colliders on a client, for actors it only follows. Rebuilt from
    // follower_locomotion_states_ rather than carried in the snapshot: the
    // follower solve already produced the frames, so this costs no wire bytes.
    void sync_client_follower_limb_colliders();
    void sync_prediction_limb_proxies();
    void remove_prediction_limb_proxies(NetId net_id);
    void materialize_projectile_collider(NetId net_id);
    void sync_entity_colliders_from_world();
    // Narrowed to one entity, for the callers that moved exactly one thing.
    void sync_entity_colliders_from_world(NetId net_id);
    void refresh_collider_world_transform(ColliderInstance& collider);
    bool push_collider_into_physics(const ColliderInstance& collider);
    std::uint32_t collider_template_id_for_projectile_template(
        std::uint32_t projectile_template_id) const;
    std::uint32_t collider_template_id_for_actor_template(
        std::uint32_t actor_template_id) const;
    void sync_client_render_colliders();
    bool sync_prediction_local_hitbox();
    void sync_client_vision_states_from_snapshot(const WorldSnapshot& snapshot);
    void update_vision_states(float delta_seconds);

    KernelConfig config_;
    TickLoop tick_loop_;
    // Declared ahead of world_, and deliberately outside it: the catalog is
    // content loaded once, while a World is one session and is replaced every
    // time a server starts. world_ borrows this rather than copying it, so a
    // reset cannot leave the simulation reading a catalog the kernel no longer
    // agrees with -- there is only one.
    GameplayCatalogRuntime catalog_runtime_;
    World world_{true, &catalog_runtime_};
    // Client half: the derived projectiles this client was never sent, re-run
    // from the roots it was.
    DerivedChainPresenter derived_chains_;
    HistoryBuffer history_buffer_;
    DamagePipeline damage_pipeline_;
    std::uint32_t next_action_graph_sequence_ = 1;
    std::unordered_set<std::uint64_t> active_prop_collision_pairs_;
    std::unique_ptr<ITransport> transport_;
    ListenServerTransport* listen_server_transport_ = nullptr;
    std::vector<QueuedInput> pending_inputs_;
    std::vector<KernelEvent> events_;
    std::vector<KernelEntityLifecycleEvent> lifecycle_events_;
    // Host configuration, not runtime state: reset_runtime_state leaves it, so
    // a value set before the server starts survives the start.
    float fall_death_height_ = KERNEL_FALL_DEATH_HEIGHT_METERS;
    std::vector<KernelEvent> pending_presentation_events_;
    std::vector<KernelLocalActionResult> local_action_results_;
    std::vector<KernelRemoteActionPresentationEvent>
        remote_action_presentation_events_;
    std::vector<KernelRemoteActionPresentationEvent>
        pending_server_remote_presentations_;
    std::vector<PendingRemotePresentation>
        pending_remote_action_presentation_events_;
    RemotePresentationStaleDiagnostics remote_presentation_stale_diagnostics_;
    RecentOwnThrowEnd recent_own_throw_end_;
    std::vector<RemotePresentationDedup> remote_presentation_dedup_;
    std::vector<RenderEntityState> render_states_;
    std::vector<SkeletonPresentationPose> skeleton_presentation_poses_;
    std::unordered_map<NetId, LocomotionState> locomotion_states_;
    std::unordered_map<NetId, SkeletonPoseHistory> skeleton_pose_history_;
    // Legs reconstructed from replicated steps, for entities this kernel does
    // not simulate. Kept apart from locomotion_states_ so the authoritative
    // entry always wins where both exist (a listen server has both).
    std::unordered_map<NetId, LocomotionState> follower_locomotion_states_;
    // Steps delivered but not yet reached in server-tick time, and steps this
    // kernel's own solve committed this tick. The outbox is what a snapshot or
    // event channel will carry; nothing drains it over the wire yet.
    std::vector<PendingLocomotionStep> pending_follower_steps_;
    std::vector<PendingLocomotionStep> outgoing_locomotion_steps_;
    // The newest step of every leg, re-sent on the next few step flushes after
    // its own. The channel stays unreliable; this only stretches the loss a
    // step can survive from one packet to several, which matters because a
    // lost step leaves its leg planted behind the body until that leg steps
    // again. One entry per (entity, leg): a newer step replaces the older one,
    // which is then not worth sending at all.
    struct RecentLocomotionStep {
        PendingLocomotionStep step;
        std::uint32_t resends_left = 0;
    };
    std::vector<RecentLocomotionStep> recent_locomotion_steps_;
    // Lock-on missiles the weapon passes fired since the last snapshot. Their
    // hits are already scheduled; these are only reported, in the snapshot.
    std::vector<LockMissileLaunch> pending_lock_missiles_;
    // lock_strike repeats still to come (docs/LOCK_STRIKE_ACTION_PLAN.md D3,
    // D8): each keeps the command as first struck -- its position and
    // direction fixed -- and is taken again every repeat_interval_ticks,
    // locking afresh each time. Nothing ties one to the entity whose graph ran:
    // a bottle is gone after the first.
    struct PendingLockStrike {
        ActionLockStrikeCommand command;
        std::uint32_t next_tick = 0;
        std::uint16_t remaining = 0;
        // Which of the run's strikes is next, counting the first as zero;
        // its missiles carry it as their commit index.
        std::uint16_t strike_index = 0;
    };
    std::vector<PendingLockStrike> pending_lock_strikes_;
    // An instant lock_strike, as struck, waiting to be replicated
    // (SnapshotLockStrike).
    struct PendingLockStrikeRecord {
        NetId instigator_net_id = 0;
        std::uint32_t collider_template_id = 0;
        std::uint32_t projectile_template_id = 0;
        std::uint16_t strike_index = 0;
        std::uint32_t launch_tick = 0;
        glm::vec3 origin{0.0f};
        glm::vec3 direction{0.0f};
        std::uint8_t arc_count = 1;
        std::vector<NetId> target_net_ids;
    };
    std::vector<PendingLockStrikeRecord> pending_lock_strike_records_;
    // This snapshot's share of the two pending lists (choose_lock_records_to_send).
    std::vector<LockMissileLaunch> sending_lock_missiles_;
    std::vector<PendingLockStrikeRecord> sending_lock_strike_records_;
    // One strike of a lock_strike, the `strike_index`-th of its run.
    void strike_lock_once(
        World& world,
        DamagePipeline* damage_pipeline,
        const ActionLockStrikeCommand& command,
        std::uint16_t strike_index,
        std::uint64_t server_time_us);
    // The pending repeats due on this tick, each struck and rescheduled or
    // retired. The authority's alone.
    void run_due_lock_strikes(std::uint64_t server_time_us);
    // A client's lock-on missiles, from the server's records: what to draw and
    // when it lands. Kept until a little after arrival.
    struct ClientLockMissile {
        NetId shooter_net_id = 0;
        std::uint16_t commit_index = 0;
        NetId target_net_id = 0;
        std::uint32_t launch_tick = 0;
        std::uint32_t arrival_tick = 0;
        bool from_origin = false;
        glm::vec3 origin{0.0f};
        std::uint32_t projectile_template_id = 0;
    };
    std::vector<ClientLockMissile> client_lock_missiles_;
    // A graph's strikes as received, until the render clock reaches their
    // launch; kept a while after, so a duplicated packet is not drawn twice.
    struct ClientLockStrike {
        SnapshotLockStrike record;
        std::uint32_t launch_tick = 0;
        bool released = false;
    };
    std::vector<ClientLockStrike> client_lock_strikes_;
    // Remote lock_instant commits resolved as they were drawn, for Unity to
    // poll. Bounded: the oldest go first if nobody polls.
    std::vector<KernelLockStrikeEvent> client_lock_strike_events_;
    // A lock weapon's lock from one aim, on this client's drawn world. Both
    // the query export and the remote strikes come through here.
    bool resolve_client_lock(
        const WeaponMechanicsDefinition& weapon,
        NetId shooter_net_id,
        PeerId shooter_peer,
        const glm::vec3& origin,
        const glm::vec3& aim,
        std::uint32_t action_instance_id,
        std::uint16_t commit_index,
        KernelLockSelection* out_selection) const;
    // The catalog lock_instant weapon a fire action belongs to, or null. The
    // loader keeps that action to the one weapon.
    const WeaponMechanicsDefinition* catalog_lock_instant_for_fire_action(
        std::uint32_t action_template_id) const;
    void derive_lock_strikes(const KernelRemoteActionPresentationEvent& event);
    std::uint32_t follower_locomotion_tick_ = 0;
    bool has_follower_locomotion_tick_ = false;
    WorldSnapshot latest_snapshot_;
    WorldSnapshot latest_client_snapshot_;
    std::vector<WorldSnapshot> client_snapshot_buffer_;
    std::vector<PeerSession> peer_sessions_;
    PeerSession local_listen_session_;
    std::vector<ClientReplicatedEntity> client_replicated_entities_;
    // Entities a snapshot named before their spawn arrived, with the tick they
    // were first found waiting. Erased when the metadata arrives.
    std::unordered_map<NetId, std::uint32_t> client_metadata_timeout_reported_entities_;
    std::unordered_map<NetId, ClientEntityTombstone> client_despawned_entities_;
    std::unordered_map<NetId, RemoteKnockbackAnchor> client_knockback_anchors_;
    // The latest tick a portal moved each actor, as a client heard it:
    // interpolation cuts there instead of blending across the jump.
    std::unordered_map<NetId, std::uint32_t> client_teleport_ticks_;
    std::vector<DeferredDespawn> deferred_flight_despawns_;
    // The unrounded server instant the last render pass drew the world
    // timeline at; valid once has_client_render_time_ is set.
    std::uint64_t render_server_time_us_ = 0;
    // The world timeline's own clock, for a client with clock sync. It moves at
    // the rate real time does, bent by at most a tenth toward the target the
    // clock-sync estimate asks for, so a late snapshot stream no longer stops
    // the world at the newest snapshot and an offset correction no longer runs
    // it backwards. It may run past the newest snapshot by a bounded overrun.
    struct RenderClock {
        std::uint64_t render_us = 0;
        std::uint64_t last_client_time_us = 0;
        bool has = false;
        bool held = false;
        std::uint64_t held_since_client_time_us = 0;
        // Set by the first render call that names its time. From then on the
        // calls that don't (get_render_states, get_skeleton_render_states:
        // client_local_time_us_) read the clock without moving it -- two time
        // bases on one clock let the debug view's reads mask a host render
        // time seconds behind the kernel's.
        bool host_timed = false;
    };
    RenderClock render_clock_{};
    // Off draws the world timeline the way it was drawn before the render
    // clock: recomputed every frame and clamped to the newest snapshot. Only
    // render_clock_bench turns it off, to measure one against the other on the
    // same stream.
    bool render_clock_enabled_ = true;
    // How late snapshots arrive against the clock-sync estimate of the
    // server's present, as (client arrival time, lateness), newest last, the
    // last kSnapshotLatenessWindowUs of them; and the
    // interpolation delay sized from them; see interpolation_delay_us. The
    // estimate is learnt one way, server send to client receive, so it already
    // runs the mean latency behind: what is left here is the jitter around it,
    // a biased estimate, and packets queued behind others of their interval.
    std::deque<std::pair<std::uint64_t, std::int32_t>> snapshot_lateness_us_;
    std::uint64_t interpolation_delay_extra_us_ = 0;
    // Off holds the delay at two snapshot intervals, as it was before it was
    // sized from the stream. Only remote_actor_error_bench turns it off.
    bool dynamic_interpolation_delay_enabled_ = true;
    std::vector<PendingPredictionInput> pending_prediction_inputs_;
    KernelPlayerInput latest_client_input_{};
    std::deque<KernelPlayerInput> pending_client_action_intents_;
    std::uint64_t latest_client_input_time_us_ = 0;
    std::uint32_t next_client_input_seq_ = 1;
    PeerId latest_client_input_peer_ = 0;
    bool has_latest_client_input_ = false;
    std::vector<PredictedProjectile> predicted_projectiles_;
    std::vector<PredictedThrow> predicted_throws_;
    bool predicted_projectile_collision_warning_emitted_ = false;
    std::unordered_map<std::uint32_t, OutstandingPredictedAction>
        outstanding_predicted_actions_;
    std::unordered_map<std::uint32_t, KernelLocalActionResult>
        applied_local_action_results_;
    std::vector<PredictedAmmoSpend> predicted_ammo_spends_;
    AuthoritativeLocalWeapon authoritative_local_weapon_;
    std::vector<KernelEntityTemplateDefinition> entity_templates_;
    std::vector<KernelActorTemplateDefinition> actor_templates_;
    std::vector<KernelProjectileTemplateDefinition> projectile_templates_;
    std::vector<KernelColliderTemplateDefinition> collider_templates_;
    std::vector<KernelItemTemplateDefinition> item_templates_;
    std::vector<KernelPropPopulationRuleDefinition> prop_population_rules_;
    std::vector<RuntimeSkeletonAsset> skeleton_assets_;
    ItemStore item_store_;
    std::vector<KernelGameplayRequestOutcome> processed_gameplay_requests_;
    std::deque<KernelGameplayRequestOutcome> pending_gameplay_request_outcomes_;
    // Game messages waiting for game_server (server) and for the local player
    // (client, or a listen host's own player). Bounded; see
    // enqueue_game_message.
    // Weapon container -> the revision its owner's WeaponState was last built
    // from.
    std::unordered_map<KernelInventoryContainerId, std::uint64_t>
        synced_weapon_revisions_;
    void rebuild_weapon_loadout(const InventoryContainerRecord& container);
    // Destroys the weapons `owner` holds that are destroy_when_empty and have
    // nothing left. One whose own action is still under way, recovery
    // included, stays until that is over -- unless `now`, for when the item is
    // about to change hands: an empty one must never reach the ground.
    void destroy_spent_weapons(entt::entity owner, bool now);
    std::deque<KernelGameMessage> server_game_messages_;
    std::deque<KernelGameMessage> client_game_messages_;
    // Agent commands waiting for game_server, and answers waiting for the
    // local player. Bounded like the game message queues.
    std::deque<KernelAgentCommand> server_agent_commands_;
    std::deque<KernelAgentCommandOutcome> client_agent_command_outcomes_;
    void enqueue_agent_command(
        PeerId peer,
        NetId player_net_id,
        const KernelAgentCommand& command);
    void enqueue_agent_command_outcome(const KernelAgentCommandOutcome& outcome);
    void enqueue_game_message(
        std::deque<KernelGameMessage>* queue,
        PeerId peer,
        NetId player_net_id,
        std::uint32_t message_type,
        const std::uint8_t* payload,
        std::uint32_t payload_size);
    std::vector<std::pair<PeerId, KernelGameplayRequestOutcome>>
        pending_network_gameplay_outcomes_;
    struct ClientInventorySnapshotAssembly {
        KernelInventoryContainerView container{};
        std::uint16_t page_count = 0;
        std::vector<bool> received_pages;
        std::vector<KernelItemInstanceView> items;
    };
    std::unordered_map<KernelInventoryContainerId, ClientInventorySnapshotAssembly>
        client_inventory_snapshot_assemblies_;
    std::unordered_map<KernelInventoryContainerId, KernelInventorySyncState>
        client_inventory_sync_states_;
    std::unordered_set<KernelInventoryContainerId>
        client_inventory_resync_pending_;
    std::unordered_map<NetId, StatusEffectState> client_status_effect_states_;
    // The local player's status speed modifiers, worked out on the client by
    // running each status's on_apply graph as the authority does
    // (prepare_status_lifecycle_trigger), with the tick window the status
    // stands in. The prediction's speed is the template's speed times these,
    // as systems.cc's speed recompute has it; without them a frozen or slowed
    // player walked at full speed until the correction pulled it back.
    struct PredictedSpeedModifier {
        std::uint32_t applied_tick = 0u;
        std::uint32_t expire_tick = 0u;  // 0: no end
        float multiplier = 1.0f;
        float additive = 0.0f;
    };
    std::vector<PredictedSpeedModifier> client_local_speed_modifiers_;
    void rebuild_client_local_speed_modifiers(NetId target, const StatusEffectState& state);
    // The run (or, sprinting, the sprint) speed with the status modifiers
    // standing at prediction_tick.
    float local_prediction_move_speed(
        std::uint32_t prediction_tick, bool sprinting = false) const;
    // The local player's sprint (docs/SLIP_SPRINT_STAMINA_PLAN.md §3.3): its
    // template's sprint speed, and its stamina stepped tick for tick as the
    // authority steps it, taken back from the owner snapshot at every
    // reconciliation before the pending inputs replay.
    float local_player_sprint_speed_meters_per_second_ = 0.0f;
    bool has_predicted_stamina_ = false;
    Stamina predicted_stamina_{};
    bool predicted_sprinting_ = false;
    void adopt_authoritative_stamina(const EntitySnapshot& authoritative);
    // The prediction's twin of MoveJump (simulation/public/move_jump.h): the
    // jump weapon the last owner snapshot said the player carries, spent and
    // refilled on the prediction clock, and the numbers of the jump in flight
    // (enabled only while predicted_impulse_lockout_* is a jump's).
    bool predicted_has_jump_weapon_ = false;
    std::uint8_t predicted_jump_weapon_id_ = 0;
    std::uint16_t predicted_jump_ammo_ = 0;
    std::uint16_t predicted_jump_reserve_ = 0;
    std::uint32_t predicted_jump_refill_tick_ = 0;
    std::uint32_t predicted_jump_next_tick_ = 0;
    WeaponJump predicted_jump_flight_{};
    bool predicted_jump_held_ = false;
    bool predicted_local_staggered_ = false;
    // Presses sampled since the last input was sent.
    std::uint32_t latched_client_buttons_ = 0;
    void predict_move_jump(
        const KernelPlayerInput& input,
        std::uint32_t prediction_tick,
        bool jump_pressed);
    void adopt_authoritative_jump(const EntitySnapshot& authoritative);
    void clear_predicted_jump();
    // The local player's slip (docs/SLIP_SPRINT_STAMINA_PLAN.md §4): the
    // standing slip status's terms, worked out from its on_apply graph with
    // the speed modifiers, and the meter and slide stepped tick for tick as
    // player_movement.cc steps them, taken back from the owner snapshot at
    // every reconciliation.
    struct PredictedSlipRules {
        std::uint32_t applied_tick = 0u;
        std::uint32_t expire_tick = 0u;  // 0: no end
        std::uint16_t grace_ticks = 0u;
        movement_solver::SlipRules rules{};
    };
    std::vector<PredictedSlipRules> client_local_slip_rules_;
    const PredictedSlipRules* local_slip_rules_at(std::uint32_t prediction_tick) const;
    bool has_predicted_slip_ = false;
    SlipState predicted_slip_{};
    void adopt_authoritative_slip(const EntitySnapshot& authoritative);
    std::vector<NetId> pending_prop_state_changes_;
    // net_id -> floor_y, first impulse of the tick wins the floor.
    std::vector<std::pair<NetId, float>> pending_actor_impulses_;
    // Actor, portal template, portal: what flush_actor_teleports sends.
    std::vector<std::tuple<NetId, std::uint32_t, NetId>> pending_actor_teleports_;
    std::unordered_set<KernelItemInstanceId> claimed_item_instances_;
    std::unordered_set<NetId> claimed_prop_entities_;
    // Nothing in the shipped apps polls these, so they are a ring: past
    // kMaxDebugRecords the oldest is dropped. Without the cap a long-running
    // server grew by one record per confirmed hit, forever.
    static constexpr std::size_t kMaxDebugRecords = 4096;
    std::deque<KernelDebugInfo> debug_records_;
    void push_debug_record(const KernelDebugInfo& record);
    std::unordered_map<NetId, KernelAgentVisionConfig> vision_configs_;
    std::unordered_map<NetId, VisionRuntimeState> vision_states_;
    // update_vision_states' working set, kept between ticks so that refilling
    // it reuses the memory instead of allocating a cell at a time.
    struct VisionCandidate {
        NetId net_id = 0;
        const KernelAgentVisionConfig* config = nullptr;
        glm::vec3 position{0.0f};
    };
    std::vector<VisionCandidate> vision_candidates_;
    // (cell key, candidate index), sorted, then flattened into the occupied
    // cells' keys, where each cell's candidates start, and the candidates
    // themselves, cell after cell. One x column's cells are adjacent, so a
    // cone copies a column's candidates out in one go.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> vision_candidate_cells_;
    std::vector<std::uint64_t> vision_cell_keys_;
    std::vector<std::uint32_t> vision_cell_starts_;
    std::vector<std::uint32_t> vision_cell_members_;
    std::vector<std::uint32_t> vision_unfiled_candidates_;
    std::vector<std::uint32_t> vision_cone_candidates_;
    // The actors alive when simulate_tick began, sorted. Kept between ticks
    // for the same reason as the vision working set.
    std::vector<NetId> actors_before_tick_;
    std::unordered_map<NetId, PendingFirstPhysicsActor>
        pending_first_physics_actors_;
    // The hits applied during the current (or, between updates, the last)
    // Kernel_Update; see Kernel_ServerQueryDamageRecords.
    std::vector<ConfirmedDamage> applied_damage_;
    // Projectile and beam net id -> who fired it, for damage records.
    struct DamageSourceShooter {
        NetId shooter = 0;
        std::uint32_t seen_tick = 0;
    };
    std::unordered_map<NetId, DamageSourceShooter> damage_source_shooters_;
    simulation::CommandQueue command_queue_;
    KernelRpcMethodRegistry rpc_method_registry_;
    KernelRpcResponseStore rpc_response_store_;
    KernelRpcDispatcher rpc_dispatcher_;
    std::uint64_t rejected_simulation_command_count_ = 0;
    std::uint64_t failed_simulation_command_count_ = 0;
    std::uint32_t command_queue_capacity_warning_count_ = 0;
    std::uint32_t last_command_queue_capacity_warning_tick_ = 0;
    std::size_t last_simulation_command_queue_depth_ = 0;
    std::size_t last_simulation_command_processed_count_ = 0;
    std::array<std::uint64_t, 120> simulation_tick_cost_samples_us_{};
    std::size_t simulation_tick_cost_sample_index_ = 0;
    std::uint32_t simulation_tick_cost_sample_count_ = 0;
    std::uint64_t simulation_tick_cost_sample_sum_us_ = 0;
    std::uint64_t last_simulation_tick_cost_us_ = 0;
    std::uint64_t average_simulation_tick_cost_us_ = 0;
    std::uint64_t simulation_tick_cost_warning_threshold_us_ = 0;
    std::uint32_t simulation_tick_cost_warning_count_ = 0;
    std::uint32_t last_simulation_tick_cost_warning_tick_ = 0;
    KernelNetworkStats network_stats_{};
    ByteTokenBucket server_remote_presentation_budget_;
    KernelBenchmarkStats benchmark_stats_{};
    std::uint32_t catalog_version_ = 0;
    std::uint64_t catalog_hash_ = 0;
    // The catalog's weapons, installed in every mode (ABI 104). Read-only:
    // nothing fires from it.
    WeaponTuning catalog_weapons_{};
    KernelGameplayCatalogManifest gameplay_catalog_manifest_{};
    std::vector<std::uint8_t> gameplay_catalog_sync_bundle_;
    std::vector<std::uint8_t> downloaded_gameplay_catalog_bundle_;
    KernelPhysicsConfig physics_config_{
        sizeof(KernelPhysicsConfig), 0, 0};
    KernelSessionRulesConfig session_rules_{
        sizeof(KernelSessionRulesConfig),
        KernelActorBlockingMode_Disabled,
        0};
    // The static scene table (docs/SCENE_TABLE_PLAN.md). Slot 0 is what
    // Kernel_SetStaticCollisionScene registers (the camp); the others come and
    // go at runtime through Kernel_AddStaticSceneSlot. A slot is empty while
    // its artifact is. Each is kept so a physics world built later -- a
    // client's prediction world at Welcome, a server's at start -- gets every
    // slot that exists at that moment.
    struct StaticSceneSlot {
        std::vector<std::uint8_t> artifact;
        std::uint32_t scene_id = 0;
        std::uint32_t collider_id = 0;
        std::uint32_t collision_layer = 0;
        glm::vec3 offset{0.0f};
        // Kernel_SetStaticScenePlayerBarriers. Kept apart from the scene's
        // own fields so slot 0's barriers survive the camp scene being set
        // after them; box i is the body player_barrier_collider_id(slot, i).
        std::vector<KernelPlayerBarrierBox> player_barriers;
    };
    std::array<StaticSceneSlot, KERNEL_STATIC_SCENE_SLOT_COUNT> static_scene_slots_{};
    std::unique_ptr<physics::PhysicsWorld> physics_world_;
    // What the collider sync last wrote into physics_world_ for each entity
    // collider it holds there. A body is only written when what the sync
    // computes differs from this, which is most of them on most ticks: three
    // full sweeps a tick used to rewrite every body in the world, 42% of the
    // kernel tick at 1300 agents. `sweep` is the full sweep that last saw the
    // collider, so one that stops being pushed is found without rebuilding a
    // set on every call.
    struct PhysicsColliderState {
        glm::vec3 position{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        bool enabled = false;
        std::uint32_t sweep = 0;
        bool movement_passes_through = false;
    };
    std::unordered_map<std::uint32_t, PhysicsColliderState> physics_entity_colliders_;
    std::uint32_t physics_collider_sweep_ = 0;
    std::unique_ptr<physics::PhysicsWorld> prediction_physics_world_;
    std::unordered_map<NetId, std::uint32_t> prediction_proxy_collider_ids_;
    // Props as static obstacles and other actors' hit volumes, both where the
    // render pass drew them. One map, since a net id is one or the other.
    std::unordered_map<NetId, std::uint32_t> prediction_obstacle_collider_ids_;
    // An actor's body boxes twice over, one entry per box: where it is drawn,
    // for predicted shots, and where the step expects it, to walk into.
    std::unordered_map<NetId, std::vector<std::uint32_t>> prediction_body_hit_ids_;
    std::unordered_map<NetId, std::vector<std::uint32_t>> prediction_body_movement_ids_;
    // The local player's hit volume in the prediction world, at its predicted
    // position; 0 while absent. See sync_prediction_local_hitbox.
    std::uint32_t prediction_local_hitbox_collider_id_ = 0;
    std::uint32_t prediction_local_hitbox_template_id_ = 0;
    // One proxy per bone, unlike the two maps above which are one per entity: a
    // rig contributes a dozen bodies. Their ids cannot come from the collider
    // registry, which the render pass clears and refills every frame -- the ids
    // would be new each time and Jolt would churn a whole body set per frame.
    std::unordered_map<NetId, std::vector<std::uint32_t>>
        prediction_limb_collider_ids_;
    // A rewound shot tests an actor's bones only if it entered the actor's
    // bounds (ABI 106), so a bone that reaches outside them cannot be hit
    // there. check_limbs_inside_bounds measures it every tick the authority
    // poses a rig: the worst overshoot seen (negative while every bone has
    // room to spare, lowest() until a rig with bounds is posed), and which
    // actors have already been warned about.
    float max_limb_bounds_overshoot_meters_ =
        std::numeric_limits<float>::lowest();
    std::unordered_set<NetId> limb_bounds_overshoot_warned_;
    std::uint32_t next_prediction_proxy_collider_id_ = 0xc0000000u;
    std::unordered_map<PeerId, GameplayCatalogTransfer>
        gameplay_catalog_transfers_;
    KernelGameplayCatalogSyncState gameplay_catalog_sync_state_ =
        KernelGameplayCatalogSyncState_Idle;
    KernelGameplayCatalogSyncError gameplay_catalog_sync_error_ =
        KernelGameplayCatalogSyncError_None;
    std::uint32_t gameplay_catalog_sync_max_bundle_size_ =
        KERNEL_GAMEPLAY_CATALOG_SYNC_DEFAULT_MAX_BUNDLE_SIZE;
    std::uint32_t gameplay_catalog_sync_timeout_ms_ =
        KERNEL_GAMEPLAY_CATALOG_SYNC_DEFAULT_TIMEOUT_MS;
    std::uint64_t gameplay_catalog_sync_elapsed_us_ = 0;
    std::unordered_map<NetId, std::uint64_t> entity_ids_by_net_id_;
    EntitySnapshot predicted_local_entity_;
    movement_solver::CharacterMovementState predicted_character_state_{};
    bool has_authoritative_local_entity_ = false;
    std::uint32_t predicted_character_tick_ = 0;
    // The client twin of the server's ImpulseLockout. Held on the prediction
    // clock, because that is the clock step_local_character_prediction runs
    // on; the point is that both sides withhold input from horizontal
    // velocity for the same number of ticks, so the predicted path does not
    // drift and get yanked back at reconciliation.
    std::uint32_t predicted_impulse_lockout_until_tick_ = 0;
    std::uint32_t predicted_impulse_lockout_armed_tick_ = 0;
    // The predicted lockout is the local player getting up after a knockback
    // that landed: rooted, released only by the count. The twin of
    // ImpulseLockout::recovering.
    bool predicted_impulse_lockout_recovering_ = false;
    // Suspension drops share the movement lockout, but are not knockbacks.
    bool predicted_impulse_is_knockback_ = false;
    // The status suspension holding the local player, as the last owner
    // snapshot said: until predicted_suspension_until_tick_ the prediction
    // moves at exactly this velocity, as the authority does, and on that tick
    // it arms the drop itself rather than wait a round trip to be told.
    glm::vec3 predicted_suspension_velocity_{0.0f};
    std::uint32_t predicted_suspension_until_tick_ = 0;
    // The status hover the local player has, as the last owner snapshot said
    // (schema 32): until predicted_hover_until_tick_ the prediction holds this
    // clearance whenever nothing ahead of the hover moves it, in the order the
    // authority uses (docs/PLAYER_HOVER_PLAN.md §2.1). predicted_local_dead_
    // is that snapshot's word on the one input to that order the prediction
    // has no other twin of. predicted_hovering_ is what the last predicted
    // step did, for the drawn body's flags.
    float predicted_hover_height_meters_ = 0.0f;
    float predicted_hover_vertical_speed_ = 0.0f;
    std::uint32_t predicted_hover_until_tick_ = 0;
    bool predicted_local_dead_ = false;
    // The owner snapshot's KERNEL_VISUAL_FLAG_DOWNED (ABI 110): a status holds
    // the local player where it lies, so the prediction stops walking too
    // rather than walking until the correction pulls it back.
    bool predicted_local_downed_ = false;
    bool predicted_hovering_ = false;
    // The building the local player is inside, as the last owner snapshot
    // said (0 when outside), and that snapshot's tick. The twin of Sheltered:
    // while it is set the prediction stands still under a terrain-only mask,
    // as the authority does, instead of being pushed out through the walls.
    NetId predicted_shelter_net_id_ = 0;
    std::uint32_t predicted_shelter_tick_ = 0;
    std::uint32_t predicted_action_buttons_ = 0;
    std::uint16_t predicted_action_binding_id_ = 0;
    std::uint8_t predicted_action_weapon_id_ = 0;
    std::uint32_t predicted_action_next_commit_tick_ = 0;
    std::uint32_t predicted_action_recovery_end_tick_ = 0;
    // The action that end belongs to.
    std::uint32_t predicted_action_recovery_instance_id_ = 0;
    std::array<std::uint32_t, kWeaponSlotCount>
        predicted_next_primary_commit_tick_{};
    glm::vec3 local_presentation_position_{0.0f, 0.0f, 0.0f};
    glm::vec3 local_presentation_velocity_{0.0f, 0.0f, 0.0f};
    // How fast the predicted position actually moved over the last prediction
    // step, as opposed to predicted_local_entity_.velocity, which is what the
    // character asked for. The two part company whenever the capsule is
    // blocked: running into a wall asks for full speed and gets none. Anything
    // that extrapolates the drawn position has to use this one, or the drawn
    // body settles ahead of the simulated one by speed * half-life / ln 2 and
    // springs back the moment the velocity is taken away.
    glm::vec3 predicted_local_motion_velocity_{0.0f, 0.0f, 0.0f};
    bool has_local_presentation_position_ = false;
    std::uint64_t predicted_local_state_time_us_ = 0;
    std::uint64_t next_entity_id_ = 1;
    std::uint64_t next_predicted_entity_id_ = UINT64_C(0x8000000000000000);
    NetId local_player_net_id_ = 0;
    std::uint32_t local_last_processed_input_seq_ = 0;
    // Outgoing packet sequence, counted per destination peer. A receiver
    // reads a gap in the sequence as packets lost, so one counter shared by
    // every peer made each client count the packets sent to the others.
    std::unordered_map<PeerId, std::uint32_t> next_packet_sequence_by_peer_;
    std::uint32_t next_server_presentation_instance_id_ = 1;
    std::uint32_t last_remote_presentation_sequence_ = 0;
    std::uint32_t next_clock_sync_nonce_ = 1;
    std::unordered_map<PeerId, ReceiveSequenceState> received_sequences_by_peer_;
    std::uint64_t received_packet_count_ = 0;
    std::uint64_t lost_packet_count_ = 0;
    std::uint64_t client_local_time_us_ = 0;
    std::int64_t client_clock_offset_us_ = 0;
    float local_player_move_speed_meters_per_second_ = 0.0f;
    std::uint64_t current_render_time_us_ = 0;
    PeerId local_client_peer_id_ = 0;
    bool client_handshake_sent_ = false;
    bool has_welcome_ = false;
    bool has_client_snapshot_ = false;
    bool has_predicted_local_entity_ = false;
    bool prediction_failed_ = false;
    bool has_client_clock_sync_ = false;
    bool has_client_render_time_ = false;
    bool has_remote_presentation_sequence_ = false;
    bool running_ = false;
    // Kernel_ServerApplyStatusEffect calls made, for their request ids.
    std::uint64_t server_status_request_count_ = 0;
};

}  // namespace network_example

#endif  // KERNEL_SRC_KERNEL_H_
