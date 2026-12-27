// WA7 (2026-12-26): the initial camp's Lesser Meteor Storm and Lesser Call
// Lightning, next to the full staffs, on a dedicated server with the shipped
// catalog on a flat plane. How many strikes a cast calls, what each blast is
// worth, that a caster under it is hurt, and what a cast does to a king
// standing still on the aimed point, measured over many casts.
// (That they break after two casts and are carried beside the full ones:
// destroy_when_empty_test.)
//
// Every check uses require(), never assert(): -c opt compiles assert out along
// with the call inside it.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "game_server/src/boss_damage_log.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace {

namespace fs = std::filesystem;
namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr std::uint16_t kKingHp = 15000;
constexpr int kCasts = 80;

fs::path runfiles_catalog() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
}

const gs::ActorTemplateConfig& actor_named(
    const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& actor : config.actor_templates) {
        if (actor.name == name) return actor;
    }
    require(false);
    return config.actor_templates.front();
}

const KernelProjectileMechanicsDefinition& mechanics_of(
    const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& projectile : config.projectile_templates) {
        if (projectile.name == name) return projectile.definition.mechanics;
    }
    require(false);
    return config.projectile_templates.front().definition.mechanics;
}

struct Arena {
    KernelHandle* kernel = nullptr;
    std::uint32_t player = 0;
    std::uint32_t next_seq = 1;
    std::uint32_t next_action = 7000;
    // Counts what the king takes, when set.
    gs::BossDamageLog* log = nullptr;

    ~Arena() {
        if (kernel != nullptr) Kernel_Destroy(kernel);
    }

    void send(std::uint8_t weapon, const KernelVec3& aim, std::uint32_t action, bool start, bool held) {
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.aim_dir = aim;
        input.selected_weapon = weapon;
        if (start) {
            input.action_intent =
                KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
        }
        if (action != 0u) {
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        }
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
        Kernel_Update(kernel, kTickSeconds);
        if (log == nullptr) return;
        std::vector<KernelDamageRecord> records(Kernel_ServerQueryDamageRecords(kernel, nullptr, 0u));
        for (KernelDamageRecord& record : records) record.struct_size = sizeof(record);
        (void)Kernel_ServerQueryDamageRecords(
            kernel, records.data(), static_cast<std::uint32_t>(records.size()));
        for (const KernelDamageRecord& record : records) log->note(record);
    }

    KernelServerEntityState state(std::uint32_t net_id) const {
        KernelServerEntityState found{};
        found.struct_size = sizeof(found);
        require(Kernel_ServerGetEntityState(kernel, net_id, &found));
        return found;
    }

    std::uint32_t spawn(const gs::ActorTemplateConfig& actor, std::uint16_t type, const KernelVec3& at) {
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = gs::kEntityTypeActor;
        create.actor_type = type;
        create.entity_template_id = actor.actor_template_id;
        create.actor_template_id = actor.actor_template_id;
        create.owner_peer = type == gs::kActorTypePlayer ? 1u : 0u;
        create.position = at;
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
        require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, actor.actor_template_id));
        return net_id;
    }
};

void open_arena(const gs::GameServerGameplayConfig& config, std::uint16_t port, Arena* arena) {
    const std::vector<std::uint8_t> scene = [] {
        std::ifstream file(
            runfiles_catalog() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh", std::ios::binary);
        require(file.good());
        return std::vector<std::uint8_t>(
            std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 4096;
    kernel_config.max_render_states = 64;
    arena->kernel = Kernel_Create(&kernel_config);
    require(arena->kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(arena->kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(arena->kernel, &scene_config));
    require(Kernel_StartDedicatedServer(arena->kernel, port));
    arena->player = arena->spawn(
        actor_named(config, "player"), gs::kActorTypePlayer, KernelVec3{0.0f, 1.0f, 0.0f});
}

void arm(const gs::GameServerGameplayConfig& config, Arena* arena, std::uint8_t weapon) {
    KernelWeaponMechanicsDefinition mechanics = config.weapons.definitions[weapon];
    require(config.weapons.configured[weapon]);
    require(Kernel_ServerSetEntityWeaponMechanics(arena->kernel, arena->player, &mechanics));
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    combat.weapon_slot_count = 1;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = weapon;
    combat.ammo[0] = mechanics.magazine_size;
    combat.reserve_magazines[0] = mechanics.reserve_magazines;
    require(Kernel_ServerSetEntityCombatState(arena->kernel, arena->player, &combat));
}

// One cast at the ground `aim_x` metres ahead; returns the strikes counted, by
// the falling bodies.
std::size_t cast(const gs::GameServerGameplayConfig& config, Arena* arena, std::uint8_t weapon,
                 float aim_x) {
    arm(config, arena, weapon);
    const KernelVec3 at = arena->state(arena->player).position;
    const KernelVec3 aim{aim_x - at.x, -(at.y + 1.0f), -at.z};
    for (int index = 0; index < 5; ++index) arena->send(weapon, aim, 0u, false, false);
    const std::uint32_t action = arena->next_action++;
    for (int index = 0; index < 80; ++index) {
        arena->send(weapon, aim, action, index == 0, true);
    }
    std::set<std::uint32_t> falling;
    // Mark 30, fuse 10 + 90, fall 15-18, blast 2.
    for (int tick = 0; tick < 165; ++tick) {
        arena->send(weapon, aim, action, false, false);
        std::vector<KernelServerEntityState> found(256);
        for (auto& state : found) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            arena->kernel, KernelEntityType_Projectile, found.data(),
            static_cast<std::uint32_t>(found.size()));
        require(count <= found.size());
        for (std::uint32_t index = 0; index < count; ++index) {
            if (found[index].velocity.y < -1.0f) falling.insert(found[index].net_id);
        }
    }
    require(arena->state(arena->player).ammo[0] == 0u);
    return falling.size();
}

struct Staff {
    const char* label;
    std::uint8_t weapon;
    std::size_t fewest;
    std::size_t most;
};

// The mean damage of one cast to a king standing on the aimed point.
double on_the_king(const gs::GameServerGameplayConfig& config, const Staff& staff, std::uint16_t port) {
    Arena arena;
    open_arena(config, port, &arena);
    const std::uint32_t king = arena.spawn(
        actor_named(config, "gingerbread_king"), gs::kActorTypeAgent, KernelVec3{25.0f, 0.5f, 0.0f});
    for (int index = 0; index < 30; ++index) {
        arena.send(staff.weapon, KernelVec3{1.0f, 0.0f, 0.0f}, 0u, false, false);
    }
    gs::BossDamageLog log;
    log.begin(king);
    arena.log = &log;
    std::vector<int> damage;
    for (int index = 0; index < kCasts; ++index) {
        require(Kernel_ServerSetEntityHealth(arena.kernel, king, kKingHp));
        const std::size_t strikes =
            cast(config, &arena, staff.weapon, arena.state(king).position.x);
        require(strikes >= staff.fewest && strikes <= staff.most);
        damage.push_back(kKingHp - arena.state(king).hp);
    }
    std::sort(damage.begin(), damage.end());
    double total = 0.0;
    for (const int one : damage) total += one;
    const double mean = total / kCasts;
    // The boss damage log names this staff alone, for all of it.
    const gs::BossDamageLog::ByWeapon& dealt = log.fights().at(king);
    require(dealt.size() == 1u && dealt.begin()->first == staff.weapon);
    require(static_cast<double>(dealt.begin()->second.damage) == total);
    std::printf("  %s\n", gs::BossDamageLog::summary(dealt, config.weapons).c_str());
    const int shots = 1 + config.weapons.definitions[staff.weapon].reserve_magazines;
    std::printf(
        "%-22s king: mean %.0f a cast (10%% %d, median %d, 90%% %d; %d of %d casts nothing), "
        "%d casts = %.0f\n",
        staff.label, mean, damage[kCasts / 10], damage[kCasts / 2], damage[kCasts * 9 / 10],
        static_cast<int>(std::count(damage.begin(), damage.end(), 0)), kCasts, shots, mean * shots);
    return mean;
}

// Cast at its own feet, over and over: the caster is not spared.
void hurts_its_caster(const gs::GameServerGameplayConfig& config, const Staff& staff, std::uint16_t port) {
    Arena arena;
    open_arena(config, port, &arena);
    const std::uint16_t full = gs::make_player_combat_state(config).hp;
    bool hurt = false;
    for (int index = 0; index < 12 && !hurt; ++index) {
        const KernelVec3 start{0.0f, 0.5f, 0.0f};
        const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(arena.kernel, arena.player, &start, &facing));
        cast(config, &arena, staff.weapon, 0.5f);
        hurt = arena.state(arena.player).hp < full;
    }
    require(hurt);
}

// A fight's log line, and who is counted in it.
void boss_damage_log(const gs::GameServerGameplayConfig& config) {
    gs::BossDamageLog log;
    log.begin(7u);
    const auto hit = [&](std::uint32_t victim, std::uint16_t weapon, std::uint16_t damage) {
        KernelDamageRecord record{};
        record.victim_net_id = victim;
        record.weapon_id = weapon;
        record.damage = damage;
        log.note(record);
    };
    hit(7u, 25u, 100u);
    hit(7u, 32u, 200u);
    hit(7u, 32u, 100u);
    hit(8u, 32u, 900u);  // not the boss
    require(gs::BossDamageLog::summary(log.fights().at(7u), config.weapons) ==
        "total=400; Lesser Meteor Storm (32) 300 75% hits=2; Fire Ball (25) 100 25% hits=1");
    require(gs::BossDamageLog::summary({}, config.weapons) == "total=0");
    // Over: logged once and forgotten.
    gs::GameRuleDirector::BossFight fight;
    fight.net_id = 7u;
    fight.state = gs::GameRuleDirector::BossState::kDefeated;
    KernelConfig kernel_config{};
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    log.tick(kernel, {fight}, config.weapons);
    require(log.fights().empty());
    log.tick(kernel, {fight}, config.weapons);
    require(log.fights().empty());
    Kernel_Destroy(kernel);
}

// `share` percent of the full blast's damage, reaching `radius` metres.
void weaker_by(
    const gs::GameServerGameplayConfig& config, const std::string& staff, std::uint32_t share,
    float radius) {
    const auto& full = mechanics_of(config, staff + "_strike_blast");
    const auto& lesser = mechanics_of(config, "lesser_" + staff + "_strike_blast");
    require(lesser.damage * 100u == full.damage * share);
    require(lesser.area_effect.damage_per_interval == lesser.damage);
    require(lesser.damage_falloff == full.damage_falloff);
    require(lesser.collision_mask == full.collision_mask);
    const auto sphere = std::find_if(
        config.colliders.templates.begin(), config.colliders.templates.end(),
        [&](const auto& collider) { return collider.definition.template_id == lesser.collider_template_id; });
    require(sphere != config.colliders.templates.end());
    require(sphere->definition.shape_params.x == radius);
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    boss_damage_log(config);
    weaker_by(config, "meteor_storm", 75u, 7.0f);
    weaker_by(config, "call_lightning", 50u, 2.0f);
    // Its one meteor goes round the trunks (issue 5, 2026-12-27); no other
    // descent does.
    for (const auto& projectile : config.projectile_templates) {
        require((projectile.definition.mechanics.launch.clear_path != 0u) ==
            (projectile.name == "lesser_meteor_storm_strike_body"));
    }

    const Staff meteor{"Meteor Storm", 14, 16, 20};
    const Staff lesser_meteor{"Lesser Meteor Storm", 32, 1, 1};
    const Staff lightning{"Call Lightning", 26, 24, 32};
    const Staff lesser_lightning{"Lesser Call Lightning", 33, 8, 8};
    const double full_meteor = on_the_king(config, meteor, 8151);
    const double half_meteor = on_the_king(config, lesser_meteor, 8152);
    const double full_lightning = on_the_king(config, lightning, 8153);
    const double half_lightning = on_the_king(config, lesser_lightning, 8154);
    // One meteor of 750 on the aimed point, and eight bolts of 150 that all reach him.
    require(half_meteor > 0.15 * full_meteor && half_meteor < 0.25 * full_meteor);
    require(half_lightning > 0.30 * full_lightning && half_lightning < 0.45 * full_lightning);

    hurts_its_caster(config, lesser_meteor, 8155);
    hurts_its_caster(config, lesser_lightning, 8156);
    std::puts("lesser_staffs_test passed");
    return 0;
}
