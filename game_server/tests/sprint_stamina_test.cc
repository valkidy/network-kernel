// Run and sprint on the shipped player (docs/SLIP_SPRINT_STAMINA_PLAN.md P1):
//
//   - without the sprint button it runs at 4 m/s (move_speed_meters_per_second);
//   - holding sprint it moves at 6 m/s and carries KERNEL_VISUAL_FLAG_SPRINTING;
//   - from full stamina the sprint lasts exactly 240 ticks, then it runs;
//   - run dry, held sprint stays a run for 72 ticks (a fifth of the stamina
//     back), then it sprints again;
//   - the sprint button with no move neither sprints nor sets the flag.
//
// Speeds are measured per tick as the distance the player covers, on the
// 200 m plane, walking +x from the origin.
//
// Every check uses require(), never assert(): -c opt compiles assert out along
// with the call inside it.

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
constexpr float kRunStep = 4.0f * kTickSeconds;
constexpr float kSprintStep = 6.0f * kTickSeconds;
constexpr float kStepTolerance = 0.01f;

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

struct Runner {
    KernelHandle* kernel = nullptr;
    std::uint32_t net_id = 0;
    std::uint32_t next_seq = 1;

    ~Runner() {
        if (kernel != nullptr) Kernel_Destroy(kernel);
    }

    // One tick of input; the distance covered and whether it was flagged
    // sprinting.
    float tick(bool move, bool sprint, bool* flagged) {
        const KernelVec3 from = state_of(kernel, net_id).position;
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
        if (move) input.move = KernelVec2{0.0f, -1.0f};
        if (sprint) input.buttons = InputButton_Sprint;
        require(Kernel_ServerSubmitEntityInput(kernel, net_id, &input));
        Kernel_Update(kernel, kTickSeconds);
        const KernelServerEntityState after = state_of(kernel, net_id);
        if (flagged != nullptr) {
            *flagged = (after.visual_flags & KERNEL_VISUAL_FLAG_SPRINTING) != 0u;
        }
        return std::hypot(after.position.x - from.x, after.position.z - from.z);
    }
};

bool near(float value, float expected) {
    return std::fabs(value - expected) < kStepTolerance;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_catalog_file(
        (runfiles_catalog() / "gameplay_catalog.yaml").string());
    const gs::ActorTemplateConfig* player =
        gs::find_actor_template(config, config.player.actor_template_id);
    require(player != nullptr);
    require(player->move_speed_meters_per_second == 4.0f);
    require(player->movement_sprint_speed_meters_per_second == 6.0f);
    require(player->movement_sprint_ticks == 240u);
    require(player->movement_sprint_recover_ticks == 360u);

    const std::vector<std::uint8_t> scene =
        read_bytes(runfiles_catalog() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh");
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 2048;
    kernel_config.max_render_states = 64;
    Runner runner;
    runner.kernel = Kernel_Create(&kernel_config);
    require(runner.kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(runner.kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(runner.kernel, &scene_config));
    require(Kernel_StartDedicatedServer(runner.kernel, 8095));

    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.owner_peer = 1;
    create.position = KernelVec3{-60.0f, 1.0f, 0.0f};
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerCreateEntity(runner.kernel, &create, &runner.net_id));
    require(Kernel_ServerSetEntityActorTemplate(
        runner.kernel, runner.net_id, config.player.actor_template_id));
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    require(combat.sprint_speed_meters_per_second == 6.0f);
    require(Kernel_ServerSetEntityCombatState(runner.kernel, runner.net_id, &combat));
    for (int index = 0; index < 30; ++index) runner.tick(false, false, nullptr);

    // Run: 4 m/s, no flag.
    bool flagged = true;
    for (int index = 0; index < 5; ++index) runner.tick(true, false, nullptr);
    const float run = runner.tick(true, false, &flagged);
    std::fprintf(stderr, "run step %.4f m (expect %.4f)\n", run, kRunStep);
    require(near(run, kRunStep));
    require(!flagged);

    // Sprint button, no move: nothing.
    require(runner.tick(false, true, &flagged) < 0.01f);
    require(!flagged);

    // Hold sprint from full: 240 sprinting ticks at 6 m/s, flagged, then run.
    // (The run and the idle tick above left the stamina full.)
    int sprinted = 0;
    for (int index = 0; index < 300; ++index) {
        const float step = runner.tick(true, true, &flagged);
        if (!flagged) {
            require(near(step, kRunStep));
            break;
        }
        // The tick the sprint starts may still carry the run's velocity
        // through the character solver; every one after is the sprint's.
        if (sprinted > 0) require(near(step, kSprintStep));
        ++sprinted;
    }
    std::fprintf(stderr, "sprinted %d ticks from full\n", sprinted);
    require(sprinted == 240);

    // Run dry, still holding: a run until a fifth is back, then a sprint. The
    // tick that ended the sprint above already regained once.
    int ran = 1;
    for (int index = 0; index < 200; ++index) {
        runner.tick(true, true, &flagged);
        if (flagged) break;
        ++ran;
    }
    std::fprintf(stderr, "ran %d ticks before sprinting again\n", ran);
    require(flagged);
    require(ran == 72);

    std::puts("sprint_stamina_test passed");
    return 0;
}
