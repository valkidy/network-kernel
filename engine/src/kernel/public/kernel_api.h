#ifndef KERNEL_PUBLIC_KERNEL_API_H_
#define KERNEL_PUBLIC_KERNEL_API_H_

#include <stdbool.h>
#include <stdint.h>

#include "kernel/public/kernel_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KernelHandle KernelHandle;
typedef struct KernelLANDiscoveryHandle KernelLANDiscoveryHandle;
typedef uint64_t KernelRpcRequestId;

/*
 * C ABI ownership and lifetime rules:
 * - Kernel_Create returns an opaque handle owned by the caller.
 * - Kernel_Destroy releases that handle; passing NULL is allowed.
 * - Callers own all input and output buffers passed to this API.
 * - Output buffer contents are copied during the call; the kernel does not
 *   retain caller buffer pointers after a function returns.
 * - Handles are single-thread owned unless a future ABI revision states
 *   otherwise.
 * - No C++ exceptions cross this ABI. Failures return NULL, false, or 0.
 */

bool Kernel_GetAbiInfo(KernelAbiInfo* out_info, uint32_t out_info_size);
bool Kernel_GetBuildInfo(KernelBuildInfo* out_info, uint32_t out_info_size);
/*
 * Hands over what the kernel logged, for a host whose stdout goes nowhere --
 * the Unity Editor's does not reach Editor.log. Process-wide, not per handle:
 * every kernel and game server in this library logs through one logger.
 *
 * The first call starts capture and returns nothing captured before it, so a
 * host should call it once before Kernel_Create. Capture keeps the newest
 * lines, up to a fixed count; older ones are dropped and show as a gap in
 * KernelLogMessage::sequence. Lines still go to stdout as before.
 *
 * Copies up to max_messages lines, oldest first, and returns how many. Safe to
 * call from any thread, though a host normally drains it once per frame.
 */
uint32_t Kernel_PollLogMessages(
    KernelLogMessage* out_messages,
    uint32_t max_messages);
bool Kernel_GetLocalPlayerInfo(
    KernelHandle* kernel,
    KernelLocalPlayerInfo* out_info);
/*
 * Copies the local player's active weapon into out_state; see
 * KernelLocalWeaponState for where each field comes from. The caller sets
 * out_state->struct_size. Returns false for a smaller struct_size, when there
 * is no local player (a dedicated server has none), when the local player has
 * no configured weapon, and on a client until an owner snapshot has carried the
 * weapon block.
 */
bool Kernel_GetLocalWeaponState(
    KernelHandle* kernel,
    KernelLocalWeaponState* out_state);

/*
 * Copies the building the local player is inside into out_state; see
 * KernelLocalShelterState. The caller sets out_state->struct_size. Returns
 * false for a smaller struct_size, when there is no local player (a dedicated
 * server has none), and on a client until an owner snapshot has arrived.
 * Outside every building is a true return with shelter_net_id 0.
 */
bool Kernel_GetLocalShelterState(
    KernelHandle* kernel,
    KernelLocalShelterState* out_state);

KernelLANDiscoveryHandle* Kernel_LANDiscovery_Create(void);
void Kernel_LANDiscovery_Destroy(KernelLANDiscoveryHandle* discovery);

bool Kernel_LANDiscovery_StartServer(
    KernelLANDiscoveryHandle* discovery,
    const KernelLANDiscoveryServerConfig* config);

void Kernel_LANDiscovery_StopServer(KernelLANDiscoveryHandle* discovery);

bool Kernel_LANDiscovery_Query(
    KernelLANDiscoveryHandle* discovery,
    const KernelLANDiscoveryQueryConfig* config);

uint32_t Kernel_LANDiscovery_PollResults(
    KernelLANDiscoveryHandle* discovery,
    KernelLANDiscoveryResult* out_results,
    uint32_t max_results);

void Kernel_LANDiscovery_ClearResults(KernelLANDiscoveryHandle* discovery);

KernelHandle* Kernel_Create(const KernelConfig* config);
void Kernel_Destroy(KernelHandle* kernel);

bool Kernel_SetPhysicsConfig(
    KernelHandle* kernel,
    const KernelPhysicsConfig* config);

bool Kernel_SetSessionRules(
    KernelHandle* kernel,
    const KernelSessionRulesConfig* config);

bool Kernel_SetStaticCollisionScene(
    KernelHandle* kernel,
    const KernelStaticCollisionSceneConfig* config);

/*
 * The static scene table; see KernelStaticSceneSlotConfig. Additive within
 * ABI 109, behind KERNEL_CAPABILITY_STATIC_SCENE_SLOTS.
 *
 * Kernel_AddStaticSceneSlot fills an empty slot from 1 up, in any mode and at
 * any point of the lifecycle: the scene goes at once into every physics world
 * the kernel has (a dedicated server's world; a listen host's world and its
 * prediction world; a client's prediction world once it is welcomed), and
 * into any built later. False -- and nothing changes -- for slot 0 or past
 * the table, an occupied slot, a collider_id already in use, or an artifact
 * that does not load.
 *
 * Kernel_RemoveStaticSceneSlot empties a slot from 1 up and takes its scene
 * out of every physics world. Whatever stood on it falls; clearing the
 * scene's entities first is the caller's job. False for slot 0, past the
 * table, or an empty slot.
 */
bool Kernel_AddStaticSceneSlot(
    KernelHandle* kernel,
    const KernelStaticSceneSlotConfig* config);

bool Kernel_RemoveStaticSceneSlot(KernelHandle* kernel, uint32_t slot);

/*
 * Player barriers (see KernelPlayerBarrierBox). Additive within ABI 109,
 * behind KERNEL_CAPABILITY_PLAYER_BARRIERS.
 *
 * Replaces every barrier `slot` has, in every physics world the kernel has
 * and in any built later, like the slot's scene. Slot 0 takes barriers at any
 * time; slots 1 and up only while occupied, and Kernel_RemoveStaticSceneSlot
 * takes their barriers with them. False -- and nothing changes -- past the
 * table, for an empty slot from 1 up, for more than
 * KERNEL_MAX_PLAYER_BARRIERS_PER_SLOT boxes, for boxes == NULL with a
 * non-zero box_count, or for any box that is not finite or whose half extents
 * are not in (0, KERNEL_MAX_PLAYER_BARRIER_HALF_EXTENT].
 */
bool Kernel_SetStaticScenePlayerBarriers(
    KernelHandle* kernel,
    const KernelStaticScenePlayerBarriersConfig* config);

bool Kernel_InvokeRpcCommand(
    KernelHandle* kernel,
    const char* request_json,
    uint32_t request_json_size,
    KernelRpcRequestId* out_request_id);

bool Kernel_PollRpcResponse(
    KernelHandle* kernel,
    KernelRpcRequestId request_id,
    char* out_response_json,
    uint32_t response_json_capacity,
    uint32_t* out_response_json_size);

bool Kernel_StartClient(KernelHandle* kernel, const char* address);
bool Kernel_StartClientCatalogSync(
    KernelHandle* kernel,
    const char* address,
    const KernelGameplayCatalogSyncClientConfig* config);
bool Kernel_StartListenServer(KernelHandle* kernel, uint16_t port);
bool Kernel_StartDedicatedServer(KernelHandle* kernel, uint16_t port);

bool Kernel_SetGameplayCatalogSyncBundle(
    KernelHandle* kernel,
    const KernelGameplayCatalogSyncServerConfig* config,
    KernelGameplayCatalogManifest* out_manifest);

bool Kernel_GetGameplayCatalogSyncStatus(
    KernelHandle* kernel,
    KernelGameplayCatalogSyncStatus* out_status);

bool Kernel_RequestGameplayCatalogBundle(KernelHandle* kernel);

bool Kernel_CopyGameplayCatalogBundle(
    KernelHandle* kernel,
    uint8_t* out_bundle,
    uint32_t out_capacity,
    uint32_t* out_bundle_size);

bool Kernel_ContinueClientHandshake(KernelHandle* kernel);

void Kernel_Update(KernelHandle* kernel, float delta_seconds);

void Kernel_SubmitPlayerInput(
    KernelHandle* kernel,
    uint32_t local_player_id,
    const KernelPlayerInput* input);

bool Kernel_LoadGameplayCatalog(
    KernelHandle* kernel,
    const KernelGameplayCatalogDefinition* catalog,
    const KernelGameplayCatalogLoadOptions* options);

bool Kernel_LoadGameplayCatalogFromMemory(
    KernelHandle* kernel,
    const uint8_t* bundle_bytes,
    uint32_t bundle_size,
    const char* entry_path,
    KernelGameplayCatalogLoadResult* out_result);

uint32_t Kernel_GetRenderStates(
    KernelHandle* kernel,
    RenderEntityState* out_states,
    uint32_t max_states);

uint32_t Kernel_GetRenderStatesAtTime(
    KernelHandle* kernel,
    uint64_t client_render_time_us,
    RenderEntityState* out_states,
    uint32_t max_states);

uint32_t Kernel_GetSkeletonRenderStates(
    KernelHandle* kernel,
    KernelSkeletonRenderState* out_states,
    uint32_t max_states,
    KernelBoneLocalTransform* out_bone_transforms,
    uint32_t max_bone_transforms,
    KernelSkeletonRenderStateResult* out_result);

uint32_t Kernel_GetSkeletonRenderStatesAtTime(
    KernelHandle* kernel,
    uint64_t client_render_time_us,
    KernelSkeletonRenderState* out_states,
    uint32_t max_states,
    KernelBoneLocalTransform* out_bone_transforms,
    uint32_t max_bone_transforms,
    KernelSkeletonRenderStateResult* out_result);

/*
 * Copies the native Ozz bind pose for a loaded skeleton asset. Returns the
 * complete bone count while writing at most max_bone_transforms entries, or 0
 * for an invalid handle, unknown asset, or content-hash mismatch.
 */
uint32_t Kernel_GetSkeletonBindPose(
    KernelHandle* kernel,
    uint32_t skeleton_asset_id,
    uint64_t skeleton_content_hash,
    KernelBoneLocalTransform* out_bone_transforms,
    uint32_t max_bone_transforms);

uint32_t Kernel_PollEvents(
    KernelHandle* kernel,
    KernelEvent* out_events,
    uint32_t max_events);

uint32_t Kernel_PollEntityLifecycleEvents(
    KernelHandle* kernel,
    KernelEntityLifecycleEvent* out_events,
    uint32_t max_events);

uint32_t Kernel_PollLocalActionResults(
    KernelHandle* kernel,
    KernelLocalActionResult* out_results,
    uint32_t max_results);

uint32_t Kernel_PollRemoteActionPresentationEvents(
    KernelHandle* kernel,
    KernelRemoteActionPresentationEvent* out_events,
    uint32_t max_events);

/*
 * Returns the complete active-status count while writing at most max_effects
 * entries. Server/listen results are authoritative; a pure client's local
 * player is reliable and remote entities are best effort.
 */
uint32_t Kernel_QueryStatusEffects(
    KernelHandle* kernel,
    uint32_t entity_net_id,
    KernelStatusEffectView* out_effects,
    uint32_t max_effects);

bool Kernel_GetBenchmarkStats(
    KernelHandle* kernel,
    KernelBenchmarkStats* out_stats);

bool Kernel_GetNetworkStats(
    KernelHandle* kernel,
    KernelNetworkStats* out_stats);

uint32_t Kernel_PollDebugRecords(
    KernelHandle* kernel,
    const KernelDebugRecordFilter* filter,
    KernelDebugInfo* out_records,
    uint32_t max_records);

uint32_t Kernel_QueryColliderShapes(
    KernelHandle* kernel,
    const KernelColliderShapeQuery* query,
    KernelColliderShapeView* out_shapes,
    uint32_t max_shapes);

/*
 * Queries runtime perception state on host/server kernels and template-derived
 * visual-debug state on pure clients when replicated actors carry an actor
 * template id with vision config.
 */
uint32_t Kernel_QueryVisionState(
    KernelHandle* kernel,
    const KernelVisionStateQuery* query,
    KernelVisionStateView* out_states,
    uint32_t max_states);

uint32_t Kernel_GetProjectileTemplates(
    KernelHandle* kernel,
    KernelProjectileTemplateDefinition* out_templates,
    uint32_t max_templates);

bool Kernel_GetActionTemplate(
    KernelHandle* kernel,
    uint32_t action_template_id,
    KernelActionTemplateDefinition* out_definition);

uint32_t Kernel_GetActorTemplates(
    KernelHandle* kernel,
    KernelActorTemplateDefinition* out_templates,
    uint32_t max_templates);

/*
 * The portal block of a loaded entity template (ABI 103): where its teleport
 * sends an actor and which way it faces there. A client reads it with the
 * template id a KernelEventType_ActorTeleported carries in `code`. False when
 * the template is unknown or not a portal; the caller sets
 * out_definition->struct_size.
 */
bool Kernel_GetPortalDefinition(
    KernelHandle* kernel,
    uint32_t entity_template_id,
    KernelPortalDefinition* out_definition);

uint32_t Kernel_GetColliderTemplates(
    KernelHandle* kernel,
    KernelColliderTemplateDefinition* out_templates,
    uint32_t max_templates);

uint32_t Kernel_GetColliderBindings(
    KernelHandle* kernel,
    KernelColliderBindingDefinition* out_bindings,
    uint32_t max_bindings);

KERNEL_RPC(R"json({
  "method":"world.create_entity",
  "authority":"developer_write",
  "phase":"simulation_tick",
  "audit":true,
  "params":[
    {"name":"create_info","type":"KernelServerEntityCreateInfo","passing":"const_ptr"}
  ]
})json")
bool Kernel_ServerCreateEntity(
    KernelHandle* kernel,
    const KernelServerEntityCreateInfo* create_info,
    uint32_t* out_net_id);

/*
 * Creates a portal as Kernel_ServerCreateEntity would, but sending whoever walks
 * into it to create_info->destination, facing create_info->forward, instead of
 * where its template says (KERNEL_CAPABILITY_SERVER_PORTALS). For a server that
 * decides destinations at run time: a level gate whose level is loaded into a
 * slot. Its exit comes with it, as with any portal, standing at the destination
 * or, when another exit is there, beside it; the exit's net id is the portal's
 * plus one and is also written to out_exit_net_id when that is not null (0 if
 * the template has no exit). Rejected unless the template is a portal, the
 * destination is finite and forward is non-zero and level or downward.
 */
bool Kernel_ServerCreatePortal(
    KernelHandle* kernel,
    const KernelServerPortalCreateInfo* create_info,
    uint32_t* out_net_id,
    uint32_t* out_exit_net_id);

/*
 * Kernel_ServerCreatePortal, with the exit prop turned to *exit_rotation
 * (normalized) instead of to the yaw of create_info->forward
 * (KERNEL_CAPABILITY_SERVER_PORTAL_EXIT_ROTATION). Arrivals still face forward;
 * only the prop is turned, and its trigger footprint with it. An exit whose
 * forward points steeply down (y < -0.7) is not set on the ground, as before,
 * so a hatch can hang over a drop. Clients see the rotation in the exit's spawn.
 * Also rejected when exit_rotation is null, non-finite or zero.
 */
bool Kernel_ServerCreatePortalWithExitRotation(
    KernelHandle* kernel,
    const KernelServerPortalCreateInfo* create_info,
    const KernelQuat* exit_rotation,
    uint32_t* out_net_id,
    uint32_t* out_exit_net_id);

/*
 * While blocked is non-zero, no portal takes this actor: it does not count as
 * inside a portal's gate, as during the arrival grace. Cleared, it is taken on
 * the next tick if it still stands in one. Other trigger volumes are
 * unaffected. For a server whose portal leads somewhere a player's client is not
 * ready for. Rejected unless net_id is an actor. Kept until cleared or the actor
 * is destroyed (KERNEL_CAPABILITY_SERVER_PORTALS).
 */
bool Kernel_ServerSetEntityPortalBlocked(
    KernelHandle* kernel,
    uint32_t net_id,
    uint32_t blocked);

bool Kernel_ServerCreateInventoryContainer(
    KernelHandle* kernel,
    uint32_t owner_entity_id,
    uint32_t slot_capacity,
    KernelInventoryContainerId* out_container_id);

/*
 * Terminates every item in a container and leaves it empty, publishing a
 * Remove delta per occupied slot. How a loadout is reset: clear, then create
 * the starting items again.
 */
bool Kernel_ServerClearInventoryContainer(
    KernelHandle* kernel,
    KernelInventoryContainerId container_id);

bool Kernel_ServerCreateInventoryItem(
    KernelHandle* kernel,
    uint32_t item_template_id,
    uint32_t quantity,
    KernelInventoryContainerId container_id,
    KernelItemInstanceId* out_item_instance_id);

bool Kernel_ServerCreateWorldItem(
    KernelHandle* kernel,
    uint32_t item_template_id,
    uint32_t quantity,
    const KernelVec3* position,
    KernelItemInstanceId* out_item_instance_id,
    uint32_t* out_prop_entity_id);

bool Kernel_ServerSubmitGameplayRequest(
    KernelHandle* kernel,
    const KernelGameplayRequest* request);

bool Kernel_SubmitGameplayRequest(
    KernelHandle* kernel,
    const KernelGameplayRequest* request);

bool Kernel_GetItemInstance(
    KernelHandle* kernel,
    KernelItemInstanceId item_instance_id,
    KernelItemInstanceView* out_view);

bool Kernel_GetInventoryContainer(
    KernelHandle* kernel,
    KernelInventoryContainerId container_id,
    KernelInventoryContainerView* out_view);

uint32_t Kernel_CopyOwnedInventoryContainers(
    KernelHandle* kernel,
    uint32_t owner_entity_id,
    KernelInventoryContainerView* out_containers,
    uint32_t max_containers);

uint32_t Kernel_CopyInventorySlots(
    KernelHandle* kernel,
    KernelInventoryContainerId container_id,
    KernelItemInstanceView* out_items,
    uint32_t max_items);

uint32_t Kernel_PollGameplayRequestOutcomes(
    KernelHandle* kernel,
    KernelGameplayRequestOutcome* out_outcomes,
    uint32_t max_outcomes);

/*
 * Game messages; see KernelGameMessage. Behind KERNEL_CAPABILITY_GAME_MESSAGES.
 *
 * Kernel_SendGameMessage sends from the local player to game_server: over the
 * network from a welcomed client, straight into the server's queue on a listen
 * host. False on a dedicated server, before a client is welcomed, for a body
 * over KERNEL_MAX_GAME_MESSAGE_BYTES, or a null body with a non-zero size.
 * Kernel_PollGameMessages drains what game_server sent the local player.
 *
 * Kernel_ServerSendGameMessage sends to one peer (a listen host's own peer
 * included); false for a peer with no welcomed session. Kernel_ServerPollGameMessages
 * drains what clients sent, oldest first. Each queue holds at most 256
 * messages; one arriving past that is dropped with an Error event, code 34.
 *
 * The poll calls fill whole KernelGameMessage records and return how many.
 */
/*
 * Creates `owner_entity_id`'s weapon container (ABI 101): KERNEL_MAX_WEAPON_SLOTS
 * slots, weapon items only, one of each weapon id, in any slot. From then on the
 * owner's loadout is what the container holds -- an empty one is unarmed --
 * and a weapon item's magazine and reserve live on the item whenever it is
 * not in hand. A weapon picked up goes to the first empty slot; with none
 * empty, it takes the slot of the one in hand, which goes to the picker's feet.
 * One the owner already holds is refused. Players only pick weapons up. False on a client, for an
 * owner with no weapon state, or one that already has a weapon container.
 */
/*
 * Drop tags (ABI 101); see KERNEL_DROP_TAG_*. Kernel_ServerSetItemDropTag
 * retags a live item (a map weapon is made, then tagged MAP_WEAPON).
 * Kernel_ServerClearUntaggedItems empties a container of its NONE-tagged
 * items and leaves the tagged ones in place. Kernel_ServerDropInventoryItem
 * puts an item from a container on the ground under `position` as itself --
 * id, portable state and tag kept -- with no range or placement check: the
 * server is the one deciding where. It rests on the terrain below the point
 * (a death in mid-air leaves nothing hanging), or at the point when there is
 * no terrain beneath it. A weapon dropped from a weapon container leaves the
 * loadout, its magazine and reserve written to the item first. Works on a
 * dead owner's containers.
 */
bool Kernel_ServerSetItemDropTag(
    KernelHandle* kernel,
    KernelItemInstanceId item_instance_id,
    uint8_t drop_tag);

bool Kernel_ServerClearUntaggedItems(
    KernelHandle* kernel,
    KernelInventoryContainerId container_id);

bool Kernel_ServerDropInventoryItem(
    KernelHandle* kernel,
    KernelItemInstanceId item_instance_id,
    const KernelVec3* position,
    uint32_t* out_prop_entity_id);

bool Kernel_ServerCreateWeaponContainer(
    KernelHandle* kernel,
    uint32_t owner_entity_id,
    KernelInventoryContainerId* out_container_id);

/*
 * Drops every item whose drop tag is not NONE, from every container
 * `owner_entity_id` owns, onto the ground as itself (see
 * Kernel_ServerDropInventoryItem): spread on a 1 m ring round `position`, or,
 * when `position` is null, round the owner -- where it went in, if it is
 * inside a building. Untagged items stay. *out_dropped_count (optional) is how
 * many went down. False on a client or for an unknown owner (ABI 101).
 *
 * What a death drops (game_server calls it), and what the kernel itself drops
 * when a player disconnects, before the player is removed.
 */
bool Kernel_ServerDropTaggedItems(
    KernelHandle* kernel,
    uint32_t owner_entity_id,
    const KernelVec3* position,
    uint32_t* out_dropped_count);

/*
 * Creates a stock container (ABI 101; KernelInventoryContainerKind_Stock) of
 * `slot_capacity` slots owned by `owner_entity_id` -- a camp. It holds
 * anything, is sent only to those inside its owner (and never to its owner,
 * which is not a player), and goes when its owner does, with whatever is
 * left in it. False on a client or for an unknown owner.
 */
bool Kernel_ServerCreateStockContainer(
    KernelHandle* kernel,
    uint32_t owner_entity_id,
    uint32_t slot_capacity,
    KernelInventoryContainerId* out_container_id);

bool Kernel_SendGameMessage(
    KernelHandle* kernel,
    uint32_t message_type,
    const uint8_t* payload,
    uint32_t payload_size);

uint32_t Kernel_PollGameMessages(
    KernelHandle* kernel,
    KernelGameMessage* out_messages,
    uint32_t max_messages);

bool Kernel_ServerSendGameMessage(
    KernelHandle* kernel,
    uint32_t peer,
    uint32_t message_type,
    const uint8_t* payload,
    uint32_t payload_size);

uint32_t Kernel_ServerPollGameMessages(
    KernelHandle* kernel,
    KernelGameMessage* out_messages,
    uint32_t max_messages);

/*
 * Agent commands; see KernelAgentCommand. Behind KERNEL_CAPABILITY_AGENT_COMMANDS.
 *
 * Kernel_SubmitAgentCommand sends a command from the local player: over the
 * network from a welcomed client, straight into the server's queue on a listen
 * host. False on a dedicated server, before a client is welcomed, or for a
 * struct_size short of KernelAgentCommand. Kernel_PollAgentCommandOutcomes
 * drains the answers that came back.
 *
 * Kernel_ServerPollAgentCommands drains what players sent, oldest first, with
 * the sender filled in from the session. Kernel_ServerSendAgentCommandOutcome
 * answers one, to outcome->requester_peer (a listen host's own peer
 * included); false for a peer with no welcomed session. Each queue holds at
 * most 256; one arriving past that is dropped with an Error event, code 36.
 *
 * The poll calls fill whole records and return how many.
 */
bool Kernel_SubmitAgentCommand(
    KernelHandle* kernel,
    const KernelAgentCommand* command);

uint32_t Kernel_PollAgentCommandOutcomes(
    KernelHandle* kernel,
    KernelAgentCommandOutcome* out_outcomes,
    uint32_t max_outcomes);

uint32_t Kernel_ServerPollAgentCommands(
    KernelHandle* kernel,
    KernelAgentCommand* out_commands,
    uint32_t max_commands);

bool Kernel_ServerSendAgentCommandOutcome(
    KernelHandle* kernel,
    const KernelAgentCommandOutcome* outcome);

uint32_t Kernel_PollInventoryDeltas(
    KernelHandle* kernel,
    KernelInventoryContainerId container_id,
    KernelInventoryDelta* out_deltas,
    uint32_t max_deltas);

KERNEL_RPC(R"json({
  "method":"world.destroy_entity",
  "authority":"developer_write",
  "phase":"simulation_tick",
  "audit":true,
  "params":[
    {"name":"net_id","type":"uint32_t","passing":"value"},
    {"name":"reason","type":"uint32_t","passing":"value"}
  ]
})json")
bool Kernel_ServerDestroyEntity(
    KernelHandle* kernel,
    uint32_t net_id,
    uint32_t reason);

KERNEL_RPC(R"json({
  "method":"world.set_transform",
  "authority":"developer_write",
  "phase":"simulation_tick",
  "audit":true,
  "params":[
    {"name":"net_id","type":"uint32_t","passing":"value"},
    {"name":"position","type":"KernelVec3","passing":"const_ptr"},
    {"name":"rotation","type":"KernelQuat","passing":"const_ptr"}
  ]
})json")
bool Kernel_ServerSetEntityTransform(
    KernelHandle* kernel,
    uint32_t net_id,
    const KernelVec3* position,
    const KernelQuat* rotation);

KERNEL_RPC(R"json({
  "method":"world.set_velocity",
  "authority":"developer_write",
  "phase":"simulation_tick",
  "audit":true,
  "params":[
    {"name":"net_id","type":"uint32_t","passing":"value"},
    {"name":"velocity","type":"KernelVec3","passing":"const_ptr"}
  ]
})json")
bool Kernel_ServerSetEntityVelocity(
    KernelHandle* kernel,
    uint32_t net_id,
    const KernelVec3* velocity);

KERNEL_RPC(R"json({
  "method":"world.set_entity_state",
  "authority":"developer_write",
  "phase":"simulation_tick",
  "audit":true,
  "params":[
    {"name":"net_id","type":"uint32_t","passing":"value"},
    {"name":"animation_state","type":"uint16_t","passing":"value"},
    {"name":"visual_flags","type":"uint32_t","passing":"value"}
  ]
})json")
bool Kernel_ServerSetEntityState(
    KernelHandle* kernel,
    uint32_t net_id,
    uint16_t animation_state,
    uint32_t visual_flags);

KERNEL_RPC(R"json({
  "method":"world.set_entity_health",
  "authority":"developer_write",
  "phase":"simulation_tick",
  "audit":true,
  "params":[
    {"name":"net_id","type":"uint32_t","passing":"value"},
    {"name":"hp","type":"uint16_t","passing":"value"}
  ]
})json")
bool Kernel_ServerSetEntityHealth(
    KernelHandle* kernel,
    uint32_t net_id,
    uint16_t hp);

/*
 * Brings a dead entity back; see KernelServerReviveInfo. Health, lift, a clean
 * slate (no knockback, stagger, velocity or status effects) and invulnerability
 * land in one call, so no tick ever sees half of a revive. Combat loadout --
 * ammo, weapons, inventory -- is the caller's to reapply.
 */
bool Kernel_ServerReviveEntity(
    KernelHandle* kernel,
    const KernelServerReviveInfo* info);

/*
 * The layers this actor sweeps against from now on, as KERNEL_MOVEMENT_LAYER_*
 * bits; zero restores the engine default. Authored per template, and changed
 * here for the length of a scripted move -- a unit walking out of the building
 * it spawned inside needs that building to stop blocking it, and needs it to
 * block again the moment it is clear.
 *
 * Rejected unless the entity carries movement state and every bit named is one
 * KERNEL_MOVEMENT_MASK_SUPPORTED allows, so an unknown bit cannot silently
 * widen or narrow what stops the actor. The movement capsule's own registration
 * follows the ACTOR bit and is rebuilt on the next collider sync, so dropping
 * that bit also stops this actor from blocking others.
 */
bool Kernel_ServerSetEntityMovementCollisionMask(
    KernelHandle* kernel,
    uint32_t net_id,
    uint32_t movement_collision_mask);

/*
 * The kill floor: from the next tick, an actor or prop below height_meters has
 * left the map and is reclaimed (see KERNEL_FALL_DEATH_HEIGHT_METERS, which is
 * also its value until this is called). Rejected unless the height is finite.
 * Kept across a restart of the same kernel. Additive within ABI 108, behind
 * KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT.
 */
bool Kernel_ServerSetFallDeathHeight(KernelHandle* kernel, float height_meters);

/*
 * Puts status_effect_id on net_id now, as an action graph's apply_status
 * would, with the entity as its own source: its on_apply runs, it replicates,
 * and it ends and runs on_expire like any other. duration_ticks replaces the
 * status template's duration_ticks; zero keeps the template's. Rejected for an
 * unknown entity or status, and for an entity nothing may strike (an
 * untargetable one), which a graph's apply_status cannot reach either. Server
 * modes only. Additive within ABI 110, behind
 * KERNEL_CAPABILITY_SERVER_APPLY_STATUS_EFFECT.
 */
bool Kernel_ServerApplyStatusEffect(
    KernelHandle* kernel,
    uint32_t net_id,
    uint32_t status_effect_id,
    uint32_t duration_ticks);

/*
 * Ends every instance of status_effect_id on net_id now, as an action graph's
 * remove_status would: each runs its on_expire and its effects end with it.
 * True when the entity and the status template are known, whether or not the
 * entity had the status on (removing one already gone is not an error).
 * Server modes only. Additive within ABI 114, behind
 * KERNEL_CAPABILITY_SERVER_REMOVE_STATUS_EFFECT.
 */
bool Kernel_ServerRemoveStatusEffect(
    KernelHandle* kernel,
    uint32_t net_id,
    uint32_t status_effect_id);

/*
 * Puts one agent on another's back, from now until the mount throws it. Every
 * tick the rider is where the mount's template says its seat is
 * (KernelEntityTemplateDefinition::seat_offset), turned as the mount is; it
 * does not move itself, but still acts, is hit and blocks others there. Rider
 * and mount never push each other. Nothing moves the rider while it is seated:
 * an impulse, a pull, or a status that would hold, root, slip or slow it is
 * refused, and no hit fills its stagger meter. Damage lands as always.
 *
 * The mount throws it the tick it is staggered, slips, dies or is gone. The
 * rider is then set down on clear ground beside the mount and stays down for
 * thrown_recovery_ticks (0 to KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS), rooted and
 * refusing actions, as after a knockback that landed. carrier_entity_id in
 * KernelServerEntityState is the mount's net id while it rides, and zero after.
 *
 * Rejected for an unknown entity, a player, the dead, a rider already seated
 * or being ridden, a mount already ridden or itself riding, a mount whose
 * template has no seat, and an actor in a leap, a charge, a knockback, a
 * suspension or a building, or a staggered or slipping one. Server modes only.
 * Since ABI 118.
 */
bool Kernel_ServerMountEntity(
    KernelHandle* kernel,
    uint32_t rider_net_id,
    uint32_t mount_net_id,
    uint32_t thrown_recovery_ticks);

/*
 * The hits the server applied during the most recent Kernel_Update, in the
 * order it applied them; each update replaces the last one's. Writes up to
 * max_records (each out record's struct_size must be set) and returns how many
 * there were, so a short buffer can be grown and the call repeated. Damage the
 * victim was immune to, or that landed on a corpse, is not a hit. Server modes
 * only. Additive within ABI 109, behind KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS.
 */
uint32_t Kernel_ServerQueryDamageRecords(
    KernelHandle* kernel,
    KernelDamageRecord* out_records,
    uint32_t max_records);

bool Kernel_ServerSubmitEntityInput(
    KernelHandle* kernel,
    uint32_t net_id,
    const KernelPlayerInput* input);

bool Kernel_ServerSetEntityCombatState(
    KernelHandle* kernel,
    uint32_t net_id,
    const KernelCombatStateDefinition* combat_state);

bool Kernel_ServerSetEntityActorTemplate(
    KernelHandle* kernel,
    uint32_t net_id,
    uint32_t actor_template_id);

bool Kernel_ServerSetEntityVisionConfig(
    KernelHandle* kernel,
    uint32_t net_id,
    const KernelAgentVisionConfig* vision_config);

bool Kernel_ServerClearEntityVisionConfig(
    KernelHandle* kernel,
    uint32_t net_id);

bool Kernel_ServerSetEntityWeaponMechanics(
    KernelHandle* kernel,
    uint32_t net_id,
    const KernelWeaponMechanicsDefinition* weapon_mechanics);

bool Kernel_ServerClearEntityWeaponMechanics(
    KernelHandle* kernel,
    uint32_t net_id,
    uint8_t weapon_id);

bool Kernel_ServerGetEntityWeaponMechanics(
    KernelHandle* kernel,
    uint32_t net_id,
    uint8_t weapon_id,
    KernelWeaponMechanicsDefinition* out_weapon_mechanics);

/*
 * ABI 104. A weapon from the loaded gameplay catalog, in any mode -- the one
 * way a pure client learns a weapon's shape, since it never receives the
 * per-entity mechanics a server sets. False when the catalog has no such
 * weapon.
 */
bool Kernel_GetCatalogWeaponDefinition(
    KernelHandle* kernel,
    uint8_t weapon_id,
    KernelWeaponMechanicsDefinition* out_definition);

/*
 * ABI 104. What weapon_id would lock from origin along aim, on this client's
 * view: for a lock reticle, or for the shooter to draw its own arcs at once
 * rather than wait for the server. action_instance_id and commit_index seed
 * the unfilled arcs. False when the catalog has no such lock weapon.
 */
bool Kernel_ClientQueryLockTargets(
    KernelHandle* kernel,
    uint8_t weapon_id,
    KernelVec3 origin,
    KernelVec3 aim,
    uint32_t action_instance_id,
    uint16_t commit_index,
    KernelLockSelection* out_selection);

/* ABI 104. Remote lock_instant commits as they are drawn. Each is returned
 * once. */
uint32_t Kernel_PollLockStrikeEvents(
    KernelHandle* kernel,
    KernelLockStrikeEvent* out_events,
    uint32_t max_events);

/* ABI 104. Lock missiles in flight, from the server's records. Not drained:
 * the same missile is listed until a second after it arrives. */
uint32_t Kernel_GetLockMissiles(
    KernelHandle* kernel,
    KernelLockMissileView* out_missiles,
    uint32_t max_missiles);

bool Kernel_ServerGetHomingState(
    KernelHandle* kernel,
    uint32_t net_id,
    KernelHomingState* out_state);

bool Kernel_ServerValidateMechanicsConfig(
    const KernelWeaponMechanicsDefinition* weapon_mechanics);

bool Kernel_ServerGetEntityState(
    KernelHandle* kernel,
    uint32_t net_id,
    KernelServerEntityState* out_state);

uint32_t Kernel_ServerQueryEntities(
    KernelHandle* kernel,
    uint16_t entity_type_filter,
    KernelServerEntityState* out_states,
    uint32_t max_states);

#ifdef __cplusplus
}
#endif

#endif  // KERNEL_PUBLIC_KERNEL_API_H_
