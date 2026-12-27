// The shipped targeted-strike weapons, driven end to end on a dedicated server
// with the shipped catalog on a flat 200 m plane (the shipped scene is a
// generated terrain, whose heights would move every position below): the
// charge and release, or the press, the mark on the ground, the fall, the
// damage. Every time the checks expect is read from the catalog, so tuning a
// charge or a fuse does not break them. Also prints what one cast measures --
// ticks from release to mark, mark to fall, fall to damage, and how many times
// one target is hit -- because those are the numbers tuning will ask about.
//
// Projectiles report no template over the API, so they are told apart by how
// they move: a mark or a blast rests on the ground, a meteor or a beam falls.
// A second target out of reach is the control for every damage check.
//
// Every check uses require(), never assert(): -c opt compiles assert out along
// with the call inside it.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "game_server/src/agent_runtime.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace {

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr std::uint8_t kIceSpike = 13;
constexpr std::uint8_t kMeteorStormStaff = 14;
constexpr std::uint8_t kRollingThunder = 15;
constexpr std::uint8_t kFireBall = 25;
// rolling_thunder_fire's commit_offset_ticks.
constexpr int kRollingThunderCharge = 30;

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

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

struct Catalog {
    network_example::game_server::GameServerGameplayConfig config;
    network_example::game_server::KernelGameplayCatalogStorage storage;
    std::vector<std::uint8_t> scene_bytes;
};

Catalog load_catalog() {
    const std::vector<std::uint8_t> bundle = read_binary_file(
        (runfiles_root() / "game_server" / "gameplay_catalog_bundle" / "bundle.zip")
            .string());
    Catalog catalog;
    catalog.config =
        network_example::game_server::load_gameplay_config_from_bundle_memory(
            bundle.data(),
            static_cast<std::uint32_t>(bundle.size()),
            "gameplay_catalog.yaml");
    catalog.storage =
        network_example::game_server::build_kernel_gameplay_catalog(catalog.config);
    catalog.scene_bytes = read_binary_file(
        (runfiles_root() / "game_server" / "gameplay_catalog" / "mesh_assets" / "jolt" /
         "plane_200x200.joltmesh")
            .string());
    require(!catalog.scene_bytes.empty());
    return catalog;
}

// A charge action's charge time: its commit_offset_ticks.
int charge_ticks_of(const Catalog& catalog, std::uint8_t weapon) {
    const std::uint32_t fire =
        catalog.config.weapons.definitions[weapon].fire_action_template_id;
    for (const auto& action : catalog.config.action_templates) {
        if (action.definition.action_template_id == fire) {
            require(action.definition.trigger_mode == KernelActionTriggerMode_Charge);
            return static_cast<int>(action.definition.commit_offset_ticks);
        }
    }
    require(false);
    return 0;
}

const KernelProjectileTemplateDefinition& projectile_named(
    const Catalog& catalog, const char* name) {
    for (const auto& projectile : catalog.config.projectile_templates) {
        if (projectile.name == name) {
            return projectile.definition;
        }
    }
    require(false);
    return catalog.config.projectile_templates.front().definition;
}

// An area effect keeps its lifetime with its area mechanics.
int lifetime_of(const Catalog& catalog, const char* name) {
    const KernelProjectileMechanicsDefinition& mechanics =
        projectile_named(catalog, name).mechanics;
    return static_cast<int>(
        std::max(mechanics.lifetime_ticks, mechanics.area_effect.lifetime_ticks));
}

// A number its on_expired trigger passes to its action graph.
int expired_parameter_of(const Catalog& catalog, const char* name, const char* parameter) {
    for (const auto& projectile : catalog.config.projectile_templates) {
        if (projectile.name != name) continue;
        for (const auto& [key, value] : projectile.expired_trigger.parameters) {
            if (key == parameter) return std::stoi(value);
        }
    }
    require(false);
    return 0;
}

std::uint32_t collider_id_of(const Catalog& catalog, const char* name) {
    for (const auto& collider : catalog.config.colliders.templates) {
        if (collider.name == name) {
            return collider.definition.template_id;
        }
    }
    return 0;
}

KernelServerEntityState entity_state(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, net_id, &state));
    return state;
}

std::vector<KernelServerEntityState> projectiles(KernelHandle* kernel) {
    std::vector<KernelServerEntityState> states(256);
    for (KernelServerEntityState& state : states) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel,
        KernelEntityType_Projectile,
        states.data(),
        static_cast<std::uint32_t>(states.size()));
    states.resize(count);
    return states;
}

float speed(const KernelServerEntityState& state) {
    return std::sqrt(
        state.velocity.x * state.velocity.x +
        state.velocity.y * state.velocity.y +
        state.velocity.z * state.velocity.z);
}

float horizontal_distance(const KernelVec3& lhs, const KernelVec3& rhs) {
    return std::hypot(lhs.x - rhs.x, lhs.z - rhs.z);
}

struct Arena {
    KernelHandle* kernel = nullptr;
    std::uint32_t player = 0;
    std::uint32_t target = 0;
    std::uint32_t bystander = 0;
    float ground = 0.0f;
    std::uint32_t next_action = 1;
    std::uint32_t next_seq = 1;

    ~Arena() {
        if (kernel != nullptr) {
            Kernel_Destroy(kernel);
        }
    }

    void tick(int count = 1) {
        for (int index = 0; index < count; ++index) {
            Kernel_Update(kernel, kTickSeconds);
        }
    }

    KernelVec3 launch_point() {
        const KernelServerEntityState state = entity_state(kernel, player);
        return KernelVec3{
            state.position.x, state.position.y + 1.0f, state.position.z};
    }

    // A cast that charges (trigger_mode charge): held for its charge time,
    // then released, which is the tick it casts. Returns with the release sent
    // but not yet ticked, so the caller's first tick is the cast.
    void charge_and_release(std::uint8_t weapon, const KernelVec3& aim_at, int charge_ticks) {
        const KernelVec3 from = launch_point();
        const KernelVec3 aim{aim_at.x - from.x, aim_at.y - from.y, aim_at.z - from.z};
        const std::uint32_t action = 9000u + next_action++;
        for (int index = 0; index <= charge_ticks; ++index) {
            const bool release = index == charge_ticks;
            KernelPlayerInput input{};
            input.input_seq = next_seq++;
            input.aim_dir = aim;
            input.selected_weapon = weapon;
            if (index == 0) {
                input.action_intent =
                    KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            }
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(release ? 0u : 1u), 0u, 0u};
            require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
            if (!release) tick();
        }
    }

    void reload() {
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
        input.selected_weapon = static_cast<std::uint8_t>(
            entity_state(kernel, player).weapon_ids[0]);
        input.action_intent = KernelActionIntent{
            9000u + next_action++, KernelActionBinding_Reload, 0u, 0u};
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
        for (int waited = 0; waited < 200 && ammo() == 0u; ++waited) tick();
        require(ammo() > 0u);
        tick(5);
    }

    std::uint16_t ammo() { return entity_state(kernel, player).ammo[0]; }
};

std::uint32_t spawn_actor(
    KernelHandle* kernel,
    std::uint32_t template_id,
    std::uint16_t actor_type,
    const KernelVec3& position) {
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = network_example::game_server::kEntityTypeActor;
    create.actor_type = actor_type;
    create.entity_template_id = template_id;
    create.actor_template_id = template_id;
    create.position = position;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
    require(net_id != 0);
    require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, template_id));
    return net_id;
}

// A dedicated server on the shipped scene: the player holding `weapon` in its
// only slot, a grunt 8 m ahead, and a second grunt 30 m off to the side that no
// cast here reaches.
void open_arena(
    const Catalog& catalog,
    std::uint8_t weapon,
    std::uint16_t port,
    Arena* arena) {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;
    config.max_events = 4096;
    config.max_render_states = 256;
    arena->kernel = Kernel_Create(&config);
    require(arena->kernel != nullptr);

    KernelStaticCollisionSceneConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.artifact_bytes = catalog.scene_bytes.data();
    scene.artifact_size = static_cast<std::uint32_t>(catalog.scene_bytes.size());
    scene.scene_id = catalog.config.static_collision_scene.scene_id;
    scene.collider_id = catalog.config.static_collision_scene.collider_id;
    scene.collision_layer = catalog.config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(arena->kernel, &scene));
    require(Kernel_StartDedicatedServer(arena->kernel, port));
    require(Kernel_LoadGameplayCatalog(
        arena->kernel, &catalog.storage.definition, nullptr));

    const std::uint32_t player_template = catalog.config.player.actor_template_id;
    const network_example::game_server::ActorTemplateConfig* grunt = nullptr;
    for (const auto& candidate : catalog.config.actor_templates) {
        if (candidate.name == "chaser_grunt") {
            grunt = &candidate;
        }
    }
    require(player_template != 0);
    require(grunt != nullptr);

    arena->player = spawn_actor(
        arena->kernel, player_template,
        network_example::game_server::kActorTypePlayer,
        KernelVec3{0.0f, 1.0f, 0.0f});
    arena->target = spawn_actor(
        arena->kernel, grunt->actor_template_id,
        network_example::game_server::kActorTypeAgent,
        KernelVec3{8.0f, 1.0f, 0.0f});
    arena->bystander = spawn_actor(
        arena->kernel, grunt->actor_template_id,
        network_example::game_server::kActorTypeAgent,
        KernelVec3{0.0f, 1.0f, 30.0f});

    KernelWeaponMechanicsDefinition mechanics =
        catalog.config.weapons.definitions[weapon];
    require(catalog.config.weapons.configured[weapon]);
    require(Kernel_ServerSetEntityWeaponMechanics(
        arena->kernel, arena->player, &mechanics));
    KernelCombatStateDefinition combat{};
    combat.struct_size = sizeof(combat);
    // Past the 130 of its own ice cone.
    combat.hp = 500;
    combat.max_hp = 500;
    combat.active_weapon_slot = 0;
    combat.weapon_slot_count = 1;
    combat.collider_template_id = collider_id_of(catalog, "player_hit_aabb");
    require(combat.collider_template_id != 0);
    combat.move_speed_meters_per_second = 5.0f;
    combat.hitbox_center = KernelVec3{0.0f, 0.9f, 0.0f};
    combat.hitbox_half_extents = KernelVec3{0.35f, 0.9f, 0.35f};
    combat.weapon_ids[0] = weapon;
    combat.ammo[0] = mechanics.magazine_size;
    combat.reserve_magazines[0] = 20;
    require(Kernel_ServerSetEntityCombatState(arena->kernel, arena->player, &combat));

    // Let everyone settle, then take the ground from the player: a scene that
    // silently failed to load would leave them falling, and every position
    // below would be meaningless.
    arena->tick(30);
    const KernelServerEntityState settled = entity_state(arena->kernel, arena->player);
    require(std::fabs(settled.velocity.y) < 0.05f);
    require(settled.position.y > -2.0f && settled.position.y < 3.0f);
    arena->ground = settled.position.y;
    require(std::fabs(entity_state(arena->kernel, arena->target).position.y -
                      arena->ground) < 0.5f);
}

std::uint32_t status_id_of(const Catalog& catalog, const char* name) {
    for (const auto& status : catalog.config.status_effect_templates) {
        if (status.name == name) return status.status_effect_id;
    }
    require(false);
    return 0;
}

bool has_status(KernelHandle* kernel, std::uint32_t net_id, std::uint32_t status_id) {
    std::vector<KernelStatusEffectView> views(16);
    for (KernelStatusEffectView& view : views) view.struct_size = sizeof(view);
    const std::uint32_t count = Kernel_QueryStatusEffects(
        kernel, net_id, views.data(), static_cast<std::uint32_t>(views.size()));
    require(count <= views.size());
    return std::any_of(views.begin(), views.begin() + count, [&](const auto& view) {
        return view.status_effect_id == status_id;
    });
}

std::uint32_t entity_template_of(const Catalog& catalog, const char* name) {
    for (const auto& candidate : catalog.config.entity_templates) {
        if (candidate.name == name) return candidate.actor_template_id;
    }
    require(false);
    return 0;
}

std::uint32_t entity_count(KernelHandle* kernel, std::uint32_t type) {
    return Kernel_ServerQueryEntities(kernel, type, nullptr, 0u);
}

// Ice Spike at the grunt, charged and released: the mark lands at its feet on
// the next tick and the cone breaks through when it expires, with nothing
// falling in between: the grunt takes the whole 130 and goes up. So do the
// caster, standing in the blast, and a teammate 4 m past the grunt. The bystander
// is not reached, and no pillar is left.
void ice_spike_lands_on_the_target(const Catalog& catalog) {
    Arena arena;
    open_arena(catalog, kIceSpike, 7891, &arena);
    const KernelVec3 beside{12.0f, arena.ground, 0.0f};
    const std::uint32_t teammate = spawn_actor(
        arena.kernel, catalog.config.player.actor_template_id,
        network_example::game_server::kActorTypePlayer, beside);
    const KernelVec3 close{6.5f, arena.ground, 0.0f};
    const KernelQuat upright{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(arena.kernel, arena.player, &close, &upright));
    arena.tick(15);
    const KernelServerEntityState target = entity_state(arena.kernel, arena.target);
    const KernelServerEntityState caster = entity_state(arena.kernel, arena.player);
    const KernelServerEntityState friend_before = entity_state(arena.kernel, teammate);
    const std::uint16_t bystander_hp = entity_state(arena.kernel, arena.bystander).hp;
    const std::uint32_t props = entity_count(arena.kernel, KernelEntityType_Prop);
    const std::uint16_t full = catalog.config.weapons.definitions[kIceSpike].magazine_size;
    require(arena.ammo() == full);
    const int mark_life = lifetime_of(catalog, "ice_spike_cone_marker");
    require(mark_life == 45);
    const KernelProjectileMechanicsDefinition& blast =
        projectile_named(catalog, "ice_spike_cone_blast").mechanics;
    require(blast.area_effect.damage_per_interval == 130u);
    require(blast.damage_falloff == KernelProjectileDamageFalloff_None);

    arena.charge_and_release(kIceSpike, KernelVec3{
        target.position.x, target.position.y + 0.8f, target.position.z},
        charge_ticks_of(catalog, kIceSpike));
    int mark_tick = -1;
    int hit_tick = -1;
    float fastest_up = 0.0f, caster_up = 0.0f, friend_up = 0.0f;
    KernelVec3 mark{};
    for (int tick = 1; tick <= mark_life + 60; ++tick) {
        arena.tick();
        for (const KernelServerEntityState& projectile : projectiles(arena.kernel)) {
            require(speed(projectile) < 1e-3f);
            if (mark_tick < 0) {
                mark_tick = tick;
                mark = projectile.position;
            }
        }
        const KernelServerEntityState now = entity_state(arena.kernel, arena.target);
        if (hit_tick < 0 && now.hp < target.hp) hit_tick = tick;
        fastest_up = std::max(fastest_up, now.velocity.y);
        caster_up = std::max(caster_up, entity_state(arena.kernel, arena.player).velocity.y);
        friend_up = std::max(friend_up, entity_state(arena.kernel, teammate).velocity.y);
        require(entity_count(arena.kernel, KernelEntityType_Prop) == props);
    }
    const float caster_off = horizontal_distance(mark, caster.position);
    const float friend_off = horizontal_distance(mark, friend_before.position);
    std::printf(
        "ice_spike: mark +%d ticks, damage +%d (from release), grunt %u -> %u hp, "
        "thrown up at %.1f m/s; caster %.2f m and teammate %.2f m from the mark\n",
        mark_tick, hit_tick, static_cast<unsigned>(target.hp),
        static_cast<unsigned>(entity_state(arena.kernel, arena.target).hp), fastest_up,
        caster_off, friend_off);
    require(mark_tick >= 1 && mark_tick <= 2);
    require(horizontal_distance(mark, target.position) < 0.6f);
    require(std::fabs(mark.y - arena.ground) < 0.3f);
    require(hit_tick - mark_tick >= mark_life - 1 && hit_tick - mark_tick <= mark_life + 2);
    // Once, all of it.
    require(entity_state(arena.kernel, arena.target).hp + 130u == target.hp);
    require(fastest_up > 2.0f);
    require(caster_off < 2.3f && friend_off > 3.0f && friend_off < 4.8f);
    require(entity_state(arena.kernel, arena.player).hp + 130u == caster.hp);
    require(entity_state(arena.kernel, teammate).hp + 130u == friend_before.hp);
    require(caster_up > 2.0f && friend_up > 2.0f);
    require(projectiles(arena.kernel).empty());
    require(arena.ammo() + 1u == full);
    require(entity_state(arena.kernel, arena.bystander).hp == bystander_hp);
}

// Forty casts with a grunt and the gingerbread king side by side in the blast:
// both take every one, the grunt is thrown up by every one and slowed by some
// (30% each), and the king by none (his force_resistance is past the lift and
// the slow both).
void ice_spike_slows_some_and_never_the_king(const Catalog& catalog) {
    Arena arena;
    open_arena(catalog, kIceSpike, 7896, &arena);
    const std::uint32_t freeze = status_id_of(catalog, "freeze");
    const KernelVec3 grunt_at{8.0f, arena.ground, 0.0f};
    const KernelVec3 king_at{9.5f, arena.ground, 0.0f};
    const KernelQuat upright{0.0f, 0.0f, 0.0f, 1.0f};
    const std::uint32_t king = spawn_actor(
        arena.kernel, entity_template_of(catalog, "gingerbread_king"),
        network_example::game_server::kActorTypeAgent, king_at);
    arena.tick(15);
    const int charge = charge_ticks_of(catalog, kIceSpike);
    const int mark_life = lifetime_of(catalog, "ice_spike_cone_marker");
    constexpr int kCasts = 40;
    int grunt_hits = 0, grunt_lifts = 0, grunt_slows = 0;
    int king_hits = 0, king_lifts = 0, king_slows = 0;
    for (int cast = 0; cast < kCasts; ++cast) {
        (void)Kernel_ServerRemoveStatusEffect(arena.kernel, arena.target, freeze);
        require(Kernel_ServerSetEntityTransform(arena.kernel, arena.target, &grunt_at, &upright));
        require(Kernel_ServerSetEntityTransform(arena.kernel, king, &king_at, &upright));
        for (const std::uint32_t id : {arena.target, king}) {
            require(Kernel_ServerSetEntityHealth(arena.kernel, id, entity_state(arena.kernel, id).max_hp));
        }
        if (arena.ammo() == 0u) arena.reload();
        arena.tick(2);
        require(!has_status(arena.kernel, arena.target, freeze));
        const std::uint16_t grunt_hp = entity_state(arena.kernel, arena.target).hp;
        const std::uint16_t king_hp = entity_state(arena.kernel, king).hp;
        const std::uint16_t ammo = arena.ammo();
        // At the ground by the grunt, on the king's side: both within 5 m.
        arena.charge_and_release(
            kIceSpike, KernelVec3{8.4f, arena.ground, 0.0f}, charge);
        float grunt_up = 0.0f, king_up = 0.0f;
        bool king_slowed = false;
        for (int tick = 0; tick < mark_life + 30; ++tick) {
            // Standing still is an input too: with none, the push of one cast
            // carries the grunt out of the next (130 is under the stagger
            // threshold that would stop it).
            KernelPlayerInput still{};
            still.input_seq = arena.next_seq++;
            still.aim_dir = KernelVec3{-1.0f, 0.0f, 0.0f};
            require(Kernel_ServerSubmitEntityInput(arena.kernel, arena.target, &still));
            arena.tick();
            grunt_up = std::max(grunt_up, entity_state(arena.kernel, arena.target).velocity.y);
            king_up = std::max(king_up, entity_state(arena.kernel, king).velocity.y);
            king_slowed = king_slowed || has_status(arena.kernel, king, freeze);
        }
        require(arena.ammo() + 1u == ammo);
        grunt_hits += entity_state(arena.kernel, arena.target).hp + 130u == grunt_hp;
        king_hits += entity_state(arena.kernel, king).hp + 130u == king_hp;
        grunt_lifts += grunt_up > 2.0f;
        king_lifts += king_up > 0.5f;
        grunt_slows += has_status(arena.kernel, arena.target, freeze);
        king_slows += king_slowed;
    }
    std::printf(
        "ice_spike x%d: grunt hit %d, lifted %d, slowed %d; king hit %d, lifted %d, slowed %d\n",
        kCasts, grunt_hits, grunt_lifts, grunt_slows, king_hits, king_lifts, king_slows);
    require(grunt_hits == kCasts && king_hits == kCasts);
    require(grunt_lifts == kCasts);
    require(king_lifts == 0 && king_slows == 0);
    // 12 expected of 40; the rolls are seeded, so this never flickers.
    require(grunt_slows >= 5 && grunt_slows <= 21);
}

// Aimed at the sky: no mark, no charge spent.
void ice_spike_refuses_the_sky(const Catalog& catalog) {
    Arena arena;
    open_arena(catalog, kIceSpike, 7892, &arena);
    const std::uint16_t full = arena.ammo();
    const KernelVec3 from = arena.launch_point();
    arena.charge_and_release(kIceSpike, KernelVec3{from.x + 2.0f, from.y + 50.0f, from.z},
                             charge_ticks_of(catalog, kIceSpike));
    arena.tick(5);
    require(projectiles(arena.kernel).empty());
    require(arena.ammo() == full);
}

// A player on the king, 12 m off, casting as fast as a charge staff lets them
// and reloading when it is empty: the ticks from one cast to the next, from one
// magazine's first cast to the next one's, and the damage a second over that.
struct Sustained {
    int cast_ticks = 0;
    int magazine_ticks = 0;
    float damage_per_cast = 0.0f;
    float damage_per_second = 0.0f;
};

Sustained sustained_damage(const Catalog& catalog, std::uint8_t weapon, std::uint16_t port) {
    Arena arena;
    open_arena(catalog, weapon, port, &arena);
    const KernelQuat upright{0.0f, 0.0f, 0.0f, 1.0f};
    const KernelVec3 away{0.0f, arena.ground, -30.0f};
    require(Kernel_ServerSetEntityTransform(arena.kernel, arena.target, &away, &upright));
    const std::uint32_t king = spawn_actor(
        arena.kernel, entity_template_of(catalog, "gingerbread_king"),
        network_example::game_server::kActorTypeAgent,
        KernelVec3{12.0f, arena.ground, 0.0f});
    arena.tick(15);
    const int charge = charge_ticks_of(catalog, weapon);
    const std::uint32_t fire_action =
        catalog.config.weapons.definitions[weapon].fire_action_template_id;
    const int magazine = catalog.config.weapons.definitions[weapon].magazine_size;
    constexpr int kMagazines = 3;
    const std::uint16_t full = entity_state(arena.kernel, king).max_hp;
    require(Kernel_ServerSetEntityHealth(arena.kernel, king, full));
    std::vector<int> casts;
    std::uint32_t damage = 0;
    std::uint32_t action = 0;
    int held = 0;
    // One cast into the fourth magazine, to time the third's reload; its damage
    // is not counted, as nothing is once every counted cast has landed.
    for (int tick = 0; tick < 2000 && static_cast<int>(casts.size()) <= kMagazines * magazine; ++tick) {
        const KernelServerEntityState me = entity_state(arena.kernel, arena.player);
        const bool charging = me.action.phase == KernelActionPhase_Windup &&
            me.action.action_template_id == fire_action;
        const KernelVec3 from = arena.launch_point();
        const KernelVec3 at = entity_state(arena.kernel, king).position;
        KernelPlayerInput input{};
        input.input_seq = arena.next_seq++;
        input.aim_dir = KernelVec3{at.x - from.x, at.y + 2.5f - from.y, at.z - from.z};
        input.selected_weapon = weapon;
        if (charging) {
            ++held;
            input.action_input = KernelActionInput{
                action, static_cast<std::uint8_t>(held < charge ? 1u : 0u), 0u, 0u};
        } else if (me.is_reloading == 0u) {
            // Pressed every tick until one is taken.
            action = 9000u + arena.next_action++;
            held = 0;
            const bool empty = me.ammo[0] == 0u;
            input.action_intent = KernelActionIntent{
                action,
                static_cast<std::uint8_t>(
                    empty ? KernelActionBinding_Reload : KernelActionBinding_PrimaryFire),
                0u, 0u};
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(empty ? 0u : 1u), 0u, 0u};
        }
        require(Kernel_ServerSubmitEntityInput(arena.kernel, arena.player, &input));
        arena.tick();
        if (arena.ammo() + 1u == me.ammo[0]) casts.push_back(tick);
        const std::uint16_t hp = entity_state(arena.kernel, king).hp;
        damage += full - hp;
        require(Kernel_ServerSetEntityHealth(arena.kernel, king, full));
    }
    require(static_cast<int>(casts.size()) == kMagazines * magazine + 1);
    Sustained out;
    out.cast_ticks = casts[1] - casts[0];
    out.magazine_ticks = casts[magazine] - casts[0];
    for (int k = 1; k < kMagazines * magazine + 1; ++k) {
        require(casts[k] - casts[k - 1] ==
                (k % magazine == 0 ? out.magazine_ticks - (magazine - 1) * out.cast_ticks
                                   : out.cast_ticks));
    }
    out.damage_per_cast = static_cast<float>(damage) / static_cast<float>(kMagazines * magazine);
    out.damage_per_second =
        out.damage_per_cast * static_cast<float>(magazine) * 30.0f /
        static_cast<float>(out.magazine_ticks);
    return out;
}

// Ice Spike is the quick control staff: a cast every 24 ticks, and about 0.7 of
// Fire Ball's damage a second, reloads and its direct hit counted (user
// 2026-12-27).
void ice_spike_deals_seven_tenths_of_fire_ball(const Catalog& catalog) {
    const Sustained ice = sustained_damage(catalog, kIceSpike, 7899);
    const Sustained fire = sustained_damage(catalog, kFireBall, 7900);
    for (const auto& [name, s] : {std::pair{"ice_spike", ice}, std::pair{"fire_ball", fire}}) {
        std::printf("%s: a cast every %d ticks, a magazine every %d, %.1f a cast, %.1f a second\n",
                    name, s.cast_ticks, s.magazine_ticks, s.damage_per_cast, s.damage_per_second);
    }
    std::printf("ice_spike / fire_ball: %.3f\n", ice.damage_per_second / fire.damage_per_second);
    require(ice.cast_ticks == 24);
    const float ratio = ice.damage_per_second / fire.damage_per_second;
    require(ratio > 0.65f && ratio < 0.75f);
}

// Meteor Storm at the ground by the grunt, charged and released: as many
// meteors as fuses scattered around the aim point, each falling for its
// fall_ticks and starting spread / count ticks after the last on average, the
// bystander never hit.
// The storm marker is the root of a derived chain, so it outlives its own
// expiry for as long as the chain could last -- the kernel works that out
// from the templates: the latest a fuse can expire, then the meteor's whole
// lifetime and its blast's -- and goes the tick after, never before the
// chain's last piece.
void meteor_storm_scatters_around_the_aim(const Catalog& catalog) {
    Arena arena;
    open_arena(catalog, kMeteorStormStaff, 7893, &arena);
    const KernelServerEntityState target = entity_state(arena.kernel, arena.target);
    const std::uint16_t bystander_hp =
        entity_state(arena.kernel, arena.bystander).hp;
    const std::uint16_t full = arena.ammo();
    const KernelProjectileMechanicsDefinition& blast =
        projectile_named(catalog, "meteor_storm_strike_blast").mechanics;
    // A blast of 1000, falling off linearly to its edge.
    require(blast.damage == 1000u && blast.area_effect.damage_per_interval == 1000u);
    require(blast.damage_falloff == KernelProjectileDamageFalloff_Linear);
    const int marker_life = lifetime_of(catalog, "meteor_storm_barrage_marker");
    const int fuse_life = lifetime_of(catalog, "meteor_storm_strike_fuse");
    // The window the fuses' extra lifetimes are spread over.
    const int fuse_spread =
        expired_parameter_of(catalog, "meteor_storm_barrage_marker", "lifetime_spread");
    const int chain_ticks = fuse_life + fuse_spread +
        lifetime_of(catalog, "meteor_storm_strike_body") +
        lifetime_of(catalog, "meteor_storm_strike_blast");
    const KernelVec3 aim{target.position.x - 1.0f, arena.ground, target.position.z};
    arena.charge_and_release(kMeteorStormStaff, aim, charge_ticks_of(catalog, kMeteorStormStaff));

    std::size_t most_resting = 0;
    std::uint32_t root = 0;
    int root_last_seen = -1;
    int last_meteor_seen = -1;
    int last_piece_seen = -1;
    std::vector<std::uint32_t> meteors;
    // Each meteor's first and last tick seen falling.
    std::map<std::uint32_t, std::pair<int, int>> falling;
    int hits = 0;
    std::uint16_t hp = target.hp;
    float farthest_mark = 0.0f;
    // Long enough to see the root go after the longest chain.
    const int watch_ticks = marker_life + chain_ticks + 10;
    for (int tick = 1; tick <= watch_ticks; ++tick) {
        arena.tick();
        std::size_t resting = 0;
        for (const KernelServerEntityState& projectile : projectiles(arena.kernel)) {
            if (tick == 1 && speed(projectile) < 1e-3f) {
                root = projectile.net_id;
            }
            if (projectile.net_id == root) {
                root_last_seen = tick;
                continue;
            }
            last_piece_seen = tick;
            if (speed(projectile) < 1e-3f) {
                ++resting;
                farthest_mark = std::max(
                    farthest_mark, horizontal_distance(projectile.position, aim));
            } else if (projectile.velocity.y < -10.0f) {
                last_meteor_seen = tick;
                auto [entry, added] = falling.try_emplace(projectile.net_id, tick, tick);
                if (!added) entry->second.second = tick;
                if (std::find(meteors.begin(), meteors.end(), projectile.net_id) ==
                    meteors.end()) {
                    meteors.push_back(projectile.net_id);
                }
            }
        }
        // Between the storm mark expiring and the first fuse expiring only
        // fuses rest on the ground.
        if (tick >= marker_life + 2 && tick < marker_life + fuse_life) {
            most_resting = std::max(most_resting, resting);
        }
        // The storm is tight enough now to kill the grunt: gone counts as hit.
        KernelServerEntityState now_state{};
        now_state.struct_size = sizeof(now_state);
        const std::uint16_t now =
            Kernel_ServerGetEntityState(arena.kernel, arena.target, &now_state) ? now_state.hp : 0u;
        if (now < hp) {
            ++hits;
            hp = now;
        }
    }
    std::printf(
        "meteor_storm: %zu fuses, %zu meteors, farthest mark %.2f m, "
        "grunt hit %d times (%u -> %u hp), last meteor +%d, last piece +%d, "
        "root held to +%d\n",
        most_resting, meteors.size(), farthest_mark, hits,
        static_cast<unsigned>(target.hp), static_cast<unsigned>(hp),
        last_meteor_seen, last_piece_seen, root_last_seen);
    require(root != 0);
    require(arena.ammo() + 1u == full);
    require(most_resting >= 16 && most_resting <= 20);
    require(meteors.size() == most_resting);
    // Scattered within 9 m of the aim.
    require(farthest_mark <= 9.0f);
    // That tight, a grunt 1 m from the aim takes at least one.
    require(hits >= 1);
    // Each falls for its fall_ticks, and they start a share of the spread
    // window apart: spread / count on average.
    const int fall = static_cast<int>(
        projectile_named(catalog, "meteor_storm_strike_body").mechanics.launch.fall_ticks);
    std::vector<int> starts;
    for (const auto& [net_id, seen] : falling) {
        const int ticks = seen.second - seen.first + 1;
        require(ticks >= fall - 3 && ticks <= fall + 1);
        starts.push_back(seen.first);
    }
    std::sort(starts.begin(), starts.end());
    require(starts.size() >= 2u);
    const float mean_gap = static_cast<float>(starts.back() - starts.front()) /
        static_cast<float>(starts.size() - 1u);
    const float expected_gap = static_cast<float>(fuse_spread) / static_cast<float>(starts.size());
    std::printf("meteor_storm: fall %d ticks, mean gap %.2f ticks (spread/count %.2f)\n",
                fall, mean_gap, expected_gap);
    require(std::fabs(mean_gap - expected_gap) < 1.5f);
    // Iteration i expires in the i-th of `count` slices of the window, so the
    // first and last meteors appear nearly the whole window apart, never more.
    const int span = starts.back() - starts.front();
    std::printf("meteor_storm: first to last meteor %d ticks (%.1f s), last lands %.1f s in\n",
                span, span * kTickSeconds, (span + fall) * kTickSeconds);
    require(span < fuse_spread);
    require(span > fuse_spread - 2 * fuse_spread / static_cast<int>(starts.size()));
    require(last_piece_seen > last_meteor_seen);
    require(root_last_seen >= last_piece_seen);
    require(root_last_seen >= marker_life + chain_ticks - 1 &&
            root_last_seen <= marker_life + chain_ticks + 1);
    require(root_last_seen < watch_ticks);
    require(entity_state(arena.kernel, arena.bystander).hp == bystander_hp);
}

// Rolling Thunder from the caster along `heading`: six marks 3.5 m apart on the
// ground, one blast on each, three ticks apart. `pitch` is the aim's rise: the
// sky or the floor, the line is the same.
void rolling_thunder_runs_ahead(
    const Catalog& catalog, float heading_degrees, float pitch, std::uint16_t port) {
    Arena arena;
    open_arena(catalog, kRollingThunder, port, &arena);
    const float heading = heading_degrees * 3.14159265f / 180.0f;
    const KernelVec3 along{std::cos(heading), 0.0f, std::sin(heading)};
    const KernelVec3 from = arena.launch_point();
    const std::uint16_t full = arena.ammo();
    const std::uint16_t caster_hp = entity_state(arena.kernel, arena.player).hp;
    const std::uint16_t bystander_hp = entity_state(arena.kernel, arena.bystander).hp;
    const KernelVec3 aim{
        from.x + 10.0f * along.x, from.y + 10.0f * pitch, from.z + 10.0f * along.z};
    // Let go a tick early: nothing is cast and nothing spent.
    arena.charge_and_release(kRollingThunder, aim, kRollingThunderCharge - 1);
    arena.tick(5);
    require(arena.ammo() == full);
    arena.charge_and_release(kRollingThunder, aim, kRollingThunderCharge);
    // First and last tick each projectile resting on the ground was seen.
    std::map<std::uint32_t, std::pair<int, int>> seen;
    std::map<std::uint32_t, float> distance;
    for (int tick = 1; tick <= 45; ++tick) {
        arena.tick();
        for (const KernelServerEntityState& piece : projectiles(arena.kernel)) {
            const float x = piece.position.x - from.x;
            const float z = piece.position.z - from.z;
            const float ahead = x * along.x + z * along.z;
            if (ahead < 1.0f) continue;  // the root, at the caster
            require(std::fabs(x * along.z - z * along.x) < 0.02f);
            require(std::fabs(piece.position.y - arena.ground) < 0.1f);
            require(speed(piece) < 1e-3f);
            if (seen.count(piece.net_id) == 0u) seen[piece.net_id] = {tick, tick};
            seen[piece.net_id].second = tick;
            distance[piece.net_id] = ahead;
        }
    }
    std::vector<std::uint32_t> marks;
    std::vector<std::uint32_t> blasts;
    const int first_tick = seen.empty() ? 0 : seen.begin()->second.first;
    for (const auto& [net_id, ticks] : seen) {
        (ticks.first == first_tick ? marks : blasts).push_back(net_id);
    }
    require(marks.size() == 6u && blasts.size() == 6u);
    std::printf("rolling_thunder %.0f deg pitch %.1f: marks +%d, blasts", heading_degrees,
                pitch, first_tick);
    for (std::size_t index = 0; index < 6u; ++index) {
        const float expected = 3.5f * static_cast<float>(index + 1u);
        require(std::fabs(distance[marks[index]] - expected) < 0.02f);
        require(std::fabs(distance[blasts[index]] - expected) < 0.02f);
        const int blast_tick = seen[blasts[index]].first;
        std::printf(" +%d", blast_tick);
        require(blast_tick - seen[blasts[0]].first == static_cast<int>(3u * index));
    }
    std::printf("\n");
    require(first_tick >= 1 && first_tick <= 3);
    require(seen[blasts[0]].first - first_tick >= 14 &&
            seen[blasts[0]].first - first_tick <= 16);
    require(arena.ammo() + 1u == full);
    // Standing still it is out of its own first strike.
    require(entity_state(arena.kernel, arena.player).hp == caster_hp);
    require(entity_state(arena.kernel, arena.bystander).hp == bystander_hp);
}

// What one cast does to a grunt and to the king standing in it, and that the
// caster is hurt by running into it.
void rolling_thunder_hurts_what_it_reaches(const Catalog& catalog) {
    // A strike reaches no further than one of Call Lightning's.
    float thunder = 0.0f;
    float call = 0.0f;
    for (const auto& collider : catalog.config.colliders.templates) {
        if (collider.name == "rolling_thunder_blast_sphere") thunder = collider.definition.shape_params.x;
        if (collider.name == "call_lightning_strike_blast_sphere") call = collider.definition.shape_params.x;
    }
    require(thunder > 0.0f && thunder <= call);
    {
        Arena arena;
        open_arena(catalog, kRollingThunder, 7897, &arena);
        const network_example::game_server::ActorTemplateConfig* king = nullptr;
        for (const auto& candidate : catalog.config.actor_templates) {
            if (candidate.name == "gingerbread_king") king = &candidate;
        }
        require(king != nullptr);
        const std::uint32_t boss = spawn_actor(
            arena.kernel, king->actor_template_id,
            network_example::game_server::kActorTypeAgent, KernelVec3{14.0f, 1.0f, 0.0f});
        arena.tick(30);
        const int grunt_before = entity_state(arena.kernel, arena.target).hp;
        const int boss_before = entity_state(arena.kernel, boss).hp;
        const KernelVec3 from = arena.launch_point();
        arena.charge_and_release(
            kRollingThunder, KernelVec3{from.x + 10.0f, from.y, from.z}, kRollingThunderCharge);
        arena.tick(45);
        const int grunt = grunt_before - entity_state(arena.kernel, arena.target).hp;
        const int boss_damage = boss_before - entity_state(arena.kernel, boss).hp;
        std::printf("rolling_thunder: grunt at 8 m -%d, king at 14 m -%d a cast\n",
                    grunt, boss_damage);
        require(grunt > 0);
        // More than one strike reaches him, never all six.
        require(boss_damage > 120 && boss_damage < 360);
    }
    Arena arena;
    open_arena(catalog, kRollingThunder, 7898, &arena);
    const std::uint16_t caster_hp = entity_state(arena.kernel, arena.player).hp;
    const KernelVec3 from = arena.launch_point();
    // Away from the grunt, which would stop the run.
    arena.charge_and_release(
        kRollingThunder, KernelVec3{from.x, from.y, from.z - 10.0f}, kRollingThunderCharge);
    arena.tick();
    for (int tick = 0; tick < 20; ++tick) {
        KernelPlayerInput input{};
        input.input_seq = arena.next_seq++;
        input.move = KernelVec2{0.0f, -1.0f};
        input.aim_dir = KernelVec3{0.0f, 0.0f, -1.0f};
        input.selected_weapon = kRollingThunder;
        require(Kernel_ServerSubmitEntityInput(arena.kernel, arena.player, &input));
        arena.tick();
    }
    const KernelServerEntityState after = entity_state(arena.kernel, arena.player);
    std::printf("rolling_thunder: running caster went %.1f m, hp %u -> %u\n",
                horizontal_distance(after.position, from), caster_hp, after.hp);
    require(after.hp < caster_hp);
}

}  // namespace

int main() {
    const Catalog catalog = load_catalog();
    ice_spike_lands_on_the_target(catalog);
    ice_spike_slows_some_and_never_the_king(catalog);
    ice_spike_refuses_the_sky(catalog);
    ice_spike_deals_seven_tenths_of_fire_ball(catalog);
    meteor_storm_scatters_around_the_aim(catalog);
    rolling_thunder_runs_ahead(catalog, 90.0f + 53.0f, 0.0f, 7894);
    rolling_thunder_runs_ahead(catalog, -120.0f, 1.5f, 7895);
    rolling_thunder_runs_ahead(catalog, -60.0f, -0.5f, 7896);
    rolling_thunder_hurts_what_it_reaches(catalog);
    std::printf("targeted_strike_catalog_test passed\n");
    return 0;
}
