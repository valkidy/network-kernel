// The server's roll of a ground program (docs/BIOME_FRAMEWORK_SPEC.md §2 S0;
// D6), ported from the desert P0 prototype with the user's decisions
// (docs/DESERT_BIOME_PLAN.md §10): biome -> feature set by map size -> even
// shares -> zoning lines slid to the shares -> module parameters ->
// structures (canyons on the levels the modules built, then outcrops clear of
// zone borders, the map edge, each other and the canyons).
//
// Server only: it searches (line offsets, structure sites) and may use
// floating point (angles); everything it rolls goes into the recipe as
// integers, which every client composes bit for bit (S1-S4).
//
// The ranges are built in here until the catalog carries them (D7).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_compose.h"
#include "game_server/src/terrain/terrain_generate.h"

namespace network_example::game_server::terrain {

enum BiomeId : std::uint16_t { kBiomeDesert = 1, kBiomeHighland = 2, kBiomeForest = 3 };

// The longest biome or feature name a template may have, in bytes: the
// client reads them in fixed char[33] fields (GameServerTerrainBiomeInfo).
inline constexpr std::size_t kMaxBiomeNameBytes = 32;

// A biome's ranges (docs/BIOME_FRAMEWORK_SPEC.md §7; D7b): everything the
// roll draws or caps, as the catalog's biome_templates/<id>_biome_<name>.yaml
// gives it. Every value is held in the unit the roll draws it in, so a
// template equal to the built-in one rolls byte-identical programs:
//   *_pct      whole percent (of the map edge, of a share, or of Q16);
//   *_m        whole metres (drawn in metres, then scaled to mm);
//   *_mm       millimetres (drawn in mm);
//   *_q16      Q16, from percent p as llround(p / 100 * 65536) for a drawn
//              range, Q16 * p / 100 for a fixed value -- the roll's own two
//              conversions (they differ by one for 10%, 5% or 35%).
struct IntRange {
    std::int64_t lo = 0, hi = 0;   // inclusive
    bool operator==(const IntRange&) const = default;
};
struct BiomeTemplate {
    std::uint16_t id = 0;
    std::string name;
    std::uint8_t base_level = 0;
    // The biome's features (catalog `features:`, biome T2): each a catalog
    // id (0-126, the low 7 bits of the exported terrain feature byte; one
    // name, one id across the catalog), a name, and the modules bound to its
    // zone -- zone-bound ones (plain_steps, dunes, rock, ridge: each on one
    // feature at most) and canopy (the forest floor: enclosed zoning, zone
    // 0). Listed in spawn preference: a set's zone 0 is its feature listed
    // first here.
    struct Feature {
        std::uint8_t id = 0;
        std::string name;
        std::vector<std::uint8_t> modules;    // module ids (terrain_biome_modules.h), in id order
        bool operator==(const Feature&) const = default;
    };
    std::vector<Feature> features;
    // Map-wide modules (catalog `modules:`): sand (undulation everywhere but
    // on outcrops) and canyon (slot canyons cut across zones). Optional: a
    // biome without sand has none (the forest).
    std::vector<std::uint8_t> modules;        // module ids, in id order
    struct FeatureSet {
        std::vector<std::uint8_t> features;   // feature ids, in zone order before the spawn feature is put first
        std::int32_t weight = 1;
        bool operator==(const FeatureSet&) const = default;
    };
    struct SizeRule {
        std::int64_t from_edge_mm = 0;        // the first rule (largest first) a map's edge reaches
        std::vector<FeatureSet> sets;
        bool operator==(const SizeRule&) const = default;
    };
    std::vector<SizeRule> sizes;
    // Shares and blend.
    std::int64_t share_jitter_q16 = 0, share_floor_q16 = 0;
    IntRange region_pct, blend_m;
    std::int64_t blend_region_cap_pct = 0;
    // Zoning lines.
    std::int64_t line_bend_q16 = 0, min_zone_q16 = 0;
    IntRange meander_pct, line_wavelength_pct;
    // Sand (module 1), when `modules` has it.
    IntRange sand_amp_mm, sand_wavelength_m;
    std::int64_t sand_amp_divisor = 1;
    // Plain steps (module 3).
    IntRange plain_steps, plain_wavelength_m, plain_cliff_q16;
    std::int64_t plain_steps_max = 0, plain_wavelength_scale = 1;
    // Ridge (module 2). curve: (1 - a) v + a v^2 at a = ridge_curve_q16
    // (Q16, the default v^2); the plateau stands ridge_lift levels up behind
    // an escarpment: a riser-free slope, one level every ridge_esc_run_mm,
    // then a cliff of ridge_esc_cliff levels. Lift {0, 0}: no plateau.
    IntRange ridge_wavelength_pct, ridge_levels;
    std::int64_t ridge_cliff_q16 = 0, ridge_run_mm = 0;
    std::int64_t ridge_curve_q16 = 65536;
    IntRange ridge_lift, ridge_esc_cliff;
    std::int64_t ridge_esc_run_mm = 3000;
    // Ramps (module 7): curved roads up the plateau's escarpment, one per
    // road_spacing_mm of ridge border (at least road_min, at most road_max);
    // a level every road_run_mm along them, bent sideways by road_bend_pct
    // of their length. road_spacing_mm 0: none.
    std::int64_t road_spacing_mm = 0, road_run_mm = 0;
    std::int32_t road_min = 0, road_max = 0;
    IntRange road_width_mm, road_bend_pct;
    // Dunes (module 4).
    IntRange dune_spacing_m, dune_height_mm, dune_var_q16, dune_sharp_q16, dune_stoss_deg, dune_lee_deg, dune_wind,
        dune_cont_q16, dune_warp_pct, dune_sec_scale_q16, dune_sec_height_q16, dune_flat_q16;
    std::int64_t dune_spacing_cap_pct = 0, dune_height_cap_pct = 0;
    // Rock (module 6) and its outcrops.
    IntRange rock_passage_m, rock_strata, rock_top_q16, rock_elong_q16;
    // The outcrop grid's step, drawn per map in whole metres; {0, 0}: 2 x
    // the largest radius + the passage (the built-in rule, no draw). A
    // smaller step packs more outcrops, each shrunk to keep its passages.
    IntRange rock_spacing_m;
    std::int64_t rock_radius_max_mm = 0, rock_radius_max_pct = 0, rock_radius_min_mm = 0, rock_height_max_mm = 0,
        rock_height_max_pct = 0, rock_height_min_mm = 0, rock_skip_one_in = 0;
    // Canyons (module 5), when `modules` has canyon.
    std::int64_t canyon_min_edge_mm = 0, canyon_large_edge_mm = 0, canyon_length_cap_mm = 0, canyon_bend_q16 = 0;
    std::int32_t canyon_count = 0, canyon_count_large = 0;
    IntRange canyon_length_pct, canyon_width_mm, canyon_depth;
    // Zigzag walls (canyon version 2): amplitude and period drawn per map;
    // amplitude {0, 0}: straight walls, no parameter block.
    IntRange canyon_zig_amp_mm, canyon_zig_period_mm;
    // Giantwood forest (giantwood canopy impl plan K7, D1), when a feature
    // binds the canopy module (8): enclosed zoning -- zone 0, that feature
    // (the forest floor, in every set), inside a closed meandering curve
    // holding forest_share_pct of the map; the outside is the set's other
    // features, split by one line when there are two. The canopy module
    // carries `canopy`; the server generates the canopy on the composed map.
    // No forest under forest_min_edge_mm (refused).
    IntRange forest_share_pct;
    std::int64_t forest_aspect_max_q16 = 117965;   // 1.8
    std::int64_t forest_min_edge_mm = 432000;
    CanopyParams canopy;
    // `stamps: tagged_only` (default `any`): on this biome's maps only stamps
    // whose `biomes:` tag names this biome stand; untagged stamps, which
    // otherwise go anywhere, stay off. Not part of the roll: the catalog's
    // stamp filter reads it. While no stamp names the biome the map gets no
    // stamps, which the scene must allow with `stamps: {min: 0}`.
    bool stamps_tagged_only = false;

    bool operator==(const BiomeTemplate&) const = default;
};

// The ranges the roll had built in (desert 1, highland 2, forest 3): the shipped
// biome_templates/ hold these same numbers. nullptr for any other id.
const BiomeTemplate* builtin_biome_template(std::uint16_t biome);

// The feature with catalog id `id`, or nullptr; the id of the feature named
// `name`, or -1.
const BiomeTemplate::Feature* biome_feature(const BiomeTemplate& t, std::uint8_t id);
int biome_feature_id(const BiomeTemplate& t, const std::string& name);
// Whether the template uses module `id` anywhere (map-wide or on a feature).
bool biome_uses_module(const BiomeTemplate& t, std::uint8_t id);

// Whether a template's ranges make sense (non-empty ranges, its sets name
// features whose module blocks it fills, the canyon's needs); *error names
// the first problem.
bool validate_biome_template(const BiomeTemplate& t, std::string* error);

struct RollReport {
    std::string summary;          // one line: features, shares, key parameters
    std::int32_t canyons = 0;     // placed (the roll asks for 0-2)
    std::int32_t canyons_asked = 0;
    std::int32_t outcrops = 0;
    std::int32_t roads = 0;       // ramps placed up the plateau
};

// Rolls recipe->program for `biome` on recipe's map size and terrace (the
// terrace must have room for the biome's levels: 32 levels for highland).
// ground_seed drives everything; the same seed rolls the same program.
bool roll_ground_program(const BiomeTemplate& biome, std::int32_t ground_seed, TerrainRecipe* recipe, RollReport* report,
    std::string* error, const ModuleRegistry& registry = builtin_modules());
// The same with a built-in template (builtin_biome_template).
bool roll_ground_program(std::uint16_t biome, std::int32_t ground_seed, TerrainRecipe* recipe, RollReport* report,
    std::string* error, const ModuleRegistry& registry = builtin_modules());

// The ground seed of the two-tier retry's ground g (D6b): g = 0 is `first`;
// later ones are hashed from it, so a map's grounds are a fixed sequence.
std::int32_t biome_ground_seed(std::int32_t first, std::int32_t g);

// GenerateRequest::next_ground for a biome: ground g >= 1 re-rolls the
// whole program (features, shares, lines, parameters, structures) from
// biome_ground_seed(first, g) on the request's map. Ground 0 is the
// program already in the request's base, rolled from `first`. registry must
// outlive the source.
GroundSource biome_ground_source(std::uint16_t biome, std::int32_t first, const ModuleRegistry& registry = builtin_modules());
// The same for a catalog template (copied into the source).
GroundSource biome_ground_source(const BiomeTemplate& biome, std::int32_t first, const ModuleRegistry& registry = builtin_modules());

}  // namespace network_example::game_server::terrain
