// The slip rules the authority and the owner's prediction share
// (movement_solver::slip_check / slip_after_step,
// docs/SLIP_SPRINT_STAMINA_PLAN.md §4), with the shipped terms: run 3 m,
// slide 4 m, recover 15 ticks, at 30 Hz.
//
//   - a run at 4 m/s slips on its 23rd tick; a sprint or a charge at once;
//   - nothing fills the meter inside the grace, standing still, or moved by
//     anything but its own input or a charge; no status empties it;
//   - the slide ends after its distance, against a wall, or at its ceiling,
//     then the actor is down for recover_ticks, then free;
//   - a slide that leaves the ground ends at once as kLeftGround.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include <glm/glm.hpp>

#include "simulation/public/movement_solver.h"

namespace ne = network_example;
namespace ms = network_example::movement_solver;

namespace {

void require_impl(bool condition, const char* expression, int line) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
    std::abort();
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr float kDt = 1.0f / 30.0f;
const glm::vec3 kRun{4.0f, 0.0f, 0.0f};
const glm::vec3 kSprint{0.0f, 0.0f, -6.0f};

ms::SlipRules shipped() {
    ms::SlipRules rules;
    rules.run_distance_meters = 3.0f;
    rules.slide_distance_meters = 4.0f;
    rules.recover_ticks = 15u;
    return rules;
}

// Runs until it slips; the tick count, or -1.
int run_until_slip(ne::SlipState& state, const ms::SlipRules& rules, std::uint32_t tick) {
    for (int index = 1; index <= 200; ++index) {
        if (ms::slip_check(state, &rules, true, true, false, false, kRun, kDt, tick++)) {
            return index;
        }
    }
    return -1;
}

}  // namespace

int main() {
    const ms::SlipRules rules = shipped();

    // A run slips on the tick it has asked for 3 m: 23 x 0.1333 m.
    {
        ne::SlipState state;
        const int ticks = run_until_slip(state, rules, 100u);
        std::fprintf(stderr, "run slipped on tick %d\n", ticks);
        require(ticks == 23);
        require(state.locked);
        require(state.meter_meters == 0.0f);
        require(state.velocity == kRun);
        require(state.remaining_meters == 4.0f);
        // 30 ticks of slide, plus the 30-tick margin, from the trigger tick.
        require(state.until_tick == 122u + 30u + 30u);
        require(state.recover_until_tick == 0u);
        require(state.recover_ticks == 15u);
        require(ms::slip_desired_horizontal(state) == kRun);
        // Locked: no second trigger.
        require(!ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 123u));
        require(state.velocity == kRun);
    }

    // Sprint and charge slip at once; the horizontal part only.
    {
        ne::SlipState sprint;
        require(ms::slip_check(sprint, &rules, true, true, true, false, kSprint, kDt, 5u));
        require(sprint.velocity == kSprint);
        ne::SlipState charge;
        const glm::vec3 up_and_on{5.0f, 2.0f, 0.0f};
        require(ms::slip_check(charge, &rules, true, false, false, true, up_and_on, kDt, 5u));
        require(charge.velocity == glm::vec3(5.0f, 0.0f, 0.0f));
    }

    // Nothing fills it: inside the grace, standing still, or moved by
    // something other than its own input or a charge.
    {
        ne::SlipState state;
        for (std::uint32_t tick = 0; tick < 100u; ++tick) {
            require(!ms::slip_check(state, &rules, false, true, true, false, kSprint, kDt, tick));
            require(!ms::slip_check(state, &rules, true, true, false, false, glm::vec3{0.0f}, kDt, tick));
            require(!ms::slip_check(state, &rules, true, false, true, false, kSprint, kDt, tick));
        }
        require(state.meter_meters == 0.0f);
        require(!state.locked);
    }

    // No status empties the meter: a run that stops short and steps off
    // starts from nothing.
    {
        ne::SlipState state;
        for (int index = 0; index < 20; ++index) {
            require(!ms::slip_check(state, &rules, true, true, false, false, kRun, kDt, 1u));
        }
        require(state.meter_meters > 2.0f);
        require(!ms::slip_check(state, nullptr, true, true, false, false, kRun, kDt, 2u));
        require(state.meter_meters == 0.0f);
        require(run_until_slip(state, rules, 3u) == 23);
    }

    // The slide: 4 m at 0.1333 m a tick ends on the tick it reaches 4 m, then
    // 15 ticks down, then free.
    {
        ne::SlipState state;
        run_until_slip(state, rules, 0u);  // triggers on tick 22
        std::uint32_t tick = 22u;
        int slid = 0;
        while (state.recover_until_tick == 0u && slid < 100) {
            require(ms::slip_after_step(state, 4.0f * kDt, true, kDt, tick) ==
                    ms::SlipStepEnd::kNone);
            ++slid;
            ++tick;
        }
        std::fprintf(stderr, "slid %d ticks\n", slid);
        require(slid == 30 || slid == 31);  // 30 x 0.1333 = 4.0, give or take rounding
        require(state.locked);
        require(state.velocity == glm::vec3{0.0f});
        require(ms::slip_desired_horizontal(state) == glm::vec3{0.0f});
        int down = 0;
        while (state.locked && down < 100) {
            ms::slip_after_step(state, 0.0f, true, kDt, tick++);
            ++down;
        }
        std::fprintf(stderr, "down %d ticks\n", down);
        require(down == 15);
        require(!state.locked);
    }

    // A wall: under a quarter of the slide's speed made good ends it at once.
    {
        ne::SlipState state;
        require(ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 0u));
        require(ms::slip_after_step(state, 6.0f * kDt, true, kDt, 0u) == ms::SlipStepEnd::kNone);
        require(state.recover_until_tick == 0u);
        ms::slip_after_step(state, 0.2f * 6.0f * kDt, true, kDt, 1u);
        require(state.recover_until_tick == 1u + 15u);
        require(state.remaining_meters == 0.0f);
    }

    // The ceiling: a slide that keeps making a little over a quarter of its
    // speed ends at until_tick.
    {
        ne::SlipState state;
        require(ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 0u));
        const std::uint32_t until = state.until_tick;
        std::uint32_t tick = 0u;
        while (state.recover_until_tick == 0u && tick < 500u) {
            ms::slip_after_step(state, 0.3f * 6.0f * kDt, true, kDt, tick++);
        }
        require(tick - 1u == until);
    }

    // Off the ground: over at once, kLeftGround, no recovery.
    {
        ne::SlipState state;
        require(ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 0u));
        require(ms::slip_after_step(state, 6.0f * kDt, false, kDt, 0u) ==
                ms::SlipStepEnd::kLeftGround);
        require(!state.locked);
        require(state.recover_until_tick == 0u);
        // Unlocked, a step does nothing.
        require(ms::slip_after_step(state, 0.0f, false, kDt, 1u) == ms::SlipStepEnd::kNone);
    }

    std::printf("slip_rules_test: PASS\n");
    return 0;
}
