// Playtest 2026-12-14, items 6 and 25: every player starts with four demo
// potions (item 3043) and nothing else, and a potion heals slowly through
// status regeneration (1010) -- about half of the player's HP over 3 s, not
// all of it at once. Drinking another restarts the 3 s.
//
// On a dedicated server with the shipped catalog: the heal's size and timing
// are counted tick by tick, and Kernel_QueryStatusEffects shows the status for
// as long as it heals (what the HUD reads).

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr std::uint32_t kDemoPotion = 3043u;
constexpr std::uint32_t kRegeneration = 1010u;

std::filesystem::path catalog_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr && test_workspace != nullptr);
    return std::filesystem::path(test_srcdir) / test_workspace / "game_server" /
        "gameplay_catalog";
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

KernelServerEntityState entity_state(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, net_id, &state));
    return state;
}

// The regeneration as compiled: the same heal on apply and on every tick.
struct Regeneration {
    std::uint32_t duration_ticks = 0;
    std::uint32_t interval_ticks = 0;
    std::int32_t heal = 0;
};

Regeneration the_catalog_has_it(const gs::GameServerGameplayConfig& config) {
    // Item 6: four potions, nothing else, in the template every entrance uses.
    const gs::ActorTemplateConfig* player = nullptr;
    for (const gs::ActorTemplateConfig& actor : config.actor_templates) {
        if (actor.actor_template_id == config.player.actor_template_id) player = &actor;
    }
    require(player != nullptr);
    require(player->inventory_slots.size() == 1u);
    require(player->inventory_slots[0].item_template_id == kDemoPotion);
    require(player->inventory_slots[0].quantity == 4u);

    const gs::KernelGameplayCatalogStorage storage = gs::build_kernel_gameplay_catalog(config);
    const KernelStatusEffectDefinition* regeneration = nullptr;
    for (const KernelStatusEffectDefinition& status : storage.status_effects) {
        if (status.status_effect_id == kRegeneration) regeneration = &status;
    }
    require(regeneration != nullptr);
    require(regeneration->on_apply_trigger.action_count == 1u);
    require(regeneration->on_tick_trigger.action_count == 1u);
    const KernelActionDefinition& on_apply = regeneration->on_apply_trigger.actions[0];
    const KernelActionDefinition& on_tick = regeneration->on_tick_trigger.actions[0];
    require(on_apply.action_type == KernelEntityTriggerActionType_ApplyHealthChange);
    require(on_tick.action_type == KernelEntityTriggerActionType_ApplyHealthChange);
    require(on_apply.target_source == KernelEntityRefSource_EventSubject);
    require(on_tick.target_source == KernelEntityRefSource_EventSubject);
    require(on_apply.health_change_amount == on_tick.health_change_amount &&
            on_tick.health_change_amount > 0);

    bool drinks_it = false;
    for (const KernelItemTemplateDefinition& item : storage.item_templates) {
        if (item.item_template_id != kDemoPotion) continue;
        require(item.item_used_trigger.action_count == 1u);
        const KernelActionDefinition& action = item.item_used_trigger.actions[0];
        require(action.action_type == KernelEntityTriggerActionType_ApplyStatus);
        require(action.status_effect_id == kRegeneration);
        require(action.target_source == KernelEntityRefSource_EventInstigator);
        drinks_it = true;
    }
    require(drinks_it);

    // Playtest 2026-12-18, item 1: the potions carry the client's healing
    // marker -- the demo potion heals through a status, so a client cannot
    // tell from its trigger -- and the hover potion, also a status, does not.
    // The marker sets no kernel capability bit.
    int marked = 0;
    for (const gs::ItemTemplateConfig& item : config.item_templates) {
        const std::uint32_t id = item.definition.item_template_id;
        if (id == kDemoPotion || id == 3002u || id == 3003u) {
            require(item.healing);
            require((item.definition.capability_flags & ~(KernelItemCapability_Pickupable |
                KernelItemCapability_Deployable | KernelItemCapability_Carryable |
                KernelItemCapability_Consumable | KernelItemCapability_Throwable |
                KernelItemCapability_Interactable)) == 0u);
            ++marked;
        } else if (id == 3036u) {
            require(!item.healing);
        }
    }
    require(marked == 3);
    return Regeneration{
        regeneration->duration_ticks, regeneration->interval_ticks,
        on_tick.health_change_amount};
}

struct Arena {
    KernelHandle* kernel = nullptr;
    std::uint32_t player = 0;
    KernelItemInstanceId potions = 0;
    std::uint32_t request_id = 1;
};

Arena make_arena(const gs::GameServerGameplayConfig& config) {
    const std::vector<std::uint8_t> scene =
        read_file(catalog_root() / config.static_collision_scene.entry_path);
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 1024;
    kernel_config.max_render_states = 64;
    Arena arena;
    arena.kernel = Kernel_Create(&kernel_config);
    require(arena.kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(arena.kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(arena.kernel, &scene_config));
    require(Kernel_StartDedicatedServer(arena.kernel, 8463));

    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.position = config.player.spawn_position;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerCreateEntity(arena.kernel, &create, &arena.player));
    require(Kernel_ServerSetEntityActorTemplate(
        arena.kernel, arena.player, config.player.actor_template_id));
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    require(Kernel_ServerSetEntityCombatState(arena.kernel, arena.player, &combat));
    KernelInventoryContainerId bag = 0;
    require(Kernel_ServerCreateInventoryContainer(arena.kernel, arena.player, 4u, &bag));
    require(Kernel_ServerCreateInventoryItem(arena.kernel, kDemoPotion, 4u, bag, &arena.potions));
    for (int index = 0; index < 30; ++index) Kernel_Update(arena.kernel, kTickSeconds);
    return arena;
}

void drink(Arena& arena) {
    KernelGameplayRequest request{};
    request.struct_size = sizeof(request);
    request.request_id = arena.request_id++;
    request.instigator_net_id = arena.player;
    request.requested_quantity = 1;
    request.domain_action = KernelDomainAction_Consume;
    request.selected_item_instance_id = arena.potions;
    require(Kernel_SubmitGameplayRequest(arena.kernel, &request));
    KernelGameplayRequestOutcome result{};
    result.struct_size = sizeof(result);
    require(Kernel_PollGameplayRequestOutcomes(arena.kernel, &result, 1) == 1u);
    require(result.status == KernelGameplayRequestStatus_Committed);
}

// The regeneration the player stands under, or a zeroed view.
KernelStatusEffectView regeneration_on(const Arena& arena) {
    KernelStatusEffectView views[8]{};
    for (KernelStatusEffectView& view : views) view.struct_size = sizeof(view);
    const std::uint32_t count = Kernel_QueryStatusEffects(arena.kernel, arena.player, views, 8u);
    for (std::uint32_t index = 0; index < count && index < 8u; ++index) {
        if (views[index].status_effect_id == kRegeneration) return views[index];
    }
    return KernelStatusEffectView{};
}

void one_potion_heals_half_over_three_seconds(
    const gs::GameServerGameplayConfig& config, const Regeneration& regen) {
    Arena arena = make_arena(config);
    const std::uint16_t max_hp = entity_state(arena.kernel, arena.player).max_hp;
    require(Kernel_ServerSetEntityHealth(arena.kernel, arena.player, 100u));
    Kernel_Update(arena.kernel, kTickSeconds);
    require(entity_state(arena.kernel, arena.player).hp == 100u);

    drink(arena);
    int heals = 0;
    int last_heal_tick = -1;
    std::uint16_t hp = 100u;
    bool shown_while_healing = true;
    const int window = static_cast<int>(regen.duration_ticks) + 30;
    for (int tick = 0; tick < window; ++tick) {
        Kernel_Update(arena.kernel, kTickSeconds);
        const std::uint16_t now = entity_state(arena.kernel, arena.player).hp;
        if (now > hp) {
            require(now - hp == regen.heal);
            ++heals;
            last_heal_tick = tick;
            const KernelStatusEffectView view = regeneration_on(arena);
            shown_while_healing = shown_while_healing &&
                view.status_effect_id == kRegeneration &&
                view.expire_tick - view.applied_tick == regen.duration_ticks;
        }
        hp = now;
    }
    const int healed = hp - 100;
    std::printf("[regen] max_hp %u: %d heals of %d = %d, the last on tick %d of %u\n",
                max_hp, heals, regen.heal, healed, last_heal_tick, regen.duration_ticks);
    // About half the player's HP, within 3 s, and then nothing more.
    require(healed * 2 >= max_hp - 20 && healed * 2 <= max_hp + 40);
    require(last_heal_tick < static_cast<int>(regen.duration_ticks));
    require(shown_while_healing);
    require(regeneration_on(arena).status_effect_id == 0u);
    Kernel_Destroy(arena.kernel);
}

void a_second_potion_restarts_the_heal(
    const gs::GameServerGameplayConfig& config, const Regeneration& regen) {
    Arena arena = make_arena(config);
    require(Kernel_ServerSetEntityHealth(arena.kernel, arena.player, 100u));
    Kernel_Update(arena.kernel, kTickSeconds);
    drink(arena);
    const KernelStatusEffectView first = regeneration_on(arena);
    require(first.status_effect_id == kRegeneration);
    const int halfway = static_cast<int>(regen.duration_ticks / 2u);
    for (int tick = 0; tick < halfway; ++tick) Kernel_Update(arena.kernel, kTickSeconds);
    drink(arena);
    const KernelStatusEffectView second = regeneration_on(arena);
    require(second.status_effect_id == kRegeneration);
    require(second.stack_count == 1u);
    require(second.expire_tick >= first.expire_tick + static_cast<std::uint32_t>(halfway));
    require(second.expire_tick - second.applied_tick == regen.duration_ticks);
    // Healing still, past where the first would have ended.
    for (std::uint32_t tick = 0; tick < regen.duration_ticks - halfway + 6u; ++tick) {
        Kernel_Update(arena.kernel, kTickSeconds);
    }
    require(regeneration_on(arena).status_effect_id == kRegeneration);
    std::printf("[regen] second potion: expire %u -> %u\n", first.expire_tick, second.expire_tick);
    Kernel_Destroy(arena.kernel);
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_catalog_file(
        (catalog_root() / "gameplay_catalog.yaml").string());
    const Regeneration regen = the_catalog_has_it(config);
    one_potion_heals_half_over_three_seconds(config, regen);
    a_second_potion_restarts_the_heal(config, regen);
    std::printf("demo_potion_regen_test passed\n");
    return 0;
}
