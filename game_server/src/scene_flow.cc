// The party's way through levels (docs/SCENE_TABLE_PLAN.md S4.3-S4.6); see
// GameServer::request_level. Kept apart from game_server.cc, which it only
// extends.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <set>
#include <vector>

#include <spdlog/spdlog.h>

#include "game_server/src/game_server.h"
#include "game_server/src/level_arrival.h"
#include "game_server/src/spawner_director.h"

namespace network_example::game_server {
namespace {

// Players a level may wait for before its gate opens anyway (Q4). One who has
// not reported ready by then still cannot go through; nobody is kicked.
constexpr float kReadyTimeoutSeconds = 60.0f;
// Players sent home without a gate (abort, a lost level) are spread along z
// so a party does not land in one spot.
constexpr float kArrivalSpacing = 1.5f;
// The portal a level gate is (docs/PORTAL_PLAN.md 6.7).
constexpr const char* kLevelGateTemplate = kLevelGateEntranceTemplate;
constexpr std::size_t kMaxTemplateName = 32u;
// A gate nobody has walked through closes after this long.
constexpr float kGateUnusedTimeoutSeconds = 300.0f;
// SCENE_STATE is idempotent and small: re-sent this often so a client that
// missed one for any reason is never stuck on an old state.
constexpr float kSceneStateRefreshSeconds = 5.0f;
constexpr float kMissionStateSeconds = 0.5f;

void put_u8(std::vector<std::uint8_t>* out, std::uint8_t v) { out->push_back(v); }
void put_u16(std::vector<std::uint8_t>* out, std::uint16_t v) {
    out->push_back(static_cast<std::uint8_t>(v));
    out->push_back(static_cast<std::uint8_t>(v >> 8));
}
void put_u32(std::vector<std::uint8_t>* out, std::uint32_t v) {
    for (int k = 0; k < 4; ++k) out->push_back(static_cast<std::uint8_t>(v >> (8 * k)));
}
void put_f32(std::vector<std::uint8_t>* out, float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    put_u32(out, bits);
}
std::uint16_t get_u16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
std::uint32_t get_u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
        (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

KernelVec3 plus(const KernelVec3& a, const KernelVec3& b) {
    return KernelVec3{a.x + b.x, a.y + b.y, a.z + b.z};
}

KernelVec3 spawn_of(const GameServerGameplayConfig& config) {
    return config.player.has_spawn_position ? config.player.spawn_position : config.scene_offset;
}

// Upright, local +z along `forward`: the kernel's yaw_rotation_from_direction.
KernelQuat yaw_facing(const KernelVec3& forward) {
    const float yaw = std::atan2(forward.x, forward.z);
    return KernelQuat{0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
}

// A gate announced at this end of the way, leading to that one; PENDING.
GameServer::SceneGate pending_gate(const SceneGatePose& from, const SceneGatePose* to) {
    GameServer::SceneGate gate;
    gate.state = GAME_SERVER_SCENE_GATE_PENDING;
    gate.entrance = from.position;
    gate.entrance_forward = from.forward;
    if (to != nullptr) {
        gate.exit = to->position;
        gate.exit_forward = to->forward;
        gate.has_exit_rotation = to->has_rotation;
        gate.exit_rotation = to->rotation;
    }
    return gate;
}

void put_gate(std::vector<std::uint8_t>* out, const GameServer::SceneGate& gate) {
    put_u8(out, gate.state);
    put_u32(out, gate.entrance_net_id);
    for (const KernelVec3* v : {&gate.entrance, &gate.entrance_forward, &gate.exit, &gate.exit_forward}) {
        put_f32(out, v->x);
        put_f32(out, v->y);
        put_f32(out, v->z);
    }
    // As the exit prop stands: a portal created without a rotation turns its
    // exit upright to the forward.
    const KernelQuat rotation = gate.has_exit_rotation ? gate.exit_rotation : yaw_facing(gate.exit_forward);
    put_f32(out, rotation.x);
    put_f32(out, rotation.y);
    put_f32(out, rotation.z);
    put_f32(out, rotation.w);
}

std::vector<KernelServerEntityState> player_states(KernelHandle* kernel) {
    std::vector<KernelServerEntityState> states(64);
    while (true) {
        for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, KernelEntityType_Actor, states.data(), static_cast<std::uint32_t>(states.size()));
        if (count < states.size() || states.size() >= 65536u) {
            states.resize(count);
            break;
        }
        states.resize(states.size() * 2);
    }
    states.erase(
        std::remove_if(states.begin(), states.end(), [](const KernelServerEntityState& s) {
            return s.actor_type != KernelActorType_Player;
        }),
        states.end());
    return states;
}

void teleport(KernelHandle* kernel, std::uint32_t net_id, const KernelVec3& to) {
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    Kernel_ServerSetEntityTransform(kernel, net_id, &to, &facing);
}

}  // namespace

std::uint32_t GameServer::host_player_net_id() const {
    KernelLocalPlayerInfo local{};
    if (kernel_ == nullptr || !Kernel_GetLocalPlayerInfo(kernel_, &local) || local.has_welcome == 0u) {
        return 0u;  // a dedicated server has no player of its own
    }
    return local.player_net_id;
}

std::uint32_t GameServer::level_owner_net_id() const {
    const std::uint32_t host = host_player_net_id();
    if (host != 0u) return host;
    // Peer ids only go up, so the lowest is whoever has been here longest;
    // when that player leaves, the next one is the owner with nothing to track.
    return peer_players_.empty() ? 0u : peer_players_.begin()->second;
}

AgentRuntimeManager& GameServer::manager_for_agent(std::uint32_t net_id) {
    for (SceneSlot& slot : scene_slots_) {
        if (slot.manager == nullptr) continue;
        for (const AgentRuntimeState& agent : slot.manager->agents()) {
            if (agent.net_id == net_id) return *slot.manager;
        }
    }
    return agent_runtime_manager_;
}

bool GameServer::request_level(const std::string& scene_template) {
    if (!scene_table_enabled_ || flow_ != GAME_SERVER_SCENE_FLOW_CAMP) {
        return false;
    }
    const auto found = std::find_if(
        config_.scene_templates.begin(), config_.scene_templates.end(),
        [&](const SceneTemplateRef& ref) { return ref.name == scene_template; });
    if (found == config_.scene_templates.end() || scene_template.size() > kMaxTemplateName ||
        !load_scene(kPartyLevelSlot, scene_template)) {
        return false;
    }
    level_template_id_ = found->id;
    level_ready_.clear();
    ready_wait_seconds_ = 0.0f;
    level_entered_ = false;
    abort_level_requested_ = false;
    gate_open_seconds_ = 0.0f;
    level_defeated_ = 0u;
    level_revives_granted_ = 0;
    return_party_.clear();
    someone_returned_ = false;
    level_announced_ = false;
    level_failed_.clear();
    recipe_owed_peers_.clear();
    flow_outcome_ = GAME_SERVER_SCENE_OUTCOME_NONE;
    close_scene_gate(&level_gate_);
    close_scene_gate(&return_gate_);
    // Where the way in will stand, from the start; where it leads once the
    // level is ready.
    level_gate_ = pending_gate(config_.level_gate.entrance, nullptr);
    set_flow(GAME_SERVER_SCENE_FLOW_LOADING);
    spdlog::info("party level requested template={} generation={}",
        scene_template, scene_generation(kPartyLevelSlot));
    return true;
}

void GameServer::handle_scene_message(const KernelGameMessage& message) {
    if (!scene_table_enabled_) return;
    if (message.message_type == GAME_SERVER_MESSAGE_SCENE_READY && message.payload_size == 5u) {
        const std::uint32_t slot = message.payload[0];
        const std::uint32_t generation = get_u32(message.payload + 1);
        if (slot == kPartyLevelSlot && flow_ != GAME_SERVER_SCENE_FLOW_CAMP &&
            generation == scene_generation(kPartyLevelSlot) && message.player_net_id != 0u) {
            level_ready_.insert(message.player_net_id);
        }
    } else if (message.message_type == GAME_SERVER_MESSAGE_SCENE_SELECT && message.payload_size == 2u) {
        const std::uint32_t owner = level_owner_net_id();
        const std::uint16_t id = get_u16(message.payload);
        const auto found = std::find_if(
            config_.scene_templates.begin(), config_.scene_templates.end(),
            [id](const SceneTemplateRef& ref) { return ref.id == id && ref.is_level; });
        if (owner == 0u || message.player_net_id != owner || found == config_.scene_templates.end()) {
            spdlog::warn("scene select refused peer={} id={}", message.peer, id);
            return;
        }
        request_level(found->name);
    } else if (message.message_type == GAME_SERVER_MESSAGE_SCENE_RECIPE_REQUEST && message.payload_size == 5u) {
        if (message.payload[0] == kPartyLevelSlot &&
            get_u32(message.payload + 1) == scene_generation(kPartyLevelSlot) &&
            scene_state(kPartyLevelSlot) == SceneSlotState::kReady) {
            recipe_owed_peers_.insert(message.peer);
        }
    } else if (message.message_type == GAME_SERVER_MESSAGE_SCENE_LOAD_FAILED && message.payload_size == 6u) {
        if (message.payload[0] == kPartyLevelSlot && flow_ != GAME_SERVER_SCENE_FLOW_CAMP &&
            get_u32(message.payload + 1) == scene_generation(kPartyLevelSlot) && message.player_net_id != 0u) {
            spdlog::warn("player {} could not load the level, reason {}", message.player_net_id, message.payload[5]);
            level_failed_.insert(message.player_net_id);
        }
    } else if (message.message_type == GAME_SERVER_MESSAGE_SCENE_ABORT && message.payload_size == 0u) {
        const std::uint32_t owner = level_owner_net_id();
        if (owner == 0u || message.player_net_id != owner || flow_ == GAME_SERVER_SCENE_FLOW_CAMP) {
            spdlog::warn("scene abort refused peer={}", message.peer);
            return;
        }
        abort_level_requested_ = true;
    }
}

std::vector<std::uint8_t> GameServer::encode_scene_state() const {
    std::vector<std::uint8_t> out;
    // Listed once the server has it: until then a generated map has no recipe.
    const bool has_level = flow_ != GAME_SERVER_SCENE_FLOW_CAMP &&
        scene_state(kPartyLevelSlot) == SceneSlotState::kReady;
    put_u8(&out, flow_);
    put_u8(&out, flow_ != GAME_SERVER_SCENE_FLOW_CAMP ? static_cast<std::uint8_t>(kPartyLevelSlot) : 0u);
    put_u32(&out, scene_generation(kPartyLevelSlot));
    put_u8(&out, flow_outcome_);
    put_u32(&out, level_owner_net_id());
    const GameServerGameplayConfig* level_config = scene_config(kPartyLevelSlot);
    put_u16(&out, static_cast<std::uint16_t>(std::min<std::uint32_t>(level_defeated_, 0xffffu)));
    put_u16(&out, static_cast<std::uint16_t>(level_config != nullptr ? level_config->objective.defeat_enemies : 0u));
    put_gate(&out, level_gate_);
    put_gate(&out, return_gate_);
    put_u8(&out, has_level ? 1u : 0u);
    if (has_level) {
        const auto found = std::find_if(
            config_.scene_templates.begin(), config_.scene_templates.end(),
            [this](const SceneTemplateRef& ref) { return ref.id == level_template_id_; });
        const std::string& name = found->name;
        put_u8(&out, static_cast<std::uint8_t>(kPartyLevelSlot));
        put_u32(&out, scene_generation(kPartyLevelSlot));
        put_u16(&out, level_template_id_);
        const SceneSlot& level_slot = scene_slots_[kPartyLevelSlot];
        put_u8(&out, level_slot.recipe.empty() ? GAME_SERVER_SCENE_SOURCE_BUNDLE : GAME_SERVER_SCENE_SOURCE_RECIPE);
        put_u32(&out, static_cast<std::uint32_t>(level_slot.recipe_hash));
        put_u32(&out, static_cast<std::uint32_t>(level_slot.recipe_hash >> 32));
        put_u8(&out, static_cast<std::uint8_t>(name.size()));
        out.insert(out.end(), name.begin(), name.end());
    }
    return out;
}

void GameServer::flush_scene_state() {
    if (kernel_ == nullptr || scene_state_owed_.empty()) return;
    const std::vector<std::uint8_t> body = encode_scene_state();
    for (auto it = scene_state_owed_.begin(); it != scene_state_owed_.end();) {
        const bool gone = peer_players_.count(*it) == 0u;
        if (gone || Kernel_ServerSendGameMessage(kernel_, *it, GAME_SERVER_MESSAGE_SCENE_STATE,
                body.data(), static_cast<std::uint32_t>(body.size()))) {
            it = scene_state_owed_.erase(it);
        } else {
            ++it;
        }
    }
}

void GameServer::flush_scene_recipes() {
    if (recipe_owed_peers_.empty()) return;
    const SceneSlot& slot = scene_slots_[kPartyLevelSlot];
    if (slot.state != SceneSlotState::kReady || slot.recipe.empty()) {
        recipe_owed_peers_.clear();
        return;
    }
    for (auto it = recipe_owed_peers_.begin(); it != recipe_owed_peers_.end();) {
        bool sent = peer_players_.count(*it) != 0u;
        if (sent) {
            // A transfer is all or nothing: one that fails half way starts
            // over next tick under a new id, which replaces the partial one.
            const auto chunks = encode_scene_recipe_chunks(
                kPartyLevelSlot, slot.generation, next_recipe_transfer_id_++, slot.recipe);
            for (const std::vector<std::uint8_t>& chunk : chunks) {
                if (!Kernel_ServerSendGameMessage(kernel_, *it, GAME_SERVER_MESSAGE_SCENE_RECIPE_CHUNK,
                        chunk.data(), static_cast<std::uint32_t>(chunk.size()))) {
                    sent = false;
                    break;
                }
            }
            if (!sent) {
                ++it;
                continue;
            }
        }
        it = recipe_owed_peers_.erase(it);
    }
}

void GameServer::mark_scene_state_owed() {
    for (const auto& [peer, player] : peer_players_) {
        (void)player;
        scene_state_owed_.insert(peer);
    }
}

void GameServer::broadcast_scene_state() {
    mark_scene_state_owed();
    flush_scene_state();
}

void GameServer::note_level_enemy_death(std::uint32_t net_id) {
    if (flow_ != GAME_SERVER_SCENE_FLOW_GATE_OPEN) return;
    const AgentRuntimeManager* level = scene_manager(kPartyLevelSlot);
    if (level == nullptr || !level->is_enemy_agent(net_id)) return;
    ++level_defeated_;
    mark_scene_state_owed();  // sent next tick, however many fell this one
}

void GameServer::grant_late_joiner_revives() {
    const GameServerGameplayConfig* level = scene_config(kPartyLevelSlot);
    if (!level_entered_ || level == nullptr || level->player.respawn.revives_per_player <= 0) {
        return;
    }
    const std::int32_t share = std::min(
        level->player.respawn.revives_per_player,
        level->player.respawn.max_team_revives - level_revives_granted_);
    if (share > 0) {
        respawn_.grant(share);
        level_revives_granted_ += share;
    }
}

void GameServer::place_level_nests() {
    const GameServerGameplayConfig* level = scene_config(kPartyLevelSlot);
    const AgentRuntimeManager* level_ai = scene_manager(kPartyLevelSlot);
    if (level == nullptr || level_ai == nullptr) return;
    // Eight ways round: a door 3 m out with exits a metre apart finds open
    // ground at one of them wherever a nest can stand at all.
    constexpr std::uint32_t kNestDoorTurns = 8;
    const SpawnerCarrierConfig* door_carrier = nullptr;
    for (const SpawnerCarrierConfig& carrier : level->spawner_carriers) {
        if (carrier.entity_template_id == level->level_nests.entity_template_id) door_carrier = &carrier;
    }
    std::uint32_t placed = 0;
    for (const KernelVec3& position : level->level_nests.positions) {
        // Only where the party can walk to it: a nest on a walled-in stamp
        // would be an enemy nobody can reach.
        PatrolRouteRequest route;
        route.start = spawn_of(*level);
        route.end = position;
        route.snap_half_extent_meters = 3.0f;
        std::vector<KernelVec3> waypoints;
        if (!level_ai->patrol_navigation().find_route(route, &waypoints)) {
            spdlog::warn("level nest at ({}, {}, {}) is unreachable; skipped", position.x, position.y, position.z);
            continue;
        }
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_template_id = level->level_nests.entity_template_id;
        create.position = position;
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        // Its door towards ground its units can walk out over: facing a rise,
        // every unit timed out inside the nest and stood guard in it.
        if (door_carrier != nullptr) {
            create.rotation = choose_carrier_door_rotation(
                door_carrier->spawner, position, kNestDoorTurns,
                [&](const KernelVec3& start, const KernelVec3& exit) {
                    const std::optional<bool> line =
                        level_ai->patrol_navigation().walkable_line(start, exit, 2.0f);
                    return line.has_value() && *line;
                });
        }
        std::uint32_t net_id = 0;
        if (Kernel_ServerCreateEntity(kernel_, &create, &net_id)) ++placed;
    }
    spdlog::info("level nests placed {} of {}", placed, level->level_nests.positions.size());
}

void GameServer::answer_level_select(const KernelEvent& event) const {
    if (kernel_ == nullptr) return;
    std::uint8_t result = GAME_SERVER_OPEN_UI_OK;
    if (!scene_table_enabled_ || event.related_net_id != level_owner_net_id()) {
        result = GAME_SERVER_OPEN_UI_NOT_OWNER;
    } else if (flow_ != GAME_SERVER_SCENE_FLOW_CAMP) {
        result = GAME_SERVER_OPEN_UI_BUSY;
    }
    answer_open_ui(event, GAME_SERVER_UI_LEVEL_SELECT, result);
}

void GameServer::answer_open_ui(
    const KernelEvent& event, std::uint32_t ui_id, std::uint8_t result) const {
    if (kernel_ == nullptr) return;
    std::vector<std::uint8_t> body;
    put_u32(&body, ui_id);
    put_u32(&body, event.net_id);
    put_u8(&body, result);
    if (!Kernel_ServerSendGameMessage(kernel_, event.peer_id, GAME_SERVER_MESSAGE_OPEN_UI,
            body.data(), static_cast<std::uint32_t>(body.size()))) {
        spdlog::warn("open ui {} answer not sent peer={}", ui_id, event.peer_id);
    }
}

std::vector<std::uint8_t> GameServer::encode_mission_state() const {
    std::vector<std::uint8_t> out;
    const AgentRuntimeManager* level_ai = scene_manager(kPartyLevelSlot);
    std::uint8_t phase = GAME_SERVER_MISSION_PHASE_NONE;
    std::uint32_t countdown_ticks = 0;
    bool countdown_active = false;
    // The longest time limit left of a boss fight on: countdown_ms in BOSS
    // while no countdown node runs.
    std::uint32_t boss_ticks_left = 0;
    std::uint8_t count = 0;
    std::vector<std::uint8_t> objectives;
    if (level_entered_ && level_ai != nullptr) {
        const GameRuleDirector& director = level_ai->game_rule_director();
        for (std::size_t r = 0; r < director.rules().size(); ++r) {
            const GameRuleConfig& rule = director.rules()[r];
            const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[r];
            for (std::size_t n = 0; n < runtime.node_states.size(); ++n) {
                const GameRuleNodeConfig& node = rule.nodes[n];
                const bool active = runtime.node_states[n] == GameRuleNodeState::kActive;
                if (runtime.node_states[n] == GameRuleNodeState::kInactive) continue;
                if (node.condition_type == GameRuleConditionType::kCountdown) {
                    if (active) {
                        phase = std::max<std::uint8_t>(phase, GAME_SERVER_MISSION_PHASE_COUNTDOWN);
                        countdown_ticks = runtime.countdown_ticks[n];
                        countdown_active = true;
                    }
                    continue;
                }
                if (!node.has_spawn_effect) continue;
                const bool altar = node.condition_type == GameRuleConditionType::kGroupActivated;
                if (active) {
                    phase = std::max<std::uint8_t>(phase, altar
                        ? GAME_SERVER_MISSION_PHASE_ALTARS : GAME_SERVER_MISSION_PHASE_BOSS);
                }
                // One entry a group, its first member: the demo's are altars
                // and a boss, one each.
                std::uint32_t net_id = 0;
                for (const GameRuleDirector::GroupRuntime& group : runtime.groups) {
                    if (group.group_id == node.condition_group_id && !group.member_net_ids.empty()) {
                        net_id = group.member_net_ids.front();
                    }
                }
                KernelServerEntityState state{};
                state.struct_size = sizeof(state);
                const bool alive = net_id != 0u &&
                    Kernel_ServerGetEntityState(kernel_, net_id, &state) && state.valid != 0u;
                const KernelVec3 position = alive ? state.position : node.spawn.position;
                if (count == 0xffu) continue;
                ++count;
                put_u8(&objectives, altar ? GAME_SERVER_MISSION_OBJECTIVE_ALTAR
                                          : GAME_SERVER_MISSION_OBJECTIVE_KILL);
                const bool charged = runtime.hold_done[n] != 0u;
                const bool holding = altar && active && runtime.hold_started[n] != 0u && !charged;
                put_u8(&objectives, !active || charged ? GAME_SERVER_MISSION_OBJECTIVE_DONE
                    : !holding ? GAME_SERVER_MISSION_OBJECTIVE_OPEN
                    : runtime.hold_paused[n] != 0u ? GAME_SERVER_MISSION_OBJECTIVE_HOLD_PAUSED
                                                   : GAME_SERVER_MISSION_OBJECTIVE_HOLDING);
                put_u32(&objectives, alive ? net_id : 0u);
                put_f32(&objectives, position.x);
                put_f32(&objectives, position.y);
                put_f32(&objectives, position.z);
                const auto tenths = [this](std::uint32_t ticks) {
                    return static_cast<std::uint16_t>(std::min(65535.0f,
                        std::ceil(static_cast<float>(ticks) * Kernel_GetFixedDeltaSeconds(kernel_) * 10.0f)));
                };
                put_u16(&objectives, holding ? tenths(runtime.countdown_ticks[n])
                    : alive && !altar ? state.hp : 0u);
                put_u16(&objectives, holding ? tenths(node.hold_ticks)
                    : alive && !altar ? state.max_hp : 0u);
            }
        }
        // A boss node's boss (the king altar, R3): a kill objective of its
        // own once it is out, beside its altar's.
        for (const GameRuleDirector::BossFight& fight : director.boss_fights()) {
            if (fight.state == GameRuleDirector::BossState::kNone || count == 0xffu) continue;
            const bool fighting = fight.in_progress();
            if (fighting) {
                phase = std::max<std::uint8_t>(phase, GAME_SERVER_MISSION_PHASE_BOSS);
                boss_ticks_left = std::max(boss_ticks_left, fight.ticks_left);
            }
            KernelServerEntityState state{};
            state.struct_size = sizeof(state);
            const bool alive = fighting &&
                Kernel_ServerGetEntityState(kernel_, fight.net_id, &state) && state.valid != 0u;
            const GameRuleNodeConfig* node = nullptr;
            for (const GameRuleNodeConfig& candidate : director.rules()[fight.rule].nodes) {
                if (candidate.node_id == fight.node_id) node = &candidate;
            }
            const KernelVec3 position = alive ? state.position
                : node != nullptr ? node->spawn.position : KernelVec3{};
            ++count;
            put_u8(&objectives, GAME_SERVER_MISSION_OBJECTIVE_KILL);
            put_u8(&objectives, GameRuleDirector::mission_objective_state(fight));
            put_u32(&objectives, alive ? fight.net_id : 0u);
            put_f32(&objectives, position.x);
            put_f32(&objectives, position.y);
            put_f32(&objectives, position.z);
            put_u16(&objectives, alive ? state.hp : 0u);
            put_u16(&objectives, alive ? state.max_hp : 0u);
        }
        if (!countdown_active) countdown_ticks = boss_ticks_left;
        if (flow_ == GAME_SERVER_SCENE_FLOW_RETURN_OPEN) phase = GAME_SERVER_MISSION_PHASE_EXTRACT;
    }
    put_u8(&out, phase);
    put_u32(&out, static_cast<std::uint32_t>(level_elapsed_seconds_ * 1000.0f));
    put_u32(&out, static_cast<std::uint32_t>(
        static_cast<float>(countdown_ticks) * Kernel_GetFixedDeltaSeconds(kernel_) * 1000.0f));
    put_u32(&out, static_cast<std::uint32_t>(respawn_.remaining_revives()));
    put_u8(&out, count);
    out.insert(out.end(), objectives.begin(), objectives.end());
    return out;
}

void GameServer::broadcast_mission_state() const {
    const std::vector<std::uint8_t> body = encode_mission_state();
    for (const auto& [peer, player] : peer_players_) {
        (void)player;
        // Unsent is fine: the next one is half a second away.
        (void)Kernel_ServerSendGameMessage(kernel_, peer, GAME_SERVER_MESSAGE_MISSION_STATE,
            body.data(), static_cast<std::uint32_t>(body.size()));
    }
}

bool GameServer::level_objective_met() const {
    const GameServerGameplayConfig* level = scene_config(kPartyLevelSlot);
    const AgentRuntimeManager* level_ai = scene_manager(kPartyLevelSlot);
    if (level == nullptr || level_ai == nullptr) return false;
    if (level->objective.defeat_enemies != 0u) {
        return level_defeated_ >= level->objective.defeat_enemies;
    }
    const auto& rules = level_ai->game_rule_director().runtimes();
    return !rules.empty() &&
        std::all_of(rules.begin(), rules.end(), [](const GameRuleDirector::RuleRuntime& rule) {
            return rule.status == GameRuleStatus::kCompleted;
        });
}

void GameServer::return_level_players_to_camp(const std::vector<KernelServerEntityState>& players) {
    const SceneBounds level_bounds = scene_slot_bounds(kPartyLevelSlot);
    std::uint32_t back = 0;
    for (const KernelServerEntityState& player : players) {
        if (!level_bounds.contains(player.position.x)) continue;
        return_player_to_camp(player, back++);
    }
}

void GameServer::return_player_to_camp(const KernelServerEntityState& player, std::uint32_t arrival) {
    teleport(kernel_, player.net_id,
        plus(spawn_of(config_), KernelVec3{0.0f, 0.0f, kArrivalSpacing * static_cast<float>(arrival)}));
    if (player.hp != 0u) return;
    KernelServerReviveInfo info{};
    info.struct_size = sizeof(info);
    info.net_id = player.net_id;
    info.lift_meters = 0.0f;
    if (Kernel_ServerReviveEntity(kernel_, &info)) {
        configure_player(player.net_id, true);
    }
}

void GameServer::set_flow(std::uint8_t flow) {
    flow_ = flow;
    broadcast_scene_state();
}

bool GameServer::open_scene_gate(SceneGate* gate) {
    const auto found = std::find_if(
        config_.entity_templates.begin(), config_.entity_templates.end(),
        [](const EntityTemplateConfig& t) { return t.name == kLevelGateTemplate; });
    if (found == config_.entity_templates.end()) {
        spdlog::error("the catalog has no {}: no level gate can open", kLevelGateTemplate);
        return false;
    }
    KernelServerPortalCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_template_id = found->actor_template_id;
    create.position = gate->entrance;
    create.rotation = yaw_facing(gate->entrance_forward);
    create.destination = gate->exit;
    create.forward = gate->exit_forward;
    std::uint32_t net_id = 0;
    std::uint32_t exit_id = 0;
    const bool created = gate->has_exit_rotation
        ? Kernel_ServerCreatePortalWithExitRotation(kernel_, &create, &gate->exit_rotation, &net_id, &exit_id)
        : Kernel_ServerCreatePortal(kernel_, &create, &net_id, &exit_id);
    if (!created) {
        spdlog::error("level gate refused by the kernel at ({}, {}, {})",
            gate->entrance.x, gate->entrance.y, gate->entrance.z);
        return false;
    }
    gate->state = GAME_SERVER_SCENE_GATE_OPEN;
    gate->entrance_net_id = net_id;
    // Where the exit stands in the end: grounded, and beside another exit if
    // one was there. Arrivals come out on it.
    KernelServerEntityState exit{};
    exit.struct_size = sizeof(exit);
    if (exit_id != 0u && Kernel_ServerGetEntityState(kernel_, exit_id, &exit)) {
        gate->exit = exit.position;
    }
    spdlog::info("level gate {} open at ({}, {}, {}) to ({}, {}, {})", net_id,
        gate->entrance.x, gate->entrance.y, gate->entrance.z,
        gate->exit.x, gate->exit.y, gate->exit.z);
    return true;
}

void GameServer::close_scene_gate(SceneGate* gate) {
    if (gate->entrance_net_id != 0u && kernel_ != nullptr) {
        (void)Kernel_ServerDestroyEntity(kernel_, gate->entrance_net_id, KernelDespawnReason_Retired);
    }
    *gate = SceneGate{};
}

void GameServer::update_portal_blocks(bool everyone_free) {
    if (kernel_ == nullptr) return;
    std::set<std::uint32_t> held;
    if (!everyone_free) {
        for (const auto& [peer, player] : peer_players_) {
            (void)peer;
            if (level_ready_.count(player) == 0u) held.insert(player);
        }
    }
    for (const std::uint32_t player : portal_blocked_) {
        if (held.count(player) == 0u) {
            (void)Kernel_ServerSetEntityPortalBlocked(kernel_, player, 0u);
        }
    }
    for (const std::uint32_t player : held) {
        if (portal_blocked_.count(player) == 0u) {
            (void)Kernel_ServerSetEntityPortalBlocked(kernel_, player, 1u);
        }
    }
    portal_blocked_ = std::move(held);
}

void GameServer::take_back_hold_rewards() {
    const AgentRuntimeManager* level_ai = scene_manager(kPartyLevelSlot);
    if (level_ai == nullptr) return;
    std::set<KernelItemInstanceId> rewards;
    for (const GameRuleDirector::RuleRuntime& rule : level_ai->game_rule_director().runtimes()) {
        for (const KernelItemInstanceId item : rule.reward_items) {
            // Untagged, it goes with the next loadout reset; one still on the
            // level's ground goes with the level.
            if (item != 0u && Kernel_ServerSetItemDropTag(kernel_, item, KERNEL_DROP_TAG_NONE)) {
                rewards.insert(item);
            }
        }
    }
    if (rewards.empty()) return;
    for (const auto& [peer, player] : peer_players_) {
        (void)peer;
        KernelInventoryContainerView owned[4]{};
        for (KernelInventoryContainerView& view : owned) view.struct_size = sizeof(view);
        const std::uint32_t count = Kernel_CopyOwnedInventoryContainers(kernel_, player, owned, 4u);
        bool holds = false;
        for (std::uint32_t index = 0; index < count; ++index) {
            if (owned[index].container_kind != KernelInventoryContainerKind_Weapons) continue;
            KernelItemInstanceView held[KERNEL_WEAPON_CATEGORY_COUNT]{};
            for (KernelItemInstanceView& view : held) view.struct_size = sizeof(view);
            const std::uint32_t held_count = Kernel_CopyInventorySlots(
                kernel_, owned[index].inventory_container_id, held, KERNEL_WEAPON_CATEGORY_COUNT);
            for (std::uint32_t slot = 0; slot < held_count; ++slot) {
                holds = holds || rewards.count(held[slot].item_instance_id) != 0u;
            }
        }
        if (holds) (void)configure_player_weapons(player, true);
    }
}

void GameServer::finish_level(std::uint8_t outcome) {
    const bool had_entered = level_entered_;
    respawn_.reset(config_.player.respawn);
    if (scene_state(kPartyLevelSlot) == SceneSlotState::kReady) {
        take_back_hold_rewards();
        unload_scene(kPartyLevelSlot);
    }
    level_ready_.clear();
    level_entered_ = false;
    abort_level_requested_ = false;
    recipe_owed_peers_.clear();
    close_scene_gate(&level_gate_);
    close_scene_gate(&return_gate_);
    update_portal_blocks(true);
    flow_outcome_ = outcome;
    spdlog::info("party level finished outcome={}", outcome);
    if (had_entered) broadcast_mission_state();
    level_elapsed_seconds_ = 0.0f;
    mission_state_seconds_ = 0.0f;
    set_flow(GAME_SERVER_SCENE_FLOW_CAMP);
}

void GameServer::tick_scene_flow(float delta_seconds) {
    if (!scene_table_enabled_ || kernel_ == nullptr) {
        return;
    }
    scene_state_refresh_seconds_ += delta_seconds;
    if (scene_state_refresh_seconds_ >= kSceneStateRefreshSeconds) {
        scene_state_refresh_seconds_ = 0.0f;
        for (const auto& [peer, player] : peer_players_) {
            (void)player;
            scene_state_owed_.insert(peer);
        }
    }
    flush_scene_state();
    flush_scene_recipes();
    if (flow_ == GAME_SERVER_SCENE_FLOW_CAMP) {
        if (!auto_level_.empty() && !peer_players_.empty() &&
            flow_outcome_ != GAME_SERVER_SCENE_OUTCOME_LOAD_FAILED) {
            request_level(auto_level_);
        }
        return;
    }
    // Nobody left to play it (only a dedicated server can get here).
    if (peer_players_.empty()) {
        abort_level_requested_ = true;
    }
    const SceneSlotState slot_state = scene_state(kPartyLevelSlot);
    if (flow_ == GAME_SERVER_SCENE_FLOW_LOADING) {
        if (slot_state == SceneSlotState::kEmpty) {
            finish_level(GAME_SERVER_SCENE_OUTCOME_LOAD_FAILED);
            return;
        }
        if (slot_state != SceneSlotState::kReady) return;
        if (abort_level_requested_) {
            finish_level(GAME_SERVER_SCENE_OUTCOME_ABORTED);
            return;
        }
        if (!level_announced_) {
            level_announced_ = true;
            // The level's ends of the way are known now: where the way in
            // comes out, and where the way back will stand.
            if (const GameServerGameplayConfig* level = scene_config(kPartyLevelSlot)) {
                level_gate_.exit = level->level_gate.arrival.position;
                level_gate_.exit_forward = level->level_gate.arrival.forward;
                level_gate_.has_exit_rotation = level->level_gate.arrival.has_rotation;
                level_gate_.exit_rotation = level->level_gate.arrival.rotation;
                return_gate_ = pending_gate(level->level_gate.entrance, &config_.level_gate.arrival);
            }
            broadcast_scene_state();
        }
        ready_wait_seconds_ += delta_seconds;
        bool everyone_ready = !peer_players_.empty();
        bool everyone_failed = !peer_players_.empty();
        for (const auto& [peer, player] : peer_players_) {
            (void)peer;
            const bool failed = level_failed_.count(player) != 0u;
            if (level_ready_.count(player) == 0u && !failed) everyone_ready = false;
            if (!failed) everyone_failed = false;
        }
        if (everyone_failed) {
            finish_level(GAME_SERVER_SCENE_OUTCOME_LOAD_FAILED);
            return;
        }
        if (everyone_ready || ready_wait_seconds_ >= kReadyTimeoutSeconds) {
            if (!everyone_ready) {
                spdlog::warn("party level gate opens without every player ready ({} of {})",
                    level_ready_.size(), peer_players_.size());
            }
            // Nobody unready may go through, from the portal's first tick.
            update_portal_blocks(false);
            if (!open_scene_gate(&level_gate_)) {
                finish_level(GAME_SERVER_SCENE_OUTCOME_ABORTED);
                return;
            }
            set_flow(GAME_SERVER_SCENE_FLOW_GATE_OPEN);
        }
        return;
    }

    const GameServerGameplayConfig* level = scene_config(kPartyLevelSlot);
    const AgentRuntimeManager* level_ai = scene_manager(kPartyLevelSlot);
    if (level == nullptr || level_ai == nullptr) {
        finish_level(GAME_SERVER_SCENE_OUTCOME_LOAD_FAILED);
        return;
    }
    const SceneBounds level_bounds = scene_slot_bounds(kPartyLevelSlot);
    const std::vector<KernelServerEntityState> players = player_states(kernel_);
    if (abort_level_requested_) {
        return_level_players_to_camp(players);
        finish_level(GAME_SERVER_SCENE_OUTCOME_ABORTED);
        return;
    }
    // Out of revives with everyone still in the level dead and nobody's
    // revive still due: the level is lost. This holds once the return gate
    // is open too, until someone has walked out through it -- the dead
    // cannot, and nothing else would ever end the level.
    const auto party_wiped = [&] {
        std::uint32_t inside = 0;
        for (const KernelServerEntityState& player : players) {
            if (!level_bounds.contains(player.position.x)) continue;
            ++inside;
            if (player.hp != 0u || respawn_.is_waiting(player.net_id)) return false;
        }
        return level_entered_ && inside != 0u && respawn_.remaining_revives() == 0;
    };

    if (level_entered_ && !level_ai->game_rule_director().rules().empty()) {
        level_elapsed_seconds_ += delta_seconds;
        mission_state_seconds_ -= delta_seconds;
        if (mission_state_seconds_ <= 0.0f) {
            mission_state_seconds_ = kMissionStateSeconds;
            broadcast_mission_state();
        }
    }

    if (flow_ == GAME_SERVER_SCENE_FLOW_GATE_OPEN) {
        // The gate itself is the kernel's portal; the server only says who
        // is not ready for it. A late joiner is held back until ready too.
        update_portal_blocks(false);
        // The party's revives are the level's from the moment anyone is in
        // it -- through the gate or any other way.
        if (!level_entered_ &&
                std::any_of(players.begin(), players.end(), [&](const KernelServerEntityState& p) {
                    return level_bounds.contains(p.position.x);
                })) {
            PlayerRespawnConfig pool = level->player.respawn;
            if (pool.revives_per_player > 0) {
                level_revives_granted_ = std::min(
                    static_cast<std::int32_t>(peer_players_.size()) * pool.revives_per_player,
                    pool.max_team_revives);
                pool.team_revive_times = level_revives_granted_;
            }
            respawn_.reset(pool);
            level_entered_ = true;
            place_level_nests();
        }
        gate_open_seconds_ += delta_seconds;
        if (!level_entered_ && gate_open_seconds_ >= kGateUnusedTimeoutSeconds) {
            spdlog::info("party level gate unused for {} s; level cancelled", kGateUnusedTimeoutSeconds);
            finish_level(GAME_SERVER_SCENE_OUTCOME_ABORTED);
            return;
        }
        if (level_objective_met()) {
            // The way in closes; the way back opens where it was announced.
            close_scene_gate(&level_gate_);
            if (return_gate_.state == GAME_SERVER_SCENE_GATE_NONE) {
                return_gate_ = pending_gate(level->level_gate.entrance, &config_.level_gate.arrival);
            }
            flow_outcome_ = GAME_SERVER_SCENE_OUTCOME_COMPLETED;
            if (!open_scene_gate(&return_gate_)) {
                // No way back: bring them home anyway.
                return_level_players_to_camp(players);
                finish_level(GAME_SERVER_SCENE_OUTCOME_COMPLETED);
                return;
            }
            spdlog::info("party level completed; return gate open");
            set_flow(GAME_SERVER_SCENE_FLOW_RETURN_OPEN);
            return;
        }
        if (party_wiped()) {
            return_level_players_to_camp(players);
            finish_level(GAME_SERVER_SCENE_OUTCOME_FAILED);
        }
        return;
    }

    if (flow_ == GAME_SERVER_SCENE_FLOW_RETURN_OPEN) {
        // Who has made it home: anyone seen in the level since the gate
        // opened who is no longer in it.
        for (const KernelServerEntityState& player : players) {
            if (level_bounds.contains(player.position.x)) {
                return_party_.insert(player.net_id);
            } else if (return_party_.count(player.net_id) != 0u) {
                someone_returned_ = true;
            }
        }
        if (!someone_returned_ && party_wiped()) {
            spdlog::info("party out of revives with the return gate open; level failed");
            return_level_players_to_camp(players);
            finish_level(GAME_SERVER_SCENE_OUTCOME_FAILED);
            return;
        }
        // The return gate is the kernel's portal; the level ends once the
        // last player has left it, through the gate or any other way. Once
        // someone is home, the dead with no revive coming are sent after
        // them: they could never walk out themselves.
        std::uint32_t inside = 0;
        std::uint32_t sent_home = 0;
        for (const KernelServerEntityState& player : players) {
            if (!level_bounds.contains(player.position.x)) continue;
            if (someone_returned_ && player.hp == 0u && !respawn_.is_waiting(player.net_id) &&
                    respawn_.remaining_revives() == 0) {
                spdlog::info("player {} out of revives after the party got home; sent to the camp",
                    player.net_id);
                return_player_to_camp(player, sent_home++);
                continue;
            }
            ++inside;
        }
        if (inside == 0u) {
            // Defeat the King: home without the kill is a failed mission,
            // the way out open or not (2026-12-18 issue 24).
            const AgentRuntimeManager* level_ai = scene_manager(kPartyLevelSlot);
            const bool failed = level_ai != nullptr &&
                level_ai->game_rule_director().required_boss_undefeated();
            if (failed) spdlog::info("party went home with a must_defeat boss not defeated; mission failed");
            finish_level(failed ? GAME_SERVER_SCENE_OUTCOME_FAILED : GAME_SERVER_SCENE_OUTCOME_COMPLETED);
        }
    }
}

}  // namespace network_example::game_server
