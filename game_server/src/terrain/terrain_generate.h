// The server's whole map generation (implementation plan P2.4, plan §4.1):
// layout -> compose -> navmesh -> checks, retried until a map passes.
//
//   1. retry   up to max_retries layouts with seeds derived from the request's;
//   2. relax   the same again with the stamp count lowered to min_stamp_count;
//   3. fallback the level's pre-validated recipe, accepted only if it still
//              composes to the hash recorded with it (a stamp or compose change
//              that moved it must regenerate it, not ship a different map);
//   4. fail    nothing passed: the server must not start on an unchecked map.
//
// Every attempt leaves a report line (seed, placed / unplaced stamps and why,
// islands, reach, seams), so failures can be tuned in the level data and any
// failing recipe replayed exactly.
//
// Two tiers (docs/DESERT_BIOME_PLAN.md §9 A): with a ground source, a ground
// that fails its checks with no stamps on it is left at once for the next
// ground -- no layout fixes the ground, measured: a failing random ground
// failed every one of its 16 layouts. A content check (per_map_limits) turns
// an attempt down like any terrain check, so it is retried instead of
// throwing after the map was accepted.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"
#include "game_server/src/terrain/terrain_compose.h"
#include "game_server/src/terrain/terrain_layout.h"
#include "game_server/src/terrain/terrain_navmesh.h"

class dtNavMesh;

namespace network_example::game_server::terrain {

struct AcceptRules {
    double min_reach_fraction = 0.995;      // of probes on the navmesh
    double max_unreachable_m2 = 400.0;
    std::uint32_t max_seam_failures = 0;
    double min_tree_reach_fraction = 1.0;   // giantwood canopy nodes the ground reaches (no canopy: 1)
    std::int32_t min_placed = 0;            // 0 = the stamp count asked for
};

// Called on every attempt that passes the terrain checks: what the map's
// content needs of the recipe (per_map_limits). A non-empty return turns the
// attempt down with that reason.
using ContentCheck = std::function<std::string(const TerrainRecipe& recipe, const HeightGrid& heights)>;

// Ground g >= 1 of the two-tier retry: writes the base recipe and library to
// use into copies of the request's. False (with *error) stops generation.
using GroundSource =
    std::function<bool(std::int32_t ground, TerrainRecipe* base, TerrainLibrary* library, std::string* error)>;

struct GenerateRequest {
    TerrainRecipe base;                      // map, ground, terrace, detail; placements ignored
    std::int32_t seed = 1;
    LayoutParams layout;
    std::int32_t min_stamp_count = 0;        // relax step; 0 = skip it
    std::int32_t max_retries = 8;
    AcceptRules accept;
    NavBakeParams nav;
    std::optional<TerrainRecipe> fallback;
    std::uint64_t fallback_hash = 0;
    // Hand-placed stamps (terrain.placements): one "fixed" attempt with these
    // instead of the layout, held to the same checks, never retried -- a fixed
    // map either passes or is the author's to fix.
    std::optional<std::vector<FixedPlacement>> fixed;
    // A base with a ground program builds its fields with these modules
    // (null: builtin_modules()), once per ground, shared by layout, compose
    // and the navmesh bake (D4).
    const ModuleRegistry* registry = nullptr;
    // Applied to retry, relax, fixed and fallback attempts alike.
    ContentCheck content_check;
    // Two tiers: with next_ground and max_grounds > 1, each ground gets
    // stamp_retries_per_ground layouts per stage (retry, then relax). After
    // the first attempt turned down for reach / unreachable / seams, the
    // ground alone (no stamps) is checked once; if that fails too the ground
    // is left. Without them (the default), one ground gets max_retries per
    // stage and is never checked alone -- the behaviour before the tiers.
    GroundSource next_ground;
    std::int32_t max_grounds = 1;
    std::int32_t stamp_retries_per_ground = 3;
    // Stamp count by usable area (docs/BIOME_FRAMEWORK_SPEC.md §8.2), per
    // ground: density_m2 > 0 replaces layout.stamp_count with
    // usable_stamp_area_m2 / density_m2 (at least 1) and min_stamp_count with
    // that times min_share (at least 1). 0: the counts as given.
    double stamp_density_m2 = 0.0;
    double stamp_min_share = 0.83;
    // Bounds on that count (user decision 2026-11-30, option 2): the
    // count from the area is held within [stamp_count_min, stamp_count_max]
    // before the minimum share is taken; 0 = no bound on that side.
    std::int32_t stamp_count_min = 0;
    std::int32_t stamp_count_max = 0;
    // Stamp tags (docs/BIOME_FRAMEWORK_SPEC.md §9, D7c): with a ground
    // program, whether a stamp may stand in a zone of that feature (each
    // ground's own zones -> features); unset: anywhere. Becomes the layout's
    // stamp_allowed; hand-placed (fixed) stamps are not filtered.
    std::function<bool(std::uint32_t stamp, std::uint8_t feature)> stamp_feature_allowed;
    // Stamps before outcrops: on a ground program with outcrops (rock
    // structures), the layout runs on the ground without them, then every
    // outcrop whose cliff ring (+3 m) touches a stamp's claim (footprint +
    // ring) leaves the program, so dense rock never crowds stamps out and
    // they stand where the bare ground suits them. Counts by usable area
    // still read the ground with its outcrops. Off: the layout works around
    // the outcrops as they are.
    bool carve_outcrops_for_stamps = true;
};

struct AttemptReport {
    std::int32_t seed = 0;
    std::int32_t ground = 0;                 // which ground of the two tiers
    std::string stage;                       // "retry", "relax", "ground" (alone), "fixed", "fallback"
    LayoutReport layout;
    NavCheck check;
    NavBakeStats bake;
    double compose_ms = 0, layout_ms = 0;
    bool accepted = false;
    std::string reason;                      // why it was turned down
    double usable_area_m2 = 0;               // its ground's, when counts follow it
    std::int32_t outcrops_carved = 0;        // outcrops removed for its stamps
    std::int32_t stamp_target = 0;           // the stage's stamp count
    std::int32_t canopy_fallbacks = 0;       // canopy rebuilds without unreachable layer 2 pieces
    // A canopy generated in this attempt: generation (with its count loop and
    // every fallback rebuild) and building its geometry, over all passes.
    double canopy_ms = 0;
};

enum class GenerateOutcome { kGenerated, kRelaxed, kFallback, kFixed, kFailed };

struct GenerateResult {
    GenerateOutcome outcome = GenerateOutcome::kFailed;
    TerrainRecipe recipe;
    HeightGrid heights;
    std::uint64_t hash = 0;
    dtNavMesh* navmesh = nullptr;            // owned by the caller (dtFreeNavMesh)
    std::vector<AttemptReport> attempts;
    std::int32_t ground = 0;                 // the accepted map's ground
    // Set when the accepted map stands on a ground from next_ground: the
    // library it composes against (its library hash is this one's).
    std::optional<TerrainLibrary> library;
};

// Seed of attempt k: a hash of the request seed and k, so attempts are
// reproducible one by one.
std::int32_t attempt_seed(std::int32_t seed, std::int32_t attempt);

bool generate_terrain(const GenerateRequest& request, const TerrainLibrary& library, GenerateResult* out, std::string* error);

std::string format_attempt(const AttemptReport& a, const TerrainLibrary& library);

}  // namespace network_example::game_server::terrain
