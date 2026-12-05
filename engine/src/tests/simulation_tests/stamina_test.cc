// The stamina rule the authority and the owner's prediction share
// (movement_solver::make_stamina / step_stamina,
// docs/SLIP_SPRINT_STAMINA_PLAN.md §3.2): the player's 240 / 360 ticks give a
// 720 scale, drain 3 and regen 2; a sprint from full lasts exactly 240 ticks;
// run dry, it cannot sprint again until a fifth of the scale is back (72
// ticks); from empty it is full again in exactly 360 ticks.

#include <cstdint>
#include <cstdio>
#include <cstdlib>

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

}  // namespace

int main() {
    ne::Stamina stamina;
    require(ms::make_stamina(240u, 360u, &stamina));
    require(stamina.max == 720u);
    require(stamina.drain == 3u);
    require(stamina.regen == 2u);
    require(stamina.value == 720u);
    require(!stamina.exhausted);
    require(ms::stamina_recovered_threshold(stamina) == 144u);

    // Refused: a zero count, or a scale past the snapshot's u16.
    ne::Stamina refused;
    require(!ms::make_stamina(0u, 360u, &refused));
    require(!ms::make_stamina(240u, 0u, &refused));
    require(!ms::make_stamina(65521u, 65519u, &refused));  // coprime: lcm > u16
    require(!ms::make_stamina(240u, 360u, nullptr));

    // From full, the sprint lasts exactly 240 ticks.
    int sprinted = 0;
    while (ms::step_stamina(stamina, true) && sprinted < 1000) {
        ++sprinted;
    }
    std::fprintf(stderr, "sprinted %d ticks from full\n", sprinted);
    require(sprinted == 240);
    // The tick that refused it regained, as every non-sprinting tick does.
    require(stamina.value == 2u);
    require(stamina.exhausted);

    // Exhausted: held sprint is refused until a fifth is back. The refused
    // ticks still regain, so that is 72 ticks from empty (144 / 2).
    int waited = 1;  // the refused tick above
    while (!ms::step_stamina(stamina, true) && waited < 1000) {
        ++waited;
    }
    std::fprintf(stderr, "sprint again after %d ticks\n", waited);
    require(waited == 72);
    require(!stamina.exhausted);

    // Released before running dry, it may sprint again at once: exhausted is
    // only for running dry.
    ne::Stamina partial;
    require(ms::make_stamina(240u, 360u, &partial));
    for (int index = 0; index < 100; ++index) {
        require(ms::step_stamina(partial, true));
    }
    require(!ms::step_stamina(partial, false));
    require(!partial.exhausted);
    require(ms::step_stamina(partial, true));

    // From empty, full again in exactly 360 ticks of not sprinting.
    ne::Stamina empty;
    require(ms::make_stamina(240u, 360u, &empty));
    empty.value = 0u;
    int recovered = 0;
    while (empty.value < empty.max && recovered < 1000) {
        require(!ms::step_stamina(empty, false));
        ++recovered;
    }
    std::fprintf(stderr, "full after %d ticks from empty\n", recovered);
    require(recovered == 360);
    require(!ms::step_stamina(empty, false));
    require(empty.value == empty.max);

    // No stamina (max 0): never sprints.
    ne::Stamina none;
    require(!ms::step_stamina(none, true));

    std::printf("stamina_test: PASS\n");
    return 0;
}
