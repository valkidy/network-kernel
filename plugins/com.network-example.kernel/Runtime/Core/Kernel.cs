using System;
using System.Runtime.InteropServices;
using System.Text;

namespace NetworkExample.Kernel
{
    public sealed class Kernel : IDisposable
    {
        private IntPtr handle;

        public Kernel(KernelConfig config)
        {
            KernelAbi.ValidateNativeAbi();
            handle = KernelNative.Kernel_Create(ref config);
            if (handle == IntPtr.Zero)
            {
                throw new InvalidOperationException("Kernel_Create failed.");
            }
        }

        public bool IsCreated => handle != IntPtr.Zero;

        public uint LocalPlayerNetId
        {
            get
            {
                return TryGetLocalPlayerInfo(out KernelLocalPlayerInfo info)
                    ? info.player_net_id
                    : 0U;
            }
        }

        public bool IsClientReady
        {
            get
            {
                return TryGetLocalPlayerInfo(out KernelLocalPlayerInfo info) &&
                       info.has_welcome != 0 &&
                       info.connected != 0;
            }
        }

        internal IntPtr Handle
        {
            get
            {
                ThrowIfDisposed();
                return handle;
            }
        }

        public void Dispose()
        {
            Dispose(true);
            GC.SuppressFinalize(this);
        }

        public bool StartClient(string address)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_StartClient(handle, address);
        }

        public bool SetPhysicsConfig(KernelPhysicsConfig config)
        {
            ThrowIfDisposed();
            config.struct_size = KernelPhysicsConfig.StructSize;
            return KernelNative.Kernel_SetPhysicsConfig(handle, ref config);
        }

        public bool SetSessionRules(KernelSessionRulesConfig config)
        {
            ThrowIfDisposed();
            config.struct_size = KernelSessionRulesConfig.StructSize;
            return KernelNative.Kernel_SetSessionRules(handle, ref config);
        }

        public bool SetStaticCollisionScene(
            byte[] artifactBytes,
            uint sceneId,
            uint colliderId,
            uint collisionLayer = KernelConstants.StaticCollisionLayerTerrain)
        {
            ThrowIfDisposed();
            if (artifactBytes == null)
            {
                throw new ArgumentNullException(nameof(artifactBytes));
            }
            if (artifactBytes.Length == 0)
            {
                throw new ArgumentException(
                    "Static collision artifact must not be empty.",
                    nameof(artifactBytes));
            }
            if ((uint)artifactBytes.Length > KernelConstants.StaticCollisionSceneMaxBytes)
            {
                throw new ArgumentException(
                    $"Static collision artifact exceeds {KernelConstants.StaticCollisionSceneMaxBytes} bytes.",
                    nameof(artifactBytes));
            }

            GCHandle artifactHandle = GCHandle.Alloc(artifactBytes, GCHandleType.Pinned);
            try
            {
                var config = new KernelStaticCollisionSceneConfig
                {
                    struct_size = KernelStaticCollisionSceneConfig.StructSize,
                    artifact_bytes = artifactHandle.AddrOfPinnedObject(),
                    artifact_size = (uint)artifactBytes.Length,
                    scene_id = sceneId,
                    collider_id = colliderId,
                    collision_layer = collisionLayer,
                };
                return KernelNative.Kernel_SetStaticCollisionScene(handle, ref config);
            }
            finally
            {
                artifactHandle.Free();
            }
        }

        /// <summary>
        /// Adds a static scene at runtime in slot 1 and up, at <paramref name="offset"/>,
        /// to every physics world this kernel has. False, with nothing changed,
        /// for slot 0, past the table, an occupied slot, a collider id in use, or
        /// an artifact that does not load. Levels loaded through
        /// <see cref="GameServerSceneTable"/> already do this.
        /// </summary>
        public bool AddStaticSceneSlot(
            uint slot,
            byte[] artifactBytes,
            uint sceneId,
            uint colliderId,
            KernelVec3 offset,
            uint collisionLayer = KernelConstants.StaticCollisionLayerTerrain)
        {
            ThrowIfDisposed();
            RequireStaticSceneSlots();
            if (artifactBytes == null)
            {
                throw new ArgumentNullException(nameof(artifactBytes));
            }

            GCHandle artifactHandle = GCHandle.Alloc(artifactBytes, GCHandleType.Pinned);
            try
            {
                var config = new KernelStaticSceneSlotConfig
                {
                    struct_size = KernelStaticSceneSlotConfig.StructSize,
                    slot = slot,
                    artifact_bytes = artifactHandle.AddrOfPinnedObject(),
                    artifact_size = (uint)artifactBytes.Length,
                    scene_id = sceneId,
                    collider_id = colliderId,
                    collision_layer = collisionLayer,
                    offset = offset,
                };
                return KernelNative.Kernel_AddStaticSceneSlot(handle, ref config);
            }
            finally
            {
                artifactHandle.Free();
            }
        }

        /// <summary>
        /// Empties a slot from 1 up. Whatever stood on it falls: clearing its
        /// entities first is the caller's job. False for slot 0, past the table,
        /// or an empty slot.
        /// </summary>
        public bool RemoveStaticSceneSlot(uint slot)
        {
            ThrowIfDisposed();
            RequireStaticSceneSlots();
            return KernelNative.Kernel_RemoveStaticSceneSlot(handle, slot);
        }

        /// <summary>
        /// Replaces a slot's invisible player movement barriers in slot-local
        /// coordinates. An empty array clears them. Slot 0 is always accepted;
        /// higher slots must be occupied. False leaves existing barriers intact.
        /// </summary>
        public bool SetStaticScenePlayerBarriers(uint slot, KernelPlayerBarrierBox[] boxes)
        {
            ThrowIfDisposed();
            if ((KernelAbi.GetInfo().capability_flags & KernelConstants.CapabilityPlayerBarriers) == 0UL)
            {
                throw new NotSupportedException(
                    "The native kernel has no player barriers (KERNEL_CAPABILITY_PLAYER_BARRIERS).");
            }
            if (boxes == null)
            {
                throw new ArgumentNullException(nameof(boxes));
            }
            if ((uint)boxes.Length > KernelConstants.MaxPlayerBarriersPerSlot)
            {
                throw new ArgumentOutOfRangeException(nameof(boxes));
            }

            GCHandle boxesHandle = GCHandle.Alloc(boxes, GCHandleType.Pinned);
            try
            {
                var config = new KernelStaticScenePlayerBarriersConfig
                {
                    struct_size = KernelStaticScenePlayerBarriersConfig.StructSize,
                    slot = slot,
                    boxes = boxes.Length == 0 ? IntPtr.Zero : boxesHandle.AddrOfPinnedObject(),
                    box_count = (uint)boxes.Length,
                };
                return KernelNative.Kernel_SetStaticScenePlayerBarriers(handle, ref config);
            }
            finally
            {
                boxesHandle.Free();
            }
        }

        private static void RequireStaticSceneSlots()
        {
            if ((KernelAbi.GetInfo().capability_flags & KernelConstants.CapabilityStaticSceneSlots) == 0UL)
            {
                throw new NotSupportedException(
                    "The native kernel has no static scene slots (KERNEL_CAPABILITY_STATIC_SCENE_SLOTS).");
            }
        }

        public bool StartClientCatalogSync(
            string address,
            uint maxBundleSize,
            uint timeoutMs)
        {
            ThrowIfDisposed();
            if (string.IsNullOrEmpty(address))
            {
                throw new ArgumentException("Client address must not be empty.", nameof(address));
            }

            var config = new KernelGameplayCatalogSyncClientConfig
            {
                struct_size = KernelGameplayCatalogSyncClientConfig.StructSize,
                max_bundle_size = maxBundleSize,
                timeout_ms = timeoutMs,
            };
            return KernelNative.Kernel_StartClientCatalogSync(handle, address, ref config);
        }

        public bool StartListenServer(ushort port)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_StartListenServer(handle, port);
        }

        public bool StartDedicatedServer(ushort port)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_StartDedicatedServer(handle, port);
        }

        public bool InvokeRpcCommand(string requestJson, out ulong requestId)
        {
            ThrowIfDisposed();
            if (requestJson == null)
            {
                throw new ArgumentNullException(nameof(requestJson));
            }

            byte[] requestBytes = Encoding.UTF8.GetBytes(requestJson);
            return KernelNative.Kernel_InvokeRpcCommand(
                handle,
                requestBytes,
                (uint)requestBytes.Length,
                out requestId);
        }

        public bool TryPollRpcResponse(ulong requestId, out string responseJson)
        {
            ThrowIfDisposed();
            responseJson = null;
            if (!KernelNative.Kernel_PollRpcResponse(
                    handle,
                    requestId,
                    IntPtr.Zero,
                    0,
                    out uint requiredSize) &&
                requiredSize == 0)
            {
                return false;
            }
            if (requiredSize > int.MaxValue)
            {
                throw new InvalidOperationException(
                    $"Kernel RPC response is too large: {requiredSize} bytes.");
            }
            if (requiredSize == 0)
            {
                return false;
            }

            IntPtr responsePtr = Marshal.AllocHGlobal((int)requiredSize);
            try
            {
                if (!KernelNative.Kernel_PollRpcResponse(
                        handle,
                        requestId,
                        responsePtr,
                        requiredSize,
                        out uint responseSize))
                {
                    return false;
                }

                byte[] responseBytes = new byte[responseSize];
                Marshal.Copy(responsePtr, responseBytes, 0, (int)responseSize);
                responseJson = Encoding.UTF8.GetString(responseBytes);
                return true;
            }
            finally
            {
                Marshal.FreeHGlobal(responsePtr);
            }
        }

        public bool SetGameplayCatalogSyncBundle(
            byte[] bundleBytes,
            string entryPath,
            string contentNamespace,
            out KernelGameplayCatalogManifest manifest)
        {
            ThrowIfDisposed();
            if (bundleBytes == null)
            {
                throw new ArgumentNullException(nameof(bundleBytes));
            }
            if (bundleBytes.Length == 0)
            {
                throw new ArgumentException("Bundle bytes must not be empty.", nameof(bundleBytes));
            }
            if (string.IsNullOrEmpty(entryPath))
            {
                throw new ArgumentException("Entry path must not be empty.", nameof(entryPath));
            }

            GCHandle bundleHandle = default;
            IntPtr entryPathPointer = IntPtr.Zero;
            IntPtr contentNamespacePointer = IntPtr.Zero;
            manifest = KernelGameplayCatalogManifest.Create();
            try
            {
                bundleHandle = GCHandle.Alloc(bundleBytes, GCHandleType.Pinned);
                entryPathPointer = Marshal.StringToHGlobalAnsi(entryPath);
                if (!string.IsNullOrEmpty(contentNamespace))
                {
                    contentNamespacePointer = Marshal.StringToHGlobalAnsi(contentNamespace);
                }

                var config = new KernelGameplayCatalogSyncServerConfig
                {
                    struct_size = KernelGameplayCatalogSyncServerConfig.StructSize,
                    bundle_bytes = bundleHandle.AddrOfPinnedObject(),
                    bundle_size = (uint)bundleBytes.Length,
                    entry_path = entryPathPointer,
                    content_namespace = contentNamespacePointer,
                };
                return KernelNative.Kernel_SetGameplayCatalogSyncBundle(
                    handle,
                    ref config,
                    ref manifest);
            }
            finally
            {
                FreeIfAllocated(bundleHandle);
                if (entryPathPointer != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(entryPathPointer);
                }
                if (contentNamespacePointer != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(contentNamespacePointer);
                }
            }
        }

        public bool TryGetGameplayCatalogSyncStatus(
            out KernelGameplayCatalogSyncStatus status)
        {
            ThrowIfDisposed();
            status = KernelGameplayCatalogSyncStatus.Create();
            return KernelNative.Kernel_GetGameplayCatalogSyncStatus(handle, ref status);
        }

        public bool RequestGameplayCatalogBundle()
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_RequestGameplayCatalogBundle(handle);
        }

        public bool CopyGameplayCatalogBundle(byte[] output, out uint copiedSize)
        {
            ThrowIfDisposed();
            copiedSize = 0;
            if (output == null || output.Length == 0)
            {
                return false;
            }

            return KernelNative.Kernel_CopyGameplayCatalogBundle(
                handle,
                output,
                (uint)output.Length,
                out copiedSize);
        }

        public bool ContinueClientHandshake()
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ContinueClientHandshake(handle);
        }

        public void Update(float deltaSeconds)
        {
            ThrowIfDisposed();
            KernelNative.Kernel_Update(handle, deltaSeconds);
        }

        public void SubmitInput(uint localPlayerId, KernelPlayerInput input)
        {
            ThrowIfDisposed();
            KernelNative.Kernel_SubmitPlayerInput(handle, localPlayerId, ref input);
        }

        public bool LoadGameplayCatalog(KernelGameplayCatalog catalog)
        {
            ThrowIfDisposed();
            return LoadGameplayCatalog(handle, catalog);
        }

        public bool LoadGameplayCatalogFromMemory(
            byte[] bundleBytes,
            string entryPath,
            out KernelGameplayCatalogLoadResult result)
        {
            ThrowIfDisposed();
            if (bundleBytes == null)
            {
                throw new ArgumentNullException(nameof(bundleBytes));
            }
            if (entryPath == null)
            {
                throw new ArgumentNullException(nameof(entryPath));
            }

            result = new KernelGameplayCatalogLoadResult
            {
                struct_size = KernelGameplayCatalogLoadResult.StructSize,
            };
            return KernelNative.Kernel_LoadGameplayCatalogFromMemory(
                handle,
                bundleBytes,
                (uint)bundleBytes.Length,
                entryPath,
                ref result);
        }

        public bool TryGetLocalPlayerInfo(out KernelLocalPlayerInfo info)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_GetLocalPlayerInfo(handle, out info);
        }

        /// <summary>
        /// The local player's active weapon and rounds left. False when there is no
        /// local player or it has no configured weapon, and on a client until an
        /// owner snapshot has carried the weapon block.
        /// </summary>
        public bool TryGetLocalWeaponState(out KernelLocalWeaponState state)
        {
            ThrowIfDisposed();
            state = new KernelLocalWeaponState
            {
                struct_size = KernelLocalWeaponState.StructSize,
            };
            return KernelNative.Kernel_GetLocalWeaponState(handle, ref state);
        }

        /// <summary>
        /// The building the local player is inside; see
        /// <see cref="KernelLocalShelterState"/>. False when there is no local
        /// player (a dedicated server has none) and on a client until an owner
        /// snapshot has arrived. Outside every building is a true return with
        /// <c>shelter_net_id</c> 0. Open the interface for <c>ui_id</c> when
        /// <c>shelter_net_id</c> turns non-zero, close it when it turns 0.
        /// Requires <see cref="KernelConstants.CapabilityLocalShelterState"/>.
        /// </summary>
        public bool TryGetLocalShelterState(out KernelLocalShelterState state)
        {
            ThrowIfDisposed();
            state = new KernelLocalShelterState
            {
                struct_size = KernelLocalShelterState.StructSize,
            };
            return KernelNative.Kernel_GetLocalShelterState(handle, ref state);
        }

        public uint GetRenderStates(RenderEntityState[] states)
        {
            ThrowIfDisposed();
            if (states == null || states.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_GetRenderStates(handle, states, (uint)states.Length);
        }

        public uint GetRenderStatesAtTime(ulong clientRenderTimeUs, RenderEntityState[] states)
        {
            ThrowIfDisposed();
            if (states == null || states.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_GetRenderStatesAtTime(
                handle,
                clientRenderTimeUs,
                states,
                (uint)states.Length);
        }

        public uint GetSkeletonRenderStates(SkeletonRenderStateBuffer buffer)
        {
            ThrowIfDisposed();
            if (buffer == null)
            {
                throw new ArgumentNullException(nameof(buffer));
            }

            return GetSkeletonRenderStatesInternal(buffer, false, 0UL);
        }

        public uint GetSkeletonRenderStatesAtTime(
            ulong clientRenderTimeUs,
            SkeletonRenderStateBuffer buffer)
        {
            ThrowIfDisposed();
            if (buffer == null)
            {
                throw new ArgumentNullException(nameof(buffer));
            }

            return GetSkeletonRenderStatesInternal(buffer, true, clientRenderTimeUs);
        }

        public uint GetSkeletonBindPose(
            uint skeletonAssetId,
            ulong skeletonContentHash,
            KernelBoneLocalTransform[] boneTransforms)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_GetSkeletonBindPose(
                handle,
                skeletonAssetId,
                skeletonContentHash,
                boneTransforms,
                boneTransforms == null ? 0U : (uint)boneTransforms.Length);
        }

        public uint PollEvents(KernelEvent[] events)
        {
            ThrowIfDisposed();
            if (events == null || events.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_PollEvents(handle, events, (uint)events.Length);
        }

        public uint PollEntityLifecycleEvents(KernelEntityLifecycleEvent[] events)
        {
            ThrowIfDisposed();
            if (events == null || events.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_PollEntityLifecycleEvents(
                handle,
                events,
                (uint)events.Length);
        }

        public uint PollLocalActionResults(KernelLocalActionResult[] results)
        {
            ThrowIfDisposed();
            if (results == null || results.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_PollLocalActionResults(
                handle,
                results,
                (uint)results.Length);
        }

        public uint PollRemoteActionPresentationEvents(
            KernelRemoteActionPresentationEvent[] events)
        {
            ThrowIfDisposed();
            if (events == null || events.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_PollRemoteActionPresentationEvents(
                handle,
                events,
                (uint)events.Length);
        }

        public uint QueryStatusEffects(
            uint entityNetId,
            KernelStatusEffectView[] effects)
        {
            ThrowIfDisposed();
            if (effects == null || effects.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_QueryStatusEffects(
                handle,
                entityNetId,
                effects,
                (uint)effects.Length);
        }

        public bool TryGetBenchmarkStats(out KernelBenchmarkStats stats)
        {
            ThrowIfDisposed();
            stats = new KernelBenchmarkStats
            {
                struct_size = KernelBenchmarkStats.StructSize,
            };
            return KernelNative.Kernel_GetBenchmarkStats(handle, ref stats);
        }

        public bool TryGetNetworkStats(out KernelNetworkStats stats)
        {
            ThrowIfDisposed();
            stats = new KernelNetworkStats
            {
                struct_size = KernelNetworkStats.StructSize,
            };
            return KernelNative.Kernel_GetNetworkStats(handle, ref stats);
        }

        public uint PollDebugRecords(
            KernelDebugRecordFilter? filter,
            KernelDebugInfo[] records)
        {
            ThrowIfDisposed();
            if (records == null || records.Length == 0)
            {
                return 0;
            }

            IntPtr filterPtr = IntPtr.Zero;
            try
            {
                if (filter.HasValue)
                {
                    KernelDebugRecordFilter nativeFilter = filter.Value;
                    if (nativeFilter.struct_size == 0)
                    {
                        nativeFilter.struct_size = KernelDebugRecordFilter.StructSize;
                    }
                    filterPtr = Marshal.AllocHGlobal(Marshal.SizeOf<KernelDebugRecordFilter>());
                    Marshal.StructureToPtr(nativeFilter, filterPtr, false);
                }

                return KernelNative.Kernel_PollDebugRecords(
                    handle,
                    filterPtr,
                    records,
                    (uint)records.Length);
            }
            finally
            {
                if (filterPtr != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(filterPtr);
                }
            }
        }

        public uint QueryColliderShapes(
            KernelColliderShapeQuery? query,
            KernelColliderShapeView[] shapes)
        {
            ThrowIfDisposed();
            if (shapes == null || shapes.Length == 0)
            {
                return 0;
            }

            IntPtr queryPtr = IntPtr.Zero;
            try
            {
                if (query.HasValue)
                {
                    KernelColliderShapeQuery nativeQuery = query.Value;
                    if (nativeQuery.struct_size == 0)
                    {
                        nativeQuery.struct_size = KernelColliderShapeQuery.StructSize;
                    }
                    queryPtr = Marshal.AllocHGlobal(Marshal.SizeOf<KernelColliderShapeQuery>());
                    Marshal.StructureToPtr(nativeQuery, queryPtr, false);
                }

                return KernelNative.Kernel_QueryColliderShapes(
                    handle,
                    queryPtr,
                    shapes,
                    (uint)shapes.Length);
            }
            finally
            {
                if (queryPtr != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(queryPtr);
                }
            }
        }

        public uint QueryVisionState(
            KernelVisionStateQuery? query,
            KernelVisionStateView[] states)
        {
            ThrowIfDisposed();
            if (states == null || states.Length == 0)
            {
                return 0;
            }

            IntPtr queryPtr = IntPtr.Zero;
            try
            {
                if (query.HasValue)
                {
                    KernelVisionStateQuery nativeQuery = query.Value;
                    if (nativeQuery.struct_size == 0)
                    {
                        nativeQuery.struct_size = KernelVisionStateQuery.StructSize;
                    }
                    queryPtr = Marshal.AllocHGlobal(Marshal.SizeOf<KernelVisionStateQuery>());
                    Marshal.StructureToPtr(nativeQuery, queryPtr, false);
                }

                return KernelNative.Kernel_QueryVisionState(
                    handle,
                    queryPtr,
                    states,
                    (uint)states.Length);
            }
            finally
            {
                if (queryPtr != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(queryPtr);
                }
            }
        }

        public uint GetProjectileTemplates(KernelProjectileTemplateDefinition[] templates)
        {
            ThrowIfDisposed();
            if (templates == null || templates.Length == 0)
            {
                return KernelNative.Kernel_GetProjectileTemplates(handle, null, 0);
            }

            return KernelNative.Kernel_GetProjectileTemplates(
                handle,
                templates,
                (uint)templates.Length);
        }

        public bool TryGetActionTemplate(
            uint actionTemplateId,
            out KernelActionTemplateDefinition definition)
        {
            ThrowIfDisposed();
            definition = new KernelActionTemplateDefinition
            {
                struct_size = KernelActionTemplateDefinition.StructSize,
            };
            return KernelNative.Kernel_GetActionTemplate(
                handle,
                actionTemplateId,
                ref definition);
        }

        public uint GetActorTemplates(KernelActorTemplateDefinition[] templates)
        {
            ThrowIfDisposed();
            if (templates == null || templates.Length == 0)
            {
                return KernelNative.Kernel_GetActorTemplates(handle, null, 0);
            }

            return KernelNative.Kernel_GetActorTemplates(
                handle,
                templates,
                (uint)templates.Length);
        }

        public uint GetColliderTemplates(KernelColliderTemplateDefinition[] templates)
        {
            ThrowIfDisposed();
            if (templates == null || templates.Length == 0)
            {
                return KernelNative.Kernel_GetColliderTemplates(handle, null, 0);
            }

            return KernelNative.Kernel_GetColliderTemplates(
                handle,
                templates,
                (uint)templates.Length);
        }

        public uint GetColliderBindings(KernelColliderBindingDefinition[] bindings)
        {
            ThrowIfDisposed();
            if (bindings == null || bindings.Length == 0)
            {
                return KernelNative.Kernel_GetColliderBindings(handle, null, 0);
            }

            return KernelNative.Kernel_GetColliderBindings(
                handle,
                bindings,
                (uint)bindings.Length);
        }

        public bool ServerCreateEntity(
            KernelServerEntityCreateInfo createInfo,
            out uint netId)
        {
            ThrowIfDisposed();
            createInfo.struct_size = KernelServerEntityCreateInfo.StructSize;
            return KernelNative.Kernel_ServerCreateEntity(handle, ref createInfo, out netId);
        }

        /// <summary>
        /// Creates a portal whose arrivals go to createInfo.destination, facing
        /// createInfo.forward, instead of its template's. Its exit is netId + 1,
        /// also returned as exitNetId (0 when the template has no exit). False
        /// when the native library lacks CapabilityServerPortals, the template is
        /// not a portal, or the destination or forward is refused.
        /// </summary>
        public bool ServerCreatePortal(
            KernelServerPortalCreateInfo createInfo,
            out uint netId,
            out uint exitNetId)
        {
            ThrowIfDisposed();
            netId = 0;
            exitNetId = 0;
            if ((KernelAbi.GetInfo().capability_flags & KernelConstants.CapabilityServerPortals) == 0UL)
            {
                return false;
            }
            createInfo.struct_size = KernelServerPortalCreateInfo.StructSize;
            return KernelNative.Kernel_ServerCreatePortal(handle, ref createInfo, out netId, out exitNetId);
        }

        /// <summary>
        /// ServerCreatePortal, with the exit prop turned to exitRotation
        /// (normalized; roll and pitch kept) instead of to the yaw of
        /// createInfo.forward. Arrivals still face forward; an exit whose
        /// forward points steeply down (y &lt; -0.7) hangs where it is put. Clients
        /// see the rotation on the exit's spawn. False when the native library
        /// lacks CapabilityServerPortalExitRotation, or the portal or the
        /// rotation (zero or non-finite) is refused.
        /// </summary>
        public bool ServerCreatePortalWithExitRotation(
            KernelServerPortalCreateInfo createInfo,
            KernelQuat exitRotation,
            out uint netId,
            out uint exitNetId)
        {
            ThrowIfDisposed();
            netId = 0;
            exitNetId = 0;
            if ((KernelAbi.GetInfo().capability_flags & KernelConstants.CapabilityServerPortalExitRotation) == 0UL)
            {
                return false;
            }
            createInfo.struct_size = KernelServerPortalCreateInfo.StructSize;
            return KernelNative.Kernel_ServerCreatePortalWithExitRotation(
                handle, ref createInfo, ref exitRotation, out netId, out exitNetId);
        }

        /// <summary>
        /// While blocked, no portal takes this actor; cleared, it goes through on
        /// the next tick if it still stands in a portal's gate. Actors only.
        /// False when the native library lacks CapabilityServerPortals.
        /// </summary>
        public bool ServerSetEntityPortalBlocked(uint netId, bool blocked)
        {
            ThrowIfDisposed();
            if ((KernelAbi.GetInfo().capability_flags & KernelConstants.CapabilityServerPortals) == 0UL)
            {
                return false;
            }
            return KernelNative.Kernel_ServerSetEntityPortalBlocked(handle, netId, blocked ? 1U : 0U);
        }

        /// <summary>
        /// Puts statusEffectId on netId now, as an action graph's apply_status
        /// would, with the entity as its own source: on_apply runs, it
        /// replicates, and it expires (running on_expire) like any other.
        /// durationTicks replaces the template's duration; zero keeps it. False
        /// for an unknown entity or status, an untargetable entity, outside
        /// server modes, or when the native library lacks
        /// CapabilityServerApplyStatusEffect.
        /// </summary>
        public bool ServerApplyStatusEffect(uint netId, uint statusEffectId, uint durationTicks = 0U)
        {
            ThrowIfDisposed();
            if ((KernelAbi.GetInfo().capability_flags & KernelConstants.CapabilityServerApplyStatusEffect) == 0UL)
            {
                return false;
            }
            return KernelNative.Kernel_ServerApplyStatusEffect(handle, netId, statusEffectId, durationTicks);
        }

        /// <summary>
        /// Ends every instance of statusEffectId on netId now, as an action
        /// graph's remove_status would (each runs its on_expire). True when the
        /// entity and status template are known, whether or not the status was
        /// on. False otherwise, outside server modes, or when the native
        /// library lacks CapabilityServerRemoveStatusEffect.
        /// </summary>
        public bool ServerRemoveStatusEffect(uint netId, uint statusEffectId)
        {
            ThrowIfDisposed();
            if ((KernelAbi.GetInfo().capability_flags & KernelConstants.CapabilityServerRemoveStatusEffect) == 0UL)
            {
                return false;
            }
            return KernelNative.Kernel_ServerRemoveStatusEffect(handle, netId, statusEffectId);
        }

        /// <summary>
        /// Seats one agent on another (ABI 118) until the mount is staggered,
        /// slips, dies or is gone; the rider is then set down beside it and
        /// stays down for thrownRecoveryTicks (at most
        /// KernelConstants.MaxKnockdownRecoveryTicks). While it rides, its
        /// carrier_entity_id is the mount. False when either cannot take part
        /// (a player, the dead, a mount without a seat, one already riding or
        /// ridden), or outside server modes.
        /// </summary>
        public bool ServerMountEntity(uint riderNetId, uint mountNetId, uint thrownRecoveryTicks = 0U)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerMountEntity(handle, riderNetId, mountNetId, thrownRecoveryTicks);
        }

        public bool ServerCreateInventoryContainer(
            uint ownerEntityId,
            uint slotCapacity,
            out ulong containerId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerCreateInventoryContainer(
                handle,
                ownerEntityId,
                slotCapacity,
                out containerId);
        }

        /// <summary>
        /// Terminates every item in the container and leaves it empty.
        /// </summary>
        public bool ServerClearInventoryContainer(ulong containerId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerClearInventoryContainer(handle, containerId);
        }

        /// <summary>
        /// Creates <paramref name="ownerEntityId"/>'s weapon container
        /// (ABI 101): MaxWeaponSlots slots, one of each weapon; from then on its
        /// loadout is what the container holds.
        /// </summary>
        public bool ServerCreateWeaponContainer(uint ownerEntityId, out ulong containerId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerCreateWeaponContainer(
                handle, ownerEntityId, out containerId);
        }

        /// <summary>
        /// Creates a camp's stock container (ABI 101): weapons and items in
        /// any slot, sent only to those inside the owner, gone with it.
        /// </summary>
        public bool ServerCreateStockContainer(
            uint ownerEntityId,
            uint slotCapacity,
            out ulong containerId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerCreateStockContainer(
                handle, ownerEntityId, slotCapacity, out containerId);
        }

        /// <summary>Sets a live item's drop tag (a KernelConstants.DropTag*).</summary>
        public bool ServerSetItemDropTag(ulong itemInstanceId, byte dropTag)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetItemDropTag(handle, itemInstanceId, dropTag);
        }

        /// <summary>Terminates the container's untagged items; tagged ones stay.</summary>
        public bool ServerClearUntaggedItems(ulong containerId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerClearUntaggedItems(handle, containerId);
        }

        /// <summary>
        /// Puts an inventory item on the ground under <paramref name="position"/>
        /// as itself: id, portable state and drop tag kept.
        /// </summary>
        public bool ServerDropInventoryItem(
            ulong itemInstanceId,
            KernelVec3 position,
            out uint propEntityId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerDropInventoryItem(
                handle, itemInstanceId, ref position, out propEntityId);
        }

        /// <summary>
        /// Drops every tagged item the owner holds on a 1 m ring round
        /// <paramref name="position"/>, or round the owner when it is null
        /// (where it went in, if it is inside a building).
        /// </summary>
        public bool ServerDropTaggedItems(
            uint ownerEntityId,
            KernelVec3? position,
            out uint droppedCount)
        {
            ThrowIfDisposed();
            if (position.HasValue)
            {
                KernelVec3 at = position.Value;
                return KernelNative.Kernel_ServerDropTaggedItemsAt(
                    handle, ownerEntityId, ref at, out droppedCount);
            }
            return KernelNative.Kernel_ServerDropTaggedItemsAroundOwner(
                handle, ownerEntityId, IntPtr.Zero, out droppedCount);
        }

        /// <summary>
        /// Sends a game message from the local player to game_server (ABI 101,
        /// <see cref="KernelConstants.CapabilityGameMessages"/>). False before
        /// the client is welcomed, on a dedicated server, or for a body over
        /// <see cref="KernelConstants.MaxGameMessageBytes"/>.
        /// </summary>
        public bool SendGameMessage(uint messageType, byte[] payload, int payloadSize)
        {
            ThrowIfDisposed();
            if (payloadSize < 0 || (payload == null && payloadSize != 0) ||
                (payload != null && payloadSize > payload.Length))
            {
                return false;
            }
            return KernelNative.Kernel_SendGameMessage(
                handle, messageType, payload, (uint)payloadSize);
        }

        /// <summary>Drains what game_server sent the local player.</summary>
        public uint PollGameMessages(KernelGameMessage[] messages)
        {
            ThrowIfDisposed();
            if (messages == null || messages.Length == 0)
            {
                return 0;
            }
            PrepareGameMessages(messages);
            return KernelNative.Kernel_PollGameMessages(
                handle, messages, (uint)messages.Length);
        }

        /// <summary>Sends a game message to one peer (a listen host's own included).</summary>
        public bool ServerSendGameMessage(
            uint peer,
            uint messageType,
            byte[] payload,
            int payloadSize)
        {
            ThrowIfDisposed();
            if (payloadSize < 0 || (payload == null && payloadSize != 0) ||
                (payload != null && payloadSize > payload.Length))
            {
                return false;
            }
            return KernelNative.Kernel_ServerSendGameMessage(
                handle, peer, messageType, payload, (uint)payloadSize);
        }

        /// <summary>Drains what clients sent game_server, oldest first.</summary>
        public uint ServerPollGameMessages(KernelGameMessage[] messages)
        {
            ThrowIfDisposed();
            if (messages == null || messages.Length == 0)
            {
                return 0;
            }
            PrepareGameMessages(messages);
            return KernelNative.Kernel_ServerPollGameMessages(
                handle, messages, (uint)messages.Length);
        }

        public bool ServerCreateInventoryItem(
            uint itemTemplateId,
            uint quantity,
            ulong containerId,
            out ulong itemInstanceId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerCreateInventoryItem(
                handle,
                itemTemplateId,
                quantity,
                containerId,
                out itemInstanceId);
        }

        public bool ServerCreateWorldItem(
            uint itemTemplateId,
            uint quantity,
            KernelVec3 position,
            out ulong itemInstanceId,
            out uint propEntityId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerCreateWorldItem(
                handle,
                itemTemplateId,
                quantity,
                ref position,
                out itemInstanceId,
                out propEntityId);
        }

        public bool ServerSubmitGameplayRequest(KernelGameplayRequest request)
        {
            ThrowIfDisposed();
            request.struct_size = KernelGameplayRequest.StructSize;
            return KernelNative.Kernel_ServerSubmitGameplayRequest(handle, ref request);
        }

        public bool SubmitGameplayRequest(KernelGameplayRequest request)
        {
            ThrowIfDisposed();
            request.struct_size = KernelGameplayRequest.StructSize;
            return KernelNative.Kernel_SubmitGameplayRequest(handle, ref request);
        }

        public bool TryGetItemInstance(
            ulong itemInstanceId,
            out KernelItemInstanceView view)
        {
            ThrowIfDisposed();
            view = new KernelItemInstanceView
            {
                struct_size = KernelItemInstanceView.StructSize,
                portable_state_fields = new KernelPortableStateFieldDefinition[
                    KernelConstants.MaxPortableStateFields],
            };
            return KernelNative.Kernel_GetItemInstance(handle, itemInstanceId, ref view);
        }

        public bool TryGetInventoryContainer(
            ulong containerId,
            out KernelInventoryContainerView view)
        {
            ThrowIfDisposed();
            view = new KernelInventoryContainerView
            {
                struct_size = KernelInventoryContainerView.StructSize,
            };
            return KernelNative.Kernel_GetInventoryContainer(handle, containerId, ref view);
        }

        public uint CopyOwnedInventoryContainers(
            uint ownerEntityId,
            KernelInventoryContainerView[] containers)
        {
            ThrowIfDisposed();
            if (containers == null || containers.Length == 0)
            {
                return 0;
            }
            return KernelNative.Kernel_CopyOwnedInventoryContainers(
                handle,
                ownerEntityId,
                containers,
                (uint)containers.Length);
        }

        public uint CopyInventorySlots(ulong containerId, KernelItemInstanceView[] items)
        {
            ThrowIfDisposed();
            if (items == null || items.Length == 0)
            {
                return 0;
            }
            PrepareItemInstanceViews(items);
            return KernelNative.Kernel_CopyInventorySlots(
                handle,
                containerId,
                items,
                (uint)items.Length);
        }

        public uint PollGameplayRequestOutcomes(KernelGameplayRequestOutcome[] outcomes)
        {
            ThrowIfDisposed();
            if (outcomes == null || outcomes.Length == 0)
            {
                return 0;
            }
            return KernelNative.Kernel_PollGameplayRequestOutcomes(
                handle,
                outcomes,
                (uint)outcomes.Length);
        }

        public uint PollInventoryDeltas(ulong containerId, KernelInventoryDelta[] deltas)
        {
            ThrowIfDisposed();
            if (deltas == null || deltas.Length == 0)
            {
                return 0;
            }
            PrepareInventoryDeltas(deltas);
            return KernelNative.Kernel_PollInventoryDeltas(
                handle,
                containerId,
                deltas,
                (uint)deltas.Length);
        }

        public bool ServerDestroyEntity(uint netId, KernelDespawnReason reason)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerDestroyEntity(handle, netId, (uint)reason);
        }

        public bool ServerSetEntityTransform(
            uint netId,
            KernelVec3 position,
            KernelQuat rotation)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetEntityTransform(
                handle,
                netId,
                ref position,
                ref rotation);
        }

        public bool ServerSetEntityVelocity(uint netId, KernelVec3 velocity)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetEntityVelocity(handle, netId, ref velocity);
        }

        public bool ServerSetEntityState(
            uint netId,
            ushort animationState,
            uint visualFlags)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetEntityState(
                handle,
                netId,
                animationState,
                visualFlags);
        }

        public bool ServerSetEntityHealth(uint netId, ushort hp)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetEntityHealth(handle, netId, hp);
        }

        /// <summary>
        /// Brings a dead entity back in one call; false, and nothing changed,
        /// if it is alive. Loadout (ammo, weapons, inventory) is the caller's.
        /// </summary>
        public bool ServerReviveEntity(KernelServerReviveInfo info)
        {
            ThrowIfDisposed();
            info.struct_size = KernelServerReviveInfo.StructSize;
            return KernelNative.Kernel_ServerReviveEntity(handle, ref info);
        }

        /// <summary>Sends the local player's order to game_server for validation.</summary>
        public bool SubmitAgentCommand(KernelAgentCommand command)
        {
            ThrowIfDisposed();
            command.struct_size = KernelAgentCommand.StructSize;
            return KernelNative.Kernel_SubmitAgentCommand(handle, ref command);
        }

        /// <summary>Drains answers to the local player's orders.</summary>
        public uint PollAgentCommandOutcomes(KernelAgentCommandOutcome[] outcomes)
        {
            ThrowIfDisposed();
            if (outcomes == null || outcomes.Length == 0)
            {
                return 0;
            }
            for (int index = 0; index < outcomes.Length; ++index)
            {
                outcomes[index].struct_size = KernelAgentCommandOutcome.StructSize;
            }
            return KernelNative.Kernel_PollAgentCommandOutcomes(
                handle, outcomes, (uint)outcomes.Length);
        }

        /// <summary>Drains player orders with authenticated requester identities.</summary>
        public uint ServerPollAgentCommands(KernelAgentCommand[] commands)
        {
            ThrowIfDisposed();
            if (commands == null || commands.Length == 0)
            {
                return 0;
            }
            for (int index = 0; index < commands.Length; ++index)
            {
                commands[index].struct_size = KernelAgentCommand.StructSize;
            }
            return KernelNative.Kernel_ServerPollAgentCommands(
                handle, commands, (uint)commands.Length);
        }

        /// <summary>Sends an answer to the welcomed session named by requester_peer.</summary>
        public bool ServerSendAgentCommandOutcome(KernelAgentCommandOutcome outcome)
        {
            ThrowIfDisposed();
            outcome.struct_size = KernelAgentCommandOutcome.StructSize;
            return KernelNative.Kernel_ServerSendAgentCommandOutcome(handle, ref outcome);
        }

        /// <summary>
        /// Copies the latest update's server hits without draining them. Returns the total
        /// available count, which may exceed the buffer length; null queries the count.
        /// </summary>
        public uint ServerQueryDamageRecords(KernelDamageRecord[] records)
        {
            ThrowIfDisposed();
            if (records != null)
            {
                for (int index = 0; index < records.Length; ++index)
                {
                    records[index].struct_size = KernelDamageRecord.StructSize;
                }
            }
            return KernelNative.Kernel_ServerQueryDamageRecords(
                handle, records, (uint)(records == null ? 0 : records.Length));
        }

        /// <summary>
        /// Sets the server kill floor from the next tick; rejects non-finite heights.
        /// The setting survives restarting the same kernel.
        /// </summary>
        public bool ServerSetFallDeathHeight(float heightMeters)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetFallDeathHeight(handle, heightMeters);
        }

        /// <summary>
        /// Sets the movement collision layers for an entity. Zero restores the engine default.
        /// </summary>
        public bool ServerSetEntityMovementCollisionMask(uint netId, uint movementCollisionMask)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetEntityMovementCollisionMask(
                handle,
                netId,
                movementCollisionMask);
        }

        public bool ServerSubmitEntityInput(uint netId, KernelPlayerInput input)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSubmitEntityInput(handle, netId, ref input);
        }

        public bool ServerGetEntityState(uint netId, out KernelServerEntityState state)
        {
            ThrowIfDisposed();
            state = new KernelServerEntityState
            {
                struct_size = KernelServerEntityState.StructSize,
            };
            return KernelNative.Kernel_ServerGetEntityState(handle, netId, ref state);
        }

        public bool ServerSetEntityCombatState(
            uint netId,
            KernelCombatStateDefinition combatState)
        {
            ThrowIfDisposed();
            PrepareCombatState(ref combatState);
            return KernelNative.Kernel_ServerSetEntityCombatState(
                handle,
                netId,
                ref combatState);
        }

        public bool ServerSetEntityActorTemplate(uint netId, uint actorTemplateId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerSetEntityActorTemplate(
                handle,
                netId,
                actorTemplateId);
        }

        public bool ServerSetEntityVisionConfig(
            uint netId,
            KernelAgentVisionConfig visionConfig)
        {
            ThrowIfDisposed();
            if (visionConfig.struct_size == 0)
            {
                visionConfig.struct_size = KernelAgentVisionConfig.StructSize;
            }
            return KernelNative.Kernel_ServerSetEntityVisionConfig(
                handle,
                netId,
                ref visionConfig);
        }

        public bool ServerClearEntityVisionConfig(uint netId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerClearEntityVisionConfig(handle, netId);
        }

        public bool ServerSetEntityWeaponMechanics(
            uint netId,
            KernelWeaponMechanicsDefinition weaponMechanics)
        {
            ThrowIfDisposed();
            PrepareWeaponMechanics(ref weaponMechanics);
            return KernelNative.Kernel_ServerSetEntityWeaponMechanics(
                handle,
                netId,
                ref weaponMechanics);
        }

        public bool ServerClearEntityWeaponMechanics(uint netId, byte weaponId)
        {
            ThrowIfDisposed();
            return KernelNative.Kernel_ServerClearEntityWeaponMechanics(
                handle,
                netId,
                weaponId);
        }

        public bool ServerGetEntityWeaponMechanics(
            uint netId,
            byte weaponId,
            out KernelWeaponMechanicsDefinition weaponMechanics)
        {
            ThrowIfDisposed();
            weaponMechanics = new KernelWeaponMechanicsDefinition
            {
                struct_size = KernelWeaponMechanicsDefinition.StructSize,
            };
            return KernelNative.Kernel_ServerGetEntityWeaponMechanics(
                handle,
                netId,
                weaponId,
                ref weaponMechanics);
        }

        public bool TryGetPortalDefinition(
            uint entityTemplateId, out KernelPortalDefinition definition)
        {
            ThrowIfDisposed();
            definition = new KernelPortalDefinition
            {
                struct_size = KernelPortalDefinition.StructSize,
            };
            return KernelNative.Kernel_GetPortalDefinition(handle, entityTemplateId, ref definition);
        }

        public bool TryGetCatalogWeaponDefinition(
            byte weaponId, out KernelWeaponMechanicsDefinition definition)
        {
            ThrowIfDisposed();
            definition = new KernelWeaponMechanicsDefinition();
            PrepareWeaponMechanics(ref definition);
            return KernelNative.Kernel_GetCatalogWeaponDefinition(handle, weaponId, ref definition);
        }

        /// <summary>Queries presentation targets on this client's view; authority decides damage.</summary>
        public bool ClientQueryLockTargets(
            byte weaponId, KernelVec3 origin, KernelVec3 aim,
            uint actionInstanceId, ushort commitIndex, out KernelLockSelection selection)
        {
            ThrowIfDisposed();
            selection = new KernelLockSelection();
            PrepareLockSelection(ref selection);
            return KernelNative.Kernel_ClientQueryLockTargets(
                handle, weaponId, origin, aim, actionInstanceId, commitIndex, ref selection);
        }

        /// <summary>Drains remote lock-instant commits resolved against the client's render view.</summary>
        public uint PollLockStrikeEvents(KernelLockStrikeEvent[] events)
        {
            ThrowIfDisposed();
            if (events == null || events.Length == 0)
            {
                return 0;
            }
            for (int index = 0; index < events.Length; ++index)
            {
                events[index].struct_size = KernelLockStrikeEvent.StructSize;
                PrepareLockSelection(ref events[index].selection);
            }
            return KernelNative.Kernel_PollLockStrikeEvents(handle, events, (uint)events.Length);
        }

        /// <summary>Lists authoritative lock missiles until one second after arrival; does not drain.</summary>
        public uint GetLockMissiles(KernelLockMissileView[] missiles)
        {
            ThrowIfDisposed();
            if (missiles == null || missiles.Length == 0)
            {
                return 0;
            }
            for (int index = 0; index < missiles.Length; ++index)
            {
                missiles[index].struct_size = KernelLockMissileView.StructSize;
            }
            return KernelNative.Kernel_GetLockMissiles(handle, missiles, (uint)missiles.Length);
        }

        private static void PrepareLockSelection(ref KernelLockSelection selection)
        {
            selection.struct_size = KernelLockSelection.StructSize;
            if (selection.target_net_ids == null ||
                selection.target_net_ids.Length != KernelConstants.MaxLockArcs)
            {
                selection.target_net_ids = new uint[KernelConstants.MaxLockArcs];
            }
            if (selection.arc_ends == null || selection.arc_ends.Length != KernelConstants.MaxLockArcs)
            {
                selection.arc_ends = new KernelVec3[KernelConstants.MaxLockArcs];
            }
        }

        public bool ServerGetHomingState(uint netId, out KernelHomingState state)
        {
            ThrowIfDisposed();
            state = new KernelHomingState
            {
                struct_size = KernelHomingState.StructSize,
            };
            return KernelNative.Kernel_ServerGetHomingState(handle, netId, ref state);
        }

        public static bool ServerValidateMechanicsConfig(
            KernelWeaponMechanicsDefinition weaponMechanics)
        {
            PrepareWeaponMechanics(ref weaponMechanics);
            return KernelNative.Kernel_ServerValidateMechanicsConfig(ref weaponMechanics);
        }

        public uint ServerQueryEntities(
            KernelEntityType entityTypeFilter,
            KernelServerEntityState[] states)
        {
            ThrowIfDisposed();
            if (states == null || states.Length == 0)
            {
                return 0;
            }

            return KernelNative.Kernel_ServerQueryEntities(
                handle,
                (ushort)entityTypeFilter,
                states,
                (uint)states.Length);
        }

        private static void PrepareCombatState(ref KernelCombatStateDefinition combatState)
        {
            combatState.struct_size = KernelCombatStateDefinition.StructSize;
            if (combatState.weapon_ids == null ||
                combatState.weapon_ids.Length != KernelConstants.MaxWeaponSlots)
            {
                combatState.weapon_ids = new uint[KernelConstants.MaxWeaponSlots];
            }
            if (combatState.ammo == null ||
                combatState.ammo.Length != KernelConstants.MaxWeaponSlots)
            {
                combatState.ammo = new ushort[KernelConstants.MaxWeaponSlots];
            }
            if (combatState.reserve_magazines == null ||
                combatState.reserve_magazines.Length != KernelConstants.MaxWeaponSlots)
            {
                combatState.reserve_magazines = new ushort[KernelConstants.MaxWeaponSlots];
            }
        }

        private static void PrepareWeaponMechanics(
            ref KernelWeaponMechanicsDefinition weaponMechanics)
        {
            weaponMechanics.struct_size = KernelWeaponMechanicsDefinition.StructSize;
        }

        private static void PrepareProjectileMechanics(
            ref KernelProjectileMechanicsDefinition projectileMechanics)
        {
            if (projectileMechanics.struct_size == 0)
            {
                projectileMechanics.struct_size = KernelProjectileMechanicsDefinition.StructSize;
            }
            if (projectileMechanics.motion_model == (byte)KernelProjectileMotionModel.Homing &&
                projectileMechanics.homing.struct_size == 0)
            {
                projectileMechanics.homing.struct_size = KernelHomingMechanicsDefinition.StructSize;
            }
            if (projectileMechanics.projectile_type == (byte)KernelProjectileType.AreaEffect &&
                projectileMechanics.area_effect.struct_size == 0)
            {
                projectileMechanics.area_effect.struct_size =
                    KernelAreaEffectMechanicsDefinition.StructSize;
            }
            if (projectileMechanics.projectile_type == (byte)KernelProjectileType.Beam &&
                projectileMechanics.beam.struct_size == 0)
            {
                projectileMechanics.beam.struct_size = KernelBeamMechanicsDefinition.StructSize;
            }
            PrepareOptionalActionTriggerStorage(
                ref projectileMechanics.projectile_impact_trigger);
            PrepareOptionalActionTriggerStorage(ref projectileMechanics.expired_trigger);
        }

        private static void PrepareOptionalActionTriggerStorage(
            ref KernelActionTriggerDefinition trigger)
        {
            if (trigger.struct_size != 0 || trigger.action_type != 0 ||
                trigger.action_count != 0)
            {
                PrepareActionTrigger(ref trigger);
                return;
            }
            if (trigger.actions == null ||
                trigger.actions.Length != KernelConstants.MaxActionGraphActions)
            {
                trigger.actions =
                    new KernelActionDefinition[KernelConstants.MaxActionGraphActions];
            }
        }

        private static void PrepareActionTrigger(ref KernelActionTriggerDefinition trigger)
        {
            if (trigger.struct_size == 0)
            {
                trigger.struct_size = KernelActionTriggerDefinition.StructSize;
            }
            if (trigger.actions == null ||
                trigger.actions.Length != KernelConstants.MaxActionGraphActions)
            {
                trigger.actions = new KernelActionDefinition[
                    KernelConstants.MaxActionGraphActions];
            }
        }

        private static void PrepareItemInstanceViews(KernelItemInstanceView[] views)
        {
            for (int index = 0; index < views.Length; ++index)
            {
                views[index].struct_size = KernelItemInstanceView.StructSize;
                if (views[index].portable_state_fields == null ||
                    views[index].portable_state_fields.Length !=
                        KernelConstants.MaxPortableStateFields)
                {
                    views[index].portable_state_fields =
                        new KernelPortableStateFieldDefinition[
                            KernelConstants.MaxPortableStateFields];
                }
            }
        }

        private static void PrepareGameMessages(KernelGameMessage[] messages)
        {
            for (int index = 0; index < messages.Length; ++index)
            {
                messages[index].struct_size = KernelGameMessage.StructSize;
                if (messages[index].payload == null ||
                    messages[index].payload.Length != KernelConstants.MaxGameMessageBytes)
                {
                    messages[index].payload = new byte[KernelConstants.MaxGameMessageBytes];
                }
            }
        }

        private static void PrepareInventoryDeltas(KernelInventoryDelta[] deltas)
        {
            for (int index = 0; index < deltas.Length; ++index)
            {
                deltas[index].struct_size = KernelInventoryDelta.StructSize;
                deltas[index].item.struct_size = KernelItemInstanceView.StructSize;
                if (deltas[index].item.portable_state_fields == null ||
                    deltas[index].item.portable_state_fields.Length !=
                        KernelConstants.MaxPortableStateFields)
                {
                    deltas[index].item.portable_state_fields =
                        new KernelPortableStateFieldDefinition[
                            KernelConstants.MaxPortableStateFields];
                }
            }
        }

        private static bool LoadGameplayCatalog(IntPtr kernel, KernelGameplayCatalog catalog)
        {
            KernelActorTemplateDefinition[] actorTemplates =
                catalog.ActorTemplates ?? new KernelActorTemplateDefinition[0];
            KernelProjectileTemplateDefinition[] projectileTemplates =
                catalog.ProjectileTemplates ?? new KernelProjectileTemplateDefinition[0];
            KernelColliderTemplateDefinition[] colliderTemplates =
                catalog.ColliderTemplates ?? new KernelColliderTemplateDefinition[0];
            KernelColliderBindingDefinition[] colliderBindings =
                catalog.ColliderBindings ?? new KernelColliderBindingDefinition[0];
            KernelEntityTemplateDefinition[] entityTemplates =
                catalog.EntityTemplates ?? new KernelEntityTemplateDefinition[0];
            KernelActionTemplateDefinition[] actionTemplates =
                catalog.ActionTemplates ?? new KernelActionTemplateDefinition[0];
            KernelItemTemplateDefinition[] itemTemplates =
                catalog.ItemTemplates ?? new KernelItemTemplateDefinition[0];
            KernelPropPopulationRuleDefinition[] propPopulationRules =
                catalog.PropPopulationRules ?? new KernelPropPopulationRuleDefinition[0];
            KernelSkeletonAssetDefinition[] skeletonAssets =
                catalog.SkeletonAssets ?? new KernelSkeletonAssetDefinition[0];

            KernelWeaponMechanicsDefinition[] weaponDefinitions =
                catalog.WeaponDefinitions ?? new KernelWeaponMechanicsDefinition[0];
            for (int index = 0; index < weaponDefinitions.Length; ++index)
            {
                PrepareWeaponMechanics(ref weaponDefinitions[index]);
            }

            PrepareActorTemplates(actorTemplates);
            PrepareProjectileTemplates(projectileTemplates);
            PrepareColliderTemplates(colliderTemplates);
            PrepareColliderBindings(colliderBindings);
            PrepareEntityTemplates(entityTemplates);
            PrepareActionTemplates(actionTemplates);
            PrepareItemTemplates(itemTemplates);
            PreparePropPopulationRules(propPopulationRules);
            PrepareSkeletonAssets(skeletonAssets);

            GCHandle actorTemplatesHandle = PinArray(actorTemplates, out IntPtr actorTemplatesPtr);
            IntPtr projectileTemplatesPtr = MarshalArray(projectileTemplates);
            GCHandle colliderTemplatesHandle = PinArray(colliderTemplates, out IntPtr colliderTemplatesPtr);
            GCHandle colliderBindingsHandle = PinArray(colliderBindings, out IntPtr colliderBindingsPtr);
            IntPtr entityTemplatesPtr = MarshalArray(entityTemplates);
            IntPtr weaponDefinitionsPtr = MarshalArray(weaponDefinitions);
            GCHandle actionTemplatesHandle = PinArray(actionTemplates, out IntPtr actionTemplatesPtr);
            IntPtr itemTemplatesPtr = MarshalArray(itemTemplates);
            GCHandle propPopulationRulesHandle =
                PinArray(propPopulationRules, out IntPtr propPopulationRulesPtr);
            GCHandle skeletonAssetsHandle =
                PinArray(skeletonAssets, out IntPtr skeletonAssetsPtr);
            try
            {
                var nativeCatalog = new KernelGameplayCatalogDefinition
                {
                    struct_size = KernelGameplayCatalogDefinition.StructSize,
                    catalog_version = catalog.CatalogVersion,
                    catalog_hash = catalog.CatalogHash,
                    actor_templates = actorTemplatesPtr,
                    actor_template_count = (uint)actorTemplates.Length,
                    projectile_templates = projectileTemplatesPtr,
                    projectile_template_count = (uint)projectileTemplates.Length,
                    collider_templates = colliderTemplatesPtr,
                    collider_template_count = (uint)colliderTemplates.Length,
                    collider_bindings = colliderBindingsPtr,
                    collider_binding_count = (uint)colliderBindings.Length,
                    entity_templates = entityTemplatesPtr,
                    entity_template_count = (uint)entityTemplates.Length,
                    action_templates = actionTemplatesPtr,
                    action_template_count = (uint)actionTemplates.Length,
                    item_templates = itemTemplatesPtr,
                    item_template_count = (uint)itemTemplates.Length,
                    prop_population_rules = propPopulationRulesPtr,
                    prop_population_rule_count = (uint)propPopulationRules.Length,
                    skeleton_assets = skeletonAssetsPtr,
                    skeleton_asset_count = (uint)skeletonAssets.Length,
                    weapon_definitions = weaponDefinitionsPtr,
                    weapon_definition_count = (uint)weaponDefinitions.Length,
                };
                return KernelNative.Kernel_LoadGameplayCatalog(
                    kernel,
                    ref nativeCatalog,
                    IntPtr.Zero);
            }
            finally
            {
                FreeIfAllocated(actorTemplatesHandle);
                FreeMarshaledArray<KernelProjectileTemplateDefinition>(
                    projectileTemplatesPtr,
                    projectileTemplates.Length);
                FreeIfAllocated(colliderTemplatesHandle);
                FreeIfAllocated(colliderBindingsHandle);
                FreeMarshaledArray<KernelEntityTemplateDefinition>(
                    entityTemplatesPtr,
                    entityTemplates.Length);
                FreeIfAllocated(actionTemplatesHandle);
                FreeMarshaledArray<KernelItemTemplateDefinition>(
                    itemTemplatesPtr,
                    itemTemplates.Length);
                FreeIfAllocated(propPopulationRulesHandle);
                FreeIfAllocated(skeletonAssetsHandle);
                FreeMarshaledArray<KernelWeaponMechanicsDefinition>(
                    weaponDefinitionsPtr, weaponDefinitions.Length);
            }
        }

        private static void PrepareActorTemplates(
            KernelActorTemplateDefinition[] templates)
        {
            for (int index = 0; index < templates.Length; ++index)
            {
                if (templates[index].struct_size == 0)
                {
                    templates[index].struct_size = KernelActorTemplateDefinition.StructSize;
                }
                if (templates[index].vision.struct_size == 0)
                {
                    templates[index].vision.struct_size = KernelAgentVisionConfig.StructSize;
                }
            }
        }

        private static void PrepareProjectileTemplates(
            KernelProjectileTemplateDefinition[] templates)
        {
            for (int index = 0; index < templates.Length; ++index)
            {
                if (templates[index].struct_size == 0)
                {
                    templates[index].struct_size = KernelProjectileTemplateDefinition.StructSize;
                }
                PrepareProjectileMechanics(ref templates[index].mechanics);
            }
        }

        private static void PrepareEntityTemplates(KernelEntityTemplateDefinition[] templates)
        {
            for (int index = 0; index < templates.Length; ++index)
            {
                if (templates[index].struct_size == 0)
                {
                    templates[index].struct_size = KernelEntityTemplateDefinition.StructSize;
                }
                PrepareCombatState(ref templates[index].combat);
                if (templates[index].vision.struct_size == 0)
                {
                    templates[index].vision.struct_size = KernelAgentVisionConfig.StructSize;
                }
                if (templates[index].ai.struct_size == 0)
                {
                    templates[index].ai.struct_size = KernelEntityAiDefinition.StructSize;
                }
                if (templates[index].movement.struct_size == 0)
                {
                    templates[index].movement.struct_size = KernelMovementDefinition.StructSize;
                }
                if (templates[index].body_boxes == null ||
                    templates[index].body_boxes.Length != KernelConstants.MaxBodyBoxes)
                {
                    Array.Resize(ref templates[index].body_boxes, KernelConstants.MaxBodyBoxes);
                }
                PrepareSkeletonBinding(ref templates[index].skeleton);
                PrepareActionTrigger(ref templates[index].activated_trigger);
                PrepareActionTrigger(ref templates[index].collision_trigger);
                PrepareActionTrigger(ref templates[index].health_depleted_trigger);
                PrepareActionTrigger(ref templates[index].destroy_entity_trigger);
                // A sized volume trigger is an authored one: the kernel then
                // requires a prop with a trigger collider and mask, so sizing
                // these unasked rejected every other entity template.
                PrepareOptionalActionTriggerStorage(ref templates[index].enter_trigger);
                PrepareOptionalActionTriggerStorage(ref templates[index].overlap_trigger);
                PrepareOptionalActionTriggerStorage(ref templates[index].exit_trigger);
                if (templates[index].prop.struct_size == 0)
                {
                    templates[index].prop.struct_size = KernelPropDefinition.StructSize;
                }
                if (templates[index].prop.interaction.struct_size == 0)
                {
                    templates[index].prop.interaction.struct_size =
                        KernelPropInteractionDefinition.StructSize;
                }
            }
        }

        private static void PrepareItemTemplates(KernelItemTemplateDefinition[] templates)
        {
            for (int index = 0; index < templates.Length; ++index)
            {
                if (templates[index].struct_size == 0)
                {
                    templates[index].struct_size = KernelItemTemplateDefinition.StructSize;
                }
                if (templates[index].throw_policy.struct_size == 0)
                {
                    templates[index].throw_policy.struct_size =
                        KernelItemThrowDefinition.StructSize;
                }
                if (templates[index].use_policy.struct_size == 0)
                {
                    templates[index].use_policy.struct_size =
                        KernelItemUseDefinition.StructSize;
                }
                if (templates[index].portable_state_fields == null ||
                    templates[index].portable_state_fields.Length !=
                        KernelConstants.MaxPortableStateFields)
                {
                    templates[index].portable_state_fields =
                        new KernelPortableStateFieldDefinition[
                            KernelConstants.MaxPortableStateFields];
                }
                PrepareActionTrigger(ref templates[index].item_used_trigger);
            }
        }

        private static void PreparePropPopulationRules(
            KernelPropPopulationRuleDefinition[] rules)
        {
            for (int index = 0; index < rules.Length; ++index)
            {
                if (rules[index].struct_size == 0)
                {
                    rules[index].struct_size =
                        KernelPropPopulationRuleDefinition.StructSize;
                }
            }
        }

        private static void PrepareSkeletonAssets(
            KernelSkeletonAssetDefinition[] assets)
        {
            for (int index = 0; index < assets.Length; ++index)
            {
                if (assets[index].struct_size == 0)
                {
                    assets[index].struct_size = KernelSkeletonAssetDefinition.StructSize;
                }
            }
        }

        private static void PrepareSkeletonBinding(
            ref KernelSkeletonBindingDefinition binding)
        {
            if (binding.foothold_candidate_offsets == null)
            {
                binding.foothold_candidate_offsets =
                    new KernelVec2[KernelConstants.MaxFootholdCandidates];
            }
            if (binding.legs == null)
            {
                binding.legs =
                    new KernelSkeletonLegDefinition[KernelConstants.MaxSkeletonLegs];
            }
            if (binding.processing_order == null)
            {
                binding.processing_order = new uint[KernelConstants.MaxSkeletonLegs];
            }
        }

        private uint GetSkeletonRenderStatesInternal(
            SkeletonRenderStateBuffer buffer,
            bool atTime,
            ulong clientRenderTimeUs)
        {
            KernelSkeletonRenderStateResult result =
                KernelSkeletonRenderStateResult.Create();
            uint written = QuerySkeletonRenderStates(
                buffer,
                atTime,
                clientRenderTimeUs,
                ref result);
            if (result.status ==
                KernelConstants.SkeletonRenderStatusInsufficientCapacity)
            {
                buffer.EnsureCapacity(
                    result.required_state_count,
                    result.required_bone_transform_count);
                result = KernelSkeletonRenderStateResult.Create();
                written = QuerySkeletonRenderStates(
                    buffer,
                    atTime,
                    clientRenderTimeUs,
                    ref result);
            }

            buffer.Commit(result);
            return written;
        }

        private uint QuerySkeletonRenderStates(
            SkeletonRenderStateBuffer buffer,
            bool atTime,
            ulong clientRenderTimeUs,
            ref KernelSkeletonRenderStateResult result)
        {
            KernelSkeletonRenderState[] states =
                buffer.States.Length == 0 ? null : buffer.States;
            KernelBoneLocalTransform[] bones =
                buffer.BoneTransforms.Length == 0 ? null : buffer.BoneTransforms;
            return atTime
                ? KernelNative.Kernel_GetSkeletonRenderStatesAtTime(
                    handle,
                    clientRenderTimeUs,
                    states,
                    (uint)buffer.States.Length,
                    bones,
                    (uint)buffer.BoneTransforms.Length,
                    ref result)
                : KernelNative.Kernel_GetSkeletonRenderStates(
                    handle,
                    states,
                    (uint)buffer.States.Length,
                    bones,
                    (uint)buffer.BoneTransforms.Length,
                    ref result);
        }

        private static void PrepareColliderTemplates(
            KernelColliderTemplateDefinition[] templates)
        {
            for (int index = 0; index < templates.Length; ++index)
            {
                if (templates[index].struct_size == 0)
                {
                    templates[index].struct_size = KernelColliderTemplateDefinition.StructSize;
                }
            }
        }

        private static void PrepareActionTemplates(
            KernelActionTemplateDefinition[] templates)
        {
            for (int index = 0; index < templates.Length; ++index)
            {
                if (templates[index].struct_size == 0)
                {
                    templates[index].struct_size = KernelActionTemplateDefinition.StructSize;
                }
            }
        }

        private static void PrepareColliderBindings(
            KernelColliderBindingDefinition[] bindings)
        {
            for (int index = 0; index < bindings.Length; ++index)
            {
                if (bindings[index].struct_size == 0)
                {
                    bindings[index].struct_size = KernelColliderBindingDefinition.StructSize;
                }
            }
        }

        private static GCHandle PinArray<T>(T[] array, out IntPtr pointer)
            where T : struct
        {
            if (array.Length == 0)
            {
                pointer = IntPtr.Zero;
                return default(GCHandle);
            }

            GCHandle handle = GCHandle.Alloc(array, GCHandleType.Pinned);
            pointer = handle.AddrOfPinnedObject();
            return handle;
        }

        private static IntPtr MarshalArray<T>(T[] array)
            where T : struct
        {
            if (array.Length == 0)
            {
                return IntPtr.Zero;
            }

            int elementSize = Marshal.SizeOf<T>();
            IntPtr pointer = Marshal.AllocHGlobal(elementSize * array.Length);
            for (int index = 0; index < array.Length; ++index)
            {
                Marshal.StructureToPtr(
                    array[index],
                    IntPtr.Add(pointer, index * elementSize),
                    false);
            }
            return pointer;
        }

        private static void FreeMarshaledArray<T>(IntPtr pointer, int length)
            where T : struct
        {
            if (pointer == IntPtr.Zero)
            {
                return;
            }

            int elementSize = Marshal.SizeOf<T>();
            for (int index = 0; index < length; ++index)
            {
                Marshal.DestroyStructure<T>(IntPtr.Add(pointer, index * elementSize));
            }
            Marshal.FreeHGlobal(pointer);
        }

        private static void FreeIfAllocated(GCHandle handle)
        {
            if (handle.IsAllocated)
            {
                handle.Free();
            }
        }

        private void Dispose(bool disposing)
        {
            if (handle == IntPtr.Zero)
            {
                return;
            }

            KernelNative.Kernel_Destroy(handle);
            handle = IntPtr.Zero;
        }

        private void ThrowIfDisposed()
        {
            if (handle == IntPtr.Zero)
            {
                throw new ObjectDisposedException(nameof(Kernel));
            }
        }

        ~Kernel()
        {
            Dispose(false);
        }
    }

    public sealed class SkeletonRenderStateBuffer
    {
        public SkeletonRenderStateBuffer(
            int initialStateCapacity = 0,
            int initialBoneTransformCapacity = 0)
        {
            if (initialStateCapacity < 0)
            {
                throw new ArgumentOutOfRangeException(nameof(initialStateCapacity));
            }
            if (initialBoneTransformCapacity < 0)
            {
                throw new ArgumentOutOfRangeException(
                    nameof(initialBoneTransformCapacity));
            }

            States = new KernelSkeletonRenderState[initialStateCapacity];
            BoneTransforms =
                new KernelBoneLocalTransform[initialBoneTransformCapacity];
            Result = KernelSkeletonRenderStateResult.Create();
        }

        public KernelSkeletonRenderState[] States { get; private set; }
        public KernelBoneLocalTransform[] BoneTransforms { get; private set; }
        public KernelSkeletonRenderStateResult Result { get; private set; }
        public uint StateCount => Result.written_state_count;
        public uint BoneTransformCount => Result.written_bone_transform_count;

        public ArraySegment<KernelBoneLocalTransform> GetBoneTransforms(
            KernelSkeletonRenderState state)
        {
            ulong end = (ulong)state.first_bone_transform + state.bone_count;
            if (end > (ulong)Result.written_bone_transform_count)
            {
                throw new ArgumentOutOfRangeException(
                    nameof(state),
                    "Skeleton state references bone transforms outside the current result.");
            }
            return new ArraySegment<KernelBoneLocalTransform>(
                BoneTransforms,
                (int)state.first_bone_transform,
                (int)state.bone_count);
        }

        internal void EnsureCapacity(uint requiredStates, uint requiredBones)
        {
            if (requiredStates > int.MaxValue || requiredBones > int.MaxValue)
            {
                throw new InvalidOperationException(
                    "Skeleton render-state capacity exceeds managed array limits.");
            }
            if (States.Length < requiredStates)
            {
                KernelSkeletonRenderState[] states = States;
                Array.Resize(ref states, (int)requiredStates);
                States = states;
            }
            if (BoneTransforms.Length < requiredBones)
            {
                KernelBoneLocalTransform[] boneTransforms = BoneTransforms;
                Array.Resize(ref boneTransforms, (int)requiredBones);
                BoneTransforms = boneTransforms;
            }
        }

        internal void Commit(KernelSkeletonRenderStateResult result)
        {
            Result = result;
        }
    }
}
