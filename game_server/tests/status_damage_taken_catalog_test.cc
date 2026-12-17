// apply_damage_taken in the catalog (boss demo playtest 2026-12-14, M4/M5):
// the king's statuses 1013 vulnerable, 1014 phase_gate_80 and 1015
// phase_gate_20 load and reach the kernel as it expects them, and the action
// is refused outside a status on_apply or with numbers out of range. The
// runtime half lives in //engine/src/tests/kernel_tests:status_damage_taken_test.
//
// Each refusal case copies the shipped catalog and adds one status and one
// graph, so a refusal can only come from what the case added.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace fs = std::filesystem;
namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr std::uint32_t kStatusId = 1901u;

fs::path shipped_catalog() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
}

void write_file(const fs::path& path, const std::string& text) {
    std::ofstream file(path);
    require(file.good());
    file << text;
}

// A fresh copy of the shipped catalog, with `files` (relative path -> text)
// added to it. Returns the path of its gameplay_catalog.yaml.
fs::path catalog_with(
    const std::string& name,
    const std::vector<std::pair<std::string, std::string>>& files) {
    const char* tmp = std::getenv("TEST_TMPDIR");
    require(tmp != nullptr);
    const fs::path root = fs::path(tmp) / name;
    fs::remove_all(root);
    fs::copy(
        shipped_catalog(),
        root,
        fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    for (const auto& [relative, text] : files) {
        write_file(root / relative, text);
    }
    return root / "gameplay_catalog.yaml";
}

bool kernel_accepts(const gs::KernelGameplayCatalogStorage& storage) {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    const bool loaded = Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr);
    Kernel_Destroy(kernel);
    return loaded;
}

const KernelStatusEffectDefinition* find_status(
    const gs::KernelGameplayCatalogStorage& storage) {
    for (const KernelStatusEffectDefinition& status : storage.status_effects) {
        if (status.status_effect_id == kStatusId) {
            return &status;
        }
    }
    return nullptr;
}

// The empty string means "loads". Otherwise the load must fail, and for the
// reason given: a refusal for anything else is not the rule under test.
std::string load_error(const fs::path& catalog) {
    try {
        const gs::GameServerGameplayConfig config =
            gs::load_gameplay_config_from_catalog_file(catalog.string());
        (void)gs::build_kernel_gameplay_catalog(config);
    } catch (const std::exception& error) {
        return error.what();
    }
    return {};
}

bool refused_for(const fs::path& catalog, const std::string& reason) {
    const std::string error = load_error(catalog);
    if (error.find(reason) == std::string::npos) {
        std::fprintf(stderr, "expected \"%s\", got \"%s\"\n", reason.c_str(), error.c_str());
        return false;
    }
    return true;
}


const KernelStatusEffectDefinition* find_status_id(
    const gs::KernelGameplayCatalogStorage& storage, std::uint32_t id) {
    for (const KernelStatusEffectDefinition& status : storage.status_effects) {
        if (status.status_effect_id == id) {
            return &status;
        }
    }
    return nullptr;
}

std::string graph_yaml(const std::string& fields) {
    return "id: action_test_damage_taken\n"
        "parameters:\n"
        "  target: null\n"
        "actions:\n"
        "  - type: apply_damage_taken\n"
        "    target: params.target\n" + fields;
}

std::string status_yaml(const std::string& trigger) {
    return "id: " + std::to_string(kStatusId) +
        "\n"
        "name: test_damage_taken\n"
        "kind: status_effect\n"
        "channel: test_damage_taken\n"
        "duration_ticks: 60\n"
        "interval_ticks: 15\n"
        "replace_policy: replace\n"
        "triggers:\n"
        "  " + trigger + ":\n"
        "    action_graph: action_test_damage_taken\n"
        "    parameters:\n"
        "      target: event.subject\n";
}

fs::path catalog_with_test_status(
    const std::string& name, const std::string& fields, const std::string& trigger) {
    return catalog_with(
        name,
        {{"action_graph_templates/action_test_damage_taken.yaml", graph_yaml(fields)},
         {"status_effect_templates/1901_status_effect_test_damage_taken.yaml",
          status_yaml(trigger)}});
}

void the_king_statuses_load_and_the_kernel_takes_them() {
    const gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file(
            (shipped_catalog() / "gameplay_catalog.yaml").string());
    const gs::KernelGameplayCatalogStorage built =
        gs::build_kernel_gameplay_catalog(config);
    struct Expected {
        std::uint32_t id;
        float multiplier;
        std::uint16_t floor_percent;
    };
    for (const Expected expected : {
             Expected{1013u, 1.5f, 0u},
             Expected{1014u, 1.0f, 80u},
             Expected{1015u, 1.0f, 20u},
         }) {
        const KernelStatusEffectDefinition* status = find_status_id(built, expected.id);
        require(status != nullptr);
        require(status->on_apply_trigger.action_count == 1u);
        const KernelActionDefinition& action = status->on_apply_trigger.actions[0];
        require(action.action_type == KernelEntityTriggerActionType_ApplyDamageTaken);
        require(action.target_source == KernelEntityRefSource_EventSubject);
        require(action.modifier_value == expected.multiplier);
        require(action.reserve_refill_percent == expected.floor_percent);
    }
    // Separate channels: the two gates stand together.
    require(find_status_id(built, 1014u)->channel_id !=
            find_status_id(built, 1015u)->channel_id);
    require(kernel_accepts(built));
}

void outside_on_apply_is_refused() {
    for (const std::string trigger : {"on_tick", "on_expire"}) {
        require(refused_for(
            catalog_with_test_status(trigger, "    multiplier: 1.5\n", trigger),
            "apply_damage_taken is only valid in status on_apply"));
    }
}

void numbers_out_of_range_are_refused() {
    for (const auto& [name, fields] : std::vector<std::pair<std::string, std::string>>{
             {"too_big", "    multiplier: 11\n"},
             {"negative", "    multiplier: -1\n"},
             {"floor_over_100", "    health_floor_percent: 101\n"},
             {"no_change", "    multiplier: 1\n"},
             {"nothing", ""},
         }) {
        require(refused_for(
            catalog_with_test_status(name, fields, "on_apply"),
            "apply_damage_taken multiplier must be finite"));
    }
    require(refused_for(
        catalog_with_test_status("stray_field", "    lockout_ticks: 3\n", "on_apply"),
        "apply_damage_taken takes only target, multiplier and health_floor_percent"));
}

void its_fields_belong_to_it() {
    const std::string graph =
        "id: action_test_damage_taken\n"
        "parameters:\n"
        "  target: null\n"
        "actions:\n"
        "  - type: apply_untargetable\n"
        "    target: params.target\n"
        "    multiplier: 1.5\n";
    require(refused_for(
        catalog_with(
            "misplaced",
            {{"action_graph_templates/action_test_damage_taken.yaml", graph},
             {"status_effect_templates/1901_status_effect_test_damage_taken.yaml",
              status_yaml("on_apply")}}),
        "multiplier and health_floor_percent are only supported on apply_damage_taken"));
}

}  // namespace

int main() {
    the_king_statuses_load_and_the_kernel_takes_them();
    outside_on_apply_is_refused();
    numbers_out_of_range_are_refused();
    its_fields_belong_to_it();
    std::printf("status_damage_taken_catalog_test: PASS\n");
    return 0;
}
