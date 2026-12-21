#include "game_server/src/terrain/terrain_biome_roll.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_zoning.h"

namespace network_example::game_server::terrain {
namespace {

constexpr std::int64_t Q = kQ16;
constexpr std::int64_t kDir16[16][2] = {{65536, 0}, {60547, 25080}, {46341, 46341}, {25080, 60547}, {0, 65536},
    {-25080, 60547}, {-46341, 46341}, {-60547, 25080}, {-65536, 0}, {-60547, -25080}, {-46341, -46341},
    {-25080, -60547}, {0, -65536}, {25080, -60547}, {46341, -46341}, {60547, -25080}};

std::int64_t draw(ProgramRng& r, const IntRange& v) { return r.range(v.lo, v.hi); }
// A drawn Q16 range from whole percent, as the roll always drew it.
IntRange pq(std::int64_t lo_pct, std::int64_t hi_pct) {
    return {static_cast<std::int64_t>(std::llround(lo_pct / 100.0 * Q)), static_cast<std::int64_t>(std::llround(hi_pct / 100.0 * Q))};
}
// A fixed Q16 value from whole percent.
std::int64_t fq(std::int64_t pct) { return Q * pct / 100; }

BiomeTemplate common_template() {
    BiomeTemplate t;
    t.share_jitter_q16 = fq(10);
    t.share_floor_q16 = fq(20);
    t.region_pct = {15, 35};
    t.blend_m = {20, 80};
    t.blend_region_cap_pct = 60;
    t.line_bend_q16 = fq(40);
    t.min_zone_q16 = fq(5);
    t.meander_pct = {3, 8};
    t.line_wavelength_pct = {25, 50};
    t.sand_wavelength_m = {60, 200};
    t.plain_steps = {1, 3};
    t.plain_steps_max = 3;
    t.plain_wavelength_m = {80, 200};
    t.plain_cliff_q16 = pq(30, 60);
    t.rock_passage_m = {8, 20};
    t.rock_strata = {2, 5};
    t.rock_top_q16 = pq(50, 90);
    t.rock_elong_q16 = pq(0, 80);
    t.rock_radius_max_mm = 60000;
    t.rock_radius_max_pct = 8;
    t.rock_radius_min_mm = 15000;
    t.rock_height_max_mm = 30000;
    t.rock_height_max_pct = 5;
    t.rock_height_min_mm = 14000;
    t.rock_skip_one_in = 5;
    return t;
}
// The shipped catalog's feature ids (biome_templates/*.yaml `features:`;
// GAME_SERVER_TERRAIN_FEATURE_*): the built-in templates mirror those files.
constexpr std::uint8_t kPlain = 0, kDunes = 1, kRock = 2, kRidge = 3;
std::vector<BiomeTemplate::SizeRule> size_rules(std::uint8_t other) {
    using S = BiomeTemplate::FeatureSet;
    return {{1440000, {S{{kPlain, other}, 3}, S{{kPlain, kRock}, 2}, S{{other, kRock}, 2},
                          S{{kPlain, other, kRock}, 3}}},
        {280000, {S{{kPlain, other}, 3}, S{{kPlain, kRock}, 2}, S{{other, kRock}, 2}}},
        {0, {S{{kPlain}, 1}, S{{other}, 1}}}};
}
const BiomeTemplate kDesert = [] {
    BiomeTemplate t = common_template();
    t.id = kBiomeDesert;
    t.name = "desert";
    t.base_level = 3;
    t.modules = {kModuleSand};
    t.features = {{kPlain, "plain", {kModulePlainSteps}}, {kDunes, "dunes", {kModuleDunes}}, {kRock, "rock", {kModuleRock}}};
    t.sizes = size_rules(kDunes);
    // Strong relief (user, 2026-12-01): rolling sand over the plain and the
    // rock floor, and at least two plain terraces.
    t.sand_amp_mm = {4000, 10000};
    t.sand_wavelength_m = {30, 80};
    t.plain_steps = {2, 3};
    t.dune_spacing_m = {50, 200};
    t.dune_spacing_cap_pct = 20;
    t.dune_height_mm = {3000, 25000};
    t.dune_height_cap_pct = 3;
    t.dune_var_q16 = pq(20, 60);
    t.dune_sharp_q16 = pq(50, 100);
    t.dune_stoss_deg = {8, 15};
    t.dune_lee_deg = {20, 33};
    t.dune_wind = {0, 15};
    t.dune_cont_q16 = pq(0, 100);
    t.dune_warp_pct = {10, 50};
    t.dune_sec_scale_q16 = pq(20, 40);
    t.dune_sec_height_q16 = pq(0, 30);
    t.dune_flat_q16 = pq(20, 40);
    // Dense outcrops (user, 2026-11-30: the goal is dense rock): a 20-30 m
    // grid of small outcrops with narrow passages, about 14x the common
    // rule's count; stamps carve their room (carve_outcrops_for_stamps).
    t.rock_spacing_m = {20, 30};
    t.rock_radius_min_mm = 7000;
    t.rock_radius_max_mm = 18000;
    t.rock_passage_m = {6, 12};
    return t;
}();
const BiomeTemplate kHighland = [] {
    BiomeTemplate t = common_template();
    t.id = kBiomeHighland;
    t.name = "highland";
    // Strong relief (user, 2026-12-03): the ridge zone is a plateau 8-12
    // levels above the plain behind an escarpment (a slope, then a cliff),
    // reached by curved roads; ridges on it with a fuller curve. Ground at
    // level 8 so canyons still cut 6-8 levels; scenes need a 44-level terrace.
    t.base_level = 8;
    t.modules = {kModuleSand, kModuleCanyon};
    t.features = {{kPlain, "plain", {kModulePlainSteps}}, {kRidge, "ridge", {kModuleRidge}}, {kRock, "rock", {kModuleRock}}};
    // Every set has the ridge (issue_20261204_090515): a highland map without
    // it has no plateau and no escarpment -- 26 of 100 648 m maps rolled
    // plain + rock and read as a desert. Same weights otherwise.
    using S = BiomeTemplate::FeatureSet;
    t.sizes = {{1440000, {S{{kPlain, kRidge}, 3}, S{{kRidge, kRock}, 2}, S{{kPlain, kRidge, kRock}, 3}}},
        {280000, {S{{kPlain, kRidge}, 3}, S{{kRidge, kRock}, 2}}},
        {0, {S{{kRidge}, 1}}}};
    t.sand_amp_mm = {1000, 3000};
    t.sand_amp_divisor = 3;
    t.plain_steps_max = 1;          // a flat, broad plain below the plateau
    t.plain_wavelength_scale = 2;
    // Tall, tight ridges: a level every 3 m at most (2.5 m or 50% cliffs
    // left closed-off pockets that failed the reach check).
    t.ridge_wavelength_pct = {12, 22};
    t.ridge_levels = {16, 22};
    t.ridge_cliff_q16 = fq(35);
    t.ridge_run_mm = 3000;
    t.ridge_curve_q16 = fq(35);
    t.ridge_lift = {8, 12};
    t.ridge_esc_cliff = {3, 5};
    t.ridge_esc_run_mm = 3000;
    t.road_spacing_mm = 200000;
    t.road_min = 2;
    t.road_max = 8;
    t.road_width_mm = {8000, 12000};
    t.road_run_mm = 7000;
    t.road_bend_pct = {25, 50};
    t.canyon_min_edge_mm = 280000;  // none on the smallest maps (C5)
    t.canyon_large_edge_mm = 1440000;
    // Shorter, more of them (2026-12-03): 3 at 648 m, 10 from 1440 m, about
    // the same total length as 4 long ones there.
    t.canyon_count = 3;
    t.canyon_count_large = 10;
    // Half to two thirds of that length again (user, 2026-12-03).
    t.canyon_length_pct = {6, 13};
    t.canyon_length_cap_mm = 133000;
    t.canyon_width_mm = {4000, 8000};
    t.canyon_depth = {6, 8};
    t.canyon_bend_q16 = fq(20);
    t.canyon_zig_amp_mm = {250, 1500};
    t.canyon_zig_period_mm = {6000, 12000};
    // Mesas, unlike the desert's dense small outcrops: fewer, broader,
    // flat-topped, with passages a giant can take.
    t.rock_spacing_m = {40, 60};
    t.rock_radius_min_mm = 12000;
    t.rock_radius_max_mm = 30000;
    t.rock_passage_m = {10, 20};
    t.rock_strata = {1, 3};
    t.rock_top_q16 = pq(75, 95);
    return t;
}();
const BiomeTemplate kForest = [] {
    BiomeTemplate t = common_template();
    t.id = kBiomeForest;
    t.name = "forest";
    // Giantwood forest (canopy impl plan K7, D1, D6): a gentle plain floor
    // inside the enclosed curve, the highland's mesas outside.
    t.base_level = 3;
    // No sand (biome T2, user 2026-12-03): the floor is the plain's steps only.
    t.modules = {};
    t.sand_wavelength_m = {};
    t.features = {{kPlain, "plain", {kModulePlainSteps, kModuleCanopy}}, {kRock, "rock", {kModuleRock}}};
    using S = BiomeTemplate::FeatureSet;
    t.sizes = {{0, {S{{kPlain, kRock}, 1}}}};
    t.plain_steps = {1, 2};
    t.plain_steps_max = 1;
    t.plain_wavelength_scale = 2;
    t.plain_cliff_q16 = pq(0, 10);
    t.rock_spacing_m = {40, 60};
    t.rock_radius_min_mm = 12000;
    t.rock_radius_max_mm = 30000;
    t.rock_passage_m = {10, 20};
    t.rock_strata = {1, 3};
    t.rock_top_q16 = pq(75, 95);
    t.forest_share_pct = {30, 45};
    t.stamps_tagged_only = true;   // forest-only stamps (user 2026-12-03)
    t.canopy.spiral_grade_q16 = t.canopy.ramp_grade_q16 = 32768;  // 50%: 24 m in ~50 m of walk (user 2026-12-22)
    return t;
}();
std::int64_t tan_q16(double deg) { return static_cast<std::int64_t>(std::llround(std::tan(deg * 3.14159265358979323846 / 180.0) * Q)); }
std::int64_t isqrt(std::int64_t v) { return static_cast<std::int64_t>(isqrt64(static_cast<std::uint64_t>(std::max<std::int64_t>(0, v)))); }
bool has_module(const std::vector<std::uint8_t>& list, std::uint8_t id) { return std::find(list.begin(), list.end(), id) != list.end(); }

}  // namespace

const BiomeTemplate* builtin_biome_template(std::uint16_t biome) {
    return biome == kBiomeDesert ? &kDesert : biome == kBiomeHighland ? &kHighland : biome == kBiomeForest ? &kForest : nullptr;
}

const BiomeTemplate::Feature* biome_feature(const BiomeTemplate& t, std::uint8_t id) {
    for (const auto& f : t.features)
        if (f.id == id) return &f;
    return nullptr;
}

int biome_feature_id(const BiomeTemplate& t, const std::string& name) {
    for (const auto& f : t.features)
        if (f.name == name) return f.id;
    return -1;
}

bool biome_uses_module(const BiomeTemplate& t, std::uint8_t id) {
    if (has_module(t.modules, id)) return true;
    for (const auto& f : t.features)
        if (has_module(f.modules, id)) return true;
    return false;
}

bool validate_biome_template(const BiomeTemplate& t, std::string* error) {
    const auto bad = [&](const std::string& what) { *error = "biome " + t.name + ": " + what; return false; };
    const auto ok = [](const IntRange& r) { return r.lo <= r.hi; };
    if (t.id == 0) return bad("id must be 1 or more");
    // Features and modules (biome T2): ids 0-126, unique; zone-bound modules
    // and canopy on features, sand and canyon map-wide; a zone-bound module
    // on one feature at most (it finds one zone).
    if (t.features.empty()) return bad("needs features");
    std::uint32_t bound = 0;
    for (std::size_t a = 0; a < t.features.size(); ++a) {
        const auto& f = t.features[a];
        if (f.id > 126) return bad("feature " + f.name + ": id must be 0-126 (127 is no feature)");
        if (f.name.empty()) return bad("a feature needs a name");
        for (std::size_t b = a + 1; b < t.features.size(); ++b)
            if (t.features[b].id == f.id || t.features[b].name == f.name) return bad("feature " + f.name + " is listed twice (id or name)");
        for (std::uint8_t m : f.modules) {
            const bool zone_bound = m < 32 && ((kZoneBoundModules >> m) & 1u) != 0;
            if (!zone_bound && m != kModuleCanopy) return bad("feature " + f.name + ": module " + std::to_string(m) + " is not one a feature binds");
            if (m < 32 && ((bound >> m) & 1u)) return bad("module " + std::to_string(m) + " is bound to two features");
            if (m < 32) bound |= 1u << m;
        }
    }
    for (std::uint8_t m : t.modules)
        if (m != kModuleSand && m != kModuleCanyon) return bad("module " + std::to_string(m) + " is not a map-wide one (sand, canyon)");
    if (t.sizes.empty()) return bad("needs feature sets");
    for (std::size_t k = 0; k < t.sizes.size(); ++k) {
        if (k > 0 && t.sizes[k].from_edge_mm >= t.sizes[k - 1].from_edge_mm) return bad("feature rules must go from the largest map edge down");
        if (t.sizes[k].sets.empty()) return bad("every feature rule needs a set");
        for (const auto& set : t.sizes[k].sets) {
            if (set.features.empty() || set.features.size() > 3 || set.weight < 1) return bad("a feature set holds 1-3 features and a weight of 1 or more");
            for (std::size_t a = 0; a < set.features.size(); ++a)
                for (std::size_t b = a + 1; b < set.features.size(); ++b)
                    if (set.features[a] == set.features[b]) return bad("a feature set names a feature twice");
            for (std::uint8_t f : set.features)
                if (biome_feature(t, f) == nullptr) return bad("a feature set names feature id " + std::to_string(f) + ", which features does not list");
        }
    }
    const bool plain = biome_uses_module(t, kModulePlainSteps), dunes = biome_uses_module(t, kModuleDunes),
               rock = biome_uses_module(t, kModuleRock), ridge = biome_uses_module(t, kModuleRidge),
               sand = biome_uses_module(t, kModuleSand), canyon = biome_uses_module(t, kModuleCanyon),
               forest = biome_uses_module(t, kModuleCanopy);
    if (t.sizes.back().from_edge_mm != 0) return bad("the last feature rule must start at edge 0");
    if (!ok(t.region_pct) || !ok(t.blend_m) || !ok(t.meander_pct) || !ok(t.line_wavelength_pct) || t.region_pct.lo < 1)
        return bad("shares, blend or zoning ranges are empty or out of order");
    if (sand && (!ok(t.sand_amp_mm) || !ok(t.sand_wavelength_m) || t.sand_amp_divisor < 1 || t.sand_wavelength_m.lo < 1))
        return bad("sand ranges are empty or out of order");
    if (plain && (!ok(t.plain_steps) || t.plain_steps.lo < 0 || !ok(t.plain_wavelength_m) || t.plain_wavelength_m.lo < 1 ||
                     !ok(t.plain_cliff_q16) || t.plain_steps_max < 0 || t.plain_wavelength_scale < 1))
        return bad("the plain_steps module needs plain_steps ranges");
    if (ridge && (!ok(t.ridge_wavelength_pct) || t.ridge_wavelength_pct.lo < 1 || !ok(t.ridge_levels) || t.ridge_levels.lo < 1 || t.ridge_run_mm < 1))
        return bad("the ridge module needs ridge ranges");
    if (ridge && (t.ridge_curve_q16 < 0 || t.ridge_curve_q16 > Q || !ok(t.ridge_lift) || t.ridge_lift.lo < 0 || t.ridge_lift.hi > 64 ||
                     !ok(t.ridge_esc_cliff) || t.ridge_esc_cliff.lo < 0 || t.ridge_esc_cliff.hi > t.ridge_lift.lo || t.ridge_esc_run_mm < 1000))
        return bad("ridge plateau ranges: curve 0-100%, lift 0-64, escarpment cliff within the lift, run from 1 m");
    if (t.road_spacing_mm > 0 && (!ridge || t.road_min < 0 || t.road_max < t.road_min || !ok(t.road_width_mm) || t.road_width_mm.lo < 3000 ||
                                     t.road_run_mm < 2000 || !ok(t.road_bend_pct) || t.road_bend_pct.lo < 0 || t.road_bend_pct.hi > 100))
        return bad("roads need the ridge module, min <= max, width from 3 m, run from 2 m, bend 0-100%");
    if (dunes && (!ok(t.dune_spacing_m) || t.dune_spacing_m.lo < 1 || !ok(t.dune_height_mm) || t.dune_height_mm.lo < 1 ||
                     !ok(t.dune_stoss_deg) || t.dune_stoss_deg.lo < 1 || t.dune_stoss_deg.hi > 80 || !ok(t.dune_lee_deg) ||
                     t.dune_lee_deg.lo < 1 || t.dune_lee_deg.hi > 80 || !ok(t.dune_wind) || t.dune_wind.lo < 0 || t.dune_wind.hi > 15 ||
                     !ok(t.dune_var_q16) || !ok(t.dune_sharp_q16) || !ok(t.dune_cont_q16) || !ok(t.dune_warp_pct) ||
                     !ok(t.dune_sec_scale_q16) || !ok(t.dune_sec_height_q16) || !ok(t.dune_flat_q16) || t.dune_flat_q16.hi >= Q))
        return bad("the dunes module needs dune ranges (slopes 1-80 degrees, wind 0-15, flat under 100%)");
    if (rock && (!ok(t.rock_passage_m) || t.rock_passage_m.lo < 1 || !ok(t.rock_strata) || t.rock_strata.lo < 1 || t.rock_strata.hi > 8 ||
                    !ok(t.rock_top_q16) || !ok(t.rock_elong_q16) || t.rock_radius_min_mm < 1 || t.rock_radius_max_mm < t.rock_radius_min_mm ||
                    t.rock_height_min_mm < 1200 || t.rock_height_max_mm < t.rock_height_min_mm || t.rock_skip_one_in < 2 ||
                    !ok(t.rock_spacing_m) || (t.rock_spacing_m.hi > 0 && t.rock_spacing_m.lo < 10)))
        return bad("the rock module needs rock ranges (strata 1-8, heights from 1.2 m, skip_one_in 2 or more, spacing from 10 m)");
    if (canyon && (!ok(t.canyon_length_pct) || t.canyon_length_pct.lo < 1 || !ok(t.canyon_width_mm) || t.canyon_width_mm.lo < 1 ||
                            !ok(t.canyon_depth) || t.canyon_depth.lo < 1 || t.canyon_depth.hi > t.base_level || t.canyon_count < 0 ||
                            t.canyon_count_large < 0 || t.canyon_length_cap_mm < 1))
        return bad("canyon ranges are empty, or deeper than the base level");
    if (canyon && (!ok(t.canyon_zig_amp_mm) || t.canyon_zig_amp_mm.lo < 0 || t.canyon_zig_amp_mm.hi > t.canyon_width_mm.lo ||
                            !ok(t.canyon_zig_period_mm) || (t.canyon_zig_amp_mm.hi > 0 && t.canyon_zig_period_mm.lo < 2000)))
        return bad("canyon zigzag: amplitude up to the narrowest width, period from 2 m");
    if (forest) {
        // The forest floor: the feature binding canopy, listed first (so
        // zone 0, inside the curve) and in every set -- beside one outside,
        // or alone: the whole map is forest, no curve (user 2026-12-04,
        // small forest-only maps).
        if (!has_module(t.features.front().modules, kModuleCanopy))
            return bad("forest: the feature binding canopy (the forest floor) must be listed first");
        const std::uint8_t floor = t.features.front().id;
        for (const auto& rule : t.sizes)
            for (const auto& set : rule.sets)
                if (std::find(set.features.begin(), set.features.end(), floor) == set.features.end())
                    return bad("a forest biome's sets need the forest floor, alone or beside features outside");
        if (!ok(t.forest_share_pct) || t.forest_share_pct.lo < 10 || t.forest_share_pct.hi > 60 || t.forest_aspect_max_q16 < Q ||
            t.forest_min_edge_mm < 1)
            return bad("forest: share 10-60%, aspect from 1, a minimum map edge");
        if (canyon) return bad("forest: no canyons (they would cut the forest floor under the canopy)");
        const CanopyParams& c = t.canopy;
        if (c.forest_zone != 0 || c.layer1_mm <= 0 || c.layer2_mm <= c.layer1_mm || c.road_width_mm <= 0 || c.deck_mm <= 0 ||
            c.trunk_radius_mm <= 0 || c.ring_band_mm <= 0 || c.spiral_grade_q16 <= 0 || c.link_grade_q16 <= 0 || c.ramp_grade_q16 <= 0 || c.road_grade_cap_q16 <= 0 ||
            c.flare_q16 < 65536 || c.node_spacing1_mm <= 0 || c.node_spacing2_mm <= 0 || c.max_edge_mm <= 0 || c.entrance_min < 1 ||
            c.entrance_cap < c.entrance_min)
            return bad("forest canopy: layers 0 < layer1 < layer2, positive widths, grades and spacings, flare from 100%, entrances 1 <= min <= cap");
    }
    return true;
}

bool roll_ground_program(std::uint16_t biome, std::int32_t ground_seed, TerrainRecipe* recipe, RollReport* report,
    std::string* error, const ModuleRegistry& registry) {
    const BiomeTemplate* t = builtin_biome_template(biome);
    if (t == nullptr) {
        *report = RollReport{};
        *error = "unknown biome " + std::to_string(biome);
        return false;
    }
    return roll_ground_program(*t, ground_seed, recipe, report, error, registry);
}

bool roll_ground_program(const BiomeTemplate& bt, std::int32_t ground_seed, TerrainRecipe* recipe, RollReport* report,
    std::string* error, const ModuleRegistry& registry) {
    *report = RollReport{};
    if (!validate_biome_template(bt, error)) return false;
    if (recipe->cells_x != recipe->cells_z || recipe->cells_x <= 0) {
        *error = "biome maps are square";
        return false;
    }
    const std::uint16_t biome = bt.id;
    const std::int64_t E = static_cast<std::int64_t>(recipe->cells_x) * kCellMm, half = E / 2;
    const std::int32_t nx = recipe->cells_x + 1, nz = recipe->cells_z + 1;
    ProgramRng rng(program_rng_seed(ground_seed, 0, 0xB011u));
    GroundProgram p;
    p.biome = biome;
    p.ground_seed = ground_seed;
    p.base_level = bt.base_level;

    // Feature set by map size (§10.5; the template's rules, largest edge
    // first -- built in: all three only from 1440 m, two from 280 m where
    // outcrops fit, one below).
    const BiomeTemplate::SizeRule* rule = &bt.sizes.back();
    for (const auto& r : bt.sizes)
        if (E >= r.from_edge_mm) { rule = &r; break; }
    int total = 0;
    for (const auto& set : rule->sets) total += set.weight;
    int pick = static_cast<int>(rng.range(0, total - 1));
    std::vector<std::uint8_t> features;
    for (const auto& set : rule->sets) {
        if (pick < set.weight) { features = set.features; break; }
        pick -= set.weight;
    }
    // The modules this roll binds: map-wide ones, and those on the rolled
    // features (biome T2: the template's lists, no feature built in).
    const auto bound = [&](std::uint8_t m) {
        if (has_module(bt.modules, m)) return true;
        for (std::uint8_t f : features)
            if (has_module(biome_feature(bt, f)->modules, m)) return true;
        return false;
    };
    const bool forest = bound(kModuleCanopy);
    // Even shares (§10.4): an equal split +-10%, never under 20%.
    std::vector<std::int64_t> share;
    std::int64_t sum = 0;
    for (std::size_t k = 0; k < features.size(); ++k) {
        share.push_back(std::max<std::int64_t>(bt.share_floor_q16,
            Q / static_cast<std::int64_t>(features.size()) + rng.range(-bt.share_jitter_q16, bt.share_jitter_q16)));
        sum += share.back();
    }
    for (auto& v : share) v = std::max<std::int64_t>(v * Q / sum, bt.share_floor_q16);
    const std::int64_t region = E * draw(rng, bt.region_pct) / 100;
    p.blend_mm = static_cast<std::int32_t>(std::min<std::int64_t>(draw(rng, bt.blend_m) * 1000, region * bt.blend_region_cap_pct / 100));

    // Zoning (§3.2): zone 0 (the spawn feature: plain when rolled) is line 0's
    // negative side; each line slides until its zones hold the shares; every
    // zone keeps 5%. Nothing ties zone 0 to the map's centre any more (E4): a
    // level's arrival is chosen on the finished map (game_server
    // level_arrival.h), so no zone has to give up its share to a spawn margin.
    if (forest && E < bt.forest_min_edge_mm) {
        *error = "biome " + bt.name + ": the forest needs a map edge of " + std::to_string(bt.forest_min_edge_mm / 1000) + " m or more";
        return false;
    }
    // The spawn feature (zone 0): the set's feature listed first in the
    // template's features (the shipped lists put plain first; the forest
    // floor must be first).
    std::uint8_t spawn = features[0];
    for (const auto& f : bt.features)
        if (std::find(features.begin(), features.end(), f.id) != features.end()) { spawn = f.id; break; }
    std::int64_t spawn_share = 0;
    std::vector<std::uint8_t> others;
    std::vector<std::int64_t> other_share;
    for (std::size_t k = 0; k < features.size(); ++k) {
        if (features[k] == spawn) { spawn_share = share[k]; continue; }
        others.push_back(features[k]);
        other_share.push_back(share[k]);
    }
    const int zones = static_cast<int>(features.size());
    if (zones == 3 && rng.range(0, 1)) { std::swap(others[0], others[1]); std::swap(other_share[0], other_share[1]); }
    p.feature_count = static_cast<std::uint8_t>(zones);
    p.spawn_feature = spawn;
    p.feature_ids[0] = spawn;
    p.share_q16[0] = static_cast<std::uint16_t>(std::min<std::int64_t>(spawn_share, 65535));
    for (std::size_t k = 0; k < others.size(); ++k) {
        p.feature_ids[k + 1] = others[k];
        p.share_q16[k + 1] = static_cast<std::uint16_t>(std::min<std::int64_t>(other_share[k], 65535));
    }
    // Each zone's zone-bound modules, from its feature's list (on the wire:
    // NKTR v2 when this is the fixed binding, else v3).
    for (int z = 0; z < zones; ++z)
        for (std::uint8_t m : biome_feature(bt, p.feature_ids[z])->modules)
            if (m < 32 && ((kZoneBoundModules >> m) & 1u)) p.zone_modules[z] |= 1u << m;
    if (zones > 1) {
        const std::int32_t seeds[2] = {zoning_line_seed(ground_seed, 0), zoning_line_seed(ground_seed, 1)};
        auto make = [&](int d) {
            return ZoningLine{static_cast<std::int32_t>(kDir16[d & 15][0]), static_cast<std::int32_t>(kDir16[d & 15][1]), 0,
                static_cast<std::int32_t>(rng.range(-bt.line_bend_q16, bt.line_bend_q16)), static_cast<std::int32_t>(E * draw(rng, bt.meander_pct) / 100),
                static_cast<std::int32_t>(E * draw(rng, bt.line_wavelength_pct) / 100)};
        };
        auto frac = [&](auto in) {
            std::int64_t c = 0;
            for (int j = 0; j < 64; ++j)
                for (int i = 0; i < 64; ++i) c += in((2 * i + 1) * E / 128 - half, (2 * j + 1) * E / 128 - half) ? 1 : 0;
            return c * Q / (64 * 64);
        };
        auto slide = [&](ZoningLine* l, std::int64_t lo, std::int64_t hi, std::int64_t target, auto in) {
            for (int it = 0; it < 24 && lo < hi; ++it) {
                l->off_mm = static_cast<std::int32_t>((lo + hi) / 2);
                if (frac(in) < target) lo = l->off_mm + 1; else hi = l->off_mm;
            }
            l->off_mm = static_cast<std::int32_t>(std::max<std::int64_t>(lo, l->off_mm));
        };
        ZoningLine A{}, B{};
        auto sa = [&](std::int64_t dx, std::int64_t dz) { return zoning_line_side(A, seeds[0], dx, dz, half); };
        auto sb = [&](std::int64_t dx, std::int64_t dz) { return zoning_line_side(B, seeds[1], dx, dz, half); };
        if (forest) {
            // The forest: a closed curve sized to its share; the other
            // features split what is left in their rolled ratio, by one line
            // (zone 1 on its negative side) when there are two.
            p.zoning = ZoningKind::kEnclosed;
            EnclosedRoll er;
            er.share_q16 = Q * draw(rng, bt.forest_share_pct) / 100;
            er.aspect_max_q16 = bt.forest_aspect_max_q16;
            std::int64_t got = 0;
            if (!roll_enclosed_zoning(rng, ground_seed, nx, nz, er, &p.enclosed, &got, error)) return false;
            std::int64_t rest = 0;
            for (const std::int64_t v : other_share) rest += v;
            for (std::int64_t& v : other_share) v = (Q - got) * v / std::max<std::int64_t>(1, rest);
            p.share_q16[0] = static_cast<std::uint16_t>(std::min<std::int64_t>(got, 65535));
            for (std::size_t k = 0; k < others.size(); ++k)
                p.share_q16[k + 1] = static_cast<std::uint16_t>(std::min<std::int64_t>(other_share[k], 65535));
            if (zones == 3) {
                const std::int32_t eseed = zoning_enclosed_seed(ground_seed);
                auto outside = [&](std::int64_t dx, std::int64_t dz) { return enclosed_value_q16(p.enclosed, eseed, dx, dz) >= 0; };
                for (int attempt = 0; attempt < 32; ++attempt) {
                    A = make(static_cast<int>(rng.range(0, 15)));
                    slide(&A, -E, E, other_share[0], [&](std::int64_t dx, std::int64_t dz) { return outside(dx, dz) && sa(dx, dz) < 0; });
                    const std::int64_t z1 = frac([&](std::int64_t dx, std::int64_t dz) { return outside(dx, dz) && sa(dx, dz) < 0; });
                    if (z1 >= bt.min_zone_q16 && Q - got - z1 >= bt.min_zone_q16) break;
                }
                p.lines.push_back(A);
            }
        }
        for (int attempt = 0; attempt < 32 && !forest; ++attempt) {
            const int da = static_cast<int>(rng.range(0, 15));
            A = make(da);
            B = make(da + static_cast<int>(rng.range(0, 1) ? rng.range(3, 5) : rng.range(11, 13)));
            slide(&A, -E, E, spawn_share, [&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) < 0; });
            if (zones == 3) slide(&B, -E, E, other_share[0], [&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) >= 0 && sb(dx, dz) < 0; });
            const std::int64_t z0 = frac([&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) < 0; });
            bool ok = z0 >= bt.min_zone_q16 && Q - z0 >= bt.min_zone_q16;
            if (zones == 3) {
                const std::int64_t z1 = frac([&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) >= 0 && sb(dx, dz) < 0; });
                ok = ok && z1 >= bt.min_zone_q16 && Q - z0 - z1 >= bt.min_zone_q16;
            }
            if (ok) break;
        }
        if (!forest) {
            p.lines.push_back(A);
            if (zones == 3) p.lines.push_back(B);
        }
    }

    // Module parameters (§4, §10): one generic pass over the bound modules in
    // id order -- sand 1, ridge 2, plain steps 3, dunes 4, rock 6, canopy 8
    // (canyon 5 and ramp 7 roll structures only) -- the order the roll always
    // drew them in, so a template binding the same modules rolls the same
    // program.
    RidgeParams ridge_params{};
    RockParams rock{};
    std::int64_t r_min = 0, r_max = 0, h_min = 0, h_max = 0, elong_max = 0, rock_spacing_mm = 0;
    for (int m = 1; m < 32; ++m) {
      if (!bound(static_cast<std::uint8_t>(m))) continue;
      switch (m) {
      case kModuleSand: {
        SandParams sand{static_cast<std::int32_t>(draw(rng, bt.sand_amp_mm) / bt.sand_amp_divisor),
            static_cast<std::int32_t>(draw(rng, bt.sand_wavelength_m) * 1000)};
        p.modules.push_back({kModuleSand, 1, encode(sand)});
        break;
      }
      case kModuleRidge: {
        RidgeParams rp{static_cast<std::int32_t>(E * draw(rng, bt.ridge_wavelength_pct) / 100), static_cast<std::uint8_t>(draw(rng, bt.ridge_levels)), 0,
            static_cast<std::uint16_t>(bt.ridge_cliff_q16), static_cast<std::int32_t>(bt.ridge_run_mm)};
        rp.curve_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(bt.ridge_curve_q16, Q - 1));
        if (bt.ridge_lift.hi > 0) {
            rp.lift = static_cast<std::uint8_t>(draw(rng, bt.ridge_lift));
            rp.esc_cliff = static_cast<std::uint8_t>(std::min<std::int64_t>(draw(rng, bt.ridge_esc_cliff), rp.lift));
        }
        rp.esc_run_mm = static_cast<std::int32_t>(bt.ridge_esc_run_mm);
        ridge_params = rp;
        if (p.base_level + rp.lift + rp.levels >= recipe->terrace.levels) {
            *error = "the terrace has too few levels for the highland's ridges (" + std::to_string(recipe->terrace.levels) + ")";
            return false;
        }
        p.modules.push_back({kModuleRidge, 2, encode(rp)});
        break;
      }
      case kModulePlainSteps: {
        PlainStepParams ps{static_cast<std::uint8_t>(draw(rng, bt.plain_steps)), static_cast<std::int32_t>(draw(rng, bt.plain_wavelength_m) * 1000),
            static_cast<std::uint16_t>(draw(rng, bt.plain_cliff_q16))};
        // Highland: a flat, broad plain against the ridges (steps_max 1, wavelength x2).
        ps.steps = static_cast<std::uint8_t>(std::min<std::int64_t>(ps.steps, bt.plain_steps_max));
        ps.wavelength_mm = static_cast<std::int32_t>(ps.wavelength_mm * bt.plain_wavelength_scale);
        p.modules.push_back({kModulePlainSteps, 1, encode(ps)});
        break;
      }
      case kModuleDunes: {
        DuneParams d;
        d.spacing_mm = static_cast<std::int32_t>(std::min<std::int64_t>(draw(rng, bt.dune_spacing_m) * 1000, E * bt.dune_spacing_cap_pct / 100));
        std::int64_t height = std::min<std::int64_t>(draw(rng, bt.dune_height_mm), E * bt.dune_height_cap_pct / 100);
        d.var_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(draw(rng, bt.dune_var_q16), Q - 1));
        d.sharp_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(draw(rng, bt.dune_sharp_q16), Q - 1));   // cusp crests
        d.stoss_tan_q16 = static_cast<std::uint16_t>(tan_q16(static_cast<double>(draw(rng, bt.dune_stoss_deg))));
        d.lee_tan_q16 = static_cast<std::uint16_t>(tan_q16(static_cast<double>(draw(rng, bt.dune_lee_deg))));
        d.wind = static_cast<std::uint8_t>(draw(rng, bt.dune_wind));
        d.cont_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(draw(rng, bt.dune_cont_q16), Q - 1));
        d.warp_mm = static_cast<std::int32_t>(d.spacing_mm * draw(rng, bt.dune_warp_pct) / 100);
        d.sec_scale_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(draw(rng, bt.dune_sec_scale_q16), Q - 1));
        d.sec_height_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(draw(rng, bt.dune_sec_height_q16), Q - 1));
        const std::int64_t flat = draw(rng, bt.dune_flat_q16);
        // The profile (flat + both flanks) must fit one spacing at full height.
        const std::int64_t run_q16 = Q * Q / d.stoss_tan_q16 + Q * Q / d.lee_tan_q16;
        height = std::min(height, d.spacing_mm * (Q - flat) / (run_q16 * (Q + d.sharp_q16) / Q));
        d.height_mm = static_cast<std::int32_t>(height);
        p.modules.push_back({kModuleDunes, 1, encode(d)});
        break;
      }
      case kModuleRock: {
        rock.passage_mm = static_cast<std::int32_t>(draw(rng, bt.rock_passage_m) * 1000);
        rock.strata = static_cast<std::uint8_t>(draw(rng, bt.rock_strata));
        rock.top_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(draw(rng, bt.rock_top_q16), Q - 1));
        r_max = std::min<std::int64_t>(bt.rock_radius_max_mm, E * bt.rock_radius_max_pct / 100);
        r_min = std::min<std::int64_t>(bt.rock_radius_min_mm, r_max);
        h_max = std::min<std::int64_t>(bt.rock_height_max_mm, E * bt.rock_height_max_pct / 100);
        h_min = std::min<std::int64_t>(bt.rock_height_min_mm, h_max);
        elong_max = draw(rng, bt.rock_elong_q16);
        if (bt.rock_spacing_m.hi > 0) rock_spacing_mm = draw(rng, bt.rock_spacing_m) * 1000;
        p.modules.push_back({kModuleRock, 1, encode(rock)});
        break;
      }
      case kModuleCanopy: {
        CanopyParams cp = bt.canopy;
        cp.forest_zone = 0;   // the forest floor is zone 0 (validated: listed first)
        p.modules.push_back({kModuleCanopy, kCanopyVersion, encode(cp)});
        break;
      }
      default:
        break;
      }
    }
    std::sort(p.modules.begin(), p.modules.end(), [](const ProgramBlock& a, const ProgramBlock& b) { return a.id < b.id; });
    p.program_hash = registry.hash();
    recipe->program = p;

    // Structures need the ground the modules built: region, and the levels
    // at a canyon's mouths (ridges and plain steps may stand above the base).
    BiomeFields f;
    if (!build_biome_fields(*recipe, registry, &f, error)) return false;
    const std::size_t n = static_cast<std::size_t>(nx) * static_cast<std::size_t>(nz);
    std::vector<std::uint8_t> canyon_mask(n, 0);
    if (bound(kModuleCanyon) && E >= bt.canyon_min_edge_mm) {   // canyons; built in: none on the smallest maps (C5)
        const int count = E >= bt.canyon_large_edge_mm ? bt.canyon_count_large : bt.canyon_count;
        report->canyons_asked = count;
        const std::int64_t step = 3700;
        std::vector<Canyon> placed;
        // Along the long axis, slot + ramps + apron: the room each canyon keeps.
        const auto reach_of = [](const Canyon& c) { return c.length_mm / 2 + std::max(c.ramp_mm[0], c.ramp_mm[1]) + 6000LL; };
        for (int ci = 0; ci < count; ++ci) {
            // Each canyon draws its own size (user, 2026-12-03).
            // Continuous in mm (user, 2026-12-03): uniform over the edge's
            // percentages with the cap on the range's top, not the draw, so
            // capped maps do not pile their canyons onto the cap.
            const std::int64_t len_hi = std::min<std::int64_t>(bt.canyon_length_cap_mm, E * bt.canyon_length_pct.hi / 100);
            const std::int64_t len = rng.range(std::min<std::int64_t>(len_hi, E * bt.canyon_length_pct.lo / 100), len_hi);
            const std::int64_t width = draw(rng, bt.canyon_width_mm);
            const int depth = static_cast<int>(draw(rng, bt.canyon_depth));
            const std::int64_t bend = rng.range(-bt.canyon_bend_q16, bt.canyon_bend_q16);
            const std::int64_t hl = len / 2, hw0 = width / 2;
            const int floor_level = std::max(0, p.base_level - depth);
            const std::int64_t reach_v = hw0 * 110 / 100 + 3000 + std::abs(bend) * hl / Q;
            Canyon c;
            c.length_mm = static_cast<std::int32_t>(len);
            c.width_mm = static_cast<std::int32_t>(width);
            c.bend_q16 = static_cast<std::int32_t>(bend);
            c.depth_levels = static_cast<std::uint8_t>(depth);
            if (bt.canyon_zig_amp_mm.hi > 0) {   // each canyon its own zigzag
                c.zig_amp_mm = static_cast<std::int32_t>(draw(rng, bt.canyon_zig_amp_mm));
                c.zig_period_mm = static_cast<std::int32_t>(draw(rng, bt.canyon_zig_period_mm));
            }
            auto to_map = [&](std::int64_t u, std::int64_t v, std::int64_t* x, std::int64_t* z) {
                *x = c.cx_mm + (u * c.cos_q16 - v * c.sin_q16) / Q;
                *z = c.cz_mm + (u * c.sin_q16 + v * c.cos_q16) / Q;
            };
            bool ok = false;
            double ang = 0;
            // The angle is kept over 128 sites so orientations stay uniform.
            for (int attempt = 0; attempt < 8 * 128 && !ok; ++attempt) {
                if (attempt % 128 == 0) ang = static_cast<double>(rng.range(0, 35999)) / 36000.0 * 6.283185307179586;
                c.cx_mm = static_cast<std::int32_t>(rng.range(0, E));
                c.cz_mm = static_cast<std::int32_t>(rng.range(0, E));
                c.cos_q16 = static_cast<std::int32_t>(std::llround(std::cos(ang) * Q));
                c.sin_q16 = static_cast<std::int32_t>(std::llround(std::sin(ang) * Q));
                ok = true;
                for (int e = 0; e < 2 && ok; ++e) {   // the highest ground across each mouth sets its ramp
                    const std::int64_t sign = e ? 1 : -1, probe = hl + depth * step + 6000;
                    int t = floor_level + 1;
                    for (std::int64_t v = -hw0; v <= hw0; v += 3000) {
                        std::int64_t x = 0, z = 0;
                        to_map(sign * probe, v + bend * (probe * probe / hl) / Q, &x, &z);
                        if (x < 0 || z < 0 || x > E || z > E) { ok = false; break; }
                        t = std::max<int>(t, f.level[static_cast<std::size_t>(z / kCellMm) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(x / kCellMm)]);
                    }
                    c.top_levels[e] = static_cast<std::uint8_t>(t);
                    c.ramp_mm[e] = static_cast<std::int32_t>((t - floor_level) * step);
                }
                for (int k = 0; k < 4 && ok; ++k) {   // 20 m inside the map
                    const std::int64_t u = (k & 1) ? hl + c.ramp_mm[1] + 6000 : -(hl + c.ramp_mm[0] + 6000), v = (k & 2) ? reach_v : -reach_v;
                    std::int64_t x = 0, z = 0;
                    to_map(u, v, &x, &z);
                    ok = x > 20000 && z > 20000 && x < E - 20000 && z < E - 20000;
                }
                const std::int64_t reach_u = reach_of(c);
                const std::int64_t dx = E / 2 - c.cx_mm, dz = E / 2 - c.cz_mm;
                const std::int64_t u0 = (dx * c.cos_q16 + dz * c.sin_q16) / Q, v0 = (-dx * c.sin_q16 + dz * c.cos_q16) / Q;
                // 50 m off the map centre, where a level's arrival is looked for first.
                ok = ok && (std::abs(u0) > reach_u + 50000 || std::abs(v0) > reach_v + 50000);
                for (const Canyon& o : placed)
                    ok = ok && isqrt((static_cast<std::int64_t>(o.cx_mm) - c.cx_mm) * (static_cast<std::int64_t>(o.cx_mm) - c.cx_mm) +
                                         (static_cast<std::int64_t>(o.cz_mm) - c.cz_mm) * (static_cast<std::int64_t>(o.cz_mm) - c.cz_mm)) > reach_u + reach_of(o);
            }
            if (!ok) continue;
            placed.push_back(c);
            recipe->program.structures.push_back({kModuleCanyon, 2, encode(c)});
            // Where outcrops must not go: the slot, its ramps and aprons, grown.
            for (std::int32_t j = 0; j < nz; ++j)
                for (std::int32_t i = 0; i < nx; ++i) {
                    const std::int64_t dx = static_cast<std::int64_t>(i) * kCellMm - c.cx_mm, dz = static_cast<std::int64_t>(j) * kCellMm - c.cz_mm;
                    const std::int64_t u = (dx * c.cos_q16 + dz * c.sin_q16) / Q;
                    if (std::abs(u) - hl > c.ramp_mm[u >= 0 ? 1 : 0] + 6000) continue;
                    const std::int64_t v = (-dx * c.sin_q16 + dz * c.cos_q16) / Q - bend * (u * u / std::max<std::int64_t>(1, hl)) / Q;
                    if (std::abs(v) < hw0 * 110 / 100 + 3000) canyon_mask[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] = 1;
                }
        }
        report->canyons = static_cast<std::int32_t>(placed.size());
    }
    if (bound(kModuleRidge) && zones > 1 && bt.road_spacing_mm > 0 && ridge_params.lift > 0) {
        // Roads up the escarpment: border samples of the ridge zone (every
        // 3 m, 40 m inside the map, off the canyons) in a rolled order, kept
        // spacing / 2 apart; each a Bezier from the low ground across the
        // border onto the plateau, long enough for a level every road_run,
        // bent sideways so it is never straight.
        const int zg = std::max(0, zone_of_module(recipe->program, kModuleRidge));
        const auto zone_at = [&](std::int32_t i, std::int32_t j) { return f.zone[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)]; };
        const auto level_at = [&](std::int64_t x, std::int64_t z) {
            return static_cast<int>(f.level[static_cast<std::size_t>(z / kCellMm) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(x / kCellMm)]);
        };
        struct Cand { std::int64_t x, z, nxq, nzq; };
        std::vector<Cand> cands;
        const std::int32_t st = 10, margin = static_cast<std::int32_t>(40000 / kCellMm);
        for (std::int32_t j = margin; j < nz - margin; j += st)
            for (std::int32_t i = margin; i < nx - margin; i += st) {
                if (zone_at(i, j) != zg || canyon_mask[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)]) continue;
                if (zone_at(i - st, j) == zg && zone_at(i + st, j) == zg && zone_at(i, j - st) == zg && zone_at(i, j + st) == zg) continue;
                std::int64_t sx = 0, sz = 0;
                for (std::int32_t dj = -50; dj <= 50; dj += 10)
                    for (std::int32_t di = -50; di <= 50; di += 10)
                        if (zone_at(i + di, j + dj) != zg) { sx += di; sz += dj; }
                const std::int64_t len = isqrt(sx * sx + sz * sz);
                if (len == 0) continue;
                cands.push_back({static_cast<std::int64_t>(i) * kCellMm, static_cast<std::int64_t>(j) * kCellMm, sx * Q / len, sz * Q / len});
            }
        for (std::size_t k = cands.size(); k > 1; --k) std::swap(cands[k - 1], cands[static_cast<std::size_t>(rng.range(0, static_cast<std::int64_t>(k) - 1))]);
        const std::int64_t border_mm = static_cast<std::int64_t>(cands.size()) * st * kCellMm;
        const int want = static_cast<int>(std::clamp<std::int64_t>(border_mm / bt.road_spacing_mm, bt.road_min, bt.road_max));
        const std::int64_t esc_w = (ridge_params.lift - ridge_params.esc_cliff) * static_cast<std::int64_t>(ridge_params.esc_run_mm) + 3000;
        std::vector<Cand> used;
        const auto inside = [&](std::int64_t x, std::int64_t z) { return x > 15000 && z > 15000 && x < E - 15000 && z < E - 15000; };
        for (const Cand& c : cands) {
            if (static_cast<int>(used.size()) >= want) break;
            bool far = true;
            for (const Cand& u : used)
                far = far && isqrt((u.x - c.x) * (u.x - c.x) + (u.z - c.z) * (u.z - c.z)) >= bt.road_spacing_mm / 2;
            if (!far) continue;
            const std::int64_t width = draw(rng, bt.road_width_mm);
            const std::int64_t bend = draw(rng, bt.road_bend_pct) * (rng.range(0, 1) ? 1 : -1);
            std::int64_t lo_len = 12000, hi_len = esc_w + 12000;
            Ramp r;
            bool ok = false;
            for (int it = 0; it < 10; ++it) {
                const std::int64_t x0 = c.x + c.nxq * lo_len / Q, z0 = c.z + c.nzq * lo_len / Q;
                const std::int64_t x2 = c.x - c.nxq * hi_len / Q, z2 = c.z - c.nzq * hi_len / Q;
                if (!inside(x0, z0) || !inside(x2, z2)) break;
                if (zone_at(static_cast<std::int32_t>(x0 / kCellMm), static_cast<std::int32_t>(z0 / kCellMm)) == zg ||
                    zone_at(static_cast<std::int32_t>(x2 / kCellMm), static_cast<std::int32_t>(z2 / kCellMm)) != zg) break;
                const int lo = level_at(x0, z0), hi = level_at(x2, z2);
                if (hi <= lo) break;
                const std::int64_t chord = isqrt((x2 - x0) * (x2 - x0) + (z2 - z0) * (z2 - z0));
                const std::int64_t need = (hi - lo) * bt.road_run_mm;
                if (chord >= need) {
                    const std::int64_t off = chord * bend / 100;
                    r.x0_mm = static_cast<std::int32_t>(x0); r.z0_mm = static_cast<std::int32_t>(z0);
                    r.x2_mm = static_cast<std::int32_t>(x2); r.z2_mm = static_cast<std::int32_t>(z2);
                    r.x1_mm = static_cast<std::int32_t>((x0 + x2) / 2 - c.nzq * off / Q);
                    r.z1_mm = static_cast<std::int32_t>((z0 + z2) / 2 + c.nxq * off / Q);
                    r.width_mm = static_cast<std::int32_t>(width);
                    r.lo = static_cast<std::uint8_t>(lo);
                    r.hi = static_cast<std::uint8_t>(hi);
                    ok = true;
                    break;
                }
                const std::int64_t grow = (need - chord) / 2 + 5000;
                lo_len += grow;
                hi_len += grow;
            }
            if (!ok) continue;
            std::int64_t xs[kRampSegments + 1], zs[kRampSegments + 1];
            ramp_polyline(r, xs, zs);
            for (int q = 0; q <= kRampSegments && ok; ++q) {
                ok = inside(xs[q], zs[q]) &&
                    !canyon_mask[static_cast<std::size_t>(zs[q] / kCellMm) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(xs[q] / kCellMm)];
            }
            if (!ok) continue;
            used.push_back(c);
            recipe->program.structures.push_back({kModuleRamp, 1, encode(r)});
            // Outcrops keep off the road and 6 m round it.
            const std::int64_t reach = width / 2 + 6000;
            for (int q = 0; q <= kRampSegments; ++q) {
                const std::int32_t ci = static_cast<std::int32_t>(xs[q] / kCellMm), cj = static_cast<std::int32_t>(zs[q] / kCellMm);
                const std::int32_t rc = static_cast<std::int32_t>(reach / kCellMm);
                for (std::int32_t j = std::max(0, cj - rc); j <= std::min(nz - 1, cj + rc); ++j)
                    for (std::int32_t i = std::max(0, ci - rc); i <= std::min(nx - 1, ci + rc); ++i) {
                        const std::int64_t dx = static_cast<std::int64_t>(i - ci) * kCellMm, dz = static_cast<std::int64_t>(j - cj) * kCellMm;
                        if (dx * dx + dz * dz <= reach * reach) canyon_mask[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] = 1;
                    }
            }
        }
        report->roads = static_cast<std::int32_t>(used.size());
    }
    if (bound(kModuleRock)) {
        // Outcrops: a jittered grid, each sized to keep passage / 2 off its
        // zone's border, the map edge and the canyons, and a full passage off
        // every outcrop already placed (15% wobble allowed for); one in five
        // skipped; a bare rock zone gets one at its deepest point.
        const int zr = std::max(0, zone_of_module(recipe->program, kModuleRock));
        // The room an outcrop may fill is measured out to its largest size;
        // the grid's step is that, or the template's spacing.
        const std::int64_t reach = 2 * r_max + rock.passage_mm;
        const std::int64_t span = rock_spacing_mm > 0 ? rock_spacing_mm : reach;
        const ZoneDistance room = source_distance(nx, nz, SampleBox{0, 0, nx, nz}, static_cast<std::int32_t>(reach), [&](std::int32_t i, std::int32_t j) {
            const std::size_t s = static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i);
            if (f.zone[s] != zr || canyon_mask[s]) return true;
            const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
            return std::min({x, z, E - x, E - z}) < 1500;
        });
        struct Placed { std::int64_t x, z, major; };
        std::vector<Placed> done;
        auto try_place = [&](std::int64_t cx, std::int64_t cz, bool skip) {
            std::int64_t rad = rng.range(r_min, r_max);
            const std::int64_t elong = rng.range(0, elong_max);
            const auto& d = kDir16[rng.range(0, 15)];
            const int hl = static_cast<int>(rng.range(h_min, h_max) / 1200);
            if (skip || cx < 0 || cz < 0 || cx > E || cz > E) return;
            const std::int32_t ci = static_cast<std::int32_t>(cx / kCellMm), cj = static_cast<std::int32_t>(cz / kCellMm);
            if (f.zone[static_cast<std::size_t>(cj) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(ci)] != zr) return;
            std::int64_t major = rad * (Q + 4 * elong) / Q;
            std::int64_t space = (room.at(ci, cj) - rock.passage_mm / 2) * 100 / 115;
            for (const Placed& o : done)
                space = std::min(space, (isqrt((o.x - cx) * (o.x - cx) + (o.z - cz) * (o.z - cz)) - o.major * 115 / 100 - rock.passage_mm) * 100 / 115);
            if (space < r_min / 2) return;
            if (major > space) { rad = rad * space / major; major = space; }
            done.push_back({cx, cz, major});
            Outcrop o{static_cast<std::int32_t>(cx), static_cast<std::int32_t>(cz), static_cast<std::int32_t>(d[0]), static_cast<std::int32_t>(d[1]),
                static_cast<std::int32_t>(rad), static_cast<std::int32_t>(major), static_cast<std::uint8_t>(hl)};
            recipe->program.structures.push_back({kModuleRock, 1, encode(o)});
        };
        for (std::int64_t gz = span / 2; gz < E; gz += span)
            for (std::int64_t gx = span / 2; gx < E; gx += span) {
                const std::int64_t cx = gx + rng.range(-span / 4, span / 4), cz = gz + rng.range(-span / 4, span / 4);
                try_place(cx, cz, rng.range(0, bt.rock_skip_one_in - 1) == 0);
            }
        if (done.empty()) {
            std::int32_t bi = -1, bj = -1, best = -1;
            for (std::int32_t j = 0; j < nz; ++j)
                for (std::int32_t i = 0; i < nx; ++i)
                    if (f.zone[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] == zr && room.at(i, j) > best) {
                        best = room.at(i, j); bi = i; bj = j;
                    }
            if (bi >= 0) try_place(static_cast<std::int64_t>(bi) * kCellMm, static_cast<std::int64_t>(bj) * kCellMm, false);
        }
        report->outcrops = static_cast<std::int32_t>(done.size());
    }
    char line[256];
    std::string fs;
    for (int z = 0; z < zones; ++z)
        fs += biome_feature(bt, recipe->program.feature_ids[z])->name + " " + std::to_string(recipe->program.share_q16[z] * 100 / Q) + "% ";
    std::snprintf(line, sizeof(line), "%s %.0f m: %sblend %d m, %d canyon(s) of %d, %d outcrop(s), %d road(s)", bt.name.c_str(), E / 1000.0,
        fs.c_str(), p.blend_mm / 1000, report->canyons, report->canyons_asked, report->outcrops, report->roads);
    report->summary = line;
    return true;
}

std::int32_t biome_ground_seed(std::int32_t first, std::int32_t g) {
    if (g == 0) return first;
    return static_cast<std::int32_t>(program_rng_seed(first, 0, 0x67000u + static_cast<std::uint32_t>(g)) & 0x7fffffffu);
}

GroundSource biome_ground_source(const BiomeTemplate& biome, std::int32_t first, const ModuleRegistry& registry) {
    return [biome, first, &registry](std::int32_t g, TerrainRecipe* base, TerrainLibrary*, std::string* error) {
        RollReport report;
        return roll_ground_program(biome, biome_ground_seed(first, g), base, &report, error, registry);
    };
}

GroundSource biome_ground_source(std::uint16_t biome, std::int32_t first, const ModuleRegistry& registry) {
    return [biome, first, &registry](std::int32_t g, TerrainRecipe* base, TerrainLibrary*, std::string* error) {
        RollReport report;
        return roll_ground_program(biome, biome_ground_seed(first, g), base, &report, error, registry);
    };
}

}  // namespace network_example::game_server::terrain
