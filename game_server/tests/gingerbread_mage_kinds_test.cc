// The four gingerbread mages (BOSS_DEMO_PLAYTEST_20261218 issues 22, 23):
// fire (31), ice (45), lightning (46), and arcane (47).
//   - each casts on the magic-attack clip: the spell leaves 44 ticks into the
//     action and the action lasts the clip's 81; the lightning mage's three
//     bolts leave at 44, 53 and 62;
//   - their spells hurt the player and never a gingerbread standing beside
//     them, nor the mage, and hit for the mage numbers (fire <= 80, ice 100,
//     lightning <= 60);
//   - the arcane mage's (47) volley leaves at 75 (2.5 s of charge) and every
//     missile of it that lands does so 30 a hit;
//   - the ice mage leaves no ice pillar (king_ice_cone);
//   - formations: no patrol card, patrol tier or altar wave of scenes 14 and
//     16 brings more than one mage of a kind, a card or a wave never more than
//     one mage at all, and every kind turns up somewhere.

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
#include <set>
#include <string>
#include <vector>

#include <yaml-cpp/yaml.h>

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
const std::array<const char*, 4> kMages{
    "gingerbread_mage", "gingerbread_mage_ice", "gingerbread_mage_lightning",
    "gingerbread_mage_arcane"};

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

bool is_mage(const std::string& name) {
    return std::find(kMages.begin(), kMages.end(), name) != kMages.end();
}

// Mages in one composition list (entity_template + min/max or count): the
// most of each kind it can bring.
std::map<std::string, int> mage_ceilings(const YAML::Node& list) {
    std::map<std::string, int> found;
    for (const YAML::Node& entry : list) {
        const std::string name = entry["entity_template"].as<std::string>();
        if (!is_mage(name)) continue;
        found[name] += entry["count"] ? entry["count"].as<int>() : entry["max"].as<int>();
    }
    return found;
}

int total(const std::map<std::string, int>& ceilings) {
    int sum = 0;
    for (const auto& [name, count] : ceilings) sum += count;
    return sum;
}

void check_formations(std::set<std::string>* kinds_seen) {
    const fs::path root = catalog_root();
    // Patrol 8 (the boss maps): one mage a card at most.
    {
        const YAML::Node patrol =
            YAML::LoadFile((root / "patrol_templates" / "8_patrol_gingerbread_demo_squad.yaml").string());
        int mage_weight = 0, weight = 0;
        for (const YAML::Node& card : patrol["squad_cards"]) {
            std::map<std::string, int> mages;
            if (card["core"]) mages = mage_ceilings(card["core"]);
            require(!is_mage(card["fill"]["entity_template"].as<std::string>()));
            require(total(mages) <= 1);
            for (const auto& [name, count] : mages) kinds_seen->insert(name);
            // Added after the splits: one thins the warriors and mages out, the
            // other is the horsemen's own.
            const std::string named = card["name"].as<std::string>();
            if (named == "horde" || named == "cavalry") {
                require(mages.empty());
                continue;
            }
            weight += card["weight"].as<int>();
            if (total(mages) > 0) mage_weight += card["weight"].as<int>();
        }
        // The splits kept the mage cards' share: 3 of 10, as before, the
        // two aside.
        std::printf("[mage] patrol 8: mage cards weigh %d of %d\n", mage_weight, weight);
        require(mage_weight * 10 == weight * 3);
    }
    // Patrols 1 and 6 (the other levels): one of each kind a tier at most.
    for (const char* file : {"1_patrol_gingerbread_warband.yaml", "6_patrol_gingerbread_warband_dense.yaml"}) {
        const YAML::Node patrol = YAML::LoadFile((root / "patrol_templates" / file).string());
        for (const YAML::Node& tier : patrol["squad_by_group_size"]) {
            const auto mages = mage_ceilings(tier["composition"]);
            require(mages.size() == kMages.size());
            for (const auto& [name, count] : mages) require(count == 1);
        }
    }
    // Scenes 14 and 16: every altar wave brings one mage at most, the mages
    // that guard an altar are one of each kind, and the two scenes' are the same.
    std::string rules_14;
    for (const char* file : {"14_scene_level_forest_boss.yaml", "16_scene_level_forest_boss_random.yaml"}) {
        const YAML::Node scene = YAML::LoadFile((root / "scene_templates" / file).string());
        const YAML::Node rule = scene["game_rule"];
        std::map<std::string, std::map<std::string, int>> named;
        for (const auto& entry : rule["assaults"]) {
            named[entry.first.as<std::string>()] = mage_ceilings(entry.second["composition"]);
        }
        std::vector<YAML::Node> waves;
        for (const auto& holder : {rule["nodes"], rule["altars"]["unlocks"]}) {
            for (const YAML::Node& node : holder) {
                if (node["assault"]) waves.push_back(node["assault"]);
                if (node["boss"] && node["boss"]["after_charge"] && node["boss"]["after_charge"]["assault"]) {
                    waves.push_back(node["boss"]["after_charge"]["assault"]);
                }
            }
        }
        // An altar's hold and what comes after the king's charge.
        require(waves.size() == 2u);
        for (const YAML::Node& wave : waves) {
            std::map<std::string, int> mages;
            if (wave.IsScalar()) {
                require(named.count(wave.as<std::string>()) == 1u);
                mages = named[wave.as<std::string>()];
            } else if (wave["use"]) {
                require(named.count(wave["use"].as<std::string>()) == 1u);
                mages = named[wave["use"].as<std::string>()];
            } else {
                mages = mage_ceilings(wave["composition"]);
            }
            require(total(mages) <= 1);
            for (const auto& [name, count] : mages) kinds_seen->insert(name);
        }
        const auto guards = mage_ceilings(rule["guard_squads"]["altar_mages"]["members"]);
        require(guards.size() == kMages.size());
        for (const auto& [name, count] : guards) require(count == 1);
        const std::string rules = YAML::Dump(rule["assaults"]) + YAML::Dump(rule["guard_squads"]);
        if (rules_14.empty()) rules_14 = rules;
        require(rules == rules_14);
    }
}

struct Outcome {
    int casts = 0;
    std::vector<int> commit_ticks;  // into the action, the first cast's
    int action_ticks = 0;           // the first cast's length
    int player_hits = 0;
    int bystander_hits = 0;
    int self_hits = 0;
    int pillars = 0;
    int most_damage = 0;
    int least_damage = 1 << 30;
};

}  // namespace

int main() {
    std::set<std::string> kinds_seen;
    check_formations(&kinds_seen);
    require(kinds_seen.size() == kMages.size());

    gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file((catalog_root() / "gameplay_catalog.yaml").string());
    config.game_rules.clear();
    config.world_rule_spawns.clear();
    config.patrols.clear();
    config.preload_director_template_ids.clear();
    const std::vector<std::uint8_t> scene = read_ground_scene();

    const auto fight = [&](const char* mage_name, std::uint32_t cast_action_id,
                           std::uint16_t port) {
        KernelConfig kernel_config{};
        kernel_config.mode = KernelMode_DedicatedServer;
        kernel_config.tick.server_tick_rate = 30;
        kernel_config.tick.snapshot_rate = 30;
        kernel_config.max_events = 256;
        kernel_config.max_render_states = 128;
        KernelHandle* kernel = Kernel_Create(&kernel_config);
        require(kernel != nullptr);
        require(gs::load_kernel_gameplay_catalog(kernel, config));
        KernelStaticCollisionSceneConfig scene_config{};
        scene_config.struct_size = sizeof(scene_config);
        scene_config.artifact_bytes = scene.data();
        scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
        scene_config.scene_id = config.static_collision_scene.scene_id;
        scene_config.collider_id = config.static_collision_scene.collider_id;
        scene_config.collision_layer = config.static_collision_scene.collision_layer;
        require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
        require(Kernel_StartDedicatedServer(kernel, port));
        Outcome outcome;
        {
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
            const auto create = [&](std::uint32_t template_id, const KernelVec3& at,
                                    std::uint32_t owner_peer) {
                require(template_id != 0u);
                KernelServerEntityCreateInfo info{};
                info.struct_size = sizeof(info);
                info.entity_template_id = template_id;
                info.position = at;
                info.owner_peer = owner_peer;
                info.rotation = kIdentityRotation;
                std::uint32_t net_id = 0;
                require(Kernel_ServerCreateEntity(kernel, &info, &net_id));
                return net_id;
            };
            const auto state_of = [&](std::uint32_t net_id) {
                KernelServerEntityState state{};
                state.struct_size = sizeof(state);
                require(Kernel_ServerGetEntityState(kernel, net_id, &state));
                return state;
            };
            const auto place = [&](std::uint32_t net_id, const KernelVec3& at) {
                require(Kernel_ServerSetEntityTransform(kernel, net_id, &at, &kIdentityRotation));
            };
            const KernelVec3 mage_at{40.0f, 0.0f, 0.0f};
            const KernelVec3 player_at{25.0f, 0.0f, 0.0f};
            // Half a metre off the player: inside every blast that reaches them.
            const KernelVec3 bystander_at{25.5f, 0.0f, 0.0f};
            const std::uint32_t mage = create(template_id_of(config, mage_name), mage_at, 0u);
            const std::uint32_t player = create(template_id_of(config, "player"), player_at, 7u);
            KernelAgentVisionConfig vision{};
            vision.struct_size = sizeof(vision);
            vision.camp = KernelAgentCamp_PlayerSide;
            require(Kernel_ServerSetEntityVisionConfig(kernel, player, &vision));
            const std::uint32_t bystander =
                create(template_id_of(config, "gingerbread"), bystander_at, 0u);
            const std::uint16_t player_hp = state_of(player).max_hp;
            const std::uint16_t bystander_hp = state_of(bystander).max_hp;
            const std::uint16_t mage_hp = state_of(mage).max_hp;
            const std::uint32_t pillar_id = template_id_of(config, "king_ice_cone");

            KernelServerEntityState before = state_of(mage);
            int cast_tick = -1;
            for (int tick = 0; tick < 1800; ++tick) {
                // Everyone on their marks and whole: only the spells move anything.
                require(Kernel_ServerSetEntityHealth(kernel, player, player_hp));
                require(Kernel_ServerSetEntityHealth(kernel, bystander, bystander_hp));
                require(Kernel_ServerSetEntityHealth(kernel, mage, mage_hp));
                place(player, player_at);
                place(bystander, bystander_at);
                if (tick % 300 == 0) place(mage, mage_at);
                step();
                const KernelServerEntityState after = state_of(mage);
                const bool casting = after.action.action_template_id == cast_action_id;
                const bool was_casting = before.action.action_template_id == cast_action_id;
                if (casting && !was_casting) {
                    ++outcome.casts;
                    if (cast_tick < 0) cast_tick = tick;
                }
                if (after.ammo[0] < before.ammo[0] && cast_tick >= 0 && outcome.action_ticks == 0) {
                    outcome.commit_ticks.push_back(tick - cast_tick);
                }
                if (!casting && was_casting && cast_tick >= 0 && outcome.action_ticks == 0) {
                    outcome.action_ticks = tick - cast_tick;
                }
                before = after;

                const std::uint32_t record_count = Kernel_ServerQueryDamageRecords(kernel, nullptr, 0u);
                std::vector<KernelDamageRecord> records(record_count);
                for (KernelDamageRecord& record : records) record.struct_size = sizeof(record);
                require(Kernel_ServerQueryDamageRecords(kernel, records.data(), record_count) ==
                        record_count);
                for (const KernelDamageRecord& record : records) {
                    // The gingerbread's own claw is not a spell.
                    if (record.attacker_net_id == bystander) continue;
                    if (record.victim_net_id == player) {
                        ++outcome.player_hits;
                        outcome.most_damage = std::max<int>(outcome.most_damage, record.damage);
                        outcome.least_damage = std::min<int>(outcome.least_damage, record.damage);
                    } else if (record.victim_net_id == bystander) {
                        ++outcome.bystander_hits;
                    } else if (record.victim_net_id == mage) {
                        ++outcome.self_hits;
                    }
                }
                std::array<KernelServerEntityState, 64> states{};
                for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
                const std::uint32_t count = Kernel_ServerQueryEntities(
                    kernel, 0u, states.data(), static_cast<std::uint32_t>(states.size()));
                for (std::uint32_t i = 0; i < std::min<std::uint32_t>(count, 64u); ++i) {
                    if (states[i].entity_template_id == pillar_id) ++outcome.pillars;
                }
            }
        }
        Kernel_Destroy(kernel);
        std::printf("[mage] %s: %d casts; first cast commits at", mage_name, outcome.casts);
        for (const int t : outcome.commit_ticks) std::printf(" %d", t);
        std::printf(", lasts %d; hits player %d (%d-%d), gingerbread %d, itself %d; pillars %d\n",
                    outcome.action_ticks, outcome.player_hits, outcome.least_damage,
                    outcome.most_damage, outcome.bystander_hits, outcome.self_hits,
                    outcome.pillars);
        return outcome;
    };

    const Outcome fire = fight("gingerbread_mage", 4158u, 8161);
    const Outcome ice = fight("gingerbread_mage_ice", 4158u, 8162);
    const Outcome lightning = fight("gingerbread_mage_lightning", 4159u, 8163);
    const Outcome arcane = fight("gingerbread_mage_arcane", 4175u, 8164);
    for (const Outcome* outcome : {&fire, &ice, &lightning, &arcane}) {
        require(outcome->casts >= 3);
        require(outcome->player_hits > 0);
        require(outcome->bystander_hits == 0);
        require(outcome->self_hits == 0);
        require(outcome->pillars == 0);
    }
    for (const Outcome* outcome : {&fire, &ice, &lightning}) require(outcome->action_ticks == 81);
    // 2.5 s of charge, then what is left of the clip.
    require(arcane.action_ticks == 75 + 37);
    require(fire.commit_ticks == std::vector<int>({44}));
    require(ice.commit_ticks == std::vector<int>({44}));
    require(lightning.commit_ticks == std::vector<int>({44, 53, 62}));
    require(fire.most_damage <= 80);
    require(ice.least_damage == 100 && ice.most_damage == 100);
    require(lightning.most_damage <= 60);
    require(arcane.commit_ticks == std::vector<int>({75}));
    require(arcane.least_damage == 30 && arcane.most_damage == 30);
    // Six to eight missiles round the player, who stands still here: more than
    // one of a volley reaches them, never all of it every time.
    require(arcane.player_hits > arcane.casts && arcane.player_hits < arcane.casts * 8);

    std::printf("gingerbread_mage_kinds_test passed\n");
    return 0;
}
