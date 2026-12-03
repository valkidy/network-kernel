// The ground program of a terrain recipe (docs/BIOME_FRAMEWORK_SPEC.md §6):
// how a biome builds the ground, instead of a painted ground map. biome 0 =
// no program: the recipe is NKTR v1 and composes from ground_map as before.
//
// D1 holds the container only -- what the server rolled, carried byte for
// byte to every client: zoning (lines or Voronoi), and per module and per
// structure an id, a version and an opaque payload the module decodes (D2+).
// program_hash names the framework version and the module set the server was
// built with; a client whose set differs refuses the recipe and names the
// module it lacks, instead of composing another map.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace network_example::game_server::terrain {

inline constexpr std::uint16_t kFrameworkVersion = 1;

// kEnclosed (giantwood canopy plan §19.1, impl plan K2): a closed meandering
// curve; zone 0 inside it, the outside zone 1, or split by one line into
// zones 1 and 2.
enum class ZoningKind : std::uint8_t { kLines = 0, kVoronoi = 1, kEnclosed = 2 };

// One dividing line (spec §3.2), in the map's centred frame: direction as a
// Q16 unit vector, offset across it, bend (Q16 of u^2 / half edge), meander.
struct ZoningLine {
    std::int32_t cos_q16 = 65536;
    std::int32_t sin_q16 = 0;
    std::int32_t off_mm = 0;
    std::int32_t bend_q16 = 0;
    std::int32_t meander_mm = 0;
    std::int32_t meander_wl_mm = 0;
};

// A meandering ellipse in the map's centred frame: inside where
// (u / semi_u)^2 + (v / semi_v)^2 - 1 + meander < 0, u along (cos, sin) from
// the centre. Meander: gradient noise of amplitude meander_q16 (in units of
// the ellipse equation) at meander_wl_mm, plus 3/5 of it at 3/7 the
// wavelength -- the prototype's two sine terms (0.10 and 0.06).
struct EnclosedZoning {
    std::int32_t centre_x_mm = 0;
    std::int32_t centre_z_mm = 0;
    std::int32_t cos_q16 = 65536;
    std::int32_t sin_q16 = 0;
    std::int32_t semi_u_mm = 0;
    std::int32_t semi_v_mm = 0;
    std::int32_t meander_q16 = 0;
    std::int32_t meander_wl_mm = 0;
};

struct VoronoiZoning {
    std::int32_t region_mm = 0;
    std::int32_t warp_mm = 0;
    std::uint16_t sites = 0;
};

// A module's parameters, or one structure (an outcrop, a canyon): the module
// with this id decodes the payload.
struct ProgramBlock {
    std::uint8_t id = 0;
    std::uint8_t version = 0;
    std::vector<std::uint8_t> payload;
};

inline constexpr std::size_t kMaxZoningLines = 2;
inline constexpr std::size_t kMaxProgramModules = 32;
inline constexpr std::size_t kMaxProgramStructures = 4096;
inline constexpr std::size_t kMaxBlockPayload = 4096;

struct GroundProgram {
    std::uint16_t biome = 0;                         // 0 = none (painted ground_map, NKTR v1)
    std::uint16_t framework_version = kFrameworkVersion;
    std::uint64_t program_hash = 0;
    std::int32_t ground_seed = 0;                    // apart from the layout seed: the ground tier re-rolls it
    std::uint8_t base_level = 0;
    ZoningKind zoning = ZoningKind::kLines;
    std::uint8_t feature_count = 0;                  // 1-3
    std::uint8_t feature_ids[3] = {0, 0, 0};         // in zone order
    std::uint8_t spawn_feature = 0;
    std::uint16_t share_q16[3] = {0, 0, 0};          // for the record and measurement
    std::int32_t blend_mm = 0;
    std::vector<ZoningLine> lines;                   // zoning kLines: 0-2; kEnclosed: 0-1 (splits the outside)
    VoronoiZoning voronoi;                           // zoning kVoronoi
    EnclosedZoning enclosed;                         // zoning kEnclosed
    std::vector<ProgramBlock> modules;
    std::vector<ProgramBlock> structures;

    bool active() const { return biome != 0; }
};

struct ModuleVersion {
    std::uint8_t id = 0;
    std::uint8_t version = 0;
};

// FNV-1a over the framework version and the (id, version) pairs sorted by id.
std::uint64_t program_hash(std::uint16_t framework_version, std::span<const ModuleVersion> modules);

// Whether a build carrying `supported` can run this program: same framework
// version, same program_hash, and (when the hashes differ) which module or
// structure block it cannot read, by id and version.
bool check_program(const GroundProgram& program, std::span<const ModuleVersion> supported, std::string* error);

// The program's own consistency (counts, zoning kind, sizes), as the parser
// and the writer require it.
bool validate_program(const GroundProgram& program, std::string* error);

}  // namespace network_example::game_server::terrain
