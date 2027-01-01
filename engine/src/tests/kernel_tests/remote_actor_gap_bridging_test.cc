// A snapshot is a send set, and past the budget most actors sit out most of
// them: measured at 80 acting agents, half of every agent's snapshot intervals
// even inside 10 m. The client used to pair the two snapshots around the
// render instant and hold any actor the later one lacked -- then, once neither
// had it, draw it at the newest sample it had received, a full interpolation
// delay ahead -- then snap back to the later snapshot. These pin the
// replacement: each actor is drawn from its own samples.
#include <cstdlib>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "protocol/public/network_packets.h"
#include "simulation/public/simulation.h"
#include "sync/public/snapshot.h"
#include "world/public/components.h"

#define private public
#include "kernel/src/kernel.h"
#undef private

namespace ne = network_example;

namespace {

// Not assert(): -c opt defines NDEBUG and would compile every check out,
// including any call inside one.
void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kEpsilon = 0.001f;
constexpr float kRunSpeed = 3.0f;

ne::EntitySnapshot actor(ne::NetId net_id, float x) {
    ne::EntitySnapshot entity;
    entity.net_id = net_id;
    entity.type = ne::EntityType::kActor;
    entity.actor_type = ne::ActorType::kAgent;
    entity.position = glm::vec3{x, 1.0f, 0.0f};
    // The vertical component is what a grounded controller presses into the
    // floor with; stepping along it would sink the body.
    entity.velocity = glm::vec3{kRunSpeed, -5.0f, 0.0f};
    entity.hp = 100;
    return entity;
}

struct Harness {
    Harness() : engine(make_config()) {}

    static KernelConfig make_config() {
        KernelConfig config{};
        config.mode = KernelMode_Client;
        config.tick.server_tick_rate = 30;
        config.tick.snapshot_rate = 15;
        return config;
    }

    void store(std::uint32_t tick, std::vector<ne::EntitySnapshot> entities) {
        ne::WorldSnapshot snapshot;
        snapshot.header.server_tick = tick;
        snapshot.entities = std::move(entities);
        engine.store_client_snapshot(std::move(snapshot));
    }

    // Same conversion as kernel.cc's tick_time_us.
    std::uint64_t time_us(double tick) const {
        return static_cast<std::uint64_t>(
            tick * static_cast<double>(engine.tick_loop_.fixed_delta_seconds()) *
            1000000.0);
    }

    ne::WorldSnapshot at(double tick) const {
        ne::WorldSnapshot out;
        const bool built =
            engine.build_interpolated_snapshot_for_server_time(time_us(tick), &out);
        require(built);
        return out;
    }

    ne::KernelEngine engine;
};

const ne::EntitySnapshot* find(const ne::WorldSnapshot& snapshot, ne::NetId net_id) {
    for (const ne::EntitySnapshot& entity : snapshot.entities) {
        if (entity.net_id == net_id) {
            return &entity;
        }
    }
    return nullptr;
}

float x_at(const ne::WorldSnapshot& snapshot, ne::NetId net_id) {
    const ne::EntitySnapshot* entity = find(snapshot, net_id);
    require(entity != nullptr);
    return entity->position.x;
}

bool near(float lhs, float rhs) {
    return std::fabs(lhs - rhs) < kEpsilon;
}

float seconds(double ticks) {
    return static_cast<float>(ticks / 30.0);
}

// Seen at 100 and 106, skipped at 102 and 104. Between the two it is drawn on
// the line joining them, not held at 100.
void a_skipped_actor_is_interpolated_across_the_gap() {
    Harness h;
    const float at_106 = kRunSpeed * seconds(6);
    h.store(100, {actor(10, 0.0f)});
    h.store(102, {});
    h.store(104, {});
    h.store(106, {actor(10, at_106)});
    h.store(108, {});

    const float x = x_at(h.at(102), 10);
    std::printf("gap bridged: x=%.4f expected=%.4f\n", x, at_106 / 3.0f);
    require(near(x, at_106 / 3.0f));
    // Neither 104 nor 106 bracket it as a pair either -- it used to leave the
    // interpolated snapshot altogether here.
    require(near(x_at(h.at(105), 10), at_106 * 5.0f / 6.0f));
}

// No newer sample yet: carried along its last horizontal velocity, never along
// the vertical one, and only up to the cap.
void a_starved_actor_is_extrapolated_horizontally_up_to_the_cap() {
    Harness h;
    h.store(100, {actor(11, 0.0f)});
    h.store(102, {});
    h.store(104, {});
    h.store(106, {});
    h.store(108, {});

    const ne::WorldSnapshot mid = h.at(104);
    const ne::EntitySnapshot* entity = find(mid, 11);
    require(entity != nullptr);
    std::printf("extrapolated: x=%.4f y=%.4f\n", entity->position.x, entity->position.y);
    require(near(entity->position.x, kRunSpeed * seconds(4)));
    require(near(entity->position.y, 1.0f));

    // Eight ticks is 0.267 s, past the quarter-second cap. 108 is also the
    // newest snapshot, the early-return path.
    require(near(x_at(h.at(108), 11), kRunSpeed * 0.25f));
}

// Flags, hp and the action timeline switch no earlier than they always have:
// the last interval before the sample that carries them.
void discrete_state_waits_for_the_last_interval() {
    Harness h;
    ne::EntitySnapshot hurt = actor(12, kRunSpeed * seconds(8));
    hurt.hp = 40;
    h.store(100, {actor(12, 0.0f)});
    h.store(102, {});
    h.store(104, {});
    h.store(106, {});
    h.store(108, {hurt});

    const ne::WorldSnapshot early_snapshot = h.at(105);
    const ne::EntitySnapshot* early = find(early_snapshot, 12);
    require(early != nullptr);
    require(early->hp == 100);
    require(near(early->position.x, kRunSpeed * seconds(5)));
    const ne::WorldSnapshot late_snapshot = h.at(107);
    const ne::EntitySnapshot* late = find(late_snapshot, 12);
    require(late != nullptr);
    require(late->hp == 40);
}

// A dead actor stays where it fell, and a revive is placed rather than walked.
void the_dead_are_neither_extrapolated_nor_slid_out_of_the_corpse() {
    Harness h;
    ne::EntitySnapshot corpse = actor(13, 0.0f);
    corpse.flags |= ne::kVisualFlagDead;
    h.store(100, {corpse});
    h.store(102, {});
    h.store(104, {});
    h.store(106, {});
    h.store(108, {actor(13, 5.0f)});

    const ne::WorldSnapshot held_snapshot = h.at(104);
    const ne::EntitySnapshot* held = find(held_snapshot, 13);
    require(held != nullptr);
    require(near(held->position.x, 0.0f));
    require((held->flags & ne::kVisualFlagDead) != 0u);
    const ne::WorldSnapshot revived_snapshot = h.at(107);
    const ne::EntitySnapshot* revived = find(revived_snapshot, 13);
    require(revived != nullptr);
    require(near(revived->position.x, 5.0f));
    require((revived->flags & ne::kVisualFlagDead) == 0u);
}

// Scope: a prop keeps the pairwise hold. Its moves are pickups and placements,
// which interpolating across a gap would draw as a slide.
void a_prop_keeps_the_pairwise_result() {
    Harness h;
    ne::EntitySnapshot prop = actor(20, 0.0f);
    prop.type = ne::EntityType::kProp;
    prop.actor_type = ne::ActorType::kUnknown;
    ne::EntitySnapshot moved = prop;
    moved.position.x = 5.0f;
    h.store(100, {prop});
    h.store(102, {});
    h.store(104, {moved});

    require(near(x_at(h.at(101), 20), 0.0f));
}

// ---------------------------------------------------------------------------
// Knockback anchors: a struck actor is drawn along the flight the server
// announced, not on a chord between whatever samples the send set spared.
// ---------------------------------------------------------------------------

constexpr float kGravity = -9.81f;
constexpr float kTickSeconds = 1.0f / 30.0f;
const glm::vec3 kLaunchOrigin{0.2f, 0.1f, 0.0f};
const glm::vec3 kLaunchVelocity{8.0f, 6.0f, 0.0f};

void announce_knockback(Harness* h, ne::NetId net_id, std::uint32_t tick) {
    ne::ActorImpulseBatchPacket packet;
    packet.server_tick = tick;
    ne::ActorImpulseRecord record;
    record.net_id = net_id;
    record.position = kLaunchOrigin;
    record.velocity = kLaunchVelocity;
    record.gravity_y = kGravity;
    record.floor_y = 0.0f;
    record.lockout_ticks = 300;
    packet.records.push_back(record);
    h->engine.handle_client_actor_impulse_batch(packet);
}

glm::vec3 flight(double ticks_after_anchor) {
    glm::vec3 at = ne::knockback_flight_position_at(
        kLaunchOrigin,
        kLaunchVelocity,
        kGravity,
        kTickSeconds,
        static_cast<float>(ticks_after_anchor) * kTickSeconds);
    at.y = std::max(at.y, 0.0f);
    return at;
}

bool near_vec(const glm::vec3& lhs, const glm::vec3& rhs) {
    return near(lhs.x, rhs.x) && near(lhs.y, rhs.y) && near(lhs.z, rhs.z);
}

// Struck at 102, and the send set skips it for the rest of the flight. Without
// the anchor the chord from its last walking sample would be all there is.
void a_struck_actor_follows_the_announced_flight() {
    Harness h;
    ne::EntitySnapshot walking = actor(30, 0.0f);
    walking.position.y = 0.0f;
    walking.velocity = glm::vec3{1.0f, 0.0f, 0.0f};
    h.store(100, {walking});
    for (std::uint32_t tick = 102; tick <= 140; tick += 2) {
        h.store(tick, {});
    }
    announce_knockback(&h, 30, 102);
    const ne::RemoteKnockbackAnchor& anchor = h.engine.client_knockback_anchors_.at(30);
    const std::uint32_t landing = anchor.end_tick;
    require(landing > 102u && landing < 140u);

    const ne::WorldSnapshot mid_snapshot = h.at(105);
    const ne::EntitySnapshot* mid = find(mid_snapshot, 30);
    require(mid != nullptr);
    std::printf(
        "flight: x=%.4f y=%.4f expected x=%.4f y=%.4f\n",
        mid->position.x, mid->position.y, flight(3).x, flight(3).y);
    require(near_vec(mid->position, flight(3)));
    require(mid->velocity.y < kLaunchVelocity.y);

    // Down, and held where it came down until a sample says otherwise --
    // not carried on at 8 m/s past where its controller took over.
    const glm::vec3 landed = flight(landing - 102u);
    require(near(landed.y, 0.0f));
    const ne::WorldSnapshot after_snapshot = h.at(landing + 4.0);
    const ne::EntitySnapshot* after = find(after_snapshot, 30);
    require(after != nullptr);
    require(near_vec(after->position, landed));

    // Before the anchor tick it is still the walking actor.
    require(near(x_at(h.at(101), 30), 1.0f / 30.0f));
}

// A later sample inside the flight disagrees -- it hit something the replay
// cannot know about. The drawn position is bent toward it, not snapped.
void an_in_flight_sample_is_bent_toward_not_snapped_to() {
    Harness h;
    h.store(100, {actor(31, 0.0f)});
    h.store(102, {});
    h.store(104, {});
    ne::EntitySnapshot blocked = actor(31, 0.0f);
    blocked.position = flight(4) - glm::vec3{0.3f, 0.0f, 0.0f};
    blocked.velocity = glm::vec3{0.0f, 2.0f, 0.0f};
    h.store(106, {blocked});
    h.store(108, {});
    announce_knockback(&h, 31, 102);

    const glm::vec3 halfway = flight(2) - glm::vec3{0.15f, 0.0f, 0.0f};
    const ne::WorldSnapshot bent_snapshot = h.at(104);
    const ne::EntitySnapshot* bent = find(bent_snapshot, 31);
    require(bent != nullptr);
    require(near_vec(bent->position, halfway));
}

// The local player predicts its own knockback from its owner lockout block;
// an anchor for it is ignored.
void the_local_player_is_not_anchored() {
    Harness h;
    h.engine.local_player_net_id_ = 32;
    announce_knockback(&h, 32, 102);
    require(!h.engine.client_knockback_anchors_.contains(32));
}

// ---------------------------------------------------------------------------
// Leap anchors. A leap is floored at the ground it lands on, which may be
// above where it took off, and that floor applies only on the way down.
// ---------------------------------------------------------------------------

constexpr float kLedgeY = 2.8f;
const glm::vec3 kLeapVelocity{0.0f, 9.8f, 0.0f};

void announce_leap(Harness* h, ne::NetId net_id, std::uint32_t tick) {
    ne::ActorImpulseBatchPacket packet;
    packet.server_tick = tick;
    ne::ActorImpulseRecord record;
    record.net_id = net_id;
    record.position = glm::vec3{0.0f, 0.3f, 0.0f};
    record.velocity = kLeapVelocity;
    record.gravity_y = kGravity;
    record.floor_y = kLedgeY;
    // Solved to land 60 ticks (2 s) later.
    record.lockout_ticks = 60;
    record.flags = ne::kActorImpulseFlagLeap;
    packet.records.push_back(record);
    h->engine.handle_client_actor_impulse_batch(packet);
}

ne::EntitySnapshot standing(ne::NetId net_id) {
    ne::EntitySnapshot entity = actor(net_id, 0.0f);
    entity.position = glm::vec3{0.0f, 0.0f, 0.0f};
    entity.velocity = glm::vec3{0.0f};
    entity.flags = ne::kVisualFlagGrounded;
    return entity;
}

float y_at(const ne::WorldSnapshot& snapshot, ne::NetId net_id) {
    const ne::EntitySnapshot* entity = find(snapshot, net_id);
    require(entity != nullptr);
    return entity->position.y;
}

// issue_20261211_210213: the authority ends a leap early -- the arc is cut
// short and it comes back down where it took off, a few ticks in -- and the
// samples after that say so: grounded, still, no Leaping flag. The anchor
// still claims the planned 60-tick flight. Replayed from each of those
// samples with gravity it heads down at once, and the ledge floor put it
// 2.8 m up at the start of every snapshot interval, eased back down by the
// next: a gingerbread bouncing in place for two seconds.
void a_leap_the_authority_ended_is_not_replayed() {
    Harness h;
    h.store(100, {standing(40)});
    ne::EntitySnapshot rising = standing(40);
    rising.position.y = 0.3f;
    rising.velocity = kLeapVelocity;
    rising.flags = ne::kVisualFlagLeaping | ne::kVisualFlagFalling;
    h.store(102, {rising});
    for (std::uint32_t tick = 104; tick <= 140; tick += 2) {
        h.store(tick, {standing(40)});
    }
    announce_leap(&h, 40, 102);

    for (double tick = 104.0; tick < 140.0; tick += 0.5) {
        const float y = y_at(h.at(tick), 40);
        if (std::fabs(y) > kEpsilon) {
            std::printf("ended leap: tick=%.1f y=%.4f expected 0\n", tick, y);
        }
        require(near(y, 0.0f));
    }
}

// A leap still under way keeps its replay: a newest sample that is still
// leaping is carried on along the flight, and floored at the ledge once it
// is coming down to it.
void a_leap_still_under_way_is_replayed_to_the_ledge() {
    Harness h;
    h.store(100, {standing(41)});
    ne::EntitySnapshot rising = standing(41);
    rising.position.y = 0.3f;
    rising.velocity = kLeapVelocity;
    rising.flags = ne::kVisualFlagLeaping | ne::kVisualFlagFalling;
    h.store(102, {rising});
    ne::EntitySnapshot descending = rising;
    descending.position.y = kLedgeY + 0.05f;
    descending.velocity = glm::vec3{0.0f, -5.0f, 0.0f};
    h.store(104, {descending});
    announce_leap(&h, 41, 102);

    // No newer sample: from 104 along the flight, which drops it below the
    // ledge within a tick -- and the floor holds it there.
    const float y = y_at(h.at(107.0), 41);
    std::printf("leap under way: y=%.4f expected %.4f\n", y, kLedgeY);
    require(near(y, kLedgeY));
}

// A leap whose fall is timed apart is drawn through both parts, from its anchor
// and from a sample on either side of the turn alike.
void a_timed_fall_is_replayed_past_the_turn() {
    constexpr std::uint32_t kAnchorTick = 102;
    constexpr std::uint32_t kLockout = 75;
    constexpr std::uint32_t kFall = 15;
    constexpr float kTickSeconds = 1.0f / 30.0f;
    constexpr float kRiseGravity = -3.9f;
    constexpr float kFallGravity = -65.0f;
    const glm::vec3 origin{0.0f, 0.26f, 0.0f};
    const glm::vec3 launch{
        0.0f, -kRiseGravity * static_cast<float>(kLockout - kFall) * kTickSeconds, 0.0f};
    const float turn = static_cast<float>(kLockout - kFall) * kTickSeconds;
    const auto in_flight = [&](std::uint32_t tick) {
        const float elapsed = static_cast<float>(tick - kAnchorTick) * kTickSeconds;
        ne::EntitySnapshot entity = standing(42);
        entity.position = ne::turned_flight_position_at(
            origin, launch, kRiseGravity, kFallGravity, turn, kTickSeconds, elapsed);
        entity.velocity = ne::turned_flight_velocity_at(
            launch, kRiseGravity, kFallGravity, turn, elapsed);
        entity.flags = ne::kVisualFlagLeaping | ne::kVisualFlagFalling;
        return entity;
    };
    // The newest sample: the anchor's own tick, late in the rise, in the fall.
    for (const std::uint32_t newest : {102u, 158u, 166u}) {
        Harness h;
        h.store(100, {standing(42)});
        h.store(newest, {in_flight(newest)});
        ne::ActorImpulseBatchPacket packet;
        packet.server_tick = kAnchorTick;
        ne::ActorImpulseRecord record;
        record.net_id = 42;
        record.position = origin;
        record.velocity = launch;
        record.gravity_y = kRiseGravity;
        record.floor_y = 0.0f;
        record.lockout_ticks = kLockout;
        record.flags = ne::kActorImpulseFlagLeap | ne::kActorImpulseFlagTimedFall;
        record.fall_gravity_y = kFallGravity;
        record.fall_ticks = kFall;
        packet.records.push_back(record);
        h.engine.handle_client_actor_impulse_batch(packet);
        for (const std::uint32_t tick : {newest + 2u, 170u, 174u}) {
            const float y = y_at(h.at(static_cast<double>(tick)), 42);
            const float expected = in_flight(tick).position.y;
            std::printf("timed fall: newest %u tick %u y=%.4f expected %.4f\n",
                        newest, tick, y, expected);
            require(std::fabs(y - expected) < 0.01f);
        }
    }
}

// A knockback's anchor ends where its flight comes back down to the floor it
// was struck on. The authority ends it wherever it lands -- on a ledge above
// that floor, long before -- and the sample after says so: grounded, no
// KnockedBack. With no newer sample yet, replaying it from that sample under
// gravity sank the actor through the ledge toward the old floor.
void a_knockback_that_landed_early_is_not_replayed() {
    Harness h;
    ne::EntitySnapshot walking = actor(42, 0.0f);
    walking.position.y = 0.0f;
    walking.velocity = glm::vec3{1.0f, 0.0f, 0.0f};
    h.store(100, {walking});
    h.store(102, {});
    h.store(104, {});
    ne::EntitySnapshot on_ledge = standing(42);
    on_ledge.position = glm::vec3{1.0f, 1.5f, 0.0f};
    h.store(106, {on_ledge});
    for (std::uint32_t tick = 108; tick <= 120; tick += 2) {
        h.store(tick, {});
    }
    announce_knockback(&h, 42, 102);
    require(h.engine.client_knockback_anchors_.at(42).end_tick > 124u);

    const float y = y_at(h.at(120.0), 42);
    std::printf("landed knockback: y=%.4f expected 1.5\n", y);
    require(near(y, 1.5f));
}

// Still in the flight, but below the floor it was struck on: stopped by a
// ceiling, it came down early and past an edge. The floor is no reason to
// draw it above where the authority has it.
void a_knockback_below_its_floor_is_not_lifted() {
    Harness h;
    h.store(100, {actor(43, 0.0f)});
    h.store(102, {});
    ne::EntitySnapshot falling = actor(43, 0.0f);
    falling.position = glm::vec3{1.0f, -1.0f, 0.0f};
    falling.velocity = glm::vec3{3.0f, -4.0f, 0.0f};
    falling.flags = ne::kVisualFlagKnockedBack | ne::kVisualFlagFalling;
    h.store(104, {falling});
    for (std::uint32_t tick = 106; tick <= 110; tick += 2) {
        h.store(tick, {});
    }
    announce_knockback(&h, 43, 102);

    const float y = y_at(h.at(105.0), 43);
    std::printf("knockback below floor: y=%.4f expected below -1\n", y);
    require(y < -1.0f);
}

// A hover struck: its anchor has no gravity, and its floor is the height it
// was struck at. The authority's hover keeps its clearance over whatever is
// beneath, so knocked out over lower ground it sinks below that height, at
// its vertical speed, still inside the flight. Every such sample was lifted
// back to the struck height and eased down to the next: the same sawtooth
// as the leap's.
void announce_hover_knockback(Harness* h, ne::NetId net_id, std::uint32_t tick) {
    ne::ActorImpulseBatchPacket packet;
    packet.server_tick = tick;
    ne::ActorImpulseRecord record;
    record.net_id = net_id;
    record.position = glm::vec3{0.0f, 2.0f, 0.0f};
    record.velocity = glm::vec3{6.0f, 0.0f, 0.0f};
    record.gravity_y = 0.0f;
    record.floor_y = 2.0f;
    record.lockout_ticks = 30;
    packet.records.push_back(record);
    h->engine.handle_client_actor_impulse_batch(packet);
}

ne::EntitySnapshot hovering_at(ne::NetId net_id, float x, float y, float vy) {
    ne::EntitySnapshot entity = actor(net_id, x);
    entity.position = glm::vec3{x, y, 0.0f};
    entity.velocity = glm::vec3{6.0f, vy, 0.0f};
    entity.flags = ne::kVisualFlagHovering | ne::kVisualFlagKnockedBack |
        ne::kVisualFlagMoving;
    return entity;
}

void a_struck_hover_over_lower_ground_is_not_lifted() {
    Harness h;
    h.store(100, {hovering_at(44, 0.0f, 2.0f, 0.0f)});
    // Sinking 3 m/s toward the clearance over ground 2 m lower.
    for (std::uint32_t tick = 102; tick <= 124; tick += 2) {
        const float t = static_cast<float>(tick - 102u) / 30.0f;
        h.store(tick, {hovering_at(44, 6.0f * t, 1.9f - 3.0f * t, -3.0f)});
    }
    announce_hover_knockback(&h, 44, 102);

    float previous = 10.0f;
    for (double tick = 104.0; tick <= 120.0; tick += 0.25) {
        const float y = y_at(h.at(tick), 44);
        // Never back up: the authority only ever sinks here.
        if (y > previous + kEpsilon) {
            std::printf("struck hover: tick=%.2f y=%.4f rose from %.4f\n",
                tick, y, previous);
        }
        require(y <= previous + kEpsilon);
        previous = y;
    }
}

// The hover ran out inside the flight: it fell, landed, and the lockout let
// go on landing. Grounded without KnockedBack releases the anchor here too,
// though a weightless one would otherwise have held it level.
void a_struck_hover_that_fell_and_landed_is_released() {
    Harness h;
    h.store(100, {hovering_at(45, 0.0f, 2.0f, 0.0f)});
    h.store(102, {hovering_at(45, 0.0f, 2.0f, 0.0f)});
    ne::EntitySnapshot landed = standing(45);
    landed.position = glm::vec3{1.0f, 0.5f, 0.0f};
    h.store(106, {landed});
    for (std::uint32_t tick = 108; tick <= 120; tick += 2) {
        h.store(tick, {});
    }
    announce_hover_knockback(&h, 45, 102);

    const float y = y_at(h.at(116.0), 45);
    std::printf("landed hover: y=%.4f expected 0.5\n", y);
    require(near(y, 0.5f));
}

// A suspension's rise: a weightless anchor floored at where the bubble took
// it, running to the status's end tick. Two ways the authority's bubble ends
// up somewhere else than that anchor says.
constexpr float kRiseSpeed = 1.5f;

void announce_rise(Harness* h, ne::NetId net_id, std::uint32_t tick) {
    ne::ActorImpulseBatchPacket packet;
    packet.server_tick = tick;
    ne::ActorImpulseRecord record;
    record.net_id = net_id;
    record.position = glm::vec3{0.0f, 0.0f, 0.0f};
    record.velocity = glm::vec3{0.0f, kRiseSpeed, 0.0f};
    record.gravity_y = 0.0f;
    record.floor_y = 0.0f;
    record.lockout_ticks = 90;
    packet.records.push_back(record);
    h->engine.handle_client_actor_impulse_batch(packet);
}

ne::EntitySnapshot suspended_at(ne::NetId net_id, float y, float vy) {
    ne::EntitySnapshot entity = actor(net_id, 0.0f);
    entity.position = glm::vec3{0.0f, y, 0.0f};
    entity.velocity = glm::vec3{0.0f, vy, 0.0f};
    entity.flags = ne::kVisualFlagSuspended;
    return entity;
}

// Something overhead stops the rise at 0.5 m. The authority replicates what
// the move made good -- zero -- so the replay holds under the ceiling rather
// than rising into it and being pulled back each interval.
void a_rise_stopped_by_a_ceiling_holds_under_it() {
    Harness h;
    h.store(100, {standing(46)});
    h.store(102, {suspended_at(46, 0.05f, kRiseSpeed)});
    h.store(104, {suspended_at(46, 0.15f, kRiseSpeed)});
    for (std::uint32_t tick = 106; tick <= 130; tick += 2) {
        const float y = std::min(0.5f, 0.05f + kRiseSpeed * (tick - 102u) / 30.0f);
        h.store(tick, {suspended_at(46, y, y < 0.5f ? kRiseSpeed : 0.0f)});
    }
    announce_rise(&h, 46, 102);

    for (double tick = 116.0; tick <= 130.0; tick += 0.25) {
        const float y = y_at(h.at(tick), 46);
        if (!near(y, 0.5f)) {
            std::printf("ceiling: tick=%.2f y=%.4f expected 0.5\n", tick, y);
        }
        require(near(y, 0.5f));
    }
}

// Popped early: the authority arms the drop on the tick the status goes, and
// its anchor replaces the rise's. Drawn falling from there and, once a
// sample has it standing, where it stands -- not carried on up.
void a_bubble_popped_early_drops_and_lands() {
    Harness h;
    h.store(100, {standing(47)});
    h.store(102, {suspended_at(47, 0.05f, kRiseSpeed)});
    h.store(104, {suspended_at(47, 0.15f, kRiseSpeed)});
    h.store(106, {suspended_at(47, 0.25f, kRiseSpeed)});
    announce_rise(&h, 47, 102);

    // Popped at 106 at 0.25 m: straight down onto the floor at 0.
    ne::ActorImpulseBatchPacket drop;
    drop.server_tick = 106;
    ne::ActorImpulseRecord record;
    record.net_id = 47;
    record.position = glm::vec3{0.0f, 0.25f, 0.0f};
    record.gravity_y = kGravity;
    record.floor_y = 0.0f;
    record.lockout_ticks = 40;
    drop.records.push_back(record);
    h.engine.handle_client_actor_impulse_batch(drop);
    ne::EntitySnapshot falling = actor(47, 0.0f);
    falling.position = glm::vec3{0.0f, 0.2f, 0.0f};
    falling.velocity = glm::vec3{0.0f, -1.3f, 0.0f};
    falling.flags = ne::kVisualFlagFalling;
    h.store(108, {falling});
    h.store(110, {standing(47)});
    for (std::uint32_t tick = 112; tick <= 130; tick += 2) {
        h.store(tick, {});
    }

    float previous = 10.0f;
    for (double tick = 106.0; tick <= 130.0; tick += 0.25) {
        const float y = y_at(h.at(tick), 47);
        if (y > previous + kEpsilon) {
            std::printf("popped: tick=%.2f y=%.4f rose from %.4f\n",
                tick, y, previous);
        }
        require(y <= previous + kEpsilon);
        previous = y;
    }
    require(near(y_at(h.at(126.0), 47), 0.0f));
}

// A pull is a knockback whose floor is where the target stood, but whose
// flight is solved to land somewhere else: on a ledge above, or below.
// Samples are drawn from the same replay the anchor uses, so the drawn path
// and the authority's agree but for what the samples' spacing hides.
constexpr std::uint32_t kPullTick = 102;
constexpr std::uint32_t kPullAirtime = 30;

glm::vec3 pull_launch(const glm::vec3& from, const glm::vec3& to) {
    const float t = static_cast<float>(kPullAirtime) * kTickSeconds;
    return glm::vec3{
        (to.x - from.x) / t,
        (to.y - from.y - 0.5f * kGravity * t * t) / t,
        (to.z - from.z) / t};
}

// Stores the authority's samples for a pull from `from` that lands at
// `landing_y`, then grounded there; returns the tick it landed on.
std::uint32_t store_pull(Harness* h, ne::NetId net_id, const glm::vec3& from,
                         const glm::vec3& to, std::uint32_t last_sample_tick) {
    const glm::vec3 launch = pull_launch(from, to);
    ne::ActorImpulseBatchPacket packet;
    packet.server_tick = kPullTick;
    ne::ActorImpulseRecord record;
    record.net_id = net_id;
    record.position = from;
    record.velocity = launch;
    record.gravity_y = kGravity;
    record.floor_y = from.y;
    record.lockout_ticks = kPullAirtime + 2u;
    packet.records.push_back(record);

    ne::EntitySnapshot before = standing(net_id);
    before.position = from;
    h->store(100, {before});
    std::uint32_t landed_tick = 0;
    glm::vec3 landed_at = to;
    for (std::uint32_t tick = kPullTick; tick <= 160; tick += 2) {
        const float elapsed = static_cast<float>(tick - kPullTick) * kTickSeconds;
        glm::vec3 at = ne::knockback_flight_position_at(
            from, launch, kGravity, kTickSeconds, elapsed);
        const glm::vec3 velocity = ne::knockback_flight_velocity_at(
            launch, kGravity, elapsed);
        ne::EntitySnapshot sample = actor(net_id, 0.0f);
        if (landed_tick == 0u && velocity.y < 0.0f && at.y <= to.y) {
            landed_tick = tick;
            landed_at = glm::vec3{at.x, to.y, at.z};
        }
        if (landed_tick != 0u) {
            sample = standing(net_id);
            sample.position = landed_at;
        } else {
            sample.position = at;
            sample.velocity = velocity;
            sample.flags = ne::kVisualFlagKnockedBack | ne::kVisualFlagFalling;
        }
        if (tick <= last_sample_tick) {
            h->store(tick, {sample});
        } else {
            h->store(tick, {});
        }
    }
    h->engine.handle_client_actor_impulse_batch(packet);
    require(landed_tick != 0u);
    return landed_tick;
}

// Pulled up onto a ledge 2 m above. Once landed it stays on the ledge -- no
// sinking through it -- even when the sample after the landing is the last
// one for a while.
void a_pull_up_onto_a_ledge_stays_on_it() {
    Harness h;
    const glm::vec3 from{0.0f, 0.0f, 0.0f};
    const glm::vec3 to{6.0f, 2.0f, 0.0f};
    // The landing sample is the last for a while: the send set starves it.
    const std::uint32_t landed = store_pull(&h, 48, from, to, kPullTick + kPullAirtime);
    for (double tick = landed; tick <= 158.0; tick += 0.25) {
        const float y = y_at(h.at(tick), 48);
        if (!near(y, 2.0f)) {
            std::printf("pull up: tick=%.2f (landed %u) y=%.4f expected 2\n",
                tick, landed, y);
        }
        require(near(y, 2.0f));
    }
}

// Pulled down off a ledge onto ground 2 m below. Its floor is the ledge it
// stood on, which the flight passes on the way down: it must keep going, not
// be held at the ledge's height, and come to rest on the ground.
void a_pull_down_off_a_ledge_is_not_held_at_it() {
    Harness h;
    const glm::vec3 from{0.0f, 2.0f, 0.0f};
    const glm::vec3 to{6.0f, 0.0f, 0.0f};
    const std::uint32_t landed = store_pull(&h, 49, from, to, 160);
    const glm::vec3 launch = pull_launch(from, to);
    float worst = 0.0f;
    // Up to the last interval before it lands: across that one the drawn
    // path is the chord to the landing sample, a few centimetres off the
    // curve, and the ground is checked below.
    for (double tick = kPullTick; tick < landed - 2.0; tick += 0.25) {
        const float elapsed = static_cast<float>(tick - kPullTick) * kTickSeconds;
        const float truth = ne::knockback_flight_position_at(
            from, launch, kGravity, kTickSeconds, elapsed).y;
        worst = std::max(worst, std::fabs(y_at(h.at(tick), 49) - truth));
    }
    std::printf("pull down: worst |drawn - flight| = %.4f m\n", worst);
    require(worst < 0.05f);
    require(near(y_at(h.at(landed + 6.0), 49), 0.0f));
}

// Moved mid-knockback. A blink keeps its lockouts on the authority, which
// carries the flight on from where it arrived; only a teleport the client is
// told about drops the anchor. Both are drawn where the authority has them.
const glm::vec3 kArrival{50.0f, -5.0f, 0.0f};

void store_struck_then_moved(Harness* h, ne::NetId net_id) {
    ne::EntitySnapshot walking = actor(net_id, 0.0f);
    walking.position.y = 0.0f;
    walking.velocity = glm::vec3{1.0f, 0.0f, 0.0f};
    h->store(100, {walking});
    h->store(102, {});
    ne::EntitySnapshot flying = actor(net_id, 0.0f);
    flying.position = flight(2);
    flying.velocity = kLaunchVelocity + glm::vec3{0.0f, kGravity * 2.0f * kTickSeconds, 0.0f};
    flying.flags = ne::kVisualFlagKnockedBack | ne::kVisualFlagFalling;
    h->store(104, {flying});
    ne::EntitySnapshot arrived = actor(net_id, 0.0f);
    arrived.position = kArrival;
    arrived.velocity = glm::vec3{0.0f};
    arrived.flags = ne::kVisualFlagKnockedBack | ne::kVisualFlagFalling;
    h->store(106, {arrived});
    for (std::uint32_t tick = 108; tick <= 120; tick += 2) {
        h->store(tick, {});
    }
}

// A blink or a portal: the client is told, drops the anchor, and draws it at
// the arrival -- not on the old flight, and not lifted to the old floor.
void a_teleport_mid_knockback_is_drawn_at_the_arrival() {
    Harness h;
    store_struck_then_moved(&h, 50);
    announce_knockback(&h, 50, 102);
    ne::ActorTeleportBatchPacket teleport;
    teleport.server_tick = 106;
    teleport.records.push_back(ne::ActorTeleportRecord{50u, 0u, 0u});
    h.engine.handle_client_actor_teleport_batch(teleport);
    require(!h.engine.client_knockback_anchors_.contains(50));

    for (double tick = 106.0; tick <= 116.0; tick += 0.5) {
        const ne::WorldSnapshot snapshot = h.at(tick);
        const ne::EntitySnapshot* entity = find(snapshot, 50);
        require(entity != nullptr);
        if (!near_vec(entity->position, kArrival)) {
            std::printf("teleported: tick=%.1f at (%.3f, %.3f)\n",
                tick, entity->position.x, entity->position.y);
        }
        require(near_vec(entity->position, kArrival));
    }
}

// Kernel_ServerSetEntityTransform -- a respawn, the camp's return -- tells the
// client nothing, so the anchor stays. Set down 5 m below the floor it was
// struck on, still in its flight, it falls on from there; it is not lifted
// back to that floor every interval.
void a_moved_mid_knockback_below_its_floor_is_not_lifted() {
    Harness h;
    store_struck_then_moved(&h, 51);
    announce_knockback(&h, 51, 102);

    for (double tick = 106.5; tick <= 116.0; tick += 0.5) {
        const float y = y_at(h.at(tick), 51);
        if (y > kArrival.y + kEpsilon) {
            std::printf("moved: tick=%.1f y=%.4f, above the arrival %.1f\n",
                tick, y, kArrival.y);
        }
        require(y <= kArrival.y + kEpsilon);
    }
}

}  // namespace

int main() {
    a_skipped_actor_is_interpolated_across_the_gap();
    a_starved_actor_is_extrapolated_horizontally_up_to_the_cap();
    discrete_state_waits_for_the_last_interval();
    the_dead_are_neither_extrapolated_nor_slid_out_of_the_corpse();
    a_prop_keeps_the_pairwise_result();
    a_struck_actor_follows_the_announced_flight();
    an_in_flight_sample_is_bent_toward_not_snapped_to();
    the_local_player_is_not_anchored();
    a_leap_the_authority_ended_is_not_replayed();
    a_leap_still_under_way_is_replayed_to_the_ledge();
    a_timed_fall_is_replayed_past_the_turn();
    a_knockback_that_landed_early_is_not_replayed();
    a_knockback_below_its_floor_is_not_lifted();
    a_struck_hover_over_lower_ground_is_not_lifted();
    a_struck_hover_that_fell_and_landed_is_released();
    a_rise_stopped_by_a_ceiling_holds_under_it();
    a_bubble_popped_early_drops_and_lands();
    a_pull_up_onto_a_ledge_stays_on_it();
    a_pull_down_off_a_ledge_is_not_held_at_it();
    a_teleport_mid_knockback_is_drawn_at_the_arrival();
    a_moved_mid_knockback_below_its_floor_is_not_lifted();
    std::printf("remote_actor_gap_bridging_test: PASS\n");
    return 0;
}
