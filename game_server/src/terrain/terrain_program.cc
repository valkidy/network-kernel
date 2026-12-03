#include "game_server/src/terrain/terrain_program.h"

#include <algorithm>

#include "game_server/src/terrain/terrain_types.h"

namespace network_example::game_server::terrain {

std::uint64_t program_hash(std::uint16_t framework_version, std::span<const ModuleVersion> modules) {
    std::vector<ModuleVersion> sorted(modules.begin(), modules.end());
    std::sort(sorted.begin(), sorted.end(), [](const ModuleVersion& a, const ModuleVersion& b) {
        return a.id != b.id ? a.id < b.id : a.version < b.version;
    });
    Fnv64 h;
    h.bytes("NKGP", 4);
    h.u32(framework_version);
    h.u32(static_cast<std::uint32_t>(sorted.size()));
    for (const ModuleVersion& m : sorted) h.u32(static_cast<std::uint32_t>(m.id) << 8 | m.version);
    return h.value();
}

bool validate_program(const GroundProgram& p, std::string* error) {
    auto fail = [&](const std::string& m) { *error = "terrain ground program: " + m; return false; };
    if (!p.active()) return true;
    if (p.feature_count < 1 || p.feature_count > 3) return fail("feature count is not 1-3");
    if (p.zoning != ZoningKind::kLines && p.zoning != ZoningKind::kVoronoi && p.zoning != ZoningKind::kEnclosed)
        return fail("unknown zoning kind");
    if (p.zoning == ZoningKind::kLines && p.lines.size() > kMaxZoningLines) return fail("more than 2 zoning lines");
    if (p.zoning == ZoningKind::kEnclosed) {
        if (p.lines.size() > 1) return fail("more than 1 zoning line with an enclosed zone");
        if (p.enclosed.semi_u_mm <= 0 || p.enclosed.semi_v_mm <= 0) return fail("an enclosed zone without size");
        if (p.enclosed.meander_q16 != 0 && p.enclosed.meander_wl_mm <= 0) return fail("an enclosed zone's meander without wavelength");
    }
    {
        std::uint32_t seen = 0;
        for (int z = 0; z < 3; ++z) {
            if (z >= p.feature_count && p.zone_modules[z] != 0) return fail("modules bound to a zone past the feature count");
            if (p.zone_modules[z] & seen) return fail("a module bound to two zones");
            if (p.feature_ids[z] > 126 && z < p.feature_count) return fail("a feature id over 126");
            seen |= p.zone_modules[z];
        }
    }
    if (p.modules.size() > kMaxProgramModules) return fail("too many module blocks");
    if (p.structures.size() > kMaxProgramStructures) return fail("too many structures");
    for (const auto* list : {&p.modules, &p.structures})
        for (const ProgramBlock& b : *list)
            if (b.payload.size() > kMaxBlockPayload) return fail("a block payload is over 4096 bytes");
    return true;
}

std::uint32_t v2_zone_modules(std::uint8_t feature_id) {
    // Module ids (terrain_biome_modules.h): ridge 2, plain steps 3, dunes 4, rock 6.
    switch (feature_id) {
        case 0: return 1u << 3;
        case 1: return 1u << 4;
        case 2: return 1u << 6;
        case 3: return 1u << 2;
        default: return 0u;
    }
}

void bind_v2_zone_modules(GroundProgram* p) {
    for (int z = 0; z < 3; ++z) p->zone_modules[z] = z < p->feature_count ? v2_zone_modules(p->feature_ids[z]) : 0u;
}

bool zone_modules_are_v2(const GroundProgram& p) {
    for (int z = 0; z < 3; ++z)
        if (p.zone_modules[z] != (z < p.feature_count ? v2_zone_modules(p.feature_ids[z]) : 0u)) return false;
    return true;
}

int zone_of_module(const GroundProgram& p, std::uint8_t module_id) {
    if (module_id >= 32) return -1;
    for (int z = 0; z < p.feature_count && z < 3; ++z)
        if ((p.zone_modules[z] >> module_id) & 1u) return z;
    return -1;
}

bool check_program(const GroundProgram& p, std::span<const ModuleVersion> supported, std::string* error) {
    if (!p.active()) return true;
    if (p.framework_version != kFrameworkVersion) {
        *error = "terrain ground program framework version " + std::to_string(p.framework_version) + ", this build " +
            std::to_string(kFrameworkVersion);
        return false;
    }
    if (p.program_hash == program_hash(kFrameworkVersion, supported)) return true;
    auto has = [&](const ProgramBlock& b) {
        return std::any_of(supported.begin(), supported.end(),
            [&](const ModuleVersion& m) { return m.id == b.id && m.version == b.version; });
    };
    for (const auto* list : {&p.modules, &p.structures})
        for (const ProgramBlock& b : *list)
            if (!has(b)) {
                *error = "terrain ground program needs module " + std::to_string(b.id) + " version " +
                    std::to_string(b.version) + ", which this build does not have";
                return false;
            }
    *error = "terrain ground program was made by a build with a different module set (program hash differs)";
    return false;
}

}  // namespace network_example::game_server::terrain
