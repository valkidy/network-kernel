// How the gingerbread king fights a player who will not leave his side
// (2026-12-28): he is a caster, so his staff slam is the rare answer, not the
// only one -- and when it comes it is told three seconds ahead, he stands for
// all of it, and a step aside as it falls is a miss.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace fs = std::filesystem;
namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};

fs::path catalog_root() {
    return fs::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") / "game_server" /
        "gameplay_catalog";
}

std::vector<std::uint8_t> read_ground_scene() {
    const fs::path path = catalog_root() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::uint32_t template_id_of(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& candidate : config.entity_templates) {
        if (candidate.name == name) return candidate.actor_template_id;
    }
    return 0;
}

std::uint32_t create(KernelHandle* kernel, std::uint32_t template_id, const KernelVec3& position,
                     std::uint32_t owner_peer = 0u) {
    require(template_id != 0u);
    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_template_id = template_id;
    create_info.position = position;
    create_info.owner_peer = owner_peer;
    create_info.rotation = kIdentityRotation;
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create_info, &net_id));
    require(net_id != 0u);
    return net_id;
}

std::vector<KernelDamageRecord> query(KernelHandle* kernel) {
    const std::uint32_t count = Kernel_ServerQueryDamageRecords(kernel, nullptr, 0u);
    std::vector<KernelDamageRecord> records(count);
    for (KernelDamageRecord& record : records) record.struct_size = sizeof(record);
    require(Kernel_ServerQueryDamageRecords(kernel, records.data(), count) == count);
    return records;
}

float flat_distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

}  // namespace

int main() {
    gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file((catalog_root() / "gameplay_catalog.yaml").string());
    config.game_rules.clear();
    config.world_rule_spawns.clear();
    config.patrols.clear();
    config.preload_director_template_ids.clear();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 128;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartDedicatedServer(kernel, 8236));
    gs::GameServer game_server(kernel, config);
    std::array<KernelEvent, 256> events{};
    const auto step = [&]() {
        game_server.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        const std::uint32_t count = Kernel_PollEvents(
            kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            game_server.handle_event(events[index]);
        }
    };
    const auto state_of = [&](std::uint32_t net_id) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(kernel, net_id, &state));
        return state;
    };

    const auto all_of = [&](std::uint32_t template_id) {
        std::array<KernelServerEntityState, 128> states{};
        for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, 0u, states.data(), static_cast<std::uint32_t>(states.size()));
        std::vector<KernelServerEntityState> found;
        for (std::uint32_t i = 0; i < std::min<std::uint32_t>(count, 128u); ++i) {
            if (states[i].entity_template_id == template_id) found.push_back(states[i]);
        }
        return found;
    };
    const auto place = [&](std::uint32_t net_id, const KernelVec3& at) {
        require(Kernel_ServerSetEntityTransform(kernel, net_id, &at, &kIdentityRotation));
    };
    std::uint32_t seq = 1;
    const auto drive = [&](std::uint32_t net_id, KernelVec2 move) {
        KernelPlayerInput input{};
        input.input_seq = seq++;
        input.move = move;
        input.aim_dir = {1.0f, 0.0f, 0.0f};
        require(Kernel_ServerSubmitEntityInput(kernel, net_id, &input));
    };
    const std::uint32_t king =
        create(kernel, template_id_of(config, "gingerbread_king"), {0.0f, 0.0f, 0.0f});
    const std::uint32_t player =
        create(kernel, template_id_of(config, "player"), {-6.0f, 0.0f, 0.0f}, 7u);
    KernelAgentVisionConfig vision{};
    vision.struct_size = sizeof(vision);
    vision.camp = KernelAgentCamp_PlayerSide;
    require(Kernel_ServerSetEntityVisionConfig(kernel, player, &vision));
    const std::uint16_t full_hp = state_of(player).max_hp;

    // Two minutes of a player at a run after him, single spells then advanced.
    for (int advanced = 0; advanced < 2; ++advanced) {
        std::array<int, 7> casts{};
        int near_ticks = 0, idle_near = 0, king_hurt = 0;
        std::uint32_t last = state_of(king).action.action_instance_id;
        for (int tick = 0; tick < 3600; ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
            if (advanced == 1 && tick == 0) {
                require(Kernel_ServerApplyStatusEffect(kernel, king, 1020u, 0u));
            }
            KernelServerEntityState self = state_of(king);
            KernelServerEntityState chaser = state_of(player);
            if (std::hypot(self.position.x, self.position.z) > 75.0f) {
                place(king, {0.0f, 0.0f, 0.0f});
                place(player, {-6.0f, 0.0f, 0.0f});
                self = state_of(king);
                chaser = state_of(player);
            }
            const float apart = flat_distance(self.position, chaser.position);
            drive(player, apart > 2.5f
                ? KernelVec2{(self.position.x - chaser.position.x) / apart,
                             (self.position.z - chaser.position.z) / apart}
                : KernelVec2{0.0f, 0.0f});
            step();
            self = state_of(king);
            if (self.action.phase != KernelActionPhase_None && self.is_reloading == 0u &&
                self.action.action_instance_id != last) {
                last = self.action.action_instance_id;
                ++casts[self.active_weapon_slot];
            }
            if (apart < 4.8f) {
                ++near_ticks;
                if (self.action.phase == KernelActionPhase_None) ++idle_near;
            }
            for (const KernelDamageRecord& record : query(kernel)) {
                if (record.victim_net_id == king) ++king_hurt;
            }
        }
        const int spells = casts[0] + casts[1] + casts[2] + casts[4] + casts[5] + casts[6];
        std::printf("[melee] %s: slam %d, spells %d (fire %d ice %d lightning %d); near %d ticks, "
                    "idle %d of them; hurt himself %d\n",
                    advanced != 0 ? "advanced" : "single", casts[3], spells, casts[0] + casts[4],
                    casts[1] + casts[5], casts[2] + casts[6], near_ticks, idle_near, king_hurt);
        // It was 25-30 of 35-40 while the staff was all he had inside 4.8 m.
        require(casts[3] > 0 && casts[3] * 3 <= casts[3] + spells);
        require(king_hurt == 0);
    }

    // One slam at a player who stays, one at a player who steps a quarter of
    // the way round him as the arm comes down.
    for (const bool steps : {false, true}) {
        const auto swinging = [&](const KernelServerEntityState& self) {
            return self.action.action_template_id == 4148u &&
                self.action.phase != KernelActionPhase_None;
        };
        float bearing = 3.14159265f;
        const auto stand = [&](float degrees) {
            const KernelVec3 centre = state_of(king).position;
            const float angle = bearing + degrees * 3.14159265f / 180.0f;
            place(player, {centre.x + 2.6f * std::cos(angle), centre.y,
                           centre.z + 2.6f * std::sin(angle)});
        };
        // Out of the swing before, if one is under way.
        for (int tick = 0; tick < 200 && swinging(state_of(king)); ++tick) step();
        place(king, {0.0f, 0.0f, 0.0f});
        KernelServerEntityState self = state_of(king);
        for (int tick = 0; tick < 3600 && !swinging(self); ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
            const KernelVec3 from = state_of(player).position;
            bearing = std::atan2(from.z - self.position.z, from.x - self.position.x);
            stand(0.0f);
            step();
            self = state_of(king);
        }
        require(swinging(self));
        (void)query(kernel);
        const KernelVec3 stood = self.position;
        int slam_hit = -1, ran = 0;
        float moved = 0.0f;
        for (int tick = 1; tick < 175; ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
            if (slam_hit < 0) stand(steps ? std::min(90.0f, 15.0f * std::max(0, tick - 83)) : 0.0f);
            step();
            self = state_of(king);
            if (swinging(self)) {
                ran = tick;
                moved = std::max(moved, flat_distance(self.position, stood));
            }
            for (const KernelDamageRecord& record : query(kernel)) {
                if (record.victim_net_id == player && record.weapon_id == 144u && slam_hit < 0) {
                    slam_hit = tick;
                }
            }
        }
        std::printf("[melee] slam, player %s: hit at %d, ran %d ticks, moved %.3f m\n",
                    steps ? "steps aside" : "stays", slam_hit, ran, moved);
        require(std::abs(ran - 165) <= 2 && moved < 0.05f);
        require(steps ? slam_hit < 0 : slam_hit >= 89 && slam_hit <= 94);
    }
    Kernel_Destroy(kernel);
    return 0;
}
