#ifndef GAME_SERVER_GAME_SERVER_H_
#define GAME_SERVER_GAME_SERVER_H_

#include <array>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "game_server/src/boss_damage_log.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/respawn_scheduler.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/loadout_director.h"
#include "game_server/src/shelter_director.h"
#include "game_server/src/rolling_director.h"
#include "game_server/src/terminal_director.h"
#include "game_server/public/game_server_types.h"
#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

// A level slot's life on the server (docs/SCENE_TABLE_PLAN.md §4.2). S3 has
// the server side only: Empty, Loading (prepared on a worker thread), Ready
// (in the kernel, its directors running). The client handshake, Active and
// Draining arrive with the load protocol (S4).
enum class SceneSlotState : std::uint8_t {
    kEmpty = 0,
    kLoading = 1,
    kReady = 2,
};

// The most players' weapons left lying in one scene. A weapon a loadout gave
// is made again by every respawn, so one dropped each life would pile up for
// good; past this many the longest-lying goes. Tagged ones (map weapons, hold
// rewards) neither count nor go. Four players' four each: a whole party can
// lay everything down to trade.
constexpr std::size_t kMaxGroundWeaponsPerScene = 16;

class GameServer {
public:
    explicit GameServer(
        KernelHandle* kernel,
        GameServerGameplayConfig config = default_game_server_gameplay_config());

    // The loadout director holds this object's config and a callback into it,
    // so it never moves.
    GameServer(const GameServer&) = delete;
    GameServer& operator=(const GameServer&) = delete;

    void handle_event(const KernelEvent& event);
    void tick(float delta_seconds);
    bool preload_directors();

    AgentRuntimeManager& agent_runtime_manager();
    const AgentRuntimeManager& agent_runtime_manager() const;
    const ShelterDirector& shelter_director() const { return shelter_; }
    const LoadoutDirector& loadout_director() const { return loadout_; }
    bool query_weapon_template(
        std::uint8_t weapon_id,
        GameServerWeaponTemplateInfo* out_info) const;

    // The scene table (docs/SCENE_TABLE_PLAN.md S3). Until it is enabled the
    // server is what it always was: one map, unbounded. Enabling it confines
    // the camp's AI to slot 0 and names where level templates load from.
    void enable_scene_table(SceneCatalogSource source);
    bool scene_table_enabled() const { return scene_table_enabled_; }
    // Starts loading `scene_template` into an empty level slot (1 and up);
    // the map is prepared on a worker thread and committed on a later tick.
    // False for slot 0, past the table, a slot not empty, or before
    // enable_scene_table.
    bool load_scene(std::uint32_t slot, const std::string& scene_template);
    // Empties a Ready level slot at once: players inside go back to the
    // camp's spawn, every other entity inside is removed (Retired), its
    // directors stop and its terrain leaves the kernel; the generation moves
    // on. False for anything not Ready.
    bool unload_scene(std::uint32_t slot);
    SceneSlotState scene_state(std::uint32_t slot) const;
    std::uint32_t scene_generation(std::uint32_t slot) const;
    // Why the last load of `slot` failed, empty if it did not.
    const std::string& scene_error(std::uint32_t slot) const;
    // The AI of a slot: the camp's for 0, a Ready level's own, else null.
    const AgentRuntimeManager* scene_manager(std::uint32_t slot) const;
    // A Ready level's config (in world space), else null.
    const GameServerGameplayConfig* scene_config(std::uint32_t slot) const;

    // The party's way through levels (docs/SCENE_TABLE_PLAN.md S4.3): one
    // party, every player, level slot kPartyLevelSlot. From the camp a level
    // is asked for (request_level, or SCENE_SELECT from a listen host's own
    // player); it loads; once every player has reported SCENE_READY (or 60 s
    // have passed) a gate opens beside the camp spawn and a ready player who
    // walks into it arrives at the level's spawn. The mission completing opens
    // a gate back beside the level spawn; when the last player has gone
    // through it the level unloads. The party running out of revives with
    // every player in the level dead fails it: they come back to the camp
    // alive and the level unloads. Every change is broadcast as SCENE_STATE.
    static constexpr std::uint32_t kPartyLevelSlot = 1u;
    // One way between the camp and the party's level (docs/PORTAL_PLAN.md
    // 6.7): a level_gate_entrance portal while OPEN, only announced while
    // PENDING. `exit` is where its arrivals step out -- the exit prop's place
    // once the portal stands -- and the forwards are the way through.
    struct SceneGate {
        std::uint8_t state = GAME_SERVER_SCENE_GATE_NONE;
        std::uint32_t entrance_net_id = 0;
        KernelVec3 entrance{0.0f, 0.0f, 0.0f};
        KernelVec3 entrance_forward{1.0f, 0.0f, 0.0f};
        KernelVec3 exit{0.0f, 0.0f, 0.0f};
        KernelVec3 exit_forward{1.0f, 0.0f, 0.0f};
        // The exit prop's own rotation; without one, upright facing
        // exit_forward. SCENE_STATE sends it either way.
        bool has_exit_rotation = false;
        KernelQuat exit_rotation{0.0f, 0.0f, 0.0f, 1.0f};
    };
    // False unless the party is in the camp and the template exists.
    bool request_level(const std::string& scene_template);
    // Development only (a dedicated server's --level): whenever the party is
    // in the camp and someone is connected, open this level. Stops once a
    // load has failed.
    void set_auto_level(std::string scene_template) { auto_level_ = std::move(scene_template); }
    // Who may open and abort levels; see SCENE_STATE's owner_net_id.
    std::uint32_t level_owner_net_id() const;
    std::uint8_t scene_flow() const { return flow_; }
    std::uint8_t scene_outcome() const { return flow_outcome_; }
    // Camp -> level, and level -> camp.
    const SceneGate& level_gate() const { return level_gate_; }
    const SceneGate& return_gate() const { return return_gate_; }
    // Players who reported SCENE_READY for the party's current level.
    std::size_t scene_ready_count() const { return level_ready_.size(); }
    std::int32_t remaining_revives() const { return respawn_.remaining_revives(); }
    // Enemies defeated in the party's current level.
    std::uint32_t level_defeated() const { return level_defeated_; }

private:
    // Health, weapons, ammo and starting inventory from the player template.
    // On join an existing inventory is kept; a revive (reset_inventory) empties
    // it and hands out the starting items again.
    void configure_player(std::uint32_t net_id, bool reset_inventory = false) const;
    bool configure_player_inventory(
        std::uint32_t net_id,
        const ActorTemplateConfig& actor_template,
        bool reset_inventory) const;
    // The player's weapon container, filled from its loadout's weapons or the
    // template default's weapon items; refilled fresh when `reset`.
    bool configure_player_weapons(std::uint32_t net_id, bool reset) const;
    void revive_player(std::uint32_t net_id, float delta_seconds);
    // A dead player's tagged items -- quest items, map weapons -- go to the
    // ground around them (D19, K11); the untagged stay for the respawn to
    // replace.
    void drop_tagged_items(std::uint32_t net_id) const;
    // A temporary camp that just appeared gets its stock (D8, K9): a
    // container it owns, one slot per camp.stock entry. Anything else
    // spawned is left alone.
    void stock_camp(std::uint32_t net_id) const;
    // A prop just appeared: if it is a weapon lying on the ground, it joins
    // ground_weapons_, and its scene is brought back to
    // kMaxGroundWeaponsPerScene.
    void note_ground_weapon(std::uint32_t net_id);
    // Puts the catalog's scene_props in the world, once the kernel takes
    // them; tried every tick until it has.
    void place_scene_props();
    // Places `config`'s scene props and items; false when the kernel refused
    // the first prop (not serving yet), having placed nothing.
    bool place_props_of(const GameServerGameplayConfig& config) const;
    // How much simulated time the AI has to catch up on: the kernel ticks run
    // since the AI last ran, in seconds, or zero when none have. The AI only
    // enqueues commands for the next simulation tick, so running it twice
    // before that tick fills the command queue with orders that overwrite
    // each other (a Unity host ticks the game server once per rendered frame,
    // several times per kernel tick) and runs its tick-counted timers at the
    // frame rate.
    float agent_delta_seconds(float delta_seconds);
    // Commits finished loads and, when agent_delta_seconds is not zero, runs
    // the Ready levels' AI.
    void tick_scene_slots(float agent_delta_seconds);
    bool commit_scene(std::uint32_t slot, PreparedScene prepared);
    // Every non-player entity whose position lies in `bounds` is removed;
    // every player there is put at the camp's spawn. Returns how many were
    // removed.
    std::uint32_t clear_scene_bounds(const SceneBounds& bounds) const;
    void handle_scene_message(const KernelGameMessage& message);
    void tick_scene_flow(float delta_seconds);
    std::vector<std::uint8_t> encode_scene_state() const;
    // Marks every peer as owed the state and sends what it can; a send that
    // fails stays owed and is tried again next tick.
    void broadcast_scene_state();
    void mark_scene_state_owed();
    void flush_scene_recipes();
    // An enemy agent of the party's level died: count it towards the objective.
    void note_level_enemy_death(std::uint32_t net_id);
    // Someone joined after the party entered: their share of the revive pool.
    void grant_late_joiner_revives();
    bool level_objective_met() const;
    // Someone activated a level_exit: the way home opens as if the objective
    // were met. Only for one standing in the party's level.
    void request_level_exit(std::uint32_t exit_net_id);
    // Someone activated the level list prop.
    void answer_level_select(const KernelEvent& event) const;
    void broadcast_mission_state();
    // Sends the activating player OPEN_UI for ui_id with result.
    void answer_open_ui(const KernelEvent& event, std::uint32_t ui_id, std::uint8_t result) const;
    // A generated level's nests go up when the party first arrives.
    void place_level_nests();
    void flush_scene_state();
    // The level's rewards (game_rule reward) lose their tag, so they go with
    // the next loadout reset rather than home with the party.
    void take_back_hold_rewards();
    // Every player's loadout afresh, as after a revive: the level is over, and
    // what it used up, broke or lent stays in it.
    void reissue_loadouts() const;
    // Everyone inside the level back at the camp spawn, the dead revived.
    void return_level_players_to_camp(const std::vector<KernelServerEntityState>& players);
    // One player to the camp spawn, `arrival` places along; revived if dead.
    void return_player_to_camp(const KernelServerEntityState& player, std::uint32_t arrival);
    void set_flow(std::uint8_t flow);
    // Stands `gate` up as a level_gate_entrance at its entrance, sending to
    // its exit. False, logged, when the kernel refuses it.
    bool open_scene_gate(SceneGate* gate);
    // Takes `gate`'s portal down (Retired), if it has one, and forgets it.
    void close_scene_gate(SceneGate* gate);
    // Holds back from every portal the players not ready for the party's
    // level; with `everyone_free`, lets everyone go.
    void update_portal_blocks(bool everyone_free);
    // Ends the party's level: back to the camp's revives, the slot unloaded.
    void finish_level(std::uint8_t outcome);
    std::uint32_t host_player_net_id() const;
    // The manager a command's agent belongs to: a level's, or the camp's.
    AgentRuntimeManager& manager_for_agent(std::uint32_t net_id);

    KernelHandle* kernel_ = nullptr;
    GameServerGameplayConfig config_;
    AgentRuntimeManager agent_runtime_manager_;
    RespawnScheduler respawn_;
    BossDamageLog boss_damage_;
    ShelterDirector shelter_;
    LoadoutDirector loadout_;
    TerminalDirector terminals_;
    RollingDirector rolling_;
    std::set<std::uint32_t> players_;
    bool scene_props_placed_ = false;
    bool agents_ran_ = false;
    std::uint32_t agents_ran_at_kernel_tick_ = 0;
    // Players carry their weapons as items when every weapon of the player
    // template's default loadout has a weapon item (P3); these are those
    // items, in loadout order. Otherwise players keep the template loadout.
    bool weapons_are_items_ = false;
    std::vector<std::uint32_t> default_weapon_items_;
    // Weapons lying on the ground, in the order they landed. Ones since picked
    // up or removed are dropped from it when the next one lands.
    struct GroundWeapon {
        std::uint32_t prop = 0;
        KernelItemInstanceId item = 0;
    };
    std::vector<GroundWeapon> ground_weapons_;

    struct SceneSlot {
        SceneSlotState state = SceneSlotState::kEmpty;
        std::uint32_t generation = 0;
        std::string scene_template;
        std::string error;
        std::future<PreparedScene> pending;
        std::unique_ptr<GameServerGameplayConfig> config;
        // Holds `config` by value; built once the slot is committed.
        std::unique_ptr<AgentRuntimeManager> manager;
        // The recipe when the server generated this map; clients fetch it.
        std::vector<std::uint8_t> recipe;
        std::uint64_t recipe_hash = 0;
    };
    bool scene_table_enabled_ = false;
    SceneCatalogSource scene_source_;
    std::array<SceneSlot, kSceneSlotCount> scene_slots_;

    std::uint8_t flow_ = GAME_SERVER_SCENE_FLOW_CAMP;
    std::uint8_t flow_outcome_ = GAME_SERVER_SCENE_OUTCOME_NONE;
    std::uint16_t level_template_id_ = 0;
    SceneGate level_gate_;
    SceneGate return_gate_;
    // Players the server holds back from every portal: not ready for the
    // party's level (Kernel_ServerSetEntityPortalBlocked).
    std::set<std::uint32_t> portal_blocked_;
    // Player net id of each peer, for messages; peer 1 is a listen host's own.
    std::map<std::uint32_t, std::uint32_t> peer_players_;
    std::set<std::uint32_t> level_ready_;
    float ready_wait_seconds_ = 0.0f;
    bool level_entered_ = false;
    bool abort_level_requested_ = false;
    bool level_exit_requested_ = false;
    std::uint32_t level_defeated_ = 0;
    bool level_announced_ = false;
    std::set<std::uint32_t> level_failed_;
    std::set<std::uint32_t> recipe_owed_peers_;
    std::uint32_t next_recipe_transfer_id_ = 1;
    std::int32_t level_revives_granted_ = 0;
    // RETURN_OPEN: everyone seen in the level since the return gate opened,
    // and whether one of them has since left it. Once someone is home, the
    // level counts as won: whoever dies inside with no revive coming is sent
    // home rather than left there.
    std::set<std::uint32_t> return_party_;
    bool someone_returned_ = false;
    float gate_open_seconds_ = 0.0f;
    std::string auto_level_;
    std::set<std::uint32_t> scene_state_owed_;
    float scene_state_refresh_seconds_ = 0.0f;
    // MISSION_STATE: the level clock, and when the next one goes out.
    float level_elapsed_seconds_ = 0.0f;
    float mission_state_seconds_ = 0.0f;
    // The last one had to leave something out: warned of once.
    bool mission_state_overflowed_ = false;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_GAME_SERVER_H_
