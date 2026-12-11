// The world timeline -- remote actors, thrown props, the endings held back for
// them -- used to be drawn at "clock-sync estimate minus the interpolation
// delay", recomputed every frame and clamped to the newest snapshot. A stream
// running late therefore stopped everything at once and jumped it forward when
// the next snapshot came in (measured: a thrown bottle held at 24.0 m, then
// 27.2 m), and an offset correction that moved the estimate back ran the whole
// world backwards. These pin the render clock that replaced it: it runs at real
// time, bends toward its target by a tenth at most, may overrun the newest
// snapshot by a quarter second, and never runs back.
//
// Client-only setup, as in world_timeline_endings_test, but with clock sync:
// the offset is zero, so client time and server time are the same number, and
// snapshots arrive the instant their tick is reached unless a test stalls them.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <algorithm>
#include <array>
#include <functional>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "protocol/public/network_packets.h"
#include "world/public/components.h"

#define private public
#include "kernel/src/kernel.h"
#undef private

namespace ne = network_example;

namespace {

void require_impl(bool condition, const char* expression, int line) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
    std::abort();
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr std::uint32_t kTrajectoryTemplateId = 21;
constexpr std::uint32_t kBlastTemplateId = 22;
constexpr std::uint32_t kBlastColliderTemplateId = 9;
constexpr std::uint32_t kPropTemplateId = 7;
constexpr ne::NetId kBottle = 51;
constexpr ne::NetId kBlast = 70;
constexpr std::uint32_t kThrowTick = 10;
constexpr float kBottleSpeedX = 12.0f;
constexpr std::uint64_t kFrameUs = 16667;
constexpr std::uint64_t kOverrunCapUs = 250000;

struct Client {
    Client() : engine(make_config()) {
        engine.reset_runtime_state(KernelMode_Client);
        engine.local_client_peer_id_ = 2;
        engine.has_client_clock_sync_ = true;
        engine.client_clock_offset_us_ = 0;

        ne::RuntimeProjectileTemplate trajectory{};
        trajectory.projectile_template_id = kTrajectoryTemplateId;
        trajectory.motion_model = ne::ProjectileMotionModel::kParabolic;
        trajectory.sync_mode = ne::ProjectileSyncMode::kLocalPredictedDeterministic;
        trajectory.speed = 24.0f;
        trajectory.gravity = glm::vec3{0.0f, -9.81f, 0.0f};
        engine.catalog_runtime_.projectile_templates.push_back(trajectory);

        ne::RuntimeProjectileTemplate blast{};
        blast.projectile_template_id = kBlastTemplateId;
        blast.collider_template_id = kBlastColliderTemplateId;
        blast.motion_model = ne::ProjectileMotionModel::kLinear;
        blast.sync_mode = ne::ProjectileSyncMode::kServerSnapshotOnly;
        engine.catalog_runtime_.projectile_templates.push_back(blast);

        KernelEntityTemplateDefinition prop_template{};
        prop_template.struct_size = sizeof(prop_template);
        prop_template.entity_template_id = kPropTemplateId;
        prop_template.entity_type = static_cast<std::uint16_t>(ne::EntityType::kProp);
        prop_template.prop.struct_size = sizeof(prop_template.prop);
        prop_template.prop.throw_trajectory_projectile_template_id =
            kTrajectoryTemplateId;
        engine.entity_templates_.push_back(prop_template);
    }

    static KernelConfig make_config() {
        KernelConfig config{};
        config.mode = KernelMode_Client;
        config.tick.server_tick_rate = 30;
        config.tick.snapshot_rate = 15;
        return config;
    }

    float dt() const { return engine.tick_loop_.fixed_delta_seconds(); }
    std::uint64_t tick_us(std::uint32_t tick) const {
        return static_cast<std::uint64_t>(
            static_cast<double>(tick) * static_cast<double>(dt()) * 1000000.0);
    }
    std::uint32_t snapshot_interval() const {
        return engine.tick_loop_.snapshot_interval_ticks();
    }

    // Every snapshot the server has published by `now`, unless stalled.
    void deliver_snapshots() {
        if (stalled) {
            return;
        }
        while (tick_us(next_snapshot_tick) + late_us(next_snapshot_tick) <= now) {
            ne::WorldSnapshot snapshot;
            snapshot.header.server_tick = next_snapshot_tick;
            // Arrival is stamped on the kernel's own clock, the one clock
            // sync is learnt on; here it is the same number as `now`, unless
            // a test runs the two apart on purpose.
            if (kernel_clock_follows_host) {
                engine.client_local_time_us_ = now;
            }
            engine.handle_client_snapshot(snapshot);
            newest_tick = next_snapshot_tick;
            next_snapshot_tick += snapshot_interval();
        }
    }

    void throw_bottle() {
        ne::EntitySpawnPacket spawn{};
        spawn.net_id = kBottle;
        spawn.entity_type = ne::EntityType::kProp;
        spawn.server_tick = kThrowTick;
        spawn.position = glm::vec3{0.0f, 1.0f, 0.0f};
        spawn.entity_template_id = kPropTemplateId;
        spawn.item_template_id = 13;
        spawn.item_instance_id = 1001;
        spawn.world_item_mode = KernelWorldItemMode_InFlight;
        engine.handle_client_spawn(spawn);

        ne::PropStateChangeBatchPacket batch{};
        batch.server_tick = kThrowTick;
        ne::PropStateChangeRecord record{};
        record.net_id = kBottle;
        record.changed_fields = ne::kPropStateChangeMode |
            ne::kPropStateChangeTransform | ne::kPropStateChangeVelocity;
        record.world_mode = KernelWorldItemMode_InFlight;
        record.position = glm::vec3{0.0f, 1.0f, 0.0f};
        record.rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
        record.velocity = glm::vec3{kBottleSpeedX, 6.0f, 0.0f};
        batch.records.push_back(record);
        engine.handle_client_prop_state_change_batch(batch);
    }

    // Up to the throw, with the stream flowing and the clock settled.
    void start() {
        // Frame by frame from the first snapshot, as a live stream arrives,
        // not the backlog at once: that would read as a stream gone late.
        now = tick_us(next_snapshot_tick);
        deliver_snapshots();
        while (now + kFrameUs <= tick_us(kThrowTick)) {
            frame();
        }
        now = tick_us(kThrowTick);
        deliver_snapshots();
        throw_bottle();
        for (int frame = 0; frame < 30; ++frame) {
            this->frame();
        }
    }

    void spawn_blast(std::uint32_t tick) {
        ne::ProjectileSpawnBatchPacket packet{};
        packet.server_tick = tick;
        packet.catalog_hash = engine.catalog_hash_;
        ne::ProjectileSpawnGroup group{};
        group.projectile_template_id = kBlastTemplateId;
        ne::ProjectileSpawnRecord record{};
        record.projectile_net_id = kBlast;
        record.owner_peer = 0;
        record.spawn_position = glm::vec3{8.0f, 0.0f, 0.0f};
        group.records.push_back(record);
        packet.groups.push_back(group);
        engine.handle_client_projectile_spawn_batch(packet);
    }

    // One rendered frame: time advances, whatever has arrived is delivered,
    // and the world is drawn. Returns the instant it was drawn at.
    std::uint64_t frame() {
        now += kFrameUs;
        deliver_snapshots();
        count = engine.get_render_states_at_time(
            now, states.data(), static_cast<std::uint32_t>(states.size()));
        return engine.render_server_time_us_;
    }

    const RenderEntityState* drawn(ne::NetId net_id) const {
        for (std::uint32_t index = 0; index < count; ++index) {
            if (states[index].net_id == net_id) {
                return &states[index];
            }
        }
        return nullptr;
    }

    std::uint64_t target() const {
        return engine.render_target_server_time_us(now);
    }

    // How late the snapshot of a tick arrives against the server's clock (the
    // estimate is exact here). Snapshots stay in order: a late one holds back
    // the ones after it.
    std::uint64_t late_us(std::uint32_t tick) const {
        return lateness ? lateness(tick) : 0u;
    }

    ne::KernelEngine engine;
    std::function<std::uint64_t(std::uint32_t)> lateness;
    bool kernel_clock_follows_host = true;
    std::uint64_t now = 0;
    std::uint32_t next_snapshot_tick = 2;
    std::uint32_t newest_tick = 0;
    bool stalled = false;
    std::array<RenderEntityState, 8> states{};
    std::uint32_t count = 0;
};

// The stream stops at tick 40 for half a second. The bottle flies on past the
// newest snapshot to the overrun cap instead of stopping where it was, and when
// the stream comes back it is caught up gently: no frame moves it further than
// its own speed allows, give or take the catch-up rate.
// On a steady stream the clock sits on its target -- the interpolation delay
// behind the server -- not a frame off it. It used to weigh the clock before a
// step against the target after it, and held a frame ahead for good: an
// interpolation delay one frame short of the one configured. Started a frame
// ahead of its target on purpose, and a tick behind, it settles on it both
// times.
void the_clock_settles_on_its_target() {
    for (const std::int64_t start_offset_us : {16667LL, -33333LL}) {
        Client client;
        client.start();
        client.engine.render_clock_.render_us = static_cast<std::uint64_t>(
            static_cast<std::int64_t>(client.target()) + start_offset_us);
        for (int frame = 0; frame < 60; ++frame) {
            client.frame();
        }
        for (int frame = 0; frame < 30; ++frame) {
            client.frame();
            require(std::llabs(
                        static_cast<long long>(client.engine.render_server_time_us_) -
                        static_cast<long long>(client.target())) <= 1000);
        }
    }
}

void a_late_stream_does_not_stop_and_jump_the_world() {
    Client client;
    client.start();
    while (client.newest_tick < 40u) {
        client.frame();
    }
    client.stalled = true;
    const float max_step = kBottleSpeedX *
        (static_cast<float>(kFrameUs) / 1000000.0f) * 1.2f;

    const RenderEntityState* bottle = client.drawn(kBottle);
    require(bottle != nullptr);
    float previous_x = bottle->position.x;
    float furthest_while_stalled = previous_x;
    const std::uint64_t resume_at = client.tick_us(40) + 500000u;
    const std::uint64_t end_at = resume_at + 1000000u;
    while (client.now < end_at) {
        if (client.now >= resume_at) {
            client.stalled = false;
        }
        client.frame();
        bottle = client.drawn(kBottle);
        require(bottle != nullptr);
        require(bottle->position.x >= previous_x);
        require(bottle->position.x - previous_x <= max_step);
        if (client.stalled) {
            furthest_while_stalled = bottle->position.x;
        }
        previous_x = bottle->position.x;
    }
    // Past the newest snapshot by the whole cap, not stopped at it.
    const float at_newest = kBottleSpeedX *
        static_cast<float>(client.tick_us(40) - client.tick_us(kThrowTick)) /
        1000000.0f;
    const float cap_distance =
        kBottleSpeedX * static_cast<float>(kOverrunCapUs) / 1000000.0f;
    require(furthest_while_stalled >= at_newest + cap_distance * 0.95f);
    require(furthest_while_stalled <= at_newest + cap_distance * 1.01f);
    // And back on its target once the stream has been flowing a while.
    require(std::llabs(static_cast<long long>(client.engine.render_server_time_us_) -
                       static_cast<long long>(client.target())) <=
            static_cast<long long>(client.tick_us(1)));
}

// The clock-sync estimate is corrected 50 ms back. The world slows to 0.9x
// until it is back on target instead of running backwards.
void an_offset_correction_backwards_slows_the_world_down() {
    Client client;
    client.start();
    std::uint64_t previous = client.frame();
    client.engine.client_clock_offset_us_ = -50000;
    bool slowed = false;
    for (int frame = 0; frame < 60; ++frame) {
        const std::uint64_t drawn_at = client.frame();
        require(drawn_at >= previous);
        const std::uint64_t step = drawn_at - previous;
        // Never faster than real time while ahead of the target, and never
        // stopped outright.
        require(step <= kFrameUs + 1u);
        require(step >= kFrameUs * 85u / 100u);
        slowed = slowed || step < kFrameUs * 95u / 100u;
        previous = drawn_at;
    }
    require(slowed);
    // 50 ms at a tenth of real time is half a second, well inside 60 frames.
    require(std::llabs(static_cast<long long>(previous) -
                       static_cast<long long>(client.target())) <=
            static_cast<long long>(client.tick_us(1)));
}

// A three-second outage: the clock holds at the cap, and when the stream comes
// back it goes straight to its target -- forward, never back.
void a_long_outage_holds_at_the_cap_and_resumes_forward() {
    Client client;
    client.start();
    client.stalled = true;
    const std::uint32_t newest = client.newest_tick;
    const std::uint64_t resume_at = client.now + 3000000u;
    std::uint64_t previous = client.frame();
    while (client.now < resume_at) {
        const std::uint64_t drawn_at = client.frame();
        require(drawn_at >= previous);
        previous = drawn_at;
    }
    require(previous == client.tick_us(newest) + kOverrunCapUs);

    client.stalled = false;
    for (int frame = 0; frame < 10; ++frame) {
        const std::uint64_t drawn_at = client.frame();
        require(drawn_at >= previous);
        previous = drawn_at;
    }
    require(std::llabs(static_cast<long long>(previous) -
                       static_cast<long long>(client.target())) <=
            static_cast<long long>(client.tick_us(1)));
}

// While the clock overruns a stalled stream, the bottle's ending and the blast
// it set off still happen on the same frame: both read the one clock. The
// stream stalls at tick 40 and the despawn and the blast, both for tick 44,
// arrive on the reliable channel regardless.
void endings_stay_in_step_while_the_clock_overruns() {
    Client client;
    client.start();
    while (client.newest_tick < 40u) {
        client.frame();
    }
    client.stalled = true;
    client.spawn_blast(44u);
    ne::EntityDespawnPacket despawn{};
    despawn.net_id = kBottle;
    despawn.server_tick = 44u;
    despawn.reason = KernelDespawnReason_Destroyed;
    client.engine.handle_client_despawn(despawn);

    bool blast_seen = false;
    // Until the clock is held at the cap: tick 40 plus a quarter second, which
    // takes an interpolation delay longer than that in client time.
    const std::uint64_t cap = client.tick_us(40) + kOverrunCapUs;
    while (client.engine.render_server_time_us_ < cap) {
        client.frame();
        const bool bottle = client.drawn(kBottle) != nullptr;
        const bool blast = client.drawn(kBlast) != nullptr;
        require(bottle != blast);
        blast_seen = blast_seen || blast;
    }
    // Reached while the newest snapshot is still tick 40.
    require(client.newest_tick == 40u);
    require(blast_seen);
}

// An event held for the render instant -- a hit timed to the swing that dealt
// it -- is released on the same clock: while the stream is stalled at tick 40,
// one for tick 43 comes out when the world is drawn at tick 43, not when a
// snapshot for it finally arrives.
void held_events_are_released_while_the_clock_overruns() {
    Client client;
    client.start();
    while (client.newest_tick < 40u) {
        client.frame();
    }
    client.stalled = true;
    KernelEvent hit{};
    hit.type = KernelEventType_DamageApplied;
    hit.tick = 43u;
    hit.net_id = 99u;
    hit.presentation_time_us = client.tick_us(43u);
    client.engine.pending_presentation_events_.push_back(hit);

    const auto released = [&client]() {
        std::array<KernelEvent, 32> polled{};
        const std::uint32_t count = client.engine.poll_events(
            polled.data(), static_cast<std::uint32_t>(polled.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            if (polled[index].net_id == 99u) {
                return true;
            }
        }
        return false;
    };
    bool seen = false;
    const std::uint64_t cap = client.tick_us(40) + kOverrunCapUs;
    while (client.engine.render_server_time_us_ < cap) {
        client.frame();
        const bool now_released = released();
        require(!now_released ||
                client.engine.render_server_time_us_ >= client.tick_us(43u));
        seen = seen || now_released;
    }
    require(client.newest_tick == 40u);
    require(seen);
}


// A host that names its render time drives the clock alone. The calls that
// don't -- get_render_states, get_skeleton_render_states, which Unity's debug
// view makes every frame -- run on client_local_time_us_, here 4 s ahead of
// the host's time (a link held at a gate before its runner adopted it). They
// used to move the same clock, so whichever base ran ahead won; with the debug
// view off the host's own late time showed the world 3.5 s stale. Read first,
// before the host has drawn anything, they must not leave the clock on their
// base either.
// A stream whose every other snapshot is 100 ms late -- more than the one
// interval of slack two intervals leave. Held at two intervals,
// the drawn instant keeps running past the newest snapshot -- actors carried on
// their last velocity, snapped back at a turn. Sized from the stream, the delay
// takes the 100 ms on and the drawn instant stays inside the buffer; once the
// stream is steady again it gives it back, without the world ever
// running backwards.
void a_jittery_stream_widens_the_delay_and_a_steady_one_gives_it_back() {
    const std::uint64_t two_intervals_us = Client{}.engine.interpolation_delay_us();
    require(two_intervals_us > 130000u && two_intervals_us < 136000u);
    for (const bool dynamic : {false, true}) {
        Client client;
        client.engine.dynamic_interpolation_delay_enabled_ = dynamic;
        client.lateness = [](std::uint32_t tick) -> std::uint64_t {
            return (tick / 2u) % 2u == 0u ? 100000u : 0u;
        };
        client.start();
        std::uint64_t previous = client.frame();
        int overrun_frames = 0;
        // Three seconds to settle, three measured.
        for (int frame = 0; frame < 360; ++frame) {
            const std::uint64_t drawn = client.frame();
            require(drawn >= previous);
            previous = drawn;
            if (frame >= 180 && drawn > client.tick_us(client.newest_tick)) {
                ++overrun_frames;
            }
        }
        if (!dynamic) {
            require(client.engine.interpolation_delay_us() == two_intervals_us);
            require(overrun_frames > 20);
            continue;
        }
        // 100 ms late, give or take the frame it waits for.
        require(client.engine.interpolation_delay_us() >= two_intervals_us + 100000u);
        require(client.engine.interpolation_delay_us() <=
                two_intervals_us + 100000u + kFrameUs + 1000u);
        require(overrun_frames == 0);

        client.lateness = nullptr;
        for (int frame = 0; frame < 360; ++frame) {
            const std::uint64_t drawn = client.frame();
            require(drawn >= previous);
            previous = drawn;
        }
        // A frame of lateness is under the deadband: back to two intervals.
        require(client.engine.interpolation_delay_us() == two_intervals_us);
        require(std::llabs(static_cast<long long>(client.engine.render_server_time_us_) -
                           static_cast<long long>(client.target())) <= 1000);
    }
}

// The delay is the server's to keep on a listen server, which draws off its own
// tick loop, and a client without a clock-sync estimate has nothing to measure
// lateness against: both stay at two intervals however late the stream looks.
void the_delay_needs_a_clock_sync_estimate() {
    Client client;
    client.engine.has_client_clock_sync_ = false;
    client.lateness = [](std::uint32_t) -> std::uint64_t { return 90000u; };
    client.start();
    for (int frame = 0; frame < 120; ++frame) {
        client.frame();
    }
    require(client.engine.interpolation_delay_us() == Client{}.engine.interpolation_delay_us());
}

void unnamed_reads_do_not_drive_the_clock() {
    Client client;
    client.kernel_clock_follows_host = false;
    client.engine.client_local_time_us_ = client.tick_us(kThrowTick) + 4000000u;
    client.now = client.tick_us(kThrowTick);
    client.deliver_snapshots();
    std::array<RenderEntityState, 8> unnamed{};
    client.engine.get_render_states(
        unnamed.data(), static_cast<std::uint32_t>(unnamed.size()));
    client.start();
    for (int frame = 0; frame < 90; ++frame) {
        client.frame();
        client.engine.client_local_time_us_ += kFrameUs;
        const std::uint64_t before = client.engine.render_clock_.render_us;
        client.engine.get_render_states(
            unnamed.data(), static_cast<std::uint32_t>(unnamed.size()));
        require(client.engine.render_clock_.render_us == before);
        require(std::llabs(
                    static_cast<long long>(client.engine.render_server_time_us_) -
                    static_cast<long long>(client.target())) <= 1000);
    }
}

}  // namespace

int main() {
    a_jittery_stream_widens_the_delay_and_a_steady_one_gives_it_back();
    the_delay_needs_a_clock_sync_estimate();
    the_clock_settles_on_its_target();
    a_late_stream_does_not_stop_and_jump_the_world();
    an_offset_correction_backwards_slows_the_world_down();
    a_long_outage_holds_at_the_cap_and_resumes_forward();
    endings_stay_in_step_while_the_clock_overruns();
    held_events_are_released_while_the_clock_overruns();
    unnamed_reads_do_not_drive_the_clock();
    std::printf("render_clock_test: PASS\n");
    return 0;
}
