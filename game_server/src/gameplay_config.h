#ifndef GAME_SERVER_GAMEPLAY_CONFIG_H_
#define GAME_SERVER_GAMEPLAY_CONFIG_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "game_server/src/agent_chaser_controller.h"
#include "game_server/src/agent_sentry_controller.h"
#include "game_server/src/patrol_director.h"
#include "game_server/src/terrain/terrain_biome_roll.h"
#include "game_server/src/terrain/terrain_generate.h"
#include "game_server/src/game_rule_director.h"
#include "game_server/src/spawner_director.h"
#include "game_server/src/world_rule_director.h"
#include "kernel/public/kernel_types.h"

struct KernelHandle;

namespace network_example::game_server {

// Shipped weapon ids. Player weapons are 0-127, every other weapon 128-254,
// 255 is unarmed; see weapon_from_yaml for what changes past 255 weapons.
inline constexpr std::uint8_t kWeaponIceLance = 0;
inline constexpr std::uint8_t kWeaponShotgunning = 1;
inline constexpr std::uint8_t kWeaponBeamRifle = 5;
inline constexpr std::uint8_t kWeaponFireBall = 25;
inline constexpr std::uint8_t kWeaponSpammer = 128;
inline constexpr std::uint8_t kWeaponGrenade = 129;
inline constexpr std::size_t kWeaponIdCount = 256;
// These were kernel constants until directors stopped being kernel entities.
// The values are unchanged on purpose: they are hashed into the catalog, and
// renumbering them would change the hash of every catalog for no reason.
inline constexpr std::uint32_t kAiControllerTypeDirector = 2;
inline constexpr std::uint32_t kGameRuleConditionGroupEliminated = 1;
inline constexpr std::uint32_t kGameRuleConditionPlayerCountAtLeast = 2;
inline constexpr std::uint32_t kGameRuleConditionGroupActivated = 3;
inline constexpr std::uint32_t kGameRuleConditionCountdown = 4;
inline constexpr std::size_t kMaxGameRuleNodes = 64;
inline constexpr std::uint32_t kMaxGameRuleHoldDrops = 8;
inline constexpr std::uint32_t kMaxGameRuleRewardItems = 8;
inline constexpr std::uint32_t kMaxGameRuleGuards = 8;
inline constexpr std::uint32_t kMaxGameRuleAltars = 16;
inline constexpr std::size_t kMaxGameRuleEdges = 256;
inline constexpr std::size_t kMaxGameRuleEffects = 64;

// Which kind of director a template authors. game_server's own, because the
// kernel has no director kinds any more -- it has no directors.
enum class AuthoredDirectorKind : std::uint8_t {
    kNone = 0,
    kWorldRule = 1,
    kGameRule = 2,
};

struct NavigationMeshConfig {
    std::string entry_path;
    // Filled by whoever has the bundle open, not by the catalog loader: the
    // baked navmesh exists in the bundle and not in the source tree, the same
    // way the collision scene does. Empty leaves patrol routes on the straight
    // chord they used before a navmesh was loaded at all.
    std::vector<std::uint8_t> artifact;
    // A generated level's second navmesh, baked for wide bodies at
    // kLargeAgentNavRadiusMeters (server only, filled with `artifact`). The
    // one above is baked for a 0.6 m agent: a 3 m capsule following its routes
    // grinds against outcrops and stalls -- 14 of 40 routes across dense rock
    // (measured 2026-12-01). Empty everywhere else (the camp's baked mesh):
    // every agent then paths on `artifact`.
    std::vector<std::uint8_t> large_artifact;
};

// The agent radius the large navmesh is baked at, and the movement capsule
// radius above which an agent paths on it (a 1.5 m capsule on the 0.6 m mesh
// arrived 40/40 in the same measurement, so it stays on the shared one).
inline constexpr float kLargeAgentNavRadiusMeters = 3.0f;
inline constexpr float kLargeAgentMinCapsuleRadiusMeters = 1.5f;

struct MapConfig {
    PlayableBoundsConfig playable_bounds;
};

struct EntityHealthDefinition {
    std::uint16_t hp = 0;
    std::uint16_t max_hp = 0;
};

// A dead player comes back after delay_seconds, height_offset_meters above
// where its body lies (less if something is overhead), unhurtable for
// invulnerable_seconds. team_revive_times is one pool for every player; -1 is
// unlimited.
struct PlayerRespawnConfig {
    float delay_seconds = 4.0f;
    float height_offset_meters = 5.0f;
    float invulnerable_seconds = 2.0f;
    std::int32_t team_revive_times = -1;
    // A level's pool instead of a fixed team_revive_times: this many per
    // player when the party first enters, this many more per late joiner, and
    // at most max_team_revives granted in one run of the level. Zero for a
    // fixed pool; a level that names no team_revive_times gets 5 and 20.
    std::int32_t revives_per_player = 0;
    std::int32_t max_team_revives = 0;
};

// What completes a level (`objective:`). With none, the level's game rules
// all completing does.
struct LevelObjectiveConfig {
    std::uint32_t defeat_enemies = 0;
};

// `nests:` on a generated level: which template stands on the stamps' nest
// sites, and how many at most. `positions` is filled in once the map exists.
struct LevelNestsConfig {
    std::uint32_t entity_template_id = 0;
    std::uint32_t max_count = 0;
    std::vector<KernelVec3> positions;
};

struct PlayerGameplayDefinition {
    std::uint32_t actor_template_id = 0;
    PlayerRespawnConfig respawn{};
    // Where a joining player is put. The kernel spawns every player at the
    // origin; game_server moves it here on PlayerJoined. Unset leaves it there.
    bool has_spawn_position = false;
    KernelVec3 spawn_position{0.0f, 0.0f, 0.0f};
    // The kill floor: an actor or prop below this height has left the map.
    // Handed to the kernel at startup, and what a revive checks to tell a
    // player that died off the map, who comes back at spawn_position.
    float fall_death_height_meters = KERNEL_FALL_DEATH_HEIGHT_METERS;
};


struct TriggerBindingConfig {
    std::string action_graph_ref;
    std::vector<std::pair<std::string, std::string>> parameters;
};

struct InventorySlotConfig {
    std::string item_template_ref;
    std::uint32_t item_template_id = 0;
    std::uint32_t quantity = 0;
};

struct SkeletonManifestBoneConfig {
    std::string name;
    std::int32_t parent_index = -1;
};

// One per-bone collider as the RIG declares it, in <name>.rig.yaml. Geometry
// only: the dimensions come from the bone's own rest scale, and whose side the
// actor is on is a property of the actor, not of the skeleton -- that lives on
// the entity template as SkeletonCollisionFlagsConfig.
// One leg as the RIG declares it: which bones form the two-bone chain, and the
// model-space direction its knee points. Gait grouping and step tuning are not
// here -- the same rig can walk, trot or pace.
struct RigLegConfig {
    std::string id;
    std::string hip_bone;
    std::string knee_bone;
    std::string foot_bone;
    std::uint32_t hip_bone_index = 0;
    std::uint32_t knee_bone_index = 0;
    std::uint32_t foot_bone_index = 0;
    KernelVec3 pole_local{};
};

struct RigColliderConfig {
    std::string bone;
    std::string leg_id;
    std::uint32_t bone_index = 0;
    std::uint8_t shape_type = KernelColliderShapeType_OrientedBox;
    // Damage multiplier in hundredths. has_hit_zone separates "authored as 1.0"
    // from "not authored", which is what lets the template supply a default
    // without overriding a collider that meant unscaled.
    std::uint16_t hit_zone = KERNEL_HIT_ZONE_UNSCALED;
    bool has_hit_zone = false;
};

struct SkeletonAssetConfig {
    std::uint32_t skeleton_asset_id = 0;
    std::string name;
    std::uint64_t content_hash = 0;
    std::string manifest_reference;
    std::string runtime_reference;
    std::vector<std::uint8_t> runtime_skeleton;
    std::vector<SkeletonManifestBoneConfig> bones;
    // Everything below comes from the authored <name>.rig.yaml beside the
    // generated files, and describes what the rig IS. Colliders are empty when
    // the rig declares none, which is what keeps per-bone collision opt-in.
    std::string forward_axis;
    std::string root_bone;
    std::string body_bone;
    std::uint32_t root_bone_index = 0;
    std::uint32_t body_bone_index = 0;
    // Knee hinge axis in the knee's own frame, one value for the whole rig.
    KernelVec3 knee_hinge_local{0.0f, 0.0f, 1.0f};
    std::vector<RigLegConfig> legs;
    std::vector<RigColliderConfig> colliders;
};

// How an actor walks one of its rig's legs. The leg's bones and bend geometry
// come from the rig; this is the tuning laid over them, keyed by the rig's leg
// id. gait_group is here because grouping is a gait choice, not a fact about
// the skeleton.
struct SkeletonLegConfig {
    std::string id;
    std::uint32_t gait_group = 0;
    float step_height_meters = 0.0f;
    float max_reach_ratio = 0.0f;
};

// The gameplay meaning an entity template gives to every collider on its rig.
// One setting for the whole rig, because the thing it answers -- whom these
// colliders belong to and what may hit them -- is the same for every bone.
struct SkeletonCollisionFlagsConfig {
    std::uint16_t hit_zone = 0;
    std::uint32_t purpose_flags = 0;
    std::uint32_t layer_mask = 0;
};

struct SkeletonBindingConfig {
    bool enabled = false;
    std::uint32_t skeleton_asset_id = 0;
    std::uint64_t content_hash = 0;
    std::uint32_t bone_count = 0;
    std::string runtime_asset;
    std::string source_manifest;
    std::string root_bone;
    std::string body_bone;
    std::uint32_t root_bone_index = 0;
    std::uint32_t body_bone_index = 0;
    std::string locomotion_type;
    std::string forward_axis;
    float input_deadzone = 0.0f;
    float step_threshold_meters = 0.0f;
    std::uint32_t step_duration_ticks = 0;
    std::uint32_t max_swinging_legs = 0;
    float body_follow_speed = 0.0f;
    float slope_alignment = 0.0f;
    float stance_crouch_meters = 0.0f;
    std::uint8_t foothold_query_type = KernelFootholdQueryType_None;
    float foothold_query_start_height_meters = 0.0f;
    float foothold_query_distance_meters = 0.0f;
    std::vector<KernelVec2> foothold_candidate_offsets;
    std::vector<SkeletonLegConfig> legs;
    std::vector<std::uint32_t> processing_order;
    // Applied to every collider the rig declares. Absent means the actor takes
    // no part in per-bone collision even if its rig describes some.
    bool has_collision_flags = false;
    SkeletonCollisionFlagsConfig collision_flags;
};

// actor `stagger:` block. threshold 0 (absent) means never staggered.
struct StaggerConfig {
    float threshold = 0.0f;
    float per_damage = 1.0f;
    float decay_per_tick = 0.0f;
    std::uint32_t decay_delay_ticks = 0;
    std::uint32_t duration_ticks = 0;
    std::uint32_t immunity_ticks = 0;
};

// A special attack (AI plan D16, sp_attack_templates/): a movement the kernel
// runs, joined to a hit. The kinds are a closed list, each one a kernel
// lockout: a leap lands and swings the agent's own weapon; a charge winds up
// and runs, carrying a contact weapon of its own. When it may be used -- its
// distance band and cooldown -- belongs to the skill that names it.
enum class SpAttackKind : std::uint8_t {
    kLeap = 0,
    kCharge = 1,
};

struct SpAttackTemplateConfig {
    std::uint32_t sp_attack_template_id = 0;
    std::string name;
    SpAttackKind kind = SpAttackKind::kLeap;
    // kLeap: the flight, and what it swings on the way down (on_landing).
    AgentLeapTuning leap;
    std::uint32_t on_landing_weapon_id = 0;
    // kCharge: the wind-up and the run; weapon_id is its contact weapon.
    AgentChargeTuning charge;
};

// One of an agent's skills (AI plan D13, `ai.skills`): something it can use,
// and when.
enum class AgentSkillType : std::uint8_t {
    kWeapon = 0,
    kSpAttack = 1,
    // An item the agent uses on itself (AI plan D13, P5): what a passive skill
    // was going to be, triggered by `when` instead of by a target in reach.
    kItem = 2,
};

struct AgentSkillConfig {
    AgentSkillType type = AgentSkillType::kWeapon;
    // kWeapon: a weapon id from the template's weapon_slots.
    std::uint32_t weapon_id = 0;
    // kSpAttack: an sp_attack template, by name.
    std::string sp_attack_ref;
    // when.range_meters, origin to origin. A max of zero is no limit.
    float range_min_meters = 0.0f;
    float range_max_meters = 0.0f;
    // `cooldown_ticks: n` or `{min, max}`: each use draws its cooldown from
    // min..max inclusive, so a crowd of one template does not swing in step.
    // A max of zero (a plain number) is a fixed cooldown.
    std::uint32_t cooldown_ticks = 0;
    std::uint32_t cooldown_max_ticks = 0;
    std::uint32_t weight = 1;
    // kItem: the item template, by name, and its id once resolved.
    std::string item_ref;
    std::uint32_t item_template_id = 0;
    // when, once and shared, the same for every skill type (W5b).
    AgentSkillCondition when;
    // Weapon skills only (W5b, M2): each commit of a multi-commit cast aims
    // at the next player in sight, in turn, starting with its target.
    bool spread = false;
    // Weapon skills only: `shots: {base, per_player, max}` ends a cast after
    // base + per_player x players in sight commits, at most max (its action
    // must cancel_on_release and allow max commits). Zero max: the action's.
    std::uint32_t shots_base = 0;
    std::uint32_t shots_per_player = 0;
    std::uint32_t shots_max = 0;
    // Weapon skills only: `rooted: true` plants its feet from the swing's
    // start to the end of its recovery, turning to keep the target in front
    // until `turn_lock_ticks` before the first commit. From there neither its
    // facing nor its aim moves, so whoever steps aside is missed.
    bool rooted = false;
    std::uint32_t turn_lock_ticks = 0;
};

// `boss_phases` (W5b, K1, M1, M5, K5): what a boss does as its health falls.
// Steps fire in order, each once, the first tick its health is below
// `below`; game_server's boss phase director runs them.
struct BossLocomotionConfig {
    // Zero keeps the template's ai.locomotion value.
    float stop_distance_meters = 0.0f;
    float resume_distance_meters = 0.0f;
    float retreat_trigger_meters = 0.0f;
};

struct BossPortalUnitConfig {
    std::string entity_template_ref;
    std::uint32_t entity_template_id = 0;
    std::uint32_t count = 0;
};

struct BossPortalsConfig {
    // base + per_player x players in the fight, at most max, each by one of
    // them (in turn); none while the boss casts one of quiet_weapons (M1).
    std::uint32_t base = 0;
    std::uint32_t per_player = 0;
    std::uint32_t max = 0;
    // Again this often for as long as the boss lives; 0: once.
    std::uint32_t every_ticks = 0;
    float ring_min_meters = 8.0f;
    float ring_max_meters = 12.0f;
    std::vector<BossPortalUnitConfig> units;
    bool any() const { return max != 0u && !units.empty(); }
};

struct BossPhaseStepConfig {
    float below = 0.0f;
    // Put on for the rest of the fight.
    std::string status_ref;
    std::uint32_t status_id = 0;
    // M5: a status with a health floor at `below` (W5a's
    // apply_damage_taken), put on as the boss is first seen and taken off
    // when the step's hold is over, so no single hit goes past it.
    std::string gate_ref;
    std::uint32_t gate_status_id = 0;
    // M1: the boss holds back (hold_status) this long from the step.
    std::uint32_t hold_ticks = 0;
    // While it holds: backs off from any player nearer than this (K5).
    float hold_retreat_meters = 0.0f;
    // Used on itself, once (50%: frozen ground).
    std::string item_ref;
    std::uint32_t item_template_id = 0;
    BossPortalsConfig portals;
    // From this step on (K5); all zero keeps what it had.
    BossLocomotionConfig locomotion;
    bool has_locomotion = false;
    // M3, server-wide: with the group full the step waits.
    std::string shared_group;
    std::uint32_t shared_max_active = 0;
    std::uint32_t shared_cooldown_ticks = 0;
};

struct BossPhasesConfig {
    std::vector<BossPhaseStepConfig> steps;
    // At full health, before any step (K5).
    BossLocomotionConfig locomotion;
    bool has_locomotion = false;
    std::string hold_status_ref;
    std::uint32_t hold_status_id = 0;
    std::string portal_ref;
    std::uint32_t portal_template_id = 0;
    std::vector<std::uint32_t> quiet_weapon_ids;
    // M4: the status (damage taken x1.5) put on as one of these weapons'
    // actions goes into recovery: the opening after a slam or a big spell.
    std::string opening_status_ref;
    std::uint32_t opening_status_id = 0;
    std::vector<std::uint32_t> opening_weapon_ids;
    // Doors open at once, over every boss (M3).
    std::uint32_t max_open_portals = 4;
    // Units the doors of every boss have out and alive at once, those still
    // behind an open door counted; a wave that would go past it opens fewer
    // doors, or none. 0: no ceiling (2026-12-18 issue 24: 20% had none).
    std::uint32_t max_live_units = 0;
    bool any() const { return !steps.empty(); }
};

// actor `riding:`. The kernel seats the pair and throws the rider once the
// mount staggers, slips, dies or is gone; the statuses are how a skill asks
// (`when: {status: ...}` / `missing_status`), and are on for as long as it
// rides.
struct AgentRidingConfig {
    std::string mount_ref;
    std::uint32_t mount_template_id = 0;
    std::string rider_status_ref;
    std::uint32_t rider_status_id = 0;
    std::string mount_status_ref;
    std::uint32_t mount_status_id = 0;
    // How long a thrown rider is down.
    std::uint32_t thrown_ticks = 0;
    // A weapon it carries, 0 for none: as that one's cast commits, a new mount
    // is made where it stands and it is on it. Its skill's cooldown runs from
    // the throw.
    std::uint32_t summon_weapon_id = 0;
    // The mount is gone with its rider, rather than fighting on alone.
    bool mount_dies_alone = false;

    bool any() const { return !mount_ref.empty(); }
};

// prop `terminal_menu:` (GAME_SERVER_UI_TERMINAL_MENU): what activating it
// offers and the server then makes (TerminalDirector). A category lists items,
// each put on the ground by the terminal, or squads, each put out ahead of it.
struct TerminalUnitConfig {
    std::string entity_template_ref;
    std::uint32_t entity_template_id = 0;
    std::uint32_t count = 1;
    // Every one of them arrives on one of these.
    std::string mount_ref;
    std::uint32_t mount_template_id = 0;
};

struct TerminalEntryConfig {
    // A squad's, shown as written; the client names an item itself.
    std::string name;
    std::string item_template_ref;
    std::uint32_t item_template_id = 0;
    std::vector<TerminalUnitConfig> units;
    float spacing_meters = 2.5f;

    // Mounts count: they are enemies of their own.
    std::uint32_t agent_count() const {
        std::uint32_t agents = 0;
        for (const TerminalUnitConfig& unit : units) {
            agents += unit.count * (unit.mount_ref.empty() ? 1u : 2u);
        }
        return agents;
    }
};

struct TerminalCategoryConfig {
    std::string name;
    std::vector<TerminalEntryConfig> entries;
};

struct TerminalMenuConfig {
    std::vector<TerminalCategoryConfig> categories;
    // Enemies alive in the terminal's scene at once, whoever made them.
    std::uint32_t max_live_enemies = 0;
    float spawn_distance_meters = 0.0f;

    bool any() const { return !categories.empty(); }
    bool spawns() const { return max_live_enemies != 0u; }
};

// `training_target:` on a prop or an agent: something to shoot at that is never
// used up. status keeps its last health from being taken; restore_ticks after
// it is down to that, it is full again. return_ticks (agents): thrown off its
// place, it is put back once it has been still that long.
struct TrainingTargetConfig {
    std::string status_ref;
    std::uint32_t status_id = 0;
    std::uint32_t restore_ticks = 0;
    std::uint32_t return_ticks = 0;

    bool any() const { return !status_ref.empty(); }
};

// `rolling:` on a prop: it rolls round the middle of its scene without stopping
// (RollingDirector), at the distance it was made at, held between the two radii.
struct RollingConfig {
    float speed_meters_per_second = 0.0f;
    float min_radius_meters = 0.0f;
    float max_radius_meters = 0.0f;

    bool any() const { return speed_meters_per_second > 0.0f; }
};

struct ActorTemplateConfig {
    std::uint32_t actor_template_id = 0;
    std::string name;
    std::uint16_t entity_type = 0;
    std::uint16_t actor_type = 0;
    bool server_only = false;
    KernelVec3 transform_position{};
    std::uint32_t collider_template_id = 0;
    EntityHealthDefinition health{};
    KernelVec3 hitbox_center{};
    KernelVec3 hitbox_half_extents{};
    float move_speed_meters_per_second = 0.0f;
    std::uint8_t movement_controller_type = KernelMovementControllerType_None;
    std::uint32_t movement_collider_template_id = 0;
    KernelVec3 movement_gravity{0.0f, -9.81f, 0.0f};
    float movement_max_slope_degrees = 50.0f;
    float movement_step_height = 0.4f;
    float movement_ground_probe_distance = 0.25f;
    float movement_ground_snap_distance = 0.5f;
    float movement_max_yaw_degrees_per_second = 0.0f;
    // movement.sprint (ABI 111, docs/SLIP_SPRINT_STAMINA_PLAN.md §3): absent,
    // the actor only runs at move_speed_meters_per_second.
    float movement_sprint_speed_meters_per_second = 0.0f;
    std::uint16_t movement_sprint_ticks = 0;
    std::uint16_t movement_sprint_recover_ticks = 0;
    float force_resistance = 0.0f;
    // actor `immune_to:`, KERNEL_IMMUNE_EFFECT_* bits.
    std::uint32_t immune_effects = 0;
    // actor `body_boxes:`: what it is hit on and blocks players with, in place
    // of its collider_template, which is then its bounds.
    std::vector<KernelBodyBoxDefinition> body_boxes;
    // actor `seat:`: where another actor rides it, from its own origin.
    bool has_seat = false;
    KernelVec3 seat_offset{0.0f, 0.0f, 0.0f};
    // actor `riding:`: what this agent may be put on (a spawn source's
    // `mount:`), and what being there does.
    AgentRidingConfig riding;
    TerminalMenuConfig terminal_menu;
    TrainingTargetConfig training_target;
    RollingConfig rolling;
    StaggerConfig stagger{};
    // actor `knockdown:` block. Ticks a knockback that lands keeps the actor
    // down -- rooted, refusing new actions -- before it may move again. Zero
    // (absent) releases it on landing.
    std::uint32_t knockdown_recovery_ticks = 0;
    // A building's `shelter:` block; props only. See
    // KernelEntityTemplateDefinition::shelter_capacity / _hides_occupants.
    std::uint32_t shelter_capacity = 0;
    std::uint32_t shelter_hides_occupants = 0;
    // A KernelDeathPolicy; Default leaves it to the kernel (players dormant).
    std::uint32_t death_policy = KernelDeathPolicy_Default;
    // KERNEL_MOVEMENT_LAYER_* bits; 0 keeps the engine default.
    std::uint32_t movement_collision_mask = 0u;
    // controller: hover only.
    float movement_hover_height_meters = 0.0f;
    float movement_hover_vertical_speed_meters_per_second = 0.0f;
    std::array<std::uint32_t, KERNEL_MAX_WEAPON_SLOTS> weapon_ids{};
    std::uint8_t weapon_slot_count = 0;
    std::uint8_t active_weapon_slot = 0;
    std::uint16_t inventory_slot_capacity = 0;
    std::vector<InventorySlotConfig> inventory_slots;
    // A loadout camp's offer (design D24): each entry is one choice that fills
    // one inventory slot when picked, and may be picked more than once. Props
    // only; empty for anything that is not a loadout camp.
    std::vector<InventorySlotConfig> loadout_options;
    // The weapon items a loadout camp offers (D5); a player picks at most one
    // per category. Quantity is always 1.
    std::vector<InventorySlotConfig> loadout_weapon_options;
    // A temporary camp's stock (D7, D8): each entry fills one slot of a
    // container the camp owns, made when the camp appears. Shared, finite and
    // take-only; seen only by whoever is inside (K9). Props with a shelter
    // only.
    std::vector<InventorySlotConfig> camp_stock;
    std::uint16_t animation_idle = 0;
    std::uint16_t animation_chasing = 0;
    AgentSentryConfig sentry{};
    // Only read when ai_controller_type is Chaser; the perception and attack
    // half of a chaser comes from `sentry`.
    AgentChaseTuning chaser{};
    AgentSquadTuning squad{};
    AgentLeashTuning guard{};
    AgentLeashTuning patrol{};
    // behaviors.hunter (AI plan P6).
    AgentHunterTuning hunter{};
    // behaviors.lock_target (docs/AI_BEHAVIOR_PLAN.md §5.1).
    AgentLockTargetTuning lock_target{};
    // ai.remote_command.min_switch_interval_ticks (B11): how soon after one
    // agent command changed its behavior another may. Player-side only.
    std::uint32_t remote_command_min_switch_interval_ticks = 10;
    // behaviors.follow (docs/SUMMON_FOLLOW_PLAN.md §6).
    AgentFollowTuning follow{};
    // ai.summon.max_per_owner (Q5): how many of a player's summons may be
    // alive at once; one more and the oldest goes. Zero is no limit and not
    // a summon. Player-side only.
    std::uint32_t summon_max_per_owner = 0;
    // ai.skills, as authored. Resolved into the weapon, attack range, leap and
    // charge above once every sp_attack template is known.
    std::vector<AgentSkillConfig> skills;
    BossPhasesConfig boss_phases;
    // Authored on the template, run by game_server, never sent to the
    // kernel -- the same shape as the ai.* blocks above.
    SpawnerConfig spawner{};
    KernelAgentVisionConfig vision{};
    std::uint32_t ai_controller_type = KernelAiControllerType_None;
    // ai.default_behavior (docs/AI_BEHAVIOR_PLAN.md B8).
    AgentControllerRole default_controller_role = AgentControllerRole::kNone;
    // Never moves on its own: exactly the sentries.
    bool ai_stationary = false;
    std::uint32_t ai_tick_interval = 1;
    AuthoredDirectorKind director_kind = AuthoredDirectorKind::kNone;
    std::uint32_t director_spawn_target_count = 0;
    std::uint32_t director_spawn_entity_template_id = 0;
    std::uint32_t director_spawn_actor_template_id = 0;
    std::string director_spawn_entity_template_ref;
    KernelVec3 director_spawn_position{};
    float director_spawn_radius = 0.0f;
    std::uint32_t director_spawn_seed = 1;
    // director.spawn.controller (world_rule): a role, and a route as offsets
    // from each agent's spawn point.
    AgentControllerSpec director_spawn_controller;
    struct GameRuleNodeConfig {
        std::uint32_t node_id = 0;
        std::string id;
        std::uint32_t condition_type = 0;
        std::uint32_t condition_count = 0;
        std::uint32_t group_id = 0;
        std::string group;
        bool has_spawn_effect = false;
        std::uint32_t spawn_count = 0;
        std::string spawn_entity_template_ref;
        std::uint32_t spawn_entity_template_id = 0;
        KernelVec3 spawn_position{};
        // spawn_group.at, in place of position: found on the generated map.
        std::vector<GameRuleSpawnAnchor> spawn_at;
        float spawn_radius = 0.0f;
        std::uint32_t spawn_seed = 1;
        // spawn_group.behavior: a role and/or a world-space route, which a
        // patrol walks pathed over the navmesh and ping-ponged.
        AgentControllerSpec spawn_controller;
        // spawn_group.mount: every member arrives on one of these.
        std::string spawn_mount_ref;
        std::uint32_t spawn_mount_template_id = 0;
        std::uint32_t hold_ticks = 0;
        float hold_radius = 0.0f;
        KernelVec3 hold_offset{};
        std::uint32_t wait_ticks = 0;
        // `unlock: {type: guards}` and `reward:`, resolved with the rule; a
        // hold is hold_ticks whichever way it is written. The old
        // condition.hold_reward is a reward of a weapon item.
        GameRuleGuardsConfig guards;
        GameRuleRewardConfig reward;
        bool reward_must_be_weapon = false;
        GameRuleAssaultConfig assault;
        bool patrols_last_stage = false;
        // `patrol_combat: true`: players in this node's hold are in combat
        // for point-budget patrols.
        bool patrol_combat = false;
        // `boss: {entity_template, distance, time_limit_ticks, combat_radius}`:
        // see GameRuleBossConfig; the template resolved with the rule.
        std::string boss_entity_template_ref;
        GameRuleBossConfig boss;
        // `optional: true`: the mission is done without this node.
        bool optional = false;
        std::vector<std::string> next_refs;
        std::vector<std::uint32_t> next_node_ids;
    };
    std::vector<GameRuleNodeConfig> game_rule_nodes;
    // graph.altars, but for the reward items, resolved with the rule.
    GameRuleAltarsConfig game_rule_altars;
    // graph.hold_drops: {item, count}, resolved with the rule.
    std::string game_rule_hold_drop_ref;
    std::uint32_t game_rule_hold_drop_count = 0;
    TriggerBindingConfig activated_trigger;
    TriggerBindingConfig collision_trigger;
    std::uint32_t collision_trigger_mask = KERNEL_COLLISION_MASK_NONE;
    TriggerBindingConfig health_depleted_trigger;
    TriggerBindingConfig destroy_entity_trigger;
    // A trigger volume (ABI 103); props only. physics.trigger_collider_template
    // and triggers.on_enter / on_overlap / on_exit, which share one
    // collision_mask and one instigators.
    std::uint32_t trigger_collider_template_id = 0;
    TriggerBindingConfig enter_trigger;
    TriggerBindingConfig overlap_trigger;
    TriggerBindingConfig exit_trigger;
    std::uint32_t overlap_trigger_mask = KERNEL_COLLISION_MASK_NONE;
    std::uint32_t overlap_trigger_instigators = KernelOverlapInstigators_Actors;
    // A `portal:` block (ABI 103); props only. exit_template is resolved by
    // name into portal.exit_entity_template_id once every template is loaded.
    KernelPortalDefinition portal{};
    std::string portal_exit_template_ref;
    KernelPropDefinition prop{};
    SkeletonBindingConfig skeleton;
};

using EntityTemplateConfig = ActorTemplateConfig;

struct WeaponCatalogConfig {
    std::uint32_t catalog_version = 8;
    std::uint64_t catalog_hash = 0;
    std::array<bool, kWeaponIdCount> configured{};
    std::array<KernelWeaponMechanicsDefinition, kWeaponIdCount> definitions{};
    std::array<std::string, kWeaponIdCount> names{};
    std::array<std::uint8_t, kWeaponIdCount> projectile_sync_modes{};
    std::array<std::uint32_t, kWeaponIdCount> collider_template_ids{};
    // `category:` 0..KERNEL_WEAPON_CATEGORY_COUNT-1, the group a weapon item of
    // this weapon is shown under. Numbers, not names: the same groups serve
    // wands and guns. Needed only by weapons a weapon item names.
    std::array<bool, kWeaponIdCount> has_category{};
    std::array<std::uint8_t, kWeaponIdCount> categories{};
    // `harmless: true`: it hurts nobody (Jump, Teleport), so a player using
    // it is not firing at anyone (playtest 2026-12-18 item 21).
    std::array<bool, kWeaponIdCount> harmless{};
    // `destroy_when_empty: true`: a weapon item of it is destroyed once its
    // last round is cast, no mp potion refills it, and a demo's
    // unlimited_reserve passes it over (WA3, 2026-12-26).
    std::array<bool, kWeaponIdCount> destroy_when_empty{};
};

struct ActionTemplateConfig {
    std::string name;
    KernelActionTemplateDefinition definition{};
    std::string source_path;
    std::uint32_t source_kind = KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_UNKNOWN;
    std::uint32_t commit_interval_line = 0;
    std::uint32_t commit_interval_column = 0;
};

struct ColliderTemplateConfig {
    std::string name;
    KernelColliderTemplateDefinition definition{};
};

struct ColliderBindingConfig {
    KernelColliderBindingDefinition definition{};
};

struct ColliderCatalogConfig {
    std::vector<ColliderTemplateConfig> templates;
    std::vector<ColliderBindingConfig> bindings;
};

struct ActionGraphParameterConfig {
    std::string name;
    bool has_default = false;
    std::string default_value;
    std::optional<KernelVec3> default_vec3;
    // parameters.strength authored as [horizontal, vertical]. Present only for
    // the list form; the scalar form leaves this empty and keeps meaning what
    // it always meant.
    std::optional<std::array<float, 2>> default_strength_pair;
};

struct ActionGraphActionConfig {
    std::string action_type;
    std::string projectile_template_parameter;
    std::string entity_template_parameter;
    std::string position_parameter;
    std::string direction_parameter;
    std::string owner_parameter;
    std::string target_parameter;
    std::string amount_parameter;
    std::string strength_parameter;
    std::string status_parameter;
    std::string operation_parameter;
    std::string value_parameter;
    std::uint32_t lockout_ticks = 0;
    // Set when lockout_ticks is authored as params.<name>; the binding then
    // supplies the number and lockout_ticks above is unused.
    std::string lockout_ticks_parameter;
    // apply_impulse only: a falling target stops falling first. Literal or
    // params.<name>, as lockout_ticks.
    bool cancel_fall = false;
    std::string cancel_fall_parameter;
    // Any action but spawn_projectile and lock_strike (ABI 110): runs it
    // possibility_percent times in 100; 0 is unauthored and always runs it.
    // possibility_parameter is set when it is authored as params.<name>.
    std::uint8_t possibility_percent = 0;
    std::string possibility_parameter;
    // apply_damage only: the stagger meter the hit adds. Absent derives it
    // from the damage through the target's per_damage.
    std::optional<float> stagger;
    std::string item_template_ref;
    std::uint32_t quantity = 0;
    std::uint32_t condition_type = KernelActionConditionType_Always;
    // spawn_projectile only. Literals authored on the graph action; see
    // KernelActionDefinition for what they mean.
    std::uint32_t spawn_lifetime_ticks = 0;
    std::uint32_t repeat_count_min = 0;
    std::uint32_t repeat_count_max = 0;
    float repeat_scatter_radius = 0.0f;
    // `line_spacing` in place of `scatter_radius`: the field above, and its
    // parameter below, hold the spacing.
    bool repeat_line = false;
    // `scatter_shape: cylinder`: as high as scatter_radius, not a flat disc.
    bool repeat_cylinder = false;
    std::uint32_t repeat_stagger_lifetime_ticks = 0;
    // Set when the matching field above is authored as params.<name>; the
    // binding then supplies it. A bound count is one number or [min, max].
    std::string spawn_lifetime_ticks_parameter;
    std::string repeat_count_parameter;
    std::string repeat_scatter_radius_parameter;
    std::string repeat_stagger_lifetime_ticks_parameter;
    // lock_strike only (docs/LOCK_STRIKE_ACTION_PLAN.md). The volume is a
    // graph parameter naming a collider template, as projectile_template_parameter
    // names its shot; mode ("instant" or "missile") and origin_lift are
    // literals, or params.<name> (their *_parameter set) for the binding to
    // supply.
    std::string collider_parameter;
    std::string lock_mode;
    std::string lock_mode_parameter;
    float lock_origin_lift = 1.0f;
    std::string lock_origin_lift_parameter;
    // `repeat: {interval_ticks, count}`: taken count times, interval_ticks
    // apart. Count 0 or 1 is once. Each a literal or params.<name>.
    std::uint32_t lock_repeat_count = 0;
    std::uint32_t lock_repeat_interval_ticks = 0;
    std::string lock_repeat_count_parameter;
    std::string lock_repeat_interval_ticks_parameter;
    // ABI 110 (I2): `count: [min, max]`, picked per run; zero max is the
    // fixed count above.
    std::uint8_t lock_repeat_count_min = 0;
    std::uint8_t lock_repeat_count_max = 0;
    // ABI 110 (I2): `target: event.target`, the one actor every strike of the
    // run is at, with no search.
    std::string lock_target_parameter;
    // apply_pull only. The anchor is a graph parameter for TO_POINT, and
    // direction_parameter is reused for ALONG. Each number is a literal, or
    // params.<name> (its *_parameter set) for the binding to supply. See
    // KernelActionDefinition's pull_* fields.
    std::string anchor_parameter;
    std::uint32_t pull_mode = KERNEL_PULL_MODE_TO_POINT;
    float pull_distance = 0.0f;
    std::uint32_t pull_airtime_ticks = 0;
    float pull_max_speed = 0.0f;
    float pull_strength = 0.0f;
    std::string pull_distance_parameter;
    std::string pull_airtime_ticks_parameter;
    std::string pull_max_speed_parameter;
    std::string pull_strength_parameter;
    // apply_status only: a literal or params.<name> (status_strength_parameter
    // set). Zero is none.
    float status_strength = 0.0f;
    std::string status_strength_parameter;
    // apply_suspend_movement only: literals, like apply_pull's numbers. See
    // KernelActionDefinition's suspend_* fields.
    float suspend_rise_speed = 0.0f;
    float suspend_drift_speed = 0.0f;
    // apply_hover_movement only: literals, as the suspension's are. See
    // KernelActionDefinition's hover_* fields.
    float hover_height_meters = 0.0f;
    float hover_vertical_speed = 0.0f;
    // apply_slip only: literals. See KernelActionDefinition's slip_* fields.
    float slip_run_distance_meters = 0.0f;
    float slip_slide_distance_meters = 0.0f;
    std::uint16_t slip_grace_ticks = 0;
    std::uint16_t slip_recover_ticks = 0;
    std::uint16_t slip_fall_ticks = 0;
    std::uint16_t slip_slide_ticks = 0;
    std::uint16_t slip_immune_ticks = 0;
    // apply_damage_taken only: literals. Sent as KernelActionDefinition's
    // modifier_value and reserve_refill_percent.
    float damage_taken_multiplier = 1.0f;
    std::uint16_t health_floor_percent = 0;
    // open_ui only: which interface the building offers, as a literal or
    // params.<name>; see KernelActionDefinition::ui_id.
    std::uint32_t ui_id = 0;
    std::string ui_id_parameter;
    // refill_weapon_reserve only: exactly one is non-zero. See
    // KernelActionDefinition::reserve_refill_count.
    std::uint16_t reserve_refill_count = 0;
    std::uint16_t reserve_refill_percent = 0;
    // Set when count or percent is authored as params.<name>.
    std::string reserve_refill_count_parameter;
    std::string reserve_refill_percent_parameter;
    // spawn_entity only: a KERNEL_SPAWN_PLACEMENT_*, authored as
    // `placement: exact | clear` or params.<name>.
    std::uint32_t spawn_placement = KERNEL_SPAWN_PLACEMENT_EXACT;
    std::string spawn_placement_parameter;
};

struct ActionGraphTemplateConfig {
    std::string id;
    std::vector<ActionGraphParameterConfig> parameters;
    std::vector<ActionGraphActionConfig> actions;
};

struct StatusEffectTemplateConfig {
    std::uint32_t status_effect_id = 0;
    std::string name;
    std::uint32_t channel_id = 0;
    std::string channel_name;
    std::uint32_t duration_ticks = 0;
    std::uint32_t interval_ticks = 0;
    std::uint8_t replacement_policy =
        KernelStatusEffectReplacementPolicy_Replace;
    std::uint16_t max_stacks = 1u;
    bool refresh_on_stack = false;
    TriggerBindingConfig on_apply_trigger;
    TriggerBindingConfig on_tick_trigger;
    TriggerBindingConfig on_expire_trigger;
};

struct ItemTemplateConfig {
    std::string name;
    std::string entity_template_ref;
    // `weapon:` -- the weapon template this item is; empty for anything else.
    std::string weapon_ref;
    std::string charge_field_ref;
    TriggerBindingConfig item_used_trigger;
    // `capabilities: [healing]` -- the item restores health when used, so a
    // client's heal key and potion slot pick it. Read by the client from the
    // catalog only: no kernel capability bit.
    bool healing = false;
    KernelItemTemplateDefinition definition{};
};

using ProjectileTriggerBindingConfig = TriggerBindingConfig;

struct ProjectileTemplateConfig {
    std::string name;
    KernelProjectileTemplateDefinition definition{};
    ProjectileTriggerBindingConfig projectile_impact_trigger;
    ProjectileTriggerBindingConfig expired_trigger;
    // on_expired's spawn_entity actions, by index, with the entity template
    // each names. Projectiles load before entities, so the ids are filled in
    // once those have loaded.
    std::vector<std::pair<std::size_t, std::string>> expired_entity_spawns;
};

struct PropPopulationRuleConfig {
    std::string name;
    KernelPropPopulationRuleDefinition definition{};
};

// `terrain:` -- a generated map (docs/KERNEL_TERRAIN_GENERATION_PLAN.md,
// implementation plan P3). Its stamps (stamp_template_dir) and ground maps are
// read into `library` by the catalog loader; the recipe that places them is
// cooked into the bundle at recipe_entry_path (or generated by a server that
// has none), and terrain_catalog.h turns it into the static collision scene
// and the navmesh.
// A point on a stamp, in metres from its own low corner before it is turned.
struct StampSiteConfig {
    float x = 0.0f;
    float z = 0.0f;
};

// One thing a stamp site may hold (docs/LEVEL_AUTHORING_TOOLS_PLAN.md §3.2),
// with the site's position, rotation and grounded filled in where the option
// names none. In the stamp's own frame: metres from its low corner, y from its
// border, before the placement's turn and mirror.
struct StampSiteOptionConfig {
    std::uint32_t weight = 1;
    // Empty: this option puts nothing there.
    std::string entity_template;
    std::uint32_t entity_template_id = 0;  // resolved once entity templates load
    KernelVec3 position{};
    KernelQuat rotation{0.0f, 0.0f, 0.0f, 1.0f};
    bool grounded = true;
    // Non-empty: the place is also recorded under this name (level_sites),
    // where a game_rule spawn_group `at: {site: ...}` finds it. With no
    // entity_template the option is a bare named place.
    std::string tag;
    // Above 0, with a tag only: the radius of a hold that stands on this place,
    // instead of the game_rule's own hold_radius. Sized with the stamp it is in.
    float hold_radius = 0.0f;
};

// A site draws one of its options per placed stamp.
struct StampSiteDefinition {
    std::string name;
    std::vector<StampSiteOptionConfig> options;
};

// How many of a template one map may hold, across every stamp placed on it.
struct StampPlacementLimit {
    std::string entity_template;
    std::uint32_t entity_template_id = 0;
    std::uint32_t min = 0;
    std::uint32_t max = 0xffffffffu;
};

// What a stamp puts on the map beyond its heights.
struct StampContentConfig {
    // False: the stamp authors no `sites:`, and a level's nests fall back to
    // its centre as before.
    bool has_sites = false;
    std::vector<StampSiteDefinition> sites;
    std::vector<StampPlacementLimit> per_map_limits;
    std::vector<KernelPlayerBarrierBox> player_barriers;  // stamp frame
    // `biomes: {<biome>: [<feature>, ...]}` (docs/BIOME_FRAMEWORK_SPEC.md §9,
    // D7c): on a biome map, the features whose zones the stamp may stand in
    // (by its footprint's centre); a biome it does not name, nowhere. Absent:
    // anywhere, on any map. Painted maps ignore it.
    bool has_biomes = false;
    struct BiomeFeatures {
        std::string biome;                       // a biome template's name
        std::vector<std::string> feature_names;  // as tagged
        // Their catalog feature ids, resolved against the biome template's
        // `features:` when a biome scene reads the templates (biome T2).
        std::vector<std::uint8_t> features;
    };
    std::vector<BiomeFeatures> biomes;
    // Whether the stamp may stand on `feature`'s zone of a `biome` map.
    bool allows(const std::string& biome, std::uint8_t feature) const {
        if (!has_biomes) return true;
        for (const BiomeFeatures& b : biomes)
            if (b.biome == biome) return std::find(b.features.begin(), b.features.end(), feature) != b.features.end();
        return false;
    }
};

// `terrain.seed: -1`: the server picks a seed each time the map is opened,
// and sends clients the resulting recipe.
constexpr std::int32_t kTerrainSeedRandom = -1;

struct TerrainCatalogConfig {
    bool enabled = false;
    std::string recipe_entry_path;
    std::int32_t seed = 1;
    // Map size, terrace, detail and ring slope; no placements.
    terrain::TerrainRecipe base;
    terrain::LayoutParams layout;
    std::int32_t min_stamp_count = 0;
    std::int32_t max_retries = 8;
    terrain::AcceptRules accept;
    float playable_margin_meters = 0.0f;
    terrain::TerrainLibrary library;
    std::vector<std::uint32_t> stamp_template_ids;   // per library stamp, ascending
    std::vector<StampContentConfig> stamp_contents;  // per library stamp
    std::vector<std::uint8_t> fallback_recipe;       // NKTR, optional
    // `stamps.require[].canopy`: min to max of a required stamp's count stand
    // on canopy platforms instead, as bare places tagged `tag`. The layout
    // seed draws how many, once for all its tries, so a hard map is drawn
    // again rather than quietly given fewer; the recipe holds the stamps that
    // are left, and the rest of count is what went up.
    struct RequiredOnCanopy {
        std::uint32_t stamp = 0;                     // index into the library
        std::int32_t count = 0;                      // of the stamp, ground and canopy
        std::int32_t min = 0, max = 0;
        std::uint8_t layer = 1;
        float min_radius = 0.0f;                     // metres
        float apart_m = 0.0f;                        // in plan, to the others of this stamp
        std::string tag;
        std::int32_t drawn = -1;                     // how many go up, already drawn (roll_altars); -1: from the seed
        bool by_altars = false;                      // a game rule's `altars:` draws count and drawn
    };
    std::vector<RequiredOnCanopy> required_on_canopy;
    // `placements:` (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G5): a hand-placed map,
    // composed from exactly these instead of the layout.
    std::optional<std::vector<terrain::FixedPlacement>> fixed_placements;
    // `biome: {pick: [{type, weight}]}` (docs/BIOME_FRAMEWORK_SPEC.md §7, D7):
    // the ground is a program the server rolls (terrain_biome_roll.h) for one
    // biome drawn by weight from the layout seed; empty: the painted
    // ground_maps. Biome ids are terrain::BiomeId.
    struct BiomePick {
        std::uint16_t biome = 0;
        std::uint32_t weight = 1;
        terrain::BiomeTemplate biome_template;   // the catalog's biome_templates/ entry (D7b)
    };
    std::vector<BiomePick> biome_pick;
    // `stamps: {density, min, max, min_share}` (§8.2): counts by usable area,
    // held within [min, max]; density 0 = `count` / `min_count`.
    double stamp_density_m2 = 0.0;
    double stamp_min_share = 0.83;
    std::int32_t stamp_count_min = 0;
    std::int32_t stamp_count_max = 0;
    // `grounds: {max, stamp_retries}` (§8.1): the two-tier retry; a biome
    // scene's later grounds re-roll the program.
    std::int32_t max_grounds = 1;
    std::int32_t stamp_retries_per_ground = 3;
};

// One of the catalog's `scene_templates` (docs/SCENE_TABLE_PLAN.md S2): a
// map a level slot can be loaded with. Only its name and its overlay, as YAML
// text, are kept with the catalog; the overlay is resolved into a whole config
// on demand (load_scene_template_config_from_*), so loading a catalog never
// pays for -- or needs the files of -- maps it is not playing.
struct SceneTemplateRef {
    std::uint16_t id = 0;  // the file's; what goes on the wire
    std::string name;
    std::string display_name;
    std::string description;
    std::string overlay_yaml;
    // It has a level: block, so a player may pick it from the level list.
    bool is_level = false;
};

struct StaticCollisionSceneConfig {
    // Empty with `terrain:`, whose composed heightfield is the scene.
    std::string entry_path;
    std::uint32_t scene_id = 0;
    std::uint32_t collider_id = 0;
    std::uint32_t collision_layer = 0;
};

// A prop game_server puts in the world once the server is running, before any
// mission does -- the initial camp. A stand-in for the scene file that will
// place a map's fixed props; authored as `scene_props:` at catalog top level.
struct ScenePropConfig {
    std::uint32_t entity_template_id = 0;
    KernelVec3 position{};
    // catalog_version 21 (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G1). Identity
    // unless authored; normalised at load.
    KernelQuat rotation{0.0f, 0.0f, 0.0f, 1.0f};
    // When set, finish_scene_placement puts position.y on the ground under
    // (x, z) and refuses a prop that has none. Off by default: a y the author
    // measured stays exactly where it was.
    bool grounded = false;
};

// `map_edge_barrier:` (catalog_version 21, plan G2): player barriers along the
// map's rectangle, laid out by finish_scene_placement from the ground at the
// edge -- each segment's wall reaches `height` above the highest ground in it.
// A block present is on; `enabled: false` turns it off and keeps the rest.
// One end of the way between the camp and a level (docs/PORTAL_PLAN.md 6.7):
// where it stands and the way a player walks through it, level, unit length.
struct SceneGatePose {
    bool authored = false;
    KernelVec3 position{0.0f, 0.0f, 0.0f};
    KernelVec3 forward{1.0f, 0.0f, 0.0f};
    // An arrival's exit prop turned so (Kernel_ServerCreatePortalWithExitRotation),
    // roll and pitch included; unset: turned to forward.
    bool has_rotation = false;
    KernelQuat rotation{0.0f, 0.0f, 0.0f, 1.0f};
    // False: kept at its height (a hatch hanging over a drop, a gate up on a
    // canopy's deck), not set on the ground by finish_scene_placement.
    bool grounded = true;
};

// How a terrain level's arrival was chosen (level_arrival.h).
enum class SceneArrivalKind : std::uint8_t {
    kDefault = 0,     // authored, or no navmesh to choose with (a client)
    kStamp = 1,       // the map's entrance stamp
    kGround = 2,      // (a) the upright exit on flat ground
    kFlatHatch = 3,   // (c) lying flat, face up
    kSkyHatch = 4,    // (b) hanging face down over the landing point
};

// A scene's `level_gate:`. `entrance` is the level gate that leads out of this
// scene -- the camp's into the party's level, a level's back to the camp --
// and `arrival` is where those coming in from the other scene step out. Either
// may be left out: finish_scene_placement puts an unauthored entrance 3 m
// along +x from the player spawn, facing +x, and an unauthored arrival on the
// spawn, facing -x (away from the entrance), then sets both on the ground.
// Unity's Euler angles in degrees, applied roll (about z), then pitch (about
// x), then yaw (about y): the numbers read as in Unity's inspector.
struct EulerDegrees {
    float roll = 0.0f;
    float pitch = 0.0f;
    float yaw = 0.0f;
};
// q = yaw (y) * pitch (x) * roll (z); a prefab's front is its local +z.
KernelQuat euler_rotation(const EulerDegrees& e);

// `level_gate.arrival_choice:` -- how a terrain level picks its arrival when
// the scene authors none (level_arrival.h). The defaults are the root
// catalog's; a scene template overrides any of them.
struct LevelArrivalParams {
    EulerDegrees ground{0.0f, 0.0f, -90.0f};       // upright, front to -x
    EulerDegrees flat_hatch{0.0f, -90.0f, -90.0f}; // front up, top to -x
    EulerDegrees sky_hatch{0.0f, 90.0f, -90.0f};   // front down, top to -x
    float sky_hatch_height_meters = 4.0f;
    // (c) the flat hatch lies this far over the ground; above 0 it is not set
    // on the ground and its arrivals drop out of it, as from the sky hatch.
    float flat_hatch_height_meters = 2.5f;
    float flat_radius_meters = 12.0f;               // (a) ground gate: within this...
    float flat_range_meters = 1.0f;                 //     ...the ground stays within this
    float hatch_radius_meters = 1.5f;               // (c) flat hatch: within this...
    float hatch_range_meters = 0.6f;                //     ...the ground stays within this
    float stamp_reach_radius_meters = 2.0f;         // the entrance stamp's ground to the navmesh
};

struct LevelGateConfig {
    SceneGatePose entrance;
    SceneGatePose arrival;
    LevelArrivalParams arrival_choice;
    // Set once the unauthored ends are filled in (fill_level_gate_defaults).
    bool resolved = false;
    SceneArrivalKind arrival_kind = SceneArrivalKind::kDefault;
};

struct MapEdgeBarrierConfig {
    bool enabled = false;
    float height_meters = 4.0f;
    float thickness_meters = 1.0f;
    // Along each edge; grown when the map's perimeter would need more boxes
    // than a slot takes.
    float segment_meters = 6.0f;
    // How far inside the rectangle the wall's outer face stands.
    float inset_meters = 0.0f;
};

// An item lying on the map from the start (`scene_items:`), placed alongside
// the scene props. A weapon item placed so is a map weapon
// (KERNEL_DROP_TAG_MAP_WEAPON): it survives a loadout being reapplied.
struct SceneItemConfig {
    std::string item_template_ref;
    std::uint32_t item_template_id = 0;
    std::uint32_t quantity = 1;
    KernelVec3 position{};
};

struct ReinforceBudgetConfig {
    std::uint32_t max_live_agents = 0;
};

struct AgentBudgetConfig {
    std::uint32_t max_live_agents = 0;
};

// A route an agent command may send a patrol along (docs/AI_BEHAVIOR_PLAN.md
// B15): authored here by name, chosen by id, so a client names a route and
// never sends waypoints of its own. World space.
struct AgentRouteConfig {
    std::uint16_t id = 0;
    std::string name;
    std::vector<KernelVec3> waypoints;
};

struct GameServerGameplayConfig {
    WeaponCatalogConfig weapons;
    std::vector<ActionTemplateConfig> action_templates;
    PlayerGameplayDefinition player;
    // Squads the world produces on its own schedule. Authored at catalog top
    // level beside `player:` and `enemy:`, because a patrol is game_server
    // gameplay and never reaches the kernel as a director: the same reason
    // AgentSentryConfig is authored, validated and hashed here while living
    // entirely outside the kernel ABI.
    std::vector<PatrolDefinitionConfig> patrols;
    PatrolBudgetConfig patrol_budget;
    // Every unit put out by an on_alert spawner, server-wide, alive at once.
    // Per-carrier ceilings bound one caller; this bounds N callers. Zero is
    // unbounded, and a catalog with any on_alert spawner must author it.
    ReinforceBudgetConfig reinforce_budget;
    std::vector<ScenePropConfig> scene_props;
    std::vector<SceneItemConfig> scene_items;
    // `player_barriers:` as authored, in the scene's own coordinates, and the
    // map-edge rule; resolved_player_barriers is both laid out against the
    // scene's ground (finish_scene_placement), which is what the kernel gets.
    std::vector<KernelPlayerBarrierBox> player_barriers;
    MapEdgeBarrierConfig map_edge_barrier;
    std::vector<KernelPlayerBarrierBox> resolved_player_barriers;
    // Every agent on the server. Spawners that fill room when there is room --
    // patrols, nests, on_alert -- are held to it; mission and world rules and
    // action-graph spawns count toward it but are never refused, so it is a
    // hard ceiling only for the former. Zero is unbounded.
    AgentBudgetConfig agent_budget;
    // `agent_routes:` -- what an agent command's route_id names.
    std::vector<AgentRouteConfig> agent_routes;
    // `agent_commands.peer_cooldown_ticks`: after a player's command is
    // obeyed, how long every further command of theirs is refused
    // (docs/AI_BEHAVIOR_PLAN.md §12.9). Slow on purpose, so each order is a
    // considered one. Zero is no cooldown.
    std::uint32_t agent_command_peer_cooldown_ticks = 150;
    // The baked navmesh, carried whole rather than by path: game_server loads
    // it itself -- Detour never reaches the kernel -- so nothing downstream has
    // the archive open any more by the time it is needed.
    NavigationMeshConfig navigation_mesh;
    // `map:` -- facts about the map that are not in its meshes.
    MapConfig map;
    // World rules that were preloaded. Built from director entity templates
    // whose kind is world_rule, and driven by game_server: a population ceiling
    // is a gameplay rule, so it never reaches the kernel as a director.
    std::vector<WorldRuleSpawnConfig> world_rule_spawns;
    // Mission flows that were preloaded. Like world rules, driven by
    // game_server: "this wave is cleared, open the next one" is a mission rule,
    // not something the kernel stores or validates.
    std::vector<GameRuleConfig> game_rules;
    // Templates that carry a spawner. A rule per live carrier, so this is
    // the set of kinds rather than the set of rules.
    std::vector<SpawnerCarrierConfig> spawner_carriers;
    std::vector<std::uint32_t> preload_director_template_ids;
    std::vector<EntityTemplateConfig> entity_templates;
    std::vector<ActorTemplateConfig> actor_templates;
    ColliderCatalogConfig colliders;
    std::vector<ActionGraphTemplateConfig> action_graph_templates;
    std::vector<StatusEffectTemplateConfig> status_effect_templates;
    std::vector<SpAttackTemplateConfig> sp_attack_templates;
    std::vector<ItemTemplateConfig> item_templates;
    std::vector<ProjectileTemplateConfig> projectile_templates;
    std::vector<PropPopulationRuleConfig> prop_population_rules;
    std::vector<SkeletonAssetConfig> skeleton_assets;
    StaticCollisionSceneConfig static_collision_scene;
    TerrainCatalogConfig terrain;
    // Every scene template the catalog defines, by id; part of the catalog
    // hash.
    std::vector<SceneTemplateRef> scene_templates;
    // The template this config was loaded as; empty for the catalog's own
    // map (the camp, slot 0).
    std::string scene_template;
    // From catalog_version 20: the template slot 0 plays (start_scene:, 0 --
    // the initial camp -- by default). Empty for a level and for older
    // catalogs. A level template played here runs its map, game_rule,
    // patrols and props, but none of the level flow.
    std::string start_scene;
    // Where this config's map sits in the world: zero for the camp, the
    // slot's offset for a level (offset_scene_config, scene_table.h). Every
    // position above is already in world space; the navmesh, baked at the
    // origin, is read through it.
    KernelVec3 scene_offset{0.0f, 0.0f, 0.0f};
    LevelObjectiveConfig objective;
    LevelNestsConfig level_nests;
    // The places tagged stamp site options put on this map, in placement
    // order, in the map's own frame (before the slot offset). Filled and used
    // while the level is made; nothing reads it after.
    struct LevelSite {
        std::string tag;
        KernelVec3 position{};
        float hold_radius = 0.0f;  // 0: the game_rule's own
        bool on_canopy = false;    // a canopy platform's, not a stamp's
        float platform_radius = 0.0f;  // on_canopy: the platform's
        float walk_up_meters = 0.0f;   // on_canopy: the walk there from the ground
        std::string point;             // the stamp's point of `stamps.group`, if it is one
    };
    std::vector<LevelSite> level_sites;
    // The way out of this scene and the way in (docs/PORTAL_PLAN.md 6.7).
    LevelGateConfig level_gate;
};

struct KernelGameplayCatalogStorage {
    std::vector<KernelEntityTemplateDefinition> entity_templates;
    std::vector<KernelActorTemplateDefinition> actor_templates;
    std::vector<KernelProjectileTemplateDefinition> projectile_templates;
    std::vector<KernelColliderTemplateDefinition> collider_templates;
    std::vector<KernelColliderBindingDefinition> collider_bindings;
    std::vector<KernelActionTemplateDefinition> action_templates;
    std::vector<KernelItemTemplateDefinition> item_templates;
    std::vector<KernelPropPopulationRuleDefinition> prop_population_rules;
    std::vector<KernelStatusEffectDefinition> status_effects;
    std::vector<KernelWeaponMechanicsDefinition> weapon_definitions;
    std::vector<std::vector<std::uint8_t>> skeleton_asset_bytes;
    std::vector<KernelSkeletonAssetDefinition> skeleton_assets;
    KernelGameplayCatalogDefinition definition{};
};

struct DataLoadError : public std::runtime_error {
    DataLoadError(
        std::uint32_t error_code,
        std::string diagnostic,
        std::string path = {},
        std::string field = {},
        std::uint32_t source_kind = KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_UNKNOWN,
        std::uint32_t template_kind = KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN,
        std::uint32_t template_id = 0,
        std::uint32_t field_id = 0,
        std::int32_t line = -1,
        std::int32_t column = -1);

    std::uint32_t error_code = KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_UNKNOWN;
    std::string path;
    std::string field;
    std::uint32_t source_kind = KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_UNKNOWN;
    std::uint32_t template_kind = KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN;
    std::uint32_t template_id = 0;
    std::uint32_t field_id = 0;
    std::int32_t line = -1;
    std::int32_t column = -1;
};

// The shipped catalog from the source tree, playing its start scene (the
// initial camp), or the scene template `start_scene` in its place -- 5 is the
// composed mesh map with the mission that most tests were written against.
GameServerGameplayConfig default_game_server_gameplay_config();
GameServerGameplayConfig default_game_server_gameplay_config(std::uint16_t start_scene);
std::uint64_t compute_gameplay_catalog_hash(const WeaponCatalogConfig& weapons);
std::uint64_t compute_gameplay_catalog_hash(
    const GameServerGameplayConfig& config);
GameServerGameplayConfig load_gameplay_config_from_weapon_template_directory(
    const std::string& directory);
GameServerGameplayConfig load_gameplay_config_from_catalog_file(
    const std::string& path);
// `map_variant`, when set, plays that one of the catalog's map_variants
// instead of the one its map_variant names (catalog_version 19 and older;
// version 20 picks its map with start_scene).
GameServerGameplayConfig load_gameplay_config_from_bundle_memory(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path,
    const std::string& map_variant = {});
// One of the catalog's scene_templates laid over the catalog root, as a whole
// config: everything the root defines, with the template's map in place of
// the root's (its map_variant is not applied). Throws for a name the catalog
// does not define.
GameServerGameplayConfig load_scene_template_config_from_bundle_memory(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path,
    const std::string& scene_template);
GameServerGameplayConfig load_scene_template_config_from_catalog_file(
    const std::string& path,
    const std::string& scene_template);
// The catalog with scene template `start_scene` in slot 0 in place of the one
// it names (docs/START_SCENE_PLAN.md): a test's map, or a server's --scene. A
// start scene, not a level, so no level revive pool. Throws for an id the
// catalog does not define or a random terrain.
GameServerGameplayConfig load_start_scene_config_from_bundle_memory(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path,
    std::uint16_t start_scene);
GameServerGameplayConfig load_start_scene_config_from_catalog_file(
    const std::string& path,
    std::uint16_t start_scene);
std::vector<std::uint8_t> load_gameplay_bundle_entry_bytes(
    const std::uint8_t* bundle_bytes,
    std::uint32_t bundle_size,
    const std::string& entry_path);
std::vector<std::uint8_t> load_gameplay_catalog_file_entry_bytes(
    const std::string& catalog_path,
    const std::string& entry_path);
KernelGameplayCatalogStorage build_kernel_gameplay_catalog(
    const GameServerGameplayConfig& config);
bool load_kernel_gameplay_catalog(
    KernelHandle* kernel,
    const GameServerGameplayConfig& config);
std::vector<std::string> validate_gameplay_config(
    const GameServerGameplayConfig& config);
// The route `id` names in the catalog's agent_routes, or null.
const AgentRouteConfig* find_agent_route(
    const GameServerGameplayConfig& config,
    std::uint16_t id);

const ActorTemplateConfig* find_actor_template(
    const GameServerGameplayConfig& config,
    std::uint32_t actor_template_id);
std::uint8_t active_weapon_id(const ActorTemplateConfig& actor_template);

// The first commit's offset in the weapon's fire action, zero with no weapon.
std::uint32_t weapon_commit_offset_ticks(
    const GameServerGameplayConfig& config,
    std::uint16_t weapon_id);

// How long `weapon_id`'s fire action charges before a release casts it
// (trigger_mode charge, design D21): its commit_offset_ticks. 0 for any other
// trigger mode, or a weapon the catalog does not configure.
std::uint32_t weapon_charge_ticks(
    const GameServerGameplayConfig& config,
    std::uint16_t weapon_id);

// The field id a portable state field named `name` gets: what the kernel's
// KERNEL_PORTABLE_FIELD_* constants are, for the names it reserves.
std::uint32_t item_portable_state_field_id(const std::string& name);

// The most options one loadout camp may offer: the offer list has to fit one
// game message (GAME_SERVER_MESSAGE_LOADOUT_OFFERS).
inline constexpr std::size_t kMaxLoadoutOptions = 32;
// The most entries one camp's stock may hold (one slot each).
inline constexpr std::size_t kMaxCampStock = 64;

KernelCombatStateDefinition make_player_combat_state(
    const GameServerGameplayConfig& config);

}  // namespace network_example::game_server

#endif  // GAME_SERVER_GAMEPLAY_CONFIG_H_
