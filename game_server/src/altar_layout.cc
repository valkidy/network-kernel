#include "game_server/src/altar_layout.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "game_server/src/spawn_sampling.h"
#include "game_server/src/terrain/terrain_biome.h"
#include "game_server/src/terrain_catalog.h"

namespace network_example::game_server {
namespace {

using RequiredOnCanopy = TerrainCatalogConfig::RequiredOnCanopy;

std::uint64_t stream(std::int32_t seed, std::uint32_t salt) {
    return terrain::program_rng_seed(seed, 0, 0xA17A0000u + salt);
}

terrain::RequiredStamp* required_of(TerrainCatalogConfig* terrain, std::uint32_t stamp_template_id) {
    for (terrain::RequiredStamp& q : terrain->layout.required) {
        if (terrain->stamp_template_ids[q.stamp] == stamp_template_id) return &q;
    }
    return nullptr;
}

const RequiredOnCanopy* on_canopy_of(const TerrainCatalogConfig& terrain, std::uint32_t stamp_template_id) {
    for (const RequiredOnCanopy& up : terrain.required_on_canopy) {
        if (terrain.stamp_template_ids[up.stamp] == stamp_template_id) return &up;
    }
    return nullptr;
}

// Every way to make `total` out of the functions' ranges.
std::vector<std::vector<std::uint32_t>> combinations(
    const std::vector<GameRuleAltarsConfig::Function>& functions, std::uint32_t total) {
    std::vector<std::vector<std::uint32_t>> found;
    std::vector<std::uint32_t> counts(functions.size(), 0u);
    const auto fill = [&](const auto& self, std::size_t at, std::uint32_t left) -> void {
        if (at == functions.size()) {
            if (left == 0u) found.push_back(counts);
            return;
        }
        for (std::uint32_t n = functions[at].count.min; n <= functions[at].count.max && n <= left; ++n) {
            counts[at] = n;
            self(self, at + 1u, left - n);
        }
    };
    fill(fill, 0u, total);
    return found;
}

// How many of `total` may go up: the canopy's own range, and at least what the
// ground does not take. low > high: none will do.
std::pair<std::int32_t, std::int32_t> canopy_range(
    const GameRuleAltarsConfig& altars, const RequiredOnCanopy* up, std::uint32_t total) {
    const std::int32_t over = static_cast<std::int32_t>(total) - static_cast<std::int32_t>(altars.most_on_ground);
    if (up == nullptr) return {std::max(over, 0), 0};
    return {std::max(over, up->min), std::min<std::int32_t>(up->max, static_cast<std::int32_t>(total))};
}

// Whether this seed puts the altar of a boss node on the canopy: his place is
// a required stamp's too, under the tag his node asks for.
bool king_goes_up(const GameServerGameplayConfig& config, const GameRuleConfig& rule) {
    for (const GameRuleNodeConfig& node : rule.nodes) {
        if (node.boss.entity_template_id == 0u) continue;
        for (const GameRuleSpawnAnchor& anchor : node.spawn.at) {
            if (anchor.kind != GameRuleSpawnAnchor::Kind::kSite) continue;
            for (const RequiredOnCanopy& up : config.terrain.required_on_canopy) {
                if (up.tag == anchor.site && canopy_share(config.terrain, up, config.terrain.seed) > 0) return true;
            }
        }
    }
    return false;
}

template <typename T>
void shuffle(std::vector<T>* values, std::uint64_t* random_state) {
    for (std::size_t k = values->size(); k > 1u; --k) {
        std::swap(
            (*values)[k - 1u],
            (*values)[next_in_range(random_state, 0u, static_cast<std::uint32_t>(k - 1u))]);
    }
}

}  // namespace

std::string validate_altars(const GameServerGameplayConfig& config, const GameRuleAltarsConfig& altars) {
    const TerrainCatalogConfig& terrain = config.terrain;
    if (!terrain.enabled || terrain.fixed_placements.has_value()) return "need generated terrain";
    const terrain::RequiredStamp* required = nullptr;
    for (const terrain::RequiredStamp& q : terrain.layout.required) {
        if (terrain.stamp_template_ids[q.stamp] == altars.stamp_template_id) required = &q;
    }
    if (required == nullptr) {
        return "stamp " + std::to_string(altars.stamp_template_id) + " is not in terrain.stamps.require";
    }
    const std::uint32_t most = std::max(altars.total.max, altars.total_king_on_canopy.max);
    if (required->count != static_cast<std::int32_t>(most)) {
        return "the count of stamp " + std::to_string(altars.stamp_template_id) +
            " in terrain.stamps.require must be the most altars, " + std::to_string(most);
    }
    const RequiredOnCanopy* up = on_canopy_of(terrain, altars.stamp_template_id);
    if (up != nullptr && up->tag != altars.site) return "site must be the stamp's canopy tag, " + up->tag;
    for (const GameRuleAltarRange* range : {&altars.total, &altars.total_king_on_canopy}) {
        for (std::uint32_t n = range->min; range->max != 0u && n <= range->max; ++n) {
            if (combinations(altars.functions, n).empty()) {
                return "no mix of functions makes " + std::to_string(n);
            }
            const auto [low, high] = canopy_range(altars, up, n);
            if (low > high) {
                return std::to_string(n) + " leave " + std::to_string(low) + " for the canopy, which takes " +
                    std::to_string(std::max(high, 0));
            }
        }
    }
    // A pad takes no guards, so something else must be there to draw.
    if (up != nullptr && up->max > 0 && up->min_radius < kGuardPlatformMinRadiusMeters &&
        std::all_of(altars.unlocks.begin(), altars.unlocks.end(), [](const GameRuleAltarsConfig::Unlock& u) {
            return u.node.guards.authored();
        })) {
        return "unlocks need a hold or instant one for the canopy's small platforms";
    }
    return {};
}

bool roll_altars(GameServerGameplayConfig* config, std::string* error) {
    if (config->terrain.seed == kTerrainSeedRandom) return true;
    for (GameRuleConfig& rule : config->game_rules) {
        GameRuleAltarsConfig& altars = rule.altars;
        if (!altars.authored()) continue;
        const std::string why = validate_altars(*config, altars);
        if (!why.empty() && altars.rolled.empty()) {
            *error = "game_rule " + rule.name + " altars: " + why;
            return false;
        }
        const bool king_up = king_goes_up(*config, rule);
        const GameRuleAltarRange& range =
            king_up && altars.total_king_on_canopy.max != 0u ? altars.total_king_on_canopy : altars.total;
        std::uint64_t random_state = stream(config->terrain.seed, 0u);
        const std::uint32_t total = next_in_range(&random_state, range.min, range.max);
        const std::vector<std::vector<std::uint32_t>> mixes = combinations(altars.functions, total);
        altars.rolled = mixes[next_in_range(&random_state, 0u, static_cast<std::uint32_t>(mixes.size() - 1u))];
        const RequiredOnCanopy* up = on_canopy_of(config->terrain, altars.stamp_template_id);
        const auto [low, high] = canopy_range(altars, up, total);
        const std::int32_t drawn = static_cast<std::int32_t>(next_in_range(
            &random_state, static_cast<std::uint32_t>(low), static_cast<std::uint32_t>(high)));
        required_of(&config->terrain, altars.stamp_template_id)->count = static_cast<std::int32_t>(total);
        for (RequiredOnCanopy& canopy : config->terrain.required_on_canopy) {
            if (&canopy != up) continue;
            canopy.count = static_cast<std::int32_t>(total);
            canopy.drawn = drawn;
        }
        std::string mix;
        for (std::size_t k = 0; k < altars.functions.size(); ++k) {
            mix += " " + altars.functions[k].id + "=" + std::to_string(altars.rolled[k]);
        }
        spdlog::info(
            "game_rule {} altars seed={} total={} on_canopy={} king_on_canopy={}{}",
            rule.name, config->terrain.seed, total, drawn, king_up, mix);
    }
    return true;
}

void place_altars(GameServerGameplayConfig* config, const KernelVec3& entrance) {
    using LevelSite = GameServerGameplayConfig::LevelSite;
    for (GameRuleConfig& rule : config->game_rules) {
        const GameRuleAltarsConfig& altars = rule.altars;
        if (!altars.authored() || altars.rolled.empty()) continue;
        std::vector<const LevelSite*> sites;
        for (const LevelSite& site : config->level_sites) {
            if (site.tag == altars.site) sites.push_back(&site);
        }
        std::size_t total = 0;
        for (const std::uint32_t count : altars.rolled) total += count;
        if (sites.size() != total) {
            throw std::runtime_error(
                "game_rule " + rule.name + " altars: " + std::to_string(total) + " drawn, and the map has " +
                std::to_string(sites.size()) + " places tagged " + altars.site);
        }
        std::uint64_t random_state = stream(config->terrain.seed, 1u);
        // Which function stands on each place: first the ones that go by the
        // way in, then the rest at random.
        constexpr std::size_t kNobody = ~std::size_t{0};
        std::vector<std::size_t> function_at(sites.size(), kNobody);
        std::vector<std::size_t> rest;
        // The walk is round about on a canopy: over to it and up.
        const auto way = [&](std::size_t k) {
            return std::hypot(sites[k]->position.x - entrance.x, sites[k]->position.z - entrance.z) +
                sites[k]->walk_up_meters;
        };
        for (std::size_t f = 0; f < altars.functions.size(); ++f) {
            for (std::uint32_t n = 0; n < altars.rolled[f]; ++n) {
                if (!altars.functions[f].nearest_entrance) {
                    rest.push_back(f);
                    continue;
                }
                std::size_t best = kNobody;
                for (std::size_t k = 0; k < sites.size(); ++k) {
                    if (function_at[k] == kNobody && (best == kNobody || way(k) < way(best))) best = k;
                }
                function_at[best] = f;
            }
        }
        shuffle(&rest, &random_state);
        for (std::size_t& f : function_at) {
            if (f != kNobody) continue;
            f = rest.back();
            rest.pop_back();
        }
        // Each function's rewards in the order they are dealt.
        std::vector<std::vector<const GameRuleRewardConfig*>> deals(altars.functions.size());
        for (std::size_t f = 0; f < altars.functions.size(); ++f) {
            for (const bool guaranteed : {true, false}) {
                std::vector<const GameRuleRewardConfig*> some;
                for (const GameRuleAltarsConfig::Reward& r : altars.functions[f].rewards) {
                    if (r.guaranteed == guaranteed) some.push_back(&r.reward);
                }
                shuffle(&some, &random_state);
                deals[f].insert(deals[f].end(), some.begin(), some.end());
            }
        }
        std::vector<std::size_t> dealt(altars.functions.size(), 0u);
        std::vector<std::uint32_t> opened;
        for (std::size_t k = 0; k < sites.size(); ++k) {
            const LevelSite& site = *sites[k];
            const std::size_t f = function_at[k];
            const GameRuleAltarsConfig::Function& function = altars.functions[f];
            const auto fits = [&](const GameRuleAltarsConfig::Unlock& unlock) {
                return !unlock.node.guards.authored() || !site.on_canopy ||
                    site.platform_radius >= kGuardPlatformMinRadiusMeters;
            };
            std::uint32_t weights = 0;
            for (const GameRuleAltarsConfig::Unlock& u : altars.unlocks) weights += fits(u) ? u.weight : 0u;
            std::uint32_t draw = next_in_range(&random_state, 0u, weights - 1u);
            const GameRuleAltarsConfig::Unlock* unlock = nullptr;
            for (const GameRuleAltarsConfig::Unlock& u : altars.unlocks) {
                if (!fits(u)) continue;
                if (draw < u.weight) {
                    unlock = &u;
                    break;
                }
                draw -= u.weight;
            }
            GameRuleNodeConfig node = unlock->node;
            node.node_id = static_cast<std::uint32_t>(rule.nodes.size() + 1u);
            node.condition_type = GameRuleConditionType::kGroupActivated;
            node.condition_group_id = node.node_id;
            node.optional = true;
            node.has_spawn_effect = true;
            node.spawn.group_id = node.node_id;
            node.spawn.count = 1u;
            node.spawn.entity_template_id = function.entity_template_id;
            node.spawn.position = site.position;
            node.hold_on_canopy = site.on_canopy;
            if (node.hold_ticks > 0u && site.hold_radius > 0.0f) node.hold_radius = site.hold_radius;
            // Its own waves, not the same ones at every altar.
            node.assault.seed += node.node_id;
            node.reward = *deals[f][dealt[f]++ % deals[f].size()];
            opened.push_back(node.node_id);
            spdlog::info(
                "game_rule {} node {}: {} altar at ({:.1f}, {:.2f}, {:.1f}) unlock={} item={}{}",
                rule.name, node.node_id, function.id, site.position.x, site.position.y, site.position.z,
                static_cast<int>(node.unlock()), node.reward.item_ref, site.on_canopy ? " on the canopy" : "");
            rule.nodes.push_back(std::move(node));
        }
        if (altars.after_node_id != 0u) {
            std::vector<std::uint32_t>& next = rule.nodes[altars.after_node_id - 1u].next_node_ids;
            next.insert(next.end(), opened.begin(), opened.end());
        }
    }
}

}  // namespace network_example::game_server
