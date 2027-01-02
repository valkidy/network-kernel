using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Net.Sockets;
using System.Reflection;
using System.Text;
using System.Threading;
using UnityEditor;
using UnityEngine;
using NetworkExample.Kernel;
using NetworkExample.Kernel.Client;
using NetworkExample.Kernel.Host;
using NetworkExample.Kernel.Presentation;

namespace NetworkExample.Kernel.Editor
{
    public static class NetworkKernelAbiSmokeRunner
    {
        private static uint nextActionInstanceId = 1;

        [MenuItem("Tools/Network Example/Kernel Package/Run ABI Smoke", false, 300)]
        public static void Run()
        {
            KernelAbi.ValidateNativeAbi();
            GameServerAbi.ValidateNativeAbi();
            KernelAbiInfo info = KernelAbi.GetInfo();
            Require(KernelConstants.AbiVersion == 119, "Managed kernel ABI version was not v119.");
            Require(
                KernelEntityTemplateDefinition.StructSize == 12880 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("has_seat") == 12860 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("seat_offset") == 12864,
                "Kernel ABI 118 rider seat layout mismatch.");
            Require(
                KernelConstants.MaxBodyBoxes == 4 &&
                KernelConstants.ImmuneEffectImpulse == 1U &&
                KernelConstants.ImmuneEffectPull == 2U &&
                KernelConstants.ImmuneEffectSuspend == 4U &&
                KernelConstants.ImmuneEffectParalysis == 8U &&
                KernelConstants.ImmuneEffectAll == 15U &&
                KernelConstants.ImpulseFlagCancelFall == 1 &&
                KernelBodyBoxDefinition.StructSize == 28 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelBodyBoxDefinition>("hit_zone") == 24 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("immune_effects") == 12740 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("body_box_count") == 12744 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("body_boxes") == 12748,
                "Kernel ABI 117 body boxes and effect immunity layout mismatch.");
            Require(
                KernelConstants.ActionRepeatLayoutDisc == 0 &&
                KernelConstants.ActionRepeatLayoutLine == 1 &&
                KernelConstants.ActionRepeatLayoutCylinder == 2 &&
                KernelActionDefinition.StructSize == 192 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("repeat_layout") == 90 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("repeat_scatter_radius") == 92,
                "Kernel action repeat layout mismatch.");
            Require(
                KernelWeaponMechanicsDefinition.StructSize == 52 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelWeaponMechanicsDefinition>("strike_lead_ticks") == 17 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelWeaponMechanicsDefinition>("move_jump") == 18 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelWeaponMechanicsDefinition>("jump_air_acceleration") == 19 &&
                KernelConstants.VisualFlagJumping == 0x00100000U &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelWeaponMechanicsDefinition>("pellet_spread") == 20 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelWeaponMechanicsDefinition>("muzzle_height") == 48,
                "Kernel weapon jump, targeted strike and muzzle height layout mismatch.");
            Require(
                System.Runtime.InteropServices.Marshal.SizeOf<KernelProjectileBounceDefinition>() == 12 &&
                KernelProjectileMechanicsDefinition.StructSize == 3468 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileMechanicsDefinition>("bounce") == 3456 &&
                System.Runtime.InteropServices.Marshal.SizeOf<KernelProjectileTemplateDefinition>() == 3480,
                "Kernel ABI 119 projectile bounce layout mismatch.");
            Require(
                KernelPlayerBarrierBox.StructSize == 28 &&
                KernelConstants.MovementLayerPlayerBarrier == 0x00000020U &&
                KernelConstants.MovementMaskSupported == 0x0000003bU &&
                (KernelConstants.MovementMaskDefault & KernelConstants.MovementLayerPlayerBarrier) == 0U,
                "Player barrier layout or movement layer mismatch.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityPlayerBarriers) != 0UL,
                "Kernel player barrier capability was missing.");
            Require(
                KernelLocalWeaponState.StructSize == 20 &&
                info.local_weapon_state_size == KernelLocalWeaponState.StructSize,
                "Kernel local weapon state layout was not 20 bytes.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityLocalWeaponState) != 0,
                "Kernel local weapon state capability was missing.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityServerEntityMovementMaskWrite) != 0,
                "Kernel server entity movement-mask-write capability was missing.");
            Require(
                RenderEntityState.StructSize == 168,
                "Managed RenderEntityState layout was not 168 bytes.");
            RequireClientPredictionFailureStateTransition();
            Require(
                (info.capability_flags & KernelConstants.CapabilityEntityLifecycleEvents) != 0,
                "Kernel lifecycle event capability was missing.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityVisionStateQuery) != 0,
                "Kernel vision state query capability was missing.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityGameplayCatalogSync) != 0,
                "Kernel gameplay catalog sync capability was missing.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityControlPlaneRpc) != 0,
                "Kernel control-plane RPC capability was missing.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityActionTimeline) != 0 &&
                (info.capability_flags & KernelConstants.CapabilityActionIntents) != 0,
                "Kernel action timeline capabilities were missing.");
            Require(
                (info.capability_flags & KernelConstants.CapabilityItemPropSystem) != 0,
                "Kernel item/prop system capability was missing.");
            Require(
                info.gameplay_catalog_manifest_size ==
                    KernelGameplayCatalogManifest.StructSize,
                "Kernel gameplay catalog manifest size mismatch.");
            Require(
                info.gameplay_catalog_sync_status_size ==
                    KernelGameplayCatalogSyncStatus.StructSize,
                "Kernel gameplay catalog sync status size mismatch.");
            Require(
                KernelConstants.CollisionLayerAgentVision == 0x00000010U,
                "Kernel agent vision collision layer mismatch.");
            Require(
                KernelConstants.MovementLayerTerrain == 0x00000001U &&
                KernelConstants.MovementLayerStaticObstacle == 0x00000002U &&
                KernelConstants.MovementLayerActor == 0x00000008U &&
                KernelConstants.MovementMaskDefault == 0x0000000bU,
                "Kernel movement layer ABI mismatch.");
            Require(
                KernelColliderShapeType.Cone == (KernelColliderShapeType)4,
                "Kernel cone collider shape type mismatch.");
            Require(
                KernelColliderPurpose.Vision == (KernelColliderPurpose)(1U << 3),
                "Kernel vision collider purpose mismatch.");
            Require(
                KernelVec4.StructSize == 16,
                "KernelVec4 layout size mismatch.");
            Require(
                KernelPhysicsConfig.StructSize == 12 &&
                KernelSessionRulesConfig.StructSize == 12,
                "Kernel configuration layout size mismatch.");
            Require(
                KernelMovementDefinition.StructSize == 56,
                "Kernel movement definition layout size mismatch.");
            Require(
                KernelBoneLocalTransform.StructSize == 40 &&
                KernelSkeletonRenderState.StructSize == 40 &&
                KernelSkeletonRenderStateResult.StructSize == 48 &&
                KernelSkeletonBindingDefinition.StructSize == 920,
                $"Kernel skeleton ABI layout size mismatch: bone={KernelBoneLocalTransform.StructSize} " +
                $"state={KernelSkeletonRenderState.StructSize} " +
                $"result={KernelSkeletonRenderStateResult.StructSize} " +
                $"binding={KernelSkeletonBindingDefinition.StructSize}.");
            Require(
                (info.capability_flags &
                 KernelConstants.CapabilitySkeletonRenderStates) != 0,
                "Kernel skeleton render-state capability was missing.");
            RequireSkeletonBindingValidation();
            RequireSkeletonAbsolutePoseApplication();
            Require(
                (KernelConstants.VisualFlagHpUnknown & KernelConstants.VisualFlagDead) == 0,
                "Kernel HpUnknown visual flag overlapped Dead.");
            Require(
                KernelConstants.VisualFlagGrounded == 0x00000010U &&
                KernelConstants.VisualFlagFalling == 0x00000020U &&
                KernelConstants.VisualFlagLanded == 0x00000040U &&
                KernelEventType.ActorLanded == (KernelEventType)12,
                "Kernel grounding presentation ABI mismatch.");
            Require(
                KernelConstants.VisualFlagStaggered == 0x00000080U &&
                KernelEventType.Staggered == (KernelEventType)14 &&
                KernelLocalActionResultReason.Staggered == (KernelLocalActionResultReason)13 &&
                KernelLocalActionResultReason.KnockedBack == (KernelLocalActionResultReason)14 &&
                KernelConstants.MaxStaggerTicks == 300U,
                "Kernel hit stagger ABI mismatch.");
            Require(
                System.Runtime.InteropServices.Marshal.SizeOf<KernelActionTriggerDefinition>() == 1628 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("damage_stagger") >
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("impulse_strength_vertical") &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("stagger_immunity_ticks") >
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("force_resistance"),
                "Kernel hit stagger fields are not appended in native order.");
            Require(
                KernelEventType.EntityDied == (KernelEventType)15 &&
                KernelDespawnReason.Retired == (KernelDespawnReason)5 &&
                KernelGameplayRequestRejectionReason.InstigatorDead ==
                    (KernelGameplayRequestRejectionReason)17 &&
                KernelDeathPolicy.Dormant == (KernelDeathPolicy)2 &&
                KernelConstants.CapabilityServerEntityRevive == 0x0000400000000000UL &&
                KernelConstants.CapabilityServerInventoryClear == 0x0000800000000000UL,
                "Kernel death and revive ABI mismatch.");
            Require(
                System.Runtime.InteropServices.Marshal.SizeOf<KernelServerReviveInfo>() == 16 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("death_policy") >
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("stagger_immunity_ticks"),
                "Kernel death policy is not appended in native order, or the revive info layout drifted.");
            Require(
                KernelConstants.MaxKnockdownRecoveryTicks == 300U &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("knockdown_recovery_ticks") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("death_policy") + sizeof(uint),
                "Kernel knockdown recovery ABI mismatch.");
            Require(
                KernelConstants.CapabilityLogCapture == 0x0001000000000000UL &&
                KernelLogLevel.Critical == (KernelLogLevel)5 &&
                KernelConstants.LogMessageTextSize == 512 &&
                System.Runtime.InteropServices.Marshal.SizeOf<KernelLogMessage>() == 536 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelLogMessage>("sequence") == 16 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelLogMessage>("text") == 24,
                "Kernel log capture ABI mismatch.");
            Require(KernelLog.IsSupported, "Kernel log capture capability is missing.");
            KernelLog.StartCapture();
            Require(
                KernelLog.Poll(new KernelLogLine[4]) <= 4,
                "Kernel_PollLogMessages returned more lines than asked for.");
            Require(
                GameServerConstants.MessageMissionState == 12 &&
                GameServerConstants.MissionPhaseNone == 0 &&
                GameServerConstants.MissionPhaseAltars == 1 &&
                GameServerConstants.MissionPhaseBoss == 2 &&
                GameServerConstants.MissionPhaseCountdown == 3 &&
                GameServerConstants.MissionPhaseExtract == 4 &&
                GameServerConstants.MissionObjectiveAltar == 1 &&
                GameServerConstants.MissionObjectiveKill == 2 &&
                GameServerConstants.MissionObjectiveOpen == 0 &&
                GameServerConstants.MissionObjectiveDone == 1 &&
                GameServerConstants.MissionObjectiveHolding == 2 &&
                GameServerConstants.MissionObjectiveHoldPaused == 3 &&
                GameServerConstants.MissionObjectiveTimedOut == 4 &&
                GameServerConstants.MissionObjectiveGuards == 5 &&
                GameServerConstants.MissionObjectiveWaiting == 6 &&
                GameServerConstants.MissionStateVersion == 17 &&
                GameServerConstants.MissionObjectiveFlagMarked == 1 &&
                GameServerConstants.MissionObjectiveFlagBoss == 2 &&
                GameServerConstants.AltarFunctionReveal == 3 &&
                GameServerConstants.AltarUnlockGuards == 2 &&
                GameServerConstants.AltarUnlockWait == 3 &&
                GameServerConstants.GuardKindId("warrior") == GameServerConstants.GuardKindWarrior &&
                GameServerConstants.GuardKindId("mage") == GameServerConstants.GuardKindMage &&
                GameServerConstants.UiMissionAltar == 6,
                "GameServer mission protocol constants mismatch.");
            Require(
                KernelConstants.MaxActionRepeat == 32U &&
                GameServerConstants.UiNetworkTerminal == 5U &&
                KernelWeaponFireMode.TargetedStrike == (KernelWeaponFireMode)4 &&
                KernelProjectileReplication.Derived == (KernelProjectileReplication)1 &&
                KernelProjectileLaunchType.Descent == (KernelProjectileLaunchType)1 &&
                KernelProjectileLaunchDefinition.StructSize == 24 &&
                KernelActionDefinition.StructSize == 192 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("spawn_lifetime_ticks") == 84 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileLaunchDefinition>("fall_ticks") == 20 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileLaunchDefinition>("clear_path") == 5 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileMechanicsDefinition>("launch") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileMechanicsDefinition>("collision_query_mode") + 4,
                "Kernel targeted strike ABI mismatch.");
            Require(
                KernelEntityTriggerActionType.ApplyPull == (KernelEntityTriggerActionType)9 &&
                KernelEventVec3Source.SubjectPosition == (KernelEventVec3Source)4 &&
                KernelEventVec3Source.SurfaceNormal == (KernelEventVec3Source)5 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("pull_mode") == 100,
                "Kernel apply_pull ABI mismatch.");
            Require(
                KernelEntityTriggerActionType.OpenUi == (KernelEntityTriggerActionType)10 &&
                KernelEventType.UiOpened == (KernelEventType)16 &&
                KernelEventType.ShelterChanged == (KernelEventType)17 &&
                KernelGameplayRequestRejectionReason.InstigatorSheltered == (KernelGameplayRequestRejectionReason)18 &&
                KernelLocalActionResultReason.Sheltered == (KernelLocalActionResultReason)15 &&
                KernelActionDefinition.StructSize == 192 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("ui_id") == 116 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("spawn_placement") == 120 &&
                System.Runtime.InteropServices.Marshal.SizeOf<KernelEvent>() == 48 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEvent>("related_net_id") == 44 &&
                KernelPropPopulationRuleDefinition.StructSize == 16 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("shelter_capacity") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("knockdown_recovery_ticks") + sizeof(uint) &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("shelter_hides_occupants") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("shelter_capacity") + sizeof(uint) &&
                KernelLocalShelterState.StructSize == 16 &&
                info.local_shelter_state_size == KernelLocalShelterState.StructSize &&
                KernelConstants.CapabilityLocalShelterState == 0x0002000000000000UL &&
                (KernelConstants.CapabilityLocalShelterState & KernelConstants.CapabilityLogCapture) == 0UL &&
                (info.capability_flags & KernelConstants.CapabilityLocalShelterState) != 0UL &&
                KernelConstants.SpawnPlacementClear == 1U &&
                KernelConstants.ShelterCapacity == 4U,
                "Kernel buildings (ABI 96) mismatch.");
            Require(
                KernelAreaEffectShape.Cylinder == (KernelAreaEffectShape)1 &&
                KernelAreaEffectMotion.GroundFollow == (KernelAreaEffectMotion)1 &&
                KernelMovementControllerType.Hover == (KernelMovementControllerType)4 &&
                KernelAreaEffectMechanicsDefinition.StructSize == 60 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelAreaEffectMechanicsDefinition>("shape") == 36 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelAreaEffectMechanicsDefinition>("probe_depth") == 56 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelMovementDefinition>("hover_height_meters") == 48 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelMovementDefinition>("hover_vertical_speed_meters_per_second") == 52,
                "Kernel ground-follow area effect and hover ABI mismatch.");
            Require(
                KernelActionDefinition.StructSize == 192 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("pull_strength") == 124,
                "Kernel pull strength ABI mismatch.");
            Require(
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("reserve_refill_count") == 128 &&
                KernelEntityTriggerActionType.RefillWeaponReserve == (KernelEntityTriggerActionType)11 &&
                KernelDomainAction.Transfer == (KernelDomainAction)7 &&
                KernelActionTriggerMode.Charge == (KernelActionTriggerMode)2 &&
                KernelLocalActionResultReason.ItemAction == (KernelLocalActionResultReason)16 &&
                KernelInventoryChangeFlag.DropTag == (KernelInventoryChangeFlag)(1U << 3) &&
                KernelInventoryContainerKind.Stock == (KernelInventoryContainerKind)2 &&
                KernelItemTemplateDefinition.StructSize == 1860 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelItemTemplateDefinition>("is_weapon") == 1856 &&
                KernelPropDefinition.StructSize == 52 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelPropDefinition>("importance") == 48 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<RenderEntityState>("held_weapon_id") == 161 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<RenderEntityState>("has_held_weapon") == 162 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<RenderEntityState>("player_number") == 163 &&
                KernelItemInstanceView.StructSize == 224 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelItemInstanceView>("drop_tag") == 220 &&
                KernelInventoryContainerView.StructSize == 48 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelInventoryContainerView>("container_kind") == 41 &&
                KernelGameMessage.StructSize == 532 &&
                info.game_message_size == KernelGameMessage.StructSize &&
                (info.capability_flags & KernelConstants.CapabilityGameMessages) != 0UL &&
                (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilityLoadoutMessages) != 0UL,
                "Kernel item and weapon system (ABI 101) mismatch.");
            Require(
                GameServerTerrainInfo.StructSize == 48 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainInfo>("heights_hash") == 32 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainInfo>("placement_count") == 44 &&
                GameServerTerrainPlacement.StructSize == 32 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainPlacement>("base_y") == 24 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainPlacement>("turns") == 28 &&
                KernelConstants.StaticCollisionSceneMaxBytes == 256U * 1024U * 1024U &&
                (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilityTerrainQuery) != 0UL,
                "Game server terrain queries mismatch.");
            Require(
                GameServerStaticSceneMeshInfo.StructSize == 36 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerStaticSceneMeshInfo>("max_z") == 32 &&
                (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilityStaticSceneMeshQuery) != 0UL,
                "Game server static scene mesh queries mismatch.");
            Require(
                GameServerSceneTemplateInfo.StructSize == 364 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerSceneTemplateInfo>("description") == 105 &&
                (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilitySceneSlots) != 0UL,
                "Game server scene table mismatch.");
            Require(
                GameServerTerrainFeatureInfo.StructSize == 8 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainFeatureInfo>("has_features") == 6 &&
                GameServerConstants.TerrainFeatureRock == 2 && GameServerConstants.TerrainSampleOutcrop == 0x80 &&
                (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilityTerrainFeatures) != 0UL,
                "Game server terrain features mismatch.");
            Require(
                GameServerTerrainCanopyInfo.StructSize == 36 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainCanopyInfo>("layer1_only") == 5 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainCanopyInfo>("trunk_count") == 16 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainCanopyInfo>("deck_thickness") == 32 &&
                GameServerTerrainCanopyTrunk.StructSize == 40 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainCanopyTrunk>("flare_top_y") == 32 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainCanopyTrunk>("kind") == 36 &&
                GameServerConstants.TerrainBiomeForest == 3 && GameServerConstants.CanopyTrunkDensity == 4 &&
                (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilityTerrainCanopy) != 0UL,
                "Game server terrain canopy mismatch.");
            Require(
                GameServerTerrainBiomeInfo.StructSize == 44 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainBiomeInfo>("feature_count") == 6 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainBiomeInfo>("name") == 8 &&
                GameServerTerrainBiomeFeature.StructSize == 44 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainBiomeFeature>("in_program") == 5 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<GameServerTerrainBiomeFeature>("name") == 8 &&
                (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilityTerrainFeatureNames) != 0UL,
                "Game server terrain feature names mismatch.");
            Require(
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("status_direction_authored") == 132 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("suspend_rise_speed") == 136 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("suspend_drift_speed") == 140 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("status_strength") == 144 &&
                KernelEntityTriggerActionType.ApplyBlockActions == (KernelEntityTriggerActionType)12 &&
                KernelEntityTriggerActionType.ApplySuspendMovement == (KernelEntityTriggerActionType)13 &&
                KernelEntityTriggerActionType.ApplyUntargetable == (KernelEntityTriggerActionType)14 &&
                KernelLocalActionResultReason.StatusBlocked == (KernelLocalActionResultReason)17 &&
                KernelConstants.VisualFlagSuspended == 0x00000400U,
                "Kernel status-bound crowd control (ABI 102) mismatch.");
            Require(
                KernelColliderPurpose.Bounds == (KernelColliderPurpose)(1U << 6) &&
                KernelConstants.VisualFlagKnockedBack == 0x00000800U &&
                KernelConstants.VisualFlagLeaping == 0x00001000U &&
                KernelConstants.VisualFlagCharging == 0x00002000U &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileMechanicsDefinition>("stagger_authored") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileMechanicsDefinition>("launch") +
                    (int)KernelProjectileLaunchDefinition.StructSize &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileMechanicsDefinition>("stagger") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileMechanicsDefinition>("stagger_authored") + 4 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelProjectileTemplateDefinition>("reserved_weapon_id") == 8,
                "Kernel projectile stagger and bounds ABI mismatch.");
            Require(
                KernelPortalDefinition.StructSize == 40 &&
                KernelLockSelection.StructSize == 276 &&
                KernelLockStrikeEvent.StructSize == 296 &&
                KernelLockMissileView.StructSize == 40 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelLockMissileView>("flags") == 14 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelLockMissileView>("origin") == 24 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelLockMissileView>("projectile_template_id") == 36 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelLockStrikeEvent>("flags") == 14 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("lock_collider_template_id") == 148 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("lock_mode") == 152 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("lock_repeat_count") == 154 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("lock_repeat_interval_ticks") == 156 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("lock_origin_lift") == 160 &&
                KernelEntityTriggerActionType.LockStrike == (KernelEntityTriggerActionType)16 &&
                KernelLockStrikeMode.Missile == (KernelLockStrikeMode)1 &&
                KernelConstants.LockStrikeFlagGraph == 1 &&
                KernelConstants.LockMissileFlagFromOrigin == 1 &&
                KernelEventType.ActorTeleported == (KernelEventType)18 &&
                KernelConstants.ActorTeleportCodePlaced == 0xFFFFFFFFU &&
                KernelEntityTriggerActionType.Portal == (KernelEntityTriggerActionType)15 &&
                KernelWeaponFireMode.LockInstant == (KernelWeaponFireMode)5 &&
                KernelWeaponFireMode.LockMissile == (KernelWeaponFireMode)6 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("enter_trigger") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("trigger_collider_template_id") + 4 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("portal") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("overlap_trigger_instigators") + 4,
                "Kernel portal and lock-on weapon ABI mismatch.");
            Require(
                KernelEntityTriggerActionType.ApplyHoverMovement == (KernelEntityTriggerActionType)17 &&
                KernelConstants.VisualFlagHovering == 0x00004000U &&
                KernelConstants.MaxHoverHeight == 20.0f &&
                KernelConstants.FallDeathHeightMeters == -10.0f &&
                KernelDamageRecord.StructSize == 32 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelDamageRecord>("weapon_id") == 30 &&
                KernelAgentCommand.StructSize == 48 &&
                KernelAgentCommandOutcome.StructSize == 24 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelAgentCommand>("request_id") == 16 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelAgentCommand>("position") == 32 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelAgentCommandOutcome>("request_id") == 8 &&
                KernelAgentCommandBehavior.LockTarget == (KernelAgentCommandBehavior)3 &&
                KernelAgentCommandStatus.Rejected == (KernelAgentCommandStatus)1 &&
                KernelAgentCommandRejection.RateLimited == (KernelAgentCommandRejection)7 &&
                KernelConstants.AgentCommandFlagPosition == 1 &&
                (info.capability_flags & KernelConstants.CapabilityAgentCommands) != 0UL &&
                (info.capability_flags & KernelConstants.CapabilityServerDamageRecords) != 0UL &&
                (info.capability_flags & KernelConstants.CapabilityServerFallDeathHeight) != 0UL &&
                KernelActionDefinition.StructSize == 192 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("hover_height_meters") == 164 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("hover_vertical_speed") == 168,
                "Kernel player hover ABI mismatch.");
            Require(
                KernelWeaponFireMode.TargetedStrikeSurface == (KernelWeaponFireMode)7 &&
                KernelWeaponFireMode.TargetedStrikeActor == (KernelWeaponFireMode)8 &&
                KernelEntityTriggerActionType.ApplyBlockMovement == (KernelEntityTriggerActionType)18 &&
                KernelConstants.VisualFlagDowned == 0x00008000U &&
                KernelActionDefinition.StructSize == 192 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("possibility_percent") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("modifier_operation") + 1 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("impulse_flags") ==
                    (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("possibility_percent") + 1,
                "Kernel ABI 110 (possibility, surface and actor strikes, movement block) mismatch.");
            Require(
                KernelConstants.VisualFlagSprinting == 0x00010000U &&
                KernelConstants.VisualFlagSlipping == 0x00020000U &&
                KernelConstants.MaxSlipDistance == 20.0f &&
                KernelConstants.MaxSlipTicks == 300U &&
                KernelConstants.MaxStamina == 65535U &&
                KernelEntityTriggerActionType.ApplySlip == (KernelEntityTriggerActionType)19 && KernelEntityTriggerActionType.Teleport == (KernelEntityTriggerActionType)20 && KernelConstants.MaxTeleportDistance == 32.0f &&
                KernelDespawnReason.AimedPickup == (KernelDespawnReason)6 && KernelConstants.GameplayRequestFlagAimedPickup == 0x01 &&
                System.Runtime.InteropServices.Marshal.SizeOf<KernelEntityLifecycleEvent>() == 28 &&
                KernelCombatStateDefinition.StructSize == 116 &&
                KernelEntityTemplateDefinition.StructSize == 12880 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("slip_run_distance_meters") == 172 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("slip_slide_distance_meters") == 176 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("slip_grace_ticks") == 180 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("slip_recover_ticks") == 182 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("slip_fall_ticks") == 184 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("slip_slide_ticks") == 186 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelActionDefinition>("slip_immune_ticks") == 188 &&
                KernelConstants.VisualFlagSlipFalling == 0x00040000U &&
                KernelConstants.VisualFlagSlipDown == 0x00080000U &&
                KernelConstants.MaxSlipSlideMetersPerTick == 1.0f &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelCombatStateDefinition>("sprint_speed_meters_per_second") == 108 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelCombatStateDefinition>("stamina_sprint_ticks") == 112 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelCombatStateDefinition>("stamina_recover_ticks") == 114,
                "Kernel ABI 112 sprint, stamina and slip layout mismatch.");
            Require(
                KernelColliderShapeType.Capsule == (KernelColliderShapeType)5 &&
                KernelColliderShapeType.Cylinder == (KernelColliderShapeType)6,
                "Kernel capsule and cylinder collider enum mismatch.");
            Require(
                KernelServerPortalCreateInfo.StructSize == 64 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerPortalCreateInfo>("position") == 12 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerPortalCreateInfo>("rotation") == 24 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerPortalCreateInfo>("destination") == 40 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerPortalCreateInfo>("forward") == 52 &&
                (info.capability_flags & KernelConstants.CapabilityServerPortals) != 0UL &&
                (info.capability_flags & KernelConstants.CapabilityServerPortalExitRotation) != 0UL &&
                GameServerConstants.AbiVersion == 9 &&
                GameServerConstants.SceneGateNone == 0 &&
                GameServerConstants.SceneGatePending == 1 &&
                GameServerConstants.SceneGateOpen == 2,
                "Kernel server portal or scene gate ABI mismatch.");
            RequireSceneStateGates();
            RequireMissionState();
            RequireLANDiscovery();
            byte[] catalogBundleBytes = LoadGameplayCatalogBundleBytes();

            using (var kernel = new Kernel(KernelConfig.CreateDefault(KernelMode.ListenServer)))
            {
                Require(
                    !kernel.ServerCreatePortal(new KernelServerPortalCreateInfo(), out _, out _) &&
                    !kernel.ServerCreatePortalWithExitRotation(new KernelServerPortalCreateInfo(), new KernelQuat(), out _, out _) &&
                    !kernel.ServerSetEntityPortalBlocked(0U, true),
                    "Kernel server portal validation failed.");
                var barrier = new KernelPlayerBarrierBox
                {
                    half_extents = new KernelVec3 { x = 1.0f, y = 2.0f, z = 1.0f },
                };
                Require(
                    kernel.SetStaticScenePlayerBarriers(0, new[] { barrier }),
                    "Setting slot-zero player barriers failed.");
                barrier.half_extents.x = 0.0f;
                Require(
                    !kernel.SetStaticScenePlayerBarriers(0, new[] { barrier }),
                    "A degenerate player barrier was accepted.");
                Require(
                    kernel.SetStaticScenePlayerBarriers(0, Array.Empty<KernelPlayerBarrierBox>()),
                    "Clearing slot-zero player barriers failed.");
                Require(
                    kernel.ServerQueryDamageRecords(null) == 0 &&
                    kernel.ServerSetFallDeathHeight(KernelConstants.FallDeathHeightMeters) &&
                    !kernel.ServerSetFallDeathHeight(float.NaN) &&
                    !kernel.ServerSetFallDeathHeight(float.PositiveInfinity),
                    "Kernel server fall death height validation failed.");
                Require(
                    kernel.SetPhysicsConfig(new KernelPhysicsConfig()),
                    "Kernel_SetPhysicsConfig failed.");
                Require(
                    kernel.SetSessionRules(new KernelSessionRulesConfig
                    {
                        actor_blocking_mode = KernelActorBlockingMode.Disabled,
                    }),
                    "Kernel_SetSessionRules failed.");
                using (var gameServer = new GameServer(
                    kernel,
                    catalogBundleBytes,
                    "gameplay_catalog.yaml",
                    out KernelGameplayCatalogLoadResult loadResult))
                {
                    Require(
                        loadResult.status == KernelConstants.GameplayCatalogLoadStatusSuccess,
                        "GameServer bundle load did not report success.");
                    Require(
                        kernel.StartListenServer(7777),
                        "Kernel_StartListenServer failed.");
                    RequireServerStatusEffects(kernel);
                    // 129 grenade launcher fires 7 grenade_shell (area effect).
                    Require(
                        gameServer.QueryWeaponTemplate(
                            129,
                            out GameServerWeaponTemplateInfo templateInfo),
                        "GameServer_QueryWeaponTemplate failed.");
                    Require(templateInfo.valid != 0, "GameServer weapon template was not valid.");
                    Require(
                        templateInfo.mechanics.fire_mode ==
                            (byte)KernelWeaponFireMode.Projectile &&
                        templateInfo.mechanics.projectile_template_id == 7,
                        "GameServer weapon template did not expose area-effect projectile mechanics.");
                }

                Require(
                    kernel.TryGetLocalPlayerInfo(out KernelLocalPlayerInfo localInfo) &&
                    localInfo.player_net_id != 0 &&
                    kernel.LocalPlayerNetId == localInfo.player_net_id &&
                    kernel.IsClientReady,
                    "Kernel_GetLocalPlayerInfo returned no local player.");
                // Whether the local player is armed yet depends on the game server
                // having configured it, so only the marshalled shape is checked.
                if (kernel.TryGetLocalWeaponState(out KernelLocalWeaponState weaponState))
                {
                    Require(
                        weaponState.struct_size == KernelLocalWeaponState.StructSize &&
                        weaponState.active_weapon_slot < KernelConstants.MaxWeaponSlots &&
                        (weaponState.flags & ~(KernelConstants.LocalWeaponStateFlagReloading |
                            KernelConstants.LocalWeaponStateFlagWeaponIdValid)) == 0 &&
                        weaponState.ammo == weaponState.authoritative_ammo,
                        "Kernel_GetLocalWeaponState returned an inconsistent listen-server state.");
                }

                var createInfo = new KernelServerEntityCreateInfo
                {
                    entity_type = KernelEntityType.Actor,
                    actor_type = KernelActorType.Agent,
                    position = new KernelVec3(6.0f, 0.0f, 0.0f),
                    rotation = new KernelQuat(0.0f, 0.0f, 0.0f, 1.0f),
                    animation_state = 4,
                    visual_flags = 0,
                };
                Require(
                    kernel.ServerCreateEntity(createInfo, out uint enemyNetId) &&
                    enemyNetId != 0,
                    "Kernel_ServerCreateEntity failed.");

                RequireAbi26CatalogDiagnostics(kernel);
                Require(
                    kernel.ServerSetEntityActorTemplate(enemyNetId, 404),
                    "Kernel_ServerSetEntityActorTemplate failed.");
                ConfigureCombatAndWeapons(kernel, enemyNetId);
                RequireAbi26VisionDiagnostics(kernel, enemyNetId);
                Require(
                    kernel.ServerGetEntityState(
                        enemyNetId,
                        out KernelServerEntityState enemyState) &&
                    enemyState.valid != 0 &&
                    enemyState.hp == 240 &&
                    enemyState.max_hp == 240 &&
                    enemyState.actor_template_id == 404,
                    "Kernel_ServerSetEntityCombatState did not update enemy health.");
                Require(
                    kernel.ServerSetEntityHealth(enemyNetId, 123),
                    "Kernel_ServerSetEntityHealth failed.");
                Require(
                    kernel.ServerGetEntityState(
                        enemyNetId,
                        out enemyState) &&
                    enemyState.valid != 0 &&
                    enemyState.hp == 123 &&
                    enemyState.max_hp == 240,
                    "Kernel_ServerSetEntityHealth did not update hp only.");
                RequireAbi115(kernel, enemyNetId);
                RequireControlPlaneRpc(kernel, enemyNetId);

                Require(
                    kernel.ServerSetEntityActorTemplate(
                        localInfo.player_net_id,
                        404),
                    "Kernel_ServerSetEntityActorTemplate failed for local player.");

                var states = new RenderEntityState[16];
                uint renderCount = 0;
                for (int physicsTick = 0; physicsTick < 8; ++physicsTick)
                {
                    kernel.Update(1.0f / 30.0f);
                    Array.Clear(states, 0, states.Length);
                    renderCount = kernel.GetRenderStates(states);
                    if (renderCount > 0 &&
                        HasActiveRenderEntity(states, enemyNetId))
                    {
                        break;
                    }
                }
                Require(
                    renderCount > 0,
                    "Kernel_GetRenderStates returned no states after waiting " +
                    "for first-physics finalization.");
                Require(
                    HasActiveRenderEntity(states, enemyNetId),
                    $"Kernel_GetRenderStates missed active enemy. {DescribeRenderStates(states)}");
                Require(
                    HasRenderEntityHpUnknown(states, enemyNetId),
                    $"Kernel_GetRenderStates should keep listen-server client HP unknown. {DescribeRenderStates(states)}");
                Require(
                    kernel.GetRenderStatesAtTime(33333, states) > 0,
                    "Kernel_GetRenderStatesAtTime returned no states.");

                RequireProjectileTemplateFire(kernel, enemyNetId, 4);
                RequireProjectileTemplateFire(kernel, enemyNetId, 5);
                RequireHomingFire(kernel, enemyNetId);

                Require(
                    kernel.ServerDestroyEntity(enemyNetId, KernelDespawnReason.Destroyed),
                    "Kernel_ServerDestroyEntity failed.");
                RequireDestroyedLifecycleEvent(kernel, enemyNetId);
            }

            using (var host = new NetworkHost())
            {
                Require(
                    host.Start(
                        7778,
                        catalogBundleBytes,
                        "gameplay_catalog.yaml",
                        out KernelGameplayCatalogLoadResult loadResult) &&
                    loadResult.status == KernelConstants.GameplayCatalogLoadStatusSuccess,
                    "NetworkHost.Start with bundle failed.");
                Require(
                    host.Kernel.TryGetGameplayCatalogSyncStatus(
                        out KernelGameplayCatalogSyncStatus hostSyncStatus) &&
                    hostSyncStatus.manifest.catalog_version == loadResult.catalog_version &&
                    hostSyncStatus.manifest.catalog_hash == loadResult.catalog_hash &&
                    hostSyncStatus.manifest.bundle_size == catalogBundleBytes.Length &&
                    hostSyncStatus.manifest.entry_path == "gameplay_catalog.yaml" &&
                    hostSyncStatus.manifest.content_namespace == "default",
                    "NetworkHost did not publish the loaded gameplay catalog bundle.");
                var hostEvents = new KernelEvent[16];
                var hostStates = new RenderEntityState[256];
                // The start scene is the camp, which has no enemies; the camp
                // props GameServer places beside the local player show that it ran.
                uint hostStateCount = 0;
                for (int tick = 0; tick < 8 && hostStateCount <= 1; ++tick)
                {
                    host.Update(1.0f / 30.0f, hostEvents);
                    hostStateCount = host.GetRenderStates(hostStates);
                }
                Require(
                    host.IsLocalClientReady &&
                    host.LocalPlayerNetId != 0 &&
                    hostStateCount > 1,
                    $"NetworkHost smoke failed: ready={host.IsLocalClientReady} " +
                    $"localPlayer={host.LocalPlayerNetId} renderStates={hostStateCount}.");
                Require(
                    host.GameServer.QueryWeaponTemplate(
                        129,
                        out GameServerWeaponTemplateInfo grenadeTemplate) &&
                    grenadeTemplate.valid != 0 &&
                    grenadeTemplate.mechanics.fire_mode ==
                        (byte)KernelWeaponFireMode.Projectile &&
                    grenadeTemplate.mechanics.projectile_template_id == 7,
                    "NetworkHost GameServer grenade template query failed.");
            }

            RequireExternalGameplayCatalogSyncIfConfigured();

            Debug.Log("Network kernel ABI 74 smoke passed.");
        }

        // The binding and pose cases build their own one- and two-bone
        // hierarchies. A binding only validates against a loaded manifest, so
        // they load a bundle describing exactly those rigs instead of the
        // catalog's real ones.
        private const uint SyntheticPoseAssetId = 7;
        private const ulong SyntheticPoseContentHash = 0x1234UL;
        private const string SyntheticPoseBoneName = "PoseBone";
        private const uint SyntheticBindingAssetId = 8;
        private const ulong SyntheticBindingContentHash = 0x5678UL;

        private static void LoadSyntheticSkeletonManifests()
        {
            byte[] bundle;
            using (var stream = new MemoryStream())
            {
                using (var archive = new ZipArchive(stream, ZipArchiveMode.Create, true))
                {
                    WriteSyntheticManifest(
                        archive,
                        SyntheticPoseAssetId,
                        SyntheticPoseContentHash,
                        SyntheticPoseBoneName);
                    WriteSyntheticManifest(
                        archive,
                        SyntheticBindingAssetId,
                        SyntheticBindingContentHash,
                        "FirstBone",
                        "SecondBone");
                }
                bundle = stream.ToArray();
            }
            Require(
                KernelSkeletonManifestCatalog.TryLoadFromBundle(bundle, out string error),
                $"Synthetic skeleton manifests failed to load: {error}");
        }

        // Bones form a chain: each one's parent is the bone before it.
        private static void WriteSyntheticManifest(
            ZipArchive archive,
            uint assetId,
            ulong contentHash,
            params string[] boneNames)
        {
            var json = new StringBuilder();
            json.Append($"{{\"manifest_version\": 1, \"asset_id\": {assetId}, ");
            json.Append($"\"name\": \"synthetic_{assetId}\", ");
            json.Append($"\"content_hash\": \"0x{contentHash:x16}\", ");
            json.Append($"\"bone_count\": {boneNames.Length}, \"bones\": [");
            for (int index = 0; index < boneNames.Length; ++index)
            {
                json.Append(index == 0 ? "" : ", ");
                json.Append(
                    $"{{\"index\": {index}, \"name\": \"{boneNames[index]}\", " +
                    $"\"parent_index\": {index - 1}}}");
            }
            json.Append("]}");
            ZipArchiveEntry entry = archive.CreateEntry(
                $"skeleton_assets/generated/synthetic_{assetId}.skeleton_manifest.json");
            using (var writer = new StreamWriter(entry.Open(), new UTF8Encoding(false)))
            {
                writer.Write(json.ToString());
            }
        }

        private static void RequireSkeletonBindingValidation()
        {
            LoadSyntheticSkeletonManifests();
            var root = new GameObject("KernelSkeletonBindingSmoke");
            try
            {
                Transform first = new GameObject("FirstBone").transform;
                Transform second = new GameObject("SecondBone").transform;
                first.SetParent(root.transform, false);
                second.SetParent(first, false);
                KernelSkeletonBinding binding =
                    root.AddComponent<KernelSkeletonBinding>();
                binding.SkeletonAssetId = SyntheticBindingAssetId;
                binding.SkeletonContentHash = SyntheticBindingContentHash;
                binding.Bones = new[] { first, second };
                var state = new KernelSkeletonRenderState
                {
                    skeleton_asset_id = SyntheticBindingAssetId,
                    skeleton_content_hash = SyntheticBindingContentHash,
                    bone_count = 2,
                };
                Require(
                    binding.TryValidate(state, out string error),
                    $"Valid KernelSkeletonBinding was rejected: {error}");

                binding.Bones = new[] { first, first };
                Require(
                    !binding.TryValidate(state, out error) &&
                    error.Contains("duplicates"),
                    "Duplicate KernelSkeletonBinding bones were not rejected.");

                RequireDefaultSkeletonAutoBinding();
            }
            finally
            {
                UnityEngine.Object.DestroyImmediate(root);
            }
        }

        private static void RequireDefaultSkeletonAutoBinding()
        {
            // Builds the hierarchy the manifest describes, then checks the
            // binding maps it back. The rig is whatever the bundle ships, not a
            // layout compiled into the package, so this keeps working when the
            // catalog's skeletons change.
            Require(
                KernelSkeletonManifestCatalog.TryLoadFromBundle(
                    LoadGameplayCatalogBundleBytes(),
                    out string manifestError),
                $"Skeleton manifests failed to load from the bundle: {manifestError}");
            foreach (KeyValuePair<uint, KernelSkeletonManifest> pair in
                     KernelSkeletonManifestCatalog.Manifests)
            {
                KernelSkeletonManifest manifest = pair.Value;
                var root = new GameObject($"AutoBindingSmoke_{manifest.Name}");
                try
                {
                    var expectedBones = new Transform[manifest.BoneCount];
                    for (int index = 0; index < expectedBones.Length; ++index)
                    {
                        var bone = new GameObject(manifest.Bones[index].Name);
                        int parentIndex = manifest.Bones[index].ParentIndex;
                        bone.transform.SetParent(
                            parentIndex < 0 ? root.transform : expectedBones[parentIndex],
                            false);
                        expectedBones[index] = bone.transform;
                    }

                    KernelSkeletonBinding binding =
                        root.AddComponent<KernelSkeletonBinding>();
                    binding.SkeletonAssetId = manifest.AssetId;
                    Require(
                        binding.TryAutoMap(out string error),
                        $"{manifest.Name} automatic bone mapping failed: {error}");
                    Require(
                        binding.Bones.Length == expectedBones.Length,
                        $"{manifest.Name} automatic bone mapping returned the wrong count.");
                    Require(
                        binding.SkeletonContentHash == manifest.ContentHash,
                        $"{manifest.Name} automatic mapping did not adopt the manifest hash.");
                    for (int index = 0; index < expectedBones.Length; ++index)
                    {
                        Require(
                            binding.Bones[index] == expectedBones[index],
                            $"{manifest.Name} automatic bone mapping mismatched index {index}.");
                    }
                    Require(
                        binding.TryValidate(out string validationError),
                        $"{manifest.Name} binding failed validation: {validationError}");

                    RequireSerializedBonesResolveHash(root, manifest, expectedBones);
                }
                finally
                {
                    UnityEngine.Object.DestroyImmediate(root);
                }
            }
        }

        // A prefab binding as the client ships it: bones already serialized, so
        // it never auto-maps, and the hash left at 0 so it follows whichever
        // skeleton the server's bundle carries. Validation has to adopt the
        // manifest hash itself, or every pose is compared against 0 and
        // rejected. A non-zero hash that disagrees is still refused.
        private static void RequireSerializedBonesResolveHash(
            GameObject root,
            KernelSkeletonManifest manifest,
            Transform[] expectedBones)
        {
            UnityEngine.Object.DestroyImmediate(root.GetComponent<KernelSkeletonBinding>());
            KernelSkeletonBinding binding = root.AddComponent<KernelSkeletonBinding>();
            binding.SkeletonAssetId = manifest.AssetId;
            binding.SkeletonContentHash = 0ul;
            binding.Bones = (Transform[])expectedBones.Clone();
            Require(
                binding.TryValidate(out string error),
                $"{manifest.Name} serialized binding with hash 0 failed validation: {error}");
            Require(
                binding.SkeletonContentHash == manifest.ContentHash,
                $"{manifest.Name} serialized binding did not adopt the manifest hash.");
            var state = new KernelSkeletonRenderState
            {
                skeleton_asset_id = manifest.AssetId,
                skeleton_content_hash = manifest.ContentHash,
                bone_count = (uint)expectedBones.Length,
            };
            Require(
                binding.TryValidate(state, out error),
                $"{manifest.Name} pose was rejected after resolving hash 0: {error}");

            binding.SkeletonContentHash = manifest.ContentHash ^ 1ul;
            Require(
                !binding.TryValidate(out error),
                $"{manifest.Name} binding accepted a pinned hash the manifest does not carry.");
        }

        private static void RequireSkeletonAbsolutePoseApplication()
        {
            LoadSyntheticSkeletonManifests();
            try
            {
                RequireSkeletonAbsolutePose();
                RequireSkeletonZeroReferenceScale();
                RequireSkeletonReferenceReset();
            }
            finally
            {
                // Later cases see the catalog's real rigs, as they did before.
                KernelSkeletonManifestCatalog.TryLoadFromBundle(
                    LoadGameplayCatalogBundleBytes(),
                    out string _);
            }
        }

        private static void RequireSkeletonAbsolutePose()
        {
            var root = new GameObject("KernelSkeletonAbsolutePoseSmoke");
            try
            {
                Transform bone = new GameObject(SyntheticPoseBoneName).transform;
                bone.SetParent(root.transform, false);
                Vector3 bindPosition = new Vector3(10.0f, 20.0f, 30.0f);
                Quaternion bindRotation = Quaternion.Euler(25.0f, 0.0f, 10.0f);
                Vector3 bindScale = new Vector3(1.5f, 2.0f, 2.5f);
                bone.localPosition = bindPosition;
                bone.localRotation = bindRotation;
                bone.localScale = bindScale;

                KernelSkeletonPoseApplicator applicator =
                    CreateSkeletonPoseApplicator(root, bone, false);
                KernelSkeletonRenderState state = SkeletonState(
                    KernelConstants.SkeletonPoseFlagProcedural);
                SkeletonRenderStateBuffer firstPose = SkeletonBuffer(
                    state,
                    BoneTransform(
                        new Vector3(3.0f, 4.0f, 5.0f),
                        Quaternion.identity,
                        new Vector3(2.0f, 2.0f, 4.0f)));
                Require(
                    applicator.TryApply(state, firstPose, out string error),
                    $"First absolute skeleton pose was rejected: {error}");
                RequireVectorApproximately(
                    bone.localPosition,
                    new Vector3(3.0f, 4.0f, 5.0f),
                    "Native absolute position was not applied in the root world frame.");
                Require(
                    Quaternion.Angle(bone.localRotation, bindRotation) > 0.1f,
                    "First procedural rotation was incorrectly cancelled to the bind rotation.");
                RequireVectorApproximately(
                    bone.localScale,
                    new Vector3(2.0f, 2.0f, 4.0f),
                    "First procedural scale was incorrectly cancelled to the bind scale.");

                Quaternion nativeYaw = Quaternion.AngleAxis(30.0f, Vector3.up);
                SkeletonRenderStateBuffer secondPose = SkeletonBuffer(
                    state,
                    BoneTransform(
                        new Vector3(4.0f, 6.0f, 8.0f),
                        nativeYaw,
                        new Vector3(4.0f, 1.0f, 4.0f)));
                Require(
                    applicator.TryApply(state, secondPose, out error),
                    $"Second absolute skeleton pose was rejected: {error}");
                RequireVectorApproximately(
                    bone.localPosition,
                    new Vector3(4.0f, 6.0f, 8.0f),
                    "Native position was unexpectedly reflected across X.");
                RequireQuaternionApproximately(
                    bone.localRotation,
                    nativeYaw,
                    "Native rotation was unexpectedly reflected across X.");
                Require(
                    Quaternion.Angle(
                        bone.localRotation,
                        bindRotation) > 0.1f,
                    "Skeleton rotation smoke did not distinguish pose from bind.");
                RequireVectorApproximately(
                    bone.localScale,
                    new Vector3(4.0f, 1.0f, 4.0f),
                    "Native absolute scale was not applied from the stable bind reference.");
            }
            finally
            {
                UnityEngine.Object.DestroyImmediate(root);
            }
        }

        private static void RequireSkeletonZeroReferenceScale()
        {
            var root = new GameObject("KernelSkeletonZeroScaleSmoke");
            try
            {
                Transform bone = new GameObject(SyntheticPoseBoneName).transform;
                bone.SetParent(root.transform, false);
                bone.localScale = new Vector3(0.0f, 1.0e-10f, 2.0f);
                KernelSkeletonPoseApplicator applicator =
                    CreateSkeletonPoseApplicator(root, bone);
                KernelSkeletonRenderState state = SkeletonState(
                    KernelConstants.SkeletonPoseFlagProcedural);
                KernelBoneLocalTransform nativeBind = BoneTransform(
                    Vector3.zero,
                    Quaternion.identity,
                    new Vector3(5.0f, 6.0f, 4.0f));
                Require(
                    applicator.TrySetNativeBindPose(
                        new[] { nativeBind },
                        out string error),
                    $"Native zero-scale bind pose was rejected: {error}");
                Require(
                    applicator.TryApply(
                        state,
                        SkeletonBuffer(
                            state,
                            BoneTransform(
                                Vector3.zero,
                                Quaternion.identity,
                                new Vector3(5.0f, 6.0f, 4.0f))),
                        out error),
                    $"Zero-scale skeleton reference was rejected: {error}");
                Require(
                    applicator.TryApply(
                        state,
                        SkeletonBuffer(
                            state,
                            BoneTransform(
                                Vector3.zero,
                                Quaternion.identity,
                                new Vector3(10.0f, 12.0f, 8.0f))),
                        out error),
                    $"Skeleton pose after zero-scale reference was rejected: {error}");
                RequireVectorApproximately(
                    bone.localScale,
                    new Vector3(0.0f, 2.0e-10f, 4.0f),
                    "Zero or near-zero reference scale produced an unsafe ratio.");
            }
            finally
            {
                UnityEngine.Object.DestroyImmediate(root);
            }
        }

        private static void RequireSkeletonReferenceReset()
        {
            Vector3 bindPosition = new Vector3(7.0f, 8.0f, 9.0f);
            Vector3[] nativeReferences =
            {
                new Vector3(1.0f, 2.0f, 3.0f),
                new Vector3(20.0f, 30.0f, 40.0f),
            };
            for (int index = 0; index < nativeReferences.Length; ++index)
            {
                var root = new GameObject($"KernelSkeletonRespawnSmoke{index}");
                try
                {
                    Transform bone = new GameObject(SyntheticPoseBoneName).transform;
                    bone.SetParent(root.transform, false);
                    bone.localPosition = bindPosition;
                    KernelSkeletonPoseApplicator applicator =
                        CreateSkeletonPoseApplicator(root, bone);
                    KernelSkeletonRenderState state = SkeletonState(
                        KernelConstants.SkeletonPoseFlagProcedural);
                    KernelBoneLocalTransform nativeBind = BoneTransform(
                        nativeReferences[index],
                        Quaternion.identity,
                        Vector3.one);
                    Require(
                        applicator.TrySetNativeBindPose(
                            new[] { nativeBind },
                            out string error),
                        $"Respawn native bind pose {index} was rejected: {error}");
                    Vector3 nativePosePosition =
                        nativeReferences[index] + new Vector3(1.0f, 2.0f, 3.0f);
                    Require(
                        applicator.TryApply(
                            state,
                            SkeletonBuffer(
                                state,
                                BoneTransform(
                                    nativePosePosition,
                                    Quaternion.identity,
                                    Vector3.one)),
                            out error),
                        $"Respawn reference pose {index} was rejected: {error}");
                    RequireVectorApproximately(
                        bone.localPosition,
                        bindPosition + new Vector3(1.0f, 2.0f, 3.0f),
                        "A new skeleton instance did not use its native bind delta.");
                }
                finally
                {
                    UnityEngine.Object.DestroyImmediate(root);
                }
            }
        }

        private static KernelSkeletonPoseApplicator CreateSkeletonPoseApplicator(
            GameObject root,
            Transform bone,
            bool preservePrefabBindPose = true)
        {
            KernelSkeletonBinding binding = root.AddComponent<KernelSkeletonBinding>();
            binding.SkeletonAssetId = SyntheticPoseAssetId;
            binding.SkeletonContentHash = SyntheticPoseContentHash;
            binding.AutoMapKnownSkeleton = false;
            binding.PreservePrefabBindPose = preservePrefabBindPose;
            binding.Bones = new[] { bone };
            return root.AddComponent<KernelSkeletonPoseApplicator>();
        }

        private static KernelSkeletonRenderState SkeletonState(uint poseFlags)
        {
            return new KernelSkeletonRenderState
            {
                entity_net_id = 1,
                skeleton_asset_id = SyntheticPoseAssetId,
                skeleton_content_hash = SyntheticPoseContentHash,
                first_bone_transform = 0,
                bone_count = 1,
                pose_tick = 2,
                pose_flags = poseFlags,
                pose_time_us = 66666,
            };
        }

        private static SkeletonRenderStateBuffer SkeletonBuffer(
            KernelSkeletonRenderState state,
            KernelBoneLocalTransform transform)
        {
            var buffer = new SkeletonRenderStateBuffer(1, 1);
            buffer.States[0] = state;
            buffer.BoneTransforms[0] = transform;
            MethodInfo commit = typeof(SkeletonRenderStateBuffer).GetMethod(
                "Commit",
                BindingFlags.Instance | BindingFlags.NonPublic);
            Require(commit != null, "Skeleton smoke could not access buffer commit.");
            commit.Invoke(
                buffer,
                new object[]
                {
                    new KernelSkeletonRenderStateResult
                    {
                        struct_size = KernelSkeletonRenderStateResult.StructSize,
                        status = KernelConstants.SkeletonRenderStatusSuccess,
                        required_state_count = 1,
                        required_bone_transform_count = 1,
                        written_state_count = 1,
                        written_bone_transform_count = 1,
                        source_tick = state.pose_tick,
                    },
                });
            return buffer;
        }

        private static KernelBoneLocalTransform BoneTransform(
            Vector3 position,
            Quaternion rotation,
            Vector3 scale)
        {
            return new KernelBoneLocalTransform
            {
                local_position = new KernelVec3(position.x, position.y, position.z),
                local_rotation = new KernelQuat(
                    rotation.x,
                    rotation.y,
                    rotation.z,
                    rotation.w),
                local_scale = new KernelVec3(scale.x, scale.y, scale.z),
            };
        }

        private static void RequireVectorApproximately(
            Vector3 actual,
            Vector3 expected,
            string message)
        {
            Require(
                (actual - expected).sqrMagnitude <= 1.0e-8f,
                $"{message} expected={expected} actual={actual}");
        }

        private static void RequireQuaternionApproximately(
            Quaternion actual,
            Quaternion expected,
            string message)
        {
            Require(
                Quaternion.Angle(actual, expected) <= 0.001f,
                $"{message} expected={expected} actual={actual}");
        }

        private static void RequireControlPlaneRpc(Kernel kernel, uint enemyNetId)
        {
            string requestJson =
                "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"world.set_entity_health\",\"params\":{\"net_id\":" +
                enemyNetId +
                ",\"hp\":77}}";
            Require(
                kernel.InvokeRpcCommand(requestJson, out ulong requestId) && requestId != 0,
                "Kernel_InvokeRpcCommand failed.");

            kernel.Update(1.0f / 30.0f);
            Require(
                kernel.TryPollRpcResponse(requestId, out string responseJson) &&
                !string.IsNullOrEmpty(responseJson) &&
                responseJson.Contains("\"result\""),
                "Kernel_PollRpcResponse did not return a successful response.");

            Require(
                kernel.ServerGetEntityState(enemyNetId, out KernelServerEntityState state) &&
                state.valid != 0 &&
                state.hp == 77,
                "Control-plane RPC did not update entity health.");
        }

        private static void RequireMissionState()
        {
            // One altar and one of its guards: 16 + 33 + 5 bytes.
            byte[] body = new byte[KernelConstants.MaxGameMessageBytes];
            body[0] = GameServerConstants.MissionStateVersion;
            body[1] = GameServerConstants.MissionPhaseAltars;
            BitConverter.GetBytes(1234U).CopyTo(body, 2);
            BitConverter.GetBytes(-1).CopyTo(body, 10);
            body[14] = 1;
            body[15] = 1;
            body[16] = GameServerConstants.MissionObjectiveAltar;
            body[17] = GameServerConstants.MissionObjectiveGuards;
            body[18] = GameServerConstants.AltarFunctionStaff;
            body[19] = GameServerConstants.AltarUnlockGuards;
            body[20] = GameServerConstants.MissionObjectiveFlagMarked;
            BitConverter.GetBytes(77U).CopyTo(body, 21);
            BitConverter.GetBytes(2.5f).CopyTo(body, 33);
            BitConverter.GetBytes((ushort)500).CopyTo(body, 37);
            BitConverter.GetBytes((ushort)1000).CopyTo(body, 39);
            BitConverter.GetBytes((ushort)2).CopyTo(body, 41);
            BitConverter.GetBytes((ushort)3).CopyTo(body, 43);
            BitConverter.GetBytes(GameServerConstants.GuardKindMage).CopyTo(body, 45);
            BitConverter.GetBytes(99U).CopyTo(body, 50);
            KernelGameMessage message = new KernelGameMessage
            {
                message_type = GameServerConstants.MessageMissionState,
                payload = body,
                payload_size = 54
            };
            Require(
                GameServerMissionState.TryRead(in message, out GameServerMissionState mission, out string error) &&
                error == null && mission.ElapsedMs == 1234 && mission.RemainingRevives == -1 &&
                mission.Objectives.Length == 1 && mission.Objectives[0].NetId == 77 &&
                mission.Objectives[0].Position.z == 2.5f && mission.Objectives[0].Progress01 == 0.5f &&
                mission.Objectives[0].Left == 2 && mission.Objectives[0].Total == 3 &&
                mission.Objectives[0].GuardKind == GameServerConstants.GuardKindMage &&
                mission.Objectives[0].IsMarked && !mission.Objectives[0].IsBoss &&
                mission.Guards.Length == 1 && mission.Guards[0].NetId == 99 && mission.Guards[0].ObjectiveIndex == 0,
                "MISSION_STATE was read wrong.");
            message.payload_size = 53;
            Require(
                !GameServerMissionState.TryRead(in message, out mission, out error) && error != null,
                "A malformed MISSION_STATE was not refused with an error.");
            message.payload_size = 54;
            body[0] = GameServerConstants.MissionPhaseBoss;
            Require(
                !GameServerMissionState.TryRead(in message, out mission, out error) && error != null,
                "A MISSION_STATE of another version was not refused with an error.");
            message.message_type = GameServerConstants.MessageSceneState;
            Require(
                !GameServerMissionState.TryRead(in message, out mission, out error) && error == null,
                "Another message was taken for a MISSION_STATE.");
        }

        // SCENE_STATE as GameServer ABI 7 sends it: the fixed part, the level gate,

        // the return gate, then the slots. Bodies in the ABI 6 and 5 layouts are refused.

        private static void RequireSceneStateGates()

        {

            var payload = new byte[KernelConstants.MaxGameMessageBytes];

            int at = 0;

            void U8(byte v) { payload[at++] = v; }

            void U16(ushort v) { System.BitConverter.GetBytes(v).CopyTo(payload, at); at += 2; }

            void U32(uint v) { System.BitConverter.GetBytes(v).CopyTo(payload, at); at += 4; }

            void F3(float x, float y, float z)

            {

                foreach (float v in new[] { x, y, z }) { System.BitConverter.GetBytes(v).CopyTo(payload, at); at += 4; }

            }

            void Q(float x, float y, float z, float w)

            {

                foreach (float v in new[] { x, y, z, w }) { System.BitConverter.GetBytes(v).CopyTo(payload, at); at += 4; }

            }

            U8(GameServerConstants.SceneFlowGateOpen);

            U8(1);

            U32(3U);

            U8(GameServerConstants.SceneOutcomeNone);

            U32(9U);

            U16(4);

            U16(20);

            U8(GameServerConstants.SceneGateOpen);

            U32(41U);

            F3(7.05f, 0.5f, -3.0f);

            F3(1.0f, 0.0f, 0.0f);

            F3(4100.0f, 20.0f, 0.0f);

            F3(-1.0f, 0.0f, 0.0f);

            // A hatch lying face up: its forward alone says upright.

            Q(-0.5f, -0.5f, 0.5f, 0.5f);

            U8(GameServerConstants.SceneGatePending);

            U32(0U);

            F3(4103.0f, 19.5f, 0.0f);

            F3(1.0f, 0.0f, 0.0f);

            F3(4.05f, 0.5f, -3.0f);

            F3(-1.0f, 0.0f, 0.0f);

            Q(0.0f, -0.70710677f, 0.0f, 0.70710677f);

            U8(1);

            U8(1);

            U32(3U);

            U16(5);

            U8(GameServerConstants.SceneSourceBundle);

            U32(0U);

            U32(0U);

            U8(3);

            U8((byte)'l');

            U8((byte)'v');

            U8((byte)'l');

            var message = new KernelGameMessage

            {

                struct_size = KernelGameMessage.StructSize,

                message_type = GameServerConstants.MessageSceneState,

                payload_size = (uint)at,

                payload = payload,

            };

            Require(

                at == 174 &&

                GameServerSceneState.TryDecode(in message, out GameServerSceneState state) &&

                state.Flow == GameServerConstants.SceneFlowGateOpen &&

                state.LevelSlot == 1U && state.LevelGeneration == 3U &&

                state.OwnerNetId == 9U && state.EnemiesDefeated == 4 && state.EnemiesTarget == 20 &&

                state.LevelGate.IsOpen && state.LevelGate.EntranceNetId == 41U &&

                state.LevelGate.Entrance.x == 7.05f && state.LevelGate.Entrance.z == -3.0f &&

                state.LevelGate.EntranceForward.x == 1.0f &&

                state.LevelGate.Exit.x == 4100.0f && state.LevelGate.ExitForward.x == -1.0f &&

                state.LevelGate.ExitRotation.x == -0.5f && state.LevelGate.ExitRotation.w == 0.5f &&

                state.ReturnGate.ExitRotation.y == -0.70710677f &&

                state.ReturnGate.IsPending && state.ReturnGate.EntranceNetId == 0U &&

                state.ReturnGate.Entrance.x == 4103.0f && state.ReturnGate.Exit.x == 4.05f &&

                state.TryGetOpenGate(out GameServerSceneGate open) && open.EntranceNetId == 41U &&

                state.Slots.Count == 1 && state.Slots[0].TemplateId == 5 && state.Slots[0].Name == "lvl",

                "SCENE_STATE gate records did not decode.");

            // The ABI 6 body (gates without the exit rotation) no longer decodes.

            message.payload_size = 142U;

            Require(

                !GameServerSceneState.TryDecode(in message, out _),

                "SCENE_STATE accepted the ABI 6 layout.");

            // The ABI 5 body (33 bytes, no slots) is too short now.

            message.payload_size = 33U;

            Require(

                !GameServerSceneState.TryDecode(in message, out _),

                "SCENE_STATE accepted the ABI 5 layout.");

        }


        private static void RequireLANDiscovery()
        {
            const string ServerName = "Editor LAN Discovery Smoke";
            const ushort ServerEndpointPort = 7799;
            ushort discoveryPort = AllocateUdpPort();

            using (var discovery = new LANDiscovery())
            {
                Require(
                    discovery.StartServer(ServerEndpointPort, ServerName, discoveryPort),
                    "LANDiscovery.StartServer failed.");
                Require(
                    discovery.RefreshServerList(discoveryPort, 250),
                    "LANDiscovery.RefreshServerList failed.");

                var servers = new LANDiscoveredServer[4];
                uint serverCount = 0;
                for (int attempt = 0; attempt < 40 && serverCount == 0; ++attempt)
                {
                    Thread.Sleep(25);
                    serverCount = discovery.GetDiscoveredServers(servers);
                }

                Require(serverCount > 0, "LANDiscovery did not return any servers.");
                Require(servers[0].ServerName == ServerName, "LANDiscovery server name mismatch.");
                Require(!string.IsNullOrEmpty(servers[0].Ip), "LANDiscovery server IP was empty.");
                Require(servers[0].Port == ServerEndpointPort, "LANDiscovery server port mismatch.");
                Require(!string.IsNullOrEmpty(servers[0].ModuleVersion), "LANDiscovery module version was empty.");
                Require(servers[0].ProtocolVersion != 0, "LANDiscovery protocol version was empty.");
                Require(servers[0].SnapshotSchemaVersion != 0, "LANDiscovery snapshot schema version was empty.");
                Require(servers[0].PacketSchemaVersion != 0, "LANDiscovery packet schema version was empty.");
                Require(!string.IsNullOrEmpty(servers[0].GitCommit), "LANDiscovery git commit was empty.");
                Require(servers[0].Compatible, "LANDiscovery result was not compatible.");

                discovery.ClearResults();
                Require(discovery.GetDiscoveredServers(servers) == 0, "LANDiscovery.ClearResults failed.");
                discovery.StopServer();
                discovery.StopServer();
            }
        }

        private static ushort AllocateUdpPort()
        {
            using (var socket = new UdpClient(new IPEndPoint(IPAddress.Loopback, 0)))
            {
                return (ushort)((IPEndPoint)socket.Client.LocalEndPoint).Port;
            }
        }

        private static void RequireExternalGameplayCatalogSyncIfConfigured()
        {
            string address = Environment.GetEnvironmentVariable(
                "NETWORK_KERNEL_SYNC_SMOKE_ADDRESS");
            if (string.IsNullOrWhiteSpace(address))
            {
                Debug.Log(
                    "External gameplay catalog sync smoke skipped: " +
                    "NETWORK_KERNEL_SYNC_SMOKE_ADDRESS is not set.");
                return;
            }

            string cacheDirectory = Path.Combine(
                Path.GetTempPath(),
                "network-example-editor-catalog-sync-" + Guid.NewGuid().ToString("N"));
            try
            {
                RequireCatalogSyncConnection(address, cacheDirectory, false);
                RequireCatalogSyncConnection(address, cacheDirectory, true);
            }
            finally
            {
                try
                {
                    Directory.Delete(cacheDirectory, true);
                }
                catch
                {
                }
            }
        }

        private static void RequireCatalogSyncConnection(
            string address,
            string cacheDirectory,
            bool expectCacheHit)
        {
            using (var client = new NetworkClient())
            {
                Require(
                    client.Start(
                        address,
                        new GameplayCatalogSyncOptions
                        {
                            CacheDirectory = cacheDirectory,
                            MaxBundleBytes =
                                KernelConstants.GameplayCatalogSyncDefaultMaxBundleSize,
                            Timeout = TimeSpan.FromSeconds(10),
                        }),
                    "Catalog sync client startup failed.");

                var clientEvents = new KernelEvent[32];
                for (int attempt = 0;
                     attempt < 5000 &&
                     (!client.IsReady ||
                      client.ConnectionState != NetworkClientConnectionState.Ready);
                     ++attempt)
                {
                    client.Update(1.0f / 120.0f, clientEvents);
                    if (client.ConnectionState == NetworkClientConnectionState.Failed)
                    {
                        throw new InvalidOperationException(
                            $"Catalog sync client failed: {client.CatalogSyncResult.Error} " +
                            $"{client.CatalogSyncResult.ErrorMessage}");
                    }
                    Thread.Sleep(2);
                }

                Require(
                    client.IsReady &&
                    client.ConnectionState == NetworkClientConnectionState.Ready,
                    $"Catalog sync client did not become ready; state={client.ConnectionState}.");
                Require(
                    client.CatalogSyncResult.CacheHit == expectCacheHit,
                    $"Catalog sync cache expectation failed; expected={expectCacheHit} " +
                    $"actual={client.CatalogSyncResult.CacheHit}.");
                Require(
                    client.CatalogSyncResult.LoadResult.status ==
                        KernelConstants.GameplayCatalogLoadStatusSuccess,
                    "Catalog sync client did not load the gameplay catalog.");
            }
        }

        private static byte[] LoadGameplayCatalogBundleBytes()
        {
            TextAsset catalogBundle = Resources.Load<TextAsset>(
                "gameplay_catalog_bundle/bundle");
            if (catalogBundle != null)
            {
                return catalogBundle.bytes;
            }

            UnityEditor.PackageManager.PackageInfo packageInfo =
                UnityEditor.PackageManager.PackageInfo.FindForAssembly(
                    typeof(Kernel).Assembly);
            if (packageInfo != null && !string.IsNullOrEmpty(packageInfo.resolvedPath))
            {
                string path = Path.Combine(
                    packageInfo.resolvedPath,
                    "Runtime",
                    "Resources",
                    "gameplay_catalog_bundle",
                    "bundle.bytes");
                if (File.Exists(path))
                {
                    return File.ReadAllBytes(path);
                }
            }

            throw new InvalidOperationException("Gameplay catalog bundle resource was missing.");
        }

        private static void RequireAbi115(Kernel kernel, uint enemyNetId)
        {
            // ABI 115: eight weapon slots. Offsets are the native offsetof values
            // from kernel_types.h at network-kernel main a55c74ee.
            Require(
                KernelConstants.MaxWeaponSlots == 8 &&
                KernelConstants.WeaponCategoryCount == 4 &&
                System.Runtime.InteropServices.Marshal.SizeOf<KernelServerEntityState>() == 216 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerEntityState>("weapon_ids") == 80 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerEntityState>("ammo") == 112 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerEntityState>("reserve_magazines") == 128 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerEntityState>("is_reloading") == 144 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerEntityState>("action") == 152 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerEntityState>("aim_direction") == 176 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelServerEntityState>("item_template_id") == 188 &&
                KernelCombatStateDefinition.StructSize == 116 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelCombatStateDefinition>("weapon_ids") == 44 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelCombatStateDefinition>("ammo") == 76 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelCombatStateDefinition>("reserve_magazines") == 92 &&
                KernelEntityTemplateDefinition.StructSize == 12880 &&
                (int)System.Runtime.InteropServices.Marshal.OffsetOf<KernelEntityTemplateDefinition>("combat") == 32,
                "Kernel ABI 115 weapon slot layout mismatch.");
            KernelAbiInfo info = KernelAbi.GetInfo();
            Require(
                KernelEntityTriggerActionType.ApplyDamageTaken == (KernelEntityTriggerActionType)21 &&
                KernelConstants.MaxDamageTakenMultiplier == 10.0f &&
                (info.capability_flags & KernelConstants.CapabilityServerApplyStatusEffect) != 0UL &&
                (info.capability_flags & KernelConstants.CapabilityServerRemoveStatusEffect) != 0UL &&
                (info.capability_flags & KernelConstants.CapabilityDamageTakenStatus) != 0UL,
                "Kernel server status effect or damage-taken capability mismatch.");

            // Four weapons configured; the other four slots marshal back empty.
            Require(
                kernel.ServerGetEntityState(enemyNetId, out KernelServerEntityState state) &&
                state.weapon_ids != null && state.weapon_ids.Length == 8 &&
                state.ammo != null && state.ammo.Length == 8 &&
                state.reserve_magazines != null && state.reserve_magazines.Length == 8 &&
                state.weapon_slot_count == 4 &&
                state.weapon_ids[0] == 3 && state.weapon_ids[1] == 4 &&
                state.weapon_ids[2] == 5 && state.weapon_ids[3] == 6 &&
                state.weapon_ids[4] == 0 && state.weapon_ids[7] == 0 &&
                state.reserve_magazines[0] == 6 && state.reserve_magazines[7] == 0 &&
                state.actor_template_id == 404,
                "Kernel_ServerGetEntityState weapon slots did not round-trip at ABI 115.");
        }

        // Needs the shipped catalog loaded (status 1003 is speed_up), so it runs
        // while the GameServer bundle is live, before the smoke swaps in its
        // hand-built catalog.
        private static void RequireServerStatusEffects(Kernel kernel)
        {
            const uint speedUpStatus = 1003U;
            Require(
                kernel.TryGetLocalPlayerInfo(out KernelLocalPlayerInfo localInfo) &&
                localInfo.player_net_id != 0 &&
                kernel.ServerApplyStatusEffect(localInfo.player_net_id, speedUpStatus, 30U) &&
                !kernel.ServerApplyStatusEffect(0U, speedUpStatus) &&
                !kernel.ServerApplyStatusEffect(localInfo.player_net_id, 0xFFFFU) &&
                kernel.ServerRemoveStatusEffect(localInfo.player_net_id, speedUpStatus) &&
                kernel.ServerRemoveStatusEffect(localInfo.player_net_id, speedUpStatus) &&
                !kernel.ServerRemoveStatusEffect(0U, speedUpStatus) &&
                !kernel.ServerRemoveStatusEffect(localInfo.player_net_id, 0xFFFFU) &&
                !kernel.ServerMountEntity(localInfo.player_net_id, 0U, 0U),
                "Kernel_ServerApplyStatusEffect / RemoveStatusEffect / MountEntity validation failed.");
        }

        private static void ConfigureCombatAndWeapons(Kernel kernel, uint enemyNetId)
        {
            KernelCombatStateDefinition combat = KernelCombatStateDefinition.Create();
            combat.hp = 240;
            combat.max_hp = 240;
            combat.active_weapon_slot = 0;
            combat.weapon_slot_count = 4;
            combat.collider_template_id = 101;
            combat.hitbox_center = new KernelVec3(0.0f, 0.8f, 0.0f);
            combat.hitbox_half_extents = new KernelVec3(0.4f, 0.8f, 0.4f);
            combat.weapon_ids[0] = 3;
            combat.ammo[0] = 3;
            combat.reserve_magazines[0] = 6;
            combat.weapon_ids[1] = 4;
            combat.ammo[1] = 1;
            combat.reserve_magazines[1] = 1;
            combat.weapon_ids[2] = 5;
            combat.ammo[2] = 2;
            combat.reserve_magazines[2] = 2;
            combat.weapon_ids[3] = 6;
            combat.ammo[3] = 2;
            combat.reserve_magazines[3] = 2;
            Require(
                kernel.ServerSetEntityCombatState(enemyNetId, combat),
                "Kernel_ServerSetEntityCombatState failed.");

            SetAndQueryWeapon(kernel, enemyNetId, RocketWeapon(), 3);
            SetAndQueryWeapon(kernel, enemyNetId, AreaEffectWeapon(), 4);
            SetAndQueryWeapon(kernel, enemyNetId, BeamWeapon(), 5);
            SetAndQueryWeapon(kernel, enemyNetId, HomingWeapon(), 6);
        }

        private static void RequireAbi26CatalogDiagnostics(Kernel kernel)
        {
            const byte capsuleShapeType = 5;
            const uint movementPurpose = 1U << 4;
            var colliderTemplates = new[]
            {
                new KernelColliderTemplateDefinition
                {
                    struct_size = KernelColliderTemplateDefinition.StructSize,
                    template_id = 101,
                    shape_type = (byte)KernelColliderShapeType.Sphere,
                    center = new KernelVec3(0.0f, 0.5f, 0.0f),
                    shape_params = new KernelVec4(0.75f, 0.0f, 0.0f, 0.0f),
                    purpose_flags = (uint)KernelColliderPurpose.Hit,
                    layer_mask = KernelConstants.CollisionLayerHostile,
                },
                new KernelColliderTemplateDefinition
                {
                    struct_size = KernelColliderTemplateDefinition.StructSize,
                    template_id = 102,
                    shape_type = capsuleShapeType,
                    center = new KernelVec3(0.0f, 0.9f, 0.0f),
                    shape_params = new KernelVec4(0.9f, 0.4f, 0.0f, 0.0f),
                    purpose_flags = movementPurpose,
                    layer_mask = KernelConstants.CollisionLayerHostile,
                },
                new KernelColliderTemplateDefinition
                {
                    struct_size = KernelColliderTemplateDefinition.StructSize,
                    template_id = 303,
                    shape_type = (byte)KernelColliderShapeType.Cone,
                    shape_params = new KernelVec4(12.0f, 90.0f, 0.0f, 0.0f),
                    purpose_flags = (uint)KernelColliderPurpose.Vision,
                    layer_mask = KernelConstants.CollisionLayerAgentVision,
                },
            };
            var projectileTemplates = new[]
            {
                new KernelProjectileTemplateDefinition
                {
                    struct_size = KernelProjectileTemplateDefinition.StructSize,
                    projectile_template_id = 202,
                    reserved_weapon_id = 0,
                    mechanics = StandardProjectileMechanics(5, 30.0f, 60),
                },
                new KernelProjectileTemplateDefinition
                {
                    struct_size = KernelProjectileTemplateDefinition.StructSize,
                    projectile_template_id = 204,
                    reserved_weapon_id = 0,
                    mechanics = AreaEffectProjectileMechanics(),
                },
                new KernelProjectileTemplateDefinition
                {
                    struct_size = KernelProjectileTemplateDefinition.StructSize,
                    projectile_template_id = 205,
                    reserved_weapon_id = 0,
                    mechanics = BeamProjectileMechanics(),
                },
                new KernelProjectileTemplateDefinition
                {
                    struct_size = KernelProjectileTemplateDefinition.StructSize,
                    projectile_template_id = 206,
                    reserved_weapon_id = 0,
                    mechanics = HomingProjectileMechanics(),
                },
            };
            var actorTemplates = new[]
            {
                new KernelActorTemplateDefinition
                {
                    struct_size = KernelActorTemplateDefinition.StructSize,
                    actor_template_id = 404,
                    entity_type = KernelEntityType.Actor,
                    actor_type = KernelActorType.Agent,
                    collider_template_id = 101,
                    vision = new KernelAgentVisionConfig
                    {
                        struct_size = KernelAgentVisionConfig.StructSize,
                        camp = (byte)KernelAgentCamp.EnemySide,
                        vision_collider_template_id = 303,
                        max_visible_hostiles = KernelConstants.MaxVisibleHostiles,
                        max_visible_allies = KernelConstants.MaxVisibleAllies,
                        local_forward = new KernelVec3(-1.0f, 0.0f, 0.0f),
                    },
                },
            };
            var entityTemplates = new[]
            {
                new KernelEntityTemplateDefinition
                {
                    struct_size = KernelEntityTemplateDefinition.StructSize,
                    entity_template_id = 505,
                    entity_type = KernelEntityType.Actor,
                    actor_type = KernelActorType.Agent,
                    actor_template_id = 404,
                    collider_template_id = 101,
                    movement = new KernelMovementDefinition
                    {
                        struct_size = KernelMovementDefinition.StructSize,
                        controller_type = KernelMovementControllerType.Character,
                        movement_collider_template_id = 102,
                        gravity = new KernelVec3(0.0f, -9.81f, 0.0f),
                        max_slope_degrees = 45.0f,
                        step_height = 0.3f,
                        ground_probe_distance = 0.1f,
                        ground_snap_distance = 0.1f,
                    },
                },
            };
            var catalog = new KernelGameplayCatalog
            {
                CatalogVersion = 26,
                CatalogHash = 0x2600UL,
                ActorTemplates = actorTemplates,
                EntityTemplates = entityTemplates,
                ProjectileTemplates = projectileTemplates,
                ColliderTemplates = colliderTemplates,
                ActionTemplates = SmokeActionTemplates(),
            };

            Require(kernel.LoadGameplayCatalog(catalog), "Kernel_LoadGameplayCatalog failed.");
            RequireInvalidGameplayCatalogBundleFails(kernel);
            Require(
                kernel.GetColliderTemplates(null) == 3,
                "Kernel_GetColliderTemplates count failed.");
            var readColliders = new KernelColliderTemplateDefinition[3];
            Require(
                kernel.GetColliderTemplates(readColliders) == 3 &&
                readColliders[0].template_id == 101 &&
                readColliders[0].shape_type == (byte)KernelColliderShapeType.Sphere &&
                readColliders[0].shape_params.x == 0.75f &&
                readColliders[1].template_id == 102 &&
                readColliders[1].shape_type == capsuleShapeType &&
                readColliders[1].shape_params.x == 0.9f &&
                readColliders[1].shape_params.y == 0.4f &&
                readColliders[1].purpose_flags == movementPurpose &&
                readColliders[2].template_id == 303 &&
                readColliders[2].shape_type == (byte)KernelColliderShapeType.Cone &&
                readColliders[2].shape_params.x == 12.0f &&
                readColliders[2].shape_params.y == 90.0f,
                "Kernel_GetColliderTemplates read-back failed.");
            Require(
                kernel.GetProjectileTemplates(null) == 4,
                "Kernel_GetProjectileTemplates count failed.");
            var readProjectiles = new KernelProjectileTemplateDefinition[4];
            Require(
                kernel.GetProjectileTemplates(readProjectiles) == 4 &&
                readProjectiles[0].projectile_template_id == 202 &&
                readProjectiles[0].mechanics.collider_template_id == 101 &&
                readProjectiles[1].mechanics.projectile_type ==
                    (byte)KernelProjectileType.AreaEffect &&
                readProjectiles[2].mechanics.projectile_type ==
                    (byte)KernelProjectileType.Beam &&
                readProjectiles[3].mechanics.motion_model ==
                    (byte)KernelProjectileMotionModel.Homing,
                "Kernel_GetProjectileTemplates read-back failed.");
            Require(
                kernel.GetActorTemplates(null) == 1,
                "Kernel_GetActorTemplates count failed.");
            var readActors = new KernelActorTemplateDefinition[1];
            Require(
                kernel.GetActorTemplates(readActors) == 1 &&
                readActors[0].actor_template_id == 404 &&
                readActors[0].entity_type == KernelEntityType.Actor &&
                readActors[0].actor_type == KernelActorType.Agent &&
                readActors[0].collider_template_id == 101 &&
                readActors[0].vision.vision_collider_template_id == 303,
                "Kernel_GetActorTemplates read-back failed.");
            Require(
                kernel.GetColliderBindings(null) == 0,
                "Kernel_GetColliderBindings count was not empty.");
            var readBindings = new KernelColliderBindingDefinition[1];
            Require(
                kernel.GetColliderBindings(readBindings) == 0,
                "Kernel_GetColliderBindings read-back was not empty.");

            Require(
                kernel.TryGetBenchmarkStats(out KernelBenchmarkStats benchmarkStats) &&
                benchmarkStats.catalog_version == 26 &&
                benchmarkStats.catalog_hash == 0x2600UL,
                "Kernel_GetBenchmarkStats failed.");
            Require(
                kernel.TryGetNetworkStats(out KernelNetworkStats networkStats) &&
                networkStats.struct_size == KernelNetworkStats.StructSize &&
                networkStats.replication_metadata_timeout_count == 0 &&
                networkStats.replication_stale_snapshot_drop_count == 0,
                "Kernel_GetNetworkStats failed.");

            var debugFilter = new KernelDebugRecordFilter
            {
                struct_size = KernelDebugRecordFilter.StructSize,
                record_type_mask = (uint)KernelDebugRecordType.Hit |
                    (uint)KernelDebugRecordType.Projectile,
                weapon_id = KernelConstants.DebugWildcardU8,
                motion_model = KernelConstants.DebugWildcardU8,
                sync_mode = KernelConstants.DebugWildcardU8,
            };
            var debugRecords = new KernelDebugInfo[4];
            kernel.PollDebugRecords(debugFilter, debugRecords);
        }

        private static void RequireAbi26VisionDiagnostics(Kernel kernel, uint enemyNetId)
        {
            var visionConfig = new KernelAgentVisionConfig
            {
                camp = (byte)KernelAgentCamp.EnemySide,
                vision_collider_template_id = 303,
                max_visible_hostiles = KernelConstants.MaxVisibleHostiles,
                max_visible_allies = KernelConstants.MaxVisibleAllies,
                local_forward = new KernelVec3(-1.0f, 0.0f, 0.0f),
            };
            Require(
                kernel.ServerSetEntityVisionConfig(enemyNetId, visionConfig),
                "Kernel_ServerSetEntityVisionConfig failed.");
            kernel.Update(1.0f / 30.0f);
            var visionStates = new KernelVisionStateView[2];
            Require(
                kernel.QueryVisionState(null, visionStates) == 1 &&
                visionStates[0].agent_net_id == enemyNetId &&
                visionStates[0].vision_collider_template_id == 303 &&
                visionStates[0].resolved_collider_template_id == 101,
                "Kernel_QueryVisionState failed.");
        }

        private static void RequireQueryAllColliderShape(Kernel kernel, uint enemyNetId)
        {
            var shapes = new KernelColliderShapeView[4];
            uint count = kernel.QueryColliderShapes(null, shapes);
            for (int index = 0; index < Math.Min(shapes.Length, (int)count); ++index)
            {
                if (shapes[index].entity_net_id == enemyNetId &&
                    shapes[index].collider_template_id == 101 &&
                    shapes[index].shape_type == (byte)KernelColliderShapeType.Sphere)
                {
                    return;
                }
            }

            throw new InvalidOperationException(
                "Kernel_QueryColliderShapes query-all missed enemy collider.");
        }

        private static void RequireInvalidGameplayCatalogBundleFails(Kernel kernel)
        {
            byte[] invalidBundle = { 0x6e, 0x6b };
            Require(
                !kernel.LoadGameplayCatalogFromMemory(
                    invalidBundle,
                    "gameplay_catalog.yaml",
                    out KernelGameplayCatalogLoadResult result),
                "Kernel_LoadGameplayCatalogFromMemory unexpectedly accepted invalid bundle bytes.");
            Require(
                result.struct_size == KernelGameplayCatalogLoadResult.StructSize,
                "KernelGameplayCatalogLoadResult struct_size mismatch.");
            Require(
                result.status == KernelConstants.GameplayCatalogLoadStatusFailed,
                "KernelGameplayCatalogLoadResult status mismatch.");
        }

        private static void SetAndQueryWeapon(
            Kernel kernel,
            uint enemyNetId,
            KernelWeaponMechanicsDefinition weapon,
            byte weaponId)
        {
            Require(Kernel.ServerValidateMechanicsConfig(weapon), "Weapon mechanics validation failed.");
            Require(
                kernel.ServerSetEntityWeaponMechanics(enemyNetId, weapon),
                "Kernel_ServerSetEntityWeaponMechanics failed.");
            Require(
                kernel.ServerGetEntityWeaponMechanics(
                    enemyNetId,
                    weaponId,
                    out KernelWeaponMechanicsDefinition queried) &&
                queried.weapon_id == weaponId &&
                queried.fire_mode == weapon.fire_mode,
                "Kernel_ServerGetEntityWeaponMechanics failed.");
        }

        private static KernelProjectileMechanicsDefinition StandardProjectileMechanics(
            ushort damage,
            float speed,
            uint lifetimeTicks)
        {
            return new KernelProjectileMechanicsDefinition
            {
                struct_size = KernelProjectileMechanicsDefinition.StructSize,
                projectile_type = (byte)KernelProjectileType.Standard,
                motion_model = (byte)KernelProjectileMotionModel.Linear,
                hit_response = (byte)KernelProjectileHitResponse.Destroy,
                damage_shape = (byte)KernelProjectileDamageShape.DirectHit,
                sync_mode = (byte)KernelProjectileSyncMode.LocalPredictedDeterministic,
                damage = damage,
                speed = speed,
                lifetime_ticks = lifetimeTicks,
                collider_template_id = 101,
                collision_mask = KernelConstants.CollisionMaskDamageable,
                max_hit_count = 1,
                collision_query_mode = (byte)KernelProjectileCollisionQueryMode.Auto,
            };
        }

        private static KernelProjectileMechanicsDefinition AreaEffectProjectileMechanics()
        {
            KernelProjectileMechanicsDefinition mechanics =
                StandardProjectileMechanics(7, 0.0f, 9);
            mechanics.projectile_type = (byte)KernelProjectileType.AreaEffect;
            mechanics.area_effect = new KernelAreaEffectMechanicsDefinition
            {
                struct_size = KernelAreaEffectMechanicsDefinition.StructSize,
                radius = 2.5f,
                damage_per_interval = 7,
                damage_interval_ticks = 3,
                lifetime_ticks = 9,
                spawn_distance = 1.5f,
                collision_mask = KernelConstants.CollisionMaskDamageable,
            };
            return mechanics;
        }

        private static KernelProjectileMechanicsDefinition BeamProjectileMechanics()
        {
            KernelProjectileMechanicsDefinition mechanics =
                StandardProjectileMechanics(30, 0.0f, 2);
            mechanics.projectile_type = (byte)KernelProjectileType.Beam;
            mechanics.beam = new KernelBeamMechanicsDefinition
            {
                struct_size = KernelBeamMechanicsDefinition.StructSize,
                length = 6.0f,
                radius = 0.25f,
                damage_per_tick = 30,
                lifetime_ticks = 2,
                collision_mask = KernelConstants.CollisionLayerEnemy,
            };
            return mechanics;
        }

        private static KernelProjectileMechanicsDefinition HomingProjectileMechanics()
        {
            KernelProjectileMechanicsDefinition mechanics =
                StandardProjectileMechanics(5, 35.0f, 75);
            mechanics.motion_model = (byte)KernelProjectileMotionModel.Homing;
            mechanics.sync_mode =
                (byte)KernelProjectileSyncMode.HybridDeterministicThenSnapshot;
            mechanics.collision_mask = KernelConstants.CollisionLayerEnemy;
            mechanics.homing = new KernelHomingMechanicsDefinition
            {
                struct_size = KernelHomingMechanicsDefinition.StructSize,
                homing_mode = (byte)KernelHomingMode.FireAndForget,
                sync_mode = (byte)KernelProjectileSyncMode.HybridDeterministicThenSnapshot,
                boost_ticks = 1,
                lock_on_range = 25.0f,
                lose_target_range = 30.0f,
                lock_cone_degrees = 75.0f,
                max_turn_degrees_per_tick = 12.0f,
                acceleration = 20.0f,
                max_speed = 40.0f,
            };
            return mechanics;
        }

        private static KernelWeaponMechanicsDefinition RocketWeapon()
        {
            return ProjectileWeapon(3, 202, 5);
        }

        private static KernelWeaponMechanicsDefinition AreaEffectWeapon()
        {
            return ProjectileWeapon(4, 204, 7);
        }

        private static KernelWeaponMechanicsDefinition BeamWeapon()
        {
            return ProjectileWeapon(5, 205, 30);
        }

        private static KernelWeaponMechanicsDefinition HomingWeapon()
        {
            return ProjectileWeapon(6, 206, 5);
        }

        private static KernelWeaponMechanicsDefinition ProjectileWeapon(
            byte weaponId,
            uint projectileTemplateId,
            ushort damage)
        {
            return new KernelWeaponMechanicsDefinition
            {
                struct_size = KernelWeaponMechanicsDefinition.StructSize,
                weapon_id = weaponId,
                fire_mode = (byte)KernelWeaponFireMode.Projectile,
                magazine_size = 3,
                damage = damage,
                projectile_template_id = projectileTemplateId,
                fire_action_template_id = 1,
                reload_action_template_id = 2,
            };
        }

        private static KernelActionTemplateDefinition[] SmokeActionTemplates()
        {
            return new[]
            {
                new KernelActionTemplateDefinition
                {
                    struct_size = KernelActionTemplateDefinition.StructSize,
                    action_template_id = 1,
                    trigger_mode = KernelActionTriggerMode.Press,
                    flags = KernelActionTemplateFlag.CancelOnDeath |
                        KernelActionTemplateFlag.CancelOnWeaponChange,
                    ammo_cost_per_commit = 1,
                    max_commit_count = 1,
                    recovery_ticks = 1,
                },
                new KernelActionTemplateDefinition
                {
                    struct_size = KernelActionTemplateDefinition.StructSize,
                    action_template_id = 2,
                    trigger_mode = KernelActionTriggerMode.Press,
                    flags = KernelActionTemplateFlag.CancelOnDeath |
                        KernelActionTemplateFlag.CancelOnWeaponChange,
                    max_commit_count = 1,
                    recovery_ticks = 1,
                },
            };
        }

        private static void RequireClientPredictionFailureStateTransition()
        {
            Type clientType = typeof(NetworkClient);
            FieldInfo localPeerId = clientType.GetField(
                "localPeerId",
                BindingFlags.Instance | BindingFlags.NonPublic);
            FieldInfo localPlayerNetId = clientType.GetField(
                "localPlayerNetId",
                BindingFlags.Instance | BindingFlags.NonPublic);
            MethodInfo applyEvents = clientType.GetMethod(
                "ApplyEvents",
                BindingFlags.Instance | BindingFlags.NonPublic);
            Require(
                localPeerId != null &&
                localPlayerNetId != null &&
                applyEvents != null,
                "NetworkClient prediction failure smoke could not access managed state.");

            using (var client = new NetworkClient())
            {
                localPeerId.SetValue(client, 7U);
                localPlayerNetId.SetValue(client, 100U);
                var events = new[]
                {
                    new KernelEvent
                    {
                        type = KernelEventType.Error,
                        code = 31,
                    },
                };
                applyEvents.Invoke(client, new object[] { events, 1U });

                Require(
                    client.ConnectionState == NetworkClientConnectionState.Failed,
                    "Prediction failure did not mark NetworkClient failed.");
                Require(!client.IsReady, "Prediction failure left NetworkClient ready.");
                Require(
                    !client.IsDisconnected,
                    "Prediction failure was misreported as a transport disconnect.");
                Require(
                    client.LocalPeerId == 0 && client.LocalPlayerNetId == 0,
                    "Prediction failure did not clear managed local-player identifiers.");
                Require(
                    !client.TrySubmitInput(new KernelPlayerInput()),
                    "Prediction failure did not stop managed input submission.");
            }
        }

        private static void RequireProjectileTemplateFire(
            Kernel kernel,
            uint enemyNetId,
            byte weaponId)
        {
            FireAndFindSpawn(kernel, enemyNetId, weaponId, KernelEntityType.Projectile);
        }

        private static void RequireHomingFire(Kernel kernel, uint enemyNetId)
        {
            uint projectileNetId = FireAndFindSpawn(kernel, enemyNetId, 6, KernelEntityType.Projectile);
            Require(
                kernel.ServerGetHomingState(projectileNetId, out KernelHomingState state) &&
                state.valid != 0 &&
                state.shooter_net_id == enemyNetId &&
                state.lock_on_range == 25.0f,
                "Kernel_ServerGetHomingState failed.");
        }

        private static uint FireAndFindSpawn(
            Kernel kernel,
            uint enemyNetId,
            byte selectedWeapon,
            KernelEntityType entityType)
        {
            var input = new KernelPlayerInput
            {
                selected_weapon = selectedWeapon,
                aim_dir = new KernelVec3(1.0f, 0.0f, 0.0f),
                action_intent = new KernelActionIntent
                {
                    action_instance_id = nextActionInstanceId++,
                    binding_id = KernelActionBinding.PrimaryFire,
                },
            };
            Require(
                kernel.ServerSubmitEntityInput(enemyNetId, input),
                "Kernel_ServerSubmitEntityInput failed.");
            kernel.Update(1.0f / 30.0f);
            var events = new KernelEvent[32];
            uint eventCount = kernel.PollEvents(events);
            for (int index = 0; index < Math.Min(events.Length, (int)eventCount); ++index)
            {
                if (events[index].type == KernelEventType.EntitySpawned &&
                    events[index].code == (uint)entityType)
                {
                    return events[index].net_id;
                }
            }

            throw new InvalidOperationException("Expected spawned entity was not observed.");
        }

        private static bool HasActiveRenderEntity(
            RenderEntityState[] states,
            uint netId)
        {
            for (int index = 0; index < states.Length; ++index)
            {
                if (states[index].net_id == netId)
                {
                    return states[index].status == RenderEntityStatus.Active;
                }
            }

            return false;
        }

        private static string DescribeRenderStates(RenderEntityState[] states)
        {
            string description = "states=";
            for (int index = 0; index < states.Length; ++index)
            {
                if (states[index].net_id == 0)
                {
                    continue;
                }

                description +=
                    $"[{index}] net={states[index].net_id} hp={states[index].hp}/" +
                    $"{states[index].max_hp} status={states[index].status} " +
                    $"flags=0x{states[index].visual_flags:x8} " +
                    $"collider={states[index].collider_template_id};";
            }

            return description;
        }

        private static bool HasRenderEntityHpUnknown(
            RenderEntityState[] states,
            uint netId)
        {
            for (int index = 0; index < states.Length; ++index)
            {
                if (states[index].net_id == netId)
                {
                    return states[index].hp == 0 &&
                        states[index].max_hp == 0 &&
                        (states[index].visual_flags & KernelConstants.VisualFlagHpUnknown) != 0;
                }
            }

            return false;
        }

        private static void RequireDestroyedLifecycleEvent(
            Kernel kernel,
            uint netId)
        {
            var events = new KernelEntityLifecycleEvent[32];
            uint eventCount = kernel.PollEntityLifecycleEvents(events);
            for (int index = 0; index < Math.Min(events.Length, (int)eventCount); ++index)
            {
                if (events[index].net_id == netId &&
                    events[index].type == KernelEntityLifecycleEventType.Destroyed &&
                    events[index].reason == KernelDespawnReason.Destroyed)
                {
                    return;
                }
            }

            throw new InvalidOperationException(
                $"Kernel_PollEntityLifecycleEvents missed destroyed entity. {DescribeLifecycleEvents(events, eventCount)}");
        }

        private static string DescribeLifecycleEvents(
            KernelEntityLifecycleEvent[] events,
            uint eventCount)
        {
            string description = $"count={eventCount} events=";
            for (int index = 0; index < Math.Min(events.Length, (int)eventCount); ++index)
            {
                description +=
                    $"[{index}] net={events[index].net_id} type={events[index].type} " +
                    $"reason={events[index].reason} entity={events[index].entity_type};";
            }

            return description;
        }

        private static void Require(bool condition, string message)
        {
            if (!condition)
            {
                throw new InvalidOperationException(message);
            }
        }
    }
}
