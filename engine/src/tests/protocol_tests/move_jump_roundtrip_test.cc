// Snapshot schema 38: an own player's MoveJump -- the jump it is in, and the
// jump weapon it carries -- survives the wire and costs its 15 bytes only when
// sent. A jump that is no lockout, or one being recovered from, is refused.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "protocol/public/network_packets.h"
#include "sync/public/snapshot.h"
#include "world/public/components.h"

namespace {

namespace ne = network_example;

void require_impl(bool condition, const char* expression, int line) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
    std::abort();
}
#define require(condition) require_impl((condition), #condition, __LINE__)

ne::EntitySnapshot player(bool flying, bool carrying) {
    ne::EntitySnapshot entity;
    entity.net_id = 7u;
    entity.type = ne::EntityType::kActor;
    entity.actor_type = ne::ActorType::kPlayer;
    entity.owner_peer = 1u;
    if (flying) {
        entity.has_impulse_lockout = true;
        entity.impulse_lockout_until_tick = 160u;
        entity.impulse_lockout_armed_tick = 105u;
        entity.in_jump = true;
        entity.jump_flight_weapon_id = 30u;
        entity.flags = ne::kVisualFlagJumping;
    }
    if (carrying) {
        entity.has_jump_weapon = true;
        entity.jump_weapon_id = 31u;
        entity.jump_ammo = 2u;
        entity.jump_reserve_magazines = 65535u;
        entity.jump_refill_tick = 195u;
        entity.jump_next_tick = 135u;
    }
    return entity;
}

std::vector<std::uint8_t> encode(const ne::EntitySnapshot& entity) {
    ne::WorldSnapshot snapshot;
    snapshot.header.server_tick = 120;
    snapshot.entities.push_back(entity);
    return ne::encode_snapshot_packet(snapshot, 1);
}

bool decodes(const ne::EntitySnapshot& entity, ne::EntitySnapshot* out) {
    const std::vector<std::uint8_t> packet = encode(entity);
    ne::WorldSnapshot decoded;
    if (!ne::decode_snapshot_packet(packet.data(), packet.size(), &decoded) ||
        decoded.entities.size() != 1u) {
        return false;
    }
    *out = decoded.entities[0];
    return true;
}

}  // namespace

int main() {
    for (const bool flying : {false, true}) {
        for (const bool carrying : {false, true}) {
            ne::EntitySnapshot out;
            require(decodes(player(flying, carrying), &out));
            require(out.in_jump == flying);
            require(out.has_jump_weapon == carrying);
            require((out.flags & ne::kVisualFlagJumping) != 0u == flying);
            if (flying) require(out.jump_flight_weapon_id == 30u);
            if (carrying) {
                require(out.jump_weapon_id == 31u);
                require(out.jump_ammo == 2u);
                require(out.jump_reserve_magazines == 65535u);
                require(out.jump_refill_tick == 195u);
                require(out.jump_next_tick == 135u);
            }
        }
    }
    require(encode(player(false, true)).size() == encode(player(false, false)).size() + 15u);
    require(ne::estimate_snapshot_entity_size(player(false, true)) ==
            ne::estimate_snapshot_entity_size(player(false, false)) + 15u);

    ne::EntitySnapshot out;
    ne::EntitySnapshot loose = player(true, true);
    loose.has_impulse_lockout = false;
    require(!decodes(loose, &out));
    ne::EntitySnapshot recovering = player(true, true);
    recovering.impulse_lockout_recovering = true;
    require(!decodes(recovering, &out));
    std::puts("move_jump_roundtrip_test passed");
    return 0;
}
