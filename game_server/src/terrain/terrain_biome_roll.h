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

#include <cstdint>
#include <string>

#include "game_server/src/terrain/terrain_biome.h"
#include "game_server/src/terrain/terrain_compose.h"
#include "game_server/src/terrain/terrain_generate.h"

namespace network_example::game_server::terrain {

enum BiomeId : std::uint16_t { kBiomeDesert = 1, kBiomeHighland = 2 };

struct RollReport {
    std::string summary;          // one line: features, shares, key parameters
    std::int32_t canyons = 0;     // placed (the roll asks for 0-2)
    std::int32_t canyons_asked = 0;
    std::int32_t outcrops = 0;
};

// Rolls recipe->program for `biome` on recipe's map size and terrace (the
// terrace must have room for the biome's levels: 32 levels for highland).
// ground_seed drives everything; the same seed rolls the same program.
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

}  // namespace network_example::game_server::terrain
