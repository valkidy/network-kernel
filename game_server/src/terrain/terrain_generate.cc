#include "game_server/src/terrain/terrain_generate.h"

#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_canopy_geometry.h"
#include "game_server/src/terrain/terrain_stamp_mesh.h"
#include "game_server/src/terrain/terrain_canopy_layout.h"

#include "game_server/src/terrain/terrain_zoning.h"

#include <DetourNavMesh.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sstream>

namespace network_example::game_server::terrain {
namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

std::string turned_down(const NavCheck& c, const LayoutReport& l, const AcceptRules& rules, std::int32_t asked) {
    std::ostringstream why;
    const std::int32_t need = rules.min_placed > 0 ? rules.min_placed : asked;
    if (l.required_placed < l.required) why << "required stamps " << l.required_placed << "/" << l.required << "; ";
    const std::int32_t placed = l.placed - l.required_placed;   // the drawn ones
    if (placed < need) why << "placed " << placed << "/" << asked << " (need " << need << "); ";
    if (c.reach_fraction() < rules.min_reach_fraction) why << "reach " << c.probes_reached << "/" << c.probes_on_mesh << "; ";
    if (c.unreachable_area_m2 > rules.max_unreachable_m2) why << "unreachable " << c.unreachable_area_m2 << " m2; ";
    if (c.seams_failed > rules.max_seam_failures) why << "seam breaks " << c.seams_failed << "; ";
    if (c.tree_reach_fraction() < rules.min_tree_reach_fraction)
        why << "tree nodes " << c.tree_nodes_reached << "/" << c.tree_nodes << "; ";
    return why.str();
}

// Turned down for something the ground can cause (not just stamps that did
// not fit): worth checking the ground alone.
bool ground_side_failure(const NavCheck& c, const AcceptRules& rules) {
    return c.reach_fraction() < rules.min_reach_fraction || c.unreachable_area_m2 > rules.max_unreachable_m2 ||
        c.seams_failed > rules.max_seam_failures;
}

void apply_content_check(const GenerateRequest& req, const TerrainRecipe& r, const HeightGrid& h, AttemptReport* a) {
    if (!a->reason.empty() || !req.content_check) return;
    const std::string why = req.content_check(r, h);
    if (!why.empty()) a->reason = "limits: " + why + "; ";
}

// Removes from r's program every outcrop whose cliff ring (+3 m) touches a
// placement's claim (footprint + ring); returns how many.
std::int32_t carve_outcrops(TerrainRecipe* r, const TerrainLibrary& lib) {
    auto& st = r->program.structures;
    const auto before = st.size();
    st.erase(std::remove_if(st.begin(), st.end(), [&](const ProgramBlock& b) {
        if (b.id != kModuleRock) return false;
        Outcrop o;
        if (!decode(b.payload, &o)) return false;
        const std::int64_t reach = static_cast<std::int64_t>(o.major_mm) * 115 / 100 + 3000;
        for (const TerrainPlacement& p : r->placements) {
            const std::int64_t e = static_cast<std::int64_t>(lib.stamps[p.stamp].cells_x) * kCellMm;
            const std::int64_t x0 = static_cast<std::int64_t>(p.x_cells) * kCellMm - p.ring_mm, x1 = x0 + e + 2 * p.ring_mm;
            const std::int64_t z0 = static_cast<std::int64_t>(p.z_cells) * kCellMm - p.ring_mm, z1 = z0 + e + 2 * p.ring_mm;
            const std::int64_t dx = std::max<std::int64_t>({x0 - o.cx_mm, 0, o.cx_mm - x1});
            const std::int64_t dz = std::max<std::int64_t>({z0 - o.cz_mm, 0, o.cz_mm - z1});
            if (dx * dx + dz * dz <= reach * reach) return true;
        }
        return false;
    }), st.end());
    return static_cast<std::int32_t>(before - st.size());
}

// Trees clear stamps (user 2026-12-03): the canopy keeps its ground
// structures this far beyond each placement's claim (footprint + ring).
constexpr std::int64_t kCanopyStampGapMm = 2000;

// Every placement's claim plus kCanopyStampGapMm, map-centred mm: what the
// canopy keeps its trunks, spirals and low ramp ends off. Roads and
// platforms may still pass high over a stamp, so layer 2 keeps its room.
std::vector<CanopyKeepOut> canopy_keep_out(const TerrainRecipe& r, const TerrainLibrary& lib, const HeightGrid& h) {
    std::vector<CanopyKeepOut> out;
    const std::int64_t hx = static_cast<std::int64_t>(h.samples_x - 1) * kCellMm / 2, hz = static_cast<std::int64_t>(h.samples_z - 1) * kCellMm / 2;
    for (const TerrainPlacement& p : r.placements) {
        const StampAsset& st = lib.stamps[p.stamp];
        const std::int64_t e = static_cast<std::int64_t>(std::max(st.cells_x, st.cells_z)) * kCellMm;
        const std::int64_t grow = p.ring_mm + kCanopyStampGapMm;
        const std::int64_t x = static_cast<std::int64_t>(p.x_cells) * kCellMm - hx, z = static_cast<std::int64_t>(p.z_cells) * kCellMm - hz;
        out.push_back({x - grow, z - grow, x + e + grow, z + e + grow});
    }
    return out;
}

// Compose + bake + check one recipe. Takes ownership of nothing; returns the navmesh.
// canopy_into: the recipe itself, to receive the giantwood canopy generated on
// the composed ground (a forest program without one yet; spec §19.7: only the
// server generates it). Null where the recipe is only compared. A canopy
// generated here gets the fallback (spec §19.2, impl plan K6): layer 2 nodes
// the navmesh cannot reach from the ground take their whole piece out, and the
// canopy is generated, built and baked again.
dtNavMesh* evaluate(const TerrainRecipe& recipe, const TerrainLibrary& lib, const NavBakeParams& nav,
    HeightGrid* heights, AttemptReport* a, std::string* error, const BiomeFields* fields = nullptr,
    TerrainRecipe* canopy_into = nullptr, const CanopyTreePlan* tree_plan = nullptr) {
    constexpr int kCanopyFallbackPasses = 3;
    const auto t0 = Clock::now();
    if (!compose(recipe, lib, heights, error, nullptr, fields)) return nullptr;
    a->compose_ms = ms_since(t0);
    const std::span<const std::uint8_t> zones =
        fields != nullptr ? std::span<const std::uint8_t>(fields->zone) : std::span<const std::uint8_t>();
    bool generated = false;
    const std::vector<CanopyKeepOut> keep_out =
        canopy_into != nullptr ? canopy_keep_out(*canopy_into, lib, *heights) : std::vector<CanopyKeepOut>{};
    if (canopy_into != nullptr) {
        const auto tc = Clock::now();
        const std::size_t before = canopy_into->program.structures.size();
        if (!add_canopy_structures(canopy_into, *heights, zones, error, nullptr, {}, keep_out, tree_plan)) return nullptr;
        generated = canopy_into->program.structures.size() != before;
        if (generated) a->canopy_ms += ms_since(tc);
    }
    const TerrainRecipe& final = canopy_into != nullptr ? *canopy_into : recipe;
    std::vector<std::int32_t> dropped;
    for (int pass = 0;; ++pass) {
        // Fields plus the trunk interiors of a canopy generated here (a recorded
        // recipe's fields already carry them: module 8 writes them).
        BiomeFields with_trunks;
        const BiomeFields* use = fields;
        CanopyParams cp;
        CanopyStructures cs;
        bool has = false;
        if (!recipe_canopy(final, &cp, &cs, &has, error)) return nullptr;
        if (generated && fields != nullptr) {
            with_trunks = *fields;
            mark_canopy_blocked(cs.trunks, cp.flare_q16, with_trunks.nx, with_trunks.nz, SampleBox{0, 0, with_trunks.nx, with_trunks.nz}, &with_trunks.blocked);
            use = &with_trunks;
        }
        NavBakeParams np = nav;
        if (use != nullptr) np.blocked = &use->blocked;
        // The canopy is part of the walkable world (K5).
        StaticExtras canopy;
        const auto tg = Clock::now();
        if (!canopy_extras_for_recipe(final, *heights, &canopy, &has, error)) return nullptr;
        if (generated) a->canopy_ms += ms_since(tg);
        // Stamp meshes stand in the navmesh like the canopy (terrain_catalog
        // bakes the same pair).
        if (append_stamp_meshes(final, lib, &canopy) > 0) has = true;
        if (has) np.extras = &canopy;
        dtNavMesh* mesh = bake_terrain_navmesh(*heights, np, &a->bake, error);
        if (mesh == nullptr) return nullptr;
        if (!check_terrain_navmesh(*mesh, *heights, final, lib, &a->check, error)) {
            dtFreeNavMesh(mesh);
            return nullptr;
        }
        if (!generated || a->check.tree_unreached.empty() || pass + 1 >= kCanopyFallbackPasses) return mesh;
        bool rebuilt = false;
        const auto tf = Clock::now();
        const bool fell_back = canopy_fallback(canopy_into, *heights, zones, a->check.tree_unreached, &dropped, &rebuilt, error, keep_out, tree_plan);
        a->canopy_ms += ms_since(tf);
        if (!fell_back) {
            dtFreeNavMesh(mesh);
            return nullptr;
        }
        if (!rebuilt) return mesh;   // only layer 1 nodes, or pieces already dropped: the accept rules decide
        dtFreeNavMesh(mesh);
        ++a->canopy_fallbacks;
    }
}

// A ground program's fields for `base`, or null for a painted ground.
bool fields_for(const TerrainRecipe& base, const GenerateRequest& req, BiomeFields* storage, const BiomeFields** out,
    std::string* error) {
    *out = nullptr;
    if (!base.program.active()) return true;
    if (!build_biome_fields(base, req.registry != nullptr ? *req.registry : builtin_modules(), storage, error)) return false;
    *out = storage;
    return true;
}

}  // namespace

std::int32_t attempt_seed(std::int32_t seed, std::int32_t attempt) {
    if (attempt == 0) return seed;
    std::uint64_t z = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(seed)) << 32) ^ static_cast<std::uint32_t>(attempt);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z ^= z >> 31;
    return static_cast<std::int32_t>(z & 0x7fffffffu);
}

bool generate_terrain(const GenerateRequest& req, const TerrainLibrary& lib, GenerateResult* out, std::string* error) {
    *out = GenerateResult{};
    if (req.fixed.has_value()) {
        AttemptReport a;
        a.stage = "fixed";
        a.seed = req.seed;
        TerrainRecipe r = req.base;
        r.seed = req.seed;
        const auto t0 = Clock::now();
        BiomeFields fstore;
        const BiomeFields* fields = nullptr;
        if (!fields_for(r, req, &fstore, &fields, error)) return false;
        if (!place_fixed_stamps(&r, lib, req.layout, *req.fixed, &a.layout, error, fields)) return false;
        a.layout_ms = ms_since(t0);
        HeightGrid h;
        dtNavMesh* mesh = evaluate(r, lib, req.nav, &h, &a, error, fields, &r);
        if (mesh == nullptr) return false;
        AcceptRules rules = req.accept;
        rules.min_placed = a.layout.placed;  // every one of them, by construction
        a.reason = turned_down(a.check, a.layout, rules, a.layout.placed);
        apply_content_check(req, r, h, &a);
        a.accepted = a.reason.empty();
        out->attempts.push_back(a);
        if (!a.accepted) {
            dtFreeNavMesh(mesh);
            out->outcome = GenerateOutcome::kFailed;
            *error = "the hand-placed map does not pass its checks: " + a.reason;
            return false;
        }
        out->outcome = GenerateOutcome::kFixed;
        out->recipe = std::move(r);
        out->heights = std::move(h);
        out->hash = height_grid_hash(out->heights);
        out->navmesh = mesh;
        return true;
    }
    struct Stage { const char* name; std::int32_t stamps; GenerateOutcome outcome; };
    const auto stages_for = [](std::int32_t count, std::int32_t min_count) {
        std::vector<Stage> stages{{"retry", count, GenerateOutcome::kGenerated}};
        if (min_count > 0 && min_count < count) stages.push_back({"relax", min_count, GenerateOutcome::kRelaxed});
        return stages;
    };
    const bool tiered = req.next_ground != nullptr && req.max_grounds > 1;
    const std::int32_t grounds = tiered ? req.max_grounds : 1;
    const std::int32_t per_stage = tiered ? req.stamp_retries_per_ground : req.max_retries;
    std::int32_t k = 0;
    for (std::int32_t g = 0; g < grounds; ++g) {
        TerrainRecipe base = req.base;
        std::optional<TerrainLibrary> own;
        if (g > 0) {
            own = lib;
            if (!req.next_ground(g, &base, &*own, error)) return false;
        }
        const TerrainLibrary& glib = own.has_value() ? *own : lib;
        // Fields depend on the ground (its program) only, not the layout
        // seed: built once per ground (D4), shared by every layout on it.
        BiomeFields gstore;
        const BiomeFields* gfields = nullptr;
        if (!fields_for(base, req, &gstore, &gfields, error)) return false;
        // Stamps before outcrops: the same ground without them, for the layout.
        const bool carve = req.carve_outcrops_for_stamps && base.program.active() &&
            std::any_of(base.program.structures.begin(), base.program.structures.end(),
                [](const ProgramBlock& b) { return b.id == kModuleRock; });
        BiomeFields bare_store;
        const BiomeFields* bare_fields = gfields;
        if (carve) {
            TerrainRecipe bare = base;
            auto& st = bare.program.structures;
            st.erase(std::remove_if(st.begin(), st.end(), [](const ProgramBlock& b) { return b.id == kModuleRock; }), st.end());
            const ModuleRegistry& reg = req.registry != nullptr ? *req.registry : builtin_modules();
            if (!build_biome_fields(bare, reg, &bare_store, error)) return false;
            bare_fields = &bare_store;
        }
        // Stamp counts: as given, or by this ground's usable area (§8.2).
        std::int32_t count = req.layout.stamp_count, min_count = req.min_stamp_count;
        double usable = 0;
        if (req.stamp_density_m2 > 0.0) {
            if (!usable_stamp_area_m2(base, glib, req.layout, &usable, error, gfields)) return false;
            count = std::max<std::int32_t>(1, static_cast<std::int32_t>(usable / req.stamp_density_m2));
            if (req.stamp_count_min > 0) count = std::max(count, req.stamp_count_min);
            if (req.stamp_count_max > 0) count = std::min(count, req.stamp_count_max);
            min_count = std::max<std::int32_t>(1, static_cast<std::int32_t>(count * req.stamp_min_share));
        }
        bool checked_alone = false, leave = false;
        for (const Stage& stage : stages_for(count, min_count)) {
            LayoutParams lp = req.layout;
            lp.stamp_count = stage.stamps;
            if (req.stamp_feature_allowed && base.program.active()) {
                lp.stamp_allowed = [&req, &base](std::uint32_t stamp, std::uint8_t zone) {
                    return zone < base.program.feature_count && req.stamp_feature_allowed(stamp, base.program.feature_ids[zone]);
                };
            }
            AcceptRules rules = req.accept;
            if (rules.min_placed == 0) rules.min_placed = stage.stamps;
            rules.min_placed = std::min(rules.min_placed, stage.stamps);
            for (std::int32_t i = 0; i < per_stage && !leave; ++i, ++k) {
                AttemptReport a;
                a.stage = stage.name;
                a.ground = g;
                a.usable_area_m2 = usable;
                a.stamp_target = stage.stamps;
                a.seed = attempt_seed(req.seed, k);
                TerrainRecipe r = base;
                r.seed = a.seed;
                const auto t0 = Clock::now();
                if (!layout_stamps(&r, glib, lp, &a.layout, error, bare_fields)) return false;
                a.layout_ms = ms_since(t0);
                if (a.layout.required_placed < a.layout.required) {
                    // No compose or bake for a map that is already turned down.
                    a.reason = "required stamps " + std::to_string(a.layout.required_placed) + "/" + std::to_string(a.layout.required) + "; ";
                    out->attempts.push_back(a);
                    continue;
                }
                const BiomeFields* afields = gfields;
                BiomeFields carved_store;
                if (carve) {
                    a.outcrops_carved = carve_outcrops(&r, glib);
                    if (a.outcrops_carved > 0) {
                        const ModuleRegistry& reg = req.registry != nullptr ? *req.registry : builtin_modules();
                        if (!build_biome_fields(r, reg, &carved_store, error)) return false;
                        afields = &carved_store;
                    }
                }
                CanopyTreePlan tree_plan;
                if (lp.group.has_value()) tree_plan = group_tree_plan(*lp.group, a.layout.group_points);
                HeightGrid h;
                dtNavMesh* mesh = evaluate(r, glib, req.nav, &h, &a, error, afields, &r, lp.group.has_value() ? &tree_plan : nullptr);
                if (mesh == nullptr) return false;
                a.reason = turned_down(a.check, a.layout, rules, stage.stamps);
                apply_content_check(req, r, h, &a);
                a.accepted = a.reason.empty();
                out->attempts.push_back(a);
                if (a.accepted) {
                    out->outcome = stage.outcome;
                    out->recipe = std::move(r);
                    out->heights = std::move(h);
                    out->hash = height_grid_hash(out->heights);
                    out->navmesh = mesh;
                    out->ground = g;
                    out->library = std::move(own);
                    return true;
                }
                dtFreeNavMesh(mesh);
                if (!tiered || checked_alone || !ground_side_failure(a.check, rules)) continue;
                // Once per ground: the ground with no stamps on it, same seed
                // (cliffs and detail come from it), same rules but placement.
                checked_alone = true;
                AttemptReport ga;
                ga.stage = "ground";
                ga.ground = g;
                ga.seed = a.seed;
                TerrainRecipe bare = base;
                bare.seed = a.seed;
                bare.placements.clear();
                HeightGrid bh;
                dtNavMesh* bare_mesh = evaluate(bare, glib, req.nav, &bh, &ga, error, gfields);
                if (bare_mesh == nullptr) return false;
                dtFreeNavMesh(bare_mesh);
                AcceptRules bare_rules = rules;
                bare_rules.min_placed = 0;
                ga.reason = turned_down(ga.check, ga.layout, bare_rules, 0);
                ga.accepted = ga.reason.empty();
                out->attempts.push_back(ga);
                leave = !ga.accepted;
            }
            if (leave) break;
        }
    }
    if (req.fallback.has_value()) {
        AttemptReport a;
        a.stage = "fallback";
        a.seed = req.fallback->seed;
        HeightGrid h;
        BiomeFields fstore;
        const BiomeFields* ffields = nullptr;
        if (!fields_for(*req.fallback, req, &fstore, &ffields, error)) return false;
        TerrainRecipe fb = *req.fallback;
        dtNavMesh* mesh = evaluate(fb, lib, req.nav, &h, &a, error, ffields, &fb);
        if (mesh == nullptr) return false;
        const std::uint64_t hash = height_grid_hash(h);
        if (hash != req.fallback_hash) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "fallback recipe composes to %016llx, recorded %016llx",
                static_cast<unsigned long long>(hash), static_cast<unsigned long long>(req.fallback_hash));
            a.reason = buf;
        }
        apply_content_check(req, *req.fallback, h, &a);
        a.accepted = a.reason.empty();
        out->attempts.push_back(a);
        if (a.accepted) {
            out->outcome = GenerateOutcome::kFallback;
            out->recipe = std::move(fb);
            out->heights = std::move(h);
            out->hash = hash;
            out->navmesh = mesh;
            return true;
        }
        dtFreeNavMesh(mesh);
    }
    out->outcome = GenerateOutcome::kFailed;
    *error = "no terrain passed its checks (" + std::to_string(out->attempts.size()) + " attempts)";
    return false;
}

std::string format_attempt(const AttemptReport& a, const TerrainLibrary& lib) {
    (void)lib;
    std::ostringstream s;
    s << a.stage << " seed=" << a.seed;
    if (a.ground > 0) s << " ground=" << a.ground;
    s << (a.accepted ? " ACCEPTED" : " turned down") << ": placed "
      << a.layout.placed << "/" << a.layout.picked;
    if (!a.layout.unplaced.empty()) {
        s << " (no site:";
        for (const std::string& n : a.layout.unplaced) s << " " << n;
        s << ")";
    }
    s << ", sites refused ring " << a.layout.rejected_ring << " / overlap " << a.layout.rejected_overlap << " / cliff "
      << a.layout.rejected_cliff;
    if (a.layout.required > 0) s << " / apart " << a.layout.rejected_apart << " / near " << a.layout.rejected_near << ", required " << a.layout.required_placed << "/" << a.layout.required;
    if (a.layout.group_tries > 0) s << ", group in " << a.layout.group_tries << " tries";
    s << "; islands " << a.check.islands << ", reach " << a.check.probes_reached << "/"
      << a.check.probes_on_mesh << " (" << a.check.unreachable_clusters << " clusters, " << a.check.unreachable_area_m2
      << " m2), seams " << (a.check.seams_tested - a.check.seams_no_mesh - a.check.seams_failed) << "/"
      << (a.check.seams_tested - a.check.seams_no_mesh) << " (" << a.check.seams_no_mesh << " no mesh, "
      << a.check.seams_detoured << " detours); layout "
      << static_cast<int>(a.layout_ms) << " ms, compose " << static_cast<int>(a.compose_ms) << " ms, bake "
      << static_cast<int>(a.bake.bake_ms) << " ms (" << a.bake.tiles << " tiles, " << a.bake.polys << " polys), check "
      << static_cast<int>(a.check.check_ms) << " ms";
    if (a.check.tree_nodes > 0)
        s << "; canopy " << static_cast<int>(a.canopy_ms) << " ms, tree nodes " << a.check.tree_nodes_reached << "/" << a.check.tree_nodes
          << ", " << a.canopy_fallbacks << " fallback(s)";
    if (!a.reason.empty()) s << " -- " << a.reason;
    return s.str();
}

}  // namespace network_example::game_server::terrain
