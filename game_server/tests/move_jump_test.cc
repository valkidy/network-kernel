// InputButton_MoveJump with the Jump staff (weapon 30), on the authority: what
// the button does, and what it leaves alone.
//
//   - it jumps with the staff carried, not in hand: one charge, 4.15 m up, and
//     no further along than 5 m/s carries however fast the run-up; the staff
//     refills by itself 3 s on, in hand or not;
//   - one press is one jump, and a press let go inside the same tick counts;
//   - input turns the player in the air; it may fire and charge there, and a
//     charge begun before the jump is kept; it lands without getting up;
//   - an ordinary throw is unchanged, and ends a jump it lands on;
//   - airborne on a jump it does not slip or spend stamina; hovering, bubbled
//     or paralysed it does not jump, and nothing is spent.
//
// Every check uses require(), never assert().

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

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
constexpr std::uint8_t kJump = 30;
constexpr std::uint8_t kFireBall = 25;
constexpr std::uint8_t kIceLance = 0;
constexpr std::uint32_t kSlipStatus = 1009;
constexpr std::uint32_t kHoverStatus = 1006;
constexpr std::uint32_t kBubbleStatus = 1005;
constexpr std::uint32_t kParalysisStatus = 1008;
constexpr std::uint32_t kPeer = 1;

fs::path runfiles_catalog() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
}

std::vector<std::uint8_t> read_bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

KernelServerEntityState state_of(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, net_id, &state));
    return state;
}

float horizontal_distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

struct Arena {
    KernelHandle* kernel = nullptr;
    const gs::GameServerGameplayConfig* config = nullptr;
    std::uint32_t player = 0;
    std::uint32_t next_seq = 1;
    std::uint32_t next_action = 5000;

    KernelServerEntityState me() const { return state_of(kernel, player); }

    KernelPlayerInput input(std::uint8_t weapon, KernelVec2 move, std::uint32_t buttons) {
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.aim_dir = {1.0f, 0.0f, 0.0f};
        input.move = move;
        input.buttons = buttons;
        input.selected_weapon = weapon;
        return input;
    }
    void send(const KernelPlayerInput& input) {
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
    }
    void update() { Kernel_Update(kernel, kTickSeconds); }
    void tick(std::uint8_t weapon, KernelVec2 move = {0.0f, 0.0f}, std::uint32_t buttons = 0u) {
        send(input(weapon, move, buttons));
        update();
    }
    void idle(std::uint8_t weapon, int ticks) {
        for (int index = 0; index < ticks; ++index) tick(weapon);
    }
    void hold(std::uint8_t weapon, std::uint32_t action, bool held, std::uint32_t buttons = 0u,
              KernelVec2 move = {0.0f, 0.0f}) {
        KernelPlayerInput fire = input(weapon, move, buttons);
        if (held) {
            fire.action_intent = KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
        }
        fire.action_input =
            KernelActionInput{action, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        send(fire);
        update();
    }
    std::size_t slot_of(std::uint8_t weapon) const {
        const KernelServerEntityState state = me();
        for (std::uint8_t slot = 0; slot < state.weapon_slot_count; ++slot) {
            if (state.weapon_ids[slot] == weapon) return slot;
        }
        require(false);
        return 0;
    }
    std::uint16_t ammo(std::uint8_t weapon) const { return me().ammo[slot_of(weapon)]; }
    bool has(std::uint32_t flag) const { return (me().visual_flags & flag) != 0u; }

    // Full magazines, standing on the ground at the start, nothing under way.
    void reset(bool with_staff = true) {
        KernelCombatStateDefinition combat = gs::make_player_combat_state(*config);
        combat.weapon_slot_count = 0;
        combat.active_weapon_slot = 0;
        for (const std::uint8_t id : {kIceLance, kFireBall, kJump}) {
            if (id == kJump && !with_staff) continue;
            const KernelWeaponMechanicsDefinition& weapon = config->weapons.definitions[id];
            const std::uint8_t slot = combat.weapon_slot_count++;
            combat.weapon_ids[slot] = id;
            combat.ammo[slot] = weapon.magazine_size;
            combat.reserve_magazines[slot] = weapon.reserve_magazines;
            KernelWeaponMechanicsDefinition mechanics = weapon;
            require(Kernel_ServerSetEntityWeaponMechanics(kernel, player, &mechanics));
        }
        require(Kernel_ServerSetEntityCombatState(kernel, player, &combat));
        // A flight under way is not ended by being moved: let it land first.
        for (int index = 0; index < 150 && (!has(KERNEL_VISUAL_FLAG_GROUNDED) ||
                                            has(KERNEL_VISUAL_FLAG_JUMPING)); ++index) {
            tick(kIceLance);
        }
        const KernelVec3 start{20.0f, 0.2f, 20.0f};
        const KernelQuat level{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &start, &level));
        idle(kIceLance, 30);
        require(has(KERNEL_VISUAL_FLAG_GROUNDED));
    }
};

struct Flight {
    float up = 0.0f;
    float along_x = 0.0f;
    float along_z = 0.0f;
    int airborne = 0;
};

// Presses the button for `held` ticks, moving by move_at(tick), until it lands.
template <typename Move>
Flight jump(Arena& arena, Move&& move_at, int held = 2, std::uint32_t buttons = 0u) {
    const KernelVec3 from = arena.me().position;
    Flight flight;
    for (int tick = 0; tick < 120; ++tick) {
        arena.tick(kIceLance, move_at(tick),
                   buttons | (tick < held ? static_cast<std::uint32_t>(InputButton_MoveJump) : 0u));
        const KernelServerEntityState me = arena.me();
        flight.up = std::max(flight.up, me.position.y - from.y);
        if ((me.visual_flags & KERNEL_VISUAL_FLAG_JUMPING) != 0u) {
            ++flight.airborne;
            require((me.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) == 0u);
        } else {
            flight.along_x = me.position.x - from.x;
            flight.along_z = me.position.z - from.z;
            break;
        }
    }
    return flight;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_catalog_file(
        (runfiles_catalog() / "gameplay_catalog.yaml").string());
    const std::vector<std::uint8_t> scene =
        read_bytes(runfiles_catalog() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh");
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 2048;
    kernel_config.max_render_states = 64;
    Arena arena;
    arena.config = &config;
    arena.kernel = Kernel_Create(&kernel_config);
    require(arena.kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(arena.kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(arena.kernel, &scene_config));
    require(Kernel_StartDedicatedServer(arena.kernel, 8139));
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.owner_peer = kPeer;
    create.position = {20.0f, 1.0f, 20.0f};
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerCreateEntity(arena.kernel, &create, &arena.player));
    require(Kernel_ServerSetEntityActorTemplate(
        arena.kernel, arena.player, config.player.actor_template_id));

    const auto still = [](int) { return KernelVec2{0.0f, 0.0f}; };
    const auto forward = [](int) { return KernelVec2{1.0f, 0.0f}; };
    const auto report = [](const char* what, const Flight& flight) {
        std::fprintf(stderr, "%-22s up %.2f m, %d ticks, %.2f m x, %.2f m z\n", what,
                     flight.up, flight.airborne, flight.along_x, flight.along_z);
    };

    // The cast, for comparison: from a stand, and from a sprint.
    const auto cast = [&](KernelVec2 move, std::uint32_t buttons) {
        arena.reset();
        for (int index = 0; index < 15; ++index) arena.tick(kIceLance, move, buttons);
        const std::uint32_t action = arena.next_action++;
        const KernelVec3 from = arena.me().position;
        arena.hold(kJump, action, true, buttons, move);
        Flight flight;
        bool thrown = false;
        for (int tick = 0; tick < 120; ++tick) {
            arena.tick(kJump, move, buttons);
            const KernelServerEntityState me = arena.me();
            flight.up = std::max(flight.up, me.position.y - from.y);
            const bool flying = (me.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) != 0u;
            thrown = thrown || flying;
            if (flying) ++flight.airborne;
            if (thrown && !flying) {
                flight.along_x = me.position.x - from.x;
                break;
            }
        }
        require(thrown);
        return flight;
    };
    const Flight cast_still = cast({0.0f, 0.0f}, 0u);
    const Flight cast_sprint = cast({1.0f, 0.0f}, InputButton_Sprint);
    report("cast, standing", cast_still);
    report("cast, sprinting", cast_sprint);

    // From a stand, along the aim: the cast's own flight. The staff stays away.
    arena.reset();
    const std::uint16_t charges = arena.ammo(kJump);
    const Flight stand = jump(arena, still);
    report("button, standing", stand);
    require(std::fabs(stand.up - cast_still.up) < 0.05f);
    require(std::fabs(stand.along_x - cast_still.along_x) < 0.35f);
    require(arena.ammo(kJump) + 1u == charges);
    require(arena.me().active_weapon_slot == arena.slot_of(kIceLance));
    // On its feet the tick after it is down.
    const float landed_x = arena.me().position.x;
    arena.tick(kIceLance, {1.0f, 0.0f});
    arena.tick(kIceLance, {1.0f, 0.0f});
    require(arena.me().position.x > landed_x + 0.15f);

    // Empty until 3 s after the press; then full, never having been held.
    const std::uint16_t reserve = arena.me().reserve_magazines[arena.slot_of(kJump)];
    require(jump(arena, still).airborne == 0);
    arena.idle(kIceLance, 15);
    require(arena.ammo(kJump) == 0u);
    arena.idle(kIceLance, 40);
    require(arena.ammo(kJump) == 1u);
    require(arena.me().reserve_magazines[arena.slot_of(kJump)] + 1u == reserve);

    // A sprint up to it carries no further.
    arena.reset();
    for (int index = 0; index < 15; ++index) arena.tick(kIceLance, {1.0f, 0.0f}, InputButton_Sprint);
    const Flight sprint = jump(arena, forward, 2, InputButton_Sprint);
    report("button, sprinting", sprint);
    require(std::fabs(sprint.along_x - stand.along_x) < 0.35f);

    // Turned in the air: out along +x, then back; and a quarter turn to +z.
    arena.reset();
    const Flight back = jump(arena, [](int tick) {
        return tick < 10 ? KernelVec2{1.0f, 0.0f} : KernelVec2{-1.0f, 0.0f};
    });
    report("turned back", back);
    require(back.along_x < 0.0f);
    require(std::fabs(back.up - stand.up) < 0.05f);
    arena.reset();
    const Flight aside = jump(arena, [](int tick) {
        return tick < 2 ? KernelVec2{1.0f, 0.0f} : KernelVec2{0.0f, 1.0f};
    });
    report("turned aside", aside);
    require(aside.along_z > 5.0f);
    require(std::hypot(aside.along_x, aside.along_z) < stand.along_x + 0.35f);

    // Held, one jump: the staff refills in the air of nothing else.
    arena.reset();
    int jumps = 0;
    bool was_jumping = false;
    for (int tick = 0; tick < 200; ++tick) {
        arena.tick(kIceLance, {0.0f, 0.0f}, InputButton_MoveJump);
        const bool jumping = arena.has(KERNEL_VISUAL_FLAG_JUMPING);
        if (jumping && !was_jumping) ++jumps;
        was_jumping = jumping;
    }
    require(jumps == 1);

    // Pressed and let go inside one tick.
    arena.reset();
    arena.send(arena.input(kIceLance, {0.0f, 0.0f}, InputButton_MoveJump));
    arena.send(arena.input(kIceLance, {0.0f, 0.0f}, 0u));
    arena.update();
    require(arena.has(KERNEL_VISUAL_FLAG_JUMPING));

    // Without the staff the button does nothing.
    arena.reset(false);
    require(jump(arena, still).airborne == 0);

    // Fires in the air.
    arena.reset();
    arena.tick(kIceLance, {0.0f, 0.0f}, InputButton_MoveJump);
    arena.idle(kIceLance, 5);
    std::uint16_t lances = arena.ammo(kIceLance);
    std::uint32_t action = arena.next_action++;
    for (int index = 0; index < 12; ++index) arena.hold(kIceLance, action, true);
    require(arena.has(KERNEL_VISUAL_FLAG_JUMPING));
    require(arena.ammo(kIceLance) < lances);

    // Charges in the air: begun there, and begun on the ground before it.
    for (const int lead : {-5, 10}) {
        arena.reset();
        arena.idle(kFireBall, 2);
        const std::uint16_t balls = arena.ammo(kFireBall);
        action = arena.next_action++;
        const int press = std::max(lead, 0);
        for (int tick = 0; tick < 40; ++tick) {
            const std::uint32_t button =
                tick == press ? static_cast<std::uint32_t>(InputButton_MoveJump) : 0u;
            if (tick >= -lead) {
                arena.hold(kFireBall, action, true, button);
            } else {
                arena.tick(kFireBall, {0.0f, 0.0f}, button);
            }
        }
        require(arena.has(KERNEL_VISUAL_FLAG_JUMPING));
        require(arena.ammo(kFireBall) == balls);
        arena.hold(kFireBall, action, false);
        arena.idle(kFireBall, 1);
        require(arena.has(KERNEL_VISUAL_FLAG_JUMPING));
        require(arena.ammo(kFireBall) + 1u == balls);
    }

    // Thrown in the middle of a jump (by the staff's own cast, an ordinary
    // impulse): a knockback from there on. It fires nothing, the button does
    // nothing, and it gets up after it lands.
    arena.reset();
    arena.tick(kIceLance, {0.0f, 0.0f}, InputButton_MoveJump);
    arena.idle(kIceLance, 50 - 1);
    require(arena.has(KERNEL_VISUAL_FLAG_JUMPING));
    {
        KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
        combat.weapon_slot_count = 2;
        combat.weapon_ids[0] = kJump;
        combat.weapon_ids[1] = kIceLance;
        combat.ammo[0] = 1;
        combat.ammo[1] = config.weapons.definitions[kIceLance].magazine_size;
        require(Kernel_ServerSetEntityCombatState(arena.kernel, arena.player, &combat));
    }
    arena.hold(kJump, arena.next_action++, true);
    arena.idle(kJump, 8);
    require(arena.has(KERNEL_VISUAL_FLAG_KNOCKED_BACK));
    require(!arena.has(KERNEL_VISUAL_FLAG_JUMPING));
    lances = arena.ammo(kIceLance);
    action = arena.next_action++;
    const float thrown_z = arena.me().position.z;
    for (int index = 0; index < 20; ++index) {
        arena.hold(kIceLance, action, true, index == 5 ? InputButton_MoveJump : 0u, {0.0f, 1.0f});
    }
    require(arena.has(KERNEL_VISUAL_FLAG_KNOCKED_BACK));
    require(arena.ammo(kIceLance) == lances);
    require(std::fabs(arena.me().position.z - thrown_z) < 0.01f);
    // Brought down while it still holds, as on a ledge: landing is what starts
    // the getting up, and this throw runs out in the air over flat ground.
    {
        const KernelServerEntityState me = arena.me();
        const KernelVec3 low{me.position.x, 0.5f, me.position.z};
        require(Kernel_ServerSetEntityTransform(arena.kernel, arena.player, &low, &me.rotation));
    }
    int rooted = 0;
    bool down = false;
    for (int tick = 0; tick < 120; ++tick) {
        const float before = arena.me().position.z;
        arena.tick(kIceLance, {0.0f, 1.0f});
        down = down || arena.has(KERNEL_VISUAL_FLAG_GROUNDED);
        if (!down) continue;
        if (arena.me().position.z > before + 0.05f) break;
        ++rooted;
    }
    std::fprintf(stderr, "thrown out of a jump: %d ticks getting up\n", rooted);
    require(rooted >= 12);

    // Off a height: one jump until it lands, still steered, still no sprint.
    arena.reset();
    {
        const KernelVec3 high{20.0f, 15.0f, 20.0f};
        const KernelQuat level{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(arena.kernel, arena.player, &high, &level));
    }
    const Flight drop = jump(arena, forward, 2, InputButton_Sprint);
    report("button, off a height", drop);
    require(drop.airborne > 70);
    require(drop.along_x < 5.0f * kTickSeconds * static_cast<float>(drop.airborne + 1));

    // Caught by a hover: the jump is over, and the hover walks as it always does.
    arena.reset();
    arena.tick(kIceLance, {0.0f, 0.0f}, InputButton_MoveJump);
    arena.idle(kIceLance, 10);
    require(Kernel_ServerApplyStatusEffect(arena.kernel, arena.player, kHoverStatus, 60u));
    arena.idle(kIceLance, 2);
    require(!arena.has(KERNEL_VISUAL_FLAG_JUMPING));
    require(arena.has(KERNEL_VISUAL_FLAG_HOVERING));
    require(Kernel_ServerRemoveStatusEffect(arena.kernel, arena.player, kHoverStatus));
    arena.idle(kIceLance, 90);

    // Over slippery ground, sprinting all the while: no slip, no stamina spent.
    arena.reset();
    arena.tick(kIceLance, {1.0f, 0.0f}, InputButton_MoveJump | InputButton_Sprint);
    require(Kernel_ServerApplyStatusEffect(arena.kernel, arena.player, kSlipStatus, 300u));
    for (int tick = 0; tick < 50; ++tick) {
        arena.tick(kIceLance, {1.0f, 0.0f}, InputButton_Sprint);
        require(arena.has(KERNEL_VISUAL_FLAG_JUMPING));
        require(!arena.has(KERNEL_VISUAL_FLAG_SLIPPING));
        require(!arena.has(KERNEL_VISUAL_FLAG_SPRINTING));
    }
    require(Kernel_ServerRemoveStatusEffect(arena.kernel, arena.player, kSlipStatus));
    arena.idle(kIceLance, 90);

    // Held by a status: no jump, and no charge spent on it.
    for (const std::uint32_t status : {kHoverStatus, kBubbleStatus, kParalysisStatus}) {
        arena.reset();
        require(Kernel_ServerApplyStatusEffect(arena.kernel, arena.player, status, 60u));
        arena.idle(kIceLance, 20);
        for (int tick = 0; tick < 10; ++tick) {
            arena.tick(kIceLance, {0.0f, 0.0f}, InputButton_MoveJump);
            require(!arena.has(KERNEL_VISUAL_FLAG_JUMPING));
        }
        require(arena.ammo(kJump) == 1u);
        require(Kernel_ServerRemoveStatusEffect(arena.kernel, arena.player, status));
        arena.idle(kIceLance, 120);
    }

    Kernel_Destroy(arena.kernel);
    std::puts("move_jump_test passed");
    return 0;
}
