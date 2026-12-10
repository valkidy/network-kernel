// A charge (trigger_mode: charge) casts on release, and only once charged.
// The authority always did; the local prediction did not, and cast the shot
// the tick the charge filled with the button still down, so a listen host
// drew a fire ball the authority never fired. These pin the prediction to
// the authority's rule: held past full it waits, released after full it casts
// on that tick, released early it ends with nothing cast.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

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

constexpr std::uint8_t kWeaponId = 25;
constexpr std::uint32_t kActionTemplateId = 4137;
constexpr std::uint32_t kChargeTicks = 24;
constexpr std::uint32_t kActionInstance = 5;

struct Host {
    Host() : engine(make_config()) {
        engine.reset_runtime_state(KernelMode_Client);
        engine.local_client_peer_id_ = 1;
        engine.local_player_net_id_ = engine.world_.spawn_player(1, glm::vec3{0.0f});
        const entt::entity player = *engine.world_.find_entity(engine.local_player_net_id_);
        auto& registry = engine.world_.registry();
        ne::WeaponState& weapons = registry.get_or_emplace<ne::WeaponState>(player);
        weapons = ne::WeaponState{};
        weapons.weapon_slot_count = 1;
        weapons.weapon_ids[0] = kWeaponId;
        weapons.ammo[0] = 6;
        ne::WeaponTuning& tuning = registry.get_or_emplace<ne::WeaponTuning>(player);
        tuning.configured[kWeaponId] = true;
        tuning.definitions[kWeaponId].mode = ne::WeaponFireMode::kProjectile;
        tuning.definitions[kWeaponId].fire_action_template_id = kActionTemplateId;

        ne::RuntimeActionTemplate cast{};
        cast.action_template_id = kActionTemplateId;
        cast.trigger_mode = KernelActionTriggerMode_Charge;
        cast.commit_offset_ticks = kChargeTicks;
        cast.commit_interval_ticks = 30;
        cast.max_commit_count = 1;
        cast.recovery_ticks = 8;
        cast.hold_input_timeout_ticks = 6;
        engine.catalog_runtime_.action_templates.push_back(cast);
        engine.has_predicted_local_entity_ = true;
    }

    static KernelConfig make_config() {
        KernelConfig config{};
        config.mode = KernelMode_Client;
        config.tick.server_tick_rate = 30;
        config.tick.snapshot_rate = 15;
        return config;
    }

    // One prediction tick at `tick`: the press on the first, then held or not.
    bool step(std::uint32_t tick, bool press, bool held) {
        engine.tick_loop_.current_tick_ = tick;
        KernelPlayerInput input{};
        input.input_seq = tick;
        input.aim_dir = KernelVec3{0.0f, 0.0f, 1.0f};
        input.selected_weapon = kWeaponId;
        if (press) {
            input.action_intent.action_instance_id = kActionInstance;
            input.action_intent.binding_id = KernelActionBinding_PrimaryFire;
        }
        input.action_input.action_instance_id = kActionInstance;
        input.action_input.held = held ? 1u : 0u;
        return engine.predict_local_action(input);
    }

    KernelActionPhase phase() const {
        return static_cast<KernelActionPhase>(engine.predicted_local_entity_.action_phase);
    }

    ne::KernelEngine engine;
};

void held_past_full_waits_then_casts_on_release() {
    Host host;
    constexpr std::uint32_t kStart = 100;
    require(!host.step(kStart, true, true));
    for (std::uint32_t tick = kStart + 1; tick <= kStart + kChargeTicks + 20; ++tick) {
        require(!host.step(tick, false, true));
        require(host.phase() == KernelActionPhase_Windup);
        require((host.engine.predicted_local_entity_.flags & ne::kVisualFlagFiring) == 0u);
    }
    require(host.step(kStart + kChargeTicks + 21, false, false));
    require(host.engine.predicted_local_entity_.action_commit_count == 1u);
    require(host.phase() == KernelActionPhase_Recovery);
}

void released_on_the_full_tick_casts() {
    Host host;
    constexpr std::uint32_t kStart = 100;
    require(!host.step(kStart, true, true));
    for (std::uint32_t tick = kStart + 1; tick < kStart + kChargeTicks; ++tick) {
        require(!host.step(tick, false, true));
    }
    require(host.step(kStart + kChargeTicks, false, false));
}

void released_early_casts_nothing() {
    Host host;
    constexpr std::uint32_t kStart = 100;
    require(!host.step(kStart, true, true));
    require(!host.step(kStart + 5, false, true));
    require(!host.step(kStart + 6, false, false));
    require(host.phase() == KernelActionPhase_None);
    require(host.engine.predicted_local_entity_.action_instance_id == 0u);
    for (std::uint32_t tick = kStart + 7; tick <= kStart + kChargeTicks + 5; ++tick) {
        require(!host.step(tick, false, false));
    }
    require(host.engine.predicted_local_entity_.action_commit_count == 0u);
}

}  // namespace

int main() {
    held_past_full_waits_then_casts_on_release();
    released_on_the_full_tick_casts();
    released_early_casts_nothing();
    std::puts("charge_prediction_test passed");
    return 0;
}
