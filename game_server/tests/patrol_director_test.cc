#include "game_server/src/patrol_director.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "game_server/src/agent_runtime.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/patrol_budget.h"
#include "game_server/src/patrol_group_runtime.h"
#include "game_server/src/patrol_navigation.h"
#include "kernel/public/kernel_api.h"
#include "kernel/src/kernel_api_internal.h"

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

// AgentRuntimeManager takes one actor snapshot per tick and hands it to the
// director; a test driving the director directly has to stand in for that.
// 256 is well past anything these fixtures put in the world, so the truncation
// the manager's own query loop guards against cannot happen here.
// AgentRuntimeManager keeps this index beside its agent list and rebuilds it
// wherever that list changes; a test ticking the runtime directly builds one
// here. The list does not change across any of these loops, so once is enough.
void tick_groups(
    network_example::game_server::PatrolGroupRuntime* groups,
    std::vector<network_example::game_server::AgentRuntimeState>* agents,
    float delta_seconds) {
    network_example::game_server::AgentIndex index;
    index.rebuild(*agents);
    groups->tick(agents, index, delta_seconds);
}

// `agent_ceiling`, when non-zero, is the server-wide agent_budget: built from
// the same snapshot the director reads, the way the agent runtime builds it.
void tick_director(
    network_example::game_server::PatrolDirector* director,
    KernelHandle* kernel,
    network_example::game_server::PatrolGroupRuntime* groups,
    const network_example::game_server::PatrolNavigation* navigation,
    std::uint32_t agent_ceiling = 0,
    bool force_last_stage = false) {
    std::vector<KernelServerEntityState> actors(256);
    for (KernelServerEntityState& state : actors) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel,
        network_example::game_server::kEntityTypeActor,
        actors.data(),
        static_cast<std::uint32_t>(actors.size()));
    require(count < actors.size());
    network_example::game_server::AgentBudget budget;
    budget.ceiling = agent_ceiling;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (actors[index].actor_type == network_example::game_server::kActorTypeAgent) {
            ++budget.live;
        }
    }
    director->tick(
        kernel,
        groups,
        navigation,
        network_example::game_server::ActorStateView{actors.data(), count},
        agent_ceiling == 0u ? nullptr : &budget,
        force_last_stage);
}

std::filesystem::path runfiles_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return std::filesystem::path(test_srcdir) / test_workspace;
}

std::vector<std::uint8_t> read_binary_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    require(stream.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(stream),
        std::istreambuf_iterator<char>());
}

constexpr std::uint32_t kTestFireActionTemplateId = 100;
constexpr std::uint32_t kTestReloadActionTemplateId = 101;
constexpr std::uint8_t kSpammerWeaponId =
    network_example::game_server::kAgentSpammerWeaponId;
constexpr std::uint32_t kGruntEntityTemplateId = 102;
constexpr std::uint32_t kBruteEntityTemplateId = 103;

using network_example::game_server::SpawnAreaShape;
using network_example::game_server::SpawnCompositionEntry;
using network_example::game_server::PatrolDefinitionConfig;

// The example from the original design note: a squad of 8 to 10 out of a mix
// authored as 2-8 of one and 4-20 of the other. Read as a second opinion about
// the total it is unsatisfiable -- the floors sum to 6 and the ceilings to 28 --
// which is exactly why the bands are floors plus capacity.
PatrolDefinitionConfig mixed_definition() {
    PatrolDefinitionConfig definition;
    definition.id = 1;
    definition.name = "mixed";
    definition.area.shape = SpawnAreaShape::kRect;
    definition.area.half_extents = KernelVec3{20.0f, 0.0f, 20.0f};
    definition.seed = 4242;
    definition.count_min = 8;
    definition.count_max = 10;
    definition.composition = {
        SpawnCompositionEntry{"grunt", kGruntEntityTemplateId, 2, 8},
        SpawnCompositionEntry{"brute", kBruteEntityTemplateId, 4, 20},
    };
    return definition;
}

void composition_is_floors_plus_capacity() {
    const PatrolDefinitionConfig definition = mixed_definition();
    require(network_example::game_server::validate_patrol_definition(definition)
                .empty());

    // Every total the count can draw is fillable, every floor is honoured, and
    // no ceiling is passed. Swept rather than sampled, because the failure this
    // guards against is one particular total coming out short.
    for (std::uint32_t count = definition.count_min;
         count <= definition.count_max;
         ++count) {
        for (std::uint32_t draw = 0; draw < 32; ++draw) {
            std::uint64_t state = draw * 0x9e3779b97f4a7c15ull + count;
            const std::vector<std::uint32_t> drawn =
                network_example::game_server::draw_spawn_composition(
                    definition.composition, count, &state);
            require(drawn.size() == definition.composition.size());
            std::uint32_t total = 0;
            for (std::size_t entry = 0; entry < drawn.size(); ++entry) {
                require(drawn[entry] >= definition.composition[entry].min_count);
                require(drawn[entry] <= definition.composition[entry].max_count);
                total += drawn[entry];
            }
            require(total == count);
        }
    }

    // And the mix actually varies. A draw that always answered "floors, then
    // everything to the first entry" would satisfy every assertion above.
    bool saw_more_grunts = false;
    bool saw_more_brutes = false;
    for (std::uint32_t draw = 0; draw < 64; ++draw) {
        std::uint64_t state = draw * 0x9e3779b97f4a7c15ull;
        const std::vector<std::uint32_t> drawn =
            network_example::game_server::draw_spawn_composition(definition.composition, 10, &state);
        saw_more_grunts = saw_more_grunts || drawn[0] > 4;
        saw_more_brutes = saw_more_brutes || drawn[1] > 6;
    }
    require(saw_more_grunts);
    require(saw_more_brutes);
}


// A narrow band beside a wide one must not saturate. The shipping warband is
// the shape that exposes it: 1-5 warriors and 6-24 rank and file over a total
// of 20-24 leaves a remainder of thirteen to seventeen, against four spare
// warrior slots. Handing that out uniformly among the entries with room filled
// the warriors to five about 95% of the time, which made `max: 5` read as
// "always 5". Weighted by remaining room it is roughly 20%.
//
// Stated as a band, not a figure: the exact rate is a property of the
// distribution, and pinning it would be pinning the PRNG stream instead.
void a_narrow_band_does_not_saturate_beside_a_wide_one() {
    PatrolDefinitionConfig definition = mixed_definition();
    definition.count_min = 20;
    definition.count_max = 24;
    definition.composition = {
        SpawnCompositionEntry{"warrior", kBruteEntityTemplateId, 1, 5},
        SpawnCompositionEntry{"rank_and_file", kGruntEntityTemplateId, 6, 24},
    };
    require(network_example::game_server::validate_patrol_definition(definition)
                .empty());

    constexpr int kDraws = 4000;
    int at_ceiling = 0;
    std::array<int, 6> warriors_seen{};
    for (int draw = 0; draw < kDraws; ++draw) {
        std::uint64_t state = static_cast<std::uint64_t>(draw) *
            0x9e3779b97f4a7c15ull;
        // The same uniform total the director draws.
        const std::uint32_t count = 20u + static_cast<std::uint32_t>(draw % 5);
        const std::vector<std::uint32_t> drawn =
            network_example::game_server::draw_spawn_composition(
                definition.composition, count, &state);
        require(drawn[0] >= 1u && drawn[0] <= 5u);
        require(drawn[0] + drawn[1] == count);
        ++warriors_seen[drawn[0]];
        at_ceiling += drawn[0] == 5u ? 1 : 0;
    }
    const double ceiling_rate =
        static_cast<double>(at_ceiling) / static_cast<double>(kDraws);
    require(ceiling_rate > 0.10);
    require(ceiling_rate < 0.32);
    // And the whole band is reachable, not just its ends.
    for (std::size_t warriors = 1; warriors <= 5; ++warriors) {
        require(warriors_seen[warriors] > 0);
    }
}

void an_unsatisfiable_definition_is_rejected() {
    using network_example::game_server::validate_patrol_definition;

    // Floors that do not fit inside the smallest squad the count can draw.
    PatrolDefinitionConfig too_many_floors = mixed_definition();
    too_many_floors.count_min = 5;
    require(!validate_patrol_definition(too_many_floors).empty());

    // Ceilings that cannot reach the largest.
    PatrolDefinitionConfig too_few_seats = mixed_definition();
    too_few_seats.composition[0].max_count = 2;
    too_few_seats.composition[1].max_count = 4;
    require(!validate_patrol_definition(too_few_seats).empty());

    PatrolDefinitionConfig empty_count = mixed_definition();
    empty_count.count_max = empty_count.count_min - 1;
    require(!validate_patrol_definition(empty_count).empty());

    PatrolDefinitionConfig no_composition = mixed_definition();
    no_composition.composition.clear();
    require(!validate_patrol_definition(no_composition).empty());

    // An area with no extent would place a whole squad on one point.
    PatrolDefinitionConfig flat_rect = mixed_definition();
    flat_rect.area.half_extents.z = 0.0f;
    require(!validate_patrol_definition(flat_rect).empty());

    PatrolDefinitionConfig no_radius = mixed_definition();
    no_radius.area.shape = SpawnAreaShape::kCircle;
    no_radius.area.half_extents.x = 0.0f;
    require(!validate_patrol_definition(no_radius).empty());
}

void a_formation_ranks_up_behind_the_squad() {
    const std::vector<KernelVec3> offsets =
        network_example::game_server::formation_offsets(7, 2.0f);
    require(offsets.size() == 7u);
    // Three across, then behind. Nobody stands in front of the squad's point.
    for (const KernelVec3& offset : offsets) {
        require(offset.x <= 0.0f);
    }
    require(offsets[0].z < offsets[1].z);
    require(offsets[1].z < offsets[2].z);
    require(offsets[3].x < offsets[0].x);
    // Nobody stands on anybody.
    for (std::size_t lhs = 0; lhs < offsets.size(); ++lhs) {
        for (std::size_t rhs = lhs + 1; rhs < offsets.size(); ++rhs) {
            require(
                std::fabs(offsets[lhs].x - offsets[rhs].x) > 0.01f ||
                std::fabs(offsets[lhs].z - offsets[rhs].z) > 0.01f);
        }
    }
}

KernelConfig server_config() {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;
    config.max_events = 64;
    config.max_render_states = 64;
    return config;
}

KernelColliderTemplateDefinition hit_collider_template() {
    KernelColliderTemplateDefinition collider{};
    collider.struct_size = sizeof(collider);
    collider.template_id = 1;
    collider.shape_type = KernelColliderShapeType_Aabb;
    collider.center = KernelVec3{0.0f, 0.8f, 0.0f};
    collider.shape_params = KernelVec4{0.4f, 0.8f, 0.4f, 0.0f};
    collider.purpose_flags = KernelColliderPurpose_Hit;
    collider.layer_mask = KERNEL_COLLISION_MASK_DAMAGEABLE;
    return collider;
}

KernelColliderTemplateDefinition movement_collider_template() {
    KernelColliderTemplateDefinition collider{};
    collider.struct_size = sizeof(collider);
    collider.template_id = 11;
    collider.shape_type = KernelColliderShapeType_Capsule;
    collider.center = KernelVec3{0.0f, 0.9f, 0.0f};
    collider.shape_params = KernelVec4{0.55f, 0.35f, 0.0f, 0.0f};
    collider.purpose_flags = KernelColliderPurpose_Movement;
    collider.layer_mask =
        KERNEL_COLLISION_LAYER_PLAYER_SIDE | KERNEL_COLLISION_LAYER_HOSTILE_SIDE;
    return collider;
}

KernelColliderTemplateDefinition projectile_collider_template() {
    KernelColliderTemplateDefinition collider{};
    collider.struct_size = sizeof(collider);
    collider.template_id = 3;
    collider.shape_type = KernelColliderShapeType_Sphere;
    collider.shape_params = KernelVec4{0.2f, 0.0f, 0.0f, 0.0f};
    collider.purpose_flags = KernelColliderPurpose_Hit;
    collider.layer_mask = KERNEL_COLLISION_LAYER_PROJECTILE;
    return collider;
}

KernelProjectileTemplateDefinition projectile_template() {
    KernelProjectileTemplateDefinition projectile{};
    projectile.struct_size = sizeof(projectile);
    projectile.projectile_template_id = 3;
    projectile.mechanics.struct_size = sizeof(KernelProjectileMechanicsDefinition);
    projectile.mechanics.projectile_type = KernelProjectileType_Standard;
    projectile.mechanics.motion_model = KernelProjectileMotionModel_Linear;
    projectile.mechanics.sync_mode = KernelProjectileSyncMode_ServerSnapshotOnly;
    projectile.mechanics.hit_response = KernelProjectileHitResponse_Destroy;
    projectile.mechanics.damage_shape = KernelProjectileDamageShape_DirectHit;
    projectile.mechanics.damage = 1;
    projectile.mechanics.speed = 35.0f;
    projectile.mechanics.lifetime_ticks = 90;
    projectile.mechanics.collider_template_id = 3;
    projectile.mechanics.collision_mask = KERNEL_COLLISION_MASK_DAMAGEABLE;
    projectile.mechanics.max_hit_count = 1;
    return projectile;
}

KernelActionTemplateDefinition fire_action_template() {
    KernelActionTemplateDefinition action{};
    action.struct_size = sizeof(action);
    action.action_template_id = kTestFireActionTemplateId;
    action.trigger_mode = KernelActionTriggerMode_Press;
    action.ammo_cost_per_commit = 1;
    action.max_commit_count = 1;
    return action;
}

KernelActionTemplateDefinition reload_action_template() {
    KernelActionTemplateDefinition action{};
    action.struct_size = sizeof(action);
    action.action_template_id = kTestReloadActionTemplateId;
    action.trigger_mode = KernelActionTriggerMode_Press;
    action.commit_offset_ticks = 3;
    action.max_commit_count = 1;
    return action;
}

KernelColliderTemplateDefinition vision_collider_template() {
    KernelColliderTemplateDefinition collider{};
    collider.struct_size = sizeof(collider);
    collider.template_id = 2;
    collider.shape_type = KernelColliderShapeType_Cone;
    collider.shape_params = KernelVec4{20.0f, 90.0f, 0.0f, 0.0f};
    collider.purpose_flags = KernelColliderPurpose_Vision;
    collider.layer_mask = KERNEL_COLLISION_LAYER_AGENT_VISION;
    return collider;
}

// Trimmed from agent_chaser_controller_test's: no weapon, because nothing here
// fires. Vision stays -- an agent template carrying the sentry runtime has to
// have somewhere to look from -- and so does the component set, which is what
// makes an entity an agent the runtime will pick up.
KernelEntityTemplateDefinition agent_entity_template(std::uint32_t template_id) {
    KernelEntityTemplateDefinition entity_template{};
    entity_template.struct_size = sizeof(entity_template);
    entity_template.entity_template_id = template_id;
    entity_template.entity_type = KernelEntityType_Actor;
    entity_template.actor_type = KernelActorType_Agent;
    entity_template.actor_template_id = 2u;
    entity_template.component_flags =
        KERNEL_ENTITY_COMPONENT_TRANSFORM | KERNEL_ENTITY_COMPONENT_VELOCITY |
        KERNEL_ENTITY_COMPONENT_HEALTH | KERNEL_ENTITY_COMPONENT_HITBOX |
        KERNEL_ENTITY_COMPONENT_AGENT_RUNTIME |
        KERNEL_ENTITY_COMPONENT_SENTRY_RUNTIME;
    entity_template.collider_template_id = 1u;
    entity_template.combat.struct_size = sizeof(entity_template.combat);
    entity_template.combat.hp = 100;
    entity_template.combat.max_hp = 100;
    entity_template.combat.move_speed_meters_per_second = 2.5f;
    entity_template.combat.hitbox_center = KernelVec3{0.0f, 0.8f, 0.0f};
    entity_template.combat.hitbox_half_extents = KernelVec3{0.4f, 0.8f, 0.4f};
    entity_template.ai.struct_size = sizeof(KernelEntityAiDefinition);
    entity_template.movement.struct_size = sizeof(KernelMovementDefinition);
    entity_template.movement.controller_type =
        KernelMovementControllerType_Grounded;
    entity_template.movement.movement_collider_template_id = 11u;
    entity_template.movement.max_slope_degrees = 50.0f;
    entity_template.movement.ground_probe_distance = 0.25f;
    entity_template.movement.ground_snap_distance = 0.5f;
    entity_template.ai.controller_type = KernelAiControllerType_Chaser;
    entity_template.ai.tick_interval = 1u;
    entity_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    entity_template.vision.camp = KernelAgentCamp_EnemySide;
    entity_template.vision.vision_collider_template_id = 2u;
    entity_template.vision.max_visible_hostiles = KERNEL_MAX_VISIBLE_HOSTILES;
    entity_template.vision.max_visible_allies = KERNEL_MAX_VISIBLE_ALLIES;
    return entity_template;
}

KernelActorTemplateDefinition agent_actor_template() {
    KernelActorTemplateDefinition actor_template{};
    actor_template.struct_size = sizeof(actor_template);
    actor_template.actor_template_id = 2u;
    actor_template.entity_type = KernelEntityType_Actor;
    actor_template.actor_type = KernelActorType_Agent;
    actor_template.collider_template_id = 1u;
    actor_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    actor_template.vision.camp = KernelAgentCamp_EnemySide;
    actor_template.vision.vision_collider_template_id = 2u;
    actor_template.vision.max_visible_hostiles = KERNEL_MAX_VISIBLE_HOSTILES;
    actor_template.vision.max_visible_allies = KERNEL_MAX_VISIBLE_ALLIES;
    return actor_template;
}

void load_catalog(KernelHandle* kernel) {
    const std::array<KernelColliderTemplateDefinition, 4> colliders = {
        hit_collider_template(),
        vision_collider_template(),
        projectile_collider_template(),
        movement_collider_template(),
    };
    const KernelProjectileTemplateDefinition projectile = projectile_template();
    const std::array<KernelActionTemplateDefinition, 2> actions = {
        fire_action_template(),
        reload_action_template(),
    };
    const std::array<KernelEntityTemplateDefinition, 2> entity_templates = {
        agent_entity_template(kGruntEntityTemplateId),
        agent_entity_template(kBruteEntityTemplateId),
    };
    const KernelActorTemplateDefinition actor_template = agent_actor_template();
    KernelGameplayCatalogDefinition catalog{};
    catalog.struct_size = sizeof(catalog);
    catalog.catalog_version = 1;
    catalog.catalog_hash = 1;
    catalog.collider_templates = colliders.data();
    catalog.collider_template_count =
        static_cast<std::uint32_t>(colliders.size());
    catalog.projectile_templates = &projectile;
    catalog.projectile_template_count = 1;
    catalog.action_templates = actions.data();
    catalog.action_template_count = static_cast<std::uint32_t>(actions.size());
    catalog.actor_templates = &actor_template;
    catalog.actor_template_count = 1;
    catalog.entity_templates = entity_templates.data();
    catalog.entity_template_count =
        static_cast<std::uint32_t>(entity_templates.size());
    require(Kernel_LoadGameplayCatalog(kernel, &catalog, nullptr));
}

// The director spawns on its interval, once, into a squad whose members are
// real entities standing in the authored area.
void a_patrol_spawns_on_its_interval() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7823));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 5;
    definition.max_live_groups = 1;
    PatrolDirector director({definition});
    PatrolGroupRuntime groups;

    // Staggered by one interval rather than firing on tick zero.
    for (std::uint32_t tick = 0; tick < definition.interval_ticks; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
        require(groups.groups().empty());
    }
    tick_director(&director, kernel, &groups, nullptr);
    require(groups.groups().size() == 1u);
    require(director.spawned_group_count() == 1u);

    const network_example::game_server::PatrolGroup& group = groups.groups()[0];
    require(group.definition_id == definition.id);
    require(group.member_net_ids.size() >= definition.count_min);
    require(group.member_net_ids.size() <= definition.count_max);
    require(group.member_offsets.size() == group.member_net_ids.size());
    // One waypoint: the cursor starts where the squad spawned, so the straight
    // chord is the single leg to the far end.
    require(group.waypoints.size() == 1u);

    // Every member is a live entity, inside the authored rectangle, and no two
    // of them were put in the same place.
    for (std::size_t member = 0; member < group.member_net_ids.size(); ++member) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(
            kernel, group.member_net_ids[member], &state));
        require(state.valid != 0u);
        require(state.actor_type == KernelActorType_Agent);
        // The formation reaches outside the area by its own spacing, which is
        // why this is the extent plus a formation's width rather than the
        // extent alone.
        require(std::fabs(state.position.x) <= 20.0f + 8.0f);
        require(std::fabs(state.position.z) <= 20.0f + 8.0f);
        for (std::size_t other = member + 1;
             other < group.member_net_ids.size();
             ++other) {
            require(group.member_net_ids[member] != group.member_net_ids[other]);
        }
    }

    // The ceiling holds: the interval passes again and no second squad appears
    // while the first is still alive.
    for (std::uint32_t tick = 0; tick < definition.interval_ticks * 3u; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(groups.groups().size() == 1u);
    require(director.spawned_group_count() == 1u);

    Kernel_Destroy(kernel);
}

// Two directors built from the same definition spawn the same squad. The draws
// are derived from the seed and the count of squads already spawned, which is
// what lets a patrol be reasoned about before it exists.
void the_same_seed_spawns_the_same_squad() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 4;

    std::vector<std::size_t> sizes;
    std::vector<float> first_waypoints;
    for (int run = 0; run < 2; ++run) {
        const KernelConfig config = server_config();
        KernelHandle* kernel = Kernel_Create(&config);
        require(kernel != nullptr);
        require(Kernel_StartDedicatedServer(
            kernel, static_cast<std::uint16_t>(7824 + run)));
        load_catalog(kernel);
        PatrolDirector director({definition});
        PatrolGroupRuntime groups;
        for (int tick = 0; tick < 8; ++tick) {
            tick_director(&director, kernel, &groups, nullptr);
        }
        require(groups.groups().size() == 4u);
        for (const network_example::game_server::PatrolGroup& group :
             groups.groups()) {
            sizes.push_back(group.member_net_ids.size());
            first_waypoints.push_back(group.waypoints[0].x);
        }
        Kernel_Destroy(kernel);
    }
    require(sizes.size() == 8u);
    for (std::size_t index = 0; index < 4; ++index) {
        require(sizes[index] == sizes[index + 4]);
        require(first_waypoints[index] == first_waypoints[index + 4]);
    }
    // Successive squads out of one definition differ, or the seed would be
    // producing one squad over and over rather than a replayable sequence.
    bool varied = false;
    for (std::size_t index = 1; index < 4; ++index) {
        varied = varied || first_waypoints[index] != first_waypoints[0];
    }
    require(varied);
}


// Walks until the squad's route is finished, and no further -- the linger
// starts counting the moment it is, so overshooting here would spend it.
void walk_until_route_complete(
    network_example::game_server::PatrolGroupRuntime* groups,
    std::vector<network_example::game_server::AgentRuntimeState>* agents) {
    for (int tick = 0; tick < 500; ++tick) {
        if (!groups->groups().empty() && groups->groups()[0].route_complete) {
            return;
        }
        tick_groups(groups, agents, 1.0f / 30.0f);
    }
}

// Walks a squad's route out by ticking the group runtime, which is what moves
// the cursor and starts the retirement linger counting.
void walk_route_out(
    network_example::game_server::PatrolGroupRuntime* groups,
    std::vector<network_example::game_server::AgentRuntimeState>* agents,
    int ticks) {
    for (int tick = 0; tick < ticks; ++tick) {
        tick_groups(groups, agents, 1.0f / 30.0f);
    }
}

std::vector<network_example::game_server::AgentRuntimeState> members_of(
    const network_example::game_server::PatrolGroup& group) {
    std::vector<network_example::game_server::AgentRuntimeState> agents;
    for (const std::uint32_t net_id : group.member_net_ids) {
        network_example::game_server::AgentRuntimeState agent;
        agent.net_id = net_id;
        agents.push_back(agent);
    }
    return agents;
}

// A finished squad goes, and its entities go with it. Without this a
// definition's live ceiling fills with squads standing at the end of their
// route and never spawns again -- which is what the previous phase shipped.
void a_finished_patrol_retires_after_its_linger() {
    using network_example::game_server::AgentSentryState;
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7826));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 1;
    definition.despawn_linger_ticks = 10;
    // Fast enough that walking the route out is a handful of ticks rather than
    // the three quarters of a minute the shipping cadence takes.
    definition.group.advance_speed_meters_per_second = 200.0f;
    PatrolDirector director({definition});
    PatrolGroupRuntime groups;

    tick_director(&director, kernel, &groups, nullptr);
    tick_director(&director, kernel, &groups, nullptr);
    require(groups.groups().size() == 1u);
    const std::vector<std::uint32_t> members = groups.groups()[0].member_net_ids;
    std::vector<network_example::game_server::AgentRuntimeState> agents =
        members_of(groups.groups()[0]);

    // Finished, but still inside the linger: it stays.
    walk_until_route_complete(&groups, &agents);
    require(groups.groups()[0].route_complete);
    require(
        groups.groups()[0].ticks_since_route_complete <
        definition.despawn_linger_ticks);
    tick_director(&director, kernel, &groups, nullptr);
    require(groups.groups().size() == 1u);
    require(director.retired_group_count() == 0u);

    walk_route_out(&groups, &agents, 20);
    tick_director(&director, kernel, &groups, nullptr);
    Kernel_Update(kernel, 1.0f / 30.0f);
    require(director.retired_group_count() == 1u);

    // The entities are actually gone, not just the bookkeeping.
    for (const std::uint32_t net_id : members) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        const bool found = Kernel_ServerGetEntityState(kernel, net_id, &state);
        require(!found || state.valid == 0u);
    }

    // And they left as retired, not killed: a client reads Destroyed on an
    // actor as a death and splats it where the squad stood.
    std::vector<KernelEntityLifecycleEvent> lifecycle(256);
    const std::uint32_t lifecycle_count = Kernel_PollEntityLifecycleEvents(
        kernel,
        lifecycle.data(),
        static_cast<std::uint32_t>(lifecycle.size()));
    std::size_t retired_members = 0;
    for (std::uint32_t index = 0; index < lifecycle_count; ++index) {
        const KernelEntityLifecycleEvent& event = lifecycle[index];
        if (std::find(members.begin(), members.end(), event.net_id) ==
            members.end()) {
            continue;
        }
        require(event.reason == KernelDespawnReason_Retired);
        require(event.type == KernelEntityLifecycleEventType_Despawned);
        ++retired_members;
    }
    require(!members.empty());
    require(retired_members == members.size());

    // And the freed place is taken, which is the whole point of retiring.
    tick_director(&director, kernel, &groups, nullptr);
    require(groups.groups().size() == 1u);
    require(director.spawned_group_count() == 2u);

    Kernel_Destroy(kernel);
}

// Despawning enemies out from under the player shooting at them is worse than
// any population it would have saved, so a squad in a fight is never retired.
//
// The squad is walked past its linger BEFORE the fight starts, so retirement is
// due and the engagement is the only thing holding it off. Starting the fight
// first would freeze the route instead, and the case would pass without the
// guard existing at all.
void a_squad_in_a_fight_is_never_retired() {
    using network_example::game_server::AgentSentryState;
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7827));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 1;
    definition.despawn_linger_ticks = 5;
    definition.group.advance_speed_meters_per_second = 200.0f;
    PatrolDirector director({definition});
    PatrolGroupRuntime groups;

    tick_director(&director, kernel, &groups, nullptr);
    tick_director(&director, kernel, &groups, nullptr);
    require(groups.groups().size() == 1u);
    std::vector<network_example::game_server::AgentRuntimeState> agents =
        members_of(groups.groups()[0]);

    walk_until_route_complete(&groups, &agents);
    walk_route_out(&groups, &agents, 20);
    require(
        groups.groups()[0].ticks_since_route_complete >=
        definition.despawn_linger_ticks);

    // Retirement is due, and then one of them picks a fight.
    agents[0].sentry.state = AgentSentryState::kAlert;
    tick_groups(&groups, &agents, 1.0f / 30.0f);
    require(groups.groups()[0].holding);
    for (int tick = 0; tick < 10; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(director.retired_group_count() == 0u);
    require(groups.groups().size() == 1u);

    // The fight ends, and now it goes.
    agents[0].sentry.state = AgentSentryState::kIdle;
    tick_groups(&groups, &agents, 1.0f / 30.0f);
    tick_director(&director, kernel, &groups, nullptr);
    require(director.retired_group_count() == 1u);

    Kernel_Destroy(kernel);
}

std::uint32_t create_player(KernelHandle* kernel, const KernelVec3& position) {
    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_type = network_example::game_server::kEntityTypeActor;
    create_info.actor_type = network_example::game_server::kActorTypePlayer;
    create_info.position = position;
    create_info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create_info, &net_id));
    require(net_id != 0);
    return net_id;
}

// The distance rule retires a squad nobody is near, and only that squad. Its
// route is nowhere near finished in either half here, so the linger cannot be
// what decides it.
void a_patrol_nobody_is_near_retires_early() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7830));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 1;
    definition.despawn_linger_ticks = 100000;
    definition.despawn_distance_meters = 50.0f;

    // A player standing on the area keeps the squad, which is the half that
    // says the rule is reading a distance rather than firing on any player at
    // all.
    create_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});
    PatrolDirector near_director({definition});
    PatrolGroupRuntime near_groups;
    tick_director(&near_director, kernel, &near_groups, nullptr);
    tick_director(&near_director, kernel, &near_groups, nullptr);
    require(near_groups.groups().size() == 1u);
    for (int tick = 0; tick < 10; ++tick) {
        tick_director(&near_director, kernel, &near_groups, nullptr);
    }
    require(near_director.retired_group_count() == 0u);

    // The same squad, with the only player 500 m away.
    create_player(kernel, KernelVec3{500.0f, 0.0f, 500.0f});
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    PatrolDirector far_director({definition});
    PatrolGroupRuntime far_groups;
    tick_director(&far_director, kernel, &far_groups, nullptr);
    tick_director(&far_director, kernel, &far_groups, nullptr);
    require(far_groups.groups().size() == 1u);
    // The near player has to go first, or the nearest one is still on the area.
    KernelEntityLifecycleCommand destroy{};
    destroy.struct_size = sizeof(destroy);
    destroy.command_type = KernelEntityLifecycleCommandType_Destroy;
    destroy.net_id = 1;
    destroy.reason = 0;
    Kernel_ServerEnqueueEntityLifecycle(
        kernel, KernelCommandSource_Internal, &destroy);
    Kernel_Update(kernel, 1.0f / 30.0f);
    tick_director(&far_director, kernel, &far_groups, nullptr);
    require(far_director.retired_group_count() == 1u);

    Kernel_Destroy(kernel);
}

// An empty server is not "everyone is infinitely far away". Reading it that way
// would have a server with nobody on it sweep away every patrol it spawns, on
// the tick it spawns them.
void an_empty_server_does_not_sweep_its_patrols_away() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7828));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 1;
    definition.despawn_linger_ticks = 100000;
    definition.despawn_distance_meters = 1.0f;
    PatrolDirector director({definition});
    PatrolGroupRuntime groups;

    tick_director(&director, kernel, &groups, nullptr);
    tick_director(&director, kernel, &groups, nullptr);
    require(groups.groups().size() == 1u);
    for (int tick = 0; tick < 20; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(director.retired_group_count() == 0u);
    require(groups.groups().size() == 1u);

    Kernel_Destroy(kernel);
}

// Per-definition ceilings cannot express a total: two definitions of four
// squads each are eight squads, and only the budget notices.
void the_budget_caps_agents_across_definitions() {
    using network_example::game_server::PatrolBudgetConfig;
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7829));
    load_catalog(kernel);

    PatrolDefinitionConfig first = mixed_definition();
    first.interval_ticks = 1;
    first.max_live_groups = 4;
    PatrolDefinitionConfig second = mixed_definition();
    second.id = 2;
    second.name = "mixed_two";
    second.interval_ticks = 1;
    second.max_live_groups = 4;

    PatrolBudgetConfig budget;
    // Two squads' worth at the largest they can draw, so the ceilings would
    // allow eight squads and the budget allows two.
    budget.max_live_agents = 20;
    PatrolDirector director({first, second}, budget);
    PatrolGroupRuntime groups;

    for (int tick = 0; tick < 40; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
        std::uint32_t live = 0;
        for (const network_example::game_server::PatrolGroup& group :
             groups.groups()) {
            live += static_cast<std::uint32_t>(group.member_net_ids.size());
        }
        require(live <= budget.max_live_agents);
    }
    require(groups.groups().size() == 2u);
    // Both definitions got a look in, rather than the first eating the budget.
    require(groups.groups()[0].definition_id != groups.groups()[1].definition_id);

    Kernel_Destroy(kernel);
}


// The server-wide agent budget counts every agent, not only squads: with five
// agents already standing that no patrol made, a ceiling one short of room for
// the largest squad holds every squad back, and a ceiling with exactly that
// room admits one squad and no second.
void the_agent_budget_counts_agents_patrols_did_not_make() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7836));
    load_catalog(kernel);
    for (int index = 0; index < 5; ++index) {
        KernelServerEntityCreateInfo create_info{};
        create_info.struct_size = sizeof(create_info);
        create_info.entity_type = network_example::game_server::kEntityTypeActor;
        create_info.actor_type = network_example::game_server::kActorTypeAgent;
        create_info.position = KernelVec3{-80.0f, 0.0f, 4.0f * index};
        create_info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &create_info, &net_id));
    }
    Kernel_Update(kernel, 1.0f / 30.0f);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 4;

    // Five standing plus a largest squad of ten is fifteen.
    PatrolDirector held_back({definition});
    PatrolGroupRuntime held_back_groups;
    for (int tick = 0; tick < 20; ++tick) {
        tick_director(&held_back, kernel, &held_back_groups, nullptr, 14);
    }
    require(held_back_groups.groups().empty());

    PatrolDirector admitted({definition});
    PatrolGroupRuntime admitted_groups;
    for (int tick = 0; tick < 20; ++tick) {
        tick_director(&admitted, kernel, &admitted_groups, nullptr, 15);
    }
    require(admitted_groups.groups().size() == 1u);

    Kernel_Destroy(kernel);
}

// With a navmesh, a route is a path: it bends around what is in the way, and
// its start is somewhere the squad can stand. The straight chord this replaces
// can do neither, so a bend is the observable difference.
void a_navigable_patrol_routes_around_obstacles() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    using network_example::game_server::PatrolNavigation;

    const std::vector<std::uint8_t> artifact = read_binary_file(
        (runfiles_root() / "game_server" / "tests" / "test_mesh_assets" /
         "recast" /
         "obstructed_field.navmesh")
            .string());
    PatrolNavigation navigation;
    std::string load_error;
    require(navigation.load(artifact, &load_error));

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7831));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 16;
    // The whole terrain, walls and pits included, so draws land on both sides
    // of the zigzag.
    definition.area.half_extents = KernelVec3{45.0f, 0.0f, 45.0f};
    definition.max_detour_ratio = 6.0f;
    definition.route_attempts = 16;
    PatrolDirector director({definition}, {});
    PatrolGroupRuntime groups;

    for (int tick = 0; tick < 40; ++tick) {
        tick_director(&director, kernel, &groups, &navigation);
    }
    require(groups.groups().size() == 16u);

    bool saw_a_bend = false;
    for (const network_example::game_server::PatrolGroup& group :
         groups.groups()) {
        require(!group.waypoints.empty());
        saw_a_bend = saw_a_bend || group.waypoints.size() > 1u;
        // Every squad starts where it can stand. A draw that landed in a pit
        // was either snapped out of it or thrown away.
        KernelVec3 snapped{0.0f, 0.0f, 0.0f};
        require(navigation.snap(group.cursor, 0.5f, &snapped));
    }
    require(saw_a_bend);

    Kernel_Destroy(kernel);
}

// An area with no walkable ground in it produces no squads, and says so,
// rather than producing squads standing inside the scenery.
void an_unwalkable_area_spawns_nothing() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    using network_example::game_server::PatrolNavigation;

    const std::vector<std::uint8_t> artifact = read_binary_file(
        (runfiles_root() / "game_server" / "tests" / "test_mesh_assets" /
         "recast" /
         "obstructed_field.navmesh")
            .string());
    PatrolNavigation navigation;
    std::string load_error;
    require(navigation.load(artifact, &load_error));

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7832));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = mixed_definition();
    definition.interval_ticks = 1;
    definition.max_live_groups = 4;
    // Well off the terrain entirely.
    definition.area.center = KernelVec3{5000.0f, 0.0f, 5000.0f};
    definition.area.half_extents = KernelVec3{10.0f, 0.0f, 10.0f};
    definition.route_attempts = 4;
    PatrolDirector director({definition}, {});
    PatrolGroupRuntime groups;

    for (int tick = 0; tick < 20; ++tick) {
        tick_director(&director, kernel, &groups, &navigation);
    }
    require(groups.groups().empty());
    require(director.route_failure_count() > 0u);
    require(director.spawned_group_count() == 0u);

    Kernel_Destroy(kernel);
}

// around_players, docs/PLAYER_TARGETED_PATROL_PLAN.md §6: squads aimed at
// players, started on a ring out of sight, on a route across the target.

float horizontal_distance(const KernelVec3& from, const KernelVec3& to) {
    const float delta_x = to.x - from.x;
    const float delta_z = to.z - from.z;
    return std::sqrt(delta_x * delta_x + delta_z * delta_z);
}

// Closest the route comes to `point`, horizontally: the squad walks from its
// cursor through each waypoint in turn.
float closest_approach(
    const network_example::game_server::PatrolGroup& group, const KernelVec3& point) {
    float closest = horizontal_distance(group.cursor, point);
    KernelVec3 from = group.cursor;
    for (const KernelVec3& to : group.waypoints) {
        const float segment_x = to.x - from.x;
        const float segment_z = to.z - from.z;
        const float length_squared = segment_x * segment_x + segment_z * segment_z;
        float along = 0.0f;
        if (length_squared > 0.0f) {
            along = std::clamp(
                ((point.x - from.x) * segment_x + (point.z - from.z) * segment_z) /
                    length_squared,
                0.0f,
                1.0f);
        }
        closest = std::min(
            closest,
            horizontal_distance(
                KernelVec3{from.x + segment_x * along, 0.0f, from.z + segment_z * along},
                point));
        from = to;
    }
    return closest;
}

// A player the targeting will see: created without a template, a player has
// no health, and around_players aims only at the living. Checked through the
// same query the director reads, so a test cannot pass by aiming at nobody.
std::uint32_t create_living_player(KernelHandle* kernel, const KernelVec3& position) {
    const std::uint32_t net_id = create_player(kernel, position);
    require(Kernel_ServerSetEntityHealth(kernel, net_id, 100));
    std::vector<KernelServerEntityState> actors(256);
    for (KernelServerEntityState& state : actors) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel,
        network_example::game_server::kEntityTypeActor,
        actors.data(),
        static_cast<std::uint32_t>(actors.size()));
    bool living = false;
    for (std::uint32_t index = 0; index < count; ++index) {
        living = living || (actors[index].net_id == net_id && actors[index].hp > 0u);
    }
    require(living);
    return net_id;
}

PatrolDefinitionConfig around_definition() {
    PatrolDefinitionConfig definition = mixed_definition();
    definition.placement = network_example::game_server::PatrolPlacementMode::kAroundPlayers;
    definition.interval_ticks = 1;
    definition.route_attempts = 16;
    return definition;
}

// No players, no squads. Then one player: one squad, started 50-60 m out on
// the ring, routed within 15 m of the player, and only one -- a loner's cap is
// one squad however long the director runs.
void a_squad_is_aimed_across_a_player() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7833));
    load_catalog(kernel);

    const PatrolDefinitionConfig definition = around_definition();
    require(network_example::game_server::validate_patrol_definition(definition).empty());
    PatrolDirector director({definition});
    PatrolGroupRuntime groups;
    for (int tick = 0; tick < 5; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(groups.groups().empty());
    require(director.route_failure_count() == 0u);

    const KernelVec3 player{12.0f, 0.0f, -7.0f};
    create_living_player(kernel, player);
    for (int tick = 0; tick < 30; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(groups.groups().size() == 1u);
    const network_example::game_server::PatrolGroup& group = groups.groups()[0];
    require(group.definition_id == definition.id);
    require(group.member_net_ids.size() >= definition.count_min);
    const float start_distance = horizontal_distance(group.cursor, player);
    require(start_distance >= 50.0f && start_distance <= 60.0f);
    require(!group.waypoints.empty());
    require(closest_approach(group, player) <= 15.0f);
    // The end is across the player, not back on the start's side.
    require(horizontal_distance(group.waypoints.back(), group.cursor) > 60.0f);

    Kernel_Destroy(kernel);
}

// A lone player gets the small tier, two players together the large one.
void the_squad_size_follows_the_group() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    using network_example::game_server::PatrolSquadTier;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7834));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = around_definition();
    PatrolSquadTier lone;
    lone.members_min = 1;
    lone.members_max = 1;
    lone.count_min = 2;
    lone.count_max = 3;
    lone.composition = {SpawnCompositionEntry{"grunt", kGruntEntityTemplateId, 2, 3}};
    PatrolSquadTier crowd;
    crowd.members_min = 2;
    crowd.count_min = 8;
    crowd.count_max = 10;
    crowd.composition = definition.composition;
    definition.squad_tiers = {lone, crowd};
    definition.composition.clear();
    definition.count_min = 2;
    definition.count_max = 10;
    require(network_example::game_server::validate_patrol_definition(definition).empty());

    create_living_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});
    PatrolDirector alone({definition});
    PatrolGroupRuntime alone_groups;
    for (int tick = 0; tick < 5; ++tick) {
        tick_director(&alone, kernel, &alone_groups, nullptr);
    }
    require(alone_groups.groups().size() == 1u);
    require(alone_groups.groups()[0].member_net_ids.size() <= 3u);

    create_living_player(kernel, KernelVec3{4.0f, 0.0f, 0.0f});
    PatrolDirector paired({definition});
    PatrolGroupRuntime paired_groups;
    for (int tick = 0; tick < 5; ++tick) {
        tick_director(&paired, kernel, &paired_groups, nullptr);
    }
    require(!paired_groups.groups().empty());
    require(paired_groups.groups()[0].member_net_ids.size() >= 8u);

    Kernel_Destroy(kernel);
}

// A player 5 m from the west edge: every start lands inside the playable
// bounds and every route stays in them. The control is the same director with
// no bounds, whose starts do go past the edge -- otherwise "inside" could just
// be where this seed happens to draw.
void ring_spawns_stay_inside_the_playable_bounds() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    using network_example::game_server::PlayableBoundsConfig;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7835));
    load_catalog(kernel);

    PatrolDefinitionConfig definition = around_definition();
    definition.around_players.groups_per_member = 8.0f;
    definition.around_players.groups_per_player = 8.0f;
    const KernelVec3 player{-95.0f, 0.0f, 0.0f};
    create_living_player(kernel, player);

    const PlayableBoundsConfig bounds{true, -100.0f, -100.0f, 100.0f, 100.0f};
    PatrolDirector bounded({definition}, {}, bounds);
    PatrolGroupRuntime bounded_groups;
    for (int tick = 0; tick < 400; ++tick) {
        tick_director(&bounded, kernel, &bounded_groups, nullptr);
    }
    require(bounded_groups.groups().size() == 8u);
    for (const network_example::game_server::PatrolGroup& group : bounded_groups.groups()) {
        require(group.cursor.x >= -100.0f && group.cursor.x <= 100.0f);
        require(group.cursor.z >= -100.0f && group.cursor.z <= 100.0f);
        require(horizontal_distance(group.cursor, player) >= 50.0f);
        for (const KernelVec3& waypoint : group.waypoints) {
            require(waypoint.x >= -100.0f && waypoint.x <= 100.0f);
            require(waypoint.z >= -100.0f && waypoint.z <= 100.0f);
        }
        require(closest_approach(group, player) <= 15.0f);
    }

    PatrolDirector unbounded({definition});
    PatrolGroupRuntime unbounded_groups;
    for (int tick = 0; tick < 400; ++tick) {
        tick_director(&unbounded, kernel, &unbounded_groups, nullptr);
    }
    require(unbounded_groups.groups().size() == 8u);
    bool past_the_edge = false;
    for (const network_example::game_server::PatrolGroup& group : unbounded_groups.groups()) {
        past_the_edge = past_the_edge || group.cursor.x < -100.0f;
    }
    require(past_the_edge);

    Kernel_Destroy(kernel);
}

// On a navmesh the start is somewhere a squad can stand and the route is a
// path. obstructed_field is 90 m across, so the ring is pulled in to fit it.
void a_ring_route_is_pathed_on_a_navmesh() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    using network_example::game_server::PatrolNavigation;

    const std::vector<std::uint8_t> artifact = read_binary_file(
        (runfiles_root() / "game_server" / "tests" / "test_mesh_assets" / "recast" /
         "obstructed_field.navmesh")
            .string());
    PatrolNavigation navigation;
    std::string load_error;
    require(navigation.load(artifact, &load_error));

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7837));
    load_catalog(kernel);

    KernelVec3 player{0.0f, 0.0f, 0.0f};
    // The field's centre is a wall; whatever ground is nearest it.
    require(navigation.snap(player, 15.0f, &player));
    create_living_player(kernel, player);

    PatrolDefinitionConfig definition = around_definition();
    definition.around_players.ring_min_meters = 20.0f;
    definition.around_players.ring_max_meters = 30.0f;
    definition.around_players.pass_within_meters = 10.0f;
    definition.route_attempts = 32;
    definition.max_detour_ratio = 6.0f;
    require(network_example::game_server::validate_patrol_definition(definition).empty());
    PatrolDirector director({definition});
    PatrolGroupRuntime groups;
    for (int tick = 0; tick < 200 && groups.groups().empty(); ++tick) {
        tick_director(&director, kernel, &groups, &navigation);
    }
    require(groups.groups().size() == 1u);
    const network_example::game_server::PatrolGroup& group = groups.groups()[0];
    KernelVec3 snapped{0.0f, 0.0f, 0.0f};
    require(navigation.snap(group.cursor, 0.5f, &snapped));
    // Snapping moves a start by up to a metre.
    const float start_distance = horizontal_distance(group.cursor, player);
    require(start_distance >= 19.0f && start_distance <= 31.0f);
    require(!group.waypoints.empty());
    require(closest_approach(group, player) <= 10.0f);

    Kernel_Destroy(kernel);
}

// A ring that cannot fit anywhere fails, says so, and waits a second before
// trying again rather than warning every tick.
void a_failed_ring_waits_before_retrying() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    using network_example::game_server::PlayableBoundsConfig;

    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7838));
    load_catalog(kernel);
    create_living_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});

    // 20 m across: no 50 m ring fits.
    PatrolDirector director(
        {around_definition()}, {}, PlayableBoundsConfig{true, -10.0f, -10.0f, 10.0f, 10.0f});
    PatrolGroupRuntime groups;
    for (int tick = 0; tick < 3; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(director.route_failure_count() == 1u);
    for (int tick = 3; tick < 31; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(director.route_failure_count() == 1u);
    for (int tick = 31; tick < 36; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(director.route_failure_count() == 2u);
    require(groups.groups().empty());

    Kernel_Destroy(kernel);
}

// 20 ticks between squads, then 10, 5 with room for two, 3 with room for three.
PatrolDefinitionConfig staged_definition() {
    using network_example::game_server::PatrolStageConfig;
    PatrolDefinitionConfig definition = around_definition();
    definition.around_players.groups_per_player = 1.0f;
    definition.around_players.floor_interval_ticks = 0;
    definition.stages = {
        PatrolStageConfig{0, 20, 1},
        PatrolStageConfig{100, 10, 1},
        PatrolStageConfig{200, 5, 2},
        PatrolStageConfig{300, 3, 3},
    };
    definition.interval_ticks = 20;
    return definition;
}

void stages_start_on_their_tick() {
    using network_example::game_server::patrol_stage_at;
    const PatrolDefinitionConfig definition = staged_definition();
    require(network_example::game_server::validate_patrol_definition(definition).empty());
    require(patrol_stage_at(definition, 0, false) == 0u);
    require(patrol_stage_at(definition, 99, false) == 0u);
    require(patrol_stage_at(definition, 100, false) == 1u);
    require(patrol_stage_at(definition, 199, false) == 1u);
    require(patrol_stage_at(definition, 200, false) == 2u);
    require(patrol_stage_at(definition, 299, false) == 2u);
    require(patrol_stage_at(definition, 300, false) == 3u);
    require(patrol_stage_at(definition, 1000000, false) == 3u);
    require(patrol_stage_at(definition, 0, true) == 3u);
    require(patrol_stage_at(around_definition(), 1000000, true) == 0u);
}

// The ticks squads appeared on, each taken away at once so that only the
// interval holds the next one back.
std::vector<int> spawn_ticks(
    KernelHandle* kernel,
    const PatrolDefinitionConfig& definition,
    int ticks,
    int force_from) {
    network_example::game_server::PatrolDirector director({definition});
    network_example::game_server::PatrolGroupRuntime groups;
    std::vector<int> spawned;
    for (int tick = 0; tick < ticks; ++tick) {
        tick_director(&director, kernel, &groups, nullptr, 0, tick >= force_from);
        if (groups.groups().empty()) {
            continue;
        }
        spawned.push_back(tick);
        for (const std::uint32_t net_id : groups.groups()[0].member_net_ids) {
            require(Kernel_ServerDestroyEntity(
                kernel, net_id, KernelDespawnReason_Retired));
        }
        groups.remove_group(groups.groups()[0].group_id);
    }
    return spawned;
}

// The gap between two squads that both came within [from, to).
void require_gap(const std::vector<int>& ticks, int from, int to, int gap) {
    int checked = 0;
    for (std::size_t index = 1; index < ticks.size(); ++index) {
        if (ticks[index - 1] < from || ticks[index] >= to) {
            continue;
        }
        if (ticks[index] - ticks[index - 1] != gap) {
            std::fprintf(stderr, "squads at %d and %d, wanted %d apart\n",
                ticks[index - 1], ticks[index], gap);
        }
        require(ticks[index] - ticks[index - 1] == gap);
        ++checked;
    }
    require(checked >= 2);
}

// Each stage brings squads at its own interval. Without stages the interval
// never changes, and the level being at its last stage means nothing.
void each_stage_has_its_interval() {
    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7839));
    load_catalog(kernel);
    create_living_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});
    constexpr int kNever = 1000000;

    // An interval of N is N ticks of countdown and the squad on the next.
    const PatrolDefinitionConfig staged = staged_definition();
    const std::vector<int> by_time = spawn_ticks(kernel, staged, 400, kNever);
    require(by_time.front() == 20);
    require_gap(by_time, 0, 100, 21);
    require_gap(by_time, 100, 200, 11);
    require_gap(by_time, 200, 300, 6);
    require_gap(by_time, 300, 400, 4);

    // Forced at tick 45: straight to the last stage, and the wait since the
    // squad at 41 counts, so the next is its interval after that one.
    const std::vector<int> forced = spawn_ticks(kernel, staged, 100, 45);
    require(forced[0] == 20 && forced[1] == 41 && forced[2] == 45);
    require_gap(forced, 45, 100, 4);

    PatrolDefinitionConfig plain = staged;
    plain.stages.clear();
    const std::vector<int> unstaged = spawn_ticks(kernel, plain, 400, kNever);
    require(unstaged.front() == 20);
    require_gap(unstaged, 0, 400, 21);
    require(spawn_ticks(kernel, plain, 400, 0) == unstaged);

    Kernel_Destroy(kernel);
}

// One squad at a time, then two, then three, each stage adding to the squads
// already out; and the clock waits for the first player, however long the
// level stood empty.
void each_stage_has_its_ceiling() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7840));
    load_catalog(kernel);

    PatrolDirector director({staged_definition()});
    PatrolGroupRuntime groups;
    for (int tick = 0; tick < 500; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(groups.groups().empty());

    create_living_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});
    std::vector<std::size_t> live;
    for (int tick = 0; tick < 400; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
        live.push_back(groups.groups().size());
    }
    require(live[0] == 1u && live[199] == 1u);
    require(live[200] == 2u && live[299] == 2u);
    require(live[300] == 3u && live[399] == 3u);

    // Back from a forced last stage to the first: nobody is taken away.
    PatrolDirector eased({staged_definition()});
    PatrolGroupRuntime eased_groups;
    for (int tick = 0; tick < 50; ++tick) {
        tick_director(&eased, kernel, &eased_groups, nullptr, 0, true);
    }
    require(eased_groups.groups().size() == 3u);
    for (int tick = 0; tick < 40; ++tick) {
        tick_director(&eased, kernel, &eased_groups, nullptr);
    }
    require(eased_groups.groups().size() == 3u);
    require(eased.retired_group_count() == 0u);

    Kernel_Destroy(kernel);
}

// The whole way round: a mission node marked as the last stage opens in the
// level's runtime and its patrols follow. The control's node is not marked.
void an_open_mission_node_forces_the_last_stage() {
    using network_example::game_server::AgentRuntimeManager;
    using network_example::game_server::GameRuleConditionType;
    using network_example::game_server::GameRuleConfig;
    using network_example::game_server::GameRuleNodeConfig;
    using network_example::game_server::GameServerGameplayConfig;
    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7844));
    load_catalog(kernel);
    create_living_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});

    const auto squads_after = [&](bool marked) {
        GameServerGameplayConfig gameplay;
        gameplay.patrols = {staged_definition()};
        GameRuleNodeConfig countdown;
        countdown.node_id = 1;
        countdown.condition_type = GameRuleConditionType::kCountdown;
        countdown.condition_count = 1000;
        countdown.patrols_last_stage = marked;
        GameRuleConfig rule;
        rule.director_template_id = 9001;
        rule.nodes = {countdown};
        gameplay.game_rules = {rule};
        gameplay.preload_director_template_ids = {9001};
        AgentRuntimeManager manager(kernel, gameplay);
        for (int tick = 0; tick < 60; ++tick) {
            manager.tick(1.0f / 30.0f);
        }
        return manager.patrol_director().spawned_group_count();
    };
    require(squads_after(false) == 1u);
    require(squads_after(true) == 3u);

    Kernel_Destroy(kernel);
}

void unusable_stages_are_rejected() {
    using network_example::game_server::validate_patrol_definition;
    const auto rejected = [](const PatrolDefinitionConfig& definition, const char* why) {
        return validate_patrol_definition(definition).find(why) != std::string::npos;
    };
    PatrolDefinitionConfig late = staged_definition();
    late.stages[0].from_ticks = 1;
    require(rejected(late, "must start at from_share 0"));
    PatrolDefinitionConfig level = staged_definition();
    level.stages[2].from_ticks = level.stages[1].from_ticks;
    require(rejected(level, "rising from_share order"));
    PatrolDefinitionConfig area = mixed_definition();
    require(validate_patrol_definition(area).empty());
    area.stages = staged_definition().stages;
    require(rejected(area, "patrol stages need where mode around_players"));
}

}  // namespace

// ---- Point budget (R4) ----

using network_example::game_server::PatrolIncomeKeypoint;
using network_example::game_server::PatrolIncomeShare;
using network_example::game_server::PatrolPointBudgetConfig;
using network_example::game_server::PatrolSquadCard;

bool near_value(float actual, float wanted, float tolerance = 1e-3f) {
    return std::fabs(actual - wanted) <= tolerance;
}

PatrolSquadCard grunt_pack(std::uint32_t min, std::uint32_t max) {
    PatrolSquadCard card;
    card.name = "pack";
    card.fill = SpawnCompositionEntry{"grunt", kGruntEntityTemplateId, min, max};
    card.fill_points_each = 1.0f;
    return card;
}

// Three points a second flat, 20 alive, one card of 4-6 grunts.
PatrolDefinitionConfig budget_definition() {
    PatrolDefinitionConfig definition = around_definition();
    definition.trigger = network_example::game_server::PatrolSpawnTrigger::kPointBudget;
    definition.composition.clear();
    definition.around_players.floor_interval_ticks = 0;
    PatrolPointBudgetConfig& budget = definition.point_budget;
    budget.income = {PatrolIncomeKeypoint{0, 3.0f, 20.0f}};
    budget.bank_points = 6.0f;
    budget.cards = {grunt_pack(4, 6)};
    return definition;
}

void the_income_curve_is_linear_between_key_points() {
    using namespace network_example::game_server;
    PatrolPointBudgetConfig budget;
    budget.income = {
        PatrolIncomeKeypoint{0, 0.15f, 8.0f},
        PatrolIncomeKeypoint{7200, 0.25f, 14.0f},
        PatrolIncomeKeypoint{14400, 0.40f, 22.0f},
    };
    require(near_value(patrol_income_per_tick(budget, 0) * 30.0f, 0.15f));
    require(near_value(patrol_income_per_tick(budget, 3600) * 30.0f, 0.20f));
    require(near_value(patrol_live_points_at(budget, 3600), 11.0f));
    require(near_value(patrol_live_points_at(budget, 10800), 18.0f));
    // Flat past the last key point.
    require(near_value(patrol_income_per_tick(budget, 1000000) * 30.0f, 0.40f));
    require(near_value(patrol_live_points_at(budget, 1000000), 22.0f));
    budget.extra_member_share = 0.5f;
    require(near_value(patrol_group_scale(budget, 1), 1.0f));
    require(near_value(patrol_group_scale(budget, 3), 2.0f));
}

// Full or not at all, unless a ceiling says less -- then never under min.
void a_card_is_bought_full_unless_a_ceiling_says_less() {
    using network_example::game_server::patrol_card_fill;
    PatrolSquadCard card = grunt_pack(3, 5);
    card.core = {SpawnCompositionEntry{"brute", kBruteEntityTemplateId, 1, 1}};
    card.core_points = 3.0f;
    // 6-8 points. Enough for the least is not enough: it waits for 8.
    require(!patrol_card_fill(card, 7.9f, 100.0f, 100.0f, 100u).has_value());
    require(patrol_card_fill(card, 8.0f, 100.0f, 100.0f, 100u) == 5u);
    // The live ceiling has room for 7: it goes out with 4 grunts on 7 points.
    require(patrol_card_fill(card, 7.0f, 7.0f, 100.0f, 100u) == 4u);
    // Room for 5 is under the card's least.
    require(!patrol_card_fill(card, 100.0f, 5.0f, 100.0f, 100u).has_value());
    // A wallet that can only ever hold 6.5.
    require(patrol_card_fill(card, 6.5f, 100.0f, 6.5f, 100u) == 3u);
    // And agents: the core plus four.
    require(patrol_card_fill(card, 100.0f, 100.0f, 100.0f, 5u) == 4u);
    require(!patrol_card_fill(card, 100.0f, 100.0f, 100.0f, 3u).has_value());
}

void a_card_is_drawn_only_once_unlocked_and_affordable() {
    using network_example::game_server::draw_patrol_card;
    PatrolPointBudgetConfig budget;
    budget.cards = {grunt_pack(4, 6), grunt_pack(10, 12)};
    budget.cards[1].name = "big";
    budget.cards[1].weight = 100;
    budget.cards[1].from_ticks = 1000;
    for (std::uint64_t draw = 0; draw < 64; ++draw) {
        std::uint64_t state = draw;
        require(draw_patrol_card(budget, 999, 100.0f, &state) == 0u);
        state = draw;
        // Unlocked, but under a ceiling of 9 it is never drawable.
        require(draw_patrol_card(budget, 1000, 9.0f, &state) == 0u);
    }
    std::uint32_t big = 0;
    for (std::uint64_t draw = 0; draw < 64; ++draw) {
        std::uint64_t state = draw;
        big += draw_patrol_card(budget, 1000, 100.0f, &state) == 1u ? 1u : 0u;
    }
    require(big > 48u);
    std::uint64_t state = 1;
    require(!draw_patrol_card(budget, 0, 3.0f, &state).has_value());
}

// Halved in a fight, the half to whoever is not, to twice their own; the
// rest stored, and paid out after at up to half again.
void combat_halves_a_group_and_hands_the_half_on() {
    using network_example::game_server::distribute_patrol_income;
    PatrolPointBudgetConfig budget;
    budget.combat_store_points = 10.0f;
    float stored = 0.0f;

    std::vector<float> paid = distribute_patrol_income(
        budget, {PatrolIncomeShare{1.0f, true}, PatrolIncomeShare{1.0f, false}}, &stored);
    require(near_value(paid[0], 0.5f) && near_value(paid[1], 1.5f));
    require(near_value(stored, 0.0f));

    paid = distribute_patrol_income(
        budget,
        {PatrolIncomeShare{1.0f, true}, PatrolIncomeShare{1.0f, false},
         PatrolIncomeShare{1.0f, false}},
        &stored);
    require(near_value(paid[1], 1.25f) && near_value(paid[2], 1.25f));

    // Three fighting, one loner: the loner takes one more, not one and a half.
    paid = distribute_patrol_income(
        budget,
        {PatrolIncomeShare{1.0f, true}, PatrolIncomeShare{1.0f, true},
         PatrolIncomeShare{1.0f, true}, PatrolIncomeShare{1.0f, false}},
        &stored);
    require(near_value(paid[3], 2.0f));
    require(near_value(stored, 0.5f));

    // Everyone fighting: half kept, half stored, to the store's ceiling.
    paid = distribute_patrol_income(budget, {PatrolIncomeShare{20.0f, true}}, &stored);
    require(near_value(paid[0], 10.0f));
    require(near_value(stored, 10.0f));

    // The fight over: half again of the group's own a tick, until it is gone.
    paid = distribute_patrol_income(budget, {PatrolIncomeShare{4.0f, false}}, &stored);
    require(near_value(paid[0], 6.0f) && near_value(stored, 8.0f));

    // No store: what nobody can take is lost.
    budget.combat_store_points = 0.0f;
    stored = 0.0f;
    paid = distribute_patrol_income(budget, {PatrolIncomeShare{2.0f, true}}, &stored);
    require(near_value(paid[0], 1.0f) && near_value(stored, 0.0f));

    // A zone's own share (a boss fight past its charge): 0.75 gives a
    // quarter up; 1.5 is paid on top and gives nothing up.
    paid = distribute_patrol_income(
        budget, {PatrolIncomeShare{1.0f, true, 0.75f}, PatrolIncomeShare{1.0f, false}}, &stored);
    require(near_value(paid[0], 0.75f) && near_value(paid[1], 1.25f));
    paid = distribute_patrol_income(
        budget, {PatrolIncomeShare{1.0f, true, 1.5f}, PatrolIncomeShare{1.0f, false}}, &stored);
    require(near_value(paid[0], 1.5f) && near_value(paid[1], 1.0f));
    using network_example::game_server::patrol_combat_zone_share;
    using network_example::game_server::PatrolCombatZone;
    const std::vector<PatrolCombatZone> zones{
        PatrolCombatZone{KernelVec3{0.0f, 0.0f, 0.0f}, 5.0f, 8.0f},
        PatrolCombatZone{KernelVec3{2.0f, 0.0f, 0.0f}, 5.0f, 8.0f, 1.25f}};
    require(near_value(patrol_combat_zone_share(zones, KernelVec3{1.0f, 0.0f, 0.0f}), 1.25f));
    require(patrol_combat_zone_share(zones, KernelVec3{-4.0f, 0.0f, 0.0f}) < 0.0f);
    require(patrol_combat_zone_share(zones, KernelVec3{40.0f, 0.0f, 0.0f}) < 0.0f);
}

void an_unusable_point_budget_is_rejected() {
    using network_example::game_server::validate_patrol_definition;
    require(validate_patrol_definition(budget_definition()).empty());

    PatrolDefinitionConfig no_cards = budget_definition();
    no_cards.point_budget.cards.clear();
    require(!validate_patrol_definition(no_cards).empty());

    PatrolDefinitionConfig no_curve = budget_definition();
    no_curve.point_budget.income.clear();
    require(!validate_patrol_definition(no_curve).empty());

    PatrolDefinitionConfig late_curve = budget_definition();
    late_curve.point_budget.income.front().at_ticks = 10;
    require(!validate_patrol_definition(late_curve).empty());

    PatrolDefinitionConfig unbankable = budget_definition();
    unbankable.point_budget.bank_points = 3.0f;
    require(!validate_patrol_definition(unbankable).empty());

    PatrolDefinitionConfig only_late = budget_definition();
    only_late.point_budget.cards.front().from_ticks = 100;
    require(!validate_patrol_definition(only_late).empty());

    PatrolDefinitionConfig staged = budget_definition();
    staged.stages = {network_example::game_server::PatrolStageConfig{0, 20, 1}};
    require(!validate_patrol_definition(staged).empty());

    PatrolDefinitionConfig in_area = budget_definition();
    in_area.placement = network_example::game_server::PatrolPlacementMode::kArea;
    require(!validate_patrol_definition(in_area).empty());
}

// A lone player earns 0.1 a tick: the first squad waits until six points
// buy the card full, takes all six, and squads stop at the live ceiling.
void a_point_budget_buys_full_squads_up_to_the_ceiling() {
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7845));
    load_catalog(kernel);
    create_living_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});

    PatrolDirector director({budget_definition()});
    PatrolGroupRuntime groups;
    for (int tick = 0; tick < 55; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(groups.groups().empty());
    for (int tick = 0; tick < 10; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(groups.groups().size() == 1u);
    require(groups.groups().front().member_net_ids.size() == 6u);
    PatrolDirector::BudgetTotals totals = director.budget_totals(1);
    require(near_value(static_cast<float>(totals.spent), 6.0f));
    require(near_value(static_cast<float>(totals.live), 6.0f));
    require(totals.banked < 1.0);

    // 20 live points: three full squads, then a fourth of the least (4)
    // would not fit the 2 left.
    for (int tick = 0; tick < 600; ++tick) {
        tick_director(&director, kernel, &groups, nullptr);
    }
    require(groups.groups().size() == 3u);
    totals = director.budget_totals(1);
    require(near_value(static_cast<float>(totals.live), 18.0f));
    // And the wallet stopped at bank_points rather than saving a wave.
    require(totals.banked <= 6.0 + 1e-3);
    require(director.budget_totals(99).spent == 0.0);

    Kernel_Destroy(kernel);
}

// The same player in a combat zone earns half; a second player away from it
// takes the other half.
void a_group_in_combat_earns_half_and_the_others_take_it() {
    using network_example::game_server::PatrolCombatZone;
    using network_example::game_server::PatrolDirector;
    using network_example::game_server::PatrolGroupRuntime;
    const KernelConfig config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, 7846));
    load_catalog(kernel);
    create_living_player(kernel, KernelVec3{0.0f, 0.0f, 0.0f});

    PatrolDefinitionConfig definition = budget_definition();
    // Nothing is bought: earning is what is measured.
    definition.point_budget.bank_points = 1000.0f;
    definition.point_budget.income.front().live_points = 1.0f;
    definition.point_budget.cards.front().fill.min_count = 1;
    definition.point_budget.cards.front().fill.max_count = 1;
    const std::vector<PatrolCombatZone> zone{
        PatrolCombatZone{KernelVec3{0.0f, 0.0f, 0.0f}, 5.0f, 8.0f}};
    const auto earned = [&](const std::vector<PatrolCombatZone>* zones) {
        PatrolDirector director({definition});
        PatrolGroupRuntime groups;
        for (int tick = 0; tick < 100; ++tick) {
            std::vector<KernelServerEntityState> actors(256);
            for (KernelServerEntityState& state : actors) {
                state.struct_size = sizeof(KernelServerEntityState);
            }
            const std::uint32_t count = Kernel_ServerQueryEntities(
                kernel, network_example::game_server::kEntityTypeActor,
                actors.data(), static_cast<std::uint32_t>(actors.size()));
            director.tick(
                kernel, &groups, nullptr,
                network_example::game_server::ActorStateView{actors.data(), count},
                nullptr, false, zones);
        }
        return static_cast<float>(director.budget_totals(1).earned);
    };
    const float free = earned(nullptr);
    require(near_value(free, 10.0f, 0.05f));
    require(near_value(earned(&zone), 5.0f, 0.05f));

    // A second player out of the zone: 0.05 + 0.15 a tick between them.
    create_living_player(kernel, KernelVec3{200.0f, 0.0f, 0.0f});
    require(near_value(earned(&zone), 20.0f, 0.1f));
    require(near_value(earned(nullptr), 20.0f, 0.1f));

    Kernel_Destroy(kernel);
}

int main() {
    composition_is_floors_plus_capacity();
    a_narrow_band_does_not_saturate_beside_a_wide_one();
    an_unsatisfiable_definition_is_rejected();
    a_formation_ranks_up_behind_the_squad();
    a_patrol_spawns_on_its_interval();
    the_same_seed_spawns_the_same_squad();
    a_finished_patrol_retires_after_its_linger();
    a_squad_in_a_fight_is_never_retired();
    an_empty_server_does_not_sweep_its_patrols_away();
    a_patrol_nobody_is_near_retires_early();
    the_budget_caps_agents_across_definitions();
    the_agent_budget_counts_agents_patrols_did_not_make();
    a_navigable_patrol_routes_around_obstacles();
    an_unwalkable_area_spawns_nothing();
    a_squad_is_aimed_across_a_player();
    the_squad_size_follows_the_group();
    ring_spawns_stay_inside_the_playable_bounds();
    a_ring_route_is_pathed_on_a_navmesh();
    a_failed_ring_waits_before_retrying();
    stages_start_on_their_tick();
    each_stage_has_its_interval();
    each_stage_has_its_ceiling();
    an_open_mission_node_forces_the_last_stage();
    unusable_stages_are_rejected();
    the_income_curve_is_linear_between_key_points();
    a_card_is_bought_full_unless_a_ceiling_says_less();
    a_card_is_drawn_only_once_unlocked_and_affordable();
    combat_halves_a_group_and_hands_the_half_on();
    an_unusable_point_budget_is_rejected();
    a_point_budget_buys_full_squads_up_to_the_ceiling();
    a_group_in_combat_earns_half_and_the_others_take_it();
    return 0;
}
