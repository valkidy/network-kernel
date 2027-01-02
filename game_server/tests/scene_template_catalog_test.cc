// Scene templates in the catalog (docs/SCENE_TABLE_PLAN.md S2).
//
// - The shipping bundle: the root (the camp) lists the templates but does not
//   resolve them; a template resolves into a whole config with its own map,
//   no mission, the root's scene ids, and a recipe cooked into the bundle
//   that composes a different map from the camp's.
// - Edited copies of the catalog on disk: what a template must and must not
//   say, the version it needs, and that the catalog hash follows the
//   templates although the root never loads them.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <array>
#include <iterator>
#include <map>
#include <utility>
#include <sstream>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_zoning.h"
#include "game_server/src/terrain_catalog.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "scene_template_catalog_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

constexpr const char* kEntry = "gameplay_catalog.yaml";
constexpr const char* kLevel = "level_terrain_seed2";

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    require(in.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string shipping_yaml() {
    std::ifstream in("game_server/gameplay_catalog/gameplay_catalog.yaml");
    require(in.good());
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const std::size_t at = text.find(from);
    require(at != std::string::npos);
    text.replace(at, from.size(), to);
    return text;
}

// `text` without its top-level `key:` block (the key line and the indented or
// blank lines under it), wherever it sits; unchanged if it has none.
std::string without_key(const std::string& text, const std::string& key) {
    std::string out;
    bool dropping = false;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        end = end == std::string::npos ? text.size() : end + 1u;
        const std::string line = text.substr(at, end - at);
        at = end;
        const bool top = !line.empty() && line[0] != ' ' && line[0] != '\n';
        if (top) dropping = line.rfind(key + ":", 0) == 0;
        if (!dropping) out += line;
    }
    return out;
}

// Whether `config` places a prop of the entity template `name`.
bool has_prop(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const gs::EntityTemplateConfig& t : config.entity_templates) {
        if (t.name != name) continue;
        for (const gs::ScenePropConfig& prop : config.scene_props) {
            if (prop.entity_template_id == t.actor_template_id) return true;
        }
    }
    return false;
}

// The catalog from a directory: the root yaml and the level files as given,
// next to links to the real catalog's other folders (its paths are relative
// to the catalog, like the bundle's).
using LevelFiles = std::map<std::string, std::string>;

LevelFiles shipping_levels() {
    namespace fs = std::filesystem;
    LevelFiles files;
    for (const fs::directory_entry& e : fs::directory_iterator("game_server/gameplay_catalog/scene_templates")) {
        std::ifstream in(e.path());
        std::stringstream text;
        text << in.rdbuf();
        files[e.path().filename().string()] = text.str();
    }
    require(!files.empty());
    return files;
}

// The library these checks are written for: the first four shipped stamps,
// untagged. Stamps added since (an altar's, a king's) are left out, so adding
// one to the catalog changes nothing here.
std::filesystem::path four_stamps() {
    namespace fs = std::filesystem;
    const char* tmp = std::getenv("TEST_TMPDIR");
    const fs::path dir = fs::path(tmp != nullptr ? tmp : "/tmp") / "four_stamps";
    static bool copied = false;
    if (!copied) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        for (const fs::directory_entry& e : fs::directory_iterator(fs::absolute("game_server/gameplay_catalog/stamp_templates"))) {
            const std::string name = e.path().filename().string();
            if (name[0] >= '1' && name[0] <= '4' && name[1] == '_') fs::copy_file(e.path(), dir / name);
        }
        copied = true;
    }
    return dir;
}

std::string write_catalog(const std::string& yaml, const LevelFiles& levels) {
    namespace fs = std::filesystem;
    const char* tmp = std::getenv("TEST_TMPDIR");
    const fs::path dir = fs::path(tmp != nullptr ? tmp : "/tmp") / "scene_template_catalog";
    static bool linked = false;
    if (!linked) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        for (const fs::directory_entry& e : fs::directory_iterator(fs::absolute("game_server/gameplay_catalog"))) {
            if (e.is_directory() && e.path().filename() != "scene_templates") {
                fs::create_directory_symlink(
                    e.path().filename() == "stamp_templates" ? four_stamps() : e.path(), dir / e.path().filename());
            }
        }
        linked = true;
    }
    fs::remove_all(dir / "scene_templates");
    fs::create_directories(dir / "scene_templates");
    for (const auto& [name, text] : levels) {
        std::ofstream(dir / "scene_templates" / name) << text;
    }
    const fs::path file = dir / "catalog.yaml";
    { std::ofstream(file) << yaml; }
    return file.string();
}

bool loads(const std::string& yaml, const LevelFiles& levels, std::string* why, std::uint64_t* hash = nullptr) {
    try {
        const gs::GameServerGameplayConfig config =
            gs::load_gameplay_config_from_catalog_file(write_catalog(yaml, levels));
        if (hash != nullptr) *hash = config.weapons.catalog_hash;
        return true;
    } catch (const std::exception& e) {
        *why = e.what();
        return false;
    }
}

void refused(const std::string& yaml, const LevelFiles& levels, const std::string& expected) {
    std::string why;
    require(!loads(yaml, levels, &why));
    std::printf("refused: %s\n", why.substr(0, why.find(": /")).c_str());
    require(why.find(expected) != std::string::npos);
}

void bundle_templates() {
    const std::vector<std::uint8_t> bundle = read_file("game_server/gameplay_catalog_bundle/bundle.zip");
    const auto size = static_cast<std::uint32_t>(bundle.size());

    // The default entry starts on the initial camp: nothing hostile.
    const gs::GameServerGameplayConfig root = gs::load_gameplay_config_from_bundle_memory(bundle.data(), size, kEntry);
    require(root.weapons.catalog_version == 21u);
    require(root.scene_template.empty());
    require(root.start_scene == "initial_camp");
    require(root.preload_director_template_ids.empty());
    require(root.patrols.empty());
    require(root.scene_props.size() == 3u);  // camp, level terminal, network terminal
    // 0 the camp, 15 the boss demo's camp, levels 1-3, 8-14 and 16 (desert and highland at 648 and 1440
    // m, 12 the forest at 648 m, 13 forest alone at 216 m, 14 the boss demo, 16 it on a random map, 17 the forest level, 18 the test level; 4-7, the
    // painted random levels, are retired and their ids left unused), 100-107 the test maps. The camp's
    // demo.levels lists 14, 16, 17, 18 and 107 alone (issue 13), so only they are levels from it.
    require(root.scene_templates.size() == 23u);
    for (const gs::SceneTemplateRef& t : root.scene_templates) {
        require(t.id < 4u || t.id > 7u);
        require(t.is_level == (t.id == 14u || t.id == 16u || t.id == 17u || t.id == 18u || t.id == 107u));
    }
    {
        // 104, the camp without demo.levels: every level is one.
        const gs::GameServerGameplayConfig all = gs::load_gameplay_config_from_bundle_memory(
            bundle.data(), size, "gameplay_catalog.scene_104.yaml");
        for (const gs::SceneTemplateRef& t : all.scene_templates) {
            require(t.is_level == ((t.id >= 1u && t.id <= 3u) || (t.id >= 8u && t.id <= 14u) || t.id == 16u ||
                t.id == 17u || t.id == 18u || t.id == 107u));
        }
    }
    // In id order, which is what goes on the wire -- not the directory's
    // lexical order, which puts 100_ before 1_.
    for (std::size_t i = 1; i < root.scene_templates.size(); ++i) {
        require(root.scene_templates[i - 1].id < root.scene_templates[i].id);
    }
    // Each template loads as itself. Sorting the loaded files by id once
    // overwrote one template's YAML with another's (YAML::Node assignment
    // writes through), and level_terrain_seed2 and level_random (now 103) both came
    // out as placed_terrain_test, as soon as the ids stopped listing in order.
    const auto terrain_of = [&](const char* name) {
        return gs::load_scene_template_config_from_bundle_memory(bundle.data(), size, kEntry, name).terrain;
    };
    require(terrain_of("level_terrain_seed2").recipe_entry_path == "terrain/level_terrain_seed2.nktr");
    require(terrain_of("placed_terrain_test").recipe_entry_path == "terrain/placed_terrain_test.nktr");
    require(terrain_of("kernel_terrain_test").recipe_entry_path == "terrain/gameplay_catalog.nktr");
    {
        const gs::TerrainCatalogConfig terrain = terrain_of("random_terrain_test");
        require(terrain.seed == gs::kTerrainSeedRandom);
        require(terrain.base.cells_x == 720 && terrain.base.cells_z == 720);
    }
    require(root.scene_templates[1].id == 1u && root.scene_templates[1].name == kLevel);
    require(root.scene_templates[2].id == 2u && root.scene_templates[3].id == 3u);
    require(root.scene_templates[1].display_name == "Terrain test (seed 2)");
    require(root.scene_templates[3].description == "One nest and the warband.");
    require(!root.scene_templates[1].overlay_yaml.empty());

    // Template 100, the map the tests were written against, plays the root's mission.
    const gs::GameServerGameplayConfig mission =
        gs::load_gameplay_config_from_bundle_memory(bundle.data(), size, "gameplay_catalog.scene_100.yaml");
    require(mission.start_scene == "composed_mesh_test");
    require(!mission.preload_director_template_ids.empty());
    require(mission.weapons.catalog_hash != root.weapons.catalog_hash);

    // Template 15, the boss demo's camp: its own inventory, and the root keeps its own.
    {
        const gs::GameServerGameplayConfig demo =
            gs::load_gameplay_config_from_bundle_memory(bundle.data(), size, "gameplay_catalog.scene_15.yaml");
        const auto player = std::find_if(demo.entity_templates.begin(), demo.entity_templates.end(),
            [](const gs::EntityTemplateConfig& t) { return t.name == "player"; });
        require(player != demo.entity_templates.end());
        require(player->inventory_slots.size() == 1u);
        require(player->inventory_slots[0].item_template_id == 3043u);
        require(player->inventory_slots[0].quantity == 4u);
        // Its own weapons too: the Lesser Meteor Storm is the demo's alone.
        const auto weapons_of = [](const gs::EntityTemplateConfig& t) {
            return std::vector<std::uint32_t>(
                t.weapon_ids.begin(), t.weapon_ids.begin() + t.weapon_slot_count);
        };
        require(weapons_of(*player) == (std::vector<std::uint32_t>{0u, 25u, 32u, 30u, 31u}));
        require(player->active_weapon_slot == 0u);
        const auto root_player = std::find_if(root.entity_templates.begin(), root.entity_templates.end(),
            [](const gs::EntityTemplateConfig& t) { return t.name == "player"; });
        require(root_player != root.entity_templates.end());
        require(weapons_of(*root_player) == (std::vector<std::uint32_t>{0u, 25u, 30u}));
        require(demo.weapons.definitions[32].reserve_magazines == 1u);
        // The initial camp is where weapons are tried out (2026-12-10), so it
        // has the demo's bottomless reserve too.
        require(demo.weapons.definitions[0].reserve_magazines == 65535u);
        require(root.weapons.definitions[0].reserve_magazines == 65535u);
    }
    // Nothing lies on the camp's ground (the Jump staff went 2026-12-26: the
    // player starts with one).
    require(root.scene_items.empty());

    const gs::GameServerGameplayConfig level =
        gs::load_scene_template_config_from_bundle_memory(bundle.data(), size, kEntry, kLevel);
    require(level.scene_template == kLevel);
    require(level.terrain.enabled);
    require(level.terrain.seed == 2);
    require(level.terrain.recipe_entry_path == "terrain/level_terrain_seed2.nktr");
    require(level.preload_director_template_ids.empty());
    require(level.patrols.empty());
    require(level.scene_props.empty());
    require(level.agent_routes.empty());
    require(level.player.has_spawn_position);
    require(level.static_collision_scene.scene_id == root.static_collision_scene.scene_id);
    require(level.static_collision_scene.collider_id == root.static_collision_scene.collider_id);
    require(level.weapons.catalog_hash != root.weapons.catalog_hash);
    require(level.entity_templates.size() == root.entity_templates.size());
    require(level.weapons.definitions.size() == root.weapons.definitions.size());

    // A level with its own rule and patrols.
    const gs::GameServerGameplayConfig patrol =
        gs::load_scene_template_config_from_bundle_memory(bundle.data(), size, kEntry, "level_composed_patrol");
    require(patrol.preload_director_template_ids.size() == 1u);
    require(patrol.entity_templates.size() == root.entity_templates.size() + 1u);
    const auto rule = std::find_if(patrol.game_rules.begin(), patrol.game_rules.end(), [&](const gs::GameRuleConfig& r) {
        return r.director_template_id == patrol.preload_director_template_ids[0];
    });
    require(rule != patrol.game_rules.end() && rule->nodes.size() == 2u);
    require(rule->nodes[1].has_spawn_effect);
    require(patrol.patrols.size() == 1u && patrol.patrols[0].id == 1u);

    // The boss demo's patrol is paid for in points (R4): an income curve that
    // rises to 12:00 and squad cards that unlock over the level.
    const gs::GameServerGameplayConfig boss =
        gs::load_scene_template_config_from_bundle_memory(bundle.data(), size, kEntry, "level_forest_boss");
    require(boss.patrols.size() == 1u && boss.patrols[0].stages.empty());
    const gs::PatrolDefinitionConfig& boss_patrol = boss.patrols[0];
    require(boss_patrol.trigger == gs::PatrolSpawnTrigger::kPointBudget);
    const gs::PatrolPointBudgetConfig& points = boss_patrol.point_budget;
    const std::uint32_t minute = 60u * 30u;
    require(points.income.size() == 4u);
    require(points.income.front().at_ticks == 0u && points.income.back().at_ticks == 12u * minute);
    for (std::size_t i = 1; i < points.income.size(); ++i) {
        require(points.income[i].points_per_second > points.income[i - 1].points_per_second);
        require(points.income[i].live_points > points.income[i - 1].live_points);
    }
    // The mages come in four, so mage_cover and elite are a card per kind; the
    // horde is the elite's price in gingerbread alone, from when it unlocks.
    require(points.cards.size() == 12u);
    const auto card_named = [&](const std::string& name) -> const gs::PatrolSquadCard& {
        const auto found = std::find_if(points.cards.begin(), points.cards.end(),
            [&](const gs::PatrolSquadCard& card) { return card.name == name; });
        require(found != points.cards.end());
        return *found;
    };
    const gs::PatrolSquadCard& horde = card_named("horde");
    const gs::PatrolSquadCard& elite = card_named("elite_fire");
    require(horde.core.empty() && horde.weight == 24u);
    require(horde.from_ticks == elite.from_ticks);
    require(gs::patrol_card_min_cost(horde) == gs::patrol_card_min_cost(elite));
    require(gs::patrol_card_full_cost(horde) == gs::patrol_card_full_cost(elite));
    const gs::PatrolSquadCard& cavalry = card_named("cavalry");
    require(cavalry.fill.mount_template_id == 48u && cavalry.fill.entity_template_id == 29u);
    require(gs::patrol_card_min_cost(cavalry) == points.bank_points);
    require(gs::patrol_card_agents(cavalry, 3u) == 6u);
    // Six agents' room for three of them; five is no card at all.
    require(gs::patrol_card_fill(cavalry, 28.0f, 28.0f, 28.0f, 7u) == 3u);
    require(!gs::patrol_card_fill(cavalry, 28.0f, 28.0f, 28.0f, 5u).has_value());
    require(points.cards.front().from_ticks == 0u);
    for (const gs::PatrolSquadCard& card : points.cards) {
        require(gs::patrol_card_min_cost(card) <= points.bank_points);
    }
    require(points.combat_income_share == 0.5f && points.combat_exit_ticks == 300u);
    const auto boss_rule = std::find_if(boss.game_rules.begin(), boss.game_rules.end(), [&](const gs::GameRuleConfig& r) {
        return r.director_template_id == boss.preload_director_template_ids.at(0);
    });
    require(boss_rule != boss.game_rules.end());
    // No countdown and no last patrol stage (issue 5, R4): the way home opens
    // with the king's altar's charge (R3, ROR2's rules), beside which the king
    // is fought. Every hold is a patrol combat zone; the boss's the widest.
    // Defeat the King (issue 19): every altar but the king's is optional, and
    // all open with the arrival. Those are drawn from the seed when the map is
    // made (altar_layout_test), so here they are only what they are drawn from.
    std::size_t boss_nodes = 0;
    std::size_t combat_nodes_shipped = 0;
    for (const gs::GameRuleNodeConfig& node : boss_rule->nodes) {
        require(!node.patrols_last_stage);
        require(node.condition_type != gs::GameRuleConditionType::kCountdown);
        require(node.patrol_combat == (node.hold_ticks > 0u));
        combat_nodes_shipped += node.patrol_combat ? 1u : 0u;
        require(node.next_node_ids.empty() == (node.hold_ticks > 0u));
        if (node.boss.entity_template_id == 0u) {
            require(!node.optional && node.hold_ticks == 0u);
            continue;
        }
        ++boss_nodes;
        require(!node.optional);
        require(node.condition_type == gs::GameRuleConditionType::kGroupActivated);
        // The king stays longer than the charge takes (issue 3): 6:30.
        require(node.hold_ticks == 90u * 30u && node.boss.time_limit_ticks == 390u * 30u);
        require(node.boss.combat_radius > node.hold_radius);
        require(node.boss.must_defeat && node.boss.exit_gate_distance_meters == 8.0f);
        require(node.boss.after_charge_income.authored && node.boss.after_charge_income.max > 1.0f);
        require(node.boss.after_charge_assault.authored &&
                node.boss.after_charge_assault.portal_template_id != 0u);
    }
    require(boss_nodes == 1u && combat_nodes_shipped == 1u);
    // The king's altar opens with the arrival, beside the altars.
    require(boss_rule->nodes.front().next_node_ids.size() == 1u);
    require(boss_rule->altars.authored() && boss_rule->altars.after_node_id == boss_rule->nodes.front().node_id);
    require(boss_rule->altars.total.min == 5u && boss_rule->altars.total.max == 7u);
    for (const auto& unlock : boss_rule->altars.unlocks) {
        require(!unlock.node.patrols_last_stage);
        require(unlock.node.patrol_combat == (unlock.node.hold_ticks > 0u || unlock.node.guards.authored()));
    }
    // No exit stamp: the way home stands by the king's altar (issue 24).
    for (const gs::terrain::RequiredStamp& q : boss.terrain.layout.required) {
        require(boss.terrain.stamp_template_ids.at(q.stamp) != 8u && q.near_stamp < 0);
    }

    // Patrol areas move with the slot.
    gs::GameServerGameplayConfig moved = patrol;
    moved.patrols[0].area.center = KernelVec3{5.0f, 1.0f, 7.0f};
    gs::offset_scene_config(&moved, 2u);
    require(moved.patrols.size() == 1u);
    require(moved.patrols[0].area.center.x == 5.0f + 2.0f * gs::kSceneSlotSpacing);
    require(moved.patrols[0].area.center.z == 7.0f);

    bool unknown_refused = false;
    try {
        gs::load_scene_template_config_from_bundle_memory(bundle.data(), size, kEntry, "no_such_level");
    } catch (const std::exception&) {
        unknown_refused = true;
    }
    require(unknown_refused);

    // The cooked recipe composes, and it is not the camp's map.
    gs::GameServerGameplayConfig level_for_prepare = level;
    const std::vector<std::uint8_t> level_recipe =
        gs::read_cooked_terrain_recipe(bundle.data(), size, level.terrain);
    require(!level_recipe.empty());
    gs::PreparedTerrain level_map;
    std::string error;
    require(gs::prepare_catalog_terrain(&level_for_prepare, level_recipe, gs::TerrainRole::kClient, &level_map, &error));
    require(!level_map.generated);

    gs::GameServerGameplayConfig terrain_camp = gs::load_gameplay_config_from_bundle_memory(
        bundle.data(), size, "gameplay_catalog.scene_101.yaml");
    const std::vector<std::uint8_t> camp_recipe =
        gs::read_cooked_terrain_recipe(bundle.data(), size, terrain_camp.terrain);
    gs::PreparedTerrain camp_map;
    require(gs::prepare_catalog_terrain(&terrain_camp, camp_recipe, gs::TerrainRole::kClient, &camp_map, &error));
    require(level_map.recipe.heights_hash != camp_map.recipe.heights_hash);
    std::printf("bundle %zu B, level recipe %zu B\n", bundle.size(), level_recipe.size());
}

// Every template that can start a session has an entry of its own, which
// plays exactly what asking for that start scene does; a random terrain has
// none (docs/START_SCENE_PLAN.md).
void start_scene_entries() {
    const std::vector<std::uint8_t> bundle = read_file("game_server/gameplay_catalog_bundle/bundle.zip");
    const auto size = static_cast<std::uint32_t>(bundle.size());
    for (const std::uint16_t id : {0, 1, 2, 3, 100, 101}) {
        const std::string entry = "gameplay_catalog.scene_" + std::to_string(id) + ".yaml";
        const gs::GameServerGameplayConfig from_entry = gs::load_gameplay_config_from_bundle_memory(bundle.data(), size, entry);
        const gs::GameServerGameplayConfig asked = gs::load_start_scene_config_from_bundle_memory(bundle.data(), size, kEntry, id);
        require(!from_entry.start_scene.empty() && from_entry.start_scene == asked.start_scene);
        require(from_entry.weapons.catalog_hash == asked.weapons.catalog_hash);
    }
    require(gs::load_gameplay_config_from_bundle_memory(bundle.data(), size, "gameplay_catalog.scene_0.yaml").weapons.catalog_hash ==
        gs::load_gameplay_config_from_bundle_memory(bundle.data(), size, kEntry).weapons.catalog_hash);
    // The random terrains (the biome levels 8-11 and the test map 103) have
    // none; 4-7 are retired and have nothing at all.
    for (const std::uint16_t id : {4, 5, 6, 7, 8, 9, 10, 11, 103}) {
        bool random_has_none = false;
        try {
            // The file itself, not a load: loading a random start scene throws too.
            gs::load_gameplay_bundle_entry_bytes(
                bundle.data(), size, "gameplay_catalog.scene_" + std::to_string(id) + ".yaml");
        } catch (const std::exception&) {
            random_has_none = true;
        }
        require(random_has_none);
    }
    std::printf("start scene entries: 0, 1, 2, 3, 100, 101 each play their template; 4-11 and 103 have none\n");
}

void catalog_rules() {
    const std::string yaml = shipping_yaml();
    const LevelFiles levels = shipping_levels();
    const std::string seed2 = "1_scene_level_terrain_seed2.yaml";
    std::string why;
    std::uint64_t shipping_hash = 0;
    require(loads(yaml, levels, &why, &shipping_hash));

    const auto with = [&](const std::string& file, const std::string& text) {
        LevelFiles edited = levels;
        edited[file] = text;
        return edited;
    };
    const std::string level = levels.at(seed2);

    // The root never reads a level's files: a level naming a ground map that
    // does not exist still loads the catalog. Only resolving it fails.
    const LevelFiles missing = with(seed2, replaced(level, "terrain_assets/ground_0001.nkgl", "terrain_assets/missing.nkgl"));
    std::uint64_t missing_hash = 0;
    require(loads(yaml, missing, &why, &missing_hash));
    bool resolve_failed = false;
    try {
        gs::load_scene_template_config_from_catalog_file(write_catalog(yaml, missing), kLevel);
    } catch (const std::exception&) {
        resolve_failed = true;
    }
    require(resolve_failed);

    // The hash follows the levels as written.
    require(missing_hash != shipping_hash);
    std::uint64_t seed3_hash = 0;
    require(loads(yaml, with(seed2, replaced(level, "seed: 2\n", "seed: 3\n")), &why, &seed3_hash));
    require(seed3_hash != shipping_hash);
    std::uint64_t again = 0;
    require(loads(yaml, levels, &why, &again));
    require(again == shipping_hash);

    refused(replaced(yaml, "catalog_version: 21", "catalog_version: 18"), levels, "catalog_version 20");
    refused(yaml, with(seed2, replaced(level, "preload_directors: []\n", "")), "needs preload_directors");
    refused(yaml, with(seed2, replaced(level, "name: level_terrain_seed2\n", "name: Level-Two\n")), "lower-case");
    refused(yaml, with(seed2, replaced(level, "name: level_terrain_seed2\n", "name: other_name\n")), "must be named");
    refused(yaml, with(seed2, replaced(level, "id: 1\n", "id: 70000\n")), "0..65535");
    refused(yaml, with(seed2, level + "unknown_key: 1\n"), "unknown_key");
    const std::string boss = "14_scene_level_forest_boss.yaml";
    // It requires stamps 5-7; this library has 1-4 (four_stamps).
    const std::string altars = "{id: 4, count: 3, apart: 70.0, canopy: {min: 0, max: 2, tag: altar_ground, min_radius: 4.5, apart: 50.0}}";
    // The shipped level draws its altars from the seed (altar_layout_test plays
    // those rules). Below they are three written out by hand instead, the older
    // way of writing one (hold_ticks, hold_reward, hold_drops), which still loads.
    const std::string& shipped_boss = levels.at(boss);
    const std::string boss_yaml = [&] {
        const auto swap = [](std::string* text, const std::string& from, const std::string& to, const std::string& by) {
            const std::size_t at = text->find(from);
            const std::size_t end = text->find(to, at);
            require(at != std::string::npos && end != std::string::npos);
            text->replace(at, end - at, by);
        };
        const auto by_hand = [](const char* id, const char* staff, const char* assault) {
            const std::string name(id);
            return "    - id: " + name + "\n      optional: true\n      on_activate:\n"
                "        - {type: spawn_group, group: " + name + ", count: 1, entity_template: mission_altar, at: [{site: altar_ground, index: 0}]}\n"
                "      condition: {type: group_activated, group: " + name + ", hold_ticks: 1350, hold_radius: 14.0, hold_reward: " + staff + "}\n"
                "      patrol_combat: true\n      assault: " + assault + "\n";
        };
        std::string text = replaced(replaced(shipped_boss, "{id: 7,", "{id: 1,"), "{id: 6, apart", "{id: 3, apart");
        swap(&text, "{id: 5, count: 7,", "\n", altars);
        swap(&text, "  # Who comes out for `unlock", "  nodes:\n", "");
        text = replaced(text, "game_rule:\n", "game_rule:\n  hold_drops: {item: fungible_demo_potion, count: 2}\n");
        text = replaced(text, "      next: [king]\n", "      next: [king, altar_1, altar_2, altar_3]\n" +
            by_hand("altar_1", "stateful_weapon_fire_ball", "{use: altar_squad, seed: 101}") +
            by_hand("altar_2", "stateful_weapon_call_lightning", "altar_squad") +
            by_hand("altar_3", "stateful_weapon_tornado", "{use: altar_squad, seed: 103}"));
        return text;
    }();
    // A level's mission is read when the level is asked for.
    std::string stage_why;
    try {
        (void)gs::load_scene_template_config_from_catalog_file(
            write_catalog(yaml, with(boss,
                replaced(boss_yaml, "      assault: altar_squad\n",
                    "      assault: altar_squad\n      patrol_stage: first\n"))),
            "level_forest_boss");
    } catch (const std::exception& e) {
        stage_why = e.what();
    }
    require(stage_why.find("patrol_stage must be last") != std::string::npos);
    // patrol_combat marks a hold as a fight for point-budget patrols, and
    // only a hold: a node without one has nowhere to stand.
    const gs::GameServerGameplayConfig marked = gs::load_scene_template_config_from_catalog_file(
        write_catalog(yaml, with(boss, boss_yaml)),
        "level_forest_boss");
    std::size_t combat_nodes = 0;
    for (const gs::GameRuleConfig& rule : marked.game_rules) {
        for (const gs::GameRuleNodeConfig& node : rule.nodes) {
            combat_nodes += node.patrol_combat ? 1u : 0u;
            require(!node.patrol_combat || node.hold_ticks > 0u);
        }
    }
    require(combat_nodes == 4u);
    std::string combat_why;
    try {
        (void)gs::load_scene_template_config_from_catalog_file(
            write_catalog(yaml, with(boss,
                replaced(boss_yaml, "      next: [king, altar_1, altar_2, altar_3]\n",
                    "      patrol_combat: true\n      next: [king, altar_1, altar_2, altar_3]\n"))),
            "level_forest_boss");
    } catch (const std::exception& e) {
        combat_why = e.what();
    }
    require(combat_why.find("patrol_combat needs a hold") != std::string::npos);
    // boss: beside a hold only, an agent with health, a time limit (R3); the
    // ROR2 rules' must_defeat, exit_gate and after_charge (issue 24).
    const std::size_t boss_from = boss_yaml.find("      boss:\n");
    const std::string king_boss = boss_yaml.substr(
        boss_from, boss_yaml.find("      # The whole fight is combat", boss_from) - boss_from);
    for (const auto& [from, to, expected] : std::initializer_list<std::array<const char*, 3>>{
             {king_boss.c_str(), "      boss: {entity_template: mission_altar, time_limit_ticks: 9000}\n", "must be an agent with health"},
             {king_boss.c_str(), "      boss: {entity_template: gingerbread_king}\n", "needs entity_template and time_limit_ticks"},
             {king_boss.c_str(), "      boss: {entity_template: gingerbread_king, time_limit_ticks: 9000, distance: -1}\n", "distance and combat_radius"},
             {king_boss.c_str(), "      boss: {entity_template: gingerbread_king, time_limit_ticks: 9000, phases: 3}\n", "phases"},
             {king_boss.c_str(), "      boss: {entity_template: gingerbread_king, time_limit_ticks: 9000, exit_gate: {distance: -1}}\n",
              "exit_gate needs a distance"},
             {king_boss.c_str(),
              "      boss: {entity_template: gingerbread_king, time_limit_ticks: 9000, after_charge: {income_share: {start: 1.0, max: 0.5}}}\n",
              "after_charge.income_share needs"},
             {king_boss.c_str(),
              "      boss: {entity_template: gingerbread_king, time_limit_ticks: 9000, after_charge: {income_share: {start: 0.5, step: 0.25}}}\n",
              "after_charge.income_share needs"},
             {king_boss.c_str(), "      boss: {entity_template: gingerbread_king, time_limit_ticks: 9000, after_charge: {doors: 1}}\n",
              "doors"},
             {"      next: [king, altar_1, altar_2, altar_3]\n",
              "      boss: {entity_template: gingerbread_king, time_limit_ticks: 9000}\n      next: [king, altar_1, altar_2, altar_3]\n",
              "boss needs a hold"}}) {
        std::string boss_why;
        try {
            (void)gs::load_scene_template_config_from_catalog_file(
                write_catalog(yaml, with(boss, replaced(boss_yaml, from, to))), "level_forest_boss");
        } catch (const std::exception& e) {
            boss_why = e.what();
        }
        if (boss_why.find(expected) == std::string::npos) std::fprintf(stderr, "boss refusal: %s\n", boss_why.c_str());
        require(boss_why.find(expected) != std::string::npos);
    }
    // demo.weapons arms the player: at most the 8 its weapon container holds
    // (WA4, 2026-12-26; 4 before).
    {
        const std::string demo = "15_scene_demo_camp.yaml";
        const auto demo_why = [&](const char* weapons) {
            try {
                (void)gs::load_scene_template_config_from_catalog_file(
                    write_catalog(yaml, with(demo, replaced(levels.at(demo), "weapons: [0, 25, 32, 30, 31]", weapons))),
                    "demo_camp");
            } catch (const std::exception& e) {
                return std::string(e.what());
            }
            return std::string();
        };
        require(demo_why("weapons: [0, 25, 30, 13, 14, 26, 29, 31]").empty());
        require(demo_why("weapons: [0, 25, 30, 13, 14, 26, 29, 31, 15]").find("demo.weapons needs 1 to 8") != std::string::npos);
    }
    // An altar's own staff (K7-4) and the potions every hold leaves (issue 25).
    for (const auto& [from, to, expected] : std::initializer_list<std::array<const char*, 3>>{
             {"hold_drops: {item: fungible_demo_potion, count: 2}", "hold_rewards: [stateful_weapon_fire_ball]", "hold_rewards"},
             {"hold_drops: {item: fungible_demo_potion, count: 2}", "hold_drops: {item: fungible_demo_potion, count: 0}", "count must be 1..8"},
             {"hold_drops: {item: fungible_demo_potion, count: 2}", "hold_drops: {item: no_such_item, count: 2}", "hold_drops names no item"},
             {"hold_drops: {item: fungible_demo_potion, count: 2}", "hold_drops: {item: fungible_demo_potion}", "needs item and count"},
             {"hold_reward: stateful_weapon_fire_ball}", "hold_reward: fungible_demo_potion}", "hold_reward names no weapon item"}}) {
        std::string rule_why;
        try {
            (void)gs::load_scene_template_config_from_catalog_file(
                write_catalog(yaml, with(boss, replaced(boss_yaml, from, to))), "level_forest_boss");
        } catch (const std::exception& e) {
            rule_why = e.what();
        }
        if (rule_why.find(expected) == std::string::npos) std::fprintf(stderr, "game rule refusal: %s\n", rule_why.c_str());
        require(rule_why.find(expected) != std::string::npos);
    }
    // An altar's components (ALTAR_ADJUSTMENT_PLAN AL1): unlock and reward, in
    // any mix, beside altars still written the old way.
    {
        const std::string squads =
            "  guard_squads:\n"
            "    altar_warriors: {portal: reinforcement_portal, members: [{entity_template: gingerbread_warrior, count: 3}], "
            "distance: {min_meters: 9.0, max_meters: 12.0}, leash: {meters: 25.0, ticks: 240}}\n"
            "  nodes:\n    - id: arrive\n";
        const std::string old_altar =
            "      condition: {type: group_activated, group: altar_2, hold_ticks: 1350, hold_radius: 14.0, hold_reward: stateful_weapon_call_lightning}\n"
            "      patrol_combat: true\n"
            "      assault: altar_squad\n";
        const std::string with_squads = replaced(boss_yaml, "  nodes:\n    - id: arrive\n", squads);
        const auto altar_2 = [&](const std::string& components) {
            return write_catalog(yaml, with(boss, replaced(with_squads, old_altar,
                "      condition: {type: group_activated, group: altar_2}\n" + components)));
        };
        const auto rule_of = [](const gs::GameServerGameplayConfig& config) {
            const auto rule = std::find_if(config.game_rules.begin(), config.game_rules.end(), [&](const gs::GameRuleConfig& r) {
                return r.director_template_id == config.preload_director_template_ids.back();
            });
            require(rule != config.game_rules.end());
            return *rule;
        };
        const auto node_of = [&](const gs::GameServerGameplayConfig& config, std::uint32_t id) {
            for (const gs::GameRuleNodeConfig& node : rule_of(config).nodes)
                if (node.node_id == id) return node;
            return gs::GameRuleNodeConfig{};
        };
        const gs::GameServerGameplayConfig guarded = gs::load_scene_template_config_from_catalog_file(
            altar_2("      unlock: {type: guards, squad: altar_warriors}\n"
                    "      reward: {type: items, item: stateful_weapon_call_lightning, count_by_players: [1, 2, 2, 3]}\n"
                    "      patrol_combat: true\n"),
            "level_forest_boss");
        const gs::GameRuleNodeConfig guards = node_of(guarded, 3u);
        require(guards.unlock() == gs::GameRuleUnlockType::kGuards && guards.patrol_combat);
        require(guards.guards.members.size() == 1u && guards.guards.members[0].count == 3u &&
                guards.guards.members[0].entity_template_id == 29u && guards.guards.members[0].max_hp == 700u);
        require(guards.guards.portal_template_id == 239u && guards.guards.ring_min_meters == 9.0f &&
                guards.guards.ring_max_meters == 12.0f && guards.guards.leash_meters == 25.0f &&
                guards.guards.return_ticks == 240u);
        require(guards.reward.type == gs::GameRuleRewardType::kItems && guards.reward.is_weapon &&
                guards.reward.item_template_id != 0u && guards.reward.count_by_players[3] == 3u);
        // The old way reads as the same thing: a hold that gives one staff.
        const gs::GameRuleNodeConfig old = node_of(guarded, 2u);
        require(old.unlock() == gs::GameRuleUnlockType::kHold && old.hold_ticks == 1350u);
        require(old.reward.is_weapon && old.reward.item_template_id != 0u && old.reward.count_by_players[3] == 1u);
        require(rule_of(guarded).hold_drop_count == 2u);

        const gs::GameServerGameplayConfig held = gs::load_scene_template_config_from_catalog_file(
            altar_2("      unlock: {type: hold, ticks: 900, radius: 12.0}\n"
                    "      reward: {type: reveal}\n"
                    "      assault: altar_squad\n"),
            "level_forest_boss");
        const gs::GameRuleNodeConfig reveal = node_of(held, 3u);
        require(reveal.unlock() == gs::GameRuleUnlockType::kHold && reveal.hold_ticks == 900u &&
                reveal.hold_radius == 12.0f && reveal.assault.authored);
        require(reveal.reward.type == gs::GameRuleRewardType::kReveal);
        require(held.weapons.catalog_hash != guarded.weapons.catalog_hash);
        const gs::GameServerGameplayConfig instant = gs::load_scene_template_config_from_catalog_file(
            altar_2("      unlock: {type: instant}\n"
                    "      reward: {type: items, item: fungible_demo_potion, count_by_players: [4, 4, 8, 8]}\n"),
            "level_forest_boss");
        const gs::GameRuleNodeConfig healing = node_of(instant, 3u);
        require(healing.unlock() == gs::GameRuleUnlockType::kInstant && !healing.reward.is_weapon &&
                healing.reward.item_template_id != 0u && healing.reward.count_by_players[2] == 8u);
        const gs::GameServerGameplayConfig waited = gs::load_scene_template_config_from_catalog_file(
            altar_2("      unlock: {type: wait, ticks: 90}\n"
                    "      reward: {type: items, item: fungible_demo_potion, count_by_players: [4, 4, 8, 8]}\n"),
            "level_forest_boss");
        const gs::GameRuleNodeConfig wait = node_of(waited, 3u);
        require(wait.unlock() == gs::GameRuleUnlockType::kWait && wait.wait_ticks == 90u && wait.hold_ticks == 0u);
        require(waited.weapons.catalog_hash != instant.weapons.catalog_hash);

        for (const auto& [components, expected] : std::initializer_list<std::pair<const char*, const char*>>{
                 {"      unlock: {type: guards, squad: nobody}\n", "names no guard squad"},
                 {"      unlock: {type: guards}\n", "guards needs a squad"},
                 {"      unlock: {type: hold, ticks: 900}\n", "hold needs ticks and radius"},
                 {"      unlock: {type: riddle}\n", "must be hold, guards, wait or instant"},
                 {"      unlock: {type: wait}\n", "wait needs positive ticks"},
                 {"      unlock: {type: wait, ticks: 0}\n", "wait needs positive ticks"},
                 {"      unlock: {type: wait, ticks: 90, radius: 14.0}\n", "radius"},
                 {"      unlock: {type: wait, ticks: 90}\n      patrol_combat: true\n", "needs a hold or guards"},
                 {"      unlock: {type: instant}\n      patrol_combat: true\n", "needs a hold or guards"},
                 {"      unlock: {type: instant}\n      assault: altar_squad\n", "assault needs a countdown or a hold"},
                 {"      reward: {type: refill}\n", "must be items or reveal"},
                 {"      reward: {type: items}\n", "needs an item"},
                 {"      reward: {type: items, item: no_such_item}\n", "reward names no item"},
                 {"      reward: {type: items, item: fungible_demo_potion, count_by_players: [1, 2]}\n", "needs 4 counts"},
                 {"      reward: {type: items, item: fungible_demo_potion, count_by_players: [0, 1, 1, 1]}\n", "must be 1..8"}}) {
            std::string why;
            try {
                (void)gs::load_scene_template_config_from_catalog_file(altar_2(components), "level_forest_boss");
            } catch (const std::exception& e) {
                why = e.what();
            }
            if (why.find(expected) == std::string::npos) std::fprintf(stderr, "altar refusal: %s\n", why.c_str());
            require(why.find(expected) != std::string::npos);
        }
        // Both ways at once, and a squad no fight could come of.
        for (const auto& [from, to, expected] : std::initializer_list<std::array<const char*, 3>>{
                 {"      condition: {type: group_activated, group: altar_2, hold", "      unlock: {type: instant}\n      condition: {type: group_activated, group: altar_2, hold", "not both"},
                 {"      condition: {type: group_activated, group: altar_2, hold", "      reward: {type: reveal}\n      condition: {type: group_activated, group: altar_2, hold", "not both"},
                 {"entity_template: gingerbread_warrior, count: 3}", "entity_template: mission_altar, count: 3}", "guards must be agents with health"},
                 {"altar_warriors: {portal", "altar_warriors: {kind: Big Warrior, portal", "kind must be lowercase"},
                 {"max_meters: 12.0}, leash", "max_meters: 30.0}, leash", "distance min <= max < leash"}}) {
            // A squad is resolved where a node names it, so name it.
            const std::string named = replaced(with_squads, "hold_reward: stateful_weapon_tornado}\n      patrol_combat: true\n      assault: {use: altar_squad, seed: 103}\n",
                "XX");
            const std::string text = replaced(named,
                "group: altar_3, hold_ticks: 1350, hold_radius: 14.0, XX", "group: altar_3}\n      unlock: {type: guards, squad: altar_warriors}\n");
            std::string why;
            try {
                (void)gs::load_scene_template_config_from_catalog_file(
                    write_catalog(yaml, with(boss, replaced(text, from, to))), "level_forest_boss");
            } catch (const std::exception& e) {
                why = e.what();
            }
            if (why.find(expected) == std::string::npos) std::fprintf(stderr, "altar refusal: %s\n", why.c_str());
            require(why.find(expected) != std::string::npos);
        }
    }
    // stamps.require: catalog stamps, each once, sane counts.
    for (const auto& [with_what, expected] : std::initializer_list<std::pair<const char*, const char*>>{
             {"{id: 99}", "stamp 99, which has no template"},
             {"{count: 3}", "needs a stamp id"},
             {"{id: 4, count: 0}", "counts of 1 or more"},
             {"{id: 4, apart: -1}", "counts of 1 or more"},
             {"{id: 4, count: 2, canopy: {max: 3, tag: a}}", "require canopy needs"},
             {"{id: 4, count: 2, canopy: {min: 2, max: 1, tag: a}}", "require canopy needs"},
             {"{id: 4, count: 2, canopy: {max: 2}}", "require canopy needs"},
             {"{id: 4, count: 2, canopy: {tag: a, near: 1}}", "near"},
             {"{id: 3}", "lists stamp 3 twice"},
             {"{id: 4, near: {id: 99, max: 10}}", "has no template or is its own"},
             {"{id: 4, near: {id: 4, max: 10}}", "has no template or is its own"},
             {"{id: 4, near: {id: 3, min: 50, max: 40}}", "0 <= min < max"},
             {"{id: 4, near: {id: 3}}", "needs an id and a max"},
             {"{id: 4, near: {id: 2, max: 40}}", "must name another required stamp"}}) {
        std::string require_why;
        try {
            (void)gs::load_scene_template_config_from_catalog_file(
                write_catalog(yaml, with(boss, replaced(boss_yaml, altars, with_what))), "level_forest_boss");
        } catch (const std::exception& e) {
            require_why = e.what();
        }
        require(require_why.find(expected) != std::string::npos);
    }
    LevelFiles duplicate = levels;
    duplicate["2_scene_level_terrain_seed2.yaml"] = replaced(level, "id: 1\n", "id: 2\n");
    refused(yaml, duplicate, "duplicate scene template");
    const std::size_t from = level.find("terrain:\n");
    const std::size_t to = level.find("stamp_template_dir:");
    require(from != std::string::npos && to > from);
    std::string no_map = level;
    no_map.erase(from, to - from);
    refused(yaml, with(seed2, no_map), "needs terrain or static_collision_scene");
}

// Catalog version 20 (docs/START_SCENE_PLAN.md): slot 0 is a scene template,
// 0 by default, and map variants are gone.
gs::GameServerGameplayConfig load_or_die(const std::string& yaml, const LevelFiles& levels) {
    try {
        return gs::load_gameplay_config_from_catalog_file(write_catalog(yaml, levels));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "load failed: %s\n", e.what());
        std::exit(1);
    }
}

void start_scene_rules() {
    const std::string yaml = shipping_yaml();
    const LevelFiles levels = shipping_levels();
    const auto starting_on = [&](const std::string& id) {
        return replaced(yaml, "\nstart_scene: 0\n", "\nstart_scene: " + id + "\n");
    };

    // Nothing named: the camp, with the props the game flow runs on and none
    // of the root's mission.
    const gs::GameServerGameplayConfig camp =
        load_or_die(replaced(yaml, "\nstart_scene: 0\n", "\n"), levels);
    require(camp.start_scene == "initial_camp");
    require(camp.scene_template.empty());
    require(has_prop(camp, "initial_camp") && has_prop(camp, "level_terminal") &&
        has_prop(camp, "network_terminal"));
    require(camp.patrols.empty());
    require(camp.preload_director_template_ids.empty());
    // The root names no spawn, so having one says it is the camp's.
    require(camp.player.has_spawn_position);
    require(camp.scene_templates.front().id == 0u && !camp.scene_templates.front().is_level);
    // Its demo.levels: the boss demo, fixed and random (issue 13), and the mount's.
    for (const gs::SceneTemplateRef& t : camp.scene_templates) require(t.is_level == (t.id == 14u || t.id == 16u || t.id == 17u || t.id == 18u || t.id == 107u));

    // Another start scene: a level's map and mission, but no level revive pool.
    const gs::GameServerGameplayConfig mission = load_or_die(starting_on("2"), levels);
    require(mission.start_scene == "level_composed_mission");
    require(!mission.preload_director_template_ids.empty());
    require(mission.scene_props.empty());
    const gs::GameServerGameplayConfig seed2_start = load_or_die(starting_on("1"), levels);
    require(seed2_start.start_scene == "level_terrain_seed2");
    require(seed2_start.player.respawn.revives_per_player == 0);
    const gs::GameServerGameplayConfig seed2_level =
        gs::load_scene_template_config_from_catalog_file(write_catalog(starting_on("1"), levels), "level_terrain_seed2");
    require(seed2_level.player.respawn.revives_per_player == 5);
    // Asking for a level wins over the start scene.
    require(seed2_level.scene_template == "level_terrain_seed2" && seed2_level.start_scene.empty());
    std::printf("start scene: camp by default, any fixed map by id, a level when asked\n");

    refused(yaml + "map_variant: camp\n", levels, "gone in catalog_version 20");
    refused(replaced(yaml, "catalog_version: 21", "catalog_version: 19"), levels, "start_scene needs catalog_version 20");
    refused(starting_on("99"), levels, "start_scene 99 is not a scene template");
    refused(starting_on("8"), levels, "random terrain");
    LevelFiles no_camp = levels;
    no_camp.erase("0_scene_initial_camp.yaml");
    refused(yaml, no_camp, "scene template 0, the initial camp, is missing");
    LevelFiles camp_level = levels;
    camp_level["0_scene_initial_camp.yaml"] += "level:\n  display_name: Camp\n";
    refused(yaml, camp_level, "cannot have a level: block");
    refused(replaced(yaml, "scene_template_dir: scene_templates\n", ""), levels, "start_scene needs scene_template_dir");
    // A level must name its directors; a start scene may play the root's.
    LevelFiles no_directors = levels;
    no_directors["2_scene_level_composed_mission.yaml"] =
        replaced(levels.at("2_scene_level_composed_mission.yaml"), "preload_directors:\n  - game_rule\n", "");
    refused(yaml, no_directors, "needs preload_directors");

    // level.debug_graybox is the client's: any bool loads, nothing else.
    const std::string level_file = "2_scene_level_composed_mission.yaml";
    const auto with_graybox = [&](const std::string& value) {
        LevelFiles files = levels;
        files[level_file] = replaced(
            levels.at(level_file), "\nlevel:\n", "\nlevel:\n  debug_graybox: " + value + "\n");
        return files;
    };
    const gs::GameServerGameplayConfig art = load_or_die(yaml, levels);
    const gs::GameServerGameplayConfig graybox = load_or_die(yaml, with_graybox("true"));
    require(graybox.scene_templates.size() == art.scene_templates.size());
    require(graybox.scene_templates[2].is_level == art.scene_templates[2].is_level);
    require(graybox.scene_templates[2].display_name == art.scene_templates[2].display_name);
    load_or_die(yaml, with_graybox("false"));
    refused(yaml, with_graybox("maybe"), "debug_graybox must be true or false");
}

// Catalog version 21 (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G1/G2): a scene prop's
// rotation and grounded flag, authored player barriers and the map-edge rule,
// all on the camp, which the start scene loads in full.
void level_authoring_keys() {
    const std::string yaml = shipping_yaml();
    const LevelFiles levels = shipping_levels();
    const std::string camp_file = "0_scene_initial_camp.yaml";
    const std::string camp_text = levels.at(camp_file);
    const auto with_camp = [&](const std::string& text) {
        LevelFiles files = levels;
        files[camp_file] = text;
        return files;
    };

    // The shipping camp is exported from unity-terrain-example and changes
    // whenever it is re-authored, so only what the game flow needs of it is
    // checked here: the camp and the terminal, and a wall at its edge (the
    // bounding-rectangle rule or walls along its outline).
    const gs::GameServerGameplayConfig shipping = load_or_die(yaml, levels);
    require(shipping.map_edge_barrier.enabled || !shipping.player_barriers.empty());
    require(has_prop(shipping, "initial_camp") && has_prop(shipping, "level_terminal"));

    // The keys themselves on a fixed camp: the shipping one with its
    // authored keys replaced, so nothing below reads what was exported.
    const std::string fixture = without_key(without_key(without_key(camp_text,
        "scene_props"), "player_barriers"), "map_edge_barrier") +
        "scene_props:\n"
        "  - entity_template: initial_camp\n"
        "    position: {x: 0.0, y: 0.0, z: 0.0}\n"
        "    grounded: true\n"
        "  - entity_template: level_terminal\n"
        "    position: {x: 5.0, y: 0.0, z: 6.0}\n"
        "    rotation: {x: 0.0, y: 0.5, z: 0.0, w: 0.866025}\n"
        "    grounded: true\n"
        "map_edge_barrier: {height: 4.0}\n";
    const gs::GameServerGameplayConfig fixed = load_or_die(yaml, with_camp(fixture));
    require(fixed.map_edge_barrier.enabled && fixed.map_edge_barrier.height_meters == 4.0f);
    require(fixed.player_barriers.empty());
    require(fixed.scene_props.size() == 2u);
    for (const gs::ScenePropConfig& prop : fixed.scene_props) require(prop.grounded);
    require(fixed.scene_props.front().rotation.w == 1.0f);
    require(std::fabs(fixed.scene_props.back().rotation.y - 0.5f) < 1e-5f);

    const std::string terminal_rotation = "    rotation: {x: 0.0, y: 0.5, z: 0.0, w: 0.866025}\n";
    const std::string authored = replaced(fixture, terminal_rotation,
        "    rotation: {x: 0.0, y: 2.0, z: 0.0, w: 0.0}\n") +
        "player_barriers:\n"
        "  - {center: {x: 0.0, y: 2.0, z: -6.0}, half_extents: {x: 6.0, y: 2.0, z: 0.25}, yaw_degrees: 90}\n";
    std::uint64_t authored_hash = 0;
    std::string why;
    require(loads(yaml, with_camp(authored), &why, &authored_hash));
    const gs::GameServerGameplayConfig config = load_or_die(yaml, with_camp(authored));
    const gs::ScenePropConfig& terminal = config.scene_props.back();
    require(terminal.grounded);
    // Normalised: (0, 2, 0, 0) is a half turn about +y.
    require(terminal.rotation.y == 1.0f && terminal.rotation.w == 0.0f);
    require(config.player_barriers.size() == 1u);
    require(std::fabs(config.player_barriers[0].yaw_radians - 1.5707964f) < 1e-5f);
    std::uint64_t fixed_hash = 0;
    require(loads(yaml, with_camp(fixture), &why, &fixed_hash));
    // Barriers are predicted against: both ends must see a change in them.
    require(authored_hash != fixed_hash);
    std::printf("level authoring: rotation, grounded and barriers load and are hashed\n");

    refused(yaml, with_camp(fixture + "player_barriers: {}\n"), "player_barriers must be a sequence");
    refused(yaml, with_camp(fixture + "player_barriers:\n  - {center: {x: 0, y: 0, z: 0}}\n"),
        "needs center and half_extents");
    refused(yaml, with_camp(fixture +
        "player_barriers:\n  - {center: {x: 0, y: 0, z: 0}, half_extents: {x: 0, y: 1, z: 1}}\n"),
        "half extents in (0,");
    refused(yaml, with_camp(fixture +
        "player_barriers:\n  - {center: {x: 0, y: 0, z: 0}, half_extents: {x: 1, y: 1, z: 1}, tilt: 3}\n"),
        "tilt");
    refused(yaml, with_camp(replaced(fixture, "map_edge_barrier: {height: 4.0}", "map_edge_barrier: {height: 0.0}")),
        "map_edge_barrier needs positive");
    refused(yaml, with_camp(replaced(fixture, "map_edge_barrier: {height: 4.0}", "map_edge_barrier: {height: 4.0, colour: red}")),
        "colour");

    // `enabled` (2026-12-04): false switches the walls off and keeps the
    // block's numbers; true and leaving it out are both on. Off and on hash
    // apart, since both ends predict against the walls.
    const std::string edge_off = replaced(fixture, "map_edge_barrier: {height: 4.0}",
        "map_edge_barrier: {enabled: false, height: 4.0}");
    const std::string edge_on = replaced(fixture, "map_edge_barrier: {height: 4.0}",
        "map_edge_barrier: {enabled: true, height: 4.0}");
    const gs::GameServerGameplayConfig off = load_or_die(yaml, with_camp(edge_off));
    require(!off.map_edge_barrier.enabled && off.map_edge_barrier.height_meters == 4.0f);
    const gs::GameServerGameplayConfig on = load_or_die(yaml, with_camp(edge_on));
    require(on.map_edge_barrier.enabled && on.map_edge_barrier.height_meters == 4.0f);
    std::uint64_t off_hash = 0, on_hash = 0;
    require(loads(yaml, with_camp(edge_off), &why, &off_hash));
    require(loads(yaml, with_camp(edge_on), &why, &on_hash));
    // The catalog hash covers the text too, so only off against on is asked.
    require(off_hash != on_hash);
    refused(yaml, with_camp(replaced(fixture, "map_edge_barrier: {height: 4.0}",
        "map_edge_barrier: {enabled: maybe, height: 4.0}")), "bad conversion");
    std::printf("level authoring: map_edge_barrier enabled false is off, true and absent are on\n");
    refused(yaml, with_camp(replaced(fixture, terminal_rotation, "    rotation: {x: 0, y: 0, z: 0, w: 0}\n")),
        "non-zero quaternion");
}

// Stamp sites in the stamp yaml (docs/LEVEL_AUTHORING_TOOLS_PLAN.md §3.2): the
// test catalog's stamp folder becomes a copy whose first stamp is edited, and
// the random terrain test map (103) -- one that composes stamps -- is loaded from it.
void stamp_site_keys() {
    namespace fs = std::filesystem;
    const std::string yaml = shipping_yaml();
    const LevelFiles levels = shipping_levels();
    const fs::path file = write_catalog(yaml, levels);
    const fs::path stamps = file.parent_path() / "stamp_templates";
    const fs::path real = four_stamps();
    const std::string stamp_file = "1_stamp_fortress_0001.yaml";
    std::string original;
    {
        std::ifstream in(real / stamp_file);
        std::stringstream text;
        text << in.rdbuf();
        original = text.str();
    }
    const auto with_stamp = [&](const std::string& text) {
        fs::remove_all(stamps);
        fs::create_directories(stamps);
        for (const fs::directory_entry& e : fs::directory_iterator(real)) {
            fs::copy_file(e.path(), stamps / e.path().filename());
        }
        std::ofstream(stamps / stamp_file, std::ios::trunc) << text;
    };
    const auto level = [&]() {
        return gs::load_scene_template_config_from_catalog_file(file.string(), "random_terrain_test");
    };
    const auto refused_stamp = [&](const std::string& text, const std::string& expected) {
        with_stamp(text);
        std::string why;
        try {
            level();
        } catch (const std::exception& e) {
            why = e.what();
        }
        std::printf("refused stamp: %s\n", why.substr(0, why.find(": /")).c_str());
        require(!why.empty() && why.find(expected) != std::string::npos);
    };

    const std::string sites =
        "sites:\n"
        "  - name: courtyard\n"
        "    position: {x: 12.0, y: 0.0, z: 12.0}\n"
        "    yaw_degrees: 90\n"
        "    options:\n"
        "      - {weight: 10}\n"
        "      - {weight: 20, entity_template: gingerbread_nest}\n"
        "      - {weight: 70, entity_template: initial_camp, grounded: false}\n"
        "  - name: gate\n"
        "    options:\n"
        "      - {entity_template: level_terminal, position: {x: 3, y: 6, z: 12}, rotation: {x: 0, y: 0, z: 0, w: 1}}\n"
        "  - name: entrance\n"
        "    options:\n"
        "      - {entity_template: level_gate_exit, position: {x: 6, y: 0, z: 6}, rotation_degrees: {pitch: -90, yaw: -90}}\n"
        "per_map_limits:\n"
        "  level_terminal: {max: 1}\n"
        "player_barriers:\n"
        "  - {center: {x: 12, y: 2, z: 3}, half_extents: {x: 4, y: 2, z: 0.5}}\n";
    with_stamp(original + sites);
    const gs::GameServerGameplayConfig config = level();
    const gs::StampContentConfig& content = config.terrain.stamp_contents.front();
    require(config.terrain.stamp_template_ids.front() == 1u);
    require(content.has_sites && content.sites.size() == 3u);
    {
        const KernelQuat flat = content.sites[2].options[0].rotation;
        const KernelQuat want = gs::euler_rotation(gs::EulerDegrees{0.0f, -90.0f, -90.0f});
        require(std::fabs(flat.x * want.x + flat.y * want.y + flat.z * want.z + flat.w * want.w) > 0.9999f);
    }
    const gs::StampSiteDefinition& courtyard = content.sites[0];
    require(courtyard.options.size() == 3u);
    require(courtyard.options[0].entity_template_id == 0u);  // nothing
    require(courtyard.options[1].entity_template_id != 0u);
    // The site's position, facing and grounding fill what an option leaves out.
    require(courtyard.options[2].position.x == 12.0f && courtyard.options[2].grounded == false);
    require(courtyard.options[1].grounded);
    require(std::fabs(courtyard.options[1].rotation.y - 0.70710677f) < 1e-5f);
    require(content.sites[1].options[0].position.y == 6.0f);
    require(content.per_map_limits.size() == 1u && content.per_map_limits[0].max == 1u &&
        content.per_map_limits[0].entity_template_id != 0u);
    require(content.player_barriers.size() == 1u);
    // The other stamps author nothing, and keep the old centre nest.
    require(!config.terrain.stamp_contents.back().has_sites);
    std::printf("stamp sites: options, defaults, limits and barriers load\n");

    refused_stamp(original + replaced(sites, "{weight: 10}", "{weight: 10, hold_radius: 14.0}"), "goes with a tag");
    refused_stamp(original + "nest_sites:\n  - {x: 12, z: 12}\n", "nest_sites");
    refused_stamp(original + replaced(sites, "entity_template: initial_camp", "entity_template: no_such_thing"),
        "unknown entity_template name");
    refused_stamp(original + replaced(sites, "position: {x: 12.0, y: 0.0, z: 12.0}", "position: {x: 1.0, y: 0.0, z: 12.0}"),
        "2 m rim");
    refused_stamp(original + replaced(sites, "{weight: 10}", "{weight: 0}"), "weight must be at least 1");
    refused_stamp(original + replaced(sites, "level_terminal: {max: 1}", "level_terminal: {min: 2, max: 1}"),
        "min over max");
    refused_stamp(original + replaced(sites, "yaw_degrees: 90\n", "yaw_degrees: 90\n    rotation: {x: 0, y: 0, z: 0, w: 1}\n"),
        "more than one of rotation, yaw_degrees and rotation_degrees");
    refused_stamp(original + "sites:\n  - name: empty\n    options: []\n", "needs at least one option");

    // Put the shared folder back for anything after this.
    fs::remove_all(stamps);
    fs::create_directory_symlink(real, stamps);
}

// terrain.placements (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G5), on the shipping
// hand-placed template: what it may not be combined with, and what it names.
void placement_keys() {
    const std::string yaml = shipping_yaml();
    const LevelFiles levels = shipping_levels();
    const std::string file = "102_scene_placed_terrain_test.yaml";
    const std::string text = levels.at(file);
    const auto with = [&](const std::string& changed) {
        LevelFiles files = levels;
        files[file] = changed;
        return files;
    };
    const auto load = [&](const LevelFiles& files, std::string* why) {
        try {
            const gs::GameServerGameplayConfig c =
                gs::load_scene_template_config_from_catalog_file(write_catalog(yaml, files), "placed_terrain_test");
            return c.terrain.fixed_placements.has_value() ? static_cast<int>(c.terrain.fixed_placements->size()) : -1;
        } catch (const std::exception& e) {
            *why = e.what();
            return -2;
        }
    };
    std::string why;
    require(load(levels, &why) == 12);
    const gs::GameServerGameplayConfig placed =
        gs::load_scene_template_config_from_catalog_file(write_catalog(yaml, levels), "placed_terrain_test");
    // Centre (-30, -54) of a 36 m stamp on a 216 m map: low corner at 60 m, 36 m.
    const gs::terrain::FixedPlacement& first = placed.terrain.fixed_placements->front();
    require(first.x_cells == 200 && first.z_cells == 120 && first.turns == 3 && first.mirror && !first.has_base);
    std::printf("placements: 12 load, centres become low corners\n");

    const auto refused_with = [&](const std::string& changed, const std::string& expected) {
        std::string reason;
        require(load(with(changed), &reason) == -2);
        std::printf("refused placements: %s\n", reason.substr(0, reason.find(": /")).c_str());
        require(reason.find(expected) != std::string::npos);
    };
    refused_with(replaced(text, "  ground_maps:", "  stamps: {count: 3}\n  ground_maps:"), "do not apply");
    refused_with(replaced(text, "  ground_maps:", "  max_retries: 2\n  ground_maps:"), "do not apply");
    refused_with(replaced(text, "{stamp: depression_0001,", "{stamp: no_such_stamp,"), "has no template");
    refused_with(replaced(text, "turns: 1, mirror: true}", "turns: 5, mirror: true}"), "turns must be 0..3");
    refused_with(replaced(text, "{stamp: depression_0001, position: {x: -30.0, z: -54.0},",
        "{stamp: depression_0001, position: {x: -30.0, y: 1.0, z: -54.0},"), "y");
    refused_with(replaced(replaced(text, "  seed: 1\n", "  seed: -1\n"), "  recipe: terrain/placed_terrain_test.nktr\n", ""),
        "seed -1 does not apply");
}

}  // namespace

// D7 terrain keys: a biome scene loads (pick, density with bounds, grounds),
// and the combinations that do not mean anything are refused.
void biome_scene_keys() {
    const std::string yaml = shipping_yaml();
    const LevelFiles shipped = shipping_levels();
    // The biome levels: desert and highland, 648 and 1440 m; forest 648 m and
    // forest alone 216 m.
    struct Level { const char* file; const char* name; std::uint16_t biome; std::int32_t cells, lo, hi; };
    const Level kLevels[] = {{"8_scene_level_desert_648.yaml", "level_desert_648", 1, 2160, 2, 24},
        {"9_scene_level_desert_1440.yaml", "level_desert_1440", 1, 4800, 4, 48},
        {"10_scene_level_highland_648.yaml", "level_highland_648", 2, 2160, 2, 24},
        {"11_scene_level_highland_1440.yaml", "level_highland_1440", 2, 4800, 4, 48},
        {"12_scene_level_forest_648.yaml", "level_forest_648", 3, 2160, 0, 24},
        {"13_scene_level_forest_216.yaml", "level_forest_216", 4, 720, 0, 4}};
    const std::string catalog_file = write_catalog(yaml, shipped);
    for (const Level& l : kLevels) {
        require(shipped.count(l.file) == 1u);
        const gs::TerrainCatalogConfig t = gs::load_scene_template_config_from_catalog_file(catalog_file, l.name).terrain;
        require(t.biome_pick.size() == 1u && t.biome_pick[0].biome == l.biome);
        require(t.base.cells_x == l.cells && t.seed == gs::kTerrainSeedRandom);
        require(t.stamp_density_m2 == 35000.0 && t.stamp_count_min == l.lo && t.stamp_count_max == l.hi);
        require(t.max_grounds == 4 && t.stamp_retries_per_ground == 3 && t.library.ground_maps.empty());
        // The shipped templates hold the ranges the roll has built in, field
        // for field: rolls from the catalog are the golden ones (D7b). The
        // forest alone (4) is catalog-only: no built-in copy to match.
        if (const auto* builtin = gs::terrain::builtin_biome_template(l.biome)) require(t.biome_pick[0].biome_template == *builtin);
        else require(l.biome == 4u);
        // Feature ids are catalog data (biome T2); the shipped ones are the
        // public header's, which the Unity client draws by.
        const gs::terrain::BiomeTemplate& bt = t.biome_pick[0].biome_template;
        const std::pair<const char*, int> kPublic[] = {{"plain", GAME_SERVER_TERRAIN_FEATURE_PLAIN}, {"dunes", GAME_SERVER_TERRAIN_FEATURE_DUNES},
            {"rock", GAME_SERVER_TERRAIN_FEATURE_ROCK}, {"ridge", GAME_SERVER_TERRAIN_FEATURE_RIDGE}};
        for (const auto& [name, id] : kPublic) {
            const int got = gs::terrain::biome_feature_id(bt, name);
            require(got < 0 || got == id);
        }
    }
    const std::string original = shipped.at("8_scene_level_desert_648.yaml");
    const std::string highland = shipped.at("10_scene_level_highland_648.yaml");
    const auto refused_in = [&](const char* level_file, const char* level, const std::string& text, const std::string& from,
                                const std::string& to, const std::string& expected) {
        LevelFiles levels = shipped;
        levels[level_file] = replaced(text, from, to);
        std::string why;
        try {
            gs::load_scene_template_config_from_catalog_file(write_catalog(yaml, levels), level);
        } catch (const std::exception& e) {
            why = e.what();
        }
        std::printf("refused biome scene: %s\n", why.substr(0, why.find(": /")).c_str());
        require(!why.empty() && why.find(expected) != std::string::npos);
    };
    const auto refused = [&](const std::string& from, const std::string& to, const std::string& expected) {
        refused_in("8_scene_level_desert_648.yaml", "level_desert_648", original, from, to, expected);
    };
    refused("{type: desert, weight: 1}", "{type: swamp, weight: 1}", "has no biome template");
    refused("[{type: desert, weight: 1}]", "[{type: desert, weight: 1}, {type: desert, weight: 2}]", "twice");
    refused("{type: desert, weight: 1}", "{type: desert, weight: 0}", "weight");
    // Highland stands 12 levels up with ridges up to 16 more.
    refused_in("10_scene_level_highland_648.yaml", "level_highland_648", highland, "levels: 44", "levels: 19", "terrace levels must be more");
    refused("stamps: {density: 35000.0, min: 2, max: 24, pool: [1, 2, 3, 4]}", "stamps: {density: 35000.0, count: 12}", "not both");
    refused("stamps: {density: 35000.0, min: 2, max: 24, pool: [1, 2, 3, 4]}", "stamps: {count: 12, max: 24}", "go with density");
    refused("stamps: {density: 35000.0, min: 2, max: 24, pool: [1, 2, 3, 4]}", "stamps: {density: 35000.0, min: 30, max: 24}", "min <= max");
    refused("grounds: {max: 4, stamp_retries: 3}", "grounds: {max: 0}", "grounds needs");
    refused("  seed: -1\n", "  seed: -1\n  ground_maps: [terrain_assets/ground_0001.nkgl]\n", "ground_maps and placements do not apply");
    std::printf("biome scene keys: the four biome levels load (pick, density bounds, grounds); nine misuses refused\n");

    // Biome templates: the catalog's directory copied and edited.
    namespace fs = std::filesystem;
    const fs::path file = write_catalog(yaml, shipped);
    const fs::path dir = file.parent_path() / "biome_templates_edit";
    const fs::path real = fs::absolute("game_server/gameplay_catalog/biome_templates");
    std::string desert;
    {
        std::ifstream in(real / "1_biome_desert.yaml");
        std::stringstream text;
        text << in.rdbuf();
        desert = text.str();
    }
    const std::string edited_yaml = replaced(yaml, "biome_template_dir: biome_templates", "biome_template_dir: biome_templates_edit");
    const auto refused_template = [&](const std::string& name, const std::string& text, const std::string& expected) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        fs::copy_file(real / "2_biome_highland.yaml", dir / "2_biome_highland.yaml");
        std::ofstream(dir / name) << text;
        std::string why;
        try {
            gs::load_scene_template_config_from_catalog_file(write_catalog(edited_yaml, shipped), "level_desert_648");
        } catch (const std::exception& e) {
            why = e.what();
        }
        std::printf("refused biome template: %s\n", why.substr(0, why.find(": /")).c_str());
        require(!why.empty() && why.find(expected) != std::string::npos);
    };
    refused_template("1_biome_desert.yaml", desert + "mood: calm\n", "mood");
    refused_template("1_biome_desert.yaml", desert + "stamps: forest_only\n", "any or tagged_only");
    refused_template("1_biome_sand.yaml", desert, "must be named 1_biome_desert.yaml");
    refused_template("1_biome_desert.yaml", replaced(desert, "wind: [0, 15]", "wind: [0, 20]"), "wind 0-15");
    refused_template("1_biome_desert.yaml", replaced(desert, "spacing: [50, 200]", "spacing: [50.5, 200]"), "whole numbers");
    refused_template("1_biome_desert.yaml", replaced(desert, "[plain, dunes], weight: 3}\n      - {features: [plain, rock]",
        "[plain, swamp], weight: 3}\n      - {features: [plain, rock]"), "swamp");
    // Desert without its dunes block: nothing to roll its dune sets from.
    refused_template("1_biome_desert.yaml", desert.substr(0, desert.find("# Cusp dunes")) + desert.substr(desert.find("# Outcrops")),
        "binds module dunes but has no dunes block");
    // Features and modules (biome T2): a block nothing binds, one name with
    // two ids across the catalog, a zone-bound module on two features, an
    // unknown module.
    refused_template("1_biome_desert.yaml", replaced(desert, "modules: [sand]\n", "modules: []\n"), "has a sand block");
    refused_template("1_biome_desert.yaml", replaced(desert, "{id: 1, name: dunes", "{id: 3, name: dunes"), "clashes with");
    refused_template("1_biome_desert.yaml", replaced(desert, "name: rock, modules: [rock]", "name: rock, modules: [rock, dunes]"),
        "bound to two features");
    refused_template("1_biome_desert.yaml", replaced(desert, "modules: [sand]\n", "modules: [sand, lava]\n"), "module lava");
    // Names reach the client in char[33] (GameServer_GetSceneTerrainBiome):
    // 32 bytes at most.
    const std::string long_name(33, 'x');
    refused_template("1_biome_desert.yaml", replaced(desert, "name: desert\n", "name: " + long_name + "\n"),
        "biome name must be 1-32 bytes");
    refused_template("1_biome_desert.yaml", replaced(desert, "name: rock, modules: [rock]", "name: " + long_name + ", modules: [rock]"),
        "feature name must be 1-32 bytes");
    // An edited range loads and reaches the scene.
    fs::remove_all(dir);
    fs::create_directories(dir);
    fs::copy_file(real / "2_biome_highland.yaml", dir / "2_biome_highland.yaml");
    std::ofstream(dir / "1_biome_desert.yaml") << replaced(desert, "height: [3.0, 25.0]", "height: [2.5, 12.0]");
    const gs::GameServerGameplayConfig tuned =
        gs::load_scene_template_config_from_catalog_file(write_catalog(edited_yaml, shipped), "level_desert_648");
    require(tuned.terrain.biome_pick[0].biome_template.dune_height_mm.lo == 2500 &&
        tuned.terrain.biome_pick[0].biome_template.dune_height_mm.hi == 12000);
    require(tuned.terrain.biome_pick[0].biome_template.rock_spacing_m.lo == 20 &&
        tuned.terrain.biome_pick[0].biome_template.rock_spacing_m.hi == 30);   // the shipped dense rock
    std::ofstream(dir / "1_biome_desert.yaml") << replaced(desert, "  spacing: [20, 30]\n", "  spacing: [40, 60]\n");
    const gs::GameServerGameplayConfig spaced =
        gs::load_scene_template_config_from_catalog_file(write_catalog(edited_yaml, shipped), "level_desert_648");
    require(spaced.terrain.biome_pick[0].biome_template.rock_spacing_m.lo == 40 &&
        spaced.terrain.biome_pick[0].biome_template.rock_spacing_m.hi == 60);
    fs::remove_all(dir);
    std::printf("biome templates: the shipped ones equal the built-in ranges; an edited range loads; thirteen bad templates refused\n");
}

// Stamp tags (docs/BIOME_FRAMEWORK_SPEC.md §9, D7c): every shipped stamp
// tagged off rock (desert: plain, dunes; highland: plain, ridge) keeps every
// placement of the biome level off its rock zones, through the server's own
// generation; untagged stamps (the shipped ones) go anywhere; tags naming a
// missing biome or feature are refused.
void stamp_biome_tags() {
    namespace fs = std::filesystem;
    const std::string yaml = shipping_yaml();
    const LevelFiles levels = shipping_levels();
    const fs::path file = write_catalog(yaml, levels);
    const fs::path stamps = file.parent_path() / "stamp_templates";
    const fs::path real = four_stamps();
    const auto tagged = [&](const std::string& tags) {
        fs::remove_all(stamps);
        fs::create_directories(stamps);
        for (const fs::directory_entry& e : fs::directory_iterator(real)) {
            fs::copy_file(e.path(), stamps / e.path().filename());
            if (e.path().extension() == ".yaml") std::ofstream(stamps / e.path().filename(), std::ios::app) << tags;
        }
    };
    const auto refused = [&](const std::string& tags, const std::string& expected) {
        tagged(tags);
        std::string why;
        try {
            gs::load_scene_template_config_from_catalog_file(file.string(), "level_desert_648");
        } catch (const std::exception& e) {
            why = e.what();
        }
        std::printf("refused stamp tags: %s\n", why.substr(0, why.find(": /")).c_str());
        require(!why.empty() && why.find(expected) != std::string::npos);
    };
    refused("biomes: {swamp: [plain]}\n", "names biome swamp");
    refused("biomes: {desert: [lava]}\n", "feature lava");

    tagged("biomes: {desert: [plain, dunes], highland: [plain, ridge]}\n");
    gs::GameServerGameplayConfig config = gs::load_scene_template_config_from_catalog_file(file.string(), "level_desert_648");
    require(config.terrain.stamp_contents.front().has_biomes);
    require(config.terrain.stamp_contents.front().allows("desert", GAME_SERVER_TERRAIN_FEATURE_DUNES));
    require(!config.terrain.stamp_contents.front().allows("desert", GAME_SERVER_TERRAIN_FEATURE_RIDGE));
    require(!config.terrain.stamp_contents.front().allows("highland", GAME_SERVER_TERRAIN_FEATURE_ROCK));
    // Placements on the 6 seeds' maps: (all, on a rock zone, maps with rock).
    struct Count { int placed = 0, on_rock = 0, rock_maps = 0; };
    const auto run = [&](gs::GameServerGameplayConfig cfg) {
    Count n;
    for (std::int32_t seed = 1; seed <= 6; ++seed) {
        cfg.terrain.seed = seed;
        gs::PreparedTerrain prepared;
        std::string error;
        if (!gs::generate_catalog_terrain(cfg.terrain, &prepared, nullptr, &error)) std::fprintf(stderr, "seed %d: %s\n", seed, error.c_str());
        require(error.empty());
        const gs::terrain::TerrainRecipe& r = prepared.recipe.recipe;
        gs::terrain::BiomeFields f;
        require(gs::terrain::build_biome_fields(r, gs::terrain::builtin_modules(), &f, &error));
        bool has_rock = false;
        for (int z = 0; z < r.program.feature_count; ++z) has_rock |= r.program.feature_ids[z] == GAME_SERVER_TERRAIN_FEATURE_ROCK;
        n.rock_maps += has_rock ? 1 : 0;
        for (const gs::terrain::TerrainPlacement& pl : r.placements) {
            const std::int32_t half = cfg.terrain.library.stamps[pl.stamp].cells_x / 2;
            const std::uint8_t zone = f.zone[f.at(pl.x_cells + half, pl.z_cells + half)];
            n.on_rock += r.program.feature_ids[zone] == GAME_SERVER_TERRAIN_FEATURE_ROCK ? 1 : 0;
            ++n.placed;
        }
    }
    return n;
    };
    const Count with_tags = run(config);
    // The control: the shipped stamps, untagged, do land on rock zones.
    fs::remove_all(stamps);
    fs::create_directory_symlink(real, stamps);
    const Count without = run(gs::load_scene_template_config_from_catalog_file(file.string(), "level_desert_648"));
    require(with_tags.rock_maps > 0 && with_tags.on_rock == 0 && without.on_rock > 0);
    std::printf("stamp tags: tagged off rock, %d stamps on 6 biome maps (%d with a rock zone), none on rock; untagged, %d of %d on rock\n",
        with_tags.placed, with_tags.rock_maps, without.on_rock, without.placed);

    // `stamps: tagged_only` (the forest, user 2026-12-03): the shipped
    // stamps, all untagged, never stand on a forest map, while the desert
    // keeps them (`without` above). Placements per stamp index, 3 seeds.
    const auto placed_by_stamp = [&](gs::GameServerGameplayConfig cfg, const char* level) {
        std::vector<int> n(cfg.terrain.library.stamps.size(), 0);
        for (std::int32_t seed = 1; seed <= 3; ++seed) {
            cfg.terrain.seed = seed;
            gs::PreparedTerrain prepared;
            std::string error;
            if (!gs::generate_catalog_terrain(cfg.terrain, &prepared, nullptr, &error)) {
                std::fprintf(stderr, "%s seed %d: %s\n", level, seed, error.c_str());
                for (const std::string& line : prepared.report) std::fprintf(stderr, "  %s\n", line.c_str());
            }
            require(error.empty());
            for (const gs::terrain::TerrainPlacement& pl : prepared.recipe.recipe.placements) ++n[pl.stamp];
        }
        return n;
    };
    const auto total = [](const std::vector<int>& n) { int t = 0; for (int v : n) t += v; return t; };
    const gs::GameServerGameplayConfig forest = gs::load_scene_template_config_from_catalog_file(file.string(), "level_forest_648");
    require(forest.terrain.biome_pick[0].biome_template.stamps_tagged_only);
    require(without.placed > 0 && total(placed_by_stamp(forest, "level_forest_648")) == 0);
    // A scene that asks for stamps on such a biome is refused, not emptied.
    {
        gs::GameServerGameplayConfig strict = forest;
        strict.terrain.stamp_count_min = 2;
        gs::PreparedTerrain prepared;
        std::string error;
        require(!gs::generate_catalog_terrain(strict.terrain, &prepared, nullptr, &error));
        std::printf("refused tagged-only biome with min 2: %s\n", error.c_str());
        require(error.find("only stamps tagged for it") != std::string::npos);
    }
    // One stamp tagged for the forest: it, and only it, stands there; the
    // desert still takes the untagged rest and not the forest one.
    fs::remove_all(stamps);
    fs::create_directories(stamps);
    std::string first_yaml;
    for (const fs::directory_entry& e : fs::directory_iterator(real)) {
        fs::copy_file(e.path(), stamps / e.path().filename());
        if (e.path().extension() == ".yaml" && (first_yaml.empty() || e.path().filename().string() < first_yaml))
            first_yaml = e.path().filename().string();
    }
    std::ofstream(stamps / first_yaml, std::ios::app) << "biomes: {forest: [plain, rock]}\n";
    const gs::GameServerGameplayConfig forest_one = gs::load_scene_template_config_from_catalog_file(file.string(), "level_forest_648");
    require(forest_one.terrain.stamp_contents[0].has_biomes);
    const std::vector<int> in_forest = placed_by_stamp(forest_one, "level_forest_648");
    const std::vector<int> in_desert = placed_by_stamp(gs::load_scene_template_config_from_catalog_file(file.string(), "level_desert_648"), "level_desert_648");
    require(in_forest[0] > 0 && total(in_forest) == in_forest[0]);
    require(in_desert[0] == 0 && total(in_desert) > 0);
    fs::remove_all(stamps);
    fs::create_directory_symlink(real, stamps);
    std::printf("tagged-only forest: untagged stamps 0 on 3 forest maps; one forest-tagged stamp %d of %d there; desert %d untagged, 0 forest\n",
        in_forest[0], total(in_forest), total(in_desert));
}

// level_gate.arrival_choice (level_arrival.h): the root catalog's block reaches
// a level, a level's own level_gate overrides parts of it, bad values are
// refused; a stamp site turns with rotation_degrees (Unity's Euler angles).
void level_arrival_keys() {
    const std::string yaml = replaced(shipping_yaml(), "sky_hatch_height: 4.0", "sky_hatch_height: 7.5");
    LevelFiles levels = shipping_levels();
    std::string* random_level = nullptr;
    for (auto& [name, text] : levels)
        if (name.find("_scene_random_terrain_test.yaml") != std::string::npos) random_level = &text;
    require(random_level != nullptr);
    *random_level += "level_gate:\n  arrival_choice:\n    flat: {range: 2.5}\n    sky_hatch: {pitch: 80}\n";
    const gs::GameServerGameplayConfig config =
        gs::load_scene_template_config_from_catalog_file(write_catalog(yaml, levels), "random_terrain_test");
    const gs::LevelArrivalParams& p = config.level_gate.arrival_choice;
    require(p.sky_hatch_height_meters == 7.5f);                         // the root's
    require(p.flat_hatch_height_meters == 2.5f);
    require(p.flat_range_meters == 2.5f && p.flat_radius_meters == 12.0f);  // merged per key
    require(p.sky_hatch.pitch == 80.0f && p.sky_hatch.yaw == -90.0f);  // angles merge per key too
    require(p.flat_hatch.pitch == -90.0f && p.hatch_range_meters == 0.6f);
    const KernelQuat q = gs::euler_rotation(gs::EulerDegrees{0.0f, 90.0f, 0.0f});
    require(std::fabs(q.x - 0.70710677f) < 1e-5f && std::fabs(q.w - 0.70710677f) < 1e-5f);

    const auto refused = [&](const std::string& from, const std::string& to, const std::string& expected) {
        std::string why;
        try {
            gs::load_scene_template_config_from_catalog_file(write_catalog(replaced(shipping_yaml(), from, to), shipping_levels()), "random_terrain_test");
        } catch (const std::exception& e) {
            why = e.what();
        }
        std::printf("refused arrival_choice: %s\n", why.substr(0, why.find(": /")).c_str());
        require(!why.empty() && why.find(expected) != std::string::npos);
    };
    refused("stamp_reach_radius: 2.0", "stamp_reach_radius: 2.0\n    spawn_pad: 3", "spawn_pad");
    refused("hatch: {radius: 1.5, range: 0.6}", "hatch: {radius: -1.5, range: 0.6}", "positive radii");
    refused("flat_hatch_height: 2.5", "flat_hatch_height: -1.0", "flat_hatch_height of at least 0");
    refused("sky_hatch: {roll: 0.0, pitch: 90.0, yaw: -90.0}", "sky_hatch: {roll: 0.0, tilt: 90.0}", "tilt");
    std::printf("level_gate.arrival_choice: root defaults reach a level, a level overrides per key, bad values refused\n");
}

int main() {
    bundle_templates();
    start_scene_entries();
    catalog_rules();
    start_scene_rules();
    level_authoring_keys();
    stamp_site_keys();
    placement_keys();
    biome_scene_keys();
    stamp_biome_tags();
    level_arrival_keys();
    std::printf("scene_template_catalog_test passed\n");
    return 0;
}
