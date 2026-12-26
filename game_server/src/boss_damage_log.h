#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "game_server/src/game_rule_director.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

// What each weapon dealt to a game rule's boss, written to the server's log
// once his fight is over: for balancing from a playtest. The damage is each
// hit's as it landed, so a hit held at a phase's health floor counts whole and
// the total can pass his health.
class BossDamageLog {
public:
    struct Dealt {
        std::uint64_t damage = 0;
        std::uint32_t hits = 0;
    };
    // By weapon id.
    using ByWeapon = std::map<std::uint32_t, Dealt>;

    // Once per kernel tick: counts the last Kernel_Update's hits on whoever in
    // `fights` is still fighting, and logs the fights that ended.
    void tick(
        KernelHandle* kernel,
        const std::vector<GameRuleDirector::BossFight>& fights,
        const WeaponCatalogConfig& weapons);
    // The level goes with him still up (the party lost, or left).
    void finish(const WeaponCatalogConfig& weapons);

    void begin(std::uint32_t boss_net_id) { fights_.try_emplace(boss_net_id); }
    // A hit on anyone else is not counted.
    void note(const KernelDamageRecord& record);
    // "total=N; Name (id) damage share% hits=N; ...", the most damage first.
    static std::string summary(const ByWeapon& dealt, const WeaponCatalogConfig& weapons);
    const std::map<std::uint32_t, ByWeapon>& fights() const { return fights_; }

private:
    // By the boss's net id; gone once logged.
    std::map<std::uint32_t, ByWeapon> fights_;
    std::vector<KernelDamageRecord> records_;
};

}  // namespace network_example::game_server
