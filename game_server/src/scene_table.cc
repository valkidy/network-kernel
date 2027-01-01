#include "game_server/src/scene_table.h"

#include "game_server/src/altar_layout.h"

#include <cmath>
#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <random>
#include <span>
#include <utility>

#include <DetourNavMesh.h>
#include <spdlog/spdlog.h>

#include "game_server/src/level_arrival.h"
#include "game_server/src/scene_placement.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_navmesh.h"
#include "game_server/src/terrain_catalog.h"

namespace network_example::game_server {
namespace {

void shift(KernelVec3* position, const KernelVec3& offset) {
    position->x += offset.x;
    position->y += offset.y;
    position->z += offset.z;
}

// A controller spec's world-space parts: a game rule's route and any guard
// anchor. (A world rule's route is offsets from the spawn; see the caller.)
void shift_controller(AgentControllerSpec* spec, const KernelVec3& offset, bool route_is_world) {
    if (route_is_world) {
        for (KernelVec3& point : spec->route) shift(&point, offset);
    }
    if (spec->has_anchor) shift(&spec->anchor, offset);
}

}  // namespace

KernelVec3 scene_slot_offset(std::uint32_t slot) {
    return KernelVec3{kSceneSlotSpacing * static_cast<float>(slot), 0.0f, 0.0f};
}

SceneBounds scene_slot_bounds(std::uint32_t slot) {
    const float center = kSceneSlotSpacing * static_cast<float>(slot);
    return SceneBounds{true, center - kSceneSlotSpacing * 0.5f, center + kSceneSlotSpacing * 0.5f};
}

std::uint32_t scene_slot_of(float x) {
    const float index = std::floor(x / kSceneSlotSpacing + 0.5f);
    if (!(index >= 0.0f) || index >= static_cast<float>(kSceneSlotCount)) {
        return kSceneSlotCount;
    }
    return static_cast<std::uint32_t>(index);
}

void offset_scene_config(GameServerGameplayConfig* config, std::uint32_t slot) {
    const KernelVec3 offset = scene_slot_offset(slot);
    config->scene_offset = offset;
    shift(&config->player.spawn_position, offset);
    shift(&config->level_gate.entrance.position, offset);
    shift(&config->level_gate.arrival.position, offset);
    for (KernelVec3& nest : config->level_nests.positions) shift(&nest, offset);
    for (ScenePropConfig& prop : config->scene_props) shift(&prop.position, offset);
    for (SceneItemConfig& item : config->scene_items) shift(&item.position, offset);
    for (AgentRouteConfig& route : config->agent_routes) {
        for (KernelVec3& point : route.waypoints) shift(&point, offset);
    }
    PlayableBoundsConfig& bounds = config->map.playable_bounds;
    if (bounds.authored) {
        bounds.min_x += offset.x;
        bounds.max_x += offset.x;
        bounds.min_z += offset.z;
        bounds.max_z += offset.z;
    }
    for (GameRuleConfig& rule : config->game_rules) {
        for (GameRuleNodeConfig& node : rule.nodes) {
            if (!node.has_spawn_effect) continue;
            shift(&node.spawn.position, offset);
            shift_controller(&node.spawn.controller, offset, true);
        }
    }
    for (WorldRuleSpawnConfig& rule : config->world_rule_spawns) {
        shift(&rule.position, offset);
        // A world rule's route is offsets from each agent's spawn point.
        shift_controller(&rule.controller, offset, false);
    }
    for (PatrolDefinitionConfig& patrol : config->patrols) {
        shift(&patrol.area.center, offset);
    }
}

float terrain_ground_height(const terrain::HeightGrid& heights, float x, float z) {
    const auto sample = [](float metres, std::int32_t samples) {
        const long index = std::lround((metres + static_cast<float>(samples - 1) * 0.15f) / 0.3f);
        return static_cast<std::int32_t>(std::clamp<long>(index, 0L, samples - 1L));
    };
    const std::int32_t i = sample(x, heights.samples_x);
    const std::int32_t j = sample(z, heights.samples_z);
    return static_cast<float>(heights.cm[static_cast<std::size_t>(j) * static_cast<std::size_t>(heights.samples_x) +
        static_cast<std::size_t>(i)]) / 100.0f;
}

KernelVec3 stamp_site_on_map(
    const terrain::TerrainRecipe& recipe,
    const terrain::TerrainPlacement& placement,
    const terrain::StampAsset& stamp,
    const StampSiteConfig& site) {
    const std::int32_t e = stamp.cells_x;
    const std::int32_t want_x = std::clamp(static_cast<std::int32_t>(std::lround(site.x / 0.3f)), 0, e);
    const std::int32_t want_z = std::clamp(static_cast<std::int32_t>(std::lround(site.z / 0.3f)), 0, e);
    // turn_source maps map samples to stamp samples; the way back is the
    // sample that maps to this one.
    std::int32_t found_u = 0;
    std::int32_t found_v = 0;
    for (std::int32_t v = 0; v <= e; ++v) {
        for (std::int32_t u = 0; u <= e; ++u) {
            std::int32_t lx = 0;
            std::int32_t lz = 0;
            terrain::turn_source(u, v, e, placement.turns, placement.mirror, &lx, &lz);
            if (lx == want_x && lz == want_z) {
                found_u = u;
                found_v = v;
            }
        }
    }
    return KernelVec3{
        static_cast<float>((placement.x_cells + found_u) * 0.3 - recipe.cells_x * 0.15),
        0.0f,
        static_cast<float>((placement.z_cells + found_v) * 0.3 - recipe.cells_z * 0.15),
    };
}

namespace {

// A portable generator (no std distribution, whose output differs between
// standard libraries): the same seed draws the same level everywhere, which is
// what seed_override replays.
struct SplitMix {
    std::uint64_t state;
    std::uint64_t next() {
        std::uint64_t z = (state += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    std::uint64_t below(std::uint64_t n) { return n == 0u ? 0u : next() % n; }
};

// Where a placed stamp's own frame lands on the map: its low corner's local
// point (x, z) goes to origin + x * along_x + z * along_z, and its border to
// base_y. Measured through stamp_site_on_map, so it is the recipe's own turn
// and mirror rule and never a second copy of it.
struct StampFrame {
    float centre = 0.0f;  // the stamp's local centre, on both axes
    KernelVec3 at_centre{};
    float along_x[2] = {1.0f, 0.0f};  // map (x, z) of local +x
    float along_z[2] = {0.0f, 1.0f};  // map (x, z) of local +z
    float base_y = 0.0f;
    bool mirror = false;
    float turn = 0.0f;  // radians about +y, after the mirror
};

StampFrame stamp_frame(
    const terrain::TerrainRecipe& recipe,
    const terrain::TerrainPlacement& placement,
    const terrain::StampAsset& stamp) {
    StampFrame frame;
    frame.centre = static_cast<float>(stamp.cells_x) * 0.15f;
    constexpr float kProbe = 3.0f;  // 10 cells: exact on the grid
    const KernelVec3 c = stamp_site_on_map(recipe, placement, stamp, StampSiteConfig{frame.centre, frame.centre});
    const KernelVec3 x = stamp_site_on_map(recipe, placement, stamp, StampSiteConfig{frame.centre + kProbe, frame.centre});
    const KernelVec3 z = stamp_site_on_map(recipe, placement, stamp, StampSiteConfig{frame.centre, frame.centre + kProbe});
    frame.at_centre = c;
    frame.along_x[0] = (x.x - c.x) / kProbe;
    frame.along_x[1] = (x.z - c.z) / kProbe;
    frame.along_z[0] = (z.x - c.x) / kProbe;
    frame.along_z[1] = (z.z - c.z) / kProbe;
    frame.base_y = static_cast<float>(placement.base_cm) / 100.0f;
    frame.mirror = frame.along_x[0] * frame.along_z[1] - frame.along_x[1] * frame.along_z[0] < 0.0f;
    // A mirror flips the stamp's x only, so local +z shows the turn alone.
    frame.turn = std::atan2(frame.along_z[0], frame.along_z[1]);
    return frame;
}

KernelVec3 on_map(const StampFrame& frame, const KernelVec3& local) {
    const float dx = local.x - frame.centre;
    const float dz = local.z - frame.centre;
    return KernelVec3{
        frame.at_centre.x + dx * frame.along_x[0] + dz * frame.along_z[0],
        frame.base_y + local.y,
        frame.at_centre.z + dx * frame.along_x[1] + dz * frame.along_z[1]};
}

KernelQuat multiply(const KernelQuat& a, const KernelQuat& b) {
    return KernelQuat{
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

KernelQuat on_map(const StampFrame& frame, KernelQuat local) {
    if (frame.mirror) {
        // Reflected through the stamp's x: (x, y, z, w) -> (x, -y, -z, w).
        local = KernelQuat{local.x, -local.y, -local.z, local.w};
    }
    const KernelQuat turn{0.0f, std::sin(frame.turn * 0.5f), 0.0f, std::cos(frame.turn * 0.5f)};
    return multiply(turn, local);
}

float yaw_on_map(const StampFrame& frame, float yaw) {
    return frame.turn + (frame.mirror ? -yaw : yaw);
}

struct Limit {
    std::uint32_t min = 0;
    std::uint32_t max = 0xffffffffu;
};

// One site of one placed stamp, and the option it holds (-1: nothing).
struct Pick {
    std::size_t placement = 0;
    std::int32_t site = -1;  // -1: a stamp with no sites, holding a nest at its centre
    std::int32_t option = -1;
};

}  // namespace

// What the placed stamps put on the map (docs/LEVEL_AUTHORING_TOOLS_PLAN.md
// G4): every site draws one option, weighted, in a shuffled placement order so
// no stamp fills a ceiling first; per-map limits hold across the whole map, a
// short minimum is made up by switching sites that can hold the template; a
// level's nests keep their own ceiling. Nests go to level_nests, everything else
// to scene_props, and stamp barriers to player_barriers, all turned and
// mirrored with their stamp. Throws when a minimum cannot be met.
namespace {

std::uint32_t pick_template(const TerrainCatalogConfig& terrain, std::uint32_t nest,
    const terrain::TerrainRecipe& recipe, const Pick& pick) {
    if (pick.site < 0) return pick.option >= 0 ? nest : 0u;
    if (pick.option < 0) return 0u;
    const StampContentConfig& content = terrain.stamp_contents[recipe.placements[pick.placement].stamp];
    return content.sites[static_cast<std::size_t>(pick.site)]
        .options[static_cast<std::size_t>(pick.option)].entity_template_id;
}

// The draw of place_stamp_contents, writing nothing: the picks, or why this
// recipe's stamps cannot meet the per-map limits (empty when they can).
std::string draw_stamp_contents(const TerrainCatalogConfig& terrain, const LevelNestsConfig& nests,
    const terrain::TerrainRecipe& recipe, std::vector<Pick>* out_picks) {
    const std::uint32_t nest = nests.entity_template_id;
    if (terrain.stamp_contents.size() != terrain.library.stamps.size()) {
        throw std::runtime_error("stamp contents and stamp library disagree");
    }

    std::map<std::uint32_t, Limit> limits;
    for (const terrain::TerrainPlacement& placement : recipe.placements) {
        for (const StampPlacementLimit& l : terrain.stamp_contents[placement.stamp].per_map_limits) {
            Limit& limit = limits[l.entity_template_id];
            limit.min = std::max(limit.min, l.min);
            limit.max = std::min(limit.max, l.max);
        }
    }
    if (nest != 0u) {
        Limit& limit = limits[nest];
        limit.max = std::min(limit.max, nests.max_count);
    }
    for (const auto& [id, limit] : limits) {
        if (limit.min > limit.max) {
            return "per_map_limits for entity template " + std::to_string(id) +
                " ask for at least " + std::to_string(limit.min) + " but at most " + std::to_string(limit.max);
        }
    }
    const auto max_of = [&](std::uint32_t id) {
        const auto found = limits.find(id);
        return found == limits.end() ? 0xffffffffu : found->second.max;
    };
    const auto min_of = [&](std::uint32_t id) {
        const auto found = limits.find(id);
        return found == limits.end() ? 0u : found->second.min;
    };

    SplitMix rng{static_cast<std::uint64_t>(static_cast<std::uint32_t>(recipe.seed)) * 0x2545f4914f6cdd1dull + 1u};
    std::vector<std::size_t> order(recipe.placements.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    for (std::size_t i = order.size(); i > 1u; --i) {
        std::swap(order[i - 1u], order[rng.below(i)]);
    }

    std::map<std::uint32_t, std::uint32_t> counts;
    std::vector<Pick> picks;
    const auto template_of = [&](const Pick& pick) { return pick_template(terrain, nest, recipe, pick); };
    for (const std::size_t index : order) {
        const StampContentConfig& content = terrain.stamp_contents[recipe.placements[index].stamp];
        if (!content.has_sites) {
            // As before sites existed: a level's nest at the stamp's centre.
            Pick pick{index, -1, -1};
            if (nest != 0u && counts[nest] < max_of(nest)) {
                pick.option = 0;
                ++counts[nest];
            }
            picks.push_back(pick);
            continue;
        }
        for (std::size_t s = 0; s < content.sites.size(); ++s) {
            const StampSiteDefinition& site = content.sites[s];
            std::uint64_t total = 0;
            for (const StampSiteOptionConfig& o : site.options) {
                if (o.entity_template_id == 0u || counts[o.entity_template_id] < max_of(o.entity_template_id)) {
                    total += o.weight;
                }
            }
            Pick pick{index, static_cast<std::int32_t>(s), -1};
            std::uint64_t roll = rng.below(total);
            for (std::size_t o = 0; total != 0u && o < site.options.size(); ++o) {
                const StampSiteOptionConfig& option = site.options[o];
                if (option.entity_template_id != 0u &&
                    counts[option.entity_template_id] >= max_of(option.entity_template_id)) {
                    continue;
                }
                if (roll < option.weight) {
                    pick.option = static_cast<std::int32_t>(o);
                    break;
                }
                roll -= option.weight;
            }
            const std::uint32_t chosen = template_of(pick);
            if (chosen != 0u) ++counts[chosen];
            picks.push_back(pick);
        }
    }

    // Minimums: switch sites that can hold the template, from what they drew,
    // as long as that does not take another template under its own minimum.
    for (const auto& [id, limit] : limits) {
        for (Pick& pick : picks) {
            if (counts[id] >= limit.min) break;
            if (pick.site < 0) continue;
            const std::uint32_t held = template_of(pick);
            if (held == id || (held != 0u && counts[held] <= min_of(held))) continue;
            const StampSiteDefinition& site = terrain.stamp_contents[recipe.placements[pick.placement].stamp]
                .sites[static_cast<std::size_t>(pick.site)];
            std::uint64_t total = 0;
            for (const StampSiteOptionConfig& o : site.options) {
                if (o.entity_template_id == id) total += o.weight;
            }
            if (total == 0u) continue;
            std::uint64_t roll = rng.below(total);
            for (std::size_t o = 0; o < site.options.size(); ++o) {
                if (site.options[o].entity_template_id != id) continue;
                if (roll < site.options[o].weight) {
                    if (held != 0u) --counts[held];
                    pick.option = static_cast<std::int32_t>(o);
                    ++counts[id];
                    break;
                }
                roll -= site.options[o].weight;
            }
        }
        if (counts[id] < limit.min) {
            return "per_map_limits: entity template " + std::to_string(id) + " needs " +
                std::to_string(limit.min) + " on the map, and its stamps hold only " + std::to_string(counts[id]);
        }
    }
    *out_picks = std::move(picks);
    return {};
}

}  // namespace

std::string check_stamp_contents(const GameServerGameplayConfig& config, const terrain::TerrainRecipe& recipe) {
    // A catalog whose contents do not match its stamps is place_stamp_contents'
    // to report; no layout changes it.
    if (config.terrain.stamp_contents.size() != config.terrain.library.stamps.size()) return {};
    std::vector<Pick> picks;
    return draw_stamp_contents(config.terrain, config.level_nests, recipe, &picks);
}

// A site option of the level gate's exit template is the map's entrance: it
// goes to *entrance (the first one drawn) instead of scene_props, since the
// kernel spawns that exit with its gate. One of the gate itself is the way
// back, level_gate.entrance: game_server stands that portal up when the level
// is ready, so it is no scene prop either.
void place_stamp_contents(
    GameServerGameplayConfig* config,
    const terrain::HeightGrid& heights,
    const terrain::TerrainRecipe& recipe,
    std::optional<StampEntrance>* entrance) {
    std::optional<StampEntrance> dropped;
    if (entrance == nullptr) entrance = &dropped;
    std::uint32_t gate_exit = 0u;
    std::uint32_t gate_entrance = 0u;
    for (const EntityTemplateConfig& t : config->entity_templates) {
        if (t.name == kLevelGateExitTemplate) gate_exit = t.actor_template_id;
        if (t.name == kLevelGateEntranceTemplate) gate_entrance = t.actor_template_id;
    }
    const TerrainCatalogConfig& terrain = config->terrain;
    LevelNestsConfig& nests = config->level_nests;
    const std::uint32_t nest = nests.entity_template_id;
    std::vector<Pick> picks;
    const std::string why = draw_stamp_contents(terrain, nests, recipe, &picks);
    if (!why.empty()) throw std::runtime_error(why);
    const auto template_of = [&](const Pick& pick) { return pick_template(terrain, nest, recipe, pick); };

    for (const Pick& pick : picks) {
        const terrain::TerrainPlacement& placement = recipe.placements[pick.placement];
        const terrain::StampAsset& stamp = terrain.library.stamps[placement.stamp];
        const StampFrame frame = stamp_frame(recipe, placement, stamp);
        const std::uint32_t id = template_of(pick);
        if (pick.site >= 0 && pick.option >= 0) {
            const StampSiteOptionConfig& option = terrain.stamp_contents[placement.stamp]
                .sites[static_cast<std::size_t>(pick.site)].options[static_cast<std::size_t>(pick.option)];
            if (!option.tag.empty()) {
                KernelVec3 at = on_map(frame, option.position);
                if (option.grounded) at.y = terrain_ground_height(heights, at.x, at.z);
                GameServerGameplayConfig::LevelSite site{option.tag, at, option.hold_radius};
                // A group's stamps come first, in its points' order (layout_stamps).
                if (terrain.layout.group.has_value() && pick.placement < terrain.layout.group->points.size()) {
                    site.point = terrain.layout.group->points[pick.placement].name;
                }
                config->level_sites.push_back(std::move(site));
            }
        }
        if (id == 0u) continue;
        if (pick.site < 0) {
            KernelVec3 at = frame.at_centre;
            at.y = terrain_ground_height(heights, at.x, at.z);
            nests.positions.push_back(at);
            continue;
        }
        const StampSiteOptionConfig& option = terrain.stamp_contents[placement.stamp]
            .sites[static_cast<std::size_t>(pick.site)].options[static_cast<std::size_t>(pick.option)];
        KernelVec3 at = on_map(frame, option.position);
        if (id == nest) {
            if (option.grounded) at.y = terrain_ground_height(heights, at.x, at.z);
            nests.positions.push_back(at);
            continue;
        }
        if (id == gate_exit) {
            if (!entrance->has_value()) *entrance = StampEntrance{at, on_map(frame, option.rotation), option.grounded};
            continue;
        }
        if (id == gate_entrance) {
            SceneGatePose& way_back = config->level_gate.entrance;
            if (way_back.authored) continue;
            // The gate stands upright: only the heading counts.
            bool drop = false;
            KernelVec3 forward = arrival_forward(on_map(frame, option.rotation), &drop);
            const float length = std::hypot(forward.x, forward.z);
            way_back.authored = true;
            way_back.position = at;
            way_back.forward = KernelVec3{forward.x / length, 0.0f, forward.z / length};
            way_back.grounded = option.grounded;
            continue;
        }
        ScenePropConfig prop;
        prop.entity_template_id = id;
        prop.position = at;
        prop.rotation = on_map(frame, option.rotation);
        prop.grounded = option.grounded;  // finish_scene_placement grounds it
        config->scene_props.push_back(prop);
    }
    for (const terrain::TerrainPlacement& placement : recipe.placements) {
        const StampContentConfig& content = terrain.stamp_contents[placement.stamp];
        if (content.player_barriers.empty()) continue;
        const StampFrame frame = stamp_frame(recipe, placement, terrain.library.stamps[placement.stamp]);
        for (KernelPlayerBarrierBox box : content.player_barriers) {
            box.center = on_map(frame, box.center);
            box.yaw_radians = yaw_on_map(frame, box.yaw_radians);
            config->player_barriers.push_back(box);
        }
    }
}

namespace {

// Metres walked from the ground to each canopy node: a ramp, or the spiral of a
// trunk that starts down there, then roads, links and the spirals between
// layers. Infinite for one nothing leads to.
std::vector<double> canopy_walk_up(
    const terrain::CanopyStructures& canopy, const terrain::CanopyParams& params, const terrain::HeightGrid& heights) {
    const double grade = std::max(params.spiral_grade_q16 / 65536.0, 0.01);
    std::vector<double> walk(canopy.nodes.size(), std::numeric_limits<double>::infinity());
    struct Way { std::size_t a, b; double metres; };
    std::vector<Way> ways;
    for (std::size_t i = 0; i < canopy.nodes.size(); ++i) {
        const terrain::CanopyNode& n = canopy.nodes[i];
        if (n.kind != terrain::CanopyNodeKind::kAnchor) continue;
        if (canopy.anchors[n.anchor].low == 0u && n.layer == 1u) {
            const double foot = terrain_ground_height(heights, n.x_mm / 1000.0f, n.z_mm / 1000.0f);
            walk[i] = std::max(n.y_mm / 1000.0 - foot, 0.0) / grade;
        }
        for (std::size_t j = 0; j < i; ++j) {
            const terrain::CanopyNode& o = canopy.nodes[j];
            if (o.kind == n.kind && o.anchor == n.anchor)
                ways.push_back({j, i, std::abs(n.y_mm - o.y_mm) / 1000.0 / grade});
        }
    }
    for (const terrain::CanopyRoad& road : canopy.roads) {
        double metres = 0.0, px = 0.0, pz = 0.0;
        for (int i = 0; i <= 32; ++i) {
            double x = 0.0, z = 0.0;
            terrain::canopy_road_point(road, i / 32.0, &x, &z);
            if (i != 0) metres += std::hypot(x - px, z - pz) / 1000.0;
            px = x, pz = z;
        }
        if (road.to < 0) walk[road.from] = std::min(walk[road.from], metres);
        else ways.push_back({static_cast<std::size_t>(road.from), static_cast<std::size_t>(road.to), metres});
    }
    for (bool shorter = true; shorter;) {
        shorter = false;
        for (const Way& w : ways) {
            for (const auto& [from, to] : {std::pair{w.a, w.b}, std::pair{w.b, w.a}}) {
                if (walk[from] + w.metres < walk[to] - 1e-6) walk[to] = walk[from] + w.metres, shorter = true;
            }
        }
    }
    return walk;
}

}  // namespace

std::vector<GameServerGameplayConfig::LevelSite> place_on_canopy(
    const TerrainCatalogConfig& terrain,
    const terrain::HeightGrid& heights,
    const terrain::TerrainRecipe& recipe,
    std::string* why) {
    std::vector<GameServerGameplayConfig::LevelSite> sites;
    terrain::CanopyParams params;
    terrain::CanopyStructures canopy;
    bool has_canopy = false;
    std::vector<double> walk;
    // Another stamp's places up there, which only `avoid` keeps apart, and only
    // on its own layer: an altar may stand right under the king's deck.
    struct Taken { const TerrainCatalogConfig::RequiredOnCanopy* up; std::uint8_t layer; float x, z; };
    std::vector<Taken> taken;
    const auto avoided = [&](const TerrainCatalogConfig::RequiredOnCanopy& a, const TerrainCatalogConfig::RequiredOnCanopy& b) {
        double most = 0.0;
        for (const terrain::RequiredStamp& q : terrain.layout.required)
            for (const terrain::RequiredStamp::Avoid& v : q.avoid)
                if ((q.stamp == a.stamp && v.stamp == b.stamp) || (q.stamp == b.stamp && v.stamp == a.stamp))
                    most = std::max(most, v.distance_m);
        return most;
    };
    for (const TerrainCatalogConfig::RequiredOnCanopy& up : terrain.required_on_canopy) {
        struct Place { float x, y, z, radius, walk; };
        std::vector<Place> standing;         // the ones on the ground, then those picked
        for (const terrain::TerrainPlacement& placement : recipe.placements) {
            if (placement.stamp != up.stamp) continue;
            const KernelVec3 at = stamp_frame(recipe, placement, terrain.library.stamps[placement.stamp]).at_centre;
            standing.push_back({at.x, at.y, at.z, 0.0f, 0.0f});
        }
        const std::size_t ground = standing.size();
        const std::size_t all = static_cast<std::size_t>(up.count);
        // Altars nobody drew (a client's copy of a random map): it has the
        // stamps, and nothing it does needs the rest.
        if (ground >= all || (up.by_altars && up.drawn < 0)) continue;
        if (walk.empty()) {
            std::string error;
            if (!terrain::recipe_canopy(recipe, &params, &canopy, &has_canopy, &error)) {
                *why = "stamps require canopy: " + error;
                return {};
            }
            walk = canopy_walk_up(canopy, params, heights);
        }
        std::vector<std::size_t> fits;
        for (std::size_t i = 0; i < canopy.nodes.size(); ++i) {
            const terrain::CanopyNode& n = canopy.nodes[i];
            if (n.kind != terrain::CanopyNodeKind::kAnchor && n.layer == up.layer && std::isfinite(walk[i]) &&
                terrain::canopy_platform_radius_mm(n, params) / 1000.0f >= up.min_radius) fits.push_back(i);
        }
        // The big round platforms (discs, 17-22 m) before a road's junction
        // pads (4.6 m), then nearer before further: a pad only when the discs
        // have no room (issue 12).
        const auto pad = [&](std::size_t i) { return canopy.nodes[i].kind != terrain::CanopyNodeKind::kDisc; };
        std::stable_sort(fits.begin(), fits.end(), [&](std::size_t a, std::size_t b) {
            return pad(a) != pad(b) ? pad(b) : walk[a] < walk[b];
        });
        // The first set that fits, trying those first.
        const auto pick = [&](const auto& self, std::size_t from) -> bool {
            if (standing.size() == all) return true;
            for (std::size_t f = from; f < fits.size(); ++f) {
                const terrain::CanopyNode& n = canopy.nodes[fits[f]];
                const Place p{n.x_mm / 1000.0f, n.y_mm / 1000.0f, n.z_mm / 1000.0f,
                    terrain::canopy_platform_radius_mm(n, params) / 1000.0f,
                    static_cast<float>(walk[fits[f]])};
                if (std::any_of(standing.begin(), standing.end(), [&](const Place& o) {
                        return std::hypot(o.x - p.x, o.z - p.z) < up.apart_m;
                    }) || std::any_of(taken.begin(), taken.end(), [&](const Taken& o) {
                        return o.layer == up.layer && std::hypot(o.x - p.x, o.z - p.z) < avoided(*o.up, up);
                    })) continue;
                standing.push_back(p);
                if (self(self, f + 1u)) return true;
                standing.pop_back();
            }
            return false;
        };
        if (!pick(pick, 0u)) {
            *why = std::to_string(all - ground) + " of " + terrain.library.stamps[up.stamp].name +
                " on the canopy, which has " + std::to_string(fits.size()) + " platforms wide enough and not enough apart";
            return {};
        }
        for (std::size_t i = ground; i < all; ++i) taken.push_back({&up, up.layer, standing[i].x, standing[i].z});
        for (std::size_t i = ground; i < all; ++i)
            sites.push_back({up.tag, KernelVec3{standing[i].x, standing[i].y, standing[i].z}, 0.0f, true, standing[i].radius, standing[i].walk});
    }
    return sites;
}

namespace {

// spawn_group.at (game_rule_director.h): the first alternative this map has
// becomes the spawn's position. Throws when none does.
void place_game_rule_spawns(
    GameServerGameplayConfig* config,
    const terrain::HeightGrid& heights,
    const terrain::TerrainRecipe& recipe) {
    terrain::CanopyParams params;
    terrain::CanopyStructures canopy;
    bool has_canopy = false;
    bool canopy_read = false;
    const auto find = [&](const GameRuleSpawnAnchor& anchor, GameRuleNodeConfig* node) {
        KernelVec3* out = &node->spawn.position;
        switch (anchor.kind) {
            case GameRuleSpawnAnchor::Kind::kGround:
                *out = KernelVec3{anchor.x, terrain_ground_height(heights, anchor.x, anchor.z), anchor.z};
                return true;
            case GameRuleSpawnAnchor::Kind::kSite: {
                std::uint32_t seen = 0;
                for (const GameServerGameplayConfig::LevelSite& site : config->level_sites) {
                    if (anchor.point.empty() ? site.tag != anchor.site : site.point != anchor.point) continue;
                    if (seen++ == anchor.index) {
                        // A pad has no room for guards: as if the map had not
                        // got this place, so the next alternative is tried.
                        if (node->guards.authored() && site.on_canopy &&
                            site.platform_radius < kGuardPlatformMinRadiusMeters) {
                            return false;
                        }
                        *out = site.position;
                        if (site.hold_radius > 0.0f) node->hold_radius = site.hold_radius;
                        node->hold_on_canopy = site.on_canopy;
                        return true;
                    }
                }
                return false;
            }
            case GameRuleSpawnAnchor::Kind::kCanopy: {
                if (!canopy_read) {
                    std::string error;
                    if (!terrain::recipe_canopy(recipe, &params, &canopy, &has_canopy, &error)) {
                        throw std::runtime_error("game_rule at.canopy: " + error);
                    }
                    canopy_read = true;
                }
                if (!has_canopy) return false;
                const terrain::CanopyNode* best = nullptr;
                double best_d = 0.0;
                for (const terrain::CanopyNode& deck : canopy.nodes) {
                    if (deck.kind == terrain::CanopyNodeKind::kAnchor || deck.layer != anchor.layer) continue;
                    if (node->guards.authored() &&
                        terrain::canopy_platform_radius_mm(deck, params) / 1000.0f < kGuardPlatformMinRadiusMeters) {
                        continue;
                    }
                    const double d = std::hypot(deck.x_mm / 1000.0 - anchor.x, deck.z_mm / 1000.0 - anchor.z);
                    if (best == nullptr || d < best_d) best = &deck, best_d = d;
                }
                if (best == nullptr) return false;
                *out = KernelVec3{best->x_mm / 1000.0f, best->y_mm / 1000.0f, best->z_mm / 1000.0f};
                node->hold_on_canopy = true;
                return true;
            }
        }
        return false;
    };
    for (GameRuleConfig& rule : config->game_rules) {
        for (GameRuleNodeConfig& node : rule.nodes) {
            if (node.spawn.at.empty()) continue;
            bool found = false;
            for (const GameRuleSpawnAnchor& anchor : node.spawn.at) {
                if (find(anchor, &node)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::size_t layer1 = 0, layer2 = 0;
                for (const terrain::CanopyNode& c : canopy.nodes) {
                    if (c.kind != terrain::CanopyNodeKind::kAnchor) (c.layer == 1u ? layer1 : layer2) += 1u;
                }
                throw std::runtime_error("game_rule " + rule.name + " node " + std::to_string(node.node_id) +
                    ": no place in spawn_group.at is on this map (" + std::to_string(config->level_sites.size()) +
                    " tagged sites; canopy " + (has_canopy ? "" : "none ") + std::to_string(layer1) + " layer 1, " +
                    std::to_string(layer2) + " layer 2 platforms)");
            }
            spdlog::info("game_rule {} node {}: spawn at ({:.1f}, {:.2f}, {:.1f})", rule.name, node.node_id,
                node.spawn.position.x, node.spawn.position.y, node.spawn.position.z);
        }
    }
}

}  // namespace

void place_level_content(
    GameServerGameplayConfig* config,
    const terrain::HeightGrid& heights,
    const terrain::TerrainRecipe& recipe) {
    PlayerGameplayDefinition& player = config->player;
    const bool spawn_authored = player.has_spawn_position;
    if (!player.has_spawn_position) {
        player.has_spawn_position = true;
        player.spawn_position = KernelVec3{0.0f, terrain_ground_height(heights, 0.0f, 0.0f) + 1.5f, 0.0f};
    }
    LevelNestsConfig& nests = config->level_nests;
    nests.positions.clear();
    config->level_sites.clear();
    std::optional<StampEntrance> entrance;
    const bool way_back_authored = config->level_gate.entrance.authored;
    place_stamp_contents(config, heights, recipe, &entrance);
    {
        std::string why;
        for (GameServerGameplayConfig::LevelSite& site : place_on_canopy(config->terrain, heights, recipe, &why))
            config->level_sites.push_back(std::move(site));
        if (!why.empty()) throw std::runtime_error(why);
    }
    place_altars(config, entrance.has_value() ? entrance->position : player.spawn_position);
    place_game_rule_spawns(config, heights, recipe);
    // A boss node's exit_gate: the way back beside its altar (issue 24), when
    // no stamp or author put it elsewhere. Towards the map's middle, so it
    // stands off the arena's edge; the reach check below moves it onto
    // walkable ground.
    if (!config->level_gate.entrance.authored) {
        for (const GameRuleConfig& rule : config->game_rules) {
            for (const GameRuleNodeConfig& node : rule.nodes) {
                if (node.boss.exit_gate_distance_meters < 0.0f || config->level_gate.entrance.authored) continue;
                const KernelVec3& altar = node.spawn.position;
                const float length = std::hypot(altar.x, altar.z);
                const float dx = length > 0.01f ? -altar.x / length : 1.0f;
                const float dz = length > 0.01f ? -altar.z / length : 0.0f;
                SceneGatePose& way_back = config->level_gate.entrance;
                way_back.authored = true;
                way_back.position = KernelVec3{altar.x + dx * node.boss.exit_gate_distance_meters, 0.0f,
                    altar.z + dz * node.boss.exit_gate_distance_meters};
                way_back.position.y = terrain_ground_height(heights, way_back.position.x, way_back.position.z);
                // Walked into away from the altar.
                way_back.forward = KernelVec3{dx, 0.0f, dz};
                way_back.grounded = true;
                spdlog::info("game_rule {} node {}: way back {:.1f} m from the altar at ({:.1f}, {:.2f}, {:.1f})",
                    rule.name, node.node_id, node.boss.exit_gate_distance_meters, way_back.position.x,
                    way_back.position.y, way_back.position.z);
            }
        }
    }
    // The arrival (level_arrival.h): on a server, which has the navmesh; an
    // authored arrival or spawn is the author's.
    const std::vector<std::uint8_t>& nav_bytes = config->navigation_mesh.artifact;
    const bool stamp_way_back = !way_back_authored && config->level_gate.entrance.authored;
    const bool choose = !config->level_gate.arrival.authored && !spawn_authored;
    if ((!choose && !stamp_way_back) || !terrain::is_navmesh_tiles(nav_bytes)) return;
    std::string error;
    dtNavMesh* nav = terrain::read_navmesh_tiles(nav_bytes, &error);
    if (nav == nullptr) throw std::runtime_error("level arrival: the navmesh does not read: " + error);
    if (stamp_way_back) {
        // A way back nobody can walk to would strand the party: the default
        // beside the spawn then.
        SceneGatePose& way_back = config->level_gate.entrance;
        terrain::ReachPoint at;
        if (!terrain::nearest_main_reach(*nav, heights, way_back.position.x, way_back.position.z,
                config->level_gate.arrival_choice.stamp_reach_radius_meters, &at, &error)) {
            if (!error.empty()) {
                dtFreeNavMesh(nav);
                throw std::runtime_error("level way back: " + error);
            }
            spdlog::warn("level way back: the stamp's gate at ({:.1f}, {:.1f}) is off the reachable ground; beside the spawn instead",
                way_back.position.x, way_back.position.z);
            way_back = SceneGatePose{};
        } else {
            spdlog::info("level way back: stamp gate at ({:.1f}, {:.1f}, {:.1f})", way_back.position.x, way_back.position.y,
                way_back.position.z);
        }
    }
    if (!choose) {
        dtFreeNavMesh(nav);
        return;
    }
    LevelArrival arrival;
    const bool chosen = choose_level_arrival(heights, nav, entrance, config->level_gate.arrival_choice, &arrival, &error);
    dtFreeNavMesh(nav);
    if (!chosen) throw std::runtime_error("level arrival: " + error);
    config->level_gate.arrival = arrival.arrival;
    config->level_gate.arrival_kind = arrival.kind;
    player.spawn_position = arrival.spawn;
    spdlog::info("{}", arrival.note);
}

PreparedScene prepare_scene(
    const SceneCatalogSource& source,
    const std::string& scene_template,
    std::uint32_t slot,
    TerrainRole role,
    std::span<const std::uint8_t> given_recipe) {
    PreparedScene out;
    try {
        if (slot == 0u || slot >= kSceneSlotCount) {
            out.error = "slot " + std::to_string(slot) + " is not a level slot";
            return out;
        }
        const bool from_bundle = source.bundle != nullptr && !source.bundle->empty();
        const std::uint8_t* bytes = from_bundle ? source.bundle->data() : nullptr;
        const auto size = from_bundle ? static_cast<std::uint32_t>(source.bundle->size()) : 0u;
        out.config = from_bundle
            ? load_scene_template_config_from_bundle_memory(bytes, size, source.entry_path, scene_template)
            : load_scene_template_config_from_catalog_file(source.catalog_file, scene_template);
        GameServerGameplayConfig& config = out.config;
        if (config.terrain.enabled) {
            std::vector<std::uint8_t> recipe(given_recipe.begin(), given_recipe.end());
            if (recipe.empty() && from_bundle) {
                recipe = read_cooked_terrain_recipe(bytes, size, config.terrain);
            }
            if (recipe.empty() && role == TerrainRole::kServer &&
                config.terrain.seed == kTerrainSeedRandom) {
                std::random_device device;
                config.terrain.seed = source.seed_override.has_value()
                    ? *source.seed_override
                    : static_cast<std::int32_t>(device() & 0x7fffffffu);
            }
            PreparedTerrain prepared;
            std::string error;
            if (!prepare_catalog_terrain(&config, std::span<const std::uint8_t>(recipe),
                    role, &prepared, &error)) {
                out.terrain_report = std::move(prepared.report);
                out.error = "scene template " + scene_template + " terrain: " + error;
                return out;
            }
            out.terrain_report = std::move(prepared.report);
            out.collision_artifact = std::move(prepared.collision_artifact);
            if (prepared.generated) {
                out.recipe_bytes = terrain::write_recipe(prepared.recipe);
            }
            place_level_content(&config, prepared.heights, prepared.recipe.recipe);
            out.terrain_heights = std::move(prepared.heights);
            out.terrain_recipe = std::move(prepared.recipe);
            out.terrain_features = std::move(prepared.features);
        } else {
            for (const GameRuleConfig& rule : config.game_rules) {
                for (const GameRuleNodeConfig& node : rule.nodes) {
                    if (!node.spawn.at.empty()) {
                        out.error = "scene template " + scene_template + ": spawn_group.at needs generated terrain";
                        return out;
                    }
                }
            }
            const std::string& scene = config.static_collision_scene.entry_path;
            const std::string& navmesh = config.navigation_mesh.entry_path;
            out.collision_artifact = from_bundle
                ? load_gameplay_bundle_entry_bytes(bytes, size, scene)
                : load_gameplay_catalog_file_entry_bytes(source.catalog_file, scene);
            if (!navmesh.empty()) {
                config.navigation_mesh.artifact = from_bundle
                    ? load_gameplay_bundle_entry_bytes(bytes, size, navmesh)
                    : load_gameplay_catalog_file_entry_bytes(source.catalog_file, navmesh);
            }
        }
        if (out.collision_artifact.empty()) {
            out.error = "scene template " + scene_template + " has no collision scene";
            return out;
        }
        // In the scene's own coordinates, before the slot's offset: the
        // ground is the template's, and the kernel adds the offset to the
        // barriers itself.
        const SceneGround ground = config.terrain.enabled
            ? SceneGround{&out.terrain_heights, {}}
            : SceneGround{nullptr, out.collision_artifact};
        std::string placement_error;
        if (!finish_scene_placement(&config, ground, &placement_error)) {
            out.error = "scene template " + scene_template + ": " + placement_error;
            return out;
        }
        offset_scene_config(&config, slot);
        out.ok = true;
    } catch (const std::exception& error) {
        out.error = "scene template " + scene_template + ": " + error.what();
    }
    return out;
}

std::vector<std::vector<std::uint8_t>> encode_scene_recipe_chunks(
    std::uint32_t slot,
    std::uint32_t generation,
    std::uint32_t transfer_id,
    std::span<const std::uint8_t> recipe) {
    std::vector<std::vector<std::uint8_t>> chunks;
    const std::size_t count = (recipe.size() + kSceneRecipeChunkBytes - 1u) / kSceneRecipeChunkBytes;
    for (std::size_t index = 0; index < count; ++index) {
        const std::size_t begin = index * kSceneRecipeChunkBytes;
        const std::size_t length = std::min(kSceneRecipeChunkBytes, recipe.size() - begin);
        std::vector<std::uint8_t> body;
        body.reserve(13u + length);
        body.push_back(static_cast<std::uint8_t>(slot));
        const auto put32 = [&](std::uint32_t v) {
            for (int k = 0; k < 4; ++k) body.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
        };
        put32(generation);
        put32(transfer_id);
        body.push_back(static_cast<std::uint8_t>(index));
        body.push_back(static_cast<std::uint8_t>(index >> 8));
        body.push_back(static_cast<std::uint8_t>(count));
        body.push_back(static_cast<std::uint8_t>(count >> 8));
        body.insert(body.end(), recipe.begin() + static_cast<std::ptrdiff_t>(begin),
            recipe.begin() + static_cast<std::ptrdiff_t>(begin + length));
        chunks.push_back(std::move(body));
    }
    return chunks;
}

bool SceneRecipeAssembler::accept(std::span<const std::uint8_t> body) {
    if (body.size() <= 13u) return false;
    const auto u32 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(body[at]) | (static_cast<std::uint32_t>(body[at + 1]) << 8) |
            (static_cast<std::uint32_t>(body[at + 2]) << 16) | (static_cast<std::uint32_t>(body[at + 3]) << 24);
    };
    const std::uint32_t slot = body[0];
    const std::uint32_t generation = u32(1);
    const std::uint32_t transfer_id = u32(5);
    const std::uint32_t index = body[9] | (static_cast<std::uint32_t>(body[10]) << 8);
    const std::uint32_t count = body[11] | (static_cast<std::uint32_t>(body[12]) << 8);
    if (count == 0u || index >= count) return false;
    auto found = transfers_.find(slot);
    if (found != transfers_.end()) {
        const Transfer& current = found->second;
        if (generation < current.generation ||
            (generation == current.generation && transfer_id < current.transfer_id)) {
            return true;  // stale, not malformed
        }
    }
    Transfer& transfer = transfers_[slot];
    if (transfer.chunks.empty() || transfer.generation != generation ||
        transfer.transfer_id != transfer_id || transfer.chunks.size() != count) {
        transfer = Transfer{};
        transfer.generation = generation;
        transfer.transfer_id = transfer_id;
        transfer.chunks.resize(count);
    }
    std::vector<std::uint8_t>& chunk = transfer.chunks[index];
    if (!chunk.empty()) return true;  // a repeat
    chunk.assign(body.begin() + 13, body.end());
    ++transfer.received;
    if (transfer.received == count) {
        transfer.bytes.clear();
        for (const std::vector<std::uint8_t>& part : transfer.chunks) {
            transfer.bytes.insert(transfer.bytes.end(), part.begin(), part.end());
        }
    }
    return true;
}

const std::vector<std::uint8_t>* SceneRecipeAssembler::complete(
    std::uint32_t slot, std::uint32_t generation) const {
    const auto found = transfers_.find(slot);
    if (found == transfers_.end() || found->second.generation != generation ||
        found->second.chunks.empty() || found->second.received != found->second.chunks.size()) {
        return nullptr;
    }
    return &found->second.bytes;
}

void SceneRecipeAssembler::forget(std::uint32_t slot) {
    transfers_.erase(slot);
}

}  // namespace network_example::game_server
