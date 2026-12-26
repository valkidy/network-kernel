#include "game_server/src/loadout_director.h"

#include <algorithm>
#include <array>
#include <utility>

#include "game_server/public/game_server_types.h"

namespace network_example::game_server {

namespace {

void write_u8(std::vector<std::uint8_t>* out, std::uint8_t value) {
    out->push_back(value);
}

void write_u16(std::vector<std::uint8_t>* out, std::uint16_t value) {
    out->push_back(static_cast<std::uint8_t>(value & 0xffu));
    out->push_back(static_cast<std::uint8_t>(value >> 8));
}

void write_u32(std::vector<std::uint8_t>* out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out->push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

std::uint32_t read_u32(const std::uint8_t* bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
        (static_cast<std::uint32_t>(bytes[1]) << 8) |
        (static_cast<std::uint32_t>(bytes[2]) << 16) |
        (static_cast<std::uint32_t>(bytes[3]) << 24);
}

void write_entries(
    std::vector<std::uint8_t>* out,
    const std::vector<InventorySlotConfig>& entries) {
    write_u8(out, static_cast<std::uint8_t>(entries.size()));
    for (const InventorySlotConfig& entry : entries) {
        write_u32(out, entry.item_template_id);
        write_u16(out, static_cast<std::uint16_t>(entry.quantity));
    }
}

bool entity_state(
    KernelHandle* kernel,
    std::uint32_t net_id,
    KernelServerEntityState* out_state) {
    *out_state = KernelServerEntityState{};
    out_state->struct_size = sizeof(KernelServerEntityState);
    return net_id != 0u && Kernel_ServerGetEntityState(kernel, net_id, out_state);
}

}  // namespace

LoadoutDirector::LoadoutDirector(
    KernelHandle* kernel,
    const GameServerGameplayConfig& config,
    ApplyLoadout apply)
    : kernel_(kernel), config_(config), apply_(std::move(apply)) {}

void LoadoutDirector::handle_event(const KernelEvent& event) {
    switch (event.type) {
        case KernelEventType_PlayerLeft:
            // A reconnect is a new arrival here (no identity survives the
            // handshake), so it picks again (D6).
            loadouts_.erase(event.net_id);
            inside_.erase(event.net_id);
            return;
        case KernelEventType_EntityDestroyed:
            inside_.erase(event.net_id);
            return;
        case KernelEventType_ShelterChanged:
            // A camp is a building like any other: activating it takes the
            // player inside (ShelterDirector), and a second activation brings
            // it out. The offer goes with going in, never with coming out,
            // and a pick is taken only from inside.
            if (event.code == 0u) {
                inside_.erase(event.net_id);
                return;
            }
            inside_[event.net_id] = event.code;
            if (camp_template(event.code) != nullptr) {
                send_offers(event.peer_id, event.net_id, event.code);
            }
            return;
        default:
            return;
    }
}

void LoadoutDirector::handle_message(const KernelGameMessage& message) {
    if (message.message_type != GAME_SERVER_MESSAGE_LOADOUT_SELECT) {
        return;
    }
    // u32 camp, u8 n, n item picks, u8 m, m weapon picks.
    if (message.payload_size < 6u) {
        reply(message.peer, 0u, GAME_SERVER_LOADOUT_RESULT_MALFORMED, 0u);
        return;
    }
    const std::uint32_t camp = read_u32(message.payload);
    const std::uint32_t pick_count = message.payload[4];
    if (message.payload_size < 6u + pick_count) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_MALFORMED, 0u);
        return;
    }
    const std::uint32_t weapon_pick_count = message.payload[5u + pick_count];
    if (message.payload_size != 6u + pick_count + weapon_pick_count) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_MALFORMED, 0u);
        return;
    }
    const ActorTemplateConfig* camp_config = camp_template(camp);
    if (camp_config == nullptr) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_NOT_A_CAMP, 0u);
        return;
    }
    KernelServerEntityState player_state{};
    KernelServerEntityState camp_state{};
    if (!entity_state(kernel_, message.player_net_id, &player_state) ||
        player_state.hp == 0u) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_DEAD, 0u);
        return;
    }
    if (!entity_state(kernel_, camp, &camp_state)) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_NOT_A_CAMP, 0u);
        return;
    }
    // Only from inside this camp, as a field camp's stock is taken only from
    // inside it.
    const auto inside = inside_.find(message.player_net_id);
    if (inside == inside_.end() || inside->second != camp) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_OUT_OF_RANGE, 0u);
        return;
    }
    const ActorTemplateConfig* player_template =
        find_actor_template(config_, config_.player.actor_template_id);
    if (player_template == nullptr ||
        pick_count > player_template->inventory_slot_capacity) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_TOO_MANY_PICKS, 0u);
        return;
    }
    PlayerLoadout picked;
    picked.items.reserve(pick_count);
    for (std::uint32_t index = 0; index < pick_count; ++index) {
        const std::uint8_t option = message.payload[5u + index];
        if (option >= camp_config->loadout_options.size()) {
            reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_BAD_OPTION, 0u);
            return;
        }
        picked.items.push_back(camp_config->loadout_options[option]);
    }
    // GAME_SERVER_MAX_LOADOUT_WEAPON_PICKS weapons of any kind, one of each: a
    // second pick of the same weapon (or one too many) is refused as a
    // category clash was.
    for (std::uint32_t index = 0; index < weapon_pick_count; ++index) {
        const std::uint8_t option = message.payload[6u + pick_count + index];
        if (option >= camp_config->loadout_weapon_options.size()) {
            reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_BAD_OPTION, 0u);
            return;
        }
        const std::uint32_t item_template_id =
            camp_config->loadout_weapon_options[option].item_template_id;
        const std::uint32_t weapon_id = weapon_id_of(item_template_id);
        bool taken = weapon_id == 0xffffffffu ||
            picked.weapon_items.size() >= GAME_SERVER_MAX_LOADOUT_WEAPON_PICKS;
        for (const std::uint32_t earlier : picked.weapon_items) {
            taken = taken || weapon_id_of(earlier) == weapon_id;
        }
        if (taken) {
            reply(message.peer, camp,
                  GAME_SERVER_LOADOUT_RESULT_CATEGORY_TAKEN, 0u);
            return;
        }
        picked.weapon_items.push_back(item_template_id);
    }
    // No picks at all: back to the player template's default.
    if (picked.items.empty() && picked.weapon_items.empty()) {
        loadouts_.erase(message.player_net_id);
    } else {
        loadouts_[message.player_net_id] = std::move(picked);
    }
    if (!apply_ || !apply_(message.player_net_id)) {
        reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_APPLY_FAILED, 0u);
        return;
    }
    reply(message.peer, camp, GAME_SERVER_LOADOUT_RESULT_APPLIED,
          static_cast<std::uint8_t>(pick_count),
          static_cast<std::uint8_t>(weapon_pick_count));
}

std::uint32_t LoadoutDirector::weapon_id_of(std::uint32_t item_template_id) const {
    for (const ItemTemplateConfig& item : config_.item_templates) {
        if (item.definition.item_template_id == item_template_id &&
            item.definition.is_weapon != 0u) {
            return item.definition.weapon_id;
        }
    }
    return 0xffffffffu;
}

std::uint8_t LoadoutDirector::weapon_category_of(std::uint32_t item_template_id) const {
    for (const ItemTemplateConfig& item : config_.item_templates) {
        if (item.definition.item_template_id == item_template_id &&
            item.definition.is_weapon != 0u) {
            return item.definition.weapon_category;
        }
    }
    return KERNEL_WEAPON_CATEGORY_COUNT;
}

const PlayerLoadout* LoadoutDirector::loadout_of(
    std::uint32_t player) const {
    const auto found = loadouts_.find(player);
    return found == loadouts_.end() ? nullptr : &found->second;
}

bool LoadoutDirector::held_weapon_items(
    std::uint32_t player,
    std::vector<std::uint32_t>* out) const {
    out->clear();
    KernelInventoryContainerView owned[4]{};
    for (KernelInventoryContainerView& view : owned) view.struct_size = sizeof(view);
    const std::uint32_t count =
        Kernel_CopyOwnedInventoryContainers(kernel_, player, owned, 4u);
    for (std::uint32_t index = 0; index < count && index < 4u; ++index) {
        if (owned[index].container_kind != KernelInventoryContainerKind_Weapons) {
            continue;
        }
        KernelItemInstanceView held[KERNEL_MAX_WEAPON_SLOTS]{};
        for (KernelItemInstanceView& view : held) view.struct_size = sizeof(view);
        const std::uint32_t held_count = Kernel_CopyInventorySlots(
            kernel_, owned[index].inventory_container_id, held,
            KERNEL_MAX_WEAPON_SLOTS);
        for (std::uint32_t slot = 0;
             slot < held_count && slot < KERNEL_MAX_WEAPON_SLOTS; ++slot) {
            if (held[slot].item_instance_id != 0u) {
                out->push_back(held[slot].item_template_id);
            }
        }
        return true;
    }
    return false;
}

const ActorTemplateConfig* LoadoutDirector::camp_template(
    std::uint32_t camp_net_id) const {
    KernelServerEntityState state{};
    if (kernel_ == nullptr || !entity_state(kernel_, camp_net_id, &state)) {
        return nullptr;
    }
    for (const EntityTemplateConfig& candidate : config_.entity_templates) {
        if (candidate.actor_template_id == state.entity_template_id) {
            return candidate.loadout_options.empty() ? nullptr : &candidate;
        }
    }
    return nullptr;
}

void LoadoutDirector::send_offers(
    std::uint32_t peer,
    std::uint32_t player,
    std::uint32_t camp) {
    const ActorTemplateConfig* camp_config = camp_template(camp);
    const ActorTemplateConfig* player_template =
        find_actor_template(config_, config_.player.actor_template_id);
    if (camp_config == nullptr || player_template == nullptr) {
        return;
    }
    std::vector<std::uint8_t> body;
    write_u32(&body, camp);
    write_u8(&body, static_cast<std::uint8_t>(
        std::min<std::uint32_t>(player_template->inventory_slot_capacity, 255u)));
    write_entries(&body, camp_config->loadout_options);
    write_u8(&body, static_cast<std::uint8_t>(camp_config->loadout_weapon_options.size()));
    for (const InventorySlotConfig& weapon : camp_config->loadout_weapon_options) {
        write_u32(&body, weapon.item_template_id);
        write_u8(&body, weapon_category_of(weapon.item_template_id));
    }
    const PlayerLoadout* current = loadout_of(player);
    write_entries(&body, current == nullptr ? std::vector<InventorySlotConfig>{} : current->items);
    // The weapons in hand, not the last pick: the template's default before
    // any pick, and a weapon picked up since, are what the player carries in.
    // One that is not a camp option has no row to preselect; a map weapon
    // stays through a pick anyway (D23). Without a weapon container (weapons
    // not items), the last pick.
    std::vector<std::uint32_t> current_weapons;
    if (!held_weapon_items(player, &current_weapons) && current != nullptr) {
        current_weapons = current->weapon_items;
    }
    write_u8(&body, static_cast<std::uint8_t>(current_weapons.size()));
    for (const std::uint32_t weapon : current_weapons) {
        write_u32(&body, weapon);
    }
    Kernel_ServerSendGameMessage(
        kernel_,
        peer,
        GAME_SERVER_MESSAGE_LOADOUT_OFFERS,
        body.data(),
        static_cast<std::uint32_t>(body.size()));
}

void LoadoutDirector::reply(
    std::uint32_t peer,
    std::uint32_t camp,
    std::uint8_t result,
    std::uint8_t pick_count,
    std::uint8_t weapon_pick_count) const {
    std::vector<std::uint8_t> body;
    write_u32(&body, camp);
    write_u8(&body, result);
    write_u8(&body, pick_count);
    write_u8(&body, weapon_pick_count);
    Kernel_ServerSendGameMessage(
        kernel_,
        peer,
        GAME_SERVER_MESSAGE_LOADOUT_RESULT,
        body.data(),
        static_cast<std::uint32_t>(body.size()));
}

}  // namespace network_example::game_server
