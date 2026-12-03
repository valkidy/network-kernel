// NKTR v2 (docs/BIOME_FRAMEWORK_SPEC.md §6, D1): a recipe without a ground
// program is still written as v1 byte for byte; one with a program round-trips
// as v2; damaged or unsupported programs are refused, naming the module a
// client lacks; compose refuses a program until modules exist (D2+).

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_compose.h"
#include "game_server/src/terrain/terrain_program.h"
#include "game_server/src/terrain/terrain_recipe.h"

namespace {

namespace terrain = network_example::game_server::terrain;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "terrain_recipe_v2_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

terrain::StoredRecipe base_recipe() {
    terrain::StoredRecipe s;
    s.library_hash = 0x1122334455667788ull;
    s.heights_hash = 0x99aabbccddeeff00ull;
    terrain::TerrainRecipe& r = s.recipe;
    r.seed = 1234;
    r.cells_x = r.cells_z = 2160;
    r.ground_map = 0;
    r.ground_orientation = 5;
    r.terrace.levels = 19;
    r.placements.push_back({3, 400, 520, 1350, 8000, 1, true});
    r.placements.push_back({1, 1200, 80, 1500, 4000, 3, false});
    return s;
}

const terrain::ModuleVersion kSupported[] = {{1, 1}, {2, 1}, {3, 1}};

terrain::GroundProgram desert_program() {
    terrain::GroundProgram p;
    p.biome = 1;
    p.program_hash = terrain::program_hash(terrain::kFrameworkVersion, kSupported);
    p.ground_seed = -77;
    p.base_level = 3;
    p.feature_count = 3;
    p.feature_ids[0] = 0; p.feature_ids[1] = 1; p.feature_ids[2] = 2;
    p.spawn_feature = 0;
    terrain::bind_v2_zone_modules(&p);
    p.share_q16[0] = 21845; p.share_q16[1] = 21845; p.share_q16[2] = 21846;
    p.blend_mm = 40000;
    p.lines.push_back({60547, 25080, -45000, -13107, 32000, 210000});
    p.lines.push_back({-25080, 60547, 30000, 6553, 20000, 160000});
    p.modules.push_back({1, 1, {1, 2, 3, 4}});
    p.modules.push_back({2, 1, std::vector<std::uint8_t>(40, 0xab)});
    p.modules.push_back({3, 1, {}});
    for (int k = 0; k < 5; ++k) p.structures.push_back({3, 1, std::vector<std::uint8_t>(20, static_cast<std::uint8_t>(k))});
    return p;
}

bool same_program(const terrain::GroundProgram& a, const terrain::GroundProgram& b) {
    auto same_blocks = [](const std::vector<terrain::ProgramBlock>& x, const std::vector<terrain::ProgramBlock>& y) {
        if (x.size() != y.size()) return false;
        for (std::size_t k = 0; k < x.size(); ++k)
            if (x[k].id != y[k].id || x[k].version != y[k].version || x[k].payload != y[k].payload) return false;
        return true;
    };
    if (a.lines.size() != b.lines.size()) return false;
    for (std::size_t k = 0; k < a.lines.size(); ++k)
        if (std::memcmp(&a.lines[k], &b.lines[k], sizeof(terrain::ZoningLine)) != 0) return false;
    return a.biome == b.biome && a.framework_version == b.framework_version && a.program_hash == b.program_hash &&
        a.ground_seed == b.ground_seed && a.base_level == b.base_level && a.zoning == b.zoning &&
        a.feature_count == b.feature_count && std::memcmp(a.feature_ids, b.feature_ids, 3) == 0 &&
        a.spawn_feature == b.spawn_feature && std::memcmp(a.zone_modules, b.zone_modules, sizeof(a.zone_modules)) == 0 &&
        std::memcmp(a.share_q16, b.share_q16, sizeof(a.share_q16)) == 0 &&
        a.blend_mm == b.blend_mm && a.voronoi.region_mm == b.voronoi.region_mm &&
        a.voronoi.warp_mm == b.voronoi.warp_mm && a.voronoi.sites == b.voronoi.sites &&
        same_blocks(a.modules, b.modules) && same_blocks(a.structures, b.structures);
}

// No program: exactly the v1 layout (header 8, hashes 16, fixed fields 68,
// count 4, 24 a placement), version 1 -- the bytes cooked recipes and the C#
// mirror already read.
void v1_unchanged() {
    const terrain::StoredRecipe s = base_recipe();
    const std::vector<std::uint8_t> bytes = terrain::write_recipe(s);
    require(bytes.size() == 8 + 16 + 68 + 4 + 24 * s.recipe.placements.size());
    require(bytes[4] == 1 && bytes[5] == 0);
    terrain::StoredRecipe back;
    std::string error;
    require(terrain::parse_recipe(bytes, &back, &error));
    require(!back.recipe.program.active());
    require(terrain::write_recipe(back) == bytes);
    std::printf("v1: %zu bytes, unchanged layout, round trip identical\n", bytes.size());
}

void v2_round_trip() {
    terrain::StoredRecipe s = base_recipe();
    s.recipe.program = desert_program();
    const std::vector<std::uint8_t> bytes = terrain::write_recipe(s);
    require(bytes[4] == 2 && bytes[5] == 0);
    terrain::StoredRecipe back;
    std::string error;
    if (!terrain::parse_recipe(bytes, &back, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(terrain::parse_recipe(bytes, &back, &error));
    require(same_program(back.recipe.program, s.recipe.program));
    require(back.recipe.placements.size() == 2 && back.recipe.placements[0].mirror && back.recipe.placements[1].turns == 3);
    require(back.recipe.ground_orientation == 5 && back.library_hash == s.library_hash && back.heights_hash == s.heights_hash);
    require(terrain::write_recipe(back) == bytes);
    // Voronoi zoning carries its own block instead of lines.
    terrain::StoredRecipe vs = base_recipe();
    vs.recipe.program = desert_program();
    vs.recipe.program.zoning = terrain::ZoningKind::kVoronoi;
    vs.recipe.program.lines.clear();
    vs.recipe.program.voronoi = {140000, 49000, 21};
    terrain::StoredRecipe vback;
    require(terrain::parse_recipe(terrain::write_recipe(vs), &vback, &error));
    require(same_program(vback.recipe.program, vs.recipe.program));
    // Enclosed zoning (kind 2): its block, then the one line splitting the outside.
    terrain::StoredRecipe es = base_recipe();
    es.recipe.program = desert_program();
    es.recipe.program.zoning = terrain::ZoningKind::kEnclosed;
    es.recipe.program.lines.resize(1);
    es.recipe.program.enclosed = {-21000, 13500, 46341, 46341, 168000, 121000, 7864, 57000};
    const std::vector<std::uint8_t> ebytes = terrain::write_recipe(es);
    terrain::StoredRecipe eback;
    require(terrain::parse_recipe(ebytes, &eback, &error));
    require(same_program(eback.recipe.program, es.recipe.program));
    require(std::memcmp(&eback.recipe.program.enclosed, &es.recipe.program.enclosed, sizeof(terrain::EnclosedZoning)) == 0);
    require(terrain::write_recipe(eback) == ebytes);
    // The zoning byte sits at 109 (header 8, hashes 16, fixed 68, then biome,
    // framework, program hash, ground seed, base level); kind 3 is refused.
    require(ebytes[109] == 2);
    std::vector<std::uint8_t> unknown = ebytes;
    unknown[109] = 3;
    require(!terrain::parse_recipe(unknown, &eback, &error) && error.find("zoning kind") != std::string::npos);
    // Two lines with an enclosed zone are refused.
    terrain::StoredRecipe two_lines = es;
    two_lines.recipe.program.lines.resize(2);
    require(!terrain::parse_recipe(terrain::write_recipe(two_lines), &eback, &error));
    std::printf("v2: %zu bytes (program %zu), round trip identical, Voronoi and enclosed too\n", bytes.size(),
        bytes.size() - terrain::write_recipe(base_recipe()).size());
}

// v3 (biome T2): a zone binding other than v2's fixed one -- a catalog
// feature id the fixed table does not know, binding plain steps -- adds the
// three masks after blend_mm; the fixed binding stays v2 byte for byte.
void v3_zone_modules() {
    terrain::StoredRecipe s = base_recipe();
    s.recipe.program = desert_program();
    const std::vector<std::uint8_t> v2 = terrain::write_recipe(s);
    require(v2[4] == 2 && terrain::zone_modules_are_v2(s.recipe.program));
    s.recipe.program.feature_ids[0] = 40;                 // e.g. a "meadow" feature
    s.recipe.program.spawn_feature = 40;
    s.recipe.program.zone_modules[0] = 1u << 3;           // plain steps, as plain had
    require(!terrain::zone_modules_are_v2(s.recipe.program));
    const std::vector<std::uint8_t> bytes = terrain::write_recipe(s);
    require(bytes[4] == 3 && bytes.size() == v2.size() + 12);
    terrain::StoredRecipe back;
    std::string error;
    require(terrain::parse_recipe(bytes, &back, &error));
    require(same_program(back.recipe.program, s.recipe.program));
    require(terrain::zone_of_module(back.recipe.program, 3) == 0 && terrain::zone_of_module(back.recipe.program, 4) == 1 &&
            terrain::zone_of_module(back.recipe.program, 6) == 2 && terrain::zone_of_module(back.recipe.program, 2) == -1);
    require(terrain::write_recipe(back) == bytes);
    // A module bound to two zones, or a feature id of 127, is refused.
    terrain::StoredRecipe twice = s;
    twice.recipe.program.zone_modules[1] |= 1u << 3;
    require(!terrain::parse_recipe(terrain::write_recipe(twice), &back, &error) && error.find("two zones") != std::string::npos);
    terrain::StoredRecipe none = s;
    none.recipe.program.feature_ids[1] = 127;
    require(!terrain::parse_recipe(terrain::write_recipe(none), &back, &error) && error.find("over 126") != std::string::npos);
    // v2 bytes read back with the fixed binding.
    require(terrain::parse_recipe(v2, &back, &error) && terrain::zone_modules_are_v2(back.recipe.program) &&
            back.recipe.program.zone_modules[1] == (1u << 4));
    std::printf("v3: zone binding round trip identical (+12 bytes), fixed binding stays v2, bad bindings refused\n");
}

void damaged_refused() {
    terrain::StoredRecipe s = base_recipe();
    s.recipe.program = desert_program();
    const std::vector<std::uint8_t> bytes = terrain::write_recipe(s);
    terrain::StoredRecipe back;
    std::string error;
    // Every truncation is refused, never read as something shorter.
    for (std::size_t n = 0; n < bytes.size(); ++n) {
        const std::vector<std::uint8_t> cut(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(n));
        require(!terrain::parse_recipe(cut, &back, &error));
    }
    // Trailing bytes too.
    std::vector<std::uint8_t> longer = bytes;
    longer.push_back(0);
    require(!terrain::parse_recipe(longer, &back, &error));
    // Version 4, biome 0 in a v2 recipe, a zoning kind past Voronoi, four features, three lines.
    const std::size_t prog = 8 + 16 + 68;   // the program starts where v1 has its placement count
    auto mutated = [&](std::size_t at, std::uint8_t v) { std::vector<std::uint8_t> m = bytes; m[at] = v; return m; };
    require(!terrain::parse_recipe(mutated(4, 4), &back, &error));
    {
        std::vector<std::uint8_t> m = bytes;
        m[prog] = 0; m[prog + 1] = 0;
        require(!terrain::parse_recipe(m, &back, &error) && error.find("biome 0") != std::string::npos);
    }
    require(!terrain::parse_recipe(mutated(prog + 17, 2), &back, &error) && error.find("zoning") != std::string::npos);
    require(!terrain::parse_recipe(mutated(prog + 18, 4), &back, &error) && error.find("feature count") != std::string::npos);
    require(!terrain::parse_recipe(mutated(prog + 36, 3), &back, &error));
    std::printf("damaged v2: every truncation, trailing bytes, bad version / biome / zoning / features / lines refused\n");
}

void support_checked() {
    const terrain::GroundProgram p = desert_program();
    std::string error;
    require(terrain::check_program(p, kSupported, &error));
    // A client without module 2 is told which one.
    const terrain::ModuleVersion lacking[] = {{1, 1}, {3, 1}};
    require(!terrain::check_program(p, lacking, &error) && error.find("module 2 version 1") != std::string::npos);
    // A client with a newer module 3 cannot read version 1 blocks.
    const terrain::ModuleVersion newer[] = {{1, 1}, {2, 1}, {3, 2}};
    require(!terrain::check_program(p, newer, &error) && error.find("module 3 version 1") != std::string::npos);
    // Same blocks, extra module on the client: the hash still tells them apart.
    const terrain::ModuleVersion extra[] = {{1, 1}, {2, 1}, {3, 1}, {9, 1}};
    require(!terrain::check_program(p, extra, &error) && error.find("module set") != std::string::npos);
    terrain::GroundProgram future = p;
    future.framework_version = terrain::kFrameworkVersion + 1;
    require(!terrain::check_program(future, kSupported, &error) && error.find("framework version") != std::string::npos);
    // The hash ignores the order modules are listed in.
    const terrain::ModuleVersion shuffled[] = {{3, 1}, {1, 1}, {2, 1}};
    require(terrain::program_hash(terrain::kFrameworkVersion, shuffled) == p.program_hash);
    // No program: nothing to check.
    require(terrain::check_program(terrain::GroundProgram{}, lacking, &error));
    std::printf("support: missing / older / extra module and framework version refused, by name\n");
}

void compose_refuses_program() {
    terrain::TerrainRecipe r = base_recipe().recipe;
    r.placements.clear();
    r.program = desert_program();
    terrain::TerrainLibrary lib;
    std::string error;
    // D4: compose builds the program with this build's modules; this test
    // program names a module set no build has, so it refuses, naming one.
    terrain::HeightGrid h;
    require(!terrain::compose(r, lib, &h, &error) && error.find("module") != std::string::npos);
    std::printf("compose: a program needing modules this build lacks is refused (%s)\n", error.c_str());
}

}  // namespace

int main() {
    v1_unchanged();
    v2_round_trip();
    v3_zone_modules();
    damaged_refused();
    support_checked();
    compose_refuses_program();
    std::printf("terrain_recipe_v2_test passed\n");
    return 0;
}
