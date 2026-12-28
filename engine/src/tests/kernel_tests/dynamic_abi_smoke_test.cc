#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <dlfcn.h>

#include "game_server/public/game_server_api.h"
#include "kernel/public/kernel_api.h"

namespace {

void require_impl(
    bool condition,
    const char* expression,
    const char* file,
    int line) {
    if (!condition) {
        std::fprintf(
            stderr,
            "dynamic ABI smoke requirement failed at %s:%d: %s\n",
            file,
            line,
            expression);
        std::abort();
    }
}

#define require(condition) \
    require_impl((condition), #condition, __FILE__, __LINE__)

bool all_digits(const char* value) {
    if (value == nullptr || value[0] == '\0') {
        return false;
    }
    for (const char* cursor = value; *cursor != '\0'; ++cursor) {
        if (!std::isdigit(static_cast<unsigned char>(*cursor))) {
            return false;
        }
    }
    return true;
}

bool has_version_revision_suffix(const char* value) {
    const std::string text = value == nullptr ? "" : value;
    constexpr const char* kPrefix = "0.7.0+r";
    if (text.rfind(kPrefix, 0) != 0 || text.size() == std::strlen(kPrefix)) {
        return false;
    }
    return all_digits(text.c_str() + std::strlen(kPrefix));
}

template <typename Signature>
Signature* load_symbol(void* library, const char* name) {
    dlerror();
    void* symbol = dlsym(library, name);
    const char* error = dlerror();
    if (error != nullptr || symbol == nullptr) {
        std::fprintf(
            stderr,
            "failed to load dynamic ABI symbol %s: %s\n",
            name,
            error == nullptr ? "symbol is null" : error);
    }
    require(error == nullptr);
    require(symbol != nullptr);
    return reinterpret_cast<Signature*>(symbol);
}

std::filesystem::path runfiles_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return std::filesystem::path(test_srcdir) / test_workspace;
}

std::filesystem::path find_shared_library() {
    const std::filesystem::path root = runfiles_root();
    const std::vector<std::filesystem::path> candidates = {
        root / "engine/src/kernel/signed/libnetwork_kernel.dylib",
        root / "engine/src/kernel/libnetwork_kernel.so",
    };

    for (const std::filesystem::path& candidate : candidates) {
        if (std::filesystem::exists(candidate)) {
            return candidate;
        }
    }

    require(false);
    return {};
}

std::string shell_quote(const std::string& value) {
    std::string quoted = "'";
    for (const char character : value) {
        if (character == '\'') {
            quoted += "'\\''";
        } else {
            quoted += character;
        }
    }
    quoted += "'";
    return quoted;
}

void verify_exported_symbols(
    [[maybe_unused]] const std::filesystem::path& library_path) {
#if defined(__APPLE__)
    const std::string command = "nm -gU " + shell_quote(library_path.string());
    FILE* pipe = popen(command.c_str(), "r");
    require(pipe != nullptr);

    std::array<char, 1024> line{};
    std::vector<std::string> unexpected_symbols;
    while (fgets(line.data(), static_cast<int>(line.size()), pipe) != nullptr) {
        std::string text = line.data();
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
            text.pop_back();
        }
        if (text.empty()) {
            continue;
        }
        const std::size_t symbol_begin = text.find_last_of(' ');
        const std::string symbol =
            symbol_begin == std::string::npos ? text : text.substr(symbol_begin + 1);
        if (symbol.rfind("_Kernel_", 0) != 0 &&
            symbol.rfind("_GameServer_", 0) != 0) {
            unexpected_symbols.push_back(symbol);
        }
    }

    const int status = pclose(pipe);
    require(status == 0);
    require(unexpected_symbols.empty());
#endif
}

}  // namespace

int main() {
    const std::filesystem::path library_path = find_shared_library();
    verify_exported_symbols(library_path);

    void* library = dlopen(library_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    require(library != nullptr);

    auto* kernel_get_abi_info =
        load_symbol<bool(KernelAbiInfo*, std::uint32_t)>(library, "Kernel_GetAbiInfo");
    auto* kernel_get_build_info =
        load_symbol<bool(KernelBuildInfo*, std::uint32_t)>(
            library,
            "Kernel_GetBuildInfo");
    auto* kernel_poll_log_messages =
        load_symbol<std::uint32_t(KernelLogMessage*, std::uint32_t)>(
            library,
            "Kernel_PollLogMessages");
    auto* kernel_create =
        load_symbol<KernelHandle*(const KernelConfig*)>(library, "Kernel_Create");
    auto* kernel_destroy =
        load_symbol<void(KernelHandle*)>(library, "Kernel_Destroy");
    [[maybe_unused]] auto* kernel_invoke_rpc =
        load_symbol<bool(
            KernelHandle*,
            const char*,
            std::uint32_t,
            KernelRpcRequestId*)>(
            library,
            "Kernel_InvokeRpcCommand");
    [[maybe_unused]] auto* kernel_poll_rpc_response =
        load_symbol<bool(
            KernelHandle*,
            KernelRpcRequestId,
            char*,
            std::uint32_t,
            std::uint32_t*)>(
            library,
            "Kernel_PollRpcResponse");
    [[maybe_unused]] auto* kernel_start_client =
        load_symbol<bool(KernelHandle*, const char*)>(library, "Kernel_StartClient");
    [[maybe_unused]] auto* kernel_start_client_catalog_sync =
        load_symbol<bool(
            KernelHandle*,
            const char*,
            const KernelGameplayCatalogSyncClientConfig*)>(
            library,
            "Kernel_StartClientCatalogSync");
    [[maybe_unused]] auto* kernel_set_gameplay_catalog_sync_bundle =
        load_symbol<bool(
            KernelHandle*,
            const KernelGameplayCatalogSyncServerConfig*,
            KernelGameplayCatalogManifest*)>(
            library,
            "Kernel_SetGameplayCatalogSyncBundle");
    [[maybe_unused]] auto* kernel_get_gameplay_catalog_sync_status =
        load_symbol<bool(KernelHandle*, KernelGameplayCatalogSyncStatus*)>(
            library,
            "Kernel_GetGameplayCatalogSyncStatus");
    [[maybe_unused]] auto* kernel_request_gameplay_catalog_bundle =
        load_symbol<bool(KernelHandle*)>(
            library,
            "Kernel_RequestGameplayCatalogBundle");
    [[maybe_unused]] auto* kernel_copy_gameplay_catalog_bundle =
        load_symbol<bool(KernelHandle*, std::uint8_t*, std::uint32_t, std::uint32_t*)>(
            library,
            "Kernel_CopyGameplayCatalogBundle");
    [[maybe_unused]] auto* kernel_continue_client_handshake =
        load_symbol<bool(KernelHandle*)>(
            library,
            "Kernel_ContinueClientHandshake");
    [[maybe_unused]] auto* kernel_load_gameplay_catalog =
        load_symbol<bool(
            KernelHandle*,
            const KernelGameplayCatalogDefinition*,
            const KernelGameplayCatalogLoadOptions*)>(
            library,
            "Kernel_LoadGameplayCatalog");
    [[maybe_unused]] auto* kernel_start_dedicated_server =
        load_symbol<bool(KernelHandle*, std::uint16_t)>(
            library,
            "Kernel_StartDedicatedServer");
    auto* kernel_start_listen_server =
        load_symbol<bool(KernelHandle*, std::uint16_t)>(
            library,
            "Kernel_StartListenServer");
    auto* kernel_update =
        load_symbol<void(KernelHandle*, float)>(library, "Kernel_Update");
    auto* kernel_submit_player_input =
        load_symbol<void(KernelHandle*, std::uint32_t, const KernelPlayerInput*)>(
            library,
            "Kernel_SubmitPlayerInput");
    auto* kernel_get_render_states =
        load_symbol<std::uint32_t(KernelHandle*, RenderEntityState*, std::uint32_t)>(
            library,
            "Kernel_GetRenderStates");
    auto* kernel_get_render_states_at_time =
        load_symbol<std::uint32_t(
            KernelHandle*,
            std::uint64_t,
            RenderEntityState*,
            std::uint32_t)>(library, "Kernel_GetRenderStatesAtTime");
    auto* kernel_get_skeleton_render_states =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelSkeletonRenderState*,
            std::uint32_t,
            KernelBoneLocalTransform*,
            std::uint32_t,
            KernelSkeletonRenderStateResult*)>(
            library,
            "Kernel_GetSkeletonRenderStates");
    auto* kernel_get_skeleton_bind_pose =
        load_symbol<std::uint32_t(
            KernelHandle*,
            std::uint32_t,
            std::uint64_t,
            KernelBoneLocalTransform*,
            std::uint32_t)>(library, "Kernel_GetSkeletonBindPose");
    [[maybe_unused]] auto* kernel_get_skeleton_render_states_at_time =
        load_symbol<std::uint32_t(
            KernelHandle*,
            std::uint64_t,
            KernelSkeletonRenderState*,
            std::uint32_t,
            KernelBoneLocalTransform*,
            std::uint32_t,
            KernelSkeletonRenderStateResult*)>(
            library,
            "Kernel_GetSkeletonRenderStatesAtTime");
    [[maybe_unused]] auto* kernel_get_projectile_templates =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelProjectileTemplateDefinition*,
            std::uint32_t)>(library, "Kernel_GetProjectileTemplates");
    [[maybe_unused]] auto* kernel_get_action_template =
        load_symbol<bool(
            KernelHandle*,
            std::uint32_t,
            KernelActionTemplateDefinition*)>(library, "Kernel_GetActionTemplate");
    [[maybe_unused]] auto* kernel_get_actor_templates =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelActorTemplateDefinition*,
            std::uint32_t)>(library, "Kernel_GetActorTemplates");
    [[maybe_unused]] auto* kernel_get_collider_templates =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelColliderTemplateDefinition*,
            std::uint32_t)>(library, "Kernel_GetColliderTemplates");
    [[maybe_unused]] auto* kernel_get_collider_bindings =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelColliderBindingDefinition*,
            std::uint32_t)>(library, "Kernel_GetColliderBindings");
    [[maybe_unused]] auto* kernel_query_vision_state =
        load_symbol<std::uint32_t(
            KernelHandle*,
            const KernelVisionStateQuery*,
            KernelVisionStateView*,
            std::uint32_t)>(library, "Kernel_QueryVisionState");
    auto* kernel_poll_events =
        load_symbol<std::uint32_t(KernelHandle*, KernelEvent*, std::uint32_t)>(
            library,
            "Kernel_PollEvents");
    auto* kernel_poll_entity_lifecycle_events =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelEntityLifecycleEvent*,
            std::uint32_t)>(library, "Kernel_PollEntityLifecycleEvents");
    auto* kernel_poll_local_action_results =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelLocalActionResult*,
            std::uint32_t)>(library, "Kernel_PollLocalActionResults");
    auto* kernel_poll_remote_action_presentation_events =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelRemoteActionPresentationEvent*,
            std::uint32_t)>(library, "Kernel_PollRemoteActionPresentationEvents");
    auto* kernel_query_status_effects =
        load_symbol<std::uint32_t(
            KernelHandle*,
            std::uint32_t,
            KernelStatusEffectView*,
            std::uint32_t)>(library, "Kernel_QueryStatusEffects");
    auto* kernel_get_local_player_info =
        load_symbol<bool(KernelHandle*, KernelLocalPlayerInfo*)>(
            library,
            "Kernel_GetLocalPlayerInfo");
    auto* kernel_get_local_weapon_state =
        load_symbol<bool(KernelHandle*, KernelLocalWeaponState*)>(
            library,
            "Kernel_GetLocalWeaponState");
    require(!kernel_get_local_weapon_state(nullptr, nullptr));
    auto* kernel_lan_discovery_create =
        load_symbol<KernelLANDiscoveryHandle*()>(
            library,
            "Kernel_LANDiscovery_Create");
    auto* kernel_lan_discovery_destroy =
        load_symbol<void(KernelLANDiscoveryHandle*)>(
            library,
            "Kernel_LANDiscovery_Destroy");
    [[maybe_unused]] auto* kernel_lan_discovery_start_server =
        load_symbol<bool(KernelLANDiscoveryHandle*, const KernelLANDiscoveryServerConfig*)>(
            library,
            "Kernel_LANDiscovery_StartServer");
    [[maybe_unused]] auto* kernel_lan_discovery_stop_server =
        load_symbol<void(KernelLANDiscoveryHandle*)>(
            library,
            "Kernel_LANDiscovery_StopServer");
    [[maybe_unused]] auto* kernel_lan_discovery_query =
        load_symbol<bool(KernelLANDiscoveryHandle*, const KernelLANDiscoveryQueryConfig*)>(
            library,
            "Kernel_LANDiscovery_Query");
    [[maybe_unused]] auto* kernel_lan_discovery_poll_results =
        load_symbol<std::uint32_t(
            KernelLANDiscoveryHandle*,
            KernelLANDiscoveryResult*,
            std::uint32_t)>(library, "Kernel_LANDiscovery_PollResults");
    [[maybe_unused]] auto* kernel_lan_discovery_clear_results =
        load_symbol<void(KernelLANDiscoveryHandle*)>(
            library,
            "Kernel_LANDiscovery_ClearResults");
    auto* kernel_server_create_entity =
        load_symbol<bool(
            KernelHandle*,
            const KernelServerEntityCreateInfo*,
            std::uint32_t*)>(library, "Kernel_ServerCreateEntity");
    auto* kernel_server_destroy_entity =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t)>(
            library,
            "Kernel_ServerDestroyEntity");
    [[maybe_unused]] auto* kernel_server_set_entity_transform =
        load_symbol<bool(
            KernelHandle*,
            std::uint32_t,
            const KernelVec3*,
            const KernelQuat*)>(library, "Kernel_ServerSetEntityTransform");
    [[maybe_unused]] auto* kernel_server_set_entity_velocity =
        load_symbol<bool(KernelHandle*, std::uint32_t, const KernelVec3*)>(
            library,
            "Kernel_ServerSetEntityVelocity");
    auto* kernel_server_set_entity_state =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint16_t, std::uint32_t)>(
            library,
            "Kernel_ServerSetEntityState");
    auto* kernel_server_set_entity_health =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint16_t)>(
            library,
            "Kernel_ServerSetEntityHealth");
    auto* kernel_server_set_entity_movement_collision_mask =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t)>(
            library,
            "Kernel_ServerSetEntityMovementCollisionMask");
    auto* kernel_server_set_fall_death_height =
        load_symbol<bool(KernelHandle*, float)>(
            library,
            "Kernel_ServerSetFallDeathHeight");
    auto* kernel_server_apply_status_effect =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t, std::uint32_t)>(
            library,
            "Kernel_ServerApplyStatusEffect");
    auto* kernel_server_remove_status_effect =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t)>(
            library,
            "Kernel_ServerRemoveStatusEffect");
    auto* kernel_server_mount_entity =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t, std::uint32_t)>(
            library,
            "Kernel_ServerMountEntity");
    auto* kernel_server_create_portal =
        load_symbol<bool(
            KernelHandle*,
            const KernelServerPortalCreateInfo*,
            std::uint32_t*,
            std::uint32_t*)>(library, "Kernel_ServerCreatePortal");
    auto* kernel_server_create_portal_with_exit_rotation =
        load_symbol<bool(
            KernelHandle*,
            const KernelServerPortalCreateInfo*,
            const KernelQuat*,
            std::uint32_t*,
            std::uint32_t*)>(library, "Kernel_ServerCreatePortalWithExitRotation");
    auto* kernel_server_set_entity_portal_blocked =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t)>(
            library,
            "Kernel_ServerSetEntityPortalBlocked");
    auto* kernel_add_static_scene_slot =
        load_symbol<bool(KernelHandle*, const KernelStaticSceneSlotConfig*)>(
            library,
            "Kernel_AddStaticSceneSlot");
    auto* kernel_remove_static_scene_slot =
        load_symbol<bool(KernelHandle*, std::uint32_t)>(
            library,
            "Kernel_RemoveStaticSceneSlot");
    auto* kernel_set_static_scene_player_barriers =
        load_symbol<bool(KernelHandle*, const KernelStaticScenePlayerBarriersConfig*)>(
            library,
            "Kernel_SetStaticScenePlayerBarriers");
    auto* kernel_server_query_damage_records =
        load_symbol<std::uint32_t(KernelHandle*, KernelDamageRecord*, std::uint32_t)>(
            library,
            "Kernel_ServerQueryDamageRecords");
    auto* kernel_submit_agent_command =
        load_symbol<bool(KernelHandle*, const KernelAgentCommand*)>(
            library,
            "Kernel_SubmitAgentCommand");
    auto* kernel_poll_agent_command_outcomes =
        load_symbol<std::uint32_t(KernelHandle*, KernelAgentCommandOutcome*, std::uint32_t)>(
            library,
            "Kernel_PollAgentCommandOutcomes");
    auto* kernel_server_poll_agent_commands =
        load_symbol<std::uint32_t(KernelHandle*, KernelAgentCommand*, std::uint32_t)>(
            library,
            "Kernel_ServerPollAgentCommands");
    auto* kernel_server_send_agent_command_outcome =
        load_symbol<bool(KernelHandle*, const KernelAgentCommandOutcome*)>(
            library,
            "Kernel_ServerSendAgentCommandOutcome");
    [[maybe_unused]] auto* kernel_server_revive_entity =
        load_symbol<bool(KernelHandle*, const KernelServerReviveInfo*)>(
            library,
            "Kernel_ServerReviveEntity");
    [[maybe_unused]] auto* kernel_server_clear_inventory_container =
        load_symbol<bool(KernelHandle*, KernelInventoryContainerId)>(
            library,
            "Kernel_ServerClearInventoryContainer");
    [[maybe_unused]] auto* kernel_server_submit_entity_input =
        load_symbol<bool(KernelHandle*, std::uint32_t, const KernelPlayerInput*)>(
            library,
            "Kernel_ServerSubmitEntityInput");
    auto* kernel_server_set_entity_combat_state =
        load_symbol<bool(
            KernelHandle*,
            std::uint32_t,
            const KernelCombatStateDefinition*)>(
            library,
            "Kernel_ServerSetEntityCombatState");
    [[maybe_unused]] auto* kernel_server_set_entity_vision_config =
        load_symbol<bool(
            KernelHandle*,
            std::uint32_t,
            const KernelAgentVisionConfig*)>(
            library,
            "Kernel_ServerSetEntityVisionConfig");
    [[maybe_unused]] auto* kernel_server_clear_entity_vision_config =
        load_symbol<bool(KernelHandle*, std::uint32_t)>(
            library,
            "Kernel_ServerClearEntityVisionConfig");
    auto* kernel_server_set_entity_weapon_mechanics =
        load_symbol<bool(
            KernelHandle*,
            std::uint32_t,
            const KernelWeaponMechanicsDefinition*)>(
            library,
            "Kernel_ServerSetEntityWeaponMechanics");
    auto* kernel_server_clear_entity_weapon_mechanics =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint8_t)>(
            library,
            "Kernel_ServerClearEntityWeaponMechanics");
    auto* kernel_server_validate_mechanics_config =
        load_symbol<bool(const KernelWeaponMechanicsDefinition*)>(
            library,
            "Kernel_ServerValidateMechanicsConfig");
    auto* kernel_server_get_entity_weapon_mechanics =
        load_symbol<bool(
            KernelHandle*,
            std::uint32_t,
            std::uint8_t,
            KernelWeaponMechanicsDefinition*)>(
            library,
            "Kernel_ServerGetEntityWeaponMechanics");
    [[maybe_unused]] auto* kernel_server_get_homing_state =
        load_symbol<bool(KernelHandle*, std::uint32_t, KernelHomingState*)>(
            library,
            "Kernel_ServerGetHomingState");
    auto* kernel_server_get_entity_state =
        load_symbol<bool(KernelHandle*, std::uint32_t, KernelServerEntityState*)>(
            library,
            "Kernel_ServerGetEntityState");
    [[maybe_unused]] auto* kernel_server_query_entities =
        load_symbol<std::uint32_t(
            KernelHandle*,
            std::uint16_t,
            KernelServerEntityState*,
            std::uint32_t)>(library, "Kernel_ServerQueryEntities");
    [[maybe_unused]] auto* kernel_submit_gameplay_request =
        load_symbol<bool(KernelHandle*, const KernelGameplayRequest*)>(
            library, "Kernel_SubmitGameplayRequest");
    [[maybe_unused]] auto* kernel_server_submit_gameplay_request =
        load_symbol<bool(KernelHandle*, const KernelGameplayRequest*)>(
            library, "Kernel_ServerSubmitGameplayRequest");
    [[maybe_unused]] auto* kernel_get_item_instance =
        load_symbol<bool(
            KernelHandle*, KernelItemInstanceId, KernelItemInstanceView*)>(
            library, "Kernel_GetItemInstance");
    [[maybe_unused]] auto* kernel_poll_gameplay_request_outcomes =
        load_symbol<std::uint32_t(
            KernelHandle*, KernelGameplayRequestOutcome*, std::uint32_t)>(
            library, "Kernel_PollGameplayRequestOutcomes");
    [[maybe_unused]] auto* kernel_poll_inventory_deltas =
        load_symbol<std::uint32_t(
            KernelHandle*,
            KernelInventoryContainerId,
            KernelInventoryDelta*,
            std::uint32_t)>(library, "Kernel_PollInventoryDeltas");
    [[maybe_unused]] auto* kernel_copy_owned_inventory_containers =
        load_symbol<std::uint32_t(
            KernelHandle*,
            std::uint32_t,
            KernelInventoryContainerView*,
            std::uint32_t)>(library, "Kernel_CopyOwnedInventoryContainers");
    auto* game_server_get_abi_info =
        load_symbol<bool(GameServerAbiInfo*, std::uint32_t)>(
            library,
            "GameServer_GetAbiInfo");
    auto* game_server_create =
        load_symbol<GameServerHandle*(KernelHandle*)>(library, "GameServer_Create");
    auto* game_server_create_with_weapon_template_directory =
        load_symbol<GameServerHandle*(KernelHandle*, const char*)>(
            library,
            "GameServer_CreateWithWeaponTemplateDirectory");
    auto* game_server_destroy =
        load_symbol<void(GameServerHandle*)>(library, "GameServer_Destroy");
    auto* game_server_create_with_catalog =
        load_symbol<GameServerHandle*(KernelHandle*, const std::uint8_t*, std::uint32_t, const char*,
            KernelGameplayCatalogLoadResult*)>(library, "GameServer_CreateWithGameplayCatalogFromMemory");
    auto* game_server_handle_event =
        load_symbol<void(GameServerHandle*, const KernelEvent*)>(
            library,
            "GameServer_HandleEvent");
    auto* game_server_tick =
        load_symbol<void(GameServerHandle*, float)>(library, "GameServer_Tick");
    auto* game_server_get_enemy_count =
        load_symbol<std::uint32_t(GameServerHandle*)>(
            library,
            "GameServer_GetEnemyCount");
    auto* game_server_query_weapon_template =
        load_symbol<bool(GameServerHandle*, std::uint8_t, GameServerWeaponTemplateInfo*)>(
            library,
            "GameServer_QueryWeaponTemplate");
    auto* game_server_despawn_all =
        load_symbol<void(GameServerHandle*, std::uint32_t)>(
            library,
            "GameServer_DespawnAll");
    // Terrain features: exported (both export lists) and behind their bit.
    auto* game_server_get_scene_terrain_feature_info =
        load_symbol<bool(KernelHandle*, std::uint32_t, GameServerTerrainFeatureInfo*)>(
            library,
            "GameServer_GetSceneTerrainFeatureInfo");
    auto* game_server_copy_scene_terrain_features =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
            std::uint8_t*, std::uint32_t)>(
            library,
            "GameServer_CopySceneTerrainFeatures");
    // Terrain feature names: exported (both export lists) and behind their bit.
    auto* game_server_get_scene_terrain_biome =
        load_symbol<bool(KernelHandle*, std::uint32_t, GameServerTerrainBiomeInfo*)>(
            library,
            "GameServer_GetSceneTerrainBiome");
    auto* game_server_get_scene_terrain_biome_feature =
        load_symbol<bool(KernelHandle*, std::uint32_t, std::uint32_t, GameServerTerrainBiomeFeature*)>(
            library,
            "GameServer_GetSceneTerrainBiomeFeature");
    // The canopy (giantwood K8): exported and behind its bit.
    auto* game_server_get_scene_terrain_canopy_info =
        load_symbol<bool(KernelHandle*, std::uint32_t, GameServerTerrainCanopyInfo*)>(
            library,
            "GameServer_GetSceneTerrainCanopyInfo");
    auto* game_server_copy_scene_terrain_canopy_mesh =
        load_symbol<bool(KernelHandle*, std::uint32_t, float*, std::uint32_t, std::uint32_t*, std::uint32_t)>(
            library,
            "GameServer_CopySceneTerrainCanopyMesh");
    auto* game_server_copy_scene_terrain_canopy_trunks =
        load_symbol<std::uint32_t(KernelHandle*, std::uint32_t, GameServerTerrainCanopyTrunk*, std::uint32_t)>(
            library,
            "GameServer_CopySceneTerrainCanopyTrunks");

    KernelAbiInfo abi_info{};
    require(kernel_get_abi_info(&abi_info, sizeof(abi_info)));
    require(abi_info.abi_version == KERNEL_ABI_VERSION);
    static_assert(
        (KERNEL_CAPABILITY_LOCAL_SHELTER_STATE & KERNEL_CAPABILITY_LOG_CAPTURE) == 0,
        "Shelter state and log capture must use distinct capability bits.");
    require((abi_info.capability_flags & KERNEL_CAPABILITY_LOCAL_SHELTER_STATE) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_LOG_CAPTURE) != 0);
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT) != 0);
    require(!kernel_server_set_fall_death_height(nullptr, -10.0f));
    static_assert(
        (KERNEL_CAPABILITY_SERVER_APPLY_STATUS_EFFECT &
         (KERNEL_CAPABILITY_SERVER_PORTAL_EXIT_ROTATION | KERNEL_CAPABILITY_LOG_CAPTURE)) == 0,
        "Server status apply must use its own capability bit.");
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_APPLY_STATUS_EFFECT) != 0);
    require(!kernel_server_apply_status_effect(nullptr, 1u, 1u, 0u));
    static_assert(
        (KERNEL_CAPABILITY_SERVER_REMOVE_STATUS_EFFECT &
         (KERNEL_CAPABILITY_SERVER_APPLY_STATUS_EFFECT |
          KERNEL_CAPABILITY_DAMAGE_TAKEN_STATUS | KERNEL_CAPABILITY_LOG_CAPTURE |
          KERNEL_CAPABILITY_LOCAL_SHELTER_STATE)) == 0 &&
            (KERNEL_CAPABILITY_DAMAGE_TAKEN_STATUS &
             (KERNEL_CAPABILITY_SERVER_APPLY_STATUS_EFFECT |
              KERNEL_CAPABILITY_LOG_CAPTURE | KERNEL_CAPABILITY_LOCAL_SHELTER_STATE)) == 0,
        "Server status remove and the damage-taken status need their own bits.");
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_REMOVE_STATUS_EFFECT) != 0);
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_DAMAGE_TAKEN_STATUS) != 0);
    require(!kernel_server_remove_status_effect(nullptr, 1u, 1u));
    require(!kernel_server_mount_entity(nullptr, 1u, 2u, 0u));
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_PORTALS) != 0);
    require(!kernel_server_create_portal(nullptr, nullptr, nullptr, nullptr));
    require((abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_PORTAL_EXIT_ROTATION) != 0);
    require(!kernel_server_create_portal_with_exit_rotation(nullptr, nullptr, nullptr, nullptr, nullptr));
    require(!kernel_server_set_entity_portal_blocked(nullptr, 1u, 1u));
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_STATIC_SCENE_SLOTS) != 0);
    require(!kernel_add_static_scene_slot(nullptr, nullptr));
    require(!kernel_remove_static_scene_slot(nullptr, 1u));
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_PLAYER_BARRIERS) != 0);
    require(!kernel_set_static_scene_player_barriers(nullptr, nullptr));
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS) != 0);
    require(kernel_server_query_damage_records(nullptr, nullptr, 0u) == 0u);
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_AGENT_COMMANDS) != 0);
    require(!kernel_submit_agent_command(nullptr, nullptr));
    require(kernel_poll_agent_command_outcomes(nullptr, nullptr, 0u) == 0u);
    require(kernel_server_poll_agent_commands(nullptr, nullptr, 0u) == 0u);
    require(!kernel_server_send_agent_command_outcome(nullptr, nullptr));
    {
        // A null buffer copies nothing but still starts capture.
        require(kernel_poll_log_messages(nullptr, 4u) == 0u);
        KernelLogMessage messages[4]{};
        require(kernel_poll_log_messages(messages, 4u) <= 4u);
    }
    require(abi_info.kernel_config_size == sizeof(KernelConfig));
    require(abi_info.player_input_size == sizeof(KernelPlayerInput));
    require(abi_info.render_entity_state_size == sizeof(RenderEntityState));
    require(abi_info.bone_local_transform_size ==
           sizeof(KernelBoneLocalTransform));
    require(abi_info.skeleton_render_state_size ==
           sizeof(KernelSkeletonRenderState));
    require(abi_info.skeleton_render_state_result_size ==
           sizeof(KernelSkeletonRenderStateResult));
    require(abi_info.skeleton_asset_definition_size ==
           sizeof(KernelSkeletonAssetDefinition));
    require(abi_info.skeleton_binding_definition_size ==
           sizeof(KernelSkeletonBindingDefinition));
    require(abi_info.skeleton_leg_definition_size ==
           sizeof(KernelSkeletonLegDefinition));
    require(abi_info.status_effect_view_size == sizeof(KernelStatusEffectView));
    // Fetched again under require: the call above sits inside assert(), which
    // an opt build compiles out along with the call itself.
    KernelAbiInfo weapon_abi_info{};
    require(kernel_get_abi_info(&weapon_abi_info, sizeof(weapon_abi_info)));
    require(weapon_abi_info.local_weapon_state_size ==
            sizeof(KernelLocalWeaponState));
    require((weapon_abi_info.capability_flags &
             KERNEL_CAPABILITY_LOCAL_WEAPON_STATE) != 0u);
    require((abi_info.capability_flags &
            KERNEL_CAPABILITY_SKELETON_RENDER_STATES) != 0u);
    require((abi_info.capability_flags &
            KERNEL_CAPABILITY_SKELETON_BIND_POSE) != 0u);
    require(kernel_get_skeleton_bind_pose(
               nullptr, 1u, UINT64_C(1), nullptr, 0u) == 0u);
    KernelSkeletonRenderStateResult skeleton_result{};
    skeleton_result.struct_size = sizeof(skeleton_result);
    require(kernel_get_skeleton_render_states(
               nullptr, nullptr, 0u, nullptr, 0u, &skeleton_result) == 0u);
    require(skeleton_result.status ==
           KERNEL_SKELETON_RENDER_STATUS_INVALID_ARGUMENT);
    require(abi_info.kernel_event_size == sizeof(KernelEvent));
    require((abi_info.capability_flags & KERNEL_CAPABILITY_ENTITY_LIFECYCLE_EVENTS) != 0);
    require(kernel_poll_entity_lifecycle_events(nullptr, nullptr, 0) == 0);
    require(kernel_poll_local_action_results(nullptr, nullptr, 0) == 0);
    require(kernel_poll_remote_action_presentation_events(nullptr, nullptr, 0) == 0);
    require(kernel_query_status_effects(nullptr, 1u, nullptr, 0u) == 0u);
    require(abi_info.local_player_info_size == sizeof(KernelLocalPlayerInfo));
    require(abi_info.server_entity_create_info_size ==
           sizeof(KernelServerEntityCreateInfo));
    require(abi_info.server_entity_state_size == sizeof(KernelServerEntityState));
    require(abi_info.item_template_definition_size ==
           sizeof(KernelItemTemplateDefinition));
    require(abi_info.gameplay_request_size == sizeof(KernelGameplayRequest));
    require(abi_info.gameplay_request_outcome_size ==
           sizeof(KernelGameplayRequestOutcome));
    require(abi_info.item_instance_view_size == sizeof(KernelItemInstanceView));
    require(abi_info.inventory_container_view_size ==
           sizeof(KernelInventoryContainerView));
    require(abi_info.inventory_delta_size == sizeof(KernelInventoryDelta));
    require((abi_info.capability_flags &
            KERNEL_CAPABILITY_ITEM_PROP_SYSTEM) != 0u);
    require(abi_info.weapon_mechanics_definition_size ==
           sizeof(KernelWeaponMechanicsDefinition));
    require(abi_info.actor_template_definition_size ==
           sizeof(KernelActorTemplateDefinition));
    require(abi_info.entity_template_definition_size ==
           sizeof(KernelEntityTemplateDefinition));
    require(abi_info.entity_ai_definition_size ==
           sizeof(KernelEntityAiDefinition));
    require(abi_info.action_template_definition_size ==
           sizeof(KernelActionTemplateDefinition));
    require(abi_info.action_runtime_view_size == sizeof(KernelActionRuntimeView));
    require((abi_info.capability_flags & KERNEL_CAPABILITY_ACTION_TIMELINE) != 0);
    require(abi_info.local_action_result_size == sizeof(KernelLocalActionResult));
    require(
        abi_info.remote_action_presentation_event_size ==
        sizeof(KernelRemoteActionPresentationEvent));
    require((abi_info.capability_flags & KERNEL_CAPABILITY_LOCAL_ACTION_RESULTS) != 0);
    require(
        (abi_info.capability_flags &
         KERNEL_CAPABILITY_REMOTE_ACTION_PRESENTATION) != 0);
    require(abi_info.action_intent_size == sizeof(KernelActionIntent));
    require(abi_info.action_input_size == sizeof(KernelActionInput));
    require((abi_info.capability_flags & KERNEL_CAPABILITY_ACTION_INTENTS) != 0);
    require(abi_info.projectile_mechanics_definition_size ==
           sizeof(KernelProjectileMechanicsDefinition));
    require(abi_info.area_effect_mechanics_definition_size ==
           sizeof(KernelAreaEffectMechanicsDefinition));
    require(abi_info.beam_mechanics_definition_size ==
           sizeof(KernelBeamMechanicsDefinition));
    require(abi_info.homing_mechanics_definition_size ==
           sizeof(KernelHomingMechanicsDefinition));
    require(abi_info.homing_state_size == sizeof(KernelHomingState));
    require(abi_info.lan_discovery_server_config_size ==
           sizeof(KernelLANDiscoveryServerConfig));
    require(abi_info.lan_discovery_query_config_size ==
           sizeof(KernelLANDiscoveryQueryConfig));
    require(abi_info.lan_discovery_result_size ==
           sizeof(KernelLANDiscoveryResult));
    require(abi_info.combat_state_definition_size ==
           sizeof(KernelCombatStateDefinition));
    require(abi_info.gameplay_catalog_load_result_size ==
           sizeof(KernelGameplayCatalogLoadResult));
    require(abi_info.gameplay_catalog_load_options_size ==
           sizeof(KernelGameplayCatalogLoadOptions));
    require(abi_info.agent_vision_config_size == sizeof(KernelAgentVisionConfig));
    require(abi_info.vision_state_query_size == sizeof(KernelVisionStateQuery));
    require(abi_info.vision_state_view_size == sizeof(KernelVisionStateView));
    require(
        abi_info.gameplay_catalog_manifest_size ==
        sizeof(KernelGameplayCatalogManifest));
    require(
        abi_info.gameplay_catalog_sync_status_size ==
        sizeof(KernelGameplayCatalogSyncStatus));
    require((abi_info.capability_flags & KERNEL_CAPABILITY_LISTEN_SERVER_MODE) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_LOCAL_PLAYER_INFO) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_ENTITY_CREATE) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_LAG_COMPENSATED_PROJECTILE) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_EVENT_PRESENTATION_TIME) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_RENDER_STATES_AT_TIME) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_SERVER_MECHANICS_CONFIG) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_WEAPON_METADATA_QUERY) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_PROJECTILE_RESPONSE_MASKS) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_HOMING_PROJECTILES) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_LAN_DISCOVERY) != 0);
    require((abi_info.capability_flags & KERNEL_CAPABILITY_VISION_STATE_QUERY) != 0);
    require(
        (abi_info.capability_flags & KERNEL_CAPABILITY_GAMEPLAY_CATALOG_SYNC) !=
        0);
    require(!kernel_get_abi_info(nullptr, sizeof(abi_info)));
    require(!kernel_get_abi_info(&abi_info, sizeof(abi_info) - 1));

    KernelLANDiscoveryHandle* discovery = kernel_lan_discovery_create();
    require(discovery != nullptr);
    kernel_lan_discovery_destroy(discovery);
    kernel_lan_discovery_destroy(nullptr);

    KernelBuildInfo build_info{};
    require(kernel_get_build_info(&build_info, sizeof(build_info)));
    require(build_info.struct_size == sizeof(KernelBuildInfo));
    require(std::string(build_info.module_name) == "network_kernel");
    require(build_info.module_file_name[0] != '\0');
    require(has_version_revision_suffix(build_info.module_version));
    require(build_info.protocol_version == 3u);
    require(build_info.snapshot_schema_version == 37u);
    require(build_info.packet_schema_version == 36u);
    require(build_info.git_commit[0] != '\0');
    require(std::string(build_info.git_commit) != "unknown");
    require(std::string(build_info.module_version) != build_info.git_commit);
    require(all_digits(build_info.build_timestamp));
    require(build_info.build_platform[0] != '\0');
    require(build_info.build_config[0] != '\0');
    require(build_info.compiler_info[0] != '\0');
    require(!kernel_get_build_info(nullptr, sizeof(build_info)));
    require(!kernel_get_build_info(&build_info, sizeof(build_info) - 1));
    GameServerAbiInfo game_server_abi_info{};
    require(game_server_get_abi_info(
        &game_server_abi_info,
        sizeof(game_server_abi_info)));
    require(game_server_abi_info.abi_version == GAME_SERVER_ABI_VERSION);
    require(game_server_abi_info.weapon_template_info_size ==
           sizeof(GameServerWeaponTemplateInfo));
    require(game_server_abi_info.gameplay_catalog_load_result_size ==
           sizeof(KernelGameplayCatalogLoadResult));
    require(
        (game_server_abi_info.capability_flags &
         GAME_SERVER_CAPABILITY_ENEMY_MANAGER) != 0);
    require(
        (game_server_abi_info.capability_flags &
         GAME_SERVER_CAPABILITY_WEAPON_TEMPLATE_QUERY) != 0);
    require(
        (game_server_abi_info.capability_flags &
         GAME_SERVER_CAPABILITY_TERRAIN_FEATURES) != 0);
    {
        // Nothing loaded into a null kernel: refused, not crashed.
        GameServerTerrainFeatureInfo feature_info{};
        feature_info.struct_size = sizeof(feature_info);
        require(!game_server_get_scene_terrain_feature_info(nullptr, 0u, &feature_info));
        std::uint8_t one = 0u;
        require(!game_server_copy_scene_terrain_features(nullptr, 0u, 0u, 0u, 1u, 1u, &one, 1u));
    }
    require((game_server_abi_info.capability_flags & GAME_SERVER_CAPABILITY_TERRAIN_FEATURE_NAMES) != 0);
    {
        GameServerTerrainBiomeInfo biome_info{};
        biome_info.struct_size = sizeof(biome_info);
        require(!game_server_get_scene_terrain_biome(nullptr, 0u, &biome_info));
        GameServerTerrainBiomeFeature biome_feature{};
        biome_feature.struct_size = sizeof(biome_feature);
        require(!game_server_get_scene_terrain_biome_feature(nullptr, 0u, 0u, &biome_feature));
    }
    require((game_server_abi_info.capability_flags & GAME_SERVER_CAPABILITY_TERRAIN_CANOPY) != 0);
    {
        GameServerTerrainCanopyInfo canopy_info{};
        canopy_info.struct_size = sizeof(canopy_info);
        require(!game_server_get_scene_terrain_canopy_info(nullptr, 0u, &canopy_info));
        float position = 0.0f;
        std::uint32_t index = 0u;
        require(!game_server_copy_scene_terrain_canopy_mesh(nullptr, 0u, &position, 1u, &index, 1u));
        require(game_server_copy_scene_terrain_canopy_trunks(nullptr, 0u, nullptr, 0u) == 0u);
    }
    require(!game_server_get_abi_info(nullptr, sizeof(game_server_abi_info)));
    require(!game_server_get_abi_info(
        &game_server_abi_info,
        sizeof(game_server_abi_info) - 1));
    KernelLocalPlayerInfo local_info{};
    require(!kernel_get_local_player_info(nullptr, &local_info));

    require(kernel_create(nullptr) == nullptr);

    KernelConfig config{};
    config.mode = KernelMode_ListenServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;

    KernelHandle* kernel = kernel_create(&config);
    require(kernel != nullptr);
    require(kernel_get_skeleton_bind_pose(
               kernel, 999u, UINT64_C(1), nullptr, 0u) == 0u);
    // GameServer_Create plays the catalog's start scene, the initial camp,
    // which has nobody to fight; the enemy checks below need the composed
    // mesh map with its mission, the bundle's template 5 entry.
    // On a kernel of its own: the camp's collision scene stays registered
    // after the server goes, and a kernel takes one.
    KernelHandle* camp_kernel = kernel_create(&config);
    require(camp_kernel != nullptr);
    GameServerHandle* camp_server = game_server_create(camp_kernel);
    require(camp_server != nullptr);
    game_server_destroy(camp_server);
    kernel_destroy(camp_kernel);
    const std::vector<std::uint8_t> bundle = [] {
        FILE* file = std::fopen("game_server/gameplay_catalog_bundle/bundle.zip", "rb");
        require(file != nullptr);
        std::vector<std::uint8_t> bytes;
        std::uint8_t chunk[65536];
        std::size_t got = 0;
        while ((got = std::fread(chunk, 1, sizeof(chunk), file)) != 0) bytes.insert(bytes.end(), chunk, chunk + got);
        std::fclose(file);
        return bytes;
    }();
    KernelGameplayCatalogLoadResult catalog_result{};
    catalog_result.struct_size = sizeof(catalog_result);
    GameServerHandle* game_server = game_server_create_with_catalog(
        kernel, bundle.data(), static_cast<std::uint32_t>(bundle.size()),
        "gameplay_catalog.scene_100.yaml", &catalog_result);
    if (game_server == nullptr) std::fprintf(stderr, "catalog: %s\n", catalog_result.diagnostic);
    require(game_server != nullptr);
    // After the catalog: a kernel takes its static scene before it starts.
    require(kernel_start_listen_server(kernel, 8047));

    require(game_server_create_with_weapon_template_directory(kernel, nullptr) == nullptr);
    GameServerWeaponTemplateInfo template_info{};
    template_info.struct_size = sizeof(template_info);
    // Fire Ball: the Rocket (3), which this used to query, is retired.
    require(game_server_query_weapon_template(game_server, 25, &template_info));
    require(template_info.mechanics.fire_mode == KernelWeaponFireMode_Projectile);
    require(template_info.mechanics.projectile_template_id != 0u);
    require(kernel_get_local_player_info(kernel, &local_info));
    require(local_info.peer_id == 1);
    require(local_info.player_net_id != 0);
    require(local_info.has_welcome != 0u);
    require(local_info.connected != 0u);
    std::array<KernelEvent, 16> events{};
    std::uint32_t event_count = kernel_poll_events(
        kernel,
        events.data(),
        static_cast<std::uint32_t>(events.size()));
    for (std::uint32_t index = 0; index < event_count; ++index) {
        game_server_handle_event(game_server, &events[index]);
    }
    KernelEvent joined_event{};
    joined_event.type = KernelEventType_PlayerJoined;
    joined_event.net_id = local_info.player_net_id;
    joined_event.peer_id = local_info.peer_id;
    game_server_handle_event(game_server, &joined_event);
    KernelCombatStateDefinition local_combat{};
    local_combat.struct_size = sizeof(local_combat);
    local_combat.hp = 100;
    local_combat.max_hp = 100;
    local_combat.active_weapon_slot = 0;
    local_combat.weapon_slot_count = 1;
    local_combat.weapon_ids[0] = 0;
    local_combat.collider_template_id = 1;
    local_combat.move_speed_meters_per_second = 5.0f;
    local_combat.hitbox_center = KernelVec3{0.0f, 0.9f, 0.0f};
    local_combat.hitbox_half_extents = KernelVec3{0.35f, 0.9f, 0.35f};
    require(kernel_server_set_entity_combat_state(
        kernel,
        local_info.player_net_id,
        &local_combat));

    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_type = 1;
    create_info.actor_type = KernelActorType_Agent;
    create_info.position = KernelVec3{2.0f, 0.0f, 0.0f};
    create_info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t enemy = 0;
    require(kernel_server_create_entity(kernel, &create_info, &enemy));
    require(enemy != 0);
    KernelCombatStateDefinition combat_state{};
    combat_state.struct_size = sizeof(combat_state);
    combat_state.hp = 240;
    combat_state.max_hp = 240;
    combat_state.active_weapon_slot = 0;
    combat_state.weapon_slot_count = 1;
    combat_state.weapon_ids[0] = 25;
    combat_state.collider_template_id = 2;
    combat_state.hitbox_center = KernelVec3{0.0f, 0.8f, 0.0f};
    combat_state.hitbox_half_extents = KernelVec3{0.4f, 0.8f, 0.4f};
    combat_state.ammo[0] = 3;
    combat_state.reserve_magazines[0] = 6;
    require(kernel_server_set_entity_combat_state(kernel, enemy, &combat_state));
    KernelWeaponMechanicsDefinition fire_ball{};
    fire_ball.struct_size = sizeof(fire_ball);
    fire_ball.weapon_id = 25;
    fire_ball.fire_mode = KernelWeaponFireMode_Projectile;
    fire_ball.magazine_size = 3;
    fire_ball.reserve_magazines = 6;
    fire_ball.damage = 5;
    fire_ball.fire_action_template_id = 1001u;
    fire_ball.reload_action_template_id = 2001u;
    fire_ball.projectile_template_id = 44;
    require(kernel_server_validate_mechanics_config(&fire_ball));
    require(!kernel_server_set_entity_weapon_mechanics(kernel, enemy, &fire_ball));
    KernelWeaponMechanicsDefinition queried_weapon{};
    queried_weapon.struct_size = sizeof(queried_weapon);
    require(!kernel_server_get_entity_weapon_mechanics(
        kernel, enemy, 25, &queried_weapon));
    require(kernel_server_set_entity_state(kernel, enemy, 4, 8));
    KernelServerEntityState server_state{};
    server_state.struct_size = sizeof(server_state);
    require(kernel_server_get_entity_state(kernel, enemy, &server_state));
    require(server_state.net_id == enemy);
    require(server_state.hp == 240);
    require(server_state.max_hp == 240);
    require(server_state.animation_state == 4);
    require(kernel_server_set_entity_health(kernel, enemy, 123));
    server_state = KernelServerEntityState{};
    server_state.struct_size = sizeof(server_state);
    require(kernel_server_get_entity_state(kernel, enemy, &server_state));
    require(server_state.hp == 123);
    require(server_state.max_hp == 240);
    require(kernel_server_destroy_entity(
        kernel,
        enemy,
        KernelDespawnReason_Destroyed));
    require(!kernel_server_clear_entity_weapon_mechanics(kernel, enemy, 25));

    KernelPlayerInput input{};
    input.input_seq = 1;
    input.client_action_time_us = 33333;
    input.move = KernelVec2{1.0f, 0.0f};
    input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    input.action_intent = KernelActionIntent{
        1u, KernelActionBinding_PrimaryFire, 0u, 0u};
    kernel_submit_player_input(kernel, 1, &input);
    kernel_update(kernel, 1.0f / 30.0f);

    std::array<RenderEntityState, 16> states{};
    const std::uint32_t state_count = kernel_get_render_states(
        kernel,
        states.data(),
        static_cast<std::uint32_t>(states.size()));
    require(state_count >= 1);
    bool saw_local_player_health = false;
    for (std::uint32_t index = 0; index < state_count; ++index) {
        if (states[index].net_id == local_info.player_net_id) {
            saw_local_player_health =
                states[index].hp == 100 && states[index].max_hp == 100;
        }
    }
    require(saw_local_player_health);
    require(kernel_get_render_states_at_time(
               kernel,
               33333,
               states.data(),
               static_cast<std::uint32_t>(states.size())) >= 1);

    event_count = kernel_poll_events(
        kernel,
        events.data(),
        static_cast<std::uint32_t>(events.size()));
    require(event_count >= 1);
    for (std::uint32_t index = 0; index < event_count; ++index) {
        game_server_handle_event(game_server, &events[index]);
    }
    for (int frame = 0; frame < 3; ++frame) {
        game_server_tick(game_server, 1.0f / 30.0f);
        kernel_update(kernel, 1.0f / 30.0f);
        event_count = kernel_poll_events(
            kernel,
            events.data(),
            static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t index = 0; index < event_count; ++index) {
            game_server_handle_event(game_server, &events[index]);
        }
    }
    game_server_tick(game_server, 1.0f / 30.0f);
    // The shipped mission places gingerbread nests, which are props; the
    // agents are what a nest puts out once its spawner's interval is up (8 s
    // as authored). Counts and intervals are tuning, so wait for any.
    for (int frame = 0; frame < 30 * 20 &&
                        game_server_get_enemy_count(game_server) == 0u;
         ++frame) {
        game_server_tick(game_server, 1.0f / 30.0f);
        kernel_update(kernel, 1.0f / 30.0f);
        event_count = kernel_poll_events(
            kernel,
            events.data(),
            static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t index = 0; index < event_count; ++index) {
            game_server_handle_event(game_server, &events[index]);
        }
    }
    require(game_server_get_enemy_count(game_server) > 0u);
    game_server_despawn_all(game_server, KernelDespawnReason_Destroyed);
    game_server_tick(game_server, 1.0f / 30.0f);
    require(game_server_get_enemy_count(game_server) == 0);
    kernel_update(kernel, 1.0f / 30.0f);

    game_server_destroy(game_server);
    kernel_destroy(kernel);
    require(dlclose(library) == 0);
    return 0;
}
