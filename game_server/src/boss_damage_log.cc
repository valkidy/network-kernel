#include "game_server/src/boss_damage_log.h"

#include <algorithm>
#include <utility>

#include "spdlog/spdlog.h"

namespace network_example::game_server {

void BossDamageLog::tick(
    KernelHandle* kernel,
    const std::vector<GameRuleDirector::BossFight>& fights,
    const WeaponCatalogConfig& weapons) {
    for (const GameRuleDirector::BossFight& fight : fights) {
        if (fight.in_progress() && fight.net_id != 0u) begin(fight.net_id);
    }
    if (fights_.empty() || kernel == nullptr) return;
    const std::uint32_t count = Kernel_ServerQueryDamageRecords(kernel, nullptr, 0u);
    records_.assign(count, KernelDamageRecord{});
    for (KernelDamageRecord& record : records_) record.struct_size = sizeof(record);
    if (count != 0u) {
        records_.resize(std::min(
            count, Kernel_ServerQueryDamageRecords(kernel, records_.data(), count)));
    }
    for (const KernelDamageRecord& record : records_) note(record);
    // The killing blow is counted above: a fight ends after its last hit.
    for (const GameRuleDirector::BossFight& fight : fights) {
        const auto counted = fights_.find(fight.net_id);
        if (fight.in_progress() || counted == fights_.end()) continue;
        spdlog::info("boss damage net_id={} {} {}", fight.net_id,
            fight.state == GameRuleDirector::BossState::kDefeated ? "defeated" : "timed_out",
            summary(counted->second, weapons));
        fights_.erase(counted);
    }
}

void BossDamageLog::finish(const WeaponCatalogConfig& weapons) {
    for (const auto& [net_id, dealt] : fights_) {
        spdlog::info("boss damage net_id={} level_ended {}", net_id, summary(dealt, weapons));
    }
    fights_.clear();
}

void BossDamageLog::note(const KernelDamageRecord& record) {
    const auto fight = fights_.find(record.victim_net_id);
    if (fight == fights_.end()) return;
    Dealt& dealt = fight->second[record.weapon_id];
    dealt.damage += record.damage;
    ++dealt.hits;
}

std::string BossDamageLog::summary(const ByWeapon& dealt, const WeaponCatalogConfig& weapons) {
    std::uint64_t total = 0;
    for (const auto& [weapon, by] : dealt) total += by.damage;
    std::vector<std::pair<std::uint32_t, Dealt>> most(dealt.begin(), dealt.end());
    std::stable_sort(most.begin(), most.end(), [](const auto& a, const auto& b) {
        return a.second.damage > b.second.damage;
    });
    std::string text = "total=" + std::to_string(total);
    for (const auto& [weapon, by] : most) {
        const std::string name = weapon < weapons.names.size() ? weapons.names[weapon] : std::string{};
        text += "; " + (name.empty() ? "weapon" : name) + " (" + std::to_string(weapon) + ") " +
            std::to_string(by.damage) + " " +
            std::to_string(total != 0u ? (by.damage * 100u + total / 2u) / total : 0u) +
            "% hits=" + std::to_string(by.hits);
    }
    return text;
}

}  // namespace network_example::game_server
