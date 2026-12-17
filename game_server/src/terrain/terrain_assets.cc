#include "game_server/src/terrain/terrain_assets.h"

#include <cstring>

namespace network_example::game_server::terrain {
namespace {

constexpr std::size_t kHeaderSize = 24;
constexpr std::uint32_t kMaxSamples = 16384;  // per axis; 4.9 km at 0.3 m

std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
        (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

void put16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}

void put32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int k = 0; k < 4; ++k) {
        b.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
    }
}

struct Header {
    std::uint16_t flags = 0;
    std::uint32_t a = 0;  // cells_x (NKHF) or samples_x (NKGM)
    std::uint32_t b = 0;
    std::uint32_t spacing_mm = 0;
    std::uint32_t level_count = 0;   // NKGL only
};

// NKGL keeps level_count where the others keep a reserved 0.
bool read_header_levels(std::span<const std::uint8_t> bytes, Header* h, std::string* error) {
    if (bytes.size() < kHeaderSize || std::memcmp(bytes.data(), "NKGL", 4) != 0) {
        *error = "not an NKGL file";
        return false;
    }
    const std::uint8_t* p = bytes.data();
    if (le16(p + 4) != 1) {
        *error = "NKGL version is not 1";
        return false;
    }
    h->flags = le16(p + 6);
    h->a = le32(p + 8);
    h->b = le32(p + 12);
    h->spacing_mm = le32(p + 16);
    h->level_count = le32(p + 20);
    return true;
}

bool decode_levels(std::span<const std::uint8_t> bytes, const Header& h, std::string name, GroundMapAsset* out, std::string* error) {
    if (h.spacing_mm != static_cast<std::uint32_t>(kCellMm)) {
        *error = "NKGL spacing is not 300 mm";
        return false;
    }
    if (h.a < 2 || h.b < 2 || h.a > kMaxSamples || h.b > kMaxSamples ||
        (h.a - 1) % kCellsPerGrid != 0 || (h.b - 1) % kCellsPerGrid != 0) {
        *error = "NKGL size is not a positive multiple of 12 m";
        return false;
    }
    if (h.level_count < 1 || h.level_count > 255) {
        *error = "NKGL level_count must be 1-255";
        return false;
    }
    GroundMapAsset g;
    g.name = std::move(name);
    g.samples_x = static_cast<std::int32_t>(h.a);
    g.samples_z = static_cast<std::int32_t>(h.b);
    g.level_count = static_cast<std::int32_t>(h.level_count);
    g.levels.reserve(static_cast<std::size_t>(h.a) * h.b);
    std::size_t p = kHeaderSize;
    for (std::uint32_t j = 0; j < h.b; ++j) {
        std::uint32_t filled = 0;
        while (filled < h.a) {
            if (p + 3 > bytes.size()) {
                *error = "NKGL runs are truncated";
                return false;
            }
            const std::uint32_t length = le16(bytes.data() + p);
            const std::uint8_t level = bytes[p + 2];
            p += 3;
            if (length == 0 || filled + length > h.a || level > h.level_count) {
                *error = "NKGL run is empty, crosses a row or exceeds level_count";
                return false;
            }
            g.levels.insert(g.levels.end(), length, level);
            filled += length;
        }
    }
    if (p != bytes.size()) {
        *error = "NKGL has bytes after its last row";
        return false;
    }
    *out = std::move(g);
    return true;
}

bool read_header(std::span<const std::uint8_t> bytes, const char* magic, Header* h, std::string* error,
    std::uint16_t max_version = 1, std::uint16_t* version = nullptr) {
    if (bytes.size() < kHeaderSize || std::memcmp(bytes.data(), magic, 4) != 0) {
        *error = std::string("not an ") + magic + " file";
        return false;
    }
    const std::uint8_t* p = bytes.data();
    const std::uint16_t v = le16(p + 4);
    if (v < 1 || v > max_version) {
        *error = std::string(magic) + " version " + std::to_string(v) + " is not supported";
        return false;
    }
    if (version != nullptr) *version = v;
    h->flags = le16(p + 6);
    h->a = le32(p + 8);
    h->b = le32(p + 12);
    h->spacing_mm = le32(p + 16);
    if (le32(p + 20) != 0) {
        *error = std::string(magic) + " reserved field is not 0";
        return false;
    }
    return true;
}

constexpr std::uint16_t kNkhfStamp = 1u;
constexpr std::uint16_t kNkhfHoles = 2u;

// NKHF v1 or v2: heights, flags and (flags bit 1) the hole mask, one byte per
// sample.
bool parse_nkhf(std::span<const std::uint8_t> bytes, HeightGrid* out, std::uint16_t* flags, std::vector<std::uint8_t>* hole,
    std::string* error) {
    Header h;
    std::uint16_t version = 0;
    if (!read_header(bytes, "NKHF", &h, error, 2, &version)) {
        return false;
    }
    if (h.spacing_mm != static_cast<std::uint32_t>(kCellMm)) {
        *error = "NKHF spacing is not 300 mm";
        return false;
    }
    if (h.a == 0 || h.b == 0 || h.a >= kMaxSamples || h.b >= kMaxSamples) {
        *error = "NKHF size out of range";
        return false;
    }
    if ((h.flags & ~(kNkhfStamp | kNkhfHoles)) != 0) {
        *error = "NKHF has unknown flags";
        return false;
    }
    const bool holes = (h.flags & kNkhfHoles) != 0;
    if (holes && (version < 2 || (h.flags & kNkhfStamp) == 0)) {
        *error = "NKHF hole mask needs version 2 and a stamp";
        return false;
    }
    const std::uint64_t nx = h.a + 1u, nz = h.b + 1u, n = nx * nz;
    const std::uint64_t mask_bytes = holes ? (n + 7u) / 8u : 0u;
    if (bytes.size() != kHeaderSize + 2u * n + mask_bytes) {
        *error = "NKHF size does not match its header";
        return false;
    }
    out->samples_x = static_cast<std::int32_t>(nx);
    out->samples_z = static_cast<std::int32_t>(nz);
    out->cm.resize(static_cast<std::size_t>(n));
    for (std::size_t k = 0; k < out->cm.size(); ++k) {
        out->cm[k] = static_cast<std::int16_t>(le16(bytes.data() + kHeaderSize + 2 * k));
    }
    *flags = h.flags;
    hole->clear();
    if (holes) {
        const std::uint8_t* m = bytes.data() + kHeaderSize + 2u * n;
        hole->resize(static_cast<std::size_t>(n));
        for (std::size_t k = 0; k < hole->size(); ++k) {
            (*hole)[k] = static_cast<std::uint8_t>((m[k / 8] >> (k % 8)) & 1u);
        }
        for (std::uint64_t k = n; k < mask_bytes * 8u; ++k) {
            if (((m[k / 8] >> (k % 8)) & 1u) != 0) {
                *error = "NKHF hole mask padding is not 0";
                return false;
            }
        }
    }
    return true;
}

}  // namespace

bool parse_height_grid(std::span<const std::uint8_t> bytes, HeightGrid* out, std::string* error) {
    std::uint16_t flags = 0;
    std::vector<std::uint8_t> hole;
    if (!parse_nkhf(bytes, out, &flags, &hole, error)) {
        return false;
    }
    if (!hole.empty()) {
        *error = "NKHF has a hole mask: read it as a stamp";
        return false;
    }
    return true;
}

bool parse_stamp(std::span<const std::uint8_t> bytes, std::string name, StampAsset* out, std::string* error) {
    HeightGrid grid;
    std::uint16_t flags = 0;
    std::vector<std::uint8_t> hole;
    if (!parse_nkhf(bytes, &grid, &flags, &hole, error)) {
        return false;
    }
    if ((flags & kNkhfStamp) == 0) {
        *error = "NKHF is not a stamp (flags bit 0 clear)";
        return false;
    }
    const std::int32_t cx = grid.samples_x - 1, cz = grid.samples_z - 1;
    if (cx <= 0 || cz <= 0 || cx % kCellsPerStampEdge != 0 || cz % kCellsPerStampEdge != 0) {
        *error = "stamp edges are not a multiple of 6 m";
        return false;
    }
    const auto is_hole = [&](std::int32_t i, std::int32_t j) {
        return !hole.empty() && hole[static_cast<std::size_t>(j) * static_cast<std::size_t>(grid.samples_x) + static_cast<std::size_t>(i)] != 0;
    };
    bool any_solid = false;
    for (std::int32_t j = 0; j <= cz; ++j) {
        for (std::int32_t i = 0; i <= cx; ++i) {
            if (is_hole(i, j)) continue;
            any_solid = true;
            bool edge = i == 0 || j == 0 || i == cx || j == cz;
            for (std::int32_t dj = -1; dj <= 1 && !edge && !hole.empty(); ++dj) {
                for (std::int32_t di = -1; di <= 1 && !edge; ++di) {
                    edge = is_hole(i + di, j + dj);
                }
            }
            if (edge && grid.at(i, j) != 0) {
                *error = hole.empty() ? "stamp border sample is not on the water line"
                                      : "stamp sample (" + std::to_string(i) + ", " + std::to_string(j) +
                        ") on the border or next to a hole is not on the water line";
                return false;
            }
        }
    }
    if (!any_solid) {
        *error = "stamp is all holes";
        return false;
    }
    bool any_hole = false;
    for (const std::uint8_t b : hole) any_hole = any_hole || b != 0;
    out->name = std::move(name);
    out->cells_x = cx;
    out->cells_z = cz;
    out->cm = std::move(grid.cm);
    // A mask without a hole is no mask: the stamp composes as a v1 one.
    out->hole = any_hole ? std::move(hole) : std::vector<std::uint8_t>{};
    out->mesh = StampMesh{};
    return true;
}

std::vector<std::uint8_t> write_stamp_nkhf(const StampAsset& stamp) {
    HeightGrid grid;
    grid.samples_x = stamp.cells_x + 1;
    grid.samples_z = stamp.cells_z + 1;
    grid.cm = stamp.cm;
    if (!stamp.has_holes()) return write_nkhf(grid, kNkhfStamp);
    std::vector<std::uint8_t> b = write_nkhf(grid, kNkhfStamp | kNkhfHoles);
    b[4] = 2;
    const std::size_t base = b.size();
    b.resize(base + (stamp.hole.size() + 7) / 8, 0);
    for (std::size_t k = 0; k < stamp.hole.size(); ++k) {
        if (stamp.hole[k] != 0) b[base + k / 8] = static_cast<std::uint8_t>(b[base + k / 8] | (1u << (k % 8)));
    }
    return b;
}

namespace {
constexpr std::uint32_t kMaxMeshVertices = 262144;
constexpr std::uint32_t kMaxMeshTriangles = 524288;
constexpr std::int32_t kMaxMeshHeightMm = 100000;
}  // namespace

bool parse_stamp_mesh(std::span<const std::uint8_t> bytes, std::int32_t cells_x, std::int32_t cells_z, StampMesh* out,
    std::string* error) {
    if (bytes.size() < kHeaderSize || std::memcmp(bytes.data(), "NKSM", 4) != 0) {
        *error = "not an NKSM file";
        return false;
    }
    const std::uint8_t* p = bytes.data();
    if (le16(p + 4) != 1) {
        *error = "NKSM version " + std::to_string(le16(p + 4)) + " is not supported";
        return false;
    }
    if (le16(p + 6) != 0 || le32(p + 16) != 0 || le32(p + 20) != 0) {
        *error = "NKSM flags or reserved fields are not 0";
        return false;
    }
    const std::uint32_t nv = le32(p + 8), nt = le32(p + 12);
    if (nv == 0 || nt == 0 || nv > kMaxMeshVertices || nt > kMaxMeshTriangles) {
        *error = "NKSM vertex or triangle count out of range";
        return false;
    }
    if (bytes.size() != kHeaderSize + 12u * static_cast<std::uint64_t>(nv) + 12u * static_cast<std::uint64_t>(nt)) {
        *error = "NKSM size does not match its header";
        return false;
    }
    StampMesh m;
    m.vertices_mm.resize(3u * static_cast<std::size_t>(nv));
    const std::int64_t ex = static_cast<std::int64_t>(cells_x) * kCellMm, ez = static_cast<std::int64_t>(cells_z) * kCellMm;
    for (std::size_t k = 0; k < m.vertices_mm.size(); ++k) {
        m.vertices_mm[k] = static_cast<std::int32_t>(le32(p + kHeaderSize + 4 * k));
    }
    for (std::uint32_t v = 0; v < nv; ++v) {
        const std::int64_t x = m.vertices_mm[3 * v], y = m.vertices_mm[3 * v + 1], z = m.vertices_mm[3 * v + 2];
        if (x < 0 || x > ex || z < 0 || z > ez || y < -kMaxMeshHeightMm || y > kMaxMeshHeightMm) {
            *error = "NKSM vertex " + std::to_string(v) + " lies outside the stamp's footprint or 100 m height";
            return false;
        }
    }
    const std::uint8_t* ip = p + kHeaderSize + 12u * static_cast<std::size_t>(nv);
    m.indices.resize(3u * static_cast<std::size_t>(nt));
    for (std::size_t k = 0; k < m.indices.size(); ++k) {
        m.indices[k] = le32(ip + 4 * k);
        if (m.indices[k] >= nv) {
            *error = "NKSM index " + std::to_string(m.indices[k]) + " past " + std::to_string(nv) + " vertices";
            return false;
        }
    }
    for (std::size_t t = 0; t < m.indices.size(); t += 3) {
        if (m.indices[t] == m.indices[t + 1] || m.indices[t + 1] == m.indices[t + 2] || m.indices[t] == m.indices[t + 2]) {
            *error = "NKSM triangle " + std::to_string(t / 3) + " repeats a vertex";
            return false;
        }
    }
    *out = std::move(m);
    return true;
}

std::vector<std::uint8_t> write_nksm(const StampMesh& mesh) {
    std::vector<std::uint8_t> b;
    b.insert(b.end(), {'N', 'K', 'S', 'M'});
    put16(b, 1);
    put16(b, 0);
    put32(b, static_cast<std::uint32_t>(mesh.vertices_mm.size() / 3));
    put32(b, static_cast<std::uint32_t>(mesh.indices.size() / 3));
    put32(b, 0);
    put32(b, 0);
    for (const std::int32_t v : mesh.vertices_mm) put32(b, static_cast<std::uint32_t>(v));
    for (const std::uint32_t i : mesh.indices) put32(b, i);
    return b;
}

std::vector<std::uint8_t> write_nkhf(const HeightGrid& grid, std::uint16_t flags) {
    std::vector<std::uint8_t> b;
    b.reserve(kHeaderSize + 2 * grid.cm.size());
    b.insert(b.end(), {'N', 'K', 'H', 'F'});
    put16(b, 1);
    put16(b, flags);
    put32(b, static_cast<std::uint32_t>(grid.samples_x - 1));
    put32(b, static_cast<std::uint32_t>(grid.samples_z - 1));
    put32(b, static_cast<std::uint32_t>(kCellMm));
    put32(b, 0);
    for (const std::int16_t v : grid.cm) {
        put16(b, static_cast<std::uint16_t>(v));
    }
    return b;
}

namespace {

bool parse_ground_levels(std::span<const std::uint8_t> bytes, std::string name, GroundMapAsset* out, std::string* error) {
    Header h;
    if (!read_header_levels(bytes, &h, error)) {
        return false;
    }
    return decode_levels(bytes, h, std::move(name), out, error);
}

}  // namespace

bool parse_ground_map(std::span<const std::uint8_t> bytes, std::string name, GroundMapAsset* out, std::string* error) {
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "NKGL", 4) == 0) {
        return parse_ground_levels(bytes, std::move(name), out, error);
    }
    Header h;
    if (!read_header(bytes, "NKGM", &h, error)) {
        return false;
    }
    if (h.spacing_mm != static_cast<std::uint32_t>(kGroundMapSpacingMm)) {
        *error = "NKGM spacing is not 1200 mm";
        return false;
    }
    if (h.a < 2 || h.b < 2 || h.a > kMaxSamples || h.b > kMaxSamples) {
        *error = "NKGM size out of range";
        return false;
    }
    if ((h.a - 1) % (kGridMm / kGroundMapSpacingMm) != 0 || (h.b - 1) % (kGridMm / kGroundMapSpacingMm) != 0) {
        *error = "NKGM edges are not a multiple of 12 m";
        return false;
    }
    const std::uint64_t n = static_cast<std::uint64_t>(h.a) * h.b;
    if (bytes.size() != kHeaderSize + 2u * n) {
        *error = "NKGM size does not match its header";
        return false;
    }
    out->name = std::move(name);
    out->samples_x = static_cast<std::int32_t>(h.a);
    out->samples_z = static_cast<std::int32_t>(h.b);
    out->gray.resize(static_cast<std::size_t>(n));
    for (std::size_t k = 0; k < out->gray.size(); ++k) {
        out->gray[k] = le16(bytes.data() + kHeaderSize + 2 * k);
    }
    return true;
}

std::vector<std::uint8_t> write_nkgl(const GroundMapAsset& map) {
    std::vector<std::uint8_t> b;
    b.insert(b.end(), {'N', 'K', 'G', 'L'});
    put16(b, 1);
    put16(b, 0);
    put32(b, static_cast<std::uint32_t>(map.samples_x));
    put32(b, static_cast<std::uint32_t>(map.samples_z));
    put32(b, static_cast<std::uint32_t>(kCellMm));
    put32(b, static_cast<std::uint32_t>(map.level_count));
    for (std::int32_t j = 0; j < map.samples_z; ++j) {
        const std::uint8_t* row = map.levels.data() + static_cast<std::size_t>(j) * static_cast<std::size_t>(map.samples_x);
        std::int32_t i = 0;
        while (i < map.samples_x) {
            std::int32_t run = 1;
            while (i + run < map.samples_x && run < 0xFFFF && row[i + run] == row[i]) ++run;
            put16(b, static_cast<std::uint16_t>(run));
            b.push_back(row[i]);
            i += run;
        }
    }
    return b;
}

std::vector<std::uint8_t> write_nkgm(const GroundMapAsset& map) {
    std::vector<std::uint8_t> b;
    b.reserve(kHeaderSize + 2 * map.gray.size());
    b.insert(b.end(), {'N', 'K', 'G', 'M'});
    put16(b, 1);
    put16(b, 0);
    put32(b, static_cast<std::uint32_t>(map.samples_x));
    put32(b, static_cast<std::uint32_t>(map.samples_z));
    put32(b, static_cast<std::uint32_t>(kGroundMapSpacingMm));
    put32(b, 0);
    for (const std::uint16_t v : map.gray) {
        put16(b, v);
    }
    return b;
}

}  // namespace network_example::game_server::terrain
