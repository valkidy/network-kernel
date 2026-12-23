// The slip rules the authority and the owner's prediction share
// (movement_solver::slip_check / slip_after_step,
// docs/SLIP_SPRINT_STAMINA_PLAN.md §4), with the shipped terms (ABI 116):
// run 3 m, fall 12 ticks, slide 7 m in 30 ticks, recover 15, immune 30, at
// 30 Hz.
//
//   - a run at 4 m/s slips on its 23rd tick; a sprint or a charge at once;
//   - nothing fills the meter inside the grace, standing still, or moved by
//     anything but its own input or a charge; no status empties it;
//   - it spins on for about 1 m, then slides the way it was moving, slowing linearly
//     from 14 m/s to a stop: exactly 7 m over 30 ticks, whatever its speed;
//   - the slide ends at its length, after its distance or against a wall,
//     then the actor is down for recover_ticks, then free and immune;
//   - leaving the ground, falling or sliding, ends it at once as kLeftGround.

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
    rules.slide_distance_meters = 7.0f;
    rules.recover_ticks = 15u;
    rules.fall_ticks = 12u;
    rules.slide_ticks = 30u;
    rules.immune_ticks = 30u;
    return rules;
}

bool near(float a, float b, float tolerance) {
    return std::fabs(a - b) <= tolerance;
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

    // A run slips on the tick it has asked for 3 m: 23 x 0.1333 m. The
    // slide's speed is its own, not the run's: 2 x 7 m / 1 s along it.
    {
        ne::SlipState state;
        const int ticks = run_until_slip(state, rules, 100u);
        std::fprintf(stderr, "run slipped on tick %d\n", ticks);
        require(ticks == 23);
        require(state.locked);
        require(state.meter_meters == 0.0f);
        require(near(state.velocity.x, 14.0f, 1e-4f));
        require(state.velocity.y == 0.0f && state.velocity.z == 0.0f);
        require(state.remaining_meters == 7.0f);
        require(state.slide_start_tick == 122u + 12u);
        require(state.slide_ticks == 30u);
        require(state.until_tick == 122u + 12u + 30u);
        require(state.recover_until_tick == 0u);
        require(state.recover_ticks == 15u);
        require(state.immune_ticks == 30u);
        require(state.phase == ne::SlipPhase::kFall);
        // Spinning: the run gives out, 4 m/s down to 1, straight on.
        require(near(ms::slip_desired_horizontal(state, 122u).x, 3.875f, 1e-4f));
        require(near(ms::slip_desired_horizontal(state, 133u).x, 1.125f, 1e-4f));
        // The slide takes over from there: 4 ticks up to its fastest.
        require(near(ms::slip_desired_horizontal(state, 134u).x, 1.75f, 1e-4f));
        require(ms::slip_desired_horizontal(state, 137u).x > 12.0f);
        require(ms::slip_desired_horizontal(state, 138u).x > 13.0f);
        // Locked: no second trigger.
        require(!ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 123u));
        require(near(state.velocity.x, 14.0f, 1e-4f));
    }

    // Sprint and charge slip at once; the horizontal direction only.
    {
        ne::SlipState sprint;
        require(ms::slip_check(sprint, &rules, true, true, true, false, kSprint, kDt, 5u));
        require(near(sprint.velocity.z, -14.0f, 1e-4f) && sprint.velocity.x == 0.0f);
        ne::SlipState charge;
        const glm::vec3 up_and_on{5.0f, 2.0f, 0.0f};
        require(ms::slip_check(charge, &rules, true, false, false, true, up_and_on, kDt, 5u));
        require(near(charge.velocity.x, 14.0f, 1e-4f));
        require(charge.velocity.y == 0.0f && charge.velocity.z == 0.0f);
        // No fall authored: the slide starts on the slip's own tick.
        ms::SlipRules no_fall = rules;
        no_fall.fall_ticks = 0u;
        ne::SlipState at_once;
        require(ms::slip_check(at_once, &no_fall, true, true, true, false, kSprint, kDt, 5u));
        require(at_once.phase == ne::SlipPhase::kSlide);
        require(near(ms::slip_desired_horizontal(at_once, 5u).z, -1.75f, 1e-4f));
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

    // The whole slip, stepped as the solver asks: 12 ticks of spin over
    // 1 m, 30 of slide summing to 7 m, quickening for 4 and slowing after, 15 down, then free
    // and immune for 30: a sprint does not slip until the immunity is over.
    {
        ne::SlipState state;
        require(ms::slip_check(state, &rules, true, true, true, false, kRun, kDt, 0u));
        std::uint32_t tick = 0u;
        float spun = 0.0f;
        for (; tick < 12u; ++tick) {
            const float speed = glm::length(ms::slip_desired_horizontal(state, tick));
            spun += speed * kDt;
            require(ms::slip_after_step(state, speed * kDt, true, kDt, tick) ==
                    ms::SlipStepEnd::kNone);
            require(state.phase == ne::SlipPhase::kFall);
        }
        require(near(spun, 1.0f, 1e-3f));
        require(state.remaining_meters == 7.0f);
        float slid = 0.0f;
        float last_speed = 1.125f;
        int slide_ticks = 0;
        while (state.recover_until_tick == 0u && slide_ticks < 100) {
            const glm::vec3 v = ms::slip_desired_horizontal(state, tick);
            const float speed = glm::length(v);
            require(slide_ticks < 4 ? speed > last_speed : slide_ticks == 4 || speed < last_speed);
            require(speed < 14.0f);
            last_speed = speed;
            slid += speed * kDt;
            ms::slip_after_step(state, speed * kDt, true, kDt, tick);
            ++slide_ticks;
            ++tick;
        }
        std::fprintf(stderr, "slid %.4f m in %d ticks, last %.3f m/s\n",
                     slid, slide_ticks, last_speed);
        require(slide_ticks == 30);
        require(near(slid, 7.0f, 1e-3f));
        require(state.phase == ne::SlipPhase::kDown);
        require(state.locked);
        require(state.velocity == glm::vec3{0.0f});
        int down = 0;
        while (state.locked && down < 100) {
            require(ms::slip_desired_horizontal(state, tick) == glm::vec3{0.0f});
            ms::slip_after_step(state, 0.0f, true, kDt, tick++);
            ++down;
        }
        std::fprintf(stderr, "down %d ticks\n", down);
        require(down == 15);
        require(!state.locked);
        require(state.phase == ne::SlipPhase::kNone);
        const std::uint32_t up = tick - 1u;
        require(state.immune_until_tick == up + 30u);
        for (; tick < up + 30u; ++tick) {
            require(!ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, tick));
            require(state.meter_meters == 0.0f);
        }
        require(ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, tick));
    }

    // Held against a wall the spin still runs its 12 ticks.
    {
        ne::SlipState state;
        require(ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 50u));
        for (std::uint32_t tick = 50u; tick < 62u; ++tick) {
            ms::slip_after_step(state, 0.0f, true, kDt, tick);
            require(state.phase == ne::SlipPhase::kFall);
            require(state.recover_until_tick == 0u);
        }
        require(state.remaining_meters == 7.0f);
    }

    // A wall: under a quarter of the slide's speed made good ends it at once.
    {
        ne::SlipState state;
        require(ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 0u));
        const std::uint32_t first = state.slide_start_tick;
        const float speed = glm::length(ms::slip_desired_horizontal(state, first));
        require(ms::slip_after_step(state, speed * kDt, true, kDt, first) ==
                ms::SlipStepEnd::kNone);
        require(state.recover_until_tick == 0u);
        ms::slip_after_step(state, 0.2f * speed * kDt, true, kDt, first + 1u);
        require(state.recover_until_tick == first + 1u + 15u);
        require(state.remaining_meters == 0.0f);
    }

    // Off the ground, falling or sliding: over at once, kLeftGround, no
    // recovery.
    {
        ne::SlipState state;
        require(ms::slip_check(state, &rules, true, true, true, false, kSprint, kDt, 0u));
        require(ms::slip_after_step(state, 0.0f, false, kDt, 0u) ==
                ms::SlipStepEnd::kLeftGround);
        require(!state.locked);
        require(state.recover_until_tick == 0u);
        // Unlocked, a step does nothing.
        require(ms::slip_after_step(state, 0.0f, false, kDt, 1u) == ms::SlipStepEnd::kNone);
        ne::SlipState sliding;
        require(ms::slip_check(sliding, &rules, true, true, true, false, kSprint, kDt, 0u));
        require(ms::slip_after_step(sliding, 13.0f * kDt, false, kDt, 12u) ==
                ms::SlipStepEnd::kLeftGround);
    }

    std::printf("slip_rules_test: PASS\n");
    return 0;
}
