// The altars drawn from a map's seed (ALTAR_ADJUSTMENT_PLAN AL2), on the test
// level that has them (scene 105) and the levels that play them (14 and 16, the
// Gingerbread King): how many and of what, where each stands and
// how it is unlocked, the same for the same seed; and, with the king moved up
// to the canopy, the altars that share his layer keeping away from him.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/altar_layout.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain_catalog.h"

namespace {

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr const char* kCatalog = "game_server/gameplay_catalog/gameplay_catalog.yaml";
constexpr const char* kLevel = "level_altar_roll_test";
constexpr std::uint32_t kAltarStamp = 5u;
constexpr std::uint32_t kKingStamp = 6u;

float apart(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

// The level's own rule, among the catalog's.
template <typename Config>
auto& rule_of(Config& config) {
    for (auto& rule : config.game_rules)
        if (rule.altars.authored()) return rule;
    std::abort();
}

gs::TerrainCatalogConfig::RequiredOnCanopy& up_of(gs::GameServerGameplayConfig& config, std::uint32_t stamp) {
    for (auto& up : config.terrain.required_on_canopy)
        if (config.terrain.stamp_template_ids[up.stamp] == stamp) return up;
    std::abort();
}

terrain::RequiredStamp& required_of(gs::GameServerGameplayConfig& config, std::uint32_t stamp) {
    for (auto& q : config.terrain.layout.required)
        if (config.terrain.stamp_template_ids[q.stamp] == stamp) return q;
    std::abort();
}

// His stamp given a canopy share, as a level with him up there would write it.
void king_may_go_up(gs::GameServerGameplayConfig* config, int min) {
    gs::TerrainCatalogConfig::RequiredOnCanopy king;
    king.stamp = required_of(*config, kKingStamp).stamp;
    king.count = 1;
    king.min = min;
    king.max = 1;
    king.min_radius = 17.0f;
    king.tag = "king_arena";
    // Before the altars: he picks first.
    config->terrain.required_on_canopy.insert(config->terrain.required_on_canopy.begin(), king);
}

// And the room up there used for one more altar: 5-8, up to three of them on
// the canopy, 40 m apart there. At the 50 m of a level with him on the ground,
// 8 altars found no map for 6 seeds in 153.
void up_to_eight_altars(gs::GameServerGameplayConfig* config) {
    rule_of(*config).altars.total_king_on_canopy = {5u, 8u};
    // Three staffs, three healing and the reveal make 7: the eighth heals too.
    rule_of(*config).altars.functions[1].count.max = 4u;
    required_of(*config, kAltarStamp).count = 8;
    up_of(*config, kAltarStamp).max = 3;
    up_of(*config, kAltarStamp).apart_m = 40.0f;
}

std::vector<std::uint32_t> rolled(gs::GameServerGameplayConfig config, std::int32_t seed, std::int32_t* on_canopy) {
    config.terrain.seed = seed;
    std::string error;
    if (!gs::roll_altars(&config, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(error.empty());
    const auto& up = up_of(config, kAltarStamp);
    *on_canopy = up.drawn;
    std::uint32_t total = 0;
    for (const std::uint32_t n : rule_of(config).altars.rolled) total += n;
    require(up.count == static_cast<std::int32_t>(total));
    return rule_of(config).altars.rolled;
}

// The draw alone, over many seeds: every total and mix the ranges allow comes
// up, none outside them, and never more on the ground than it takes.
void the_draw_keeps_to_its_ranges(const gs::GameServerGameplayConfig& config) {
    std::map<std::uint32_t, int> totals;
    std::set<std::vector<std::uint32_t>> mixes;
    for (int seed = 1; seed <= 600; ++seed) {
        std::int32_t up = 0, again = 0;
        const std::vector<std::uint32_t> n = rolled(config, seed, &up);
        require(rolled(config, seed, &again) == n && again == up);
        require(n.size() == 3u);
        require(n[0] >= 2u && n[0] <= 3u && n[1] >= 1u && n[1] <= 3u && n[2] == 1u);
        const std::uint32_t total = n[0] + n[1] + n[2];
        require(total >= 5u && total <= 7u);
        require(up >= 0 && up <= 2 && static_cast<std::int32_t>(total) - up <= 5);
        ++totals[total];
        mixes.insert(n);
    }
    for (const auto& [total, times] : totals) std::printf("[draw] %u altars: %d of 600 seeds\n", total, times);
    require(totals.size() == 3u);
    for (const auto& [total, times] : totals) require(times > 150 && times < 250);
    // 5: 2+2+1, 3+1+1. 6: 2+3+1, 3+2+1. 7: 3+3+1 alone.
    require(mixes.size() == 5u);

    // The king's own seed-drawn place decides which range is drawn from.
    gs::GameServerGameplayConfig either = config;
    king_may_go_up(&either, 0);
    up_to_eight_altars(&either);
    int eights = 0, kings_up = 0;
    for (int seed = 1; seed <= 600; ++seed) {
        std::int32_t up = 0;
        const std::vector<std::uint32_t> n = rolled(either, seed, &up);
        gs::GameServerGameplayConfig seeded = either;
        seeded.terrain.seed = seed;
        const bool king_up =
            gs::canopy_share(seeded.terrain, up_of(seeded, kKingStamp), seed) == 1;
        const std::uint32_t total = n[0] + n[1] + n[2];
        kings_up += king_up ? 1 : 0;
        eights += total == 8u ? 1 : 0;
        require(total >= 5u && total <= (king_up ? 8u : 7u));
    }
    std::printf("[draw] king on the canopy in %d of 600, 8 altars in %d\n", kings_up, eights);
    require(kings_up > 200 && kings_up < 400 && eights > 0);
}

// What cannot be drawn is refused when the level loads, not on some seed.
void a_level_that_cannot_hold_them_is_refused(const gs::GameServerGameplayConfig& config) {
    const auto why = [&](const std::function<void(gs::GameServerGameplayConfig*)>& change) {
        gs::GameServerGameplayConfig changed = config;
        change(&changed);
        return gs::validate_altars(changed, rule_of(changed).altars);
    };
    require(why([](auto*) {}).empty());
    require(why([](auto* c) { rule_of(*c).altars.most_on_ground = 4u; }).find("for the canopy, which takes 2") != std::string::npos);
    require(why([](auto* c) { rule_of(*c).altars.total.min = 2u; }).find("no mix of functions makes 2") != std::string::npos);
    require(why([](auto* c) { rule_of(*c).altars.total.max = 6u; }).find("must be the most altars, 6") != std::string::npos);
    require(why([](auto* c) { rule_of(*c).altars.stamp_template_id = 99u; }).find("is not in terrain.stamps.require") != std::string::npos);
    require(why([](auto* c) { rule_of(*c).altars.site = "elsewhere"; }).find("canopy tag") != std::string::npos);
    require(why([](auto* c) {
        auto& unlocks = rule_of(*c).altars.unlocks;
        std::erase_if(unlocks, [](const auto& u) { return !u.node.guards.authored(); });
    }).find("small platforms") != std::string::npos);
}

std::string described(const gs::GameServerGameplayConfig& config) {
    std::string out;
    for (const gs::GameRuleNodeConfig& n : rule_of(config).nodes) {
        char line[256];
        std::snprintf(line, sizeof(line), "%u t%u u%d g%zu w%.1f %s x%u (%.2f,%.2f,%.2f) seed %u\n", n.node_id,
            n.spawn.entity_template_id, static_cast<int>(n.unlock()), n.guards.members.size(), n.hold_radius,
            n.reward.item_ref.c_str(), n.reward.count_by_players[3], n.spawn.position.x, n.spawn.position.y,
            n.spawn.position.z, n.assault.seed);
        out += line;
    }
    return out;
}

// Whole levels: every altar a node of its own that opens on arrival, on its
// own place, and the same again from the same seed.
void a_seed_makes_its_altars(const gs::SceneCatalogSource& shipped) {
    for (const std::int32_t seed : {1, 2, 3}) {
        gs::SceneCatalogSource source = shipped;
        source.seed_override = seed;
        const gs::PreparedScene scene = gs::prepare_scene(source, kLevel, 1u);
        if (!scene.ok) std::fprintf(stderr, "seed %d: %s\n", seed, scene.error.c_str());
        require(scene.ok);
        const gs::GameServerGameplayConfig& config = scene.config;
        const gs::GameRuleConfig& rule = rule_of(config);
        std::printf("[seed %d]\n%s", seed, described(config).c_str());
        std::uint32_t total = 0;
        for (const std::uint32_t n : rule.altars.rolled) total += n;
        require(rule.nodes.size() == 2u + total);
        require(rule.nodes[0].next_node_ids.size() == 1u + total);
        std::map<std::uint32_t, std::uint32_t> of_template;
        std::multiset<std::string> items;
        for (std::size_t k = 2; k < rule.nodes.size(); ++k) {
            const gs::GameRuleNodeConfig& node = rule.nodes[k];
            require(node.node_id == k + 1u && node.optional && node.spawn.group_id == node.node_id);
            require(std::count(rule.nodes[0].next_node_ids.begin(), rule.nodes[0].next_node_ids.end(), node.node_id) == 1);
            ++of_template[node.spawn.entity_template_id];
            if (node.reward.type == gs::GameRuleRewardType::kItems) items.insert(node.reward.item_ref);
            require((node.reward.type == gs::GameRuleRewardType::kReveal) == (node.spawn.entity_template_id == 242u));
            if (node.unlock() == gs::GameRuleUnlockType::kHold) require(node.assault.authored && node.hold_radius > 0.0f);
            for (std::size_t other = 1; other < k; ++other)
                require(apart(rule.nodes[other].spawn.position, node.spawn.position) > 12.0f);
        }
        require(of_template[240u] == rule.altars.rolled[0] && of_template[241u] == rule.altars.rolled[1] &&
                of_template[242u] == rule.altars.rolled[2]);
        require(items.count("stateful_weapon_meteor_storm") == 1u && items.count("stateful_weapon_call_lightning") == 1u);
        require(items.count("stateful_weapon_tornado") <= 1u && items.count("stateful_weapon_teleport") == 0u);

        const gs::PreparedScene again = gs::prepare_scene(source, kLevel, 1u);
        require(again.ok && described(again.config) == described(config));
        // A client is given the recipe and not the seed: it makes the same map
        // and leaves the altars to the server.
        const gs::PreparedScene client =
            gs::prepare_scene(shipped, kLevel, 1u, gs::TerrainRole::kClient, scene.recipe_bytes);
        if (!client.ok) std::fprintf(stderr, "client: %s\n", client.error.c_str());
        require(client.ok && rule_of(client.config).nodes.size() == 2u);
        require(terrain::height_grid_hash(client.terrain_heights) == terrain::height_grid_hash(scene.terrain_heights));
    }
}

// The rule on places put there by hand: the marks nearest the way in, a deck
// further than it looks for the walk up, no guards on a pad, guards on a big
// deck now and then, and the stamp's own circle for a hold.
void places_are_dealt_by_rule(const gs::GameServerGameplayConfig& shipped) {
    int guards_on_pad = 0, guards_on_disc = 0, guards_on_ground = 0;
    for (std::int32_t seed = 1; seed <= 300; ++seed) {
        gs::GameServerGameplayConfig config = shipped;
        config.terrain.seed = seed;
        std::string error;
        require(gs::roll_altars(&config, &error));
        std::uint32_t total = 0;
        for (const std::uint32_t n : rule_of(config).altars.rolled) total += n;
        config.level_sites.clear();
        // Right over the way in, but 80 m of spiral up.
        config.level_sites.push_back({"altar_ground", {0.0f, 24.0f, 5.0f}, 0.0f, true, 4.6f, 80.0f});
        config.level_sites.push_back({"altar_ground", {0.0f, 24.0f, 90.0f}, 0.0f, true, 18.0f, 80.0f});
        config.level_sites.push_back({"altar_ground", {0.0f, 0.0f, 40.0f}, 13.0f});
        for (std::uint32_t k = 3; k < total; ++k)
            config.level_sites.push_back({"altar_ground", {60.0f + 10.0f * static_cast<float>(k), 0.0f, 0.0f}, 13.0f});
        config.level_sites.push_back({"king_arena", {0.0f, 0.0f, -80.0f}, 14.0f});
        gs::place_altars(&config, KernelVec3{0.0f, 0.0f, 0.0f});
        const std::vector<gs::GameRuleNodeConfig>& nodes = rule_of(config).nodes;
        require(nodes.size() == 2u + total);
        require(nodes[4].reward.type == gs::GameRuleRewardType::kReveal);
        guards_on_pad += nodes[2].guards.authored() ? 1 : 0;
        guards_on_disc += nodes[3].guards.authored() ? 1 : 0;
        guards_on_ground += nodes[4].guards.authored() ? 1 : 0;
        require(nodes[2].hold_on_canopy && nodes[3].hold_on_canopy && !nodes[4].hold_on_canopy);
        if (nodes[4].hold_ticks > 0u) require(nodes[4].hold_radius == 13.0f);
        if (nodes[2].hold_ticks > 0u) require(nodes[2].hold_radius == 14.0f);
    }
    std::printf("[places] guards on a pad %d, a disc %d, the ground %d of 300\n",
        guards_on_pad, guards_on_disc, guards_on_ground);
    require(guards_on_pad == 0 && guards_on_disc > 80 && guards_on_ground > 80);

    gs::GameServerGameplayConfig short_of = shipped;
    short_of.terrain.seed = 1;
    std::string error, why;
    require(gs::roll_altars(&short_of, &error));
    try {
        gs::place_altars(&short_of, KernelVec3{});
    } catch (const std::exception& e) {
        why = e.what();
    }
    require(why.find("places tagged altar_ground") != std::string::npos);
}

// Same layer, 30 m: with the king on a deck, the altars up there keep away
// from him; those on the ground do not have to.
void altars_keep_off_the_kings_deck(const gs::GameServerGameplayConfig& shipped, float distance) {
    int on_canopy = 0, nearer_on_ground = 0;
    for (const std::int32_t seed : {1, 2, 3, 4}) {
        gs::GameServerGameplayConfig config = shipped;
        config.terrain.seed = seed;
        king_may_go_up(&config, 1);
        up_of(config, kAltarStamp).min = 1;
        require(required_of(config, kAltarStamp).avoid.size() == 1u);
        required_of(config, kAltarStamp).avoid[0].distance_m = distance;
        gs::PreparedTerrain map;
        std::string error;
        if (!gs::prepare_catalog_terrain(&config, {}, gs::TerrainRole::kServer, &map, &error)) {
            std::fprintf(stderr, "seed %d: %s\n", seed, error.c_str());
        }
        require(error.empty());
        gs::place_level_content(&config, map.heights, map.recipe.recipe);
        const auto& nodes = rule_of(config).nodes;
        const gs::GameRuleNodeConfig& king = nodes[1];
        require(king.boss.entity_template_id != 0u && king.hold_on_canopy);
        for (std::size_t k = 2; k < nodes.size(); ++k) {
            const float d = apart(nodes[k].spawn.position, king.spawn.position);
            std::printf("[king up] seed %d node %u %s %.1f m from him\n", seed, nodes[k].node_id,
                nodes[k].hold_on_canopy ? "canopy" : "ground", d);
            if (!nodes[k].hold_on_canopy) {
                nearer_on_ground += d < distance ? 1 : 0;
                continue;
            }
            ++on_canopy;
            require(d >= distance);
        }
    }
    require(on_canopy >= 4 && (distance < 100.0f || nearer_on_ground > 0));
}

// Seeds that draw 8 altars, three of them up, and that 50 m made no map for.
void eight_altars_fit_with_the_king_up(const gs::GameServerGameplayConfig& shipped) {
    int nearer_than_50 = 0;
    for (const std::int32_t seed : {216, 305, 404, 443}) {
        gs::GameServerGameplayConfig config = shipped;
        config.terrain.seed = seed;
        king_may_go_up(&config, 1);
        up_to_eight_altars(&config);
        gs::PreparedTerrain map;
        std::string error;
        if (!gs::prepare_catalog_terrain(&config, {}, gs::TerrainRole::kServer, &map, &error)) {
            std::fprintf(stderr, "seed %d: %s\n", seed, error.c_str());
        }
        require(error.empty());
        gs::place_level_content(&config, map.heights, map.recipe.recipe);
        const auto& nodes = rule_of(config).nodes;
        require(nodes.size() == 2u + 8u && nodes[1].hold_on_canopy);
        std::vector<KernelVec3> up;
        for (std::size_t k = 2; k < nodes.size(); ++k) {
            if (!nodes[k].hold_on_canopy) continue;
            const KernelVec3& at = nodes[k].spawn.position;
            require(apart(at, nodes[1].spawn.position) >= 30.0f);
            for (const KernelVec3& other : up) {
                std::printf("[eight] seed %d canopy altars %.1f m apart\n", seed, apart(at, other));
                require(apart(at, other) >= 40.0f);
                nearer_than_50 += apart(at, other) < 50.0f ? 1 : 0;
            }
            up.push_back(at);
        }
        require(up.size() == 3u);
    }
    require(nearer_than_50 > 0);
}

// The levels that play them: the draw of the test level, what each altar gives
// a party of one to four, the three ways to unlock one, no potions left by a
// hold any more, and the king's altar as it was.
void the_kings_levels_draw_the_same(const gs::GameServerGameplayConfig& test_level) {
    for (const char* level : {"level_forest_boss", "level_forest_boss_random"}) {
        const gs::GameServerGameplayConfig config = gs::load_scene_template_config_from_catalog_file(kCatalog, level);
        require(gs::validate_altars(config, rule_of(config).altars).empty());
        the_draw_keeps_to_its_ranges(config);
        for (std::int32_t seed = 1; seed <= 100; ++seed) {
            std::int32_t up = 0, up_there = 0;
            require(rolled(config, seed, &up) == rolled(test_level, seed, &up_there) && up == up_there);
        }
        const gs::GameRuleConfig& rule = rule_of(config);
        require(rule.hold_drop_count == 0u && rule.nodes.size() == 2u);

        std::map<std::string, std::array<std::uint32_t, 4>> gives;
        std::set<std::string> guaranteed;
        for (const auto& function : rule.altars.functions) {
            for (const auto& r : function.rewards) {
                if (r.reward.type != gs::GameRuleRewardType::kItems) continue;
                gives[r.reward.item_ref] = r.reward.count_by_players;
                if (r.guaranteed) guaranteed.insert(r.reward.item_ref);
            }
        }
        require(gives == (std::map<std::string, std::array<std::uint32_t, 4>>{
            {"stateful_weapon_meteor_storm", {1u, 2u, 2u, 3u}},
            {"stateful_weapon_call_lightning", {1u, 2u, 2u, 3u}},
            {"stateful_weapon_tornado", {1u, 1u, 2u, 2u}},
            {"fungible_demo_potion", {4u, 4u, 8u, 8u}}}));
        require(guaranteed == (std::set<std::string>{"stateful_weapon_meteor_storm", "stateful_weapon_call_lightning"}));

        std::map<gs::GameRuleUnlockType, std::uint32_t> weight;
        for (const auto& u : rule.altars.unlocks) {
            weight[u.node.unlock()] += u.weight;
            require(u.node.patrol_combat == (u.node.unlock() != gs::GameRuleUnlockType::kWait));
            if (u.node.unlock() == gs::GameRuleUnlockType::kWait) require(u.node.wait_ticks == 90u);
        }
        // Every squad says what a client shows it as.
        std::set<std::uint32_t> kinds;
        for (const auto& u : rule.altars.unlocks)
            if (u.node.guards.authored()) kinds.insert(u.node.guards.kind_id);
        require(kinds == (std::set<std::uint32_t>{GAME_SERVER_GUARD_KIND_WARRIOR, GAME_SERVER_GUARD_KIND_MAGE}));
        require(weight[gs::GameRuleUnlockType::kHold] == 2u && weight[gs::GameRuleUnlockType::kGuards] == 2u &&
                weight[gs::GameRuleUnlockType::kWait] == 1u && weight.size() == 3u);

        const gs::GameRuleNodeConfig& king = rule.nodes[1];
        require(king.hold_ticks == 2700u && king.hold_radius == 14.0f && king.patrol_combat);
        require(king.boss.entity_template_id != 0u && king.boss.time_limit_ticks == 11700u &&
                king.boss.distance_meters == 14.0f && king.boss.must_defeat);
        require(king.reward.type == gs::GameRuleRewardType::kNone);
    }
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::load_scene_template_config_from_catalog_file(kCatalog, kLevel);
    the_draw_keeps_to_its_ranges(config);
    a_level_that_cannot_hold_them_is_refused(config);
    places_are_dealt_by_rule(config);
    the_kings_levels_draw_the_same(config);
    gs::SceneCatalogSource source;
    source.catalog_file = kCatalog;
    a_seed_makes_its_altars(source);
    altars_keep_off_the_kings_deck(config, 30.0f);
    // Far enough that seed 1's second altar (53 m) has to go elsewhere.
    altars_keep_off_the_kings_deck(config, 100.0f);
    eight_altars_fit_with_the_king_up(config);
    std::printf("altar_layout_test passed\n");
    return 0;
}
