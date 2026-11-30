#include "game_server/src/terrain/terrain_biome.h"

#include "game_server/src/terrain/terrain_biome_modules.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <thread>

namespace network_example::game_server::terrain {
namespace {

std::uint64_t mix64(std::uint64_t z) {
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

template <class Fn>
void parallel_for(std::int32_t n, std::int32_t threads, Fn fn) {
    if (n <= 0) return;
    const std::int32_t t = std::max(1, std::min(n, threads));
    if (t == 1) {
        for (std::int32_t k = 0; k < n; ++k) fn(k);
        return;
    }
    std::atomic<std::int32_t> next{0};
    auto work = [&]() {
        for (std::int32_t k = next++; k < n; k = next++) fn(k);
    };
    std::vector<std::thread> pool;
    for (std::int32_t k = 1; k < t; ++k) pool.emplace_back(work);
    work();
    for (std::thread& th : pool) th.join();
}

// Swap a field between two BiomeFields: the snapshot lends the fields a
// module does not write instead of copying them.
template <class F>
void swap_field(BiomeFields* a, BiomeFields* b, F BiomeFields::*f) {
    std::swap(a->*f, b->*f);
}

void lend_or_copy(std::uint32_t writes, BiomeFields* out, BiomeFields* snap, bool lend) {
    auto one = [&](std::uint32_t bit, auto f) {
        if (writes & bit) {
            if (lend) snap->*f = out->*f;     // copy: the module reads the before-state
        } else {
            swap_field(out, snap, f);          // lend (and return, on the second call)
        }
    };
    one(kFieldLevel, &BiomeFields::level);
    one(kFieldOverlay, &BiomeFields::overlay_mm);
    one(kFieldCliff, &BiomeFields::cliff_q16);
    one(kFieldBlocked, &BiomeFields::blocked);
    one(kFieldNoStamp, &BiomeFields::no_stamp);
    one(kFieldRiserFree, &BiomeFields::riser_free);
}

}  // namespace

void BiomeFields::reset(std::int32_t x, std::int32_t z, std::uint8_t base_level) {
    nx = x;
    nz = z;
    const std::size_t n = static_cast<std::size_t>(x) * static_cast<std::size_t>(z);
    level.assign(n, base_level);
    overlay_mm.assign(n, 0);
    cliff_q16.assign(n, 0);
    blocked.assign(n, 0);
    no_stamp.assign(n, 0);
    riser_free.assign(n, 0);
}

std::uint64_t ProgramRng::next() {
    std::uint64_t z = (s_ += 0x9e3779b97f4a7c15ull);
    return mix64(z);
}

std::int64_t ProgramRng::range(std::int64_t lo, std::int64_t hi) {
    if (hi <= lo) return lo;
    return lo + static_cast<std::int64_t>(next() % static_cast<std::uint64_t>(hi - lo + 1));
}

std::uint64_t program_rng_seed(std::int32_t ground_seed, std::uint8_t module_id, std::uint32_t salt) {
    std::uint64_t h = mix64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(ground_seed)) + 0x9e3779b97f4a7c15ull);
    h = mix64(h ^ (static_cast<std::uint64_t>(module_id) << 32 | salt));
    return h;
}

bool ModuleRegistry::add(std::unique_ptr<Module> module) {
    if (module == nullptr || find(module->id()) != nullptr) return false;
    modules_.push_back(std::move(module));
    return true;
}

const Module* ModuleRegistry::find(std::uint8_t id) const {
    for (const auto& m : modules_)
        if (m->id() == id) return m.get();
    return nullptr;
}

std::vector<ModuleVersion> ModuleRegistry::supported() const {
    std::vector<ModuleVersion> v;
    for (const auto& m : modules_) v.push_back({m->id(), m->version()});
    return v;
}

const ModuleRegistry& builtin_modules() {
    static const ModuleRegistry registry = [] {
        ModuleRegistry r;
        register_biome_modules(&r);
        return r;
    }();
    return registry;
}

bool build_ground(const TerrainRecipe& recipe, const ModuleRegistry& registry, std::span<const std::uint8_t> region,
    BiomeFields* out, std::string* error, const BuildOptions& options) {
    const GroundProgram& program = recipe.program;
    if (!program.active()) {
        *error = "terrain recipe has no ground program";
        return false;
    }
    if (!validate_program(program, error)) return false;
    if (!check_program(program, registry.supported(), error)) return false;
    const std::int32_t nx = recipe.cells_x + 1, nz = recipe.cells_z + 1;
    if (recipe.cells_x <= 0 || recipe.cells_z <= 0) {
        *error = "terrain recipe has no map size";
        return false;
    }
    if (!region.empty() && region.size() != static_cast<std::size_t>(nx) * static_cast<std::size_t>(nz)) {
        *error = "zoning region map does not match the recipe";
        return false;
    }
    if (options.tile_cells <= 0) {
        *error = "tile size must be positive";
        return false;
    }
    const ModuleContext ctx{recipe, program, nx, nz, static_cast<std::int64_t>(recipe.cells_x) * kCellMm,
        static_cast<std::int64_t>(recipe.cells_z) * kCellMm, region};

    // Blocks by module id: at most one parameter block each, any structures.
    struct Use { const ProgramBlock* params = nullptr; std::vector<const ProgramBlock*> structures; };
    std::map<std::uint8_t, Use> uses;
    for (const ProgramBlock& b : program.modules) {
        if (uses[b.id].params != nullptr) {
            *error = "terrain ground program has two parameter blocks for module " + std::to_string(b.id);
            return false;
        }
        uses[b.id].params = &b;
    }
    for (const ProgramBlock& b : program.structures) uses[b.id].structures.push_back(&b);
    struct Run { ModuleStage stage; std::uint8_t id; std::uint32_t writes; std::int32_t halo; std::unique_ptr<ModuleInstance> inst; };
    std::vector<Run> runs;
    for (const auto& [id, use] : uses) {
        const Module* m = registry.find(id);
        if (m == nullptr) {
            *error = "terrain ground program uses module " + std::to_string(id) + ", which this build does not have";
            return false;
        }
        std::unique_ptr<ModuleInstance> inst = m->decode(ctx, use.params, use.structures, error);
        if (inst == nullptr) return false;
        runs.push_back({m->stage(), id, m->writes(), std::max(0, m->halo_cells()), std::move(inst)});
    }
    std::stable_sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) {
        return a.stage != b.stage ? a.stage < b.stage : a.id < b.id;
    });

    out->reset(nx, nz, program.base_level);
    const std::int32_t threads = options.threads > 0
        ? options.threads
        : static_cast<std::int32_t>(std::min(16u, std::max(1u, std::thread::hardware_concurrency())));
    const std::int32_t tx = (nx + options.tile_cells - 1) / options.tile_cells;
    const std::int32_t tz = (nz + options.tile_cells - 1) / options.tile_cells;
    for (const Run& r : runs) {
        BiomeFields snap;
        const bool halo = r.halo > 0;
        if (halo) {
            snap.nx = nx;
            snap.nz = nz;
            lend_or_copy(r.writes, out, &snap, true);
        }
        const BiomeFields& in = halo ? snap : *out;
        parallel_for(tx * tz, threads, [&](std::int32_t k) {
            const std::int32_t a = k % tx, b = k / tx;
            const SampleBox core{a * options.tile_cells, b * options.tile_cells,
                std::min(nx, (a + 1) * options.tile_cells), std::min(nz, (b + 1) * options.tile_cells)};
            r.inst->apply(ctx, core, in, out);
        });
        if (halo) lend_or_copy(r.writes, out, &snap, false);   // give the lent fields back
    }
    return true;
}

}  // namespace network_example::game_server::terrain
