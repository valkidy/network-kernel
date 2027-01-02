#include "game_server/src/terminal_director.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include <spdlog/spdlog.h>

#include "game_server/public/game_server_types.h"
#include "game_server/src/agent_steering.h"
#include "game_server/src/scene_table.h"

namespace network_example::game_server {
namespace {

// Past the prop's own interaction range, for a player who drifts a little with
// the menu open.
constexpr float kMenuReachMeters = 2.0f;
constexpr float kItemOffsetMeters = 1.5f;
constexpr float kGoldenAngleRadians = 2.39996323f;
// How many places a squad's ring is searched for a free one.
constexpr std::uint32_t kMaxSpawnPlaces = 400;
constexpr float kOffItsPlaceMeters = 0.25f;
constexpr float kStillMeters = 0.02f;

void put_u8(std::vector<std::uint8_t>* out, std::uint8_t v) { out->push_back(v); }
void put_u16(std::vector<std::uint8_t>* out, std::uint32_t v) {
    const std::uint32_t held = std::min(v, 0xffffu);
    out->push_back(static_cast<std::uint8_t>(held & 0xffu));
    out->push_back(static_cast<std::uint8_t>(held >> 8));
}
void put_u32(std::vector<std::uint8_t>* out, std::uint32_t v) {
    for (int shift = 0; shift < 32; shift += 8) out->push_back(static_cast<std::uint8_t>(v >> shift));
}
void put_name(std::vector<std::uint8_t>* out, const std::string& name) {
    put_u8(out, static_cast<std::uint8_t>(name.size()));
    out->insert(out->end(), name.begin(), name.end());
}

bool state_of(KernelHandle* kernel, std::uint32_t net_id, KernelServerEntityState* state) {
    *state = KernelServerEntityState{};
    state->struct_size = sizeof(*state);
    return net_id != 0u && Kernel_ServerGetEntityState(kernel, net_id, state) && state->valid != 0u;
}

float flat_distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

float distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(flat_distance(a, b), a.y - b.y);
}

// The prop's +z, level.
KernelVec3 front_of(const KernelQuat& q) {
    const float x = 2.0f * (q.x * q.z + q.w * q.y);
    const float z = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
    const float length = std::hypot(x, z);
    return length > 1e-4f ? KernelVec3{x / length, 0.0f, z / length} : KernelVec3{0.0f, 0.0f, 1.0f};
}

}  // namespace

TerminalDirector::TerminalDirector(
    KernelHandle* kernel, const GameServerGameplayConfig& config, ManagerAt manager_at)
    : kernel_(kernel), config_(config), manager_at_(std::move(manager_at)) {}

const ActorTemplateConfig* TerminalDirector::template_of(const KernelServerEntityState& state) const {
    // find_actor_template knows no props.
    for (const EntityTemplateConfig& candidate : config_.entity_templates) {
        if (candidate.actor_template_id == state.entity_template_id) return &candidate;
    }
    return nullptr;
}

void TerminalDirector::send_menu(std::uint32_t peer, std::uint32_t terminal) const {
    KernelServerEntityState state{};
    if (kernel_ == nullptr || !state_of(kernel_, terminal, &state)) return;
    const ActorTemplateConfig* config = template_of(state);
    if (config == nullptr || !config->terminal_menu.any()) return;
    const TerminalMenuConfig& menu = config->terminal_menu;

    // One body per part: what the category's header leaves room for.
    struct Part {
        std::uint8_t category = 0;
        std::uint8_t first = 0;
        std::uint8_t count = 0;
        std::vector<std::uint8_t> entries;
    };
    std::vector<Part> parts;
    constexpr std::size_t kHeaderBytes = 4u + 2u + 4u + 2u + 1u + 2u;
    for (std::size_t c = 0; c < menu.categories.size(); ++c) {
        const TerminalCategoryConfig& category = menu.categories[c];
        const std::size_t room = KERNEL_MAX_GAME_MESSAGE_BYTES - kHeaderBytes - category.name.size();
        for (std::size_t e = 0; e < category.entries.size(); ++e) {
            const TerminalEntryConfig& entry = category.entries[e];
            std::vector<std::uint8_t> body;
            const bool item = entry.item_template_id != 0u;
            put_u8(&body, item ? GAME_SERVER_TERMINAL_ENTRY_ITEM : GAME_SERVER_TERMINAL_ENTRY_SQUAD);
            put_u32(&body, item ? entry.item_template_id : entry.units.front().entity_template_id);
            put_u8(&body, static_cast<std::uint8_t>(entry.agent_count()));
            put_name(&body, entry.name);
            if (e == 0u || parts.back().entries.size() + body.size() > room) {
                parts.push_back(Part{static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(e), 0u, {}});
            }
            Part& part = parts.back();
            ++part.count;
            part.entries.insert(part.entries.end(), body.begin(), body.end());
        }
    }
    const std::uint32_t live = menu.spawns() ? live_enemies(state.position.x) : 0u;
    for (std::size_t p = 0; p < parts.size(); ++p) {
        const Part& part = parts[p];
        std::vector<std::uint8_t> body;
        put_u32(&body, terminal);
        put_u8(&body, static_cast<std::uint8_t>(p));
        put_u8(&body, static_cast<std::uint8_t>(parts.size()));
        put_u16(&body, live);
        put_u16(&body, menu.max_live_enemies);
        put_u8(&body, part.category);
        put_u8(&body, static_cast<std::uint8_t>(menu.categories.size()));
        put_name(&body, menu.categories[part.category].name);
        put_u8(&body, part.first);
        put_u8(&body, part.count);
        body.insert(body.end(), part.entries.begin(), part.entries.end());
        if (!Kernel_ServerSendGameMessage(kernel_, peer, GAME_SERVER_MESSAGE_TERMINAL_MENU,
                body.data(), static_cast<std::uint32_t>(body.size()))) {
            spdlog::warn("terminal menu part {} not sent peer={}", p, peer);
            return;
        }
    }
}

void TerminalDirector::handle_message(const KernelGameMessage& message) {
    if (kernel_ == nullptr || message.message_type != GAME_SERVER_MESSAGE_TERMINAL_SELECT) return;
    std::uint32_t terminal = 0;
    std::uint8_t category = 0;
    std::uint8_t entry = 0;
    std::uint8_t result = GAME_SERVER_TERMINAL_RESULT_MALFORMED;
    std::uint32_t live = 0;
    std::uint32_t max_live = 0;
    if (message.payload_size == 6u) {
        for (int k = 3; k >= 0; --k) terminal = (terminal << 8) | message.payload[k];
        category = message.payload[4];
        entry = message.payload[5];
        result = carry_out(message, terminal, category, entry, &live, &max_live);
    }
    std::vector<std::uint8_t> body;
    put_u32(&body, terminal);
    put_u8(&body, result);
    put_u8(&body, category);
    put_u8(&body, entry);
    put_u16(&body, live);
    put_u16(&body, max_live);
    (void)Kernel_ServerSendGameMessage(kernel_, message.peer, GAME_SERVER_MESSAGE_TERMINAL_RESULT,
        body.data(), static_cast<std::uint32_t>(body.size()));
    spdlog::info("terminal select peer={} terminal={} category={} entry={} result={} live={}",
        message.peer, terminal, category, entry, result, live);
}

std::uint8_t TerminalDirector::carry_out(
    const KernelGameMessage& message,
    std::uint32_t terminal_net_id,
    std::uint8_t category,
    std::uint8_t entry,
    std::uint32_t* live,
    std::uint32_t* max_live) {
    KernelServerEntityState terminal{};
    const ActorTemplateConfig* config =
        state_of(kernel_, terminal_net_id, &terminal) ? template_of(terminal) : nullptr;
    if (config == nullptr || !config->terminal_menu.any()) {
        return GAME_SERVER_TERMINAL_RESULT_NOT_A_TERMINAL;
    }
    const TerminalMenuConfig& menu = config->terminal_menu;
    KernelServerEntityState player{};
    if (!state_of(kernel_, message.player_net_id, &player) || player.hp == 0u) {
        return GAME_SERVER_TERMINAL_RESULT_DEAD;
    }
    // Scenes lie further apart than any reach, so this also holds the player
    // to the terminal's own level.
    if (distance(player.position, terminal.position) >
        config->prop.interaction.interaction_range + kMenuReachMeters) {
        return GAME_SERVER_TERMINAL_RESULT_OUT_OF_RANGE;
    }
    const float x = terminal.position.x;
    *max_live = menu.max_live_enemies;
    if (menu.spawns()) *live = live_enemies(x);
    if (category == GAME_SERVER_TERMINAL_CLEAR) {
        if (!menu.spawns() || entry != 0u) return GAME_SERVER_TERMINAL_RESULT_BAD_OPTION;
        clear_enemies(x);
        *live = live_enemies(x);
        return GAME_SERVER_TERMINAL_RESULT_OK;
    }
    if (category >= menu.categories.size() || entry >= menu.categories[category].entries.size()) {
        return GAME_SERVER_TERMINAL_RESULT_BAD_OPTION;
    }
    const TerminalEntryConfig& chosen = menu.categories[category].entries[entry];
    if (chosen.item_template_id != 0u) {
        return put_item(terminal, player, chosen.item_template_id)
            ? GAME_SERVER_TERMINAL_RESULT_OK : GAME_SERVER_TERMINAL_RESULT_FAILED;
    }
    if (*live + chosen.agent_count() > menu.max_live_enemies) {
        return GAME_SERVER_TERMINAL_RESULT_TOO_MANY_ENEMIES;
    }
    const bool put = put_squad(terminal, menu, chosen);
    *live = live_enemies(x);
    return put ? GAME_SERVER_TERMINAL_RESULT_OK : GAME_SERVER_TERMINAL_RESULT_FAILED;
}

bool TerminalDirector::put_item(
    const KernelServerEntityState& terminal,
    const KernelServerEntityState& player,
    std::uint32_t item_template_id) {
    // On the asking player's side, each a little further round than the last:
    // -40 to 40 degrees in five places.
    const float towards = flat_distance(player.position, terminal.position) > 0.1f
        ? std::atan2(player.position.z - terminal.position.z, player.position.x - terminal.position.x)
        : 0.0f;
    const float turn = (static_cast<float>(items_put_++ % 5u) - 2.0f) * 0.349f;
    const KernelVec3 at{
        terminal.position.x + kItemOffsetMeters * std::cos(towards + turn),
        terminal.position.y,
        terminal.position.z + kItemOffsetMeters * std::sin(towards + turn)};
    KernelItemInstanceId item = 0;
    std::uint32_t prop = 0;
    return Kernel_ServerCreateWorldItem(kernel_, item_template_id, 1u, &at, &item, &prop);
}

bool TerminalDirector::put_squad(
    const KernelServerEntityState& terminal,
    const TerminalMenuConfig& menu,
    const TerminalEntryConfig& squad) {
    AgentRuntimeManager* manager = manager_at_(terminal.position.x);
    if (manager == nullptr) return false;
    const KernelVec3 front = front_of(terminal.rotation);
    const KernelVec3 centre{
        terminal.position.x + front.x * menu.spawn_distance_meters,
        terminal.position.y,
        terminal.position.z + front.z * menu.spawn_distance_meters};
    std::vector<KernelVec3> taken;
    for (const KernelServerEntityState& actor : living_in_scene(terminal.position.x)) {
        taken.push_back(actor.position);
    }
    // All the places first, so a squad is made whole or not at all.
    struct Place {
        const TerminalUnitConfig* unit;
        KernelVec3 at;
    };
    std::vector<Place> places;
    std::uint32_t next = 0;
    for (const TerminalUnitConfig& unit : squad.units) {
        const PatrolNavigation& navigation = manager->navigation_for_template(
            unit.mount_template_id != 0u ? unit.mount_template_id : unit.entity_template_id);
        for (std::uint32_t n = 0; n < unit.count; ++n) {
            bool found = false;
            // Outwards over an even spread, past whoever already stands there:
            // two on one spot are thrown apart.
            for (; !found && next < kMaxSpawnPlaces; ++next) {
                const float radius = squad.spacing_meters * std::sqrt(static_cast<float>(next)) * 0.6f;
                const float angle = kGoldenAngleRadians * static_cast<float>(next);
                KernelVec3 at{
                    centre.x + radius * std::cos(angle), centre.y, centre.z + radius * std::sin(angle)};
                if (navigation.valid() && !navigation.snap(at, 0.5f, &at)) continue;
                if (std::any_of(taken.begin(), taken.end(), [&](const KernelVec3& other) {
                        return flat_distance(at, other) < squad.spacing_meters;
                    })) {
                    continue;
                }
                taken.push_back(at);
                places.push_back(Place{&unit, at});
                found = true;
            }
            if (!found) {
                spdlog::warn("terminal squad {} has no room", squad.name);
                return false;
            }
        }
    }
    std::vector<std::uint32_t> made;
    const auto make = [&](std::uint32_t template_id, const KernelVec3& at) {
        KernelServerEntityCreateInfo info{};
        info.struct_size = sizeof(info);
        info.entity_template_id = template_id;
        info.position = at;
        // Facing the terminal as it sees, which for a body without a rig is
        // along its -x.
        const ActorTemplateConfig* config = find_actor_template(config_, template_id);
        info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        if (config != nullptr) {
            (void)agent_steering::facing_rotation_from_vision_toward(
                at, terminal.position, config->vision.local_forward,
                KernelQuat{0.0f, 0.0f, 0.0f, 1.0f}, &info.rotation);
        }
        std::uint32_t net_id = 0;
        if (!Kernel_ServerCreateEntity(kernel_, &info, &net_id)) return 0u;
        if (net_id != 0u) made.push_back(net_id);
        return net_id;
    };
    for (const Place& place : places) {
        const bool mounted = place.unit->mount_template_id != 0u;
        const std::uint32_t mount = mounted ? make(place.unit->mount_template_id, place.at) : 0u;
        const std::uint32_t rider =
            mounted && mount == 0u ? 0u : make(place.unit->entity_template_id, place.at);
        if (rider == 0u) {
            spdlog::error("terminal squad {} refused by the kernel", squad.name);
            for (const std::uint32_t net_id : made) {
                (void)Kernel_ServerDestroyEntity(kernel_, net_id, KernelDespawnReason_Retired);
            }
            return false;
        }
        if (mounted) manager->mount_when_known(rider, mount);
    }
    return true;
}

std::vector<KernelServerEntityState> TerminalDirector::living_in_scene(float x) const {
    std::vector<KernelServerEntityState> states(256);
    std::uint32_t count = 0;
    while (true) {
        for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
        count = Kernel_ServerQueryEntities(
            kernel_, KernelEntityType_Actor, states.data(), static_cast<std::uint32_t>(states.size()));
        if (count < states.size() || states.size() >= 65536u) break;
        states.resize(states.size() * 2u);
    }
    states.resize(std::min<std::size_t>(count, states.size()));
    const std::uint32_t scene = scene_slot_of(x);
    std::erase_if(states, [&](const KernelServerEntityState& state) {
        return state.valid == 0u || state.hp == 0u || scene_slot_of(state.position.x) != scene;
    });
    return states;
}

bool TerminalDirector::counts_as_enemy(const KernelServerEntityState& state) const {
    const ActorTemplateConfig* config = find_actor_template(config_, state.actor_template_id);
    return state.actor_type == KernelActorType_Agent && config != nullptr &&
        config->vision.camp == KernelAgentCamp_EnemySide && !config->training_target.any();
}

std::uint32_t TerminalDirector::live_enemies(float x) const {
    std::uint32_t live = 0;
    for (const KernelServerEntityState& state : living_in_scene(x)) live += counts_as_enemy(state) ? 1u : 0u;
    return live;
}

void TerminalDirector::clear_enemies(float x) const {
    for (const KernelServerEntityState& state : living_in_scene(x)) {
        if (counts_as_enemy(state)) {
            (void)Kernel_ServerDestroyEntity(kernel_, state.net_id, KernelDespawnReason_Retired);
        }
    }
    // A boss's doors too, or they would go on putting enemies out.
    std::vector<KernelServerEntityState> props(1024);
    for (KernelServerEntityState& state : props) state.struct_size = sizeof(state);
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel_, KernelEntityType_Prop, props.data(), static_cast<std::uint32_t>(props.size()));
    for (std::uint32_t k = 0; k < count && k < props.size(); ++k) {
        if (props[k].valid == 0u || scene_slot_of(props[k].position.x) != scene_slot_of(x)) continue;
        for (const SpawnerCarrierConfig& carrier : config_.spawner_carriers) {
            if (carrier.entity_template_id == props[k].entity_template_id) {
                (void)Kernel_ServerDestroyEntity(kernel_, props[k].net_id, KernelDespawnReason_Retired);
                break;
            }
        }
    }
}

void TerminalDirector::note_spawned(std::uint32_t net_id) {
    KernelServerEntityState state{};
    // A listen host hears of a spawn twice; the first is when it stood at home.
    if (kernel_ == nullptr || targets_.count(net_id) != 0u || !state_of(kernel_, net_id, &state)) return;
    const ActorTemplateConfig* config = template_of(state);
    if (config == nullptr || !config->training_target.any()) return;
    if (!Kernel_ServerApplyStatusEffect(kernel_, net_id, config->training_target.status_id, 0u)) {
        spdlog::warn("training target {} did not take its status", net_id);
    }
    Target target;
    target.entity_type = state.entity_type;
    target.entity_template_id = state.entity_template_id;
    target.home = target.last_position = state.position;
    target.home_rotation = state.rotation;
    targets_[net_id] = target;
}

void TerminalDirector::tick_targets() {
    if (kernel_ == nullptr || targets_.empty()) return;
    const std::uint32_t now = Kernel_GetCurrentTick(kernel_);
    const auto lasted = [now](std::uint32_t* since, bool holds, std::uint32_t ticks) {
        if (!holds) {
            *since = 0u;
            return false;
        }
        if (*since == 0u) *since = std::max(now, 1u);
        return now - *since >= ticks;
    };
    for (auto it = targets_.begin(); it != targets_.end();) {
        const std::uint32_t net_id = it->first;
        Target& target = it->second;
        KernelServerEntityState state{};
        if (!state_of(kernel_, net_id, &state) || state.entity_template_id != target.entity_template_id) {
            // Gone with its level; or, with the level still up, past the status
            // (thrown over the walls to the kill floor): another in its place.
            const KernelServerEntityCreateInfo again = target.as_made();
            const bool level_stands = manager_at_(target.home.x) != nullptr;
            it = targets_.erase(it);
            std::uint32_t made = 0;
            if (level_stands && Kernel_ServerCreateEntity(kernel_, &again, &made)) note_spawned(made);
            continue;
        }
        ++it;
        if (state.hp == 0u) continue;
        const TrainingTargetConfig& rule = template_of(state)->training_target;
        // The status holds the last 1%, rounded up.
        const bool worn = static_cast<std::uint32_t>(state.hp) * 100u < state.max_hp + 100u;
        if (lasted(&target.worn_since, worn, rule.restore_ticks)) {
            (void)Kernel_ServerSetEntityHealth(kernel_, net_id, state.max_hp);
            target.worn_since = 0u;
        }
        const bool still = distance(state.position, target.last_position) < kStillMeters;
        target.last_position = state.position;
        if (rule.return_ticks != 0u &&
            lasted(&target.still_since,
                   still && flat_distance(state.position, target.home) > kOffItsPlaceMeters,
                   rule.return_ticks)) {
            const KernelVec3 none{};
            (void)Kernel_ServerSetEntityTransform(kernel_, net_id, &target.home, &target.home_rotation);
            (void)Kernel_ServerSetEntityVelocity(kernel_, net_id, &none);
            target.still_since = 0u;
        }
    }
}

}  // namespace network_example::game_server
