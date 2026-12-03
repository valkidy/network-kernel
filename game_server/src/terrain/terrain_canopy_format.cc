#include "game_server/src/terrain/terrain_canopy_format.h"

#include <cstring>

namespace network_example::game_server::terrain {
namespace {

static_assert(sizeof(CanopyParams) % 4 == 0, "CanopyParams is consecutive i32");
constexpr std::size_t kParamCount = sizeof(CanopyParams) / 4;

class CanopyInst final : public ModuleInstance {
public:
    void apply(const ModuleContext&, const SampleBox&, const BiomeFields&, BiomeFields*) const override {}
};

class CanopyModule final : public Module {
public:
    std::uint8_t id() const override { return kModuleCanopy; }
    std::uint8_t version() const override { return kCanopyVersion; }
    ModuleStage stage() const override { return ModuleStage::kStructures; }
    std::uint32_t writes() const override { return 0; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext&, const ProgramBlock* params,
        std::span<const ProgramBlock* const>, std::string* error) const override {
        CanopyParams p;
        if (params != nullptr && !terrain::decode(params->payload, &p)) {
            *error = "canopy module: bad parameter block";
            return nullptr;
        }
        return std::make_unique<CanopyInst>();
    }
};

}  // namespace

std::vector<std::uint8_t> encode(const CanopyParams& p) {
    std::int32_t v[kParamCount];
    std::memcpy(v, &p, sizeof(v));
    std::vector<std::uint8_t> out;
    out.reserve(sizeof(v));
    for (const std::int32_t x : v)
        for (int k = 0; k < 4; ++k) out.push_back(static_cast<std::uint8_t>(static_cast<std::uint32_t>(x) >> (8 * k)));
    return out;
}

bool decode(std::span<const std::uint8_t> b, CanopyParams* p) {
    if (b.size() != kParamCount * 4) return false;
    std::int32_t v[kParamCount];
    for (std::size_t i = 0; i < kParamCount; ++i) {
        std::uint32_t x = 0;
        for (int k = 0; k < 4; ++k) x |= static_cast<std::uint32_t>(b[4 * i + k]) << (8 * k);
        v[i] = static_cast<std::int32_t>(x);
    }
    std::memcpy(p, v, sizeof(v));
    return true;
}

std::unique_ptr<Module> make_canopy_module() { return std::make_unique<CanopyModule>(); }

}  // namespace network_example::game_server::terrain
