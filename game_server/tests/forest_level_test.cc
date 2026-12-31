// The forest level (17_scene_level_forest.yaml) and the layout group it is made
// of, from the catalog on disk:
//   - over many seeds, each point of stamps.group is where its mission node
//     is, no trunk stands across a kept path, and inside the outline there are
//     only the two set between the ways;
//   - another figure is another YAML text, and a wrong one is refused by name;
//   - a round on a real map: an altar held, one guarded, one left alone, then
//     the boss, whose way home opens when it is dead and not before.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/game_rule_director.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "kernel/public/kernel_api.h"

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;
namespace fs = std::filesystem;

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr KernelQuat kFacing{0.0f, 0.0f, 0.0f, 1.0f};
constexpr std::uint32_t kSlot = 1u;
constexpr const char* kLevel = "level_forest";
constexpr const char* kScene = "scene_templates/17_scene_level_forest.yaml";
using State = gs::GameRuleDirector::AltarStatus::State;

fs::path catalog_root() {
    return fs::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") / "game_server/gameplay_catalog";
}

float flat(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

float to_line(const KernelVec3& p, const KernelVec3& a, const KernelVec3& b) {
    const float dx = b.x - a.x, dz = b.z - a.z;
    const float t = std::clamp(((p.x - a.x) * dx + (p.z - a.z) * dz) / (dx * dx + dz * dz), 0.0f, 1.0f);
    return std::hypot(p.x - a.x - t * dx, p.z - a.z - t * dz);
}

gs::PreparedScene map_of(const fs::path& catalog, std::int32_t seed) {
    gs::SceneCatalogSource source;
    source.catalog_file = catalog.string();
    source.seed_override = seed;
    return gs::prepare_scene(source, kLevel, kSlot);
}

const gs::GameRuleConfig& rule_of(const gs::GameServerGameplayConfig& config) {
    const auto& played = config.preload_director_template_ids;
    for (const gs::GameRuleConfig& rule : config.game_rules)
        if (std::find(played.begin(), played.end(), rule.director_template_id) != played.end()) return rule;
    std::abort();
}

// Where the map has each point, by name.
std::map<std::string, KernelVec3> points_of(const gs::PreparedScene& s) {
    std::map<std::string, KernelVec3> at;
    const auto& group = *s.config.terrain.layout.group;
    const auto& r = s.terrain_recipe.recipe;
    for (std::size_t i = 0; i < group.points.size(); ++i) {
        const terrain::TerrainPlacement& p = r.placements[i];
        require(p.stamp == group.points[i].stamp);
        const float half = s.config.terrain.library.stamps[p.stamp].cells_x * 0.15f;
        at[group.points[i].name] = KernelVec3{p.x_cells * 0.3f + half - r.cells_x * 0.15f, 0.0f, p.z_cells * 0.3f + half - r.cells_z * 0.15f};
    }
    return at;
}

KernelVec3 local(const gs::PreparedScene& s, const KernelVec3& p) {
    return KernelVec3{p.x - s.config.scene_offset.x, p.y - s.config.scene_offset.y, p.z - s.config.scene_offset.z};
}

struct Trees {
    int inside = 0, outside = 0;
    float least_gap = 1e9f;   // trunk (flare included) to the nearest kept line
};

Trees trees_of(const gs::PreparedScene& s, const std::vector<std::array<const char*, 2>>& lines, const std::vector<const char*>& outline) {
    auto at = points_of(s);
    terrain::CanopyParams params;
    terrain::CanopyStructures canopy;
    bool has = false;
    std::string error;
    require(terrain::recipe_canopy(s.terrain_recipe.recipe, &params, &canopy, &has, &error) && has);
    require(canopy.nodes.empty() && canopy.roads.empty());   // trees and nothing over them
    Trees out;
    for (const terrain::CanopyTrunk& t : canopy.trunks) {
        const KernelVec3 c{t.x_mm / 1000.0f, 0.0f, t.z_mm / 1000.0f};
        const float r = t.radius_mm / 1000.0f * params.flare_q16 / 65536.0f;
        for (const auto& l : lines) out.least_gap = std::min(out.least_gap, to_line(c, at[l[0]], at[l[1]]) - r);
        bool in = false;
        for (std::size_t i = 0, j = outline.size() - 1; i < outline.size(); j = i++) {
            const KernelVec3 a = at[outline[i]], b = at[outline[j]];
            if ((a.z > c.z) != (b.z > c.z) && c.x < (b.x - a.x) * (c.z - a.z) / (b.z - a.z) + a.x) in = !in;
        }
        ++(in ? out.inside : out.outside);
    }
    return out;
}

void every_map_is_the_figure() {
    int mirrored = 0;
    constexpr int kSeeds = 16;
    for (int seed = 1; seed <= kSeeds; ++seed) {
        const gs::PreparedScene s = map_of(catalog_root() / "gameplay_catalog.yaml", seed);
        if (!s.ok) std::fprintf(stderr, "seed %d: %s\n", seed, s.error.c_str());
        require(s.ok);
        auto at = points_of(s);
        const auto& nodes = rule_of(s.config).nodes;
        const std::array<const char*, 4> names{"centre", "left", "right", "boss"};
        for (std::size_t k = 0; k < names.size(); ++k) require(flat(local(s, nodes[k + 1].spawn.position), at[names[k]]) < 1.0f);
        require(flat(local(s, s.config.player.spawn_position), at["entrance"]) < 6.0f);
        const Trees trees = trees_of(s,
            {{"entrance", "left"}, {"entrance", "centre"}, {"entrance", "right"}, {"left", "boss"}, {"centre", "boss"}, {"right", "boss"}},
            {"entrance", "left", "boss", "right"});
        require(trees.inside == 2 && trees.outside >= 12);
        require(trees.least_gap >= 3.0f - 0.01f);
        const KernelVec3 e = at["entrance"], b = at["boss"], l = at["left"];
        // Left of the way in, seen from above with +x right and +z up, unless mirrored.
        mirrored += (b.x - e.x) * (l.z - e.z) - (b.z - e.z) * (l.x - e.x) < 0.0f ? 1 : 0;
    }
    std::printf("[maps] %d seeds as drawn, %d mirrored\n", kSeeds, mirrored);
    require(mirrored >= 3 && mirrored <= kSeeds - 3);
}

// The catalog with the scene's text changed.
class Edited {
public:
    Edited() : root_(fs::path(std::getenv("TEST_TMPDIR")) / "forest_level_edited") {
        fs::remove_all(root_);
        fs::copy(catalog_root(), root_, fs::copy_options::recursive);
        std::ifstream in(root_ / kScene);
        require(in.good());
        text_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        in.close();
        fs::remove(root_ / kScene);      // the copy is read-only
    }
    ~Edited() { fs::remove_all(root_); }
    std::string replaced(const std::string& from, const std::string& to) const {
        const std::size_t at = text_.find(from);
        if (at == std::string::npos) std::fprintf(stderr, "not in the scene: %s\n", from.c_str());
        require(at != std::string::npos);
        std::string out = text_;
        return out.replace(at, from.size(), to);
    }
    // From `from` up to `to`.
    std::string between(const std::string& from, const std::string& to, const std::string& with) const {
        const std::size_t a = text_.find(from), b = text_.find(to);
        require(a != std::string::npos && b != std::string::npos && a < b);
        return text_.substr(0, a) + with + text_.substr(b);
    }
    fs::path write(const std::string& scene) const {
        std::ofstream(root_ / kScene) << scene;
        return root_ / "gameplay_catalog.yaml";
    }
    void refused(const std::string& from, const std::string& to, const std::string& why) const {
        const gs::PreparedScene s = map_of(write(replaced(from, to)), 1);
        if (s.ok || s.error.find(why) == std::string::npos) std::fprintf(stderr, "%s: ok %d, %s\n", to.c_str(), s.ok, s.error.c_str());
        require(!s.ok && s.error.find(why) != std::string::npos);
    }

private:
    fs::path root_;
    std::string text_;
};

void another_figure_is_another_text(const Edited& edited) {
    const fs::path catalog = edited.write(edited.between("      points:\n", "  grounds:",
        "      points:\n"
        "        centre: {stamp: 5, x: -30.0, z: 30.0}\n"
        "        entrance: {stamp: 7, x: 0.0, z: 0.0, facing: centre}\n"
        "        left: {stamp: 5, x: 5.0, z: 60.0}\n"
        "        boss: {stamp: 6, x: -20.0, z: 105.0}\n"
        "        right: {stamp: 5, x: 40.0, z: 85.0}\n"
        "      turn_jitter_degrees: 8.0\n"
        "      clear_paths: {width: 8.0, lines: [[entrance, centre], [centre, left], [left, right], [right, boss]]}\n"
        "      trees: {inside: {radius: [4.0, 5.0], spacing: 30.0}, outline: [entrance, centre, boss, right]}\n"));
    for (int seed = 1; seed <= 4; ++seed) {
        const gs::PreparedScene s = map_of(catalog, seed);
        if (!s.ok) std::fprintf(stderr, "seed %d: %s\n", seed, s.error.c_str());
        require(s.ok);
        auto at = points_of(s);
        require(std::fabs(flat(at["left"], at["boss"]) - std::hypot(25.0f, 45.0f)) <= 10.0f);
        require(flat(local(s, rule_of(s.config).nodes[1].spawn.position), at["centre"]) < 1.0f);
        const Trees trees = trees_of(s, {{"entrance", "centre"}, {"centre", "left"}, {"left", "right"}, {"right", "boss"}},
            {"entrance", "centre", "boss", "right"});
        require(trees.least_gap >= 4.0f - 0.01f);
    }
    std::printf("[figure] a bent line of the same stamps: 4 seeds\n");
}

void wrong_ones_are_refused(const Edited& edited) {
    edited.refused("[entrance, left], [entrance, centre]", "[entrance, lefty], [entrance, centre]", "names no point: lefty");
    edited.refused("facing: boss", "facing: nobody", "names no point: nobody");
    edited.refused("at: [{point: centre}]", "at: [{point: middle}]", "names no point of terrain stamps.group: middle");
    edited.refused("centre: {stamp: 5,", "centre: {stamp: 999,", "which has no template");
    edited.refused("x: 0.0, z: 92.0", "x: 0.0, z: 192.0", "more than the map holds");
    edited.refused("radius: [4.0, 6.0]", "radius: [6.0, 4.0]", "between radius");
    edited.refused("tolerance: 5.0", "tolerance: 1.0", "tolerance must be 4.3 m or more");
    edited.refused("inside: none", "inside: some", "trees inside is none or");
    edited.refused("type: forest_trunks", "type: desert", "need a biome with the canopy");
    edited.refused("    group:\n", "    require: [{id: 5}]\n    group:\n", "not both");
    std::printf("[refused] ten mistakes, each by name\n");
}

void a_round_on_a_real_map() {
    gs::PreparedScene s = map_of(catalog_root() / "gameplay_catalog.yaml", 3);
    require(s.ok);
    gs::GameServerGameplayConfig config = s.config;
    const gs::GameRuleConfig rule = rule_of(config);
    // The rule runs here, beside the server's own directors.
    config.game_rules.clear();
    config.world_rule_spawns.clear();
    config.patrols.clear();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 64;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    require(Kernel_StartDedicatedServer(kernel, 8481));
    KernelStaticSceneSlotConfig ground{};
    ground.struct_size = sizeof(ground);
    ground.slot = kSlot;
    ground.offset = config.scene_offset;
    ground.artifact_bytes = s.collision_artifact.data();
    ground.artifact_size = static_cast<std::uint32_t>(s.collision_artifact.size());
    ground.scene_id = config.static_collision_scene.scene_id;
    ground.collider_id = config.static_collision_scene.collider_id + kSlot;
    ground.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_AddStaticSceneSlot(kernel, &ground));
    {
        gs::AgentRuntimeManager manager(kernel, config);
        manager.set_scene_bounds(gs::scene_slot_bounds(kSlot));
        require(manager.preload_directors());
        const gs::PatrolNavigation& navigation = manager.patrol_navigation();
        require(navigation.valid());
        gs::GameRuleDirector director({rule});
        const auto state = [&](std::uint32_t net_id) {
            KernelServerEntityState out{};
            out.struct_size = sizeof(out);
            require(Kernel_ServerGetEntityState(kernel, net_id, &out));
            return out;
        };
        const auto count_of = [&](KernelEntityType type, const char* name) {
            std::uint32_t id = 0;
            for (const gs::EntityTemplateConfig& t : config.entity_templates)
                if (t.name == name) id = t.actor_template_id;
            require(id != 0u);
            std::array<KernelServerEntityState, 256> states{};
            for (auto& e : states) e.struct_size = sizeof(e);
            const std::uint32_t n = std::min(256u, Kernel_ServerQueryEntities(kernel, type, states.data(), 256u));
            return static_cast<int>(std::count_if(states.begin(), states.begin() + n,
                [id](const KernelServerEntityState& e) { return e.valid != 0u && e.entity_template_id == id; }));
        };
        KernelServerEntityCreateInfo info{};
        info.struct_size = sizeof(info);
        for (const gs::EntityTemplateConfig& t : config.entity_templates)
            if (t.name == "player") info.entity_template_id = t.actor_template_id;
        info.position = config.player.spawn_position;
        info.rotation = kFacing;
        std::uint32_t player = 0;
        require(Kernel_ServerCreateEntity(kernel, &info, &player));
        KernelVec3 stand = info.position;
        const auto run = [&](int most, const std::function<bool()>& done) {
            for (int tick = 0; tick < most; ++tick) {
                if (done()) return true;
                // The fight is not what this is about: it lives and stays.
                require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
                require(Kernel_ServerSetEntityTransform(kernel, player, &stand, &kFacing));
                gs::AgentBudget budget;
                budget.ceiling = 0u;
                director.tick(kernel, &navigation, &budget, &manager.spawner_director());
                manager.tick(kTickSeconds);
                Kernel_Update(kernel, kTickSeconds);
            }
            return done();
        };
        const auto altar = [&](std::size_t i) { return director.altars().at(i); };
        const auto light = [&](std::size_t i) {
            stand = state(altar(i).net_id).position;
            stand.x += 3.0f;
            stand.y += 0.5f;
            director.note_activated(altar(i).net_id);
        };
        const auto finished = [&] { return director.runtimes()[0].status == gs::GameRuleStatus::kCompleted; };
        const auto never = [] { return false; };

        // All four open from the start: none has to be done first.
        require(run(10, [&] { return director.altars().size() == 4u; }));

        light(0);
        int gingerbread = 0, others = 0, ticks = 0;
        require(run(1500, [&] {
            ++ticks;
            gingerbread = std::max(gingerbread, count_of(KernelEntityType_Actor, "gingerbread"));
            others += count_of(KernelEntityType_Actor, "gingerbread_warrior") + count_of(KernelEntityType_Actor, "gingerbread_mage");
            return altar(0).state == State::kDone;
        }));
        std::printf("[round] centre held in %d ticks, at most %d gingerbread at once\n", ticks, gingerbread);
        require(ticks >= 1345 && ticks <= 1365 && gingerbread >= 4 && gingerbread <= 6 && others == 0);

        light(1);
        require(run(600, [&] { return altar(1).guard_net_ids.size() == 2u; }));
        for (const std::uint32_t guard : altar(1).guard_net_ids) require(Kernel_ServerSetEntityHealth(kernel, guard, 0u));
        require(run(30, [&] { return altar(1).state == State::kDone; }));

        // The right one is left alone, and the boss lit, once the guards' door is gone.
        require(run(90, [&] { return count_of(KernelEntityType_Prop, "reinforcement_portal") == 0; }));
        light(3);
        require(run(30, [&] { return count_of(KernelEntityType_Actor, "gingerbread_warlord") == 1; }));
        int doors = 0;
        require(run(1500, [&] {
            doors += count_of(KernelEntityType_Prop, "reinforcement_portal");
            return altar(3).progress >= 1.0f || altar(3).state == State::kDone;
        }));
        run(90, never);
        // Held, and still it stands: no way home, and no door has opened.
        require(count_of(KernelEntityType_Actor, "gingerbread_warlord") == 1);
        require(!finished() && director.required_boss_undefeated() && doors == 0);
        require(altar(2).state == State::kOpen);
        std::uint32_t boss = 0;
        for (const auto& b : director.runtimes()[0].bosses) boss = b.net_id != 0u ? b.net_id : boss;
        require(boss != 0u && Kernel_ServerSetEntityHealth(kernel, boss, 0u));
        require(run(10, finished));
        require(!director.required_boss_undefeated());
        std::printf("[round] two altars, the boss held and dead: the way home opens\n");
    }
    Kernel_Destroy(kernel);
}

// Lit from any side of its altar, the boss goes for whoever lit it at once. It
// comes out across the altar from them, which hides them from it: before it was
// told who was there it stood on that spot until they walked into its sight.
void the_boss_goes_for_who_lit_it() {
    gs::PreparedScene s = map_of(catalog_root() / "gameplay_catalog.yaml", 3);
    require(s.ok);
    gs::GameServerGameplayConfig config = s.config;
    config.game_rules = {rule_of(s.config)};
    config.world_rule_spawns.clear();
    config.patrols.clear();
    constexpr int kSides = 4;
    for (int side = 0; side < kSides; ++side) {
        KernelConfig kernel_config{};
        kernel_config.mode = KernelMode_DedicatedServer;
        kernel_config.tick.server_tick_rate = 30;
        kernel_config.tick.snapshot_rate = 30;
        kernel_config.max_events = 256;
        kernel_config.max_render_states = 64;
        KernelHandle* kernel = Kernel_Create(&kernel_config);
        require(kernel != nullptr);
        require(gs::load_kernel_gameplay_catalog(kernel, config));
        require(Kernel_StartDedicatedServer(kernel, static_cast<std::uint16_t>(8482 + side)));
        KernelStaticSceneSlotConfig ground{};
        ground.struct_size = sizeof(ground);
        ground.slot = kSlot;
        ground.offset = config.scene_offset;
        ground.artifact_bytes = s.collision_artifact.data();
        ground.artifact_size = static_cast<std::uint32_t>(s.collision_artifact.size());
        ground.scene_id = config.static_collision_scene.scene_id;
        ground.collider_id = config.static_collision_scene.collider_id + kSlot;
        ground.collision_layer = config.static_collision_scene.collision_layer;
        require(Kernel_AddStaticSceneSlot(kernel, &ground));
        {
            gs::AgentRuntimeManager manager(kernel, config);
            manager.set_scene_bounds(gs::scene_slot_bounds(kSlot));
            require(manager.preload_directors());
            const auto state = [&](std::uint32_t net_id) {
                KernelServerEntityState out{};
                out.struct_size = sizeof(out);
                require(Kernel_ServerGetEntityState(kernel, net_id, &out));
                return out;
            };
            KernelServerEntityCreateInfo info{};
            info.struct_size = sizeof(info);
            for (const gs::EntityTemplateConfig& t : config.entity_templates)
                if (t.name == "player") info.entity_template_id = t.actor_template_id;
            info.position = config.player.spawn_position;
            info.rotation = kFacing;
            std::uint32_t player = 0;
            require(Kernel_ServerCreateEntity(kernel, &info, &player));
            KernelVec3 stand = info.position;
            const auto step = [&] {
                require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
                require(Kernel_ServerSetEntityTransform(kernel, player, &stand, &kFacing));
                manager.tick(kTickSeconds);
                Kernel_Update(kernel, kTickSeconds);
            };
            for (int tick = 0; tick < 10; ++tick) step();
            const auto altars = manager.game_rule_director().altars();
            require(altars.size() == 4u);
            const std::uint32_t altar = altars[3].net_id;
            const float angle = 6.2831853f * static_cast<float>(side) / kSides;
            stand = state(altar).position;
            stand.x += 2.0f * std::cos(angle);
            stand.y += 0.5f;
            stand.z += 2.0f * std::sin(angle);
            step();
            manager.note_prop_activated(altar);
            std::uint32_t boss = 0;
            KernelVec3 out{};
            float started = 0.0f;
            int ticks = 0;
            for (; ticks < 30 * 20; ++ticks) {
                step();
                if (boss == 0u) {
                    for (const auto& fight : manager.game_rule_director().boss_fights()) boss = fight.net_id;
                    if (boss == 0u) continue;
                    out = state(boss).position;
                    started = flat(out, stand);
                    require(started > 12.0f);
                }
                if (started - flat(state(boss).position, stand) > 2.0f) break;
            }
            std::printf("[boss] lit from side %d, %.1f m away: %.1f s to come 2 m nearer\n",
                        side, started, ticks * kTickSeconds);
            std::fflush(stdout);
            require(boss != 0u && ticks < 30 * 4);
        }
        Kernel_Destroy(kernel);
    }
}

}  // namespace

int main() {
    every_map_is_the_figure();
    {
        const Edited edited;
        another_figure_is_another_text(edited);
        wrong_ones_are_refused(edited);
    }
    a_round_on_a_real_map();
    the_boss_goes_for_who_lit_it();
    std::printf("forest_level_test passed\n");
    return 0;
}
