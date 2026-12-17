#include "game_server/src/terrain/terrain_recipe.h"

#include <cstring>

namespace network_example::game_server::terrain {
namespace {

class Writer {
public:
    std::vector<std::uint8_t> bytes;
    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u16(std::uint16_t v) { for (int k = 0; k < 2; ++k) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * k))); }
    void u32(std::uint32_t v) { for (int k = 0; k < 4; ++k) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * k))); }
    void u64(std::uint64_t v) { for (int k = 0; k < 8; ++k) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * k))); }
    void i32(std::int32_t v) { u32(static_cast<std::uint32_t>(v)); }
    void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }
};

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> b) : b_(b) {}
    bool ok() const { return ok_; }
    bool done() const { return p_ == b_.size(); }
    std::uint64_t get(int n) {
        if (p_ + static_cast<std::size_t>(n) > b_.size()) { ok_ = false; return 0; }
        std::uint64_t v = 0;
        for (int k = 0; k < n; ++k) v |= static_cast<std::uint64_t>(b_[p_++]) << (8 * k);
        return v;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(get(1)); }
    std::uint16_t u16() { return static_cast<std::uint16_t>(get(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(get(4)); }
    std::uint64_t u64() { return get(8); }
    std::int32_t i32() { return static_cast<std::int32_t>(u32()); }
    std::int64_t i64() { return static_cast<std::int64_t>(u64()); }

private:
    std::span<const std::uint8_t> b_;
    std::size_t p_ = 0;
    bool ok_ = true;
};

constexpr std::uint32_t kMaxPlacements = 1u << 16;

}  // namespace

std::uint64_t terrain_library_hash(const TerrainLibrary& lib) {
    Fnv64 h;
    h.bytes("NKTL", 4);
    h.u32(static_cast<std::uint32_t>(lib.stamps.size()));
    for (const StampAsset& s : lib.stamps) {
        h.u32(static_cast<std::uint32_t>(s.name.size()));
        h.bytes(s.name.data(), s.name.size());
        h.u32(static_cast<std::uint32_t>(s.cells_x));
        h.u32(static_cast<std::uint32_t>(s.cells_z));
        for (const std::int16_t v : s.cm) h.i16(v);
        // Only stamps that carry them hash these, so a library without holes
        // or meshes keeps the hash its cooked recipes recorded.
        if (s.has_holes()) {
            h.bytes("hole", 4);
            h.bytes(s.hole.data(), s.hole.size());
        }
        if (!s.mesh.empty()) {
            h.bytes("mesh", 4);
            h.u32(static_cast<std::uint32_t>(s.mesh.vertices_mm.size()));
            for (const std::int32_t v : s.mesh.vertices_mm) h.u32(static_cast<std::uint32_t>(v));
            h.u32(static_cast<std::uint32_t>(s.mesh.indices.size()));
            for (const std::uint32_t i : s.mesh.indices) h.u32(i);
        }
    }
    h.u32(static_cast<std::uint32_t>(lib.ground_maps.size()));
    for (const GroundMapAsset& g : lib.ground_maps) {
        h.u32(static_cast<std::uint32_t>(g.name.size()));
        h.bytes(g.name.data(), g.name.size());
        h.u32(static_cast<std::uint32_t>(g.samples_x));
        h.u32(static_cast<std::uint32_t>(g.samples_z));
        for (const std::uint16_t v : g.gray) h.i16(static_cast<std::int16_t>(v));
        h.u32(static_cast<std::uint32_t>(g.level_count));
        h.bytes(g.levels.data(), g.levels.size());
    }
    return h.value();
}

namespace {

void write_blocks_body(Writer& w, const ProgramBlock& b) {
    w.u8(b.id);
    w.u8(b.version);
    w.u16(static_cast<std::uint16_t>(b.payload.size()));
    w.bytes.insert(w.bytes.end(), b.payload.begin(), b.payload.end());
}

void write_program(Writer& w, const GroundProgram& p, bool v3) {
    w.u16(p.biome);
    w.u16(p.framework_version);
    w.u64(p.program_hash);
    w.i32(p.ground_seed);
    w.u8(p.base_level);
    w.u8(static_cast<std::uint8_t>(p.zoning));
    w.u8(p.feature_count);
    w.u8(0);
    for (std::uint8_t f : p.feature_ids) w.u8(f);
    w.u8(p.spawn_feature);
    for (std::uint16_t v : p.share_q16) w.u16(v);
    w.u16(0);
    w.i32(p.blend_mm);
    if (v3)
        for (std::uint32_t m : p.zone_modules) w.u32(m);
    auto write_lines = [&]() {
        w.u8(static_cast<std::uint8_t>(p.lines.size()));
        w.u8(0); w.u8(0); w.u8(0);
        for (const ZoningLine& l : p.lines) {
            w.i32(l.cos_q16); w.i32(l.sin_q16); w.i32(l.off_mm);
            w.i32(l.bend_q16); w.i32(l.meander_mm); w.i32(l.meander_wl_mm);
        }
    };
    if (p.zoning == ZoningKind::kLines) {
        write_lines();
    } else if (p.zoning == ZoningKind::kEnclosed) {
        const EnclosedZoning& e = p.enclosed;
        w.i32(e.centre_x_mm); w.i32(e.centre_z_mm); w.i32(e.cos_q16); w.i32(e.sin_q16);
        w.i32(e.semi_u_mm); w.i32(e.semi_v_mm); w.i32(e.meander_q16); w.i32(e.meander_wl_mm);
        write_lines();
    } else {
        w.i32(p.voronoi.region_mm);
        w.i32(p.voronoi.warp_mm);
        w.u16(p.voronoi.sites);
        w.u16(0);
    }
    w.u8(static_cast<std::uint8_t>(p.modules.size()));
    w.u8(0); w.u8(0); w.u8(0);
    for (const ProgramBlock& b : p.modules) write_blocks_body(w, b);
    w.u16(static_cast<std::uint16_t>(p.structures.size()));
    w.u16(0);
    for (const ProgramBlock& b : p.structures) write_blocks_body(w, b);
}

bool read_block(Reader& rd, ProgramBlock* b) {
    b->id = rd.u8();
    b->version = rd.u8();
    const std::uint16_t n = rd.u16();
    if (!rd.ok() || n > kMaxBlockPayload) return false;
    b->payload.resize(n);
    for (std::uint16_t k = 0; k < n; ++k) b->payload[k] = rd.u8();
    return rd.ok();
}

bool read_program(Reader& rd, GroundProgram* p, bool v3, std::string* error) {
    auto fail = [&](const char* m) { *error = std::string("terrain recipe ground program: ") + m; return false; };
    p->biome = rd.u16();
    p->framework_version = rd.u16();
    p->program_hash = rd.u64();
    p->ground_seed = rd.i32();
    p->base_level = rd.u8();
    const std::uint8_t zoning = rd.u8();
    p->feature_count = rd.u8();
    rd.u8();
    for (std::uint8_t& f : p->feature_ids) f = rd.u8();
    p->spawn_feature = rd.u8();
    for (std::uint16_t& v : p->share_q16) v = rd.u16();
    rd.u16();
    p->blend_mm = rd.i32();
    if (v3) {
        for (std::uint32_t& m : p->zone_modules) m = rd.u32();
    } else {
        bind_v2_zone_modules(p);
    }
    if (!rd.ok()) return fail("truncated");
    if (p->biome == 0) return fail("a v2 recipe with biome 0");
    if (zoning > static_cast<std::uint8_t>(ZoningKind::kEnclosed)) return fail("unknown zoning kind");
    p->zoning = static_cast<ZoningKind>(zoning);
    auto read_lines = [&]() {
        const std::uint8_t n = rd.u8();
        rd.u8(); rd.u8(); rd.u8();
        if (!rd.ok() || n > kMaxZoningLines) return false;
        for (std::uint8_t k = 0; k < n; ++k) {
            ZoningLine l;
            l.cos_q16 = rd.i32(); l.sin_q16 = rd.i32(); l.off_mm = rd.i32();
            l.bend_q16 = rd.i32(); l.meander_mm = rd.i32(); l.meander_wl_mm = rd.i32();
            p->lines.push_back(l);
        }
        return true;
    };
    if (p->zoning == ZoningKind::kLines) {
        if (!read_lines()) return fail("truncated, or more than 2 zoning lines");
    } else if (p->zoning == ZoningKind::kEnclosed) {
        EnclosedZoning& e = p->enclosed;
        e.centre_x_mm = rd.i32(); e.centre_z_mm = rd.i32(); e.cos_q16 = rd.i32(); e.sin_q16 = rd.i32();
        e.semi_u_mm = rd.i32(); e.semi_v_mm = rd.i32(); e.meander_q16 = rd.i32(); e.meander_wl_mm = rd.i32();
        if (!read_lines()) return fail("truncated, or more than 2 zoning lines");
    } else {
        p->voronoi.region_mm = rd.i32();
        p->voronoi.warp_mm = rd.i32();
        p->voronoi.sites = rd.u16();
        rd.u16();
    }
    const std::uint8_t modules = rd.u8();
    rd.u8(); rd.u8(); rd.u8();
    if (!rd.ok() || modules > kMaxProgramModules) return fail("truncated, or too many module blocks");
    p->modules.resize(modules);
    for (ProgramBlock& b : p->modules)
        if (!read_block(rd, &b)) return fail("a module block is truncated or over 4096 bytes");
    const std::uint16_t structures = rd.u16();
    rd.u16();
    if (!rd.ok() || structures > kMaxProgramStructures) return fail("truncated, or too many structures");
    p->structures.resize(structures);
    for (ProgramBlock& b : p->structures)
        if (!read_block(rd, &b)) return fail("a structure block is truncated or over 4096 bytes");
    return validate_program(*p, error);
}

}  // namespace

std::vector<std::uint8_t> write_recipe(const StoredRecipe& s) {
    const TerrainRecipe& r = s.recipe;
    const bool v2 = r.program.active();
    // v3 only when the zones' module binding is not v2's fixed one.
    const bool v3 = v2 && !zone_modules_are_v2(r.program);
    Writer w;
    w.bytes.insert(w.bytes.end(), {'N', 'K', 'T', 'R'});
    w.u16(v3 ? 3 : v2 ? 2 : 1);
    w.u16(0);
    w.u64(s.library_hash);
    w.u64(s.heights_hash);
    w.i32(r.seed);
    w.i32(r.cells_x);
    w.i32(r.cells_z);
    w.u32(r.ground_map);
    w.u8(r.ground_orientation);
    w.u8(0); w.u8(0); w.u8(0);
    w.i32(r.terrace.levels);
    w.i32(r.terrace.level_height_mm);
    w.i32(r.terrace.black_mm);
    w.i32(r.terrace.riser_run_mm);
    w.i32(r.terrace.cliff_width_mm);
    w.i64(r.terrace.cliff_share_q16);
    w.i32(r.terrace.cliff_wavelength_mm);
    w.i32(r.detail.amplitude_mm);
    w.i32(r.detail.wavelength_mm);
    w.i64(r.ring_tan_q16);
    if (v2) write_program(w, r.program, v3);
    w.u32(static_cast<std::uint32_t>(r.placements.size()));
    for (const TerrainPlacement& p : r.placements) {
        w.u32(p.stamp);
        w.i32(p.x_cells);
        w.i32(p.z_cells);
        w.i32(p.base_cm);
        w.i32(p.ring_mm);
        w.u8(p.turns);
        w.u8(p.mirror ? 1 : 0);
        w.u8(0); w.u8(0);
    }
    return w.bytes;
}

bool parse_recipe(std::span<const std::uint8_t> bytes, StoredRecipe* out, std::string* error) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), "NKTR", 4) != 0) {
        *error = "not a terrain recipe (NKTR)";
        return false;
    }
    Reader rd(bytes.subspan(4));
    const std::uint16_t version = rd.u16();
    if ((version < 1 || version > 3) || rd.u16() != 0) {
        *error = "terrain recipe version is not 1, 2 or 3";
        return false;
    }
    StoredRecipe s;
    TerrainRecipe& r = s.recipe;
    s.library_hash = rd.u64();
    s.heights_hash = rd.u64();
    r.seed = rd.i32();
    r.cells_x = rd.i32();
    r.cells_z = rd.i32();
    r.ground_map = rd.u32();
    r.ground_orientation = rd.u8();
    rd.u8(); rd.u8(); rd.u8();
    r.terrace.levels = rd.i32();
    r.terrace.level_height_mm = rd.i32();
    r.terrace.black_mm = rd.i32();
    r.terrace.riser_run_mm = rd.i32();
    r.terrace.cliff_width_mm = rd.i32();
    r.terrace.cliff_share_q16 = rd.i64();
    r.terrace.cliff_wavelength_mm = rd.i32();
    r.detail.amplitude_mm = rd.i32();
    r.detail.wavelength_mm = rd.i32();
    r.ring_tan_q16 = rd.i64();
    if (version >= 2 && !read_program(rd, &r.program, version == 3, error)) return false;
    const std::uint32_t n = rd.u32();
    if (!rd.ok() || n > kMaxPlacements) {
        *error = "terrain recipe is truncated or has too many placements";
        return false;
    }
    for (std::uint32_t k = 0; k < n; ++k) {
        TerrainPlacement p;
        p.stamp = rd.u32();
        p.x_cells = rd.i32();
        p.z_cells = rd.i32();
        p.base_cm = rd.i32();
        p.ring_mm = rd.i32();
        p.turns = rd.u8();
        p.mirror = rd.u8() != 0;
        rd.u8(); rd.u8();
        r.placements.push_back(p);
    }
    if (!rd.ok() || !rd.done()) {
        *error = "terrain recipe size does not match its contents";
        return false;
    }
    *out = std::move(s);
    return true;
}

}  // namespace network_example::game_server::terrain
