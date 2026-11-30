// Biome hooks (docs/BIOME_FRAMEWORK_SPEC.md §2, §5.1; D4): a ground program's
// fields reach compose (levels, per-sample cliff share, riser_free, overlay at
// the end of the terrace stage), the navmesh bake (blocked) and layout
// (no_stamp, zone filter); generate_terrain builds them once and a client
// composing the generated recipe gets the same heights.

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"
#include "game_server/src/terrain/terrain_generate.h"
#include "game_server/src/terrain/terrain_recipe.h"
#include "game_server/src/terrain/terrain_zoning.h"
#include "game_server/tests/terrain_test_data.h"

namespace {

namespace terrain = network_example::game_server::terrain;
constexpr std::int64_t Q = terrain::kQ16;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "terrain_biome_hooks_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

// A test module whose apply is a lambda over (core, out, structure payloads).
using ApplyFn = std::function<void(const terrain::SampleBox&, terrain::BiomeFields*, const std::vector<std::vector<std::uint8_t>>&)>;
struct FnInst : terrain::ModuleInstance {
    ApplyFn fn;
    std::vector<std::vector<std::uint8_t>> structures;
    void apply(const terrain::ModuleContext&, const terrain::SampleBox& c, const terrain::BiomeFields&, terrain::BiomeFields* out) const override {
        fn(c, out, structures);
    }
};
struct FnModule : terrain::Module {
    std::uint8_t id_;
    terrain::ModuleStage stage_;
    std::uint32_t writes_;
    ApplyFn fn;
    FnModule(std::uint8_t id, terrain::ModuleStage stage, std::uint32_t writes, ApplyFn f) : id_(id), stage_(stage), writes_(writes), fn(std::move(f)) {}
    std::uint8_t id() const override { return id_; }
    std::uint8_t version() const override { return 1; }
    terrain::ModuleStage stage() const override { return stage_; }
    std::uint32_t writes() const override { return writes_; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<terrain::ModuleInstance> decode(const terrain::ModuleContext&, const terrain::ProgramBlock*,
        std::span<const terrain::ProgramBlock* const> st, std::string*) const override {
        auto inst = std::make_unique<FnInst>();
        inst->fn = fn;
        for (const terrain::ProgramBlock* b : st) inst->structures.push_back(b->payload);
        return inst;
    }
};

template <class F>
void each(const terrain::SampleBox& c, F f) {
    for (std::int32_t j = c.j0; j < c.j1; ++j)
        for (std::int32_t i = c.i0; i < c.i1; ++i) f(i, j);
}

// id 20: one level up east of the middle; cliffs (share 1) north of the
// middle row, risers (share 0) south of it.
// id 21: 500 mm overlay everywhere.
// id 22: per structure (u16 i0, j0, i1, j1), a blocked + no_stamp box.
// id 23: a stair: +1 level on a 4-sample (1.2 m) tread at i in [mid, mid+4),
// +2 east of it -- the tread sits between a lower and a higher level closer
// than a riser's run, so compose makes its risers cliffs, unless riser_free
// (on and around it when the structure byte asks).
// id 24: no_stamp everywhere but a window (structure u16 i0, j0, i1, j1).
terrain::ModuleRegistry registry() {
    using S = terrain::ModuleStage;
    terrain::ModuleRegistry r;
    r.add(std::make_unique<FnModule>(20, S::kLevels, terrain::kFieldLevel | terrain::kFieldCliff,
        [](const terrain::SampleBox& c, terrain::BiomeFields* f, const auto&) {
            each(c, [&](std::int32_t i, std::int32_t j) {
                if (i >= f->nx / 2) ++f->level[f->at(i, j)];
                f->cliff_q16[f->at(i, j)] = j < f->nz / 2 ? static_cast<std::uint16_t>(Q - 1) : 0;
            });
        }));
    r.add(std::make_unique<FnModule>(21, S::kOverlay, terrain::kFieldOverlay,
        [](const terrain::SampleBox& c, terrain::BiomeFields* f, const auto&) {
            each(c, [&](std::int32_t i, std::int32_t j) { f->overlay_mm[f->at(i, j)] += 500; });
        }));
    auto box = [](const std::vector<std::uint8_t>& p, int k) { return static_cast<std::int32_t>(p[2 * k] | p[2 * k + 1] << 8); };
    r.add(std::make_unique<FnModule>(22, S::kStructures, terrain::kFieldBlocked | terrain::kFieldNoStamp,
        [box](const terrain::SampleBox& c, terrain::BiomeFields* f, const auto& st) {
            for (const auto& p : st)
                each(c, [&](std::int32_t i, std::int32_t j) {
                    if (i >= box(p, 0) && j >= box(p, 1) && i < box(p, 2) && j < box(p, 3)) f->blocked[f->at(i, j)] = f->no_stamp[f->at(i, j)] = 1;
                });
        }));
    r.add(std::make_unique<FnModule>(23, S::kLevels, terrain::kFieldLevel | terrain::kFieldRiserFree,
        [](const terrain::SampleBox& c, terrain::BiomeFields* f, const auto& st) {
            const bool free = !st.empty() && st[0][0] != 0;
            const std::int32_t mid = f->nx / 2;
            each(c, [&](std::int32_t i, std::int32_t j) {
                if (i >= mid) f->level[f->at(i, j)] += i < mid + 4 ? 1 : 2;
                if (free && i >= mid - 10 && i < mid + 14) f->riser_free[f->at(i, j)] = 1;
            });
        }));
    r.add(std::make_unique<FnModule>(24, S::kOverlay, terrain::kFieldNoStamp,
        [box](const terrain::SampleBox& c, terrain::BiomeFields* f, const auto& st) {
            const auto& p = st[0];
            each(c, [&](std::int32_t i, std::int32_t j) {
                if (!(i >= box(p, 0) && j >= box(p, 1) && i < box(p, 2) && j < box(p, 3))) f->no_stamp[f->at(i, j)] = 1;
            });
        }));
    return r;
}

std::vector<std::uint8_t> u16s(std::initializer_list<std::int32_t> v) {
    std::vector<std::uint8_t> b;
    for (std::int32_t x : v) { b.push_back(static_cast<std::uint8_t>(x & 0xff)); b.push_back(static_cast<std::uint8_t>(x >> 8)); }
    return b;
}

terrain::TerrainRecipe program_recipe(const terrain::TerrainLibrary& lib, const terrain::ModuleRegistry& reg,
    std::vector<terrain::ProgramBlock> modules, std::vector<terrain::ProgramBlock> structures) {
    terrain::TerrainRecipe r = terrain_test::parity_recipe(lib);
    r.placements.clear();
    terrain::GroundProgram& p = r.program;
    p.biome = 7;
    p.program_hash = reg.hash();
    p.ground_seed = 31;
    p.base_level = 3;
    p.feature_count = 1;
    p.modules = std::move(modules);
    p.structures = std::move(structures);
    return r;
}

terrain::BiomeFields fields_of(const terrain::TerrainRecipe& r, const terrain::ModuleRegistry& reg) {
    terrain::BiomeFields f;
    std::string error;
    if (!terrain::build_biome_fields(r, reg, &f, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(terrain::build_biome_fields(r, reg, &f, &error));
    return f;
}

terrain::HeightGrid compose_with(const terrain::TerrainRecipe& r, const terrain::TerrainLibrary& lib, const terrain::BiomeFields& f) {
    terrain::HeightGrid h;
    std::string error;
    if (!terrain::compose(r, lib, &h, &error, nullptr, &f)) std::fprintf(stderr, "%s\n", error.c_str());
    require(terrain::compose(r, lib, &h, &error, nullptr, &f));
    return h;
}

// Largest drop between neighbours along row j, in cm.
int max_step(const terrain::HeightGrid& h, std::int32_t j) {
    int m = 0;
    for (std::int32_t i = 0; i + 1 < h.samples_x; ++i) m = std::max(m, std::abs(h.at(i + 1, j) - h.at(i, j)));
    return m;
}

void overlay_and_cliffs() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::ModuleRegistry reg = registry();
    const terrain::TerrainRecipe with = program_recipe(lib, reg, {{20, 1, {}}, {21, 1, {}}}, {});
    const terrain::TerrainRecipe without = program_recipe(lib, reg, {{20, 1, {}}}, {});
    const terrain::HeightGrid a = compose_with(with, lib, fields_of(with, reg));
    const terrain::HeightGrid b = compose_with(without, lib, fields_of(without, reg));
    // The overlay is +500 mm everywhere, added before detail: exactly +50 cm.
    for (std::size_t k = 0; k < a.cm.size(); ++k) require(a.cm[k] - b.cm[k] == 50);
    // Cliff share 1 north of the middle: the one-level step drops in a sample
    // or two; share 0 south: a riser, a few cm a sample.
    const int north = max_step(b, b.samples_z / 4), south = max_step(b, b.samples_z * 3 / 4);
    std::printf("overlay: exactly +50 cm everywhere; one-level step: %d cm a sample under a cliff share of 1, %d cm under 0\n", north, south);
    require(north >= 60 && south <= 25);
}

void riser_free() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::ModuleRegistry reg = registry();
    const terrain::TerrainRecipe tight = program_recipe(lib, reg, {}, {{23, 1, {0}}});
    const terrain::TerrainRecipe freed = program_recipe(lib, reg, {}, {{23, 1, {1}}});
    const terrain::HeightGrid a = compose_with(tight, lib, fields_of(tight, reg));
    const terrain::HeightGrid b = compose_with(freed, lib, fields_of(freed, reg));
    const int t = max_step(a, a.samples_z / 2), f = max_step(b, b.samples_z / 2);
    std::printf("riser_free: a 1.2 m tread between two levels has %d cm steps (tight -> cliffs), %d cm with riser_free\n", t, f);
    require(t >= 60 && f < t / 2);
}

void blocked_navmesh() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::ModuleRegistry reg = registry();
    const terrain::TerrainRecipe r = program_recipe(lib, reg, {}, {{22, 1, u16s({100, 100, 200, 200})}});
    const terrain::BiomeFields f = fields_of(r, reg);
    const terrain::HeightGrid h = compose_with(r, lib, f);
    std::string error;
    terrain::NavBakeStats st;
    auto has_poly = [&](const dtNavMesh& nav, std::int32_t i, std::int32_t j) {
        dtNavMeshQuery* q = dtAllocNavMeshQuery();
        require(q->init(&nav, 512) == DT_SUCCESS);
        const float half_x = (h.samples_x - 1) * 0.15f, half_z = (h.samples_z - 1) * 0.15f;
        const float p[3] = {i * 0.3f - half_x, h.at(i, j) / 100.0f, j * 0.3f - half_z}, ext[3] = {1.0f, 3.0f, 1.0f};
        dtQueryFilter filter;
        dtPolyRef ref = 0;
        float near[3];
        q->findNearestPoly(p, ext, &filter, &ref, near);
        dtFreeNavMeshQuery(q);
        return ref != 0;
    };
    dtNavMesh* plain = terrain::bake_terrain_navmesh(h, terrain::NavBakeParams{}, &st, &error);
    terrain::NavBakeParams np;
    np.blocked = &f.blocked;
    dtNavMesh* cut = terrain::bake_terrain_navmesh(h, np, &st, &error);
    require(plain != nullptr && cut != nullptr);
    require(has_poly(*plain, 150, 150));
    require(!has_poly(*cut, 150, 150));
    require(has_poly(*cut, 50, 50));
    dtFreeNavMesh(plain);
    dtFreeNavMesh(cut);
    std::printf("navmesh: no poly inside the blocked 30 m box, polys outside it and without the mask\n");
}

void layout_hooks() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::ModuleRegistry reg = registry();
    std::string error;
    // no_stamp everywhere but a window: every placement (and its ring) inside it.
    terrain::TerrainRecipe r = program_recipe(lib, reg, {}, {{24, 1, u16s({40, 40, 280, 280})}});
    const terrain::BiomeFields f = fields_of(r, reg);
    terrain::LayoutParams lp;
    lp.stamp_count = 4;
    terrain::LayoutReport rep;
    require(terrain::layout_stamps(&r, lib, lp, &rep, &error, &f));
    require(rep.placed >= 1);
    for (const terrain::TerrainPlacement& p : r.placements) {
        const std::int32_t e = lib.stamps[p.stamp].cells_x, ring = p.ring_mm / 300;
        require(p.x_cells - ring >= 40 && p.z_cells - ring >= 40 && p.x_cells + e + ring <= 280 && p.z_cells + e + ring <= 280);
    }
    std::printf("layout: %d of 4 stamps placed, all (rings too) inside the only stamp-free window\n", rep.placed);
    // Zone filter: two zones split by a north-south line through the middle;
    // stamps only in zone 0 (the west half).
    terrain::TerrainRecipe z = program_recipe(lib, reg, {}, {});
    z.program.feature_count = 2;
    z.program.lines.push_back({0, 65536, 0, 0, 0, 100000});   // u along z: side = v = -x, so x > 0 is zone 0
    terrain::BiomeFields zf = fields_of(z, reg);
    const std::int32_t mid = zf.nx / 2;
    require(zf.zone[zf.at(mid + 20, 10)] == 0 && zf.zone[zf.at(mid - 20, 10)] == 1);
    terrain::LayoutParams zp;
    zp.stamp_count = 6;
    zp.stamp_allowed = [](std::uint32_t, std::uint8_t zone) { return zone == 0; };
    terrain::LayoutReport zr;
    require(terrain::layout_stamps(&z, lib, zp, &zr, &error, &zf));
    require(zr.placed >= 1 && zr.rejected_zone > 0);
    for (const terrain::TerrainPlacement& p : z.placements) require(p.x_cells + lib.stamps[p.stamp].cells_x / 2 >= mid);
    std::printf("layout: zone filter kept all %d stamps in zone 0 (%d sites refused for their zone)\n", zr.placed, zr.rejected_zone);
}

void generate_then_client() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::ModuleRegistry reg = registry();
    terrain::GenerateRequest req;
    req.base = program_recipe(lib, reg, {{20, 1, {}}, {21, 1, {}}}, {{22, 1, u16s({100, 100, 160, 160})}});
    req.seed = 5;
    req.layout.stamp_count = 4;
    req.accept.min_placed = 1;
    req.accept.max_unreachable_m2 = 2000;
    req.registry = &reg;
    terrain::GenerateResult res;
    std::string error;
    if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(res.outcome != terrain::GenerateOutcome::kFailed);
    for (const terrain::TerrainPlacement& p : res.recipe.placements) {   // no stamp on the blocked box
        const std::int32_t e = lib.stamps[p.stamp].cells_x;
        require(p.x_cells + e <= 100 || p.x_cells >= 160 || p.z_cells + e <= 100 || p.z_cells >= 160);
    }
    // The client: the recipe over the wire, its own fields, the same heights.
    terrain::StoredRecipe stored{res.recipe, terrain::terrain_library_hash(lib), res.hash};
    terrain::StoredRecipe got;
    require(terrain::parse_recipe(terrain::write_recipe(stored), &got, &error));
    require(got.recipe.program.active());
    const terrain::HeightGrid client = compose_with(got.recipe, lib, fields_of(got.recipe, reg));
    require(terrain::height_grid_hash(client) == res.hash);
    // A client without these modules refuses, naming one.
    terrain::HeightGrid none;
    require(!terrain::compose(got.recipe, lib, &none, &error) && error.find("module") != std::string::npos);
    dtFreeNavMesh(res.navmesh);
    std::printf("generate: %zu stamps around the blocked box; the client's compose of the sent recipe hashes the same (%016llx)\n",
        res.recipe.placements.size(), static_cast<unsigned long long>(res.hash));
}

}  // namespace

int main() {
    overlay_and_cliffs();
    riser_free();
    blocked_navmesh();
    layout_hooks();
    generate_then_client();
    std::printf("terrain_biome_hooks_test passed\n");
    return 0;
}
