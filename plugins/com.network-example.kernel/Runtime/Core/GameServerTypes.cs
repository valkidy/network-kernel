using System.Runtime.InteropServices;

namespace NetworkExample.Kernel
{
    public static class GameServerConstants
    {
        public const uint AbiVersion = 9;

        public const ulong CapabilityEnemyManager = 0x0000000000000001UL;
        public const ulong CapabilityEventHandling = 0x0000000000000002UL;
        public const ulong CapabilityDespawnAll = 0x0000000000000004UL;
        public const ulong CapabilityWeaponTemplateDirectory = 0x0000000000000008UL;
        public const ulong CapabilityWeaponTemplateQuery = 0x0000000000000010UL;
        public const ulong CapabilityGameplayCatalogBundle = 0x0000000000000020UL;
        // The loadout game messages below (initial camp, ui_id 2).
        public const ulong CapabilityLoadoutMessages = 0x0000000000000040UL;
        // GameServer_GetTerrainInfo / CopyTerrainHeights / CopyTerrainPlacements /
        // ReleaseTerrain: a generated terrain level's map, for the client to draw.
        // Optional: the queries check it, ValidateNativeAbi does not require it.
        public const ulong CapabilityTerrainQuery = 0x0000000000000080UL;
        // GameServer_GetStaticSceneMeshInfo / CopyStaticSceneMesh: a mesh
        // level's baked static collision scene as triangles, to draw. Optional,
        // like the terrain queries.
        public const ulong CapabilityStaticSceneMeshQuery = 0x0000000000000100UL;
        // The scene table: the SCENE_* and OPEN_UI messages below and
        // GameServerSceneTable. Optional, like the terrain queries.
        public const ulong CapabilitySceneSlots = 0x0000000000000200UL;
        // GameServer_GetSceneTerrainFeatureInfo / CopySceneTerrainFeatures:
        // a terrain level's biome and the feature under each height sample,
        // to texture it. Optional, like the terrain queries.
        public const ulong CapabilityTerrainFeatures = 0x0000000000000400UL;
        // GameServer_GetSceneTerrainCanopyInfo / CopySceneTerrainCanopyMesh /
        // CopySceneTerrainCanopyTrunks: a forest level's giantwood canopy
        // (roads, platforms and spirals as triangles; one record per trunk),
        // to draw. Optional, like the terrain queries.
        public const ulong CapabilityTerrainCanopy = 0x0000000000000800UL;
        // GameServer_GetSceneTerrainBiome / GetSceneTerrainBiomeFeature: a
        // terrain level's biome and its features by name, from the catalog
        // that composed it, so the client can key its looks by name rather
        // than by the catalog's ids. Optional, like the terrain queries.
        public const ulong CapabilityTerrainFeatureNames = 0x0000000000001000UL;
        // Terminal menus: the TERMINAL_* messages and the level exit. Optional:
        // without it no prop opens UiTerminalMenu or UiLevelExit.
        public const ulong CapabilityTerminalMenus = 0x0000000000002000UL;

        // GameServerTerrainFeatureInfo.biome.
        public const ushort TerrainBiomeNone = 0;
        public const ushort TerrainBiomeDesert = 1;
        public const ushort TerrainBiomeHighland = 2;
        public const ushort TerrainBiomeForest = 3;

        // GameServerTerrainCanopyTrunk.kind: what the trunk is for. A layer
        // spiral climbs from layer 1 to layer 2 around it, an entrance spiral
        // from the ground to layer 1; support trunks stand under roads, disc
        // trunks under a disc platform, density trunks fill the forest.
        public const byte CanopyTrunkLayerSpiral = 0;
        public const byte CanopyTrunkEntrance = 1;
        public const byte CanopyTrunkSupport = 2;
        public const byte CanopyTrunkDisc = 3;
        public const byte CanopyTrunkDensity = 4;

        // One byte per height sample (GameServerSceneTable.CopyTerrainFeatures):
        // the low seven bits are the feature the sample's zone is, the top bit
        // marks a rock outcrop's body. A map without a ground program reads
        // TerrainFeatureNone everywhere. Zones meet hard; the ground blends
        // across a border, the ids do not. Feature ids are catalog data (biome
        // templates' `features:`, 0-126, one name one id across the catalog);
        // the four below are the shipped catalog's. Draw by id through a
        // material table rather than assuming only these four
        // (docs/BIOME_FRAMEWORK_SPEC.md §7.2).
        public const byte TerrainFeaturePlain = 0;
        public const byte TerrainFeatureDunes = 1;
        public const byte TerrainFeatureRock = 2;
        public const byte TerrainFeatureRidge = 3;
        public const byte TerrainFeatureNone = 0x7F;
        public const byte TerrainFeatureMask = 0x7F;
        public const byte TerrainSampleOutcrop = 0x80;

        // KernelGameMessage.message_type values game_server sends and reads.
        // Bodies are little-endian and packed; see game_server_types.h.
        public const uint MessageLoadoutOffers = 1;   // server -> client
        public const uint MessageLoadoutSelect = 2;   // client -> server
        public const uint MessageLoadoutResult = 3;   // server -> client
        public const uint MessageSceneState = 4;      // server -> client
        public const uint MessageSceneReady = 5;      // client -> server
        public const uint MessageSceneSelect = 6;     // client -> server
        public const uint MessageSceneAbort = 7;      // client -> server
        public const uint MessageSceneRecipeChunk = 8;    // server -> client
        public const uint MessageSceneRecipeRequest = 9;  // client -> server
        public const uint MessageSceneLoadFailed = 10;    // client -> server
        public const uint MessageOpenUi = 11;         // server -> client
        // Packed whole mission state; read it with GameServerMissionState.
        public const uint MessageMissionState = 12;   // server -> client
        // Read them with GameServerTerminalMenuPart and GameServerTerminalResult.
        public const uint MessageTerminalMenu = 13;   // server -> client
        public const uint MessageTerminalSelect = 14; // client -> server
        public const uint MessageTerminalResult = 15; // server -> client

        // TERMINAL_MENU entry.kind.
        public const byte TerminalEntryItem = 0;
        public const byte TerminalEntrySquad = 1;

        // TERMINAL_SELECT.category: every enemy out of the terminal's scene.
        public const byte TerminalClear = 255;

        // TERMINAL_RESULT.result.
        public const byte TerminalOk = 0;
        public const byte TerminalMalformed = 1;
        public const byte TerminalNotATerminal = 2;
        public const byte TerminalOutOfRange = 3;  // or in another scene
        public const byte TerminalDead = 4;
        public const byte TerminalBadOption = 5;
        public const byte TerminalTooManyEnemies = 6;  // nothing was made
        public const byte TerminalFailed = 7;

        public const byte MissionPhaseNone = 0;
        public const byte MissionPhaseAltars = 1;
        public const byte MissionPhaseBoss = 2;
        public const byte MissionPhaseCountdown = 3;
        public const byte MissionPhaseExtract = 4;

        public const byte MissionObjectiveAltar = 1;
        public const byte MissionObjectiveKill = 2;

        // MISSION_STATE's first byte. Counts from 16: before it had a version
        // its first byte was the phase, 0..4.
        public const byte MissionStateVersion = 17;

        // MISSION_STATE objective.state.
        public const byte MissionObjectiveOpen = 0;
        public const byte MissionObjectiveDone = 1;
        // An activated hold, running, and with nobody alive in its circle.
        public const byte MissionObjectiveHolding = 2;
        public const byte MissionObjectiveHoldPaused = 3;
        // The boss left when its fight time limit expired; the mission continues.
        public const byte MissionObjectiveTimedOut = 4;
        // An activated altar whose guards are not all dead; they may still be
        // behind their door.
        public const byte MissionObjectiveGuards = 5;
        // An activated altar whose wait is running, whoever leaves it.
        public const byte MissionObjectiveWaiting = 6;

        // MISSION_STATE objective.flags. Marked: a reveal altar was unlocked and
        // this one is to do. Boss: the king's altar, and the king.
        public const byte MissionObjectiveFlagMarked = 0x1;
        public const byte MissionObjectiveFlagBoss = 0x2;

        // MISSION_STATE objective.function: what an altar gives.
        public const byte AltarFunctionNone = 0;
        public const byte AltarFunctionStaff = 1;
        public const byte AltarFunctionSupplies = 2;  // healing potions
        public const byte AltarFunctionReveal = 3;

        // MISSION_STATE objective.unlock: what an altar asks once activated.
        public const byte AltarUnlockInstant = 0;
        public const byte AltarUnlockHold = 1;
        public const byte AltarUnlockGuards = 2;
        // Done a while after it is activated, with nobody needed near it.
        public const byte AltarUnlockWait = 3;

        // MISSION_STATE objective.guard_kind: GuardKindId of the name a guard
        // squad's `kind` gives in the catalog. A new kind needs no new constant:
        // look an icon up by the GuardKindId of its own name.
        public const uint GuardKindNone = 0;
        public const uint GuardKindWarrior = 0x59596f09;  // "warrior"
        public const uint GuardKindMage = 0xe1a8d8c3;     // "mage"

        // 32-bit FNV-1a, as the server hashes the catalog's name (ASCII).
        public static uint GuardKindId(string name)
        {
            uint hash = 2166136261;
            foreach (char c in name)
            {
                hash = unchecked((hash ^ (byte)c) * 16777619);
            }
            return hash == 0 ? 1 : hash;
        }

        // The interface a prop's open_ui names when it means the level list.
        public const uint UiLevelSelect = 4;
        public const uint UiNetworkTerminal = 5;
        // Activates a mission objective; sends no OPEN_UI response.
        public const uint UiMissionAltar = 6;
        // A terminal with a menu of its own: answered with TERMINAL_MENU, not
        // OPEN_UI.
        public const uint UiTerminalMenu = 7;
        // Opens the level's return gate; sends no OPEN_UI response.
        public const uint UiLevelExit = 8;

        // OPEN_UI.result.
        public const byte OpenUiOk = 0;
        public const byte OpenUiNotOwner = 1;
        public const byte OpenUiBusy = 2;

        // Where a listed slot's map comes from.
        public const byte SceneSourceBundle = 0;
        public const byte SceneSourceRecipe = 1;

        // ClientPumpSceneRecipe and ClientPollSceneSlotLoad.
        public const uint SceneLoadPending = 0;
        public const uint SceneLoadReady = 1;
        public const uint SceneLoadFailed = 2;

        public const byte SceneFlowCamp = 0;
        public const byte SceneFlowLoading = 1;
        public const byte SceneFlowGateOpen = 2;
        public const byte SceneFlowReturnOpen = 3;

        // SCENE_STATE gate state (GameServerSceneGate.State). Pending: announced,
        // its portal not up yet.
        public const byte SceneGateNone = 0;
        public const byte SceneGatePending = 1;
        public const byte SceneGateOpen = 2;

        public const byte SceneOutcomeNone = 0;
        public const byte SceneOutcomeCompleted = 1;
        public const byte SceneOutcomeFailed = 2;
        public const byte SceneOutcomeLoadFailed = 3;  // the level never loaded
        public const byte SceneOutcomeAborted = 4;     // owner ended it, nobody came, or everyone left

        // Scene load flags. A pure client sets RegisterCollision; a listen host
        // does not, because its server side already added the slot.
        public const uint SceneLoadRegisterCollision = 0x1;
        public const uint SceneLoadFromRecipe = 0x2;  // use the recipe PumpSceneRecipe fetched

        // The most weapons one LOADOUT_SELECT may pick. Fewer than a player can
        // carry (KernelConstants.MaxWeaponSlots): the rest is what a level gives.
        public const int MaxLoadoutWeaponPicks = 4;

        // LOADOUT_RESULT.result.
        public const byte LoadoutResultApplied = 0;
        public const byte LoadoutResultMalformed = 1;
        public const byte LoadoutResultNotACamp = 2;
        public const byte LoadoutResultOutOfRange = 3;
        public const byte LoadoutResultTooManyPicks = 4;
        public const byte LoadoutResultBadOption = 5;
        public const byte LoadoutResultDead = 6;
        public const byte LoadoutResultApplyFailed = 7;
        public const byte LoadoutResultCategoryTaken = 8;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerAbiInfo
    {
        public uint struct_size;
        public uint abi_version;
        public uint weapon_template_info_size;
        public uint gameplay_catalog_load_result_size;
        public ulong capability_flags;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
    public struct GameServerWeaponTemplateInfo
    {
        public uint struct_size;
        public byte weapon_id;
        public byte fire_mode;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)]
        public string name;
        public KernelWeaponMechanicsDefinition mechanics;
        public uint valid;

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerWeaponTemplateInfo>();
    }

    // One altar or kill target of a GameServerMissionState.
    public readonly struct GameServerMissionObjective
    {
        public const int WireBytes = 33;

        public readonly byte Kind;       // GameServerConstants.MissionObjectiveAltar / Kill
        public readonly byte State;      // MissionObjectiveOpen ...
        public readonly byte Function;   // AltarFunction*
        public readonly byte Unlock;     // AltarUnlock*
        public readonly byte Flags;      // MissionObjectiveFlag*
        public readonly uint NetId;      // 0 once it is gone
        // Where it stands now; where it was put once gone.
        public readonly KernelVec3 Position;
        // A kill's health; an altar's progress of MaxHp (1000), whichever way
        // it is unlocked.
        public readonly ushort Hp;
        public readonly ushort MaxHp;
        // An altar's, also before it is activated: a hold's or a wait's tenths
        // of a second, or how many guards still to kill and in all. 0 otherwise.
        public readonly ushort Left;
        public readonly ushort Total;
        // What an altar's guards are, also before it is activated:
        // GameServerConstants.GuardKind*, or GuardKindId of another name. 0
        // without guards, or when the catalog does not say.
        public readonly uint GuardKind;

        internal GameServerMissionObjective(byte[] p, int at)
        {
            Kind = p[at];
            State = p[at + 1];
            Function = p[at + 2];
            Unlock = p[at + 3];
            Flags = p[at + 4];
            NetId = System.BitConverter.ToUInt32(p, at + 5);
            Position = new KernelVec3(
                System.BitConverter.ToSingle(p, at + 9),
                System.BitConverter.ToSingle(p, at + 13),
                System.BitConverter.ToSingle(p, at + 17));
            Hp = System.BitConverter.ToUInt16(p, at + 21);
            MaxHp = System.BitConverter.ToUInt16(p, at + 23);
            Left = System.BitConverter.ToUInt16(p, at + 25);
            Total = System.BitConverter.ToUInt16(p, at + 27);
            GuardKind = System.BitConverter.ToUInt32(p, at + 29);
        }

        public bool IsMarked => (Flags & GameServerConstants.MissionObjectiveFlagMarked) != 0;
        public bool IsBoss => (Flags & GameServerConstants.MissionObjectiveFlagBoss) != 0;

        // 0 to 1; 1 only once an altar is done.
        public float Progress01 => MaxHp == 0 ? 0f : (float)Hp / MaxHp;
    }

    // A guard out and alive; ObjectiveIndex is its altar, in Objectives.
    public readonly struct GameServerMissionGuard
    {
        public const int WireBytes = 5;

        public readonly byte ObjectiveIndex;
        public readonly uint NetId;

        internal GameServerMissionGuard(byte objectiveIndex, uint netId)
        {
            ObjectiveIndex = objectiveIndex;
            NetId = netId;
        }
    }

    // MISSION_STATE (game_server_types.h): the party level's whole mission, sent
    // twice a second while someone is in it and once more, with phase None, when
    // it ends.
    public sealed class GameServerMissionState
    {
        private const int HeaderBytes = 16;

        public byte Phase { get; private set; }
        public uint ElapsedMs { get; private set; }
        public uint CountdownMs { get; private set; }
        public int RemainingRevives { get; private set; }  // -1 for unlimited
        public GameServerMissionObjective[] Objectives { get; private set; }
        public GameServerMissionGuard[] Guards { get; private set; }

        // False with a null error for any other message. False with an error for
        // a MISSION_STATE this build cannot read, which means client and server
        // are not the same version: log it, or the mission HUD is just missing.
        public static bool TryRead(in KernelGameMessage message, out GameServerMissionState state, out string error)
        {
            state = null;
            error = null;
            if (message.message_type != GameServerConstants.MessageMissionState)
            {
                return false;
            }
            byte[] p = message.payload;
            uint size = message.payload_size;
            if (p == null || size == 0 || size > p.Length)
            {
                error = "MISSION_STATE has no body.";
                return false;
            }
            if (p[0] != GameServerConstants.MissionStateVersion)
            {
                error = $"MISSION_STATE version {p[0]}, expected {GameServerConstants.MissionStateVersion}: " +
                    "client and server are different builds.";
                return false;
            }
            if (size < HeaderBytes ||
                size != HeaderBytes + p[14] * GameServerMissionObjective.WireBytes +
                    p[15] * GameServerMissionGuard.WireBytes)
            {
                error = $"MISSION_STATE is malformed ({size} bytes).";
                return false;
            }

            var objectives = new GameServerMissionObjective[p[14]];
            int at = HeaderBytes;
            for (int index = 0; index < objectives.Length; ++index, at += GameServerMissionObjective.WireBytes)
            {
                objectives[index] = new GameServerMissionObjective(p, at);
            }
            var guards = new GameServerMissionGuard[p[15]];
            for (int index = 0; index < guards.Length; ++index, at += GameServerMissionGuard.WireBytes)
            {
                guards[index] = new GameServerMissionGuard(p[at], System.BitConverter.ToUInt32(p, at + 1));
            }
            state = new GameServerMissionState
            {
                Phase = p[1],
                ElapsedMs = System.BitConverter.ToUInt32(p, 2),
                CountdownMs = System.BitConverter.ToUInt32(p, 6),
                RemainingRevives = System.BitConverter.ToInt32(p, 10),
                Objectives = objectives,
                Guards = guards,
            };
            return true;
        }
    }

    // One level a catalog offers. The text fields are UTF-8; read them through
    // Name, DisplayName and Description. 364 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerSceneTemplateInfo
    {
        public uint struct_size;
        public uint template_id;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 33)]
        public byte[] name;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 64)]
        public byte[] display_name;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 256)]
        public byte[] description;

        public string Name => GameServerText.Utf8(name);
        public string DisplayName => GameServerText.Utf8(display_name);
        public string Description => GameServerText.Utf8(description);

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerSceneTemplateInfo>();
    }

    // A fixed, NUL-terminated UTF-8 field as a string (empty for none).
    internal static class GameServerText
    {
        internal static string Utf8(byte[] bytes)
        {
            if (bytes == null)
            {
                return string.Empty;
            }
            int length = System.Array.IndexOf(bytes, (byte)0);
            return System.Text.Encoding.UTF8.GetString(bytes, 0, length < 0 ? bytes.Length : length);
        }
    }

    // A generated terrain level (catalog `terrain:`), as composed when the
    // catalog was loaded into a kernel: the same heights the kernel collides
    // with. Sample (i, j) is at world x = origin_x + i * cell_mm / 1000,
    // z = origin_z + j * cell_mm / 1000; rows run south to north (j = 0 first),
    // columns west to east, kernel world axes (no flip). A collision mesh built
    // from it should split each cell along the (i, j) -> (i + 1, j + 1)
    // diagonal, as the kernel's heightfield does. 48 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerTerrainInfo
    {
        public uint struct_size;
        public uint samples_x;
        public uint samples_z;
        public uint cell_mm;
        public float origin_x;
        public float origin_z;
        public int min_height_cm;
        public int max_height_cm;
        public ulong heights_hash;
        public int seed;
        public uint placement_count;

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerTerrainInfo>();
    }

    // One stamp the recipe placed: its template, its footprint in the world
    // (after turning), the height its border sits at, and how it was turned:
    // quarter turns as TerrainMapComposer.Compose counts them, mirror = the
    // stamp's own x flipped before the turn. 32 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerTerrainPlacement
    {
        public uint struct_size;
        public uint stamp_template_id;
        public float min_x;
        public float min_z;
        public float size_x;
        public float size_z;
        public float base_y;
        public byte turns;
        public byte mirror;
        public byte reserved0;
        public byte reserved1;

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerTerrainPlacement>();
    }

    // A terrain level's biome (GameServer_GetSceneTerrainFeatureInfo).
    // has_features 1: CopyTerrainFeatures has per-sample ids for this map.
    // 8 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerTerrainFeatureInfo
    {
        public uint struct_size;
        public ushort biome;
        public byte has_features;
        public byte reserved0;

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerTerrainFeatureInfo>();
    }

    // A terrain level's biome by name (GameServer_GetSceneTerrainBiome): the
    // catalog biome template the slot was composed from. biome is the
    // catalog's id (as GameServerTerrainFeatureInfo.biome); biome 0 and an
    // empty name for a terrain level without a ground program. feature_count
    // is how many GameServerTerrainBiomeFeature records the slot answers.
    // Read the name through Name. 44 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerTerrainBiomeInfo
    {
        public uint struct_size;
        public ushort biome;
        public byte feature_count;
        public byte reserved0;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 33)]
        public byte[] name;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 3)]
        public byte[] reserved1;

        public string Name => GameServerText.Utf8(name);

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerTerrainBiomeInfo>();
    }

    // One of the biome template's features (GameServer_GetSceneTerrainBiomeFeature):
    // the id CopyTerrainFeatures writes for it (low seven bits) and its
    // catalog name, the stable key. in_program 1: the slot's ground program
    // uses it, so the map may hold it. Read the name through Name. 44 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerTerrainBiomeFeature
    {
        public uint struct_size;
        public byte feature_id;
        public byte in_program;
        public byte reserved0;
        public byte reserved1;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 33)]
        public byte[] name;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 3)]
        public byte[] reserved2;

        public string Name => GameServerText.Utf8(name);

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerTerrainBiomeFeature>();
    }

    // A terrain level's canopy (GameServer_GetSceneTerrainCanopyInfo).
    // has_canopy 0: the level has none (every count 0). The mesh is what the
    // kernel collides with and the navmesh walks: world space, the slot's
    // offset applied, three indices per triangle, front face as
    // GameServerStaticSceneMeshInfo's. The heights are the catalog's (metres
    // above the smoothed ground). 36 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerTerrainCanopyInfo
    {
        public uint struct_size;
        public byte has_canopy;
        public byte layer1_only;
        public ushort reserved0;
        public uint vertex_count;
        public uint triangle_count;
        public uint trunk_count;
        public float layer1_height;
        public float layer2_height;
        public float road_width;
        public float deck_thickness;

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerTerrainCanopyInfo>();
    }

    // One trunk (GameServer_CopySceneTerrainCanopyTrunks), as the kernel
    // collides with it: an upright cylinder with a walkable cone at its base
    // (flare_radius 0 for an entrance spiral's trunk, which has none). The
    // flare narrows from flare_radius at ground_y to radius at flare_top_y,
    // continuing that slope below ground to bottom_y. World space, the slot's
    // offset applied. kind is
    // GameServerConstants.CanopyTrunk*. 40 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerTerrainCanopyTrunk
    {
        public uint struct_size;
        public float x;
        public float z;
        public float radius;
        public float bottom_y;
        public float top_y;
        public float ground_y;
        public float flare_radius;
        public float flare_top_y;
        public byte kind;
        public byte reserved0;
        public byte reserved1;
        public byte reserved2;

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerTerrainCanopyTrunk>();
    }

    // A mesh level's static collision scene (catalog static_collision_scene
    // entry_path, a baked .joltmesh) as the kernel collides with it: welded
    // vertices in world space (kernel axes = Unity axes, no flip) and three
    // indices per triangle in Unity's front-face order. Bounds are of the
    // vertices. 36 bytes.
    [StructLayout(LayoutKind.Sequential)]
    public struct GameServerStaticSceneMeshInfo
    {
        public uint struct_size;
        public uint vertex_count;
        public uint triangle_count;
        public float min_x;
        public float min_y;
        public float min_z;
        public float max_x;
        public float max_y;
        public float max_z;

        public static uint StructSize => (uint)Marshal.SizeOf<GameServerStaticSceneMeshInfo>();
    }
}
