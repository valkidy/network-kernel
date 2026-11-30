// Biome framework skeleton (docs/BIOME_FRAMEWORK_SPEC.md §5, §10; D2): the
// scheduler gives the same fields for any tile size and thread count, modules
// that read neighbours see the before-state, stages and ids set the order,
// RNG seeds are hashed, and the registry refuses programs it cannot run.

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"

namespace {

namespace terrain = network_example::game_server::terrain;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "terrain_biome_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

std::uint32_t cell_hash(std::int32_t i, std::int32_t j, std::uint64_t seed) {
    std::uint64_t z = seed ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(i)) << 32 | static_cast<std::uint32_t>(j));
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return static_cast<std::uint32_t>(z ^ (z >> 31));
}

// Module 10, levels stage, no halo: adds 0-3 levels from a per-sample hash
// seeded through the context (salt = the parameter byte).
struct NoiseInst : terrain::ModuleInstance {
    std::uint64_t seed = 0;
    void apply(const terrain::ModuleContext&, const terrain::SampleBox& c, const terrain::BiomeFields&,
        terrain::BiomeFields* out) const override {
        for (std::int32_t j = c.j0; j < c.j1; ++j)
            for (std::int32_t i = c.i0; i < c.i1; ++i) out->level[out->at(i, j)] += cell_hash(i, j, seed) % 4;
    }
};
struct NoiseModule : terrain::Module {
    std::uint8_t id() const override { return 10; }
    std::uint8_t version() const override { return 1; }
    terrain::ModuleStage stage() const override { return terrain::ModuleStage::kLevels; }
    std::uint32_t writes() const override { return terrain::kFieldLevel; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<terrain::ModuleInstance> decode(const terrain::ModuleContext& ctx, const terrain::ProgramBlock* p,
        std::span<const terrain::ProgramBlock* const>, std::string* error) const override {
        if (p == nullptr || p->payload.size() != 1) { *error = "noise needs one byte"; return nullptr; }
        auto inst = std::make_unique<NoiseInst>();
        inst->seed = ctx.rng_seed(id(), p->payload[0]);
        return inst;
    }
};

// Module 11, levels stage, halo 1: dilates levels (3x3 max) -- reads the very
// field it writes, so it is tile-independent only if it reads a snapshot.
struct DilateInst : terrain::ModuleInstance {
    void apply(const terrain::ModuleContext&, const terrain::SampleBox& c, const terrain::BiomeFields& in,
        terrain::BiomeFields* out) const override {
        for (std::int32_t j = c.j0; j < c.j1; ++j)
            for (std::int32_t i = c.i0; i < c.i1; ++i) {
                std::uint8_t m = 0;
                for (std::int32_t b = std::max(0, j - 1); b <= std::min(in.nz - 1, j + 1); ++b)
                    for (std::int32_t a = std::max(0, i - 1); a <= std::min(in.nx - 1, i + 1); ++a) m = std::max(m, in.level[in.at(a, b)]);
                out->level[out->at(i, j)] = m;
            }
    }
};
struct DilateModule : terrain::Module {
    std::uint8_t id() const override { return 11; }
    std::uint8_t version() const override { return 1; }
    terrain::ModuleStage stage() const override { return terrain::ModuleStage::kLevels; }
    std::uint32_t writes() const override { return terrain::kFieldLevel; }
    std::int32_t halo_cells() const override { return 1; }
    std::unique_ptr<terrain::ModuleInstance> decode(const terrain::ModuleContext&, const terrain::ProgramBlock*,
        std::span<const terrain::ProgramBlock* const>, std::string*) const override {
        return std::make_unique<DilateInst>();
    }
};

// Module 12, overlay stage, halo 3: overlay = sum of levels in a 7x7 box
// (reads a field it does not write: lent, not copied) and a no-stamp mark per
// structure block (a structure carries i, j as two u16).
struct SumInst : terrain::ModuleInstance {
    std::vector<std::pair<std::int32_t, std::int32_t>> marks;
    void apply(const terrain::ModuleContext&, const terrain::SampleBox& c, const terrain::BiomeFields& in,
        terrain::BiomeFields* out) const override {
        for (std::int32_t j = c.j0; j < c.j1; ++j)
            for (std::int32_t i = c.i0; i < c.i1; ++i) {
                std::int32_t sum = 0;
                for (std::int32_t b = std::max(0, j - 3); b <= std::min(in.nz - 1, j + 3); ++b)
                    for (std::int32_t a = std::max(0, i - 3); a <= std::min(in.nx - 1, i + 3); ++a) sum += in.level[in.at(a, b)];
                out->overlay_mm[out->at(i, j)] = sum * 10;
            }
        for (const auto& [i, j] : marks)
            if (i >= c.i0 && i < c.i1 && j >= c.j0 && j < c.j1) out->no_stamp[out->at(i, j)] = 1;
    }
};
struct SumModule : terrain::Module {
    std::uint8_t id() const override { return 12; }
    std::uint8_t version() const override { return 1; }
    terrain::ModuleStage stage() const override { return terrain::ModuleStage::kOverlay; }
    std::uint32_t writes() const override { return terrain::kFieldOverlay | terrain::kFieldNoStamp; }
    std::int32_t halo_cells() const override { return 3; }
    std::unique_ptr<terrain::ModuleInstance> decode(const terrain::ModuleContext&, const terrain::ProgramBlock*,
        std::span<const terrain::ProgramBlock* const> structures, std::string* error) const override {
        auto inst = std::make_unique<SumInst>();
        for (const terrain::ProgramBlock* s : structures) {
            if (s->payload.size() != 4) { *error = "mark needs 4 bytes"; return nullptr; }
            inst->marks.push_back({s->payload[0] | s->payload[1] << 8, s->payload[2] | s->payload[3] << 8});
        }
        return inst;
    }
};

terrain::ModuleRegistry test_registry() {
    terrain::ModuleRegistry r;
    require(r.add(std::make_unique<NoiseModule>()));
    require(r.add(std::make_unique<DilateModule>()));
    require(r.add(std::make_unique<SumModule>()));
    require(!r.add(std::make_unique<SumModule>()));   // ids are unique
    return r;
}

terrain::TerrainRecipe test_recipe(const terrain::ModuleRegistry& reg) {
    terrain::TerrainRecipe r;
    r.cells_x = r.cells_z = 1080;   // 324 m: tiles of 400 leave a ragged edge
    r.program.biome = 9;
    r.program.program_hash = reg.hash();
    r.program.ground_seed = 4242;
    r.program.base_level = 3;
    r.program.feature_count = 1;
    // Listed out of order: the scheduler runs by stage, then id.
    r.program.modules.push_back({12, 1, {}});
    r.program.modules.push_back({11, 1, {}});
    r.program.modules.push_back({10, 1, {7}});
    r.program.structures.push_back({12, 1, {10, 0, 20, 0}});
    r.program.structures.push_back({12, 1, {0x10, 0x04, 0x37, 0x04}});   // (1040, 1079)
    return r;
}

bool same(const terrain::BiomeFields& a, const terrain::BiomeFields& b) {
    return a.nx == b.nx && a.nz == b.nz && a.level == b.level && a.overlay_mm == b.overlay_mm && a.cliff_q16 == b.cliff_q16 &&
        a.blocked == b.blocked && a.no_stamp == b.no_stamp && a.riser_free == b.riser_free;
}

void tiling_and_threads_do_not_matter() {
    const terrain::ModuleRegistry reg = test_registry();
    const terrain::TerrainRecipe r = test_recipe(reg);
    std::string error;
    terrain::BiomeFields whole;
    terrain::BuildOptions one{100000, 1};
    if (!terrain::build_ground(r, reg, {}, &whole, &error, one)) std::fprintf(stderr, "%s\n", error.c_str());
    require(terrain::build_ground(r, reg, {}, &whole, &error, one));
    for (const terrain::BuildOptions o : {terrain::BuildOptions{400, 1}, terrain::BuildOptions{400, 8},
             terrain::BuildOptions{40, 8}, terrain::BuildOptions{37, 3}, terrain::BuildOptions{1081, 16}}) {
        terrain::BiomeFields f;
        require(terrain::build_ground(r, reg, {}, &f, &error, o));
        require(same(f, whole));
    }
    // The order really was noise -> dilate -> sum: recompute serially.
    const std::int32_t n = 1081;
    const std::uint64_t seed = terrain::program_rng_seed(4242, 10, 7);
    std::vector<std::uint8_t> lv(static_cast<std::size_t>(n) * n), dl(lv.size());
    for (std::int32_t j = 0; j < n; ++j)
        for (std::int32_t i = 0; i < n; ++i) lv[static_cast<std::size_t>(j) * n + i] = static_cast<std::uint8_t>(3 + cell_hash(i, j, seed) % 4);
    for (std::int32_t j = 0; j < n; ++j)
        for (std::int32_t i = 0; i < n; ++i) {
            std::uint8_t m = 0;
            for (std::int32_t b = std::max(0, j - 1); b <= std::min(n - 1, j + 1); ++b)
                for (std::int32_t a = std::max(0, i - 1); a <= std::min(n - 1, i + 1); ++a) m = std::max(m, lv[static_cast<std::size_t>(b) * n + a]);
            dl[static_cast<std::size_t>(j) * n + i] = m;
        }
    require(whole.level == dl);
    std::int32_t s = 0;
    for (std::int32_t b = 0; b <= 3; ++b)
        for (std::int32_t a = 0; a <= 3; ++a) s += dl[static_cast<std::size_t>(b) * n + a];
    require(whole.overlay_mm[0] == s * 10);
    require(whole.no_stamp[whole.at(10, 20)] == 1 && whole.no_stamp[whole.at(1040, 1079)] == 1);
    std::size_t marks = 0;
    for (std::uint8_t v : whole.no_stamp) marks += v;
    require(marks == 2);
    std::printf("scheduler: identical fields for whole map / tiles 400, 40, 37, 1081 / 1, 3, 8, 16 threads; order noise -> dilate -> sum\n");
}

void rng_seeds_are_hashed() {
    // Different seeds, modules and salts: different streams.
    require(terrain::program_rng_seed(1, 10, 0) != terrain::program_rng_seed(2, 10, 0));
    require(terrain::program_rng_seed(1, 10, 0) != terrain::program_rng_seed(1, 11, 0));
    require(terrain::program_rng_seed(1, 10, 0) != terrain::program_rng_seed(1, 10, 1));
    // Seed k is not seed 1 shifted (the prototype's seed * step bug): no
    // window of seed 4's first 16 draws appears in seed 1's first 64.
    std::vector<std::uint64_t> a, b;
    terrain::ProgramRng r1(terrain::program_rng_seed(1, 10, 0)), r4(terrain::program_rng_seed(4, 10, 0));
    for (int k = 0; k < 64; ++k) a.push_back(r1.next());
    for (int k = 0; k < 16; ++k) b.push_back(r4.next());
    for (int shift = 0; shift + 16 <= 64; ++shift) require(!std::equal(b.begin(), b.end(), a.begin() + shift));
    terrain::ProgramRng r(7);
    for (int k = 0; k < 1000; ++k) {
        const std::int64_t v = r.range(-3, 5);
        require(v >= -3 && v <= 5);
    }
    require(r.range(4, 4) == 4 && r.range(5, 2) == 5);
    std::printf("rng: seeds hashed per (seed, module, salt); seed 4 is no shifted seed 1\n");
}

void refusals() {
    const terrain::ModuleRegistry reg = test_registry();
    std::string error;
    terrain::BiomeFields f;
    terrain::TerrainRecipe r = test_recipe(reg);
    // A build lacking module 11 refuses, naming it.
    terrain::ModuleRegistry partial;
    partial.add(std::make_unique<NoiseModule>());
    partial.add(std::make_unique<SumModule>());
    require(!terrain::build_ground(r, partial, {}, &f, &error) && error.find("module 11") != std::string::npos);
    // No program, a region map of the wrong size, a bad parameter block, two parameter blocks.
    terrain::TerrainRecipe none = r;
    none.program = {};
    require(!terrain::build_ground(none, reg, {}, &f, &error));
    const std::vector<std::uint8_t> small(10, 0);
    require(!terrain::build_ground(r, reg, small, &f, &error) && error.find("region") != std::string::npos);
    terrain::TerrainRecipe bad = r;
    bad.program.modules[2].payload.clear();
    require(!terrain::build_ground(bad, reg, {}, &f, &error) && error.find("one byte") != std::string::npos);
    terrain::TerrainRecipe twice = r;
    twice.program.modules.push_back({10, 1, {9}});
    require(!terrain::build_ground(twice, reg, {}, &f, &error) && error.find("two parameter blocks") != std::string::npos);
    // The built-in registry carries the D5 modules (sand 1, plain steps 3, dunes 4 so far).
    require(terrain::builtin_modules().find(1) != nullptr && terrain::builtin_modules().find(4) != nullptr);
    std::printf("refusals: missing module named, no program, bad region, bad / doubled parameter blocks\n");
}

}  // namespace

int main() {
    tiling_and_threads_do_not_matter();
    rng_seeds_are_hashed();
    refusals();
    std::printf("terrain_biome_test passed\n");
    return 0;
}
