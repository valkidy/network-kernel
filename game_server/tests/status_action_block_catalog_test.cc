// apply_block_actions in the catalog: accepted in a status on_apply, onto the
// status's own subject, with no fields of its own -- and refused everywhere
// else, by the loader and by the kernel alike. The runtime half lives in
// //engine/src/tests/simulation_tests:status_action_block_test.
//
// Each case copies the shipped catalog and adds one status and one graph, so
// a refusal can only come from what the case added: the unmodified copy
// loading is the control.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <cmath>
#include <string>
#include <tuple>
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

const std::string kBlockGraph =
    "id: action_test_block\n"
    "parameters:\n"
    "  target: null\n"
    "actions:\n"
    "  - type: apply_block_actions\n"
    "    target: params.target\n";

std::string status_yaml(const std::string& trigger, const std::string& target) {
    return "id: " + std::to_string(kStatusId) +
        "\n"
        "name: test_block\n"
        "kind: status_effect\n"
        "channel: test_block\n"
        "duration_ticks: 60\n"
        "interval_ticks: 15\n"
        "replace_policy: replace\n"
        "triggers:\n"
        "  " + trigger + ":\n"
        "    action_graph: action_test_block\n"
        "    parameters:\n"
        "      target: " + target + "\n";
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

void the_unmodified_copy_loads() {
    const fs::path catalog = catalog_with("control", {});
    const gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file(catalog.string());
    const gs::KernelGameplayCatalogStorage built =
        gs::build_kernel_gameplay_catalog(config);
    require(kernel_accepts(built));
}

void on_apply_onto_its_subject_loads_and_the_kernel_takes_it() {
    for (const std::string target : {"event.subject", "self"}) {
        const fs::path catalog = catalog_with(
            "on_apply_" + target,
            {{"action_graph_templates/action_test_block.yaml", kBlockGraph},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              status_yaml("on_apply", target)}});
        const gs::GameServerGameplayConfig config =
            gs::load_gameplay_config_from_catalog_file(catalog.string());
        const gs::KernelGameplayCatalogStorage built =
            gs::build_kernel_gameplay_catalog(config);
        const KernelStatusEffectDefinition* status = find_status(built);
        require(status != nullptr);
        require(status->on_apply_trigger.action_count == 1u);
        require(status->on_apply_trigger.actions[0].action_type ==
                KernelEntityTriggerActionType_ApplyBlockActions);
        require(kernel_accepts(built));
    }
}

void any_other_lifecycle_trigger_is_refused() {
    for (const std::string trigger : {"on_tick", "on_expire"}) {
        require(refused_for(
            catalog_with(
                trigger,
                {{"action_graph_templates/action_test_block.yaml", kBlockGraph},
                 {"status_effect_templates/1901_status_effect_test_block.yaml",
                  status_yaml(trigger, "event.subject")}}),
            "apply_block_actions is only valid in status on_apply"));
    }
}

void a_target_other_than_the_subject_is_refused() {
    require(refused_for(
        catalog_with(
            "instigator",
            {{"action_graph_templates/action_test_block.yaml", kBlockGraph},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              status_yaml("on_apply", "event.instigator")}}),
        "status action block or suspension target must be self or event.subject"));
}

void a_field_of_its_own_is_refused() {
    // How long is the status's duration_ticks; the action takes nothing.
    require(refused_for(
        catalog_with(
            "extra_field",
            {{"action_graph_templates/action_test_block.yaml",
              kBlockGraph + "    lockout_ticks: 30\n"},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              status_yaml("on_apply", "event.subject")}}),
        "apply_block_actions takes only target"));
}

void an_entity_trigger_is_refused() {
    // The same graph on a prop's on_collision: no status instance to hold.
    const std::string prop =
        "id: 1902\n"
        "name: test_block_prop\n"
        "entity_type: prop\n"
        "health:\n"
        "  hp: 3\n"
        "  max_hp: 3\n"
        "physics:\n"
        "  collider_template: projectile_aabb\n"
        "triggers:\n"
        "  on_collision:\n"
        "    action_graph: action_test_block\n"
        "    collision_mask: actor\n"
        "    parameters:\n"
        "      target: event.target\n";
    require(refused_for(
        catalog_with(
            "entity_trigger",
            {{"action_graph_templates/action_test_block.yaml", kBlockGraph},
             {"entity_templates/1902_prop_test_block_prop.yaml", prop}}),
        "apply_block_actions is only valid in status on_apply"));
    // Control: the same prop with a damage graph under the same name loads.
    const std::string damage_graph =
        "id: action_test_block\n"
        "parameters:\n"
        "  target: null\n"
        "  amount: 5\n"
        "actions:\n"
        "  - type: apply_damage\n"
        "    target: params.target\n"
        "    amount: params.amount\n";
    require(load_error(catalog_with(
                "entity_trigger_control",
                {{"action_graph_templates/action_test_block.yaml", damage_graph},
                 {"entity_templates/1902_prop_test_block_prop.yaml", prop}}))
                .empty());
}

const std::string kSuspendGraph =
    "id: action_test_suspend\n"
    "parameters:\n"
    "  target: null\n"
    "actions:\n"
    "  - type: apply_suspend_movement\n"
    "    target: params.target\n"
    "    rise_speed: 1.5\n"
    "    drift_speed: 0.5\n";

std::string suspend_status_yaml(const std::string& trigger) {
    return "id: " + std::to_string(kStatusId) +
        "\n"
        "name: test_block\n"
        "kind: status_effect\n"
        "channel: test_block\n"
        "duration_ticks: 60\n"
        "interval_ticks: 15\n"
        "replace_policy: replace\n"
        "triggers:\n"
        "  " + trigger + ":\n"
        "    action_graph: action_test_suspend\n"
        "    parameters:\n"
        "      target: event.subject\n";
}

// A prop whose on_collision applies the status with the hit's direction --
// the water balloon's shape.
std::string balloon_prop(const std::string& direction_line) {
    return "id: 1903\n"
        "name: test_balloon\n"
        "entity_type: prop\n"
        "health:\n"
        "  hp: 3\n"
        "  max_hp: 3\n"
        "physics:\n"
        "  collider_template: projectile_aabb\n"
        "triggers:\n"
        "  on_collision:\n"
        "    action_graph: action_test_apply_directed\n"
        "    collision_mask: actor\n"
        "    parameters:\n"
        "      target: event.target\n"
        "      status: test_block\n" + direction_line;
}

const std::string kDirectedApplyGraph =
    "id: action_test_apply_directed\n"
    "parameters:\n"
    "  target: null\n"
    "  status: test_block\n"
    "  direction: null\n"
    "actions:\n"
    "  - type: apply_status\n"
    "    target: params.target\n"
    "    status: params.status\n"
    "    direction: params.direction\n";

void a_suspension_in_on_apply_loads_with_its_speeds() {
    const fs::path catalog = catalog_with(
        "suspend_on_apply",
        {{"action_graph_templates/action_test_suspend.yaml", kSuspendGraph},
         {"status_effect_templates/1901_status_effect_test_block.yaml",
          suspend_status_yaml("on_apply")}});
    const gs::KernelGameplayCatalogStorage built = gs::build_kernel_gameplay_catalog(
        gs::load_gameplay_config_from_catalog_file(catalog.string()));
    const KernelStatusEffectDefinition* status = find_status(built);
    require(status != nullptr);
    const KernelActionDefinition& action = status->on_apply_trigger.actions[0];
    require(action.action_type == KernelEntityTriggerActionType_ApplySuspendMovement);
    require(action.suspend_rise_speed == 1.5f);
    require(action.suspend_drift_speed == 0.5f);
    require(kernel_accepts(built));
}

void a_suspension_anywhere_else_or_too_fast_is_refused() {
    require(refused_for(
        catalog_with(
            "suspend_on_tick",
            {{"action_graph_templates/action_test_suspend.yaml", kSuspendGraph},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              suspend_status_yaml("on_tick")}}),
        "apply_suspend_movement is only valid in status on_apply"));
    std::string fast = kSuspendGraph;
    fast.replace(fast.find("rise_speed: 1.5"), 15, "rise_speed: 25.0");
    require(refused_for(
        catalog_with(
            "suspend_too_fast",
            {{"action_graph_templates/action_test_suspend.yaml", fast},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              suspend_status_yaml("on_apply")}}),
        "rise_speed and drift_speed must be"));
    require(refused_for(
        catalog_with(
            "suspend_extra_field",
            {{"action_graph_templates/action_test_suspend.yaml",
              kSuspendGraph + "    lockout_ticks: 30\n"},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              suspend_status_yaml("on_apply")}}),
        "apply_suspend_movement takes only target, rise_speed and drift_speed"));
}

const std::string kHoverGraph =
    "id: action_test_hover\n"
    "parameters:\n"
    "  target: null\n"
    "actions:\n"
    "  - type: apply_hover_movement\n"
    "    target: params.target\n"
    "    height_meters: 3.0\n"
    "    vertical_speed_meters_per_second: 4.0\n";

std::string hover_status_yaml(const std::string& trigger) {
    std::string text = suspend_status_yaml(trigger);
    text.replace(text.find("action_test_suspend"), 19, "action_test_hover");
    return text;
}

fs::path hover_catalog(const std::string& name, const std::string& graph,
                       const std::string& trigger = "on_apply") {
    return catalog_with(
        name,
        {{"action_graph_templates/action_test_hover.yaml", graph},
         {"status_effect_templates/1901_status_effect_test_block.yaml",
          hover_status_yaml(trigger)}});
}

std::string hover_graph_with(const std::string& from, const std::string& to) {
    std::string graph = kHoverGraph;
    graph.replace(graph.find(from), from.size(), to);
    return graph;
}

// docs/PLAYER_HOVER_PLAN.md P1.
void a_hover_in_on_apply_loads_with_its_height_and_speed() {
    const gs::KernelGameplayCatalogStorage built = gs::build_kernel_gameplay_catalog(
        gs::load_gameplay_config_from_catalog_file(
            hover_catalog("hover_on_apply", kHoverGraph).string()));
    const KernelStatusEffectDefinition* status = find_status(built);
    require(status != nullptr);
    const KernelActionDefinition& action = status->on_apply_trigger.actions[0];
    require(action.action_type == KernelEntityTriggerActionType_ApplyHoverMovement);
    require(action.hover_height_meters == 3.0f);
    require(action.hover_vertical_speed == 4.0f);
    require(action.suspend_rise_speed == 0.0f);
    require(kernel_accepts(built));
}

void a_hover_anywhere_else_or_out_of_range_is_refused() {
    require(refused_for(
        hover_catalog("hover_on_tick", kHoverGraph, "on_tick"),
        "apply_hover_movement is only valid in status on_apply"));
    // Zero is refused, unlike a suspension's speeds: a hover that holds no
    // height or cannot reach it is a mistake.
    for (const auto& [name, from, to] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"hover_zero_height", "height_meters: 3.0", "height_meters: 0.0"},
             {"hover_too_high", "height_meters: 3.0", "height_meters: 25.0"},
             {"hover_zero_speed", "second: 4.0", "second: 0.0"},
             {"hover_too_fast", "second: 4.0", "second: 25.0"},
         }) {
        require(refused_for(hover_catalog(name, hover_graph_with(from, to)),
                            "apply_hover_movement height_meters must be"));
    }
    require(refused_for(
        hover_catalog("hover_no_speed",
                      hover_graph_with("    vertical_speed_meters_per_second: 4.0\n", "")),
        "apply_hover_movement requires height_meters and"));
    require(refused_for(
        hover_catalog("hover_extra_field", kHoverGraph + "    rise_speed: 1.0\n"),
        "rise_speed and drift_speed are only supported on apply_suspend_movement"));
    require(refused_for(
        hover_catalog("hover_unknown_field", kHoverGraph + "    lockout_ticks: 30\n"),
        "apply_hover_movement takes only target"));
}

// The kernel's own check, past the loader: a definition built by hand with
// numbers the loader would never have let through.
void the_kernel_refuses_a_hover_the_loader_would_have() {
    // The definition points into the storage's own vectors, so each case
    // builds its own and edits it where it lies rather than copying one.
    const gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file(
            hover_catalog("hover_kernel_check", kHoverGraph).string());
    require(kernel_accepts(gs::build_kernel_gameplay_catalog(config)));
    for (const auto& [height, speed] : std::vector<std::pair<float, float>>{
             {0.0f, 4.0f}, {25.0f, 4.0f}, {3.0f, 0.0f}, {3.0f, 25.0f},
             {std::nanf(""), 4.0f}}) {
        gs::KernelGameplayCatalogStorage edited =
            gs::build_kernel_gameplay_catalog(config);
        bool found = false;
        for (KernelStatusEffectDefinition& status : edited.status_effects) {
            if (status.status_effect_id == kStatusId) {
                status.on_apply_trigger.actions[0].hover_height_meters = height;
                status.on_apply_trigger.actions[0].hover_vertical_speed = speed;
                found = true;
            }
        }
        require(found);
        require(!kernel_accepts(edited));
    }
}

void apply_status_carries_the_direction_it_is_bound_to() {
    const auto load = [](const std::string& name, const std::string& direction_line) {
        return catalog_with(
            name,
            {{"action_graph_templates/action_test_suspend.yaml", kSuspendGraph},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              suspend_status_yaml("on_apply")},
             {"action_graph_templates/action_test_apply_directed.yaml",
              kDirectedApplyGraph},
             {"entity_templates/1903_prop_test_balloon.yaml",
              balloon_prop(direction_line)}});
    };
    const gs::KernelGameplayCatalogStorage built = gs::build_kernel_gameplay_catalog(
        gs::load_gameplay_config_from_catalog_file(
            load("directed", "      direction: event.direction\n").string()));
    const KernelEntityTemplateDefinition* balloon = nullptr;
    for (const KernelEntityTemplateDefinition& entity : built.entity_templates) {
        if (entity.entity_template_id == 1903u) balloon = &entity;
    }
    require(balloon != nullptr);
    const KernelActionDefinition& action = balloon->collision_trigger.actions[0];
    require(action.action_type == KernelEntityTriggerActionType_ApplyStatus);
    require(action.status_direction_authored == 1u);
    require(action.direction_source == KernelEventVec3Source_Direction);
    require(kernel_accepts(built));
    // Bound to anything but an event direction, it is refused.
    require(refused_for(
        load("directed_position", "      direction: event.position\n"),
        "apply_status direction must be event.direction"));
}

void untargetable_loads_where_a_block_does_and_nowhere_else() {
    std::string graph = kBlockGraph;
    graph.replace(graph.find("apply_block_actions"), 19, "apply_untargetable");
    const gs::KernelGameplayCatalogStorage built = gs::build_kernel_gameplay_catalog(
        gs::load_gameplay_config_from_catalog_file(
            catalog_with(
                "untargetable_on_apply",
                {{"action_graph_templates/action_test_block.yaml", graph},
                 {"status_effect_templates/1901_status_effect_test_block.yaml",
                  status_yaml("on_apply", "event.subject")}})
                .string()));
    const KernelStatusEffectDefinition* status = find_status(built);
    require(status != nullptr);
    require(status->on_apply_trigger.actions[0].action_type ==
            KernelEntityTriggerActionType_ApplyUntargetable);
    require(kernel_accepts(built));
    require(refused_for(
        catalog_with(
            "untargetable_on_tick",
            {{"action_graph_templates/action_test_block.yaml", graph},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              status_yaml("on_tick", "event.subject")}}),
        "apply_untargetable is only valid in status on_apply"));
}

void apply_status_takes_a_literal_strength() {
    std::string graph = kDirectedApplyGraph + "    strength: 10.0\n";
    const auto load = [&](const std::string& name, const std::string& apply_graph) {
        return catalog_with(
            name,
            {{"action_graph_templates/action_test_suspend.yaml", kSuspendGraph},
             {"status_effect_templates/1901_status_effect_test_block.yaml",
              suspend_status_yaml("on_apply")},
             {"action_graph_templates/action_test_apply_directed.yaml", apply_graph},
             {"entity_templates/1903_prop_test_balloon.yaml",
              balloon_prop("      direction: event.direction\n")}});
    };
    const gs::KernelGameplayCatalogStorage built = gs::build_kernel_gameplay_catalog(
        gs::load_gameplay_config_from_catalog_file(load("strength", graph).string()));
    const KernelEntityTemplateDefinition* balloon = nullptr;
    const KernelEntityTemplateDefinition* airship = nullptr;
    for (const KernelEntityTemplateDefinition& entity : built.entity_templates) {
        if (entity.entity_template_id == 1903u) balloon = &entity;
        if (entity.entity_template_id == 37u) airship = &entity;
    }
    require(balloon != nullptr && airship != nullptr);
    require(balloon->collision_trigger.actions[0].status_strength == 10.0f);
    // What a balloon of 10 is weighed against on the shipped airship.
    require(airship->force_resistance == 10.0f);
    require(kernel_accepts(built));
    std::string zero = kDirectedApplyGraph + "    strength: 0.0\n";
    require(refused_for(
        load("strength_zero", zero), "apply_status strength must be a positive"));
}

}  // namespace

int main() {
    the_unmodified_copy_loads();
    on_apply_onto_its_subject_loads_and_the_kernel_takes_it();
    any_other_lifecycle_trigger_is_refused();
    a_target_other_than_the_subject_is_refused();
    a_field_of_its_own_is_refused();
    an_entity_trigger_is_refused();
    a_suspension_in_on_apply_loads_with_its_speeds();
    a_suspension_anywhere_else_or_too_fast_is_refused();
    a_hover_in_on_apply_loads_with_its_height_and_speed();
    a_hover_anywhere_else_or_out_of_range_is_refused();
    the_kernel_refuses_a_hover_the_loader_would_have();
    apply_status_carries_the_direction_it_is_bound_to();
    untargetable_loads_where_a_block_does_and_nowhere_else();
    apply_status_takes_a_literal_strength();
    std::puts("status_action_block_catalog_test passed");
    return 0;
}
