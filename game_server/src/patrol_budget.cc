#include "game_server/src/patrol_budget.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace network_example::game_server {
namespace {

// Points are floats accumulated a thirtieth of a second at a time; a wallet
// that has earned exactly a card's price must be able to buy it.
constexpr float kPointEpsilon = 1e-3f;

bool finite_non_negative(float value) {
    return std::isfinite(value) && value >= 0.0f;
}

// The curve's two values at `level_ticks`, interpolated.
void curve_at(
    const PatrolPointBudgetConfig& budget,
    std::uint64_t level_ticks,
    float* per_second,
    float* live_points) {
    const std::vector<PatrolIncomeKeypoint>& income = budget.income;
    if (income.empty()) {
        *per_second = 0.0f;
        *live_points = 0.0f;
        return;
    }
    if (level_ticks <= income.front().at_ticks) {
        *per_second = income.front().points_per_second;
        *live_points = income.front().live_points;
        return;
    }
    for (std::size_t index = 1; index < income.size(); ++index) {
        const PatrolIncomeKeypoint& from = income[index - 1];
        const PatrolIncomeKeypoint& to = income[index];
        if (level_ticks < to.at_ticks) {
            const float along = static_cast<float>(level_ticks - from.at_ticks) /
                static_cast<float>(to.at_ticks - from.at_ticks);
            *per_second = from.points_per_second +
                (to.points_per_second - from.points_per_second) * along;
            *live_points = from.live_points + (to.live_points - from.live_points) * along;
            return;
        }
    }
    *per_second = income.back().points_per_second;
    *live_points = income.back().live_points;
}

// How many filler a budget of `points` buys after the core, or -1 when it
// does not cover the core.
std::int64_t fill_within(const PatrolSquadCard& card, float points) {
    const float left = points - card.core_points;
    if (left < -kPointEpsilon) {
        return -1;
    }
    if (card.fill_points_each <= 0.0f) {
        return std::numeric_limits<std::int64_t>::max();
    }
    return static_cast<std::int64_t>(
        std::floor((left + kPointEpsilon) / card.fill_points_each));
}

}  // namespace

bool in_patrol_combat_zone(
    const std::vector<PatrolCombatZone>& zones,
    const KernelVec3& position) {
    return std::any_of(zones.begin(), zones.end(), [&](const PatrolCombatZone& zone) {
        const float dx = position.x - zone.center.x;
        const float dz = position.z - zone.center.z;
        return dx * dx + dz * dz <= zone.radius * zone.radius &&
            std::fabs(position.y - zone.center.y) <= zone.half_height;
    });
}

float patrol_combat_zone_share(
    const std::vector<PatrolCombatZone>& zones,
    const KernelVec3& position) {
    float share = -1.0f;
    for (const PatrolCombatZone& zone : zones) {
        const float dx = position.x - zone.center.x;
        const float dz = position.z - zone.center.z;
        if (dx * dx + dz * dz <= zone.radius * zone.radius &&
            std::fabs(position.y - zone.center.y) <= zone.half_height) {
            share = std::max(share, zone.income_share);
        }
    }
    return share;
}

std::string validate_patrol_point_budget(const PatrolPointBudgetConfig& budget) {
    if (budget.income.empty()) {
        return "point_budget income needs at least one key point";
    }
    if (budget.income.front().at_ticks != 0) {
        return "point_budget income must start at at_ticks 0";
    }
    for (std::size_t index = 0; index < budget.income.size(); ++index) {
        const PatrolIncomeKeypoint& point = budget.income[index];
        if (index > 0 && point.at_ticks <= budget.income[index - 1].at_ticks) {
            return "point_budget income key points must be in rising at_ticks order";
        }
        if (!finite_non_negative(point.points_per_second) ||
            !std::isfinite(point.live_points) || point.live_points <= 0.0f) {
            return "point_budget income needs points_per_second at least zero "
                   "and live_points above zero";
        }
    }
    if (!finite_non_negative(budget.extra_member_share)) {
        return "point_budget extra_member_share must be at least zero";
    }
    if (!std::isfinite(budget.transfer_cap) || budget.transfer_cap < 1.0f) {
        return "point_budget transfer_cap must be at least 1";
    }
    if (!finite_non_negative(budget.max_live_points) ||
        !finite_non_negative(budget.combat_store_points)) {
        return "point_budget max_live_points and combat store_points must be "
               "at least zero";
    }
    if (!std::isfinite(budget.combat_income_share) ||
        budget.combat_income_share < 0.0f || budget.combat_income_share > 1.0f) {
        return "point_budget combat income_share must be within 0..1";
    }
    if (!finite_non_negative(budget.combat_release_share)) {
        return "point_budget combat release_share must be at least zero";
    }
    if (budget.cards.empty()) {
        return "point_budget needs squad_cards";
    }
    float most_live = 0.0f;
    for (const PatrolIncomeKeypoint& point : budget.income) {
        most_live = std::max(most_live, point.live_points);
    }
    bool opening_card = false;
    for (const PatrolSquadCard& card : budget.cards) {
        const std::string named = "squad card " + card.name;
        if (card.weight == 0) {
            return named + " weight must be above zero";
        }
        if (!finite_non_negative(card.core_points) ||
            !finite_non_negative(card.fill_points_each)) {
            return named + " points must be at least zero";
        }
        for (const SpawnCompositionEntry& entry : card.core) {
            if (entry.min_count == 0 || entry.min_count != entry.max_count) {
                return named + " core counts must be fixed and above zero";
            }
        }
        if (card.fill.entity_template_id != 0 &&
            (card.fill.max_count == 0 || card.fill.min_count > card.fill.max_count)) {
            return named + " fill needs 0 <= min <= max and max above zero";
        }
        if (patrol_card_core_count(card) + card.fill.min_count == 0) {
            return named + " must put out at least one member";
        }
        if (!finite_non_negative(card.formation_spacing_meters)) {
            return named + " formation_spacing_meters must be at least zero";
        }
        const float least = patrol_card_min_cost(card);
        if (least <= 0.0f) {
            return named + " must cost more than zero";
        }
        // Never drawable otherwise: a card is only drawn into a ceiling its
        // least cost fits, and only bought out of a wallet that can hold it.
        if (least > most_live + kPointEpsilon) {
            return named + " costs more than any live_points on the curve";
        }
        if (least > budget.bank_points + kPointEpsilon) {
            return named + " costs more than bank_points";
        }
        opening_card = opening_card || card.from_ticks == 0;
    }
    if (!opening_card) {
        return "point_budget needs a squad card from the start of the level";
    }
    return {};
}

float patrol_income_per_tick(
    const PatrolPointBudgetConfig& budget,
    std::uint64_t level_ticks) {
    float per_second = 0.0f;
    float live = 0.0f;
    curve_at(budget, level_ticks, &per_second, &live);
    return per_second / kPatrolBudgetTicksPerSecond;
}

float patrol_live_points_at(
    const PatrolPointBudgetConfig& budget,
    std::uint64_t level_ticks) {
    float per_second = 0.0f;
    float live = 0.0f;
    curve_at(budget, level_ticks, &per_second, &live);
    return live;
}

float patrol_group_scale(
    const PatrolPointBudgetConfig& budget,
    std::uint32_t members) {
    if (members <= 1) {
        return 1.0f;
    }
    return 1.0f + budget.extra_member_share * static_cast<float>(members - 1);
}

std::uint32_t patrol_card_core_count(const PatrolSquadCard& card) {
    std::uint32_t count = 0;
    for (const SpawnCompositionEntry& entry : card.core) {
        count += entry.min_count;
    }
    return count;
}

std::uint32_t patrol_card_agents(const PatrolSquadCard& card, std::uint32_t fill) {
    std::uint32_t agents = fill * card.fill.agents_each();
    for (const SpawnCompositionEntry& entry : card.core) {
        agents += entry.min_count * entry.agents_each();
    }
    return agents;
}

float patrol_card_min_cost(const PatrolSquadCard& card) {
    return card.core_points +
        static_cast<float>(card.fill.min_count) * card.fill_points_each;
}

float patrol_card_full_cost(const PatrolSquadCard& card) {
    return card.core_points +
        static_cast<float>(card.fill.max_count) * card.fill_points_each;
}

std::optional<std::size_t> draw_patrol_card(
    const PatrolPointBudgetConfig& budget,
    std::uint64_t level_ticks,
    float max_cost,
    std::uint64_t* random_state) {
    std::uint64_t total = 0;
    for (const PatrolSquadCard& card : budget.cards) {
        if (card.from_ticks <= level_ticks &&
            patrol_card_min_cost(card) <= max_cost + kPointEpsilon) {
            total += card.weight;
        }
    }
    if (total == 0) {
        return std::nullopt;
    }
    std::uint64_t pick = next_random(random_state) % total;
    for (std::size_t index = 0; index < budget.cards.size(); ++index) {
        const PatrolSquadCard& card = budget.cards[index];
        if (card.from_ticks > level_ticks ||
            patrol_card_min_cost(card) > max_cost + kPointEpsilon) {
            continue;
        }
        if (pick < card.weight) {
            return index;
        }
        pick -= card.weight;
    }
    return std::nullopt;
}

std::optional<std::uint32_t> patrol_card_fill(
    const PatrolSquadCard& card,
    float wallet,
    float room_points,
    float bank_points,
    std::uint32_t agent_room) {
    const std::uint32_t core_agents = patrol_card_agents(card, 0u);
    if (agent_room < core_agents) {
        return std::nullopt;
    }
    std::int64_t fill = card.fill.entity_template_id == 0 ? 0 : card.fill.max_count;
    fill = std::min(fill, fill_within(card, room_points));
    fill = std::min(fill, fill_within(card, bank_points));
    fill = std::min<std::int64_t>(fill, (agent_room - core_agents) / card.fill.agents_each());
    if (fill < static_cast<std::int64_t>(card.fill.min_count)) {
        return std::nullopt;
    }
    const float cost = card.core_points + static_cast<float>(fill) * card.fill_points_each;
    if (wallet + kPointEpsilon < cost) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(fill);
}

std::vector<float> distribute_patrol_income(
    const PatrolPointBudgetConfig& budget,
    const std::vector<PatrolIncomeShare>& groups,
    float* stored) {
    std::vector<float> incomes(groups.size(), 0.0f);
    float given_up = 0.0f;
    for (std::size_t index = 0; index < groups.size(); ++index) {
        const PatrolIncomeShare& group = groups[index];
        if (group.in_combat) {
            const float share = group.combat_share >= 0.0f
                ? group.combat_share : budget.combat_income_share;
            incomes[index] = group.own * share;
            // A share over 1 gives nothing up: it is paid on top.
            given_up += std::max(0.0f, group.own - incomes[index]);
        } else {
            incomes[index] = group.own;
        }
    }
    const auto headroom = [&](std::size_t index) {
        return std::max(
            0.0f, groups[index].own * budget.transfer_cap - incomes[index]);
    };
    // Evenly, then what a full group could not take evenly among the rest.
    while (given_up > 0.0f) {
        std::size_t open = 0;
        for (std::size_t index = 0; index < groups.size(); ++index) {
            open += !groups[index].in_combat && headroom(index) > 0.0f ? 1u : 0u;
        }
        if (open == 0) {
            break;
        }
        const float each = given_up / static_cast<float>(open);
        float handed = 0.0f;
        for (std::size_t index = 0; index < groups.size(); ++index) {
            if (groups[index].in_combat) {
                continue;
            }
            const float take = std::min(each, headroom(index));
            incomes[index] += take;
            handed += take;
        }
        given_up -= handed;
        if (handed <= 0.0f || given_up <= 1e-7f) {
            given_up = std::max(0.0f, given_up);
            break;
        }
    }
    *stored = std::min(budget.combat_store_points, *stored + given_up);
    for (std::size_t index = 0; index < groups.size() && *stored > 0.0f; ++index) {
        if (groups[index].in_combat) {
            continue;
        }
        const float take = std::min(
            {groups[index].own * budget.combat_release_share, headroom(index), *stored});
        incomes[index] += take;
        *stored -= take;
    }
    return incomes;
}

}  // namespace network_example::game_server
