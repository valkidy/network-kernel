// The biome framework's skeleton (docs/BIOME_FRAMEWORK_SPEC.md §5, §10; D2):
// the shared output fields, the module interface and registry, hashed RNG
// seeding, and the tile + halo scheduler that runs a recipe's ground program
// into fields, identically on every client and with any tiling or thread
// count. Zoning (D3), compose hooks (D4) and the actual modules (D5) build on
// this; nothing in production calls it yet.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_compose.h"
#include "game_server/src/terrain/terrain_program.h"

namespace network_example::game_server::terrain {

// The six per-sample outputs on the 0.3 m grid (spec §5.1).
struct BiomeFields {
    std::int32_t nx = 0, nz = 0;
    std::vector<std::uint8_t> level;          // terrace level
    std::vector<std::int32_t> overlay_mm;     // continuous height added after the terrace
    std::vector<std::uint16_t> cliff_q16;     // per-sample cliff share
    std::vector<std::uint8_t> blocked;        // 1: no navmesh (server only)
    std::vector<std::uint8_t> no_stamp;       // 1: layout places no stamp (server only)
    std::vector<std::uint8_t> riser_free;     // 1: risers here never turn cliff for being tight
    std::vector<std::uint8_t> zone;           // zone index per sample (build_biome_fields; layout's stamp filter)

    void reset(std::int32_t nx, std::int32_t nz, std::uint8_t base_level);
    std::size_t at(std::int32_t i, std::int32_t j) const {
        return static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i);
    }
};

// Which fields a module writes: the scheduler snapshots these before a module
// that reads neighbours (halo > 0), so tiles never see each other's writes.
enum FieldMask : std::uint32_t {
    kFieldLevel = 1u << 0,
    kFieldOverlay = 1u << 1,
    kFieldCliff = 1u << 2,
    kFieldBlocked = 1u << 3,
    kFieldNoStamp = 1u << 4,
    kFieldRiserFree = 1u << 5,
};

// S3 stages, run in this order; within a stage, modules run in id order.
enum class ModuleStage : std::uint8_t { kLevels = 0, kStructures = 1, kOverlay = 2 };

// A rectangle of samples, [i0, i1) x [j0, j1).
struct SampleBox {
    std::int32_t i0 = 0, j0 = 0, i1 = 0, j1 = 0;
};

// SplitMix64 whose seed always went through a hash (spec §1.4): never
// seed * constant, which made seed k the stream of seed 1 shifted.
class ProgramRng {
public:
    explicit ProgramRng(std::uint64_t seed) : s_(seed) {}
    std::uint64_t next();
    std::int64_t range(std::int64_t lo, std::int64_t hi);   // inclusive
private:
    std::uint64_t s_;
};

// hash(ground_seed, module id, salt) -- the only way modules seed RNG.
std::uint64_t program_rng_seed(std::int32_t ground_seed, std::uint8_t module_id, std::uint32_t salt);

struct ModuleContext {
    const TerrainRecipe& recipe;
    const GroundProgram& program;
    std::int32_t nx = 0, nz = 0;
    std::int64_t edge_x_mm = 0, edge_z_mm = 0;
    std::span<const std::uint8_t> region;      // feature index per sample (D3); empty = one zone
    std::uint64_t rng_seed(std::uint8_t module_id, std::uint32_t salt) const {
        return program_rng_seed(program.ground_seed, module_id, salt);
    }
};

// One module's decoded parameters and structures for one recipe.
class ModuleInstance {
public:
    virtual ~ModuleInstance() = default;
    // Writes `core` of `out`. Neighbour reads (within halo_cells of core) come
    // from `in`, which is `out` itself when halo_cells is 0 and a snapshot of
    // the written fields otherwise. Must not write outside `core`.
    virtual void apply(const ModuleContext& ctx, const SampleBox& core, const BiomeFields& in, BiomeFields* out) const = 0;
};

class Module {
public:
    virtual ~Module() = default;
    virtual std::uint8_t id() const = 0;
    virtual std::uint8_t version() const = 0;
    virtual ModuleStage stage() const = 0;
    virtual std::uint32_t writes() const = 0;         // FieldMask bits
    virtual std::int32_t halo_cells() const = 0;      // neighbourhood read, in samples
    // params: this module's parameter block (null when the program has
    // none); structures: its structure blocks, in program order.
    virtual std::unique_ptr<ModuleInstance> decode(const ModuleContext& ctx, const ProgramBlock* params,
        std::span<const ProgramBlock* const> structures, std::string* error) const = 0;
};

class ModuleRegistry {
public:
    // False (and nothing added) if the id is already taken.
    bool add(std::unique_ptr<Module> module);
    const Module* find(std::uint8_t id) const;
    std::vector<ModuleVersion> supported() const;
    std::uint64_t hash() const { return program_hash(kFrameworkVersion, supported()); }

private:
    std::vector<std::unique_ptr<Module>> modules_;
};

// The modules this build carries (terrain_biome_modules.h).
const ModuleRegistry& builtin_modules();

struct BuildOptions {
    std::int32_t tile_cells = 400;   // 120 m; a multiple of the 12 m grid
    std::int32_t threads = 0;        // 0: hardware concurrency, capped at 16
};

// Runs recipe.program into *out: checks the program against the registry,
// fills the base level, decodes each module (by id, from its parameter and
// structure blocks) and runs them by stage then id, each over tiles in
// parallel. region: feature index per sample (D3); empty = one zone.
bool build_ground(const TerrainRecipe& recipe, const ModuleRegistry& registry, std::span<const std::uint8_t> region,
    BiomeFields* out, std::string* error, const BuildOptions& options = {});

}  // namespace network_example::game_server::terrain
