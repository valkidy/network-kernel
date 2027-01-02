#ifndef GAME_SERVER_PUBLIC_GAME_SERVER_TYPES_H_
#define GAME_SERVER_PUBLIC_GAME_SERVER_TYPES_H_

#include <stdbool.h>
#include <stdint.h>

#include "kernel/public/kernel_types.h"

#define GAME_SERVER_ABI_VERSION 9u

#define GAME_SERVER_CAPABILITY_ENEMY_MANAGER UINT64_C(0x0000000000000001)
#define GAME_SERVER_CAPABILITY_EVENT_HANDLING UINT64_C(0x0000000000000002)
#define GAME_SERVER_CAPABILITY_DESPAWN_ALL UINT64_C(0x0000000000000004)
#define GAME_SERVER_CAPABILITY_WEAPON_TEMPLATE_DIRECTORY UINT64_C(0x0000000000000008)
#define GAME_SERVER_CAPABILITY_WEAPON_TEMPLATE_QUERY UINT64_C(0x0000000000000010)
#define GAME_SERVER_CAPABILITY_GAMEPLAY_CATALOG_BUNDLE UINT64_C(0x0000000000000020)
/* The loadout game messages below. */
#define GAME_SERVER_CAPABILITY_LOADOUT_MESSAGES UINT64_C(0x0000000000000040)
/* GameServer_GetTerrainInfo / CopyTerrainHeights / CopyTerrainPlacements /
 * ReleaseTerrain: a generated terrain level's map, for the client to draw. */
#define GAME_SERVER_CAPABILITY_TERRAIN_QUERY UINT64_C(0x0000000000000080)
/* GameServer_GetStaticSceneMeshInfo / CopyStaticSceneMesh: a mesh level's
 * baked static collision scene as triangles, for the client to draw. */
#define GAME_SERVER_CAPABILITY_STATIC_SCENE_MESH_QUERY UINT64_C(0x0000000000000100)
/* The scene table (docs/SCENE_TABLE_PLAN.md S4): the SCENE_* game messages
 * below, GameServer_ClientLoadSceneSlot / ClientUnloadSceneSlot,
 * GameServer_GetSceneTemplateCount / GetSceneTemplate, and the
 * per-slot GameServer_GetSceneTerrainInfo / CopySceneTerrainHeights /
 * CopySceneTerrainPlacements / GetSceneStaticMeshInfo / CopySceneStaticMesh. */
#define GAME_SERVER_CAPABILITY_SCENE_SLOTS UINT64_C(0x0000000000000200)
/* GameServer_GetSceneTerrainFeatureInfo / CopySceneTerrainFeatures: which
 * biome a terrain level is and which feature each height sample lies in, for
 * the client to texture it. Additive within GAME_SERVER_ABI_VERSION 6. */
#define GAME_SERVER_CAPABILITY_TERRAIN_FEATURES UINT64_C(0x0000000000000400)
/* GameServer_GetSceneTerrainCanopyInfo / CopySceneTerrainCanopyMesh /
 * CopySceneTerrainCanopyTrunks: a forest level's giantwood canopy (roads,
 * platforms and spirals as triangles; one record per trunk), for the client
 * to draw. Additive within GAME_SERVER_ABI_VERSION 6. */
#define GAME_SERVER_CAPABILITY_TERRAIN_CANOPY UINT64_C(0x0000000000000800)
/* GameServer_GetSceneTerrainBiome / GetSceneTerrainBiomeFeature: a terrain
 * level's biome and its features by name, from the catalog that composed it,
 * so the client can key its looks by name rather than by the catalog's ids.
 * Additive within GAME_SERVER_ABI_VERSION 7. */
#define GAME_SERVER_CAPABILITY_TERRAIN_FEATURE_NAMES UINT64_C(0x0000000000001000)
/* Terminal menus: the TERMINAL_* game messages below, and the level exit.
 * Additive within GAME_SERVER_ABI_VERSION 9. */
#define GAME_SERVER_CAPABILITY_TERMINAL_MENUS UINT64_C(0x0000000000002000)

/* GameServerTerrainFeatureInfo::biome. */
#define GAME_SERVER_TERRAIN_BIOME_NONE 0u
#define GAME_SERVER_TERRAIN_BIOME_DESERT 1u
#define GAME_SERVER_TERRAIN_BIOME_HIGHLAND 2u
#define GAME_SERVER_TERRAIN_BIOME_FOREST 3u

/* GameServerTerrainCanopyTrunk::kind: what the trunk is for. A layer spiral
 * climbs from layer 1 to layer 2 around it, an entrance spiral from the
 * ground to layer 1; support trunks stand under roads, disc trunks under a
 * disc platform, density trunks fill the forest. */
#define GAME_SERVER_CANOPY_TRUNK_LAYER_SPIRAL 0u
#define GAME_SERVER_CANOPY_TRUNK_ENTRANCE 1u
#define GAME_SERVER_CANOPY_TRUNK_SUPPORT 2u
#define GAME_SERVER_CANOPY_TRUNK_DISC 3u
#define GAME_SERVER_CANOPY_TRUNK_DENSITY 4u

/* One byte per height sample (GameServer_CopySceneTerrainFeatures): the low
 * seven bits are the feature the sample's zone is, the top bit marks the body
 * of a rock outcrop (whatever zone it stands in). A map without a ground
 * program (has_features 0) reads NONE everywhere. Zones meet hard: the
 * generator blends the ground across a border, the ids do not. Feature ids
 * are catalog data (biome templates' `features:`, 0-126, one name one id
 * across the catalog); the four below are the shipped catalog's. */
#define GAME_SERVER_TERRAIN_FEATURE_PLAIN 0u
#define GAME_SERVER_TERRAIN_FEATURE_DUNES 1u
#define GAME_SERVER_TERRAIN_FEATURE_ROCK 2u
#define GAME_SERVER_TERRAIN_FEATURE_RIDGE 3u
#define GAME_SERVER_TERRAIN_FEATURE_NONE 0x7Fu
#define GAME_SERVER_TERRAIN_FEATURE_MASK 0x7Fu
#define GAME_SERVER_TERRAIN_SAMPLE_OUTCROP 0x80u

/*
 * Game messages game_server sends and reads (KernelGameMessage::message_type;
 * see Kernel_SendGameMessage). Bodies are little-endian and packed, with no
 * padding. A message whose body does not have exactly the layout below is
 * answered with GAME_SERVER_LOADOUT_RESULT_MALFORMED or ignored.
 *
 * LOADOUT_OFFERS, server -> client. Sent when the player goes inside a
 * loadout camp (a camp is a building: activating it takes the player in, and
 * again brings it out; coming out sends nothing). The client opens the UI
 * from its shelter state (ui_id 2); this fills it.
 *   u32 camp_net_id
 *   u8  slot_capacity        how many item options the player may pick
 *   u8  option_count         item options, 1..32
 *   option_count x { u32 item_template_id; u16 quantity; }
 *   u8  weapon_option_count  weapon options, 0..32
 *   weapon_option_count x { u32 item_template_id; u8 category; }
 *   u8  current_count        the player's current item picks, 0 = the default
 *   current_count x { u32 item_template_id; u16 quantity; }
 *   u8  current_weapon_count the weapons in hand, 0..KERNEL_MAX_WEAPON_SLOTS: more
 *                            than may be picked when a level gave some
 *   current_weapon_count x u32 item_template_id
 *
 * LOADOUT_SELECT, client -> server. Picks by index into the camp's lists. An
 * item index may repeat, each pick filling one inventory slot; at most
 * GAME_SERVER_MAX_LOADOUT_WEAPON_PICKS weapons, of any category, one of each.
 * A camp hands out fewer than a player can carry (KERNEL_MAX_WEAPON_SLOTS):
 * the rest is for what a level gives. No picks at all restores the default; item picks with
 * no weapon picks leave the player unarmed.
 *   u32 camp_net_id
 *   u8  pick_count           0..slot_capacity
 *   pick_count x u8 option_index
 *   u8  weapon_pick_count    0..GAME_SERVER_MAX_LOADOUT_WEAPON_PICKS
 *   weapon_pick_count x u8 weapon_option_index
 *
 * LOADOUT_RESULT, server -> client. The answer to every LOADOUT_SELECT.
 *   u32 camp_net_id
 *   u8  result               GAME_SERVER_LOADOUT_RESULT_*
 *   u8  pick_count           item picks applied (0 unless APPLIED)
 *   u8  weapon_pick_count    weapon picks applied (0 unless APPLIED)
 *
 * An applied loadout replaces the player's inventory and weapons at once and
 * is what every later respawn gives them. It lasts until they leave.
 */
#define GAME_SERVER_MESSAGE_LOADOUT_OFFERS 1u
#define GAME_SERVER_MESSAGE_LOADOUT_SELECT 2u
#define GAME_SERVER_MESSAGE_LOADOUT_RESULT 3u

/* The most weapons one LOADOUT_SELECT may pick. */
#define GAME_SERVER_MAX_LOADOUT_WEAPON_PICKS 4u

#define GAME_SERVER_LOADOUT_RESULT_APPLIED 0u
#define GAME_SERVER_LOADOUT_RESULT_MALFORMED 1u
#define GAME_SERVER_LOADOUT_RESULT_NOT_A_CAMP 2u
/* The player is not inside the camp the pick names. */
#define GAME_SERVER_LOADOUT_RESULT_OUT_OF_RANGE 3u
#define GAME_SERVER_LOADOUT_RESULT_TOO_MANY_PICKS 4u
#define GAME_SERVER_LOADOUT_RESULT_BAD_OPTION 5u
#define GAME_SERVER_LOADOUT_RESULT_DEAD 6u
#define GAME_SERVER_LOADOUT_RESULT_APPLY_FAILED 7u
/* The same weapon twice, or more than GAME_SERVER_MAX_LOADOUT_WEAPON_PICKS. */
#define GAME_SERVER_LOADOUT_RESULT_CATEGORY_TAKEN 8u

/*
 * The scene table's messages (docs/SCENE_TABLE_PLAN.md §5). Same encoding as
 * the loadout messages: little-endian, packed.
 *
 * SCENE_STATE, server -> client. The whole state, sent to a player when they
 * join and to everyone whenever it changes; the client reconciles to it
 * rather than following steps, so a late joiner needs nothing else.
 *   u8  flow                 GAME_SERVER_SCENE_FLOW_*
 *   u8  level_slot           the party's level slot, 0 for none
 *   u32 level_generation
 *   u8  outcome              GAME_SERVER_SCENE_OUTCOME_*: how the last level ended
 *   u32 owner_net_id         the player who may open and abort levels: a
 *                            listen host's own player, or on a dedicated
 *                            server the connected player with the lowest
 *                            peer id; 0 with nobody connected
 *   u16 enemies_defeated     towards the level's objective
 *   u16 enemies_target       0 when the level has no such objective
 *   2 x gate {               the level gate (camp -> level), then the return
 *                            gate (level -> camp); GAME_SERVER_ABI_VERSION 6
 *     u8  state              GAME_SERVER_SCENE_GATE_*
 *     u32 entrance_net_id    its level_gate_entrance portal while OPEN, else 0;
 *                            the exit prop is this plus one
 *     f32 entrance x, y, z   where the entrance stands, on the ground
 *     f32 entrance forward x, y, z   the way a player walks into it
 *     f32 exit x, y, z       where its arrivals step out: the exit prop's
 *                            place while OPEN; zero while the level gate is
 *                            PENDING and its level is not yet ready
 *     f32 exit forward x, y, z       the way an arrival faces
 *     f32 exit rotation x, y, z, w   how the exit prop is turned: upright
 *                            facing the exit forward, or a level's hatch
 *                            lying face up or hanging face down, whose
 *                            forward alone does not say so;
 *                            GAME_SERVER_ABI_VERSION 7
 *   }
 *   The level gate is PENDING from SCENE_SELECT until the party's gate opens,
 *   then OPEN until the level's objective is met; the return gate is PENDING
 *   from the level being ready, OPEN from RETURN_OPEN until the level ends.
 *   A portal goes in when it is walked into from the front, a player whose
 *   client has not reported SCENE_READY excepted; it is the kernel's, and
 *   ActorTeleported says who went through.
 *   u8  slot_count           level slots the client must have loaded, 0..7
 *   slot_count x {
 *     u8  slot
 *     u32 generation
 *     u16 template_id        its scene template's id
 *     u8  source             GAME_SERVER_SCENE_SOURCE_*: in the bundle, or a
 *                            recipe the client must first fetch
 *     u64 recipe_hash        heights hash of that recipe; 0 for the bundle
 *     u8  name_length        1..32
 *     name_length bytes      the template's name, no terminator
 *   }
 *   A slot is listed once the server has it ready. A client loads each listed
 *   slot it does not have at that generation (BeginLoad, after PumpSceneRecipe
 *   for a recipe), answers SCENE_READY once it has, and unloads any it has
 *   that is not listed.
 *
 * SCENE_READY, client -> server. The slot's collision is in this client's
 * prediction world (art may still be loading).
 *   u8  slot
 *   u32 generation
 *
 * SCENE_SELECT, client -> server. Asks for a level. Obeyed only from the
 * owner (see owner_net_id), and only while the party is in the camp.
 *   u16 template_id
 *
 * SCENE_ABORT, client -> server. Ends the party's level at once: everyone in
 * it comes back to the camp alive and it unloads (outcome ABORTED). Obeyed
 * only from the owner. Empty body.
 *
 * SCENE_STATE is also re-sent every few seconds, and until a send succeeds.
 *
 * SCENE_RECIPE_CHUNK, server -> client. One piece of a slot's recipe. Hand
 * these to GameServer_ClientAcceptSceneMessage; nothing else reads them.
 *   u8  slot; u32 generation; u32 transfer_id; u16 chunk_index; u16 chunk_count
 *   the rest of the body: that chunk's bytes
 *
 * SCENE_RECIPE_REQUEST, client -> server. Send me this slot's recipe, whole.
 * GameServer_ClientPumpSceneRecipe sends it, and again if it does not arrive.
 *   u8  slot; u32 generation
 *
 * OPEN_UI, server -> client. A prop asked to show this player an interface.
 *   u32 ui_id                GAME_SERVER_UI_*
 *   u32 prop_net_id
 *   u8  result               GAME_SERVER_OPEN_UI_*: BUSY while a level is
 *                            under way, NOT_OWNER for anyone but the owner
 *
 * MISSION_STATE, server -> client. The party level's mission, for a level that
 * has one (game_rule): twice a second to everyone while someone has entered
 * it, and once with phase NONE when it ends. The whole state every time.
 * The layout below is GAME_SERVER_ABI_VERSION 9's; any change to it takes a new
 * GAME_SERVER_MISSION_STATE_VERSION. A client reads version first and, when it
 * is not its own, says so and reads no further: the two builds do not match.
 *   u8  version              GAME_SERVER_MISSION_STATE_VERSION
 *   u8  phase                GAME_SERVER_MISSION_PHASE_*
 *   u32 elapsed_ms           since the party entered the level
 *   u32 countdown_ms         left of the extraction countdown while one runs;
 *                            else, while a boss fight is on, of its time
 *                            limit; 0 otherwise
 *   i32 remaining_revives    the party's; -1 for unlimited
 *   u8  objective_count
 *   u8  guard_count
 *   objective_count x {      those the mission has opened so far
 *     u8  kind               GAME_SERVER_MISSION_OBJECTIVE_*
 *     u8  state              GAME_SERVER_MISSION_OBJECTIVE_OPEN ...
 *     u8  function           GAME_SERVER_ALTAR_FUNCTION_*: what an altar gives
 *     u8  unlock             GAME_SERVER_ALTAR_UNLOCK_*: what it asks once lit
 *     u8  flags              GAME_SERVER_MISSION_OBJECTIVE_FLAG_*
 *     u32 net_id             0 once it is gone
 *     f32 x, y, z            where it stands now; where it was put once gone
 *     u16 hp, max_hp         a kill's health; an altar's progress, whichever
 *                            way it is unlocked: hp of max_hp (1000), full only
 *                            once it is DONE
 *     u16 left, total        an altar's, also before it is lit: a hold's or a
 *                            wait's tenths of a second; how many guards still to kill, those
 *                            not out yet among them, and in all; else 0
 *     u32 guard_kind         what an altar's guards are, also before it is lit
 *                            and none is out: GAME_SERVER_GUARD_KIND_* or
 *                            another name's id; 0 without guards, or when
 *                            the catalog does not say. Version 17
 *   }
 *   guard_count x {          guards out and alive
 *     u8  objective_index    the altar, among the objectives above
 *     u32 net_id
 *   }
 *   The body is exactly that long and at most KERNEL_MAX_GAME_MESSAGE_BYTES.
 *   Ten objectives leave room for 33 guards; more are left out, last first
 *   (left still counts them).
 *
 * SCENE_LOAD_FAILED, client -> server. This client could not build the slot.
 * It stays out of the level; the party does not wait for it.
 *   u8  slot; u32 generation; u8 reason
 *
 * TERMINAL_MENU, server -> client. What a terminal offers: sent to whoever
 * activated one, in `part_count` messages, in order, each a run of one
 * category's entries. The client shows it once it has the last part; part 0
 * starts a new menu.
 *   u32 terminal_net_id
 *   u8  part, part_count
 *   u16 live_enemies         in the terminal's scene now, and the most there may
 *   u16 max_live_enemies     be; max 0: a terminal that makes no enemies
 *   u8  category, category_count
 *   u8  n; n bytes           the category's name, UTF-8
 *   u8  first_entry          of this part
 *   u8  entry_count
 *   entry_count x {
 *     u8  kind               GAME_SERVER_TERMINAL_ENTRY_*
 *     u32 template_id        an item template, or a squad's first unit's entity
 *                            template
 *     u8  units              how many enemies a squad is, mounts included; 0
 *                            for an item
 *     u8  n; n bytes         its name, UTF-8; empty for an item, which the
 *                            client names
 *   }
 *
 * TERMINAL_SELECT, client -> server. Anyone beside the terminal may send it.
 *   u32 terminal_net_id
 *   u8  category             or GAME_SERVER_TERMINAL_CLEAR: take every enemy
 *                            out of the scene (terminals with squads)
 *   u8  entry                0 with CLEAR
 *
 * TERMINAL_RESULT, server -> client. The answer to every TERMINAL_SELECT.
 *   u32 terminal_net_id
 *   u8  result               GAME_SERVER_TERMINAL_RESULT_*
 *   u8  category, entry      as asked; 0 when MALFORMED
 *   u16 live_enemies, max_live_enemies    after it was carried out
 */
#define GAME_SERVER_MESSAGE_SCENE_STATE 4u
#define GAME_SERVER_MESSAGE_SCENE_READY 5u
#define GAME_SERVER_MESSAGE_SCENE_SELECT 6u
#define GAME_SERVER_MESSAGE_SCENE_ABORT 7u
#define GAME_SERVER_MESSAGE_SCENE_RECIPE_CHUNK 8u
#define GAME_SERVER_MESSAGE_SCENE_RECIPE_REQUEST 9u
#define GAME_SERVER_MESSAGE_SCENE_LOAD_FAILED 10u
#define GAME_SERVER_MESSAGE_OPEN_UI 11u
#define GAME_SERVER_MESSAGE_MISSION_STATE 12u
#define GAME_SERVER_MESSAGE_TERMINAL_MENU 13u
#define GAME_SERVER_MESSAGE_TERMINAL_SELECT 14u
#define GAME_SERVER_MESSAGE_TERMINAL_RESULT 15u

#define GAME_SERVER_TERMINAL_ENTRY_ITEM 0u
#define GAME_SERVER_TERMINAL_ENTRY_SQUAD 1u

/* The longest category or squad name. */
#define GAME_SERVER_MAX_TERMINAL_NAME_BYTES 32u
#define GAME_SERVER_TERMINAL_CLEAR 255u

#define GAME_SERVER_TERMINAL_RESULT_OK 0u
#define GAME_SERVER_TERMINAL_RESULT_MALFORMED 1u
#define GAME_SERVER_TERMINAL_RESULT_NOT_A_TERMINAL 2u
/* Too far from it, or in another scene. */
#define GAME_SERVER_TERMINAL_RESULT_OUT_OF_RANGE 3u
#define GAME_SERVER_TERMINAL_RESULT_DEAD 4u
#define GAME_SERVER_TERMINAL_RESULT_BAD_OPTION 5u
/* It would put more than max_live_enemies in the scene; nothing was made. */
#define GAME_SERVER_TERMINAL_RESULT_TOO_MANY_ENEMIES 6u
#define GAME_SERVER_TERMINAL_RESULT_FAILED 7u

/* MISSION_STATE's first byte. Counts from 16: before it had a version its first
 * byte was the phase, 0..4. */
#define GAME_SERVER_MISSION_STATE_VERSION 17u

#define GAME_SERVER_MISSION_PHASE_NONE 0u
/* Altars left to activate. */
#define GAME_SERVER_MISSION_PHASE_ALTARS 1u
/* A group left to kill: the boss. */
#define GAME_SERVER_MISSION_PHASE_BOSS 2u
/* Waiting for the way out to open. */
#define GAME_SERVER_MISSION_PHASE_COUNTDOWN 3u
/* The return gate is open (SCENE_STATE says where). */
#define GAME_SERVER_MISSION_PHASE_EXTRACT 4u

#define GAME_SERVER_MISSION_OBJECTIVE_ALTAR 1u
#define GAME_SERVER_MISSION_OBJECTIVE_KILL 2u

#define GAME_SERVER_MISSION_OBJECTIVE_OPEN 0u
#define GAME_SERVER_MISSION_OBJECTIVE_DONE 1u
/* An activated altar, to be held until its time is up; PAUSED while no living
 * player is near enough. */
#define GAME_SERVER_MISSION_OBJECTIVE_HOLDING 2u
#define GAME_SERVER_MISSION_OBJECTIVE_HOLD_PAUSED 3u
/* A boss whose fight's time limit ran out before it was killed: it left, and
 * the mission goes on as for a kill. */
#define GAME_SERVER_MISSION_OBJECTIVE_TIMED_OUT 4u
/* An activated altar whose guards are not all dead; they may still be behind
 * their door. */
#define GAME_SERVER_MISSION_OBJECTIVE_GUARDS 5u
/* An activated altar whose wait is running; it runs out whoever leaves, so it
 * is never PAUSED. */
#define GAME_SERVER_MISSION_OBJECTIVE_WAITING 6u

/* Shown to everyone: a reveal altar was unlocked, and this one is to do. */
#define GAME_SERVER_MISSION_OBJECTIVE_FLAG_MARKED 0x1u
/* The altar the mission is about (the king's), and the boss it brings out. */
#define GAME_SERVER_MISSION_OBJECTIVE_FLAG_BOSS 0x2u

#define GAME_SERVER_ALTAR_FUNCTION_NONE 0u
#define GAME_SERVER_ALTAR_FUNCTION_STAFF 1u
/* Any other item: the healing potions. */
#define GAME_SERVER_ALTAR_FUNCTION_SUPPLIES 2u
/* Marks the boss's altar and every altar still to do. */
#define GAME_SERVER_ALTAR_FUNCTION_REVEAL 3u

/* Activating it is all it takes. */
#define GAME_SERVER_ALTAR_UNLOCK_INSTANT 0u
#define GAME_SERVER_ALTAR_UNLOCK_HOLD 1u
#define GAME_SERVER_ALTAR_UNLOCK_GUARDS 2u
/* Done a while after it is activated, with nobody needed near it. */
#define GAME_SERVER_ALTAR_UNLOCK_WAIT 3u

/* MISSION_STATE objective.guard_kind: the 32-bit FNV-1a hash of the name a
 * guard squad's `kind` gives in the catalog (lowercase snake_case, ASCII). A
 * new kind needs a name there and an icon of that name in the client, no new
 * number here: hash the icons' names and look the id up. These two are the
 * names the shipped levels use. */
#define GAME_SERVER_GUARD_KIND_NONE 0u
/* "warrior" */
#define GAME_SERVER_GUARD_KIND_WARRIOR UINT32_C(0x59596f09)
/* "mage" */
#define GAME_SERVER_GUARD_KIND_MAGE UINT32_C(0xe1a8d8c3)

/* The interface a prop's open_ui names (1 rest, 2 loadout and 3 camp are the
 * buildings'): the level list. Answered with OPEN_UI, not by going inside. */
#define GAME_SERVER_UI_LEVEL_SELECT 4u
/* The network terminal: the LAN list and an address to join. Anyone may open
 * it, so OPEN_UI always answers OK (docs/HOST_MODE_PLAN.md H4). */
#define GAME_SERVER_UI_NETWORK_TERMINAL 5u
/* A mission altar: no interface and no OPEN_UI. Activating it completes its
 * game_rule group_activated condition, or starts what unlocks it (a hold, a
 * wait, guards); MISSION_STATE shows which. */
#define GAME_SERVER_UI_MISSION_ALTAR 6u
/* A terminal with a menu of its own: answered with TERMINAL_MENU, not OPEN_UI. */
#define GAME_SERVER_UI_TERMINAL_MENU 7u
/* A level exit: no interface and no OPEN_UI. Activating it opens the return
 * gate, which SCENE_STATE shows. */
#define GAME_SERVER_UI_LEVEL_EXIT 8u

#define GAME_SERVER_OPEN_UI_OK 0u
#define GAME_SERVER_OPEN_UI_NOT_OWNER 1u
#define GAME_SERVER_OPEN_UI_BUSY 2u

#define GAME_SERVER_SCENE_SOURCE_BUNDLE 0u
#define GAME_SERVER_SCENE_SOURCE_RECIPE 1u

/* GameServer_ClientPumpSceneRecipe and PollSceneSlotLoad. */
#define GAME_SERVER_SCENE_LOAD_PENDING 0u
#define GAME_SERVER_SCENE_LOAD_READY 1u
#define GAME_SERVER_SCENE_LOAD_FAILED 2u

#define GAME_SERVER_SCENE_FLOW_CAMP 0u
#define GAME_SERVER_SCENE_FLOW_LOADING 1u
#define GAME_SERVER_SCENE_FLOW_GATE_OPEN 2u
#define GAME_SERVER_SCENE_FLOW_RETURN_OPEN 3u

/* SCENE_STATE gate.state. PENDING: announced, its portal not up yet (the level
 * is loading, or the return gate waits for the objective). */
#define GAME_SERVER_SCENE_GATE_NONE 0u
#define GAME_SERVER_SCENE_GATE_PENDING 1u
#define GAME_SERVER_SCENE_GATE_OPEN 2u

#define GAME_SERVER_SCENE_OUTCOME_NONE 0u
#define GAME_SERVER_SCENE_OUTCOME_COMPLETED 1u
#define GAME_SERVER_SCENE_OUTCOME_FAILED 2u
/* The level never loaded. */
#define GAME_SERVER_SCENE_OUTCOME_LOAD_FAILED 3u
/* The owner ended it, nobody entered in time, or everyone left. */
#define GAME_SERVER_SCENE_OUTCOME_ABORTED 4u

/* GameServer_ClientLoadSceneSlot flags. */
/* Add the slot's collision to the kernel (Kernel_AddStaticSceneSlot). A pure
 * client sets it; a listen host does not, because its server side already
 * added the slot to both of its worlds. */
#define GAME_SERVER_SCENE_LOAD_REGISTER_COLLISION 0x1u
/* Compose from the recipe PumpSceneRecipe fetched, not from the bundle. */
#define GAME_SERVER_SCENE_LOAD_FROM_RECIPE 0x2u

#ifdef __cplusplus
extern "C" {
#endif

/* One level a catalog offers (GameServer_GetSceneTemplate). */
typedef struct GameServerSceneTemplateInfo {
    uint32_t struct_size;
    uint32_t template_id;
    char name[33];
    char display_name[64];
    char description[256];
} GameServerSceneTemplateInfo;

typedef struct GameServerAbiInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t weapon_template_info_size;
    uint32_t gameplay_catalog_load_result_size;
    uint64_t capability_flags;
} GameServerAbiInfo;

typedef struct GameServerWeaponTemplateInfo {
    uint32_t struct_size;
    uint8_t weapon_id;
    uint8_t fire_mode;
    char name[64];
    KernelWeaponMechanicsDefinition mechanics;
    uint32_t valid;
} GameServerWeaponTemplateInfo;

/*
 * A generated terrain level (catalog `terrain:`), as composed when the catalog
 * was loaded into a kernel -- by Kernel_LoadGameplayCatalogFromMemory on a
 * client, or GameServer_CreateWithGameplayCatalogFromMemory on a Host. The
 * same heights the kernel collides with, so the client draws what players walk
 * on.
 *
 * The heightfield is samples_x * samples_z heights in cm on a cell_mm grid:
 * sample (i, j) is at world x = origin_x + i * cell_mm / 1000, z = origin_z +
 * j * cell_mm / 1000 (the map is centred on the world origin). Rows run south
 * to north (j = 0 first), columns west to east. Kernel world axes: no flip.
 * A collision mesh built from it should split each cell along the (i, j) ->
 * (i + 1, j + 1) diagonal, as the kernel's heightfield does.
 */
typedef struct GameServerTerrainInfo {
    uint32_t struct_size;
    uint32_t samples_x;
    uint32_t samples_z;
    uint32_t cell_mm;
    float origin_x;
    float origin_z;
    int32_t min_height_cm;
    int32_t max_height_cm;
    uint64_t heights_hash;
    int32_t seed;
    uint32_t placement_count;
} GameServerTerrainInfo;

/*
 * One stamp the recipe placed: which template, where its footprint lies in the
 * world (after turning; square for now), the height its border sits at, and
 * how it was turned -- quarter turns as TerrainMapComposer.Compose counts them,
 * mirror = the stamp's own x flipped before the turn. Enough to put the stamp's
 * render prefab (buildings, props) where its collision is.
 */
typedef struct GameServerTerrainPlacement {
    uint32_t struct_size;
    uint32_t stamp_template_id;
    float min_x;
    float min_z;
    float size_x;
    float size_z;
    float base_y;
    uint8_t turns;
    uint8_t mirror;
    uint8_t reserved[2];
} GameServerTerrainPlacement;

/*
 * A mesh level's static collision scene (catalog static_collision_scene
 * entry_path: a baked .joltmesh), as the kernel collides with it: welded
 * vertices in world space (kernel axes, no flip) and three indices per
 * triangle, in the order that is the front face (cross(b - a, c - a) points
 * out of the surface). Bounds are of the vertices.
 */
/* A terrain level's biome (GameServer_GetSceneTerrainFeatureInfo). */
typedef struct GameServerTerrainFeatureInfo {
    uint32_t struct_size;
    uint16_t biome;          /* GAME_SERVER_TERRAIN_BIOME_* */
    uint8_t has_features;    /* 1: CopySceneTerrainFeatures has per-sample ids */
    uint8_t reserved0;
} GameServerTerrainFeatureInfo;

/* A terrain level's biome by name (GameServer_GetSceneTerrainBiome). The
 * names are the biome template's (biome_templates/<id>_biome_<name>.yaml),
 * read from the same catalog that rolled the level, so they always match the
 * ids GameServer_CopySceneTerrainFeatures gives. Catalog names are 1-32
 * bytes. A level without a ground program: biome 0, name "", no features. */
typedef struct GameServerTerrainBiomeInfo {
    uint32_t struct_size;
    uint16_t biome;           /* GameServerTerrainFeatureInfo::biome */
    uint8_t feature_count;    /* features the template lists, 0..127 */
    uint8_t reserved0;
    char name[33];            /* UTF-8, NUL-terminated */
    uint8_t reserved1[3];
} GameServerTerrainBiomeInfo;

/* One feature of a level's biome (GameServer_GetSceneTerrainBiomeFeature), in
 * the template's `features:` order (spawn preference). */
typedef struct GameServerTerrainBiomeFeature {
    uint32_t struct_size;
    uint8_t feature_id;       /* 0-126: the low 7 bits of a feature byte */
    uint8_t in_program;       /* 1: one of this level's zones is this feature */
    uint8_t reserved0[2];
    char name[33];            /* UTF-8, NUL-terminated */
    uint8_t reserved1[3];
} GameServerTerrainBiomeFeature;

/* A terrain level's canopy (GameServer_GetSceneTerrainCanopyInfo). has_canopy
 * 0: the level has none (every count 0). The mesh is what the kernel collides
 * with and the navmesh walks: world space, the slot's offset applied, three
 * indices per triangle, front face as GameServerStaticSceneMeshInfo's. The
 * heights are the catalog's (layers above the smoothed ground). */
typedef struct GameServerTerrainCanopyInfo {
    uint32_t struct_size;
    uint8_t has_canopy;
    uint8_t layer1_only;     /* 1: this map has no layer 2 */
    uint16_t reserved0;
    uint32_t vertex_count;
    uint32_t triangle_count;
    uint32_t trunk_count;
    float layer1_height;     /* metres above the smoothed ground */
    float layer2_height;
    float road_width;
    float deck_thickness;    /* how deep a road hangs under the middle of its walking surface */
} GameServerTerrainCanopyInfo;

/* One trunk (GameServer_CopySceneTerrainCanopyTrunks), as the kernel collides
 * with it: an upright cylinder, and around its base the flare, a walkable
 * cone (flare_radius 0 for an entrance spiral's trunk, which has none). The
 * flare narrows from flare_radius at ground_y to radius at flare_top_y, and
 * keeps that slope below the ground down to bottom_y. World space, the slot's
 * offset applied. */
typedef struct GameServerTerrainCanopyTrunk {
    uint32_t struct_size;
    float x;
    float z;
    float radius;
    float bottom_y;          /* below the ground */
    float top_y;             /* above the highest layer */
    float ground_y;          /* the composed ground at its centre */
    float flare_radius;
    float flare_top_y;
    uint8_t kind;            /* GAME_SERVER_CANOPY_TRUNK_* */
    uint8_t reserved0[3];
} GameServerTerrainCanopyTrunk;

typedef struct GameServerStaticSceneMeshInfo {
    uint32_t struct_size;
    uint32_t vertex_count;
    uint32_t triangle_count;
    float min_x;
    float min_y;
    float min_z;
    float max_x;
    float max_y;
    float max_z;
} GameServerStaticSceneMeshInfo;

#ifdef __cplusplus
}
#endif

#endif  // GAME_SERVER_PUBLIC_GAME_SERVER_TYPES_H_
